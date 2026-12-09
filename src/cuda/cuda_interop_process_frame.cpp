#ifdef _WIN32

#include "cuda_interop_internal.hpp"

#if OKUFLOW_HAS_CUDA_EXT_MEMORY

namespace okuflow {

bool CudaInteropSurface::ProcessFrame(const ProcessingInput& input,
                                      const ProcessingSettings& requestedSettings,
                                      const FenceSyncParams& fenceSync) {
    ProcessingSettings settings = requestedSettings;
    settings.ApplyTextClarityMaster();
    if (lastTextClarityMasterEnabled_ != settings.enableAutoTextClarity) {
        lastTextClarityMasterEnabled_ = settings.enableAutoTextClarity;
        // Text-colored display pixels cannot linger after a master edge. The
        // neutral pre-appearance UCT history (and its replay snapshot) is
        // unaffected by this appearance-only edit, so it is kept.
        temporalHistoryValid_ = false;
        ResetTextClarityHistory();
        focusScoreValid_ = false;
        focusFrameCounter_ = 0;
        // Keep the pending slot owned until its event completes, then discard
        // its old measurement; never reuse host/device storage while busy.
        discardFocusCopy_ = focusCopyPending_;
        if (frameReprocessing_) {
            frameReprocessing_->temporalValid = false;
            frameReprocessing_->maskValid = false;
        }
    }
    if (!settings.enableAutoTextClarity) focusScoreValid_ = false;
    const bool deviceResidentInput = input.d3d11Texture != nullptr;
    captureInteropFailed_ = false;
    uploadAdmissionBusy_ = false;
    if (!valid_ || (!deviceResidentInput && !input.hostPixels) ||
        input.width == 0 || input.height == 0) {
        return false;
    }

    // ---- Defensive input validation (dims/strides come from camera drivers).
    const int format = input.inputFormat;
    if (format < 0 || format > 2) {
        if (!gWarnedInvalidInput) {
            qWarning() << "ProcessFrame aborted: unknown inputFormat" << format;
            gWarnedInvalidInput = true;
        }
        return false;
    }
    if (input.width > kMaxInputExtent || input.height > kMaxInputExtent) {
        if (!gWarnedInvalidInput) {
            qWarning() << "ProcessFrame aborted: implausible input dims"
                       << input.width << "x" << input.height;
            gWarnedInvalidInput = true;
        }
        return false;
    }

    size_t minStride = 0;
    switch (format) {
    case 1:  // NV12: hostPixels = Y plane, hostPlane2 = interleaved UV plane
        minStride = static_cast<size_t>(input.width);
        if (!deviceResidentInput &&
            (input.hostPlane2 == nullptr ||
            static_cast<size_t>(input.hostPlane2StrideBytes) <
                (static_cast<size_t>(input.width) + 1) / 2 * 2)) {
            if (!gWarnedInvalidInput) {
                qWarning() << "ProcessFrame aborted: invalid NV12 UV plane";
                gWarnedInvalidInput = true;
            }
            return false;
        }
        break;
    case 2:  // YUY2: 4 bytes per pixel pair
        minStride = (static_cast<size_t>(input.width) + 1) / 2 * 4;
        break;
    default:  // BGRA8
        minStride = static_cast<size_t>(input.width) * 4;
        if (input.pixelSizeBytes == 0) {
            qWarning() << "ProcessFrame aborted: invalid pixel size";
            return false;
        }
        break;
    }
    if (!deviceResidentInput &&
        static_cast<size_t>(input.hostStrideBytes) < minStride) {
        if (!gWarnedInvalidInput) {
            qWarning() << "ProcessFrame aborted: stride" << input.hostStrideBytes
                       << "smaller than row size" << static_cast<unsigned long long>(minStride);
            gWarnedInvalidInput = true;
        }
        return false;
    }

    // Camera host BGRA is already rotated. Selected-media host BGRA opts in
    // to the same GPU rotation as retained D3D11 BGRA and raw YUV inputs.
    int turns = 0;
    if (format == 0 && !deviceResidentInput && !input.rotateBgraOnGpu) {
        if (input.rotationQuarterTurns != 0 && !gWarnedBgraRotationIgnored) {
            qWarning() << "ProcessFrame: rotationQuarterTurns ignored for BGRA input"
                          " (CPU path rotates before upload)";
            gWarnedBgraRotationIgnored = true;
        }
    } else {
        turns = input.rotationQuarterTurns & 3;
    }

    // input.width/height describe the host layout (pre-rotation). All device
    // stages and the interop surface run at the post-rotation extent.
    const unsigned int procWidth = ((turns & 1) != 0) ? input.height : input.width;
    const unsigned int procHeight = ((turns & 1) != 0) ? input.width : input.height;
    if (procWidth != width_ || procHeight != height_) {
        return false;
    }

    const size_t pixelSize = static_cast<size_t>(input.pixelSizeBytes);

    CudaBufferFormat resolvedFormat = settings.stagingFormat;
    if (resolvedFormat == CudaBufferFormat::kRgba16F) {
        resolvedFormat = CudaBufferFormat::kRgba8;
    }

    try {
        // Admission must precede fence waits, timing events, LUT uploads and
        // device allocations: ordinary backpressure has no work to drain.
        if (!deviceResidentInput && pinnedUploadCapacity_ != 0) {
            bool available = false;
            for (auto& slot : pinnedUploadSlots_) {
                if (!slot.uploadPending) { available = true; break; }
                const auto status = cudaEventQuery(slot.uploadComplete);
                if (status == cudaErrorNotReady) continue;
                ThrowIfCudaFailed(status, "cudaEventQuery upload admission failed");
                slot.uploadPending = false;
                available = true;
                break;
            }
            if (!available) {
                uploadAdmissionBusy_ = true;
                lastError_.clear();
                return false;
            }
        }
        if (format == 0 && (input.rotateBgraOnGpu || (deviceResidentInput && frameReprocessing_)) &&
            !PrepareMediaBgraInput(input.width, input.height, turns, deviceResidentInput)) {
            return false;
        }
        if (fenceSync.enable && externalSemaphore_ != nullptr) {
            cudaExternalSemaphoreWaitParams waitParams{};
            waitParams.params.fence.value = fenceSync.waitValue;
            waitParams.flags = 0;
            ThrowIfCudaFailed(cudaWaitExternalSemaphoresAsync(&externalSemaphore_, &waitParams, 1, stream_),
                              "cudaWaitExternalSemaphoresAsync failed");
        }

        // P8 GPU timing (plan 11 Wave 1): bracket the kernel chain with a
        // cudaEvent pair on every 30th frame. The start event is enqueued
        // after the fence wait so the measurement covers upload + kernels,
        // not time spent waiting for the graphics queue. Results are polled
        // by ConsumeProcessTiming() on later frames; nothing here blocks.
        ConsumeProcessTiming();
        bool sampleGpuTiming = false;
        if (!processTimingPending_ && ++processTimingFrameCounter_ >= 30u) {
            processTimingFrameCounter_ = 0;
            if (!processTimingStartEvent_) {
                ThrowIfCudaFailed(cudaEventCreate(&processTimingStartEvent_),
                                  "cudaEventCreate frame timing start failed");
                ThrowIfCudaFailed(cudaEventCreate(&processTimingInputEvent_),
                                  "cudaEventCreate input timing boundary failed");
                ThrowIfCudaFailed(cudaEventCreate(&processTimingGeometryEvent_),
                                  "cudaEventCreate geometry timing boundary failed");
                ThrowIfCudaFailed(cudaEventCreate(&processTimingEffectsEvent_),
                                  "cudaEventCreate effects timing boundary failed");
                ThrowIfCudaFailed(cudaEventCreate(&processTimingStopEvent_),
                                  "cudaEventCreate frame timing stop failed");
            }
            ThrowIfCudaFailed(cudaEventRecord(processTimingStartEvent_, stream_),
                              "cudaEventRecord frame timing start failed");
            sampleGpuTiming = true;
        }

        if (!EnsureDeviceBuffers(procWidth, procHeight, resolvedFormat)) {
            return false;
        }
        if (settings.displayColorTransform == DisplayColorTransform::kLumaLut &&
            !EnsureDisplayColorLut(settings.displayColorLut,
                                   settings.displayColorLutGeneration)) {
            lastError_ = "Could not upload display-color LUT";
            return false;
        }

        PinnedUploadSlot* uploadSlot = nullptr;
        auto acquireUploadSlot = [&](size_t requiredBytes) -> PinnedUploadSlot* {
            if (!EnsurePinnedUploadRing(requiredBytes)) {
                throw std::runtime_error("Could not allocate pinned upload staging ring");
            }
            for (size_t offset = 0; offset < pinnedUploadSlots_.size(); ++offset) {
                const size_t index =
                    (pinnedUploadNextSlot_ + offset) % pinnedUploadSlots_.size();
                PinnedUploadSlot& slot = pinnedUploadSlots_[index];
                if (slot.uploadPending) {
                    const cudaError_t queryStatus =
                        cudaEventQuery(slot.uploadComplete);
                    if (queryStatus == cudaErrorNotReady) {
                        continue;
                    }
                    ThrowIfCudaFailed(queryStatus,
                                      "cudaEventQuery upload staging slot failed");
                    slot.uploadPending = false;
                }
                pinnedUploadNextSlot_ =
                    (index + 1) % pinnedUploadSlots_.size();
                uploadSlot = &slot;
                return &slot;
            }
            lastError_ =
                "CUDA upload staging ring busy; skipped one camera frame";
            return nullptr;
        };
        auto copyRows = [](unsigned char* destination, size_t destinationStride,
                           const void* source, size_t sourceStride,
                           size_t rowBytes, size_t rows) {
            const auto* sourceBytes = static_cast<const unsigned char*>(source);
            for (size_t row = 0; row < rows; ++row) {
                std::memcpy(destination + row * destinationStride,
                            sourceBytes + row * sourceStride,
                            rowBytes);
            }
        };

        if (deviceResidentInput) {
            uchar4* uploadTarget = deviceBufferA_;
            size_t uploadPitch = devicePitchA_;
            if (turns != 0) {
                if (!EnsurePreRotateBuffer(input.width, input.height)) {
                    return false;
                }
                uploadTarget = devicePreRotate_;
                uploadPitch = devicePitchPreRotate_;
            }
            if (!UploadD3D11Frame(input, uploadTarget, uploadPitch)) {
                return false;
            }
            if (turns != 0) {
                LaunchRotateQuarterLinear(
                    deviceBufferA_, devicePitchA_,
                    devicePreRotate_, devicePitchPreRotate_,
                    static_cast<int>(input.width),
                    static_cast<int>(input.height),
                    turns, stream_);
            }
        } else if (format == 0) {
            // Copy owned host rows into pinned storage before asynchronous
            // upload. Media rotates this compact upload on the GPU; the
            // camera default still writes its already-rotated BGRA directly.
            if (pixelSize != sizeof(uchar4)) {
                if (!gWarnedFp16Unsupported) {
                    qWarning() << "ProcessFrame RGBA16F upload requested but GPU kernel path expects RGBA8; using RGBA8 upload";
                    gWarnedFp16Unsupported = true;
                }
            }

            const size_t rowBytes = static_cast<size_t>(input.width) * sizeof(uchar4);
            PinnedUploadSlot* slot =
                acquireUploadSlot(rowBytes * input.height);
            if (!slot) {
                return false;
            }
            copyRows(slot->data, rowBytes, input.hostPixels, input.hostStrideBytes,
                     rowBytes, input.height);
            uchar4* uploadTarget = deviceBufferA_;
            size_t uploadPitch = devicePitchA_;
            if (turns != 0) {
                // Opt-in host BGRA admission prepared this before fence waits.
                uploadTarget = devicePreRotate_;
                uploadPitch = devicePitchPreRotate_;
            }
            ThrowIfCudaFailed(cudaMemcpy2DAsync(uploadTarget, uploadPitch,
                                                slot->data, rowBytes,
                                                rowBytes, input.height,
                                                cudaMemcpyHostToDevice, stream_),
                              "cudaMemcpy2DAsync host->device failed");
            if (turns != 0) {
                LaunchRotateQuarterLinear(deviceBufferA_, devicePitchA_,
                                          devicePreRotate_, devicePitchPreRotate_,
                                          static_cast<int>(input.width), static_cast<int>(input.height),
                                          turns, stream_);
            }
        } else {
            // Raw NV12/YUY2 path: upload the compact planes (1.5-2 B/px instead
            // of 4), convert to BGRA on the GPU, then rotate if requested. With
            // no rotation the converter writes straight into buffer A.
            if (!EnsureRawInputBuffers(input.width, input.height, format)) {
                return false;
            }

            uchar4* convertTarget = deviceBufferA_;
            size_t convertPitch = devicePitchA_;
            if (turns != 0) {
                if (!EnsurePreRotateBuffer(input.width, input.height)) {
                    return false;
                }
                convertTarget = devicePreRotate_;
                convertPitch = devicePitchPreRotate_;
            }

            if (format == 1) {
                const size_t yRowBytes = static_cast<size_t>(input.width);
                const size_t yBytes = yRowBytes * input.height;
                const size_t uvRowBytes = (static_cast<size_t>(input.width) + 1) / 2 * 2;
                const size_t uvRows = (static_cast<size_t>(input.height) + 1) / 2;
                PinnedUploadSlot* slot =
                    acquireUploadSlot(yBytes + uvRowBytes * uvRows);
                if (!slot) {
                    return false;
                }
                copyRows(slot->data, yRowBytes, input.hostPixels, input.hostStrideBytes,
                         yRowBytes, input.height);
                unsigned char* uvStaging = slot->data + yBytes;
                copyRows(uvStaging, uvRowBytes, input.hostPlane2, input.hostPlane2StrideBytes,
                         uvRowBytes, uvRows);
                ThrowIfCudaFailed(cudaMemcpy2DAsync(deviceRawPlane1_, rawPlane1Pitch_,
                                                    slot->data, yRowBytes,
                                                    yRowBytes, input.height,
                                                    cudaMemcpyHostToDevice, stream_),
                                  "cudaMemcpy2DAsync NV12 Y plane failed");
                ThrowIfCudaFailed(cudaMemcpy2DAsync(deviceRawPlane2_, rawPlane2Pitch_,
                                                    uvStaging, uvRowBytes,
                                                    uvRowBytes, uvRows,
                                                    cudaMemcpyHostToDevice, stream_),
                                  "cudaMemcpy2DAsync NV12 UV plane failed");
                ThrowIfCudaFailed(cudaEventRecord(uploadSlot->uploadComplete, stream_),
                                  "cudaEventRecord NV12 upload staging slot failed");
                uploadSlot->uploadPending = true;
                LaunchNv12ToBgraLinear(convertTarget, convertPitch,
                                       deviceRawPlane1_, rawPlane1Pitch_,
                                       deviceRawPlane2_, rawPlane2Pitch_,
                                       static_cast<int>(input.width), static_cast<int>(input.height),
                                       stream_, input.yuvColor);
            } else {
                const size_t rowBytes = (static_cast<size_t>(input.width) + 1) / 2 * 4;
                PinnedUploadSlot* slot =
                    acquireUploadSlot(rowBytes * input.height);
                if (!slot) {
                    return false;
                }
                copyRows(slot->data, rowBytes, input.hostPixels, input.hostStrideBytes,
                         rowBytes, input.height);
                ThrowIfCudaFailed(cudaMemcpy2DAsync(deviceRawPlane1_, rawPlane1Pitch_,
                                                    slot->data, rowBytes,
                                                    rowBytes, input.height,
                                                    cudaMemcpyHostToDevice, stream_),
                                  "cudaMemcpy2DAsync YUY2 failed");
                ThrowIfCudaFailed(cudaEventRecord(uploadSlot->uploadComplete, stream_),
                                  "cudaEventRecord YUY2 upload staging slot failed");
                uploadSlot->uploadPending = true;
                LaunchYuy2ToBgraLinear(convertTarget, convertPitch,
                                       deviceRawPlane1_, rawPlane1Pitch_,
                                       static_cast<int>(input.width), static_cast<int>(input.height),
                                       stream_, input.yuvColor);
            }

            if (turns != 0) {
                LaunchRotateQuarterLinear(deviceBufferA_, devicePitchA_,
                                          devicePreRotate_, devicePitchPreRotate_,
                                          static_cast<int>(input.width), static_cast<int>(input.height),
                                          turns, stream_);
            }
        }

        if (!deviceResidentInput && format == 0) {
            ThrowIfCudaFailed(cudaEventRecord(uploadSlot->uploadComplete, stream_),
                              "cudaEventRecord upload staging slot failed");
            uploadSlot->uploadPending = true;
        }

        if (input.publishOriginalFrame) {
            if (!originalLevel0Array_ ||
                originalWidth_ != procWidth ||
                originalHeight_ != procHeight) {
                lastError_ =
                    "Original recording surface is unavailable or has the wrong dimensions";
                return false;
            }
            ThrowIfCudaFailed(
                cudaMemcpy2DToArrayAsync(
                    originalLevel0Array_, 0, 0,
                    deviceBufferA_, devicePitchA_,
                    static_cast<size_t>(procWidth) * sizeof(uchar4),
                    procHeight,
                    cudaMemcpyDeviceToDevice,
                    stream_),
                "cudaMemcpy2DToArrayAsync for original recording frame failed");
        }

        uchar4* current = deviceBufferA_;
        uchar4* alternate = deviceBufferB_;
        size_t currentPitch = devicePitchA_;
        size_t alternatePitch = devicePitchB_;

        auto swapBuffers = [&]() {
            std::swap(current, alternate);
            std::swap(currentPitch, alternatePitch);
        };
        if (sampleGpuTiming) {
            ThrowIfCudaFailed(
                cudaEventRecord(processTimingInputEvent_, stream_),
                "cudaEventRecord input timing boundary failed");
        }

        // One authority for both the pre-frame snapshot below and the
        // analysis capture after geometry: UCT temporal work (including
        // its snapshot allocation/copies) exists only when all of these hold.
        // The settings-level request is also recorded while UCT is off.
        const bool uctTemporalRequested = settings.enableTemporalSmoothing &&
            resolvedFormat == CudaBufferFormat::kRgba8 &&
            !(settings.enableStabilization && settings.enableBumpHold);
        const bool uctTemporalWanted = uctAnalysisEnabled_ && uctTemporalRequested;
        if (frameReprocessing_ && uctTemporalWanted) EnsureUctSnapshotBuffers();
        const bool replay = input.reprocessFrame && frameReprocessing_ && frameReprocessing_->valid;
        if (input.reprocessFrame && !replay) {
            throw std::runtime_error("Media frame replay has no matching geometry snapshot");
        }
        if (frameReprocessing_) {
            auto& saved = *frameReprocessing_;
            if (replay && saved.keystoneDirty) {
                // Explicit history steps change the warp for this sample.
                // Composite histories have no valid mapping across that edit.
                saved.temporalValid = saved.maskValid = saved.levelsValid = false;
                ResetUctTemporalHistory(); // the stepped warp starts a new UCT history
                uctAnalysisFrame_.reset(); uctLastCaptureMs_ = 0;
            }
            const auto copy = [&](void* dst, size_t dstPitch, const void* src, size_t srcPitch,
                                  size_t rowBytes, size_t rows) {
                ThrowIfCudaFailed(cudaMemcpy2DAsync(dst, dstPitch, src, srcPitch, rowBytes,
                    rows, cudaMemcpyDeviceToDevice, stream_), "Media history snapshot copy failed");
            };
            if (replay) {
                temporalHistoryValid_ = saved.temporalValid;
                textMaskHistoryValid_ = saved.maskValid;
                autoLevelsValid_ = saved.levelsValid;
                if (saved.temporalValid)
                    copy(deviceTemporalHistory_, devicePitchHistory_, saved.temporal, saved.temporalPitch,
                         static_cast<size_t>(procWidth) * sizeof(float4), procHeight);
                // Restore the saved history only when it is still valid and
                // this frame wants the EMA: a true reset since the snapshot
                // (UCT toggle, reseed, smoothing gap) revoked it, and the
                // current epoch authority then wins over stale metadata.
                // Otherwise a wanted replay reseeds from this frame. A
                // pre-frame history that existed but cannot be restored
                // ends here, so that reseed takes a new epoch; a seed frame
                // keeps its own. Unwanted frames reset in the analysis stage.
                const bool restoreUct = uctTemporalWanted && saved.uctTemporalValid &&
                    saved.uctTemporal && deviceUctTemporalHistory_ != nullptr;
                if (!restoreUct && uctTemporalWanted) {
                    if (saved.uctPreFrameHistory) ++uctHistoryEpoch_;
                    uctTemporalValid_ = false;
                    uctBlendCount_ = 0;
                    uctIdentityValid_ = false;
                }
                if (restoreUct) {
                    uctTemporalValid_ = true;
                    uctHistoryEpoch_ = saved.uctHistoryEpoch;
                    uctSeedFrame_ = saved.uctSeedFrame;
                    uctBlendCount_ = saved.uctBlendCount;
                    uctTemporalAlpha_ = saved.uctAlpha;
                    uctIdentityEpoch_ = saved.uctIdentityEpoch;
                    uctIdentityRotation_ = saved.uctIdentityRotation;
                    uctIdentityStabilization_ = saved.uctIdentityStabilization;
                    uctIdentityKeystone_ = saved.uctIdentityKeystone;
                    uctIdentityValid_ = saved.uctIdentityValid;
                    copy(deviceUctTemporalHistory_, deviceUctHistoryPitch_, saved.uctTemporal, saved.uctTemporalPitch,
                         static_cast<size_t>(procWidth) * sizeof(float4), procHeight);
                }
                if (saved.maskValid)
                    copy(deviceTextMaskHistory_, deviceTextMaskPitch_, saved.mask, saved.maskPitch, procWidth, procHeight);
                if (saved.levelsValid)
                    copy(deviceAutoLevels_, sizeof(float2), saved.levels, sizeof(float2), sizeof(float2), 1);
                copy(current, currentPitch, saved.geometry, saved.geometryPitch,
                     static_cast<size_t>(procWidth) * sizeof(uchar4), procHeight);
            } else {
                saved.temporalValid = temporalHistoryValid_;
                saved.maskValid = textMaskHistoryValid_;
                saved.levelsValid = autoLevelsValid_;
                if (saved.temporalValid)
                    copy(saved.temporal, saved.temporalPitch, deviceTemporalHistory_, devicePitchHistory_,
                         static_cast<size_t>(procWidth) * sizeof(float4), procHeight);
                saved.uctPreFrameHistory = uctTemporalWanted && uctTemporalValid_;
                saved.uctTemporalValid = saved.uctPreFrameHistory &&
                    saved.uctTemporal && deviceUctTemporalHistory_ != nullptr;
                saved.uctHistoryEpoch = uctHistoryEpoch_;
                saved.uctSeedFrame = uctSeedFrame_;
                saved.uctBlendCount = uctBlendCount_;
                saved.uctAlpha = uctTemporalAlpha_;
                saved.uctIdentityEpoch = uctIdentityEpoch_;
                saved.uctIdentityRotation = uctIdentityRotation_;
                saved.uctIdentityStabilization = uctIdentityStabilization_;
                saved.uctIdentityKeystone = uctIdentityKeystone_;
                saved.uctIdentityValid = uctIdentityValid_;
                saved.uctSmoothedValid = false;
                saved.uctSmoothedRevoked = false;
                if (saved.uctTemporalValid)
                    copy(saved.uctTemporal, saved.uctTemporalPitch, deviceUctTemporalHistory_, deviceUctHistoryPitch_,
                         static_cast<size_t>(procWidth) * sizeof(float4), procHeight);
                if (saved.maskValid)
                    copy(saved.mask, saved.maskPitch, deviceTextMaskHistory_, deviceTextMaskPitch_, procWidth, procHeight);
                if (saved.levelsValid)
                    copy(saved.levels, sizeof(float2), deviceAutoLevels_, sizeof(float2), sizeof(float2), 1);
            }
        }

        // Stabilization runs first so every later stage sees one fixed-reference
        // CUDA geometry. Tracking, recovery, path state, and the affine warp
        // remain device-resident.
        bool sampledControlDiagnostics = false;
        // Set only when ApplyBumpHold ran for this new sample and its compact
        // device record names what `current` now shows.
        bool holdRecordedThisFrame = false;
        if (!replay && settings.enableStabilization) {
            if (!EnsureStabilizationBuffers(procWidth, procHeight)) {
                return false;
            }

            ConsumeStabilizerTiming();
            const bool bumpHoldRequested = settings.enableBumpHold;
            if (bumpHoldRequested != bumpHoldActive_) {
                bumpHoldActive_ = bumpHoldRequested;
                LaunchResetBumpHoldState(deviceBumpHoldState_, stream_);
            }
            bool sampleStabilizerTiming = false;
            if (!stabilizerTimingPending_ &&
                ++stabilizerTimingFrameCounter_ >= 30u) {
                stabilizerTimingFrameCounter_ = 0;
                if (!stabilizerTimingStartEvent_) {
                    ThrowIfCudaFailed(
                        cudaEventCreate(&stabilizerTimingStartEvent_),
                        "cudaEventCreate stabilizer timing start failed");
                    ThrowIfCudaFailed(
                        cudaEventCreate(&stabilizerTimingStopEvent_),
                        "cudaEventCreate stabilizer timing stop failed");
                }
                ThrowIfCudaFailed(
                    cudaEventRecord(stabilizerTimingStartEvent_, stream_),
                    "cudaEventRecord stabilizer timing start failed");
                sampleStabilizerTiming = true;
            }

            LaunchStabilizationLumaDownsample(deviceStabLuma_,
                                              static_cast<int>(stabSmallWidth_), static_cast<int>(stabSmallHeight_),
                                              current, currentPitch,
                                              static_cast<int>(procWidth), static_cast<int>(procHeight),
                                              static_cast<int>(stabFactorX_), static_cast<int>(stabFactorY_),
                                              stream_);

            constexpr float strength = 1.0f;
            // Presentation can magnify the scene without enabling CUDA's
            // legacy zoom stage. Tracking still needs the viewing scale for
            // its visible ROI, matching tolerance, and display-pixel deadband.
            const float zoomAmount =
                settings.EffectiveViewingMagnification();
            const float zoomCropReserve =
                0.5f * (1.0f - 1.0f / zoomAmount);
            const float maxCorrectionFraction =
                std::clamp(std::max(0.06f, zoomCropReserve), 0.06f, 0.45f);
            const float virtualTripodCorrectionFraction =
                maxCorrectionFraction +
                strength * (0.45f - maxCorrectionFraction);
            if (!virtualTripodActive_) {
                virtualTripodActive_ = true;
                LaunchResetBumpHoldState(deviceBumpHoldState_, stream_);
                tripodReferenceValid_ = false;
                tripodReferencePrepared_ = false;
                tripodReferenceBuildFrame_ = 0;
                tripodReferenceAccumulationFrame_ = 0;
                tripodRelockPending_ = true;
                stabPrevValid_ = false;
            }

            if (virtualTripodActive_) {
                const int pyramid1Width =
                    static_cast<int>((stabSmallWidth_ + 1u) / 2u);
                const int pyramid1Height =
                    static_cast<int>((stabSmallHeight_ + 1u) / 2u);
                const int pyramid2Width = (pyramid1Width + 1) / 2;
                const int pyramid2Height = (pyramid1Height + 1) / 2;
                const int tripodPixelCount =
                    static_cast<int>(stabSmallWidth_ * stabSmallHeight_);
                const size_t tripodLevel0Stride =
                    static_cast<size_t>(stabSmallWidth_) * stabSmallHeight_;
                const size_t tripodLevel1Stride =
                    static_cast<size_t>(pyramid1Width) * pyramid1Height;
                const size_t tripodLevel2Stride =
                    static_cast<size_t>(pyramid2Width) * pyramid2Height;
                auto keyframeLevel0 = [&](unsigned int slot) -> float* {
                    return slot == 0u
                               ? deviceStabLumaReference_
                               : deviceTripodRecoveryLuma_ +
                                     (slot - 1u) * tripodLevel0Stride;
                };
                auto keyframeLevel1 = [&](unsigned int slot) -> float* {
                    return slot == 0u
                               ? deviceTripodReferencePyramid1_
                               : deviceTripodRecoveryPyramid1_ +
                                     (slot - 1u) * tripodLevel1Stride;
                };
                auto keyframeLevel2 = [&](unsigned int slot) -> float* {
                    return slot == 0u
                               ? deviceTripodReferencePyramid2_
                               : deviceTripodRecoveryPyramid2_ +
                                     (slot - 1u) * tripodLevel2Stride;
                };
                auto keyframeFeatures =
                    [&](unsigned int slot) -> TripodReferenceFeature* {
                    return slot == 0u
                               ? deviceTripodReferenceFeatures_
                               : deviceTripodRecoveryFeatures_ +
                                     (slot - 1u) *
                                         kMaximumStabilizationPairs;
                };
                auto keyframeFeatureCount =
                    [&](unsigned int slot) -> unsigned int* {
                    return slot == 0u
                               ? deviceTripodReferenceFeatureCount_
                               : deviceTripodRecoveryFeatureCounts_ +
                                     (slot - 1u);
                };
                auto buildKeyframe = [&](unsigned int slot) {
                    LaunchStabilizationLumaPyramid(
                        keyframeLevel0(slot),
                        static_cast<int>(stabSmallWidth_),
                        static_cast<int>(stabSmallHeight_),
                        keyframeLevel1(slot),
                        pyramid1Width, pyramid1Height,
                        keyframeLevel2(slot),
                        pyramid2Width, pyramid2Height, stream_);
                    LaunchPrepareVirtualTripodReference(
                        keyframeLevel0(slot),
                        static_cast<int>(stabSmallWidth_),
                        static_cast<int>(stabSmallHeight_),
                        keyframeLevel1(slot),
                        pyramid1Width, pyramid1Height,
                        keyframeLevel2(slot),
                        pyramid2Width, pyramid2Height,
                        keyframeFeatures(slot),
                        keyframeFeatureCount(slot),
                        kMaximumStabilizationPairs, stream_);
                    if (slot == 0u) {
                        // The primary anchor is immutable until a manual
                        // re-lock, so its wide-range projection profiles are
                        // prepared once and reused after a rejected match.
                        LaunchStabilizationProjections(
                            keyframeLevel0(slot),
                            static_cast<int>(stabSmallWidth_),
                            static_cast<int>(stabSmallHeight_),
                            deviceStabColProjPrev_,
                            deviceStabRowProjPrev_, stream_);
                    }
                };
                auto estimateReferenceMap = [&]() {
                    LaunchStabilizationProjections(
                        deviceStabLuma_,
                        static_cast<int>(stabSmallWidth_),
                        static_cast<int>(stabSmallHeight_),
                        deviceStabColProjCurr_,
                        deviceStabRowProjCurr_, stream_);
                    // This kernel changes only the next LK prediction, and
                    // only after the preceding absolute model was rejected.
                    // LK plus RANSAC still decides whether the camera moved.
                    LaunchVirtualTripodProjectionSeed(
                        deviceStabColProjCurr_,
                        deviceStabRowProjCurr_,
                        deviceStabColProjPrev_,
                        deviceStabRowProjPrev_,
                        static_cast<int>(stabSmallWidth_),
                        static_cast<int>(stabSmallHeight_),
                        static_cast<float>(stabFactorX_),
                        static_cast<float>(stabFactorY_),
                        deviceTripodKeyframeOrigins_,
                        deviceTripodKeyframeValid_, 0u,
                        deviceStabState_, stream_);
                    LaunchStabilizationLumaPyramid(
                        deviceStabLuma_,
                        static_cast<int>(stabSmallWidth_),
                        static_cast<int>(stabSmallHeight_),
                        deviceTripodCurrentPyramid1_,
                        pyramid1Width, pyramid1Height,
                        deviceTripodCurrentPyramid2_,
                        pyramid2Width, pyramid2Height, stream_);
                    const float inlierThreshold =
                        std::max(
                            2.0f,
                            1.0f * static_cast<float>(
                                       std::max(stabFactorX_, stabFactorY_)) /
                                zoomAmount);
                    ThrowIfCudaFailed(
                        cudaMemsetAsync(
                            deviceTripodMatchCandidates_, 0,
                            kTripodKeyframeCount *
                                sizeof(TripodMatchCandidate),
                            stream_),
                        "cudaMemsetAsync tripod match candidates failed");
                    for (unsigned int slot = 0u;
                         slot < kTripodKeyframeCount; ++slot) {
                        LaunchPreparedVirtualTripodKeyframePairs(
                            deviceStabLuma_,
                            static_cast<int>(stabSmallWidth_),
                            static_cast<int>(stabSmallHeight_),
                            deviceTripodCurrentPyramid1_,
                            pyramid1Width, pyramid1Height,
                            deviceTripodCurrentPyramid2_,
                            pyramid2Width, pyramid2Height,
                            keyframeLevel0(slot),
                            keyframeLevel1(slot),
                            keyframeLevel2(slot),
                            keyframeFeatures(slot),
                            keyframeFeatureCount(slot),
                            static_cast<float>(stabFactorX_),
                            static_cast<float>(stabFactorY_),
                            static_cast<int>(procWidth),
                            static_cast<int>(procHeight),
                            deviceStabPairs_, deviceStabPairCount_,
                            kMaximumStabilizationPairs,
                            deviceStabState_,
                            deviceTripodKeyframeOrigins_,
                            deviceTripodKeyframeValid_, slot,
                            deviceTripodMatchCandidates_, stream_);
                        LaunchVirtualTripodMatchCandidate(
                            deviceStabPairs_, deviceStabPairCount_,
                            kMaximumStabilizationPairs,
                            static_cast<int>(procWidth),
                            static_cast<int>(procHeight),
                            inlierThreshold,
                            std::clamp(settings.zoomCenterX, 0.0f, 1.0f),
                            std::clamp(settings.zoomCenterY, 0.0f, 1.0f),
                            zoomAmount, deviceTripodKeyframeOrigins_,
                            deviceTripodKeyframeValid_, slot,
                            deviceTripodMatchCandidates_, stream_);
                    }
                    LaunchSelectVirtualTripodMatch(
                        deviceTripodMatchCandidates_,
                        kTripodKeyframeCount, strength,
                        virtualTripodCorrectionFraction, zoomAmount,
                        static_cast<int>(procWidth),
                        static_cast<int>(procHeight),
                        deviceStabState_, stream_);

                    // A short pairwise bridge prevents a stale fixed correction
                    // from making a brief occlusion worse. It is bounded, never
                    // becomes a keyframe origin, and is cleared by the next
                    // accepted absolute match.
                    if (stabPrevValid_) {
                        LaunchStabilizationFeaturePairs(
                            deviceStabLuma_, deviceStabLumaPrevious_,
                            static_cast<int>(stabSmallWidth_),
                            static_cast<int>(stabSmallHeight_),
                            static_cast<float>(stabFactorX_),
                            static_cast<float>(stabFactorY_),
                            deviceStabPairs_, deviceStabPairCount_,
                            kMaximumStabilizationPairs,
                            deviceStabState_, stream_);
                    } else {
                        ThrowIfCudaFailed(
                            cudaMemsetAsync(
                                deviceStabPairCount_, 0,
                                sizeof(unsigned int), stream_),
                            "cudaMemsetAsync tripod fallback pair count failed");
                    }
                    LaunchVirtualTripodRelativeFallback(
                        deviceStabPairs_, deviceStabPairCount_,
                        kMaximumStabilizationPairs,
                        static_cast<int>(procWidth),
                        static_cast<int>(procHeight),
                        1.5f * static_cast<float>(
                                   std::max(stabFactorX_, stabFactorY_)),
                        virtualTripodCorrectionFraction,
                        deviceStabState_, stream_);

                    ++tripodKeyframeAdmissionFrames_;
                    if (tripodKeyframeAdmissionFrames_ >=
                        kTripodKeyframeAdmissionIntervalFrames) {
                        tripodKeyframeAdmissionFrames_ = 0u;
                        const unsigned int slot =
                            tripodNextRecoverySlot_;
                        LaunchCaptureVirtualTripodKeyframe(
                            deviceStabLuma_, keyframeLevel0(slot),
                            tripodPixelCount, deviceStabState_,
                            deviceTripodKeyframeOrigins_,
                            deviceTripodKeyframeValid_, slot,
                            kTripodKeyframeMinimumValidFrames,
                            stream_);
                        buildKeyframe(slot);
                        tripodNextRecoverySlot_ =
                            slot >= kTripodKeyframeCount - 1u
                                ? 1u
                                : slot + 1u;
                    }
                };

                if (tripodRelockPending_) {
                    LaunchResetBumpHoldState(deviceBumpHoldState_, stream_);
                    LaunchResetVirtualTripodState(
                        deviceStabState_, false, stream_);
                    ThrowIfCudaFailed(
                        cudaMemsetAsync(deviceTripodBestFocusScore_, 0,
                                        sizeof(float), stream_),
                        "cudaMemsetAsync tripod best focus score failed");
                    tripodReferenceValid_ = false;
                    tripodReferencePrepared_ = false;
                    tripodReferenceBuildFrame_ = 0;
                    tripodReferenceAccumulationFrame_ = 0;
                    tripodKeyframeAdmissionFrames_ = 0;
                    tripodNextRecoverySlot_ = 1u;
                    ThrowIfCudaFailed(
                        cudaMemsetAsync(
                            deviceTripodKeyframeValid_, 0,
                            kTripodKeyframeCount *
                                sizeof(unsigned int),
                            stream_),
                        "cudaMemsetAsync tripod keyframe reset failed");
                    ThrowIfCudaFailed(
                        cudaMemsetAsync(
                            deviceTripodMatchCandidates_, 0,
                            kTripodKeyframeCount *
                                sizeof(TripodMatchCandidate),
                            stream_),
                        "cudaMemsetAsync tripod candidates reset failed");
                    tripodRelockPending_ = false;
                    stabilizerStatus_ =
                        "Virtual Tripod selecting sharp reference";
                }

                if (tripodReferenceBuildFrame_ <
                    kTripodFocusSelectionFrames) {
                    LaunchMeasureVirtualTripodFocus(
                        deviceStabLuma_,
                        static_cast<int>(stabSmallWidth_),
                        static_cast<int>(stabSmallHeight_),
                        deviceTripodFocusScore_, stream_);
                    LaunchSelectSharperVirtualTripodReference(
                        deviceStabLuma_, deviceStabLumaReference_,
                        tripodPixelCount, deviceTripodFocusScore_,
                        deviceTripodBestFocusScore_,
                        deviceTripodSelectionFlag_, stream_);
                    ++tripodReferenceBuildFrame_;
                    stabilizerStatus_ =
                        "Virtual Tripod selecting sharp reference (" +
                        std::to_string(tripodReferenceBuildFrame_) + "/" +
                        std::to_string(kTripodFocusSelectionFrames) + ")";
                    if (tripodReferenceBuildFrame_ ==
                        kTripodFocusSelectionFrames) {
                        buildKeyframe(0u);
                        LaunchInitializeVirtualTripodKeyframe(
                            deviceTripodKeyframeOrigins_,
                            deviceTripodKeyframeValid_, 0u, stream_);
                        tripodReferencePrepared_ = true;
                        if constexpr (
                            kTripodReferenceAccumulationFrames > 0u) {
                            LaunchInitializeVirtualTripodAccumulator(
                                deviceStabLumaReference_,
                                deviceTripodReferenceAccumulator_,
                                deviceTripodReferenceSampleCounts_,
                                tripodPixelCount, stream_);
                            stabilizerStatus_ =
                                "Virtual Tripod aligning reference frames";
                        } else {
                            tripodReferenceValid_ = true;
                            stabilizerStatus_ =
                                "Virtual Tripod locked (sharp reference)";
                        }
                    }
                } else if (tripodReferenceAccumulationFrame_ <
                           kTripodReferenceAccumulationFrames) {
                    estimateReferenceMap();
                    LaunchMeasureVirtualTripodFocus(
                        deviceStabLuma_,
                        static_cast<int>(stabSmallWidth_),
                        static_cast<int>(stabSmallHeight_),
                        deviceTripodFocusScore_, stream_);
                    LaunchAccumulateVirtualTripodReference(
                        deviceStabLuma_, deviceStabLumaReference_,
                        static_cast<int>(stabSmallWidth_),
                        static_cast<int>(stabSmallHeight_),
                        static_cast<float>(stabFactorX_),
                        static_cast<float>(stabFactorY_),
                        deviceTripodFocusScore_,
                        deviceTripodBestFocusScore_,
                        deviceStabState_,
                        deviceTripodReferenceAccumulator_,
                        deviceTripodReferenceSampleCounts_, stream_);
                    ++tripodReferenceAccumulationFrame_;
                    if (tripodReferenceAccumulationFrame_ ==
                        kTripodReferenceAccumulationFrames) {
                        LaunchFinalizeVirtualTripodReference(
                            deviceStabLumaReference_,
                            deviceTripodReferenceAccumulator_,
                            deviceTripodReferenceSampleCounts_,
                            tripodPixelCount, stream_);
                        buildKeyframe(0u);
                        LaunchInitializeVirtualTripodKeyframe(
                            deviceTripodKeyframeOrigins_,
                            deviceTripodKeyframeValid_, 0u, stream_);
                        tripodReferenceValid_ = true;
                        tripodReferencePrepared_ = true;
                        stabilizerStatus_ =
                            "Virtual Tripod locked (prepared multi-frame reference)";
                    }
                } else if (tripodReferenceValid_ &&
                           tripodReferencePrepared_) {
                    estimateReferenceMap();
                }
            }

            if (bumpHoldActive_ && tripodReferenceValid_ &&
                tripodReferencePrepared_) {
                // The sharpness gate is measured on the same analysis frame
                // used by the absolute tracker. It stays entirely on the
                // stabilization stream and never stalls for a host readback.
                LaunchMeasureVirtualTripodFocus(
                    deviceStabLuma_, static_cast<int>(stabSmallWidth_),
                    static_cast<int>(stabSmallHeight_),
                    deviceTripodFocusScore_, stream_);
            }

            ThrowIfCudaFailed(
                cudaMemcpyAsync(
                    deviceStabLumaPrevious_, deviceStabLuma_,
                    static_cast<size_t>(stabSmallWidth_) * stabSmallHeight_ *
                        sizeof(float),
                    cudaMemcpyDeviceToDevice, stream_),
                "cudaMemcpyAsync stabilization previous luma failed");
            stabPrevValid_ = true;

            LaunchStabilizationWarp(alternate, alternatePitch,
                                    current, currentPitch,
                                    static_cast<int>(procWidth), static_cast<int>(procHeight),
                                    deviceStabState_, stream_);
            swapBuffers();

            if (bumpHoldActive_) {
                const float analysisScale = static_cast<float>(
                    std::max(stabFactorX_, stabFactorY_));
                LaunchUpdateBumpHoldState(
                    deviceBumpHoldState_, deviceStabState_,
                    deviceTripodFocusScore_, deviceTripodBestFocusScore_,
                    tripodReferenceValid_ && tripodReferencePrepared_,
                    static_cast<int>(procWidth), static_cast<int>(procHeight),
                    kBumpHoldMotionEnterAnalysisPixels * analysisScale,
                    kBumpHoldMotionExitAnalysisPixels * analysisScale,
                    stream_);
                LaunchApplyBumpHold(
                    current, currentPitch, deviceBumpHoldFrame_,
                    deviceBumpHoldPitch_, static_cast<int>(procWidth),
                    static_cast<int>(procHeight), deviceBumpHoldState_, stream_);
                // Recorded on every Extra Stable frame, not only while UCT
                // is on: enabling UCT mid-hold must still name the held frame.
                LaunchRecordBumpHoldProvenance(
                    deviceBumpHoldState_, deviceBumpHoldProvenance_,
                    static_cast<unsigned long long>(input.frameSequence), stream_);
                holdRecordedThisFrame = true;
            }

            if (sampleStabilizerTiming) {
                const auto* diagnosticsAddress =
                    reinterpret_cast<const char*>(deviceStabState_) +
                    offsetof(StabilizationState, diagnostics);
                ThrowIfCudaFailed(
                    cudaMemcpyAsync(hostStabDiagnostics_, diagnosticsAddress,
                                    sizeof(float4), cudaMemcpyDeviceToHost,
                                    stream_),
                    "cudaMemcpyAsync stabilization diagnostics failed");
                const auto* correctionAddress =
                    reinterpret_cast<const char*>(deviceStabState_) +
                    offsetof(StabilizationState, correction);
                ThrowIfCudaFailed(
                    cudaMemcpyAsync(hostStabDiagnostics_ + 1,
                                    correctionAddress,
                                    sizeof(float4), cudaMemcpyDeviceToHost,
                                    stream_),
                    "cudaMemcpyAsync stabilization correction failed");
                const auto* motionAddress =
                    reinterpret_cast<const char*>(deviceStabState_) +
                    offsetof(StabilizationState, lastFrameMotion);
                ThrowIfCudaFailed(
                    cudaMemcpyAsync(hostStabDiagnostics_ + 2,
                                    motionAddress,
                                    sizeof(float4), cudaMemcpyDeviceToHost,
                                    stream_),
                    "cudaMemcpyAsync stabilization motion failed");
                const auto* tripodDiagnosticsAddress =
                    reinterpret_cast<const char*>(deviceStabState_) +
                    offsetof(StabilizationState, tripodDiagnostics);
                ThrowIfCudaFailed(
                    cudaMemcpyAsync(hostStabDiagnostics_ + 3,
                                    tripodDiagnosticsAddress,
                                    sizeof(float4), cudaMemcpyDeviceToHost,
                                    stream_),
                    "cudaMemcpyAsync virtual tripod diagnostics failed");
                const auto* bumpHoldDiagnosticsAddress =
                    reinterpret_cast<const char*>(deviceBumpHoldState_) +
                    offsetof(BumpHoldState, diagnostics);
                ThrowIfCudaFailed(
                    cudaMemcpyAsync(hostStabDiagnostics_ + 4,
                                    bumpHoldDiagnosticsAddress,
                                    sizeof(float4), cudaMemcpyDeviceToHost,
                                    stream_),
                    "cudaMemcpyAsync bump hold diagnostics failed");
                ThrowIfCudaFailed(
                    cudaEventRecord(stabilizerTimingStopEvent_, stream_),
                    "cudaEventRecord stabilizer timing stop failed");
                stabilizerTimingPending_ = true;
                pendingControlDiagnostics_ = {};
                pendingDiagnosticBumpHold_ = bumpHoldActive_;
                sampledControlDiagnostics = true;
            }
            if (activeStabilizerEngine_ < 0) {
                stabilizerStatus_ = "CUDA fixed-reference stabilizer preparing";
            }
        } else if (!replay) {
            if (stabPrevValid_) {
                ResetStabilization();
            }
            activeStabilizerEngine_ = -1;
            stabilizerStatus_ = "Stabilizer off";
        }

        // Keystone follows stabilization (so the detected quad is jitter-free)
        // and precedes every readability stage, letting the straightened slide
        // fill the frame before black/white, sharpening and auto contrast.
        if (!replay) {
            if (frameReprocessing_) {
                auto& saved = *frameReprocessing_;
                ThrowIfCudaFailed(cudaMemcpy2DAsync(saved.preKeystone, saved.preKeystonePitch, current, currentPitch,
                    static_cast<size_t>(procWidth) * sizeof(uchar4), procHeight, cudaMemcpyDeviceToDevice, stream_),
                    "Media pre-keystone snapshot copy failed");
            }
            if (settings.enableKeystone) {
                if (!EnsureKeystoneResources(procWidth, procHeight)) {
                    return false;
                }
                RunKeystoneStage(current, alternate, currentPitch, alternatePitch);
            } else if (keystoneFullWidth_ != 0) {
                // Stage is off, so an eased return would be invisible anyway: drop
                // any pending snapshot and re-enable cleanly from identity.
                // This repeats every keystone-off frame; the UCT identity's
                // keystone flag already restarted the UCT history once, so
                // only the keystone host state is reset here.
                ResetKeystoneState();
            }
            if (frameReprocessing_) {
                auto& saved = *frameReprocessing_;
                ThrowIfCudaFailed(cudaMemcpy2DAsync(saved.geometry, saved.geometryPitch, current, currentPitch,
                    static_cast<size_t>(procWidth) * sizeof(uchar4), procHeight, cudaMemcpyDeviceToDevice, stream_),
                    "Media geometry snapshot copy failed");
                saved.holdRecorded = false;
                if (holdRecordedThisFrame) {
                    ThrowIfCudaFailed(cudaMemcpyAsync(saved.hold, deviceBumpHoldProvenance_,
                        sizeof(BumpHoldProvenance), cudaMemcpyDeviceToDevice, stream_),
                        "Media Extra Stable record snapshot copy failed");
                    saved.holdRecorded = true;
                }
                saved.valid = true;
                saved.keystoneDirty = keystoneSingleStepRequested_ || keystoneSingleStepInFlight_;
            }
        } // New immutable sample: geometry/history advance exactly once.
        else if (frameReprocessing_->keystoneDirty && settings.enableKeystone) {
            auto& saved = *frameReprocessing_;
            ThrowIfCudaFailed(cudaMemcpy2DAsync(current, currentPitch, saved.preKeystone, saved.preKeystonePitch,
                static_cast<size_t>(procWidth) * sizeof(uchar4), procHeight, cudaMemcpyDeviceToDevice, stream_),
                "Media keystone replay copy failed");
            RunKeystoneStage(current, alternate, currentPitch, alternatePitch);
            ThrowIfCudaFailed(cudaMemcpy2DAsync(saved.geometry, saved.geometryPitch, current, currentPitch,
                static_cast<size_t>(procWidth) * sizeof(uchar4), procHeight, cudaMemcpyDeviceToDevice, stream_),
                "Media stepped geometry snapshot copy failed");
            saved.keystoneDirty = keystoneSingleStepRequested_ || keystoneSingleStepInFlight_;
        }
        if (sampleGpuTiming) {
            ThrowIfCudaFailed(
                cudaEventRecord(processTimingGeometryEvent_, stream_),
                "cudaEventRecord geometry timing boundary failed");
        }
        if (frameReprocessing_) {
            auto& saved = *frameReprocessing_;
            saved.epoch = input.cameraEpoch;
            saved.frame = input.frameSequence;
            saved.appearance = input.settingsGeneration;
            saved.uctSmoothedWanted = uctTemporalRequested;
            saved.uctWantedAlpha = std::clamp(settings.temporalSmoothingAlpha, 0.0f, 1.0f);
            saved.uctWantedRotation = turns;
            saved.uctWantedStabilization = settings.enableStabilization;
            saved.uctWantedKeystone = settings.enableKeystone;
        }

        // Independently owned, appearance-neutral analysis before display
        // enhancement/zoom. Capture enqueues only a D2D copy on this stream;
        // inference and all host waits belong to the OCR worker.
        if (uctAnalysisEnabled_) {
            const bool wantSmoothed = uctTemporalWanted;
            bool smoothedReady = false;
            if (!wantSmoothed) {
                // Any gap in wanted smoothing (off, Extra Stable hold, FP16
                // staging) ends the neutral history, so a later EMA never
                // reuses an old seed/count. Single-frame analysis has no
                // smoothing failure to report.
                if (uctTemporalValid_ || uctBlendCount_ != 0 ||
                    (frameReprocessing_ && (frameReprocessing_->uctTemporalValid ||
                                            frameReprocessing_->uctPreFrameHistory ||
                                            frameReprocessing_->uctSmoothedValid)))
                    ResetUctTemporalHistory();
                uctTemporalFailed_ = false;
            } else {
                const float alpha = std::clamp(settings.temporalSmoothingAlpha, 0.0f, 1.0f);
                const bool identityMismatch = uctTemporalValid_ &&
                    (!uctIdentityValid_ || uctIdentityEpoch_ != input.cameraEpoch ||
                     uctIdentityRotation_ != turns ||
                     uctIdentityStabilization_ != settings.enableStabilization ||
                     uctIdentityKeystone_ != settings.enableKeystone ||
                     uctTemporalAlpha_ != alpha);
                if (identityMismatch) ResetUctTemporalHistory();
                // This frame's outcome, not an earlier reset, now decides
                // whether a paused refresh may publish its pair.
                if (frameReprocessing_) frameReprocessing_->uctSmoothedRevoked = false;
                bool computed = false;
                if (EnsureUctTemporalBuffers(procWidth, procHeight)) {
                    try {
                        LaunchTemporalSmoothLinear(deviceUctSmoothed_, deviceUctSmoothedPitch_,
                                                   current, currentPitch,
                                                   deviceUctTemporalHistory_, deviceUctHistoryPitch_,
                                                   static_cast<int>(procWidth), static_cast<int>(procHeight),
                                                   alpha, uctTemporalValid_, stream_);
                        computed = true;
                    } catch (const std::exception&) {
                    }
                }
                if (computed) {
                    if (!uctTemporalValid_) {
                        uctSeedFrame_ = input.frameSequence;
                        uctBlendCount_ = 0;
                    }
                    uctTemporalValid_ = true;
                    ++uctBlendCount_;
                    uctTemporalAlpha_ = alpha;
                    uctIdentityEpoch_ = input.cameraEpoch;
                    uctIdentityRotation_ = turns;
                    uctIdentityStabilization_ = settings.enableStabilization;
                    uctIdentityKeystone_ = settings.enableKeystone;
                    uctIdentityValid_ = true;
                    uctTemporalFailed_ = false;
                    smoothedReady = true;
                    if (frameReprocessing_ && frameReprocessing_->uctSmoothed) {
                        // The replay snapshot fails separately: the live pair
                        // stays truthful, only paused refresh/replay is lost.
                        auto& saved = *frameReprocessing_;
                        if (cudaMemcpy2DAsync(saved.uctSmoothed, saved.uctSmoothedPitch,
                                              deviceUctSmoothed_, deviceUctSmoothedPitch_,
                                              static_cast<size_t>(procWidth) * sizeof(uchar4), procHeight,
                                              cudaMemcpyDeviceToDevice, stream_) == cudaSuccess) {
                            saved.uctSmoothedHistoryEpoch = uctHistoryEpoch_;
                            saved.uctSmoothedSeedFrame = uctSeedFrame_;
                            saved.uctSmoothedBlendCount = uctBlendCount_;
                            saved.uctSmoothedAlpha = uctTemporalAlpha_;
                            saved.uctSmoothedValid = true;
                        } else {
                            (void)cudaGetLastError();
                            uctSnapshotFailed_ = true;
                            saved.uctSmoothedValid = false;
                        }
                    }
                } else {
                    // UCT-only failure: display continues, UCT reports
                    // unavailable, and nothing raw is relabelled smoothed.
                    // No earlier snapshot/analysis may be republished for
                    // this frame either, and a later seed is a new history.
                    uctTemporalFailed_ = true;
                    if (uctTemporalValid_ || uctBlendCount_ != 0) ++uctHistoryEpoch_;
                    uctTemporalValid_ = false;
                    uctBlendCount_ = 0;
                    uctIdentityValid_ = false;
                    if (frameReprocessing_) frameReprocessing_->uctSmoothedValid = false;
                    uctAnalysisFrame_.reset();
                }
            }
            const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const bool completionCapture = uctCompletionCaptureTicket_ > uctConsumedCompletionTicket_;
            if((completionCapture || now-uctLastCaptureMs_>=80) && (!wantSmoothed || smoothedReady)) {
                if(!uctAnalysisPool_) uctAnalysisPool_=std::make_unique<uct::AnalysisPool>();
                auto frame = wantSmoothed
                    ? uctAnalysisPool_->CapturePair(deviceUctSmoothed_, deviceUctSmoothedPitch_,
                        current, currentPitch, procWidth, procHeight, stream_,
                        input.cameraEpoch, input.frameSequence, input.settingsGeneration,
                        uctHistoryEpoch_, uctSeedFrame_, uctBlendCount_, uctTemporalAlpha_)
                    : uctAnalysisPool_->Capture(current,currentPitch,procWidth,procHeight,stream_,
                        input.cameraEpoch,input.frameSequence,input.settingsGeneration,
                        replay ? (frameReprocessing_->holdRecorded ? frameReprocessing_->hold : nullptr)
                               : (holdRecordedThisFrame ? deviceBumpHoldProvenance_ : nullptr));
                if(frame) {
                    uctAnalysisFrame_=std::move(frame);uctLastCaptureMs_=now;
                    if (completionCapture) uctConsumedCompletionTicket_ = uctCompletionCaptureTicket_;
                }
            }
        }

        const auto textStages = settings.TextClarityStages();
        const bool backgroundActive = textStages.background;
        const bool binarizationActive = textStages.adaptive;
        const bool smartSharpenActive = textStages.smartSharpen;
        const bool hysteresisActive = textStages.hysteresis;
        const bool focusActive = textStages.focus;
        const bool glareActive = textStages.glare;
        const bool textPipelineActive = textStages.pipeline;
        const unsigned char* activeTextMask = nullptr;

        if (textPipelineActive) {
            if (!EnsureTextClarityBuffers(procWidth, procHeight) ||
                !EnsureAutoContrastBuffers()) {
                return false;
            }

            LaunchAutoContrastHistogram(deviceHistogram_, current, currentPitch,
                                        static_cast<int>(procWidth), static_cast<int>(procHeight), stream_);
            LaunchTextSceneAnalysis(deviceHistogram_, static_cast<int>(procWidth * procHeight),
                                    deviceTextAnalysis_, stream_);
            const int localRadius = std::clamp(static_cast<int>(procWidth / 32u), 8, 128);
            const bool recomputeTextStatistics = backgroundActive || glareActive || settings.enableClahe;
            if (recomputeTextStatistics) {
                LaunchTextLocalMean(deviceTextLuma_, deviceTextFloatPitch_,
                                    deviceTextHorizontal_, deviceTextMean_,
                                    current, currentPitch,
                                    static_cast<int>(procWidth), static_cast<int>(procHeight),
                                    localRadius, stream_);
            } else {
                LaunchTextLocalStatistics(deviceTextLuma_, deviceTextFloatPitch_,
                                      deviceTextHorizontal_, deviceTextMean_,
                                      deviceTextSqHorizontal_, deviceTextSqMean_,
                                      current, currentPitch,
                                      static_cast<int>(procWidth), static_cast<int>(procHeight),
                                      localRadius, stream_);
            }

            // Focus is reduced on-device every frame but copied as two floats
            // only about twice per second. Event polling never stalls rendering.
            if (focusCopyPending_ && cudaEventQuery(focusCopyEvent_) == cudaSuccess) {
                if (!discardFocusCopy_) {
                    const int sampleWidth = static_cast<int>(procWidth / 4u);
                    const int sampleHeight = static_cast<int>(procHeight / 4u);
                    const float count = static_cast<float>(std::max(sampleWidth * sampleHeight, 1));
                    const float meanLap = hostFocusStats_->x / count;
                    latestFocusScore_ = std::max(hostFocusStats_->y / count - meanLap * meanLap, 0.0f);
                    focusScoreValid_ = true;
                }
                discardFocusCopy_ = false;
                focusCopyPending_ = false;
            }
            if (focusActive && !focusCopyPending_ && (++focusFrameCounter_ % 15u) == 0u) {
                LaunchFocusMetric(deviceTextLuma_, deviceTextFloatPitch_,
                                  static_cast<int>(procWidth), static_cast<int>(procHeight),
                                  deviceFocusStats_, stream_);
                ThrowIfCudaFailed(cudaMemcpyAsync(hostFocusStats_, deviceFocusStats_, sizeof(float2),
                                                   cudaMemcpyDeviceToHost, stream_),
                                  "cudaMemcpyAsync focus statistics failed");
                ThrowIfCudaFailed(cudaEventRecord(focusCopyEvent_, stream_),
                                  "cudaEventRecord focus statistics failed");
                focusCopyPending_ = true;
            }

            if (backgroundActive || glareActive) {
                LaunchBackgroundFlattenLinear(alternate, alternatePitch, current, currentPitch,
                                              deviceTextLuma_, deviceTextMean_, deviceTextFloatPitch_,
                                              static_cast<int>(procWidth), static_cast<int>(procHeight),
                                              std::clamp(settings.backgroundFlattenStrength, 0.0f, 1.0f),
                                              glareActive,
                                              std::clamp(settings.glareSuppressionStrength, 0.0f, 1.0f),
                                              deviceTextAnalysis_,
                                              stream_);
                swapBuffers();
            }

            if (settings.enableClahe) {
                LaunchClaheLinear(alternate, alternatePitch, current, currentPitch,
                                  deviceClaheHistogram_, deviceClaheMap_,
                                  static_cast<int>(procWidth), static_cast<int>(procHeight),
                                  std::clamp(settings.claheClipLimit, 1.0f, 8.0f), stream_);
                swapBuffers();
            }

            if (backgroundActive || glareActive || settings.enableClahe) {
                LaunchTextLocalStatistics(deviceTextLuma_, deviceTextFloatPitch_,
                                          deviceTextHorizontal_, deviceTextMean_,
                                          deviceTextSqHorizontal_, deviceTextSqMean_,
                                          current, currentPitch,
                                          static_cast<int>(procWidth), static_cast<int>(procHeight),
                                          localRadius, stream_);
            }

            if (binarizationActive || settings.enableSelectiveSharpen) {
                LaunchSauvolaMask(deviceTextMaskA_, deviceTextMaskPitch_,
                                  deviceTextLuma_, deviceTextMean_, deviceTextSqMean_,
                                  deviceTextFloatPitch_,
                                  static_cast<int>(procWidth), static_cast<int>(procHeight),
                                  std::clamp(settings.sauvolaStrength, 0.1f, 0.5f),
                                  std::clamp(settings.binarizationSoftness, 0.0f, 0.25f),
                                  std::clamp(settings.textPolarityMode, 0, 2),
                                  deviceTextAnalysis_, stream_);
                activeTextMask = deviceTextMaskA_;
                if (settings.strokeWeight != 0) {
                    LaunchStrokeWeight(deviceTextMaskB_, deviceTextMaskPitch_,
                                       deviceTextMaskA_, deviceTextMaskPitch_,
                                       static_cast<int>(procWidth), static_cast<int>(procHeight),
                                       std::clamp(settings.strokeWeight, -3, 3), stream_);
                    activeTextMask = deviceTextMaskB_;
                }
                if (hysteresisActive) {
                    // Normalize the active mask into A before in-place temporal
                    // hysteresis when morphology produced B.
                    if (activeTextMask == deviceTextMaskB_) {
                        ThrowIfCudaFailed(cudaMemcpy2DAsync(deviceTextMaskA_, deviceTextMaskPitch_,
                                                           deviceTextMaskB_, deviceTextMaskPitch_,
                                                           procWidth, procHeight,
                                                           cudaMemcpyDeviceToDevice, stream_),
                                          "cudaMemcpy2DAsync text mask failed");
                        activeTextMask = deviceTextMaskA_;
                    }
                    LaunchTextMaskHysteresis(deviceTextMaskA_, deviceTextMaskPitch_,
                                             deviceTextMaskHistory_,
                                             static_cast<int>(procWidth), static_cast<int>(procHeight),
                                             std::clamp(settings.textHysteresisStrength, 0.0f, 0.25f),
                                             textMaskHistoryValid_, stream_);
                    textMaskHistoryValid_ = true;
                } else {
                    textMaskHistoryValid_ = false;
                }
            } else {
                textMaskHistoryValid_ = false;
            }

            // Explicit Adaptive Text replaces every RGB pixel with its mask;
            // automatic mode consumes the sharpened scene only for mixed
            // content. Its scene class is device-resident, so for paper/board
            // the kernels exit and the mode-2 composite below replaces all.
            const bool compositeFollows = binarizationActive && activeTextMask;
            if (smartSharpenActive && !settings.enableAdaptiveBinarization) {
                LaunchSmartSharpenLinear(alternate, alternatePitch,
                                         deviceScratch_, devicePitchScratch_,
                                         current, currentPitch,
                                         activeTextMask, deviceTextMaskPitch_,
                                         static_cast<int>(procWidth), static_cast<int>(procHeight),
                                         std::clamp(settings.smartSharpenStrength, 0.0f, 1.0f),
                                         textStages.selectiveSharpen,
                                         stream_,
                                         compositeFollows ? deviceTextAnalysis_ : nullptr);
                swapBuffers();
            }

            if (binarizationActive && activeTextMask) {
                // Per-pixel operation: current can be replaced in place. The
                // alternate image remains scratch, never temporal/mask history.
                LaunchTextMaskComposite(current, currentPitch, current, currentPitch,
                                        activeTextMask, deviceTextMaskPitch_,
                                        static_cast<int>(procWidth), static_cast<int>(procHeight),
                                        settings.enableTwoColorText
                                            ? settings.textForegroundBgra : 0xff000000u,
                                        settings.enableTwoColorText
                                            ? settings.textBackgroundBgra : 0xffffffffu,
                                        settings.enableAdaptiveBinarization ? 1 : 2,
                                        deviceTextAnalysis_, stream_);
            }
        } else {
            textMaskHistoryValid_ = false;
        }

        if (settings.enableBlackWhite && !binarizationActive) {
            LaunchBlackWhiteLinear(alternate, alternatePitch, current, currentPitch,
                                   static_cast<int>(procWidth), static_cast<int>(procHeight),
                                   settings.blackWhiteThreshold, stream_);
            swapBuffers();
        }

        const SpatialCacheGeometry spatialGeometry =
            settings.enableSpatialSharpen && !settings.enableZoom
                ? ComputeSpatialCacheGeometry(
                      settings.spatialViewTransform, procWidth, procHeight,
                      settings.spatialViewportWidth, settings.spatialViewportHeight,
                      superResWidth_, superResHeight_)
                : SpatialCacheGeometry{};
        if (settings.enableSpatialSharpen && !spatialGeometry.valid) {
            if (settings.spatialUpscaler == SpatialUpscaler::kNis) {
                LaunchNisLinear(alternate, alternatePitch,
                                current, currentPitch,
                                static_cast<int>(procWidth), static_cast<int>(procHeight),
                                static_cast<int>(procWidth), static_cast<int>(procHeight),
                                settings.spatialSharpness,
                                stream_);
            } else {
                LaunchFsrEasuRcasLinear(alternate, alternatePitch,
                                        deviceScratch_, devicePitchScratch_,
                                        current, currentPitch,
                                        static_cast<int>(procWidth), static_cast<int>(procHeight),
                                        static_cast<int>(procWidth), static_cast<int>(procHeight),
                                        settings.spatialSharpness,
                                        stream_);
            }
            swapBuffers();
        }

        if (settings.enableZoom) {
            LaunchZoomLinear(alternate, alternatePitch, current, currentPitch,
                             static_cast<int>(procWidth), static_cast<int>(procHeight),
                             settings.zoomAmount, settings.zoomCenterX, settings.zoomCenterY, stream_);
            swapBuffers();
        }

        if (settings.enableBlur && settings.blurRadius > 0 && settings.blurSigma > 0.0f) {
            if (!EnsureGaussianKernel(settings.blurRadius, settings.blurSigma)) {
                kernelUploaded_ = false;
                return false;
            }

            LaunchGaussianBlurLinear(alternate, alternatePitch,
                                     deviceScratch_, devicePitchScratch_,
                                     current, currentPitch,
                                     static_cast<int>(procWidth), static_cast<int>(procHeight),
                                     stream_);
            swapBuffers();
        }

        if (settings.enableTemporalSmoothing && resolvedFormat == CudaBufferFormat::kRgba8) {
            if (!EnsureTemporalHistory(procWidth, procHeight)) {
                return false;
            }

            const float alpha = std::clamp(settings.temporalSmoothingAlpha, 0.0f, 1.0f);
            LaunchTemporalSmoothLinear(alternate, alternatePitch,
                                       current, currentPitch,
                                       deviceTemporalHistory_, devicePitchHistory_,
                                       static_cast<int>(procWidth), static_cast<int>(procHeight),
                                       alpha,
                                       temporalHistoryValid_,
                                       stream_);
            temporalHistoryValid_ = true;
            swapBuffers();
        } else {
            temporalHistoryValid_ = false;
        }
        if (sampleGpuTiming) {
            ThrowIfCudaFailed(
                cudaEventRecord(processTimingEffectsEvent_, stream_),
                "cudaEventRecord effects timing boundary failed");
        }

        // Auto-contrast measurement feeds the grade kernel below within the
        // same frame; both the histogram and the smoothed lo/hi levels live in
        // device memory, so there is no readback and no stall. Runs on the
        // post-keystone image so the straightened slide dominates the
        // statistics.
        const bool autoContrastActive =
            settings.enableAutoContrast && settings.autoContrastStrength > 0.0f;
        if (autoContrastActive) {
            if (!EnsureAutoContrastBuffers()) {
                return false;
            }
            LaunchAutoContrastHistogram(deviceHistogram_,
                                        current, currentPitch,
                                        static_cast<int>(procWidth), static_cast<int>(procHeight),
                                        stream_);
            LaunchAutoContrastAnalysis(deviceHistogram_,
                                       static_cast<int>(procWidth * procHeight),
                                       deviceAutoLevels_,
                                       autoLevelsValid_,
                                       stream_);
            autoLevelsValid_ = true;
        } else {
            autoLevelsValid_ = false;
        }

        const DisplayColorTransform gradeColorTransform =
            (binarizationActive && settings.enableTwoColorText)
                ? DisplayColorTransform::kNone
                : settings.displayColorTransform;
        if (gradeColorTransform != DisplayColorTransform::kNone ||
            settings.contrast != 1.0f ||
            settings.brightness != 0.0f ||
            autoContrastActive) {
            const float contrast = std::clamp(settings.contrast, 0.25f, 4.0f);
            const float brightness = std::clamp(settings.brightness, -1.0f, 1.0f);
            // In place: the kernel touches only its own pixel, so no swap needed.
            LaunchDisplayColorGradeLinear(current, currentPitch,
                                          static_cast<int>(procWidth), static_cast<int>(procHeight),
                                          static_cast<int>(gradeColorTransform), contrast, brightness,
                                          autoContrastActive ? deviceAutoLevels_ : nullptr,
                                          std::clamp(settings.autoContrastStrength, 0.0f, 1.0f),
                                          stream_);
        }

        if (settings.drawFocusMarker) {
            LaunchFocusMarkerLinear(current, currentPitch,
                                    static_cast<int>(procWidth), static_cast<int>(procHeight),
                                    settings.zoomCenterX, settings.zoomCenterY, stream_);
        }

        ThrowIfCudaFailed(cudaMemcpy2DToArrayAsync(level0Array_, 0, 0,
                                                   current, currentPitch,
                                                   static_cast<size_t>(procWidth) * sizeof(uchar4), procHeight,
                                                   cudaMemcpyDeviceToDevice, stream_),
                          "cudaMemcpy2DToArrayAsync failed");

        ++processedSceneSerial_;
        currentCameraEpoch_ = input.cameraEpoch ? input.cameraEpoch : 1;
        currentFrameSequence_ = input.frameSequence ? input.frameSequence : processedSceneSerial_;
        currentSettingsGeneration_ = input.settingsGeneration ? input.settingsGeneration : processedSceneSerial_;
        UpdateSuperResCache(current,
                            currentPitch,
                            alternate,
                            alternatePitch,
                            procWidth,
                            procHeight,
                            settings);
        if (streamFaulted_) {
            // A configuration reload may fail to retire prior SDK transfers.
            // Do not enqueue another cache write, timing marker or success
            // fence; the caller retains its reservation and quarantines storage.
            if (lastError_.empty()) lastError_ = "CUDA stream could not retire the previous SuperRes configuration";
            return false;
        }
        // Only a new camera frame reaches this point. Temporal effects have
        // already completed on the full scene; viewport-only presents reuse
        // the cache or fall back to the scene when panning outside its ROI.
        UpdateSpatialCache(current, currentPitch, alternate, alternatePitch,
                           procWidth, procHeight, spatialGeometry, settings);

        if (sampleGpuTiming) {
            ThrowIfCudaFailed(cudaEventRecord(processTimingStopEvent_, stream_),
                              "cudaEventRecord frame timing stop failed");
            processTimingPending_ = true;
        }

        if (fenceSync.enable && externalSemaphore_ != nullptr) {
            cudaExternalSemaphoreSignalParams signalParams{};
            signalParams.params.fence.value = fenceSync.signalValue;
            signalParams.flags = 0;
            ThrowIfCudaFailed(cudaSignalExternalSemaphoresAsync(&externalSemaphore_, &signalParams, 1, stream_),
                              "cudaSignalExternalSemaphoresAsync failed");
        } else {
            if (!SynchronizeStream()) return false;
        }
        lastError_.clear();
        if (settings.controlFrame.sourceEpoch) {
            ControlDiagnosticSnapshot snapshot;
            snapshot.frame = settings.controlFrame;
            const bool keystoneConverging = settings.enableKeystone &&
                (!keystoneReferenceValid_ || keystoneCopyPending_ || keystoneSingleStepRequested_ ||
                 keystoneSingleStepInFlight_ || keystoneLastCornerDelta_ >= kKeystoneIdentityEpsilonPx);
            snapshot.converging = keystoneConverging;
            snapshot.keystoneQuadValid = settings.enableKeystone && keystoneReferenceValid_;
            if (sampledControlDiagnostics) pendingControlDiagnostics_ = snapshot;
            else if (!settings.enableStabilization) {
                snapshot.held = false;
                snapshot.readyAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                controlDiagnostics_ = snapshot;
            }
        }
        return true;
    } catch (const std::exception& e) {
        lastError_ = e.what();
        qWarning() << "ProcessFrame exception:" << e.what();
        controlDiagnostics_ = {}; pendingControlDiagnostics_ = {};
        temporalHistoryValid_ = false;
        ResetUctTemporalHistory();
        stabPrevValid_ = false;
        keystoneCopyPending_ = false;
        autoLevelsValid_ = false;
        return false;
    } catch (...) {
        lastError_ = "Unknown CUDA exception during ProcessFrame";
        controlDiagnostics_ = {}; pendingControlDiagnostics_ = {};
        qWarning() << "ProcessFrame encountered unknown exception";
        temporalHistoryValid_ = false;
        ResetUctTemporalHistory();
        stabPrevValid_ = false;
        keystoneCopyPending_ = false;
        autoLevelsValid_ = false;
        return false;
    }
}

} // namespace okuflow

#endif // OKUFLOW_HAS_CUDA_EXT_MEMORY

#endif // _WIN32
