#ifdef _WIN32

#include "app_pipeline_internal.hpp"

namespace okuflow {

using namespace pipeline_internal;

void OkuFlowApp::HandleCudaProcessingFailure() {
    if (pipelineOrchestrator_->RecordCudaFailure() == 3) {
        if (presenter_) {
            if (!presenter_->WaitForIdle()) {
                HandlePresenterFault();
                return;
            }
        }
        if (cudaSurface_ && !cudaSurface_->WaitForIdle()) {
            HandlePresenterFault();
            return;
        }
        qWarning() << "CUDA processing failed 3 times in a row; GPU queues drained";
        ShowStatusMessage(QStringLiteral(
            "GPU processing keeps failing - showing unprocessed video."));
    }
}

bool OkuFlowApp::HandlePresenterFault() {
    if (presenter_) presenter_->PollGpuProgress();
    if ((!presenter_ || !presenter_->IsFaulted()) &&
        (!cudaSurface_ || !cudaSurface_->IsFaulted())) return false;
    if (ultraClearText_) ultraClearText_->OnMediaPresentationFailed();
    CancelPendingAssistantCaptures();
    usingCudaLastFrame_ = false;
    cudaSceneReady_ = false;
    cpuSceneReady_ = false;
    if (!presenterFaultReported_) {
        presenterFaultReported_ = true;
        if (cudaSurface_ && cudaSurface_->IsFaulted())
            qWarning() << "CUDA pipeline stopped:" << QString::fromStdString(cudaSurface_->LastError());
        ShowStatusMessage(QStringLiteral(
            "GPU stopped responding. Restart OkuFlow to resume video."),
            15000, LivePoliteness::kAssertive);
    }
    return true;
}

bool OkuFlowApp::EnsureCudaSurface(UINT width, UINT height) {
    if (HandlePresenterFault()) return false;
    if (!presenter_ || !uiState_->renderWidget_ || !uiState_->renderWidget_->isPresenterReady()) {
        // Readiness is transient and checked again next frame without GPU work.
        return false;
    }

    const SuperResCacheExtent superResExtent =
        ComputeSuperResCacheExtent(
            width,
            height,
            mlTextSuperResolutionEnabled_ &&
                mlTextSuperResolutionUltra1440p_);
    if (cudaSurface_ && cudaSurface_->IsValid() &&
        cudaSurfaceWidth_ == width && cudaSurfaceHeight_ == height &&
        cudaSuperResWidth_ == superResExtent.width &&
        cudaSuperResHeight_ == superResExtent.height) {
        return true;
    }

    ID3D12Device* device = presenter_->GetDevice();
    const CudaSurfaceConfiguration configuration{
        device, presenter_->GetFence(), cameraSessionId_, width, height,
        superResExtent.width, superResExtent.height};
    if (!cudaSurfaceRetry_.ShouldAttempt(
            configuration, CudaSurfaceRetry::Clock::now())) {
        return false;
    }
    if (!device) {
        cudaSurfaceRetry_.RecordFailure(CudaSurfaceRetry::Clock::now());
        qWarning() << "CUDA surface unavailable: presenter returned null device";
        return false;
    }

    // Drain the graphics queue first: pipelined presents may still be copying
    // from the shared texture we are about to release.
    if (!presenter_->WaitForIdle()) {
        HandlePresenterFault();
        return false;
    }
    if (cudaSurface_ && !cudaSurface_->WaitForIdle()) {
        HandlePresenterFault();
        return false;
    }
    pipelineOrchestrator_->SetFenceInteropEnabled(false);
    cudaSurface_.reset();
    cudaSharedTexture_.Reset();
    cudaSuperResTexture_.Reset();
    cudaOriginalTexture_.Reset();
    cudaSceneReady_ = false;
    cudaSurfaceWidth_ = 0;
    cudaSurfaceHeight_ = 0;
    cudaSuperResWidth_ = 0;
    cudaSuperResHeight_ = 0;

    try {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Alignment = 0;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
        heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        heapProps.CreationNodeMask = 1;
        heapProps.VisibleNodeMask = 1;

        ThrowIfFailed(device->CreateCommittedResource(&heapProps,
                                                      D3D12_HEAP_FLAG_SHARED,
                                                      &desc,
                                                      D3D12_RESOURCE_STATE_COMMON,
                                                      nullptr,
                                                      IID_PPV_ARGS(&cudaSharedTexture_)),
                      "Failed to create CUDA shared texture");
        D3D12_RESOURCE_DESC superResDesc = desc;
        superResDesc.Width = superResExtent.width;
        superResDesc.Height = superResExtent.height;
        ThrowIfFailed(device->CreateCommittedResource(&heapProps,
                                                      D3D12_HEAP_FLAG_SHARED,
                                                      &superResDesc,
                                                      D3D12_RESOURCE_STATE_COMMON,
                                                      nullptr,
                                                      IID_PPV_ARGS(&cudaSuperResTexture_)),
                      "Failed to create CUDA SuperRes cache texture");
        ThrowIfFailed(device->CreateCommittedResource(&heapProps,
                                                      D3D12_HEAP_FLAG_SHARED,
                                                      &desc,
                                                      D3D12_RESOURCE_STATE_COMMON,
                                                      nullptr,
                                                      IID_PPV_ARGS(&cudaOriginalTexture_)),
                      "Failed to create CUDA original recording texture");

        auto surface = std::make_unique<CudaInteropSurface>(
            cudaSharedTexture_.Get(),
            cudaSuperResTexture_.Get(),
            presenter_->GetFence(),
            cudaOriginalTexture_.Get());
        if (!surface || !surface->IsValid()) {
            if (surface) {
                const std::string& err = surface->LastError();
                if (!err.empty()) {
                    qWarning() << "CUDA surface detail:" << err.c_str();
                }
            }
            cudaSharedTexture_.Reset();
            cudaSuperResTexture_.Reset();
            cudaOriginalTexture_.Reset();
            qWarning() << "CUDA surface initialization failed: surface invalid"
                       << "(requested" << width << "x" << height << ")";
            cudaPipelineAvailable_ = false;
            cudaSurfaceRetry_.RecordFailure(CudaSurfaceRetry::Clock::now());
            return false;
        }

        surface->SetSuperResPerformanceOverride(superResPerformanceOverride_);
        cudaSurface_ = std::move(surface);
        cudaSurfaceWidth_ = width;
        cudaSurfaceHeight_ = height;
        cudaSuperResWidth_ = superResExtent.width;
        cudaSuperResHeight_ = superResExtent.height;
        cudaPipelineAvailable_ = true;
        UpdateKeystoneTrackingUi();
        pipelineOrchestrator_->SetFenceInteropEnabled(
            cudaSurface_->HasExternalSemaphore());
        if (pipelineOrchestrator_->FenceInteropEnabled()) {
            const UINT64 baseValue = presenter_->GetLastSignaledFenceValue();
            qInfo() << "CUDA fence interop enabled; base fence value"
                    << static_cast<unsigned long long>(baseValue);
        } else {
            qInfo() << "CUDA surface ready without fence interop";
        }
        qInfo() << "CUDA surface ready for" << width << "x" << height
                << "; SuperRes cache" << superResExtent.width << "x"
                << superResExtent.height;
        cudaSurfaceRetry_.RecordSuccess();
        return true;
    } catch (...) {
        cudaSurface_.reset();
        cudaSharedTexture_.Reset();
        cudaSuperResTexture_.Reset();
        cudaOriginalTexture_.Reset();
        cudaSceneReady_ = false;
        cudaSurfaceWidth_ = 0;
        cudaSurfaceHeight_ = 0;
        cudaSuperResWidth_ = 0;
        cudaSuperResHeight_ = 0;
        cudaPipelineAvailable_ = false;
        UpdateKeystoneTrackingUi();
        qWarning() << "CUDA surface creation exception triggered fallback";
        cudaSurfaceRetry_.RecordFailure(CudaSurfaceRetry::Clock::now());
        return false;
    }
}

void OkuFlowApp::AdmitOriginalFrame(CapturedFrame& originalFrame, bool cudaOriginal) {
    const bool recording=recordingManager_ && recordingManager_->IsActive();
    if ((!recording && !LiveRecapActive()) ||
        originalFrame.width == 0 || originalFrame.height == 0) return;
    if(!recording && !LiveRecapWantsFrame(originalFrame.width,originalFrame.height,originalFrame.identity.captureClock100ns))return;

    QElapsedTimer cloneTimer;
    cloneTimer.start();
    bool poolExhausted = false;
    // A photo may already have materialized Original. Do not clone a second
    // GPU image in that case. Nothing in this producer samples viewing effects.
    if (!originalFrame.HasCpuPixels() && cudaOriginal && cudaOriginalTexture_ && presenter_ &&
        (recording || pipelineOrchestrator_->FenceInteropEnabled())) {
        RecordingViewTransform fullSource;
        fullSource.valid = true;
        originalFrame.gpuScene = presenter_->RequestRecordingFrame(
            cudaOriginalTexture_.Get(), originalFrame.width, originalFrame.height,
            fullSource, originalFrame.width, originalFrame.height, nullptr, 0,
            &poolExhausted,
            pipelineOrchestrator_->FenceInteropEnabled() ? presenter_->LastExternalSignal() : 0);
        if (!pipelineOrchestrator_->FenceInteropEnabled() && !presenter_->WaitForIdle()) return;
    }
    if (originalFrame.IsValid()) {
        // The manager retains an owned CPU/GPU lease; the caller may still
        // need its clean CPU pixels for the independent paired-photo action.
        if(recording)recordingManager_->AddOriginalFrame(originalFrame);
        SubmitLiveRecapOriginal(originalFrame);
        // The raw CUDA path has already processed this exact source. CPU
        // ingress is admitted before processing, so it stages only after a
        // successful scene build below; busy processing cannot replace the
        // pending source of a previously deferred scene.
        if (cudaOriginal && !MediaViewSelected())
            RetainOriginalForPresentation(presentedOriginalCache_, &originalFrame,
                LiveOriginalRetentionId(), cameraSessionId_, CameraOriginalRotationQuarterTurns(), cudaSceneViewRecipe_);
    } else if (poolExhausted && recording) {
        recordingManager_->NotifyRecordingPoolSkipped();
    } else if(recording) {
        recordingManager_->NotifyReadbackSkipped();
    }
    pipelineOrchestrator_->RecordStageSample(FrameTimingStage::RecordingClone,
        static_cast<float>(cloneTimer.nsecsElapsed()) * 1e-6f);
}

bool OkuFlowApp::ProcessFrameWithCuda(UINT width, UINT height) {
    cudaSubmissionBusy_ = false;
    const auto& stageRaw = cpuPipeline_.StageRaw();
    if (stageRaw.empty()) {
        qWarning() << "CUDA pipeline skipped: stage raw empty";
        return false;
    }

    if (!EnsureCudaSurface(width, height)) {
        // EnsureCudaSurface reports actual initialization attempts; suppressed
        // retries must remain quiet on the per-frame passthrough path.
        usingCudaLastFrame_ = false;
        return false;
    }

    ProcessingInput input{};
    input.hostPixels = stageRaw.data();
    input.hostStrideBytes = width * 4;
    input.pixelSizeBytes = static_cast<unsigned int>(sizeof(uint32_t));
    input.width = width;
    input.height = height;
    input.publishOriginalFrame =
        LiveRecapActive() || (recordingManager_ && recordingManager_->IsActive());
    // inputFormat 0 (BGRA): the CPU already converted and rotated, so
    // rotationQuarterTurns stays 0.

    return RunCudaPipeline(input, width, height);
}

// Feeds retained D3D11 BGRA textures or raw NV12/YUY2 camera frames straight
// to the CUDA pipeline. Conversion and rotation stay on the GPU and the
// per-frame CPU convert/rotate work is skipped entirely. Returns false
// whenever anything is off so the caller can use the CPU-converted BGRA path.
bool OkuFlowApp::TryProcessRawFrameWithCuda(MediaFrame& frame,
                                             CapturedFrame* originalFrame,
                                             CaptureGpuPending* outGpuCompletionPending) {
    cudaSubmissionBusy_ = false;
    if (outGpuCompletionPending) {
        *outGpuCompletionPending = CaptureGpuPending::None;
    }
    const bool isNv12 = IsEqualGUID(frame.subtype, MFVideoFormat_NV12);
    const bool isYuy2 = IsEqualGUID(frame.subtype, MFVideoFormat_YUY2);
    const bool isBgra =
        IsEqualGUID(frame.subtype, MFVideoFormat_ARGB32) ||
        IsEqualGUID(frame.subtype, MFVideoFormat_RGB32);
    if (!isNv12 && !isYuy2 &&
        !(isBgra && frame.IsGpuResident())) {
        return false;
    }

    const UINT width = frame.width;
    const UINT height = frame.height;
    if (width == 0 || height == 0 ||
        (frame.data.empty() && !frame.IsGpuResident())) {
        return false;
    }

    // Bottom-up CPU buffers require normalization, but a retained GPU texture
    // uses its own surface coordinates regardless of negotiated CPU pitch.
    if (!frame.IsGpuResident() && frame.stride < 0) {
        return false;
    }
    // Rotation happens on the GPU after conversion, so the interop surface and
    // every processing stage run at the post-rotation extent.
    const int turns = ((CameraOriginalRotationQuarterTurns() % 4) + 4) % 4;
    const UINT outWidth = ((turns & 1) != 0) ? height : width;
    const UINT outHeight = ((turns & 1) != 0) ? width : height;

    // Release the previous converted-texture lease only after its CUDA copy
    // event completes. Until then keep this exact next MF frame for retry;
    // neither conversion nor destination resizing may overtake that copy.
    if (cudaSurface_ && !cudaSurface_->PollCaptureCopy()) {
        if (cudaSurface_->IsFaulted()) {
            cudaPipelineAvailable_ = false;
            HandlePresenterFault();
        } else {
            if (outGpuCompletionPending) *outGpuCompletionPending = CaptureGpuPending::CudaCopy;
            ++startupLeaseRetryTicks_;
            if (recordingManager_) recordingManager_->NotifyCaptureGpuRetry();
        }
        return false;
    }

    // Startup validation has already materialized these BGRA pixels. Reuse
    // them through the existing normalized/rotated host-upload path instead
    // of converting the retained texture again and waiting on D3D11. Keep
    // this after PollCaptureCopy so a prior GPU-copy lease still guards reuse
    // and resizing. Empty-data steady-state frames retain the direct GPU rung.
    if (isBgra && !frame.data.empty()) {
        currentCaptureZeroCopyActive_ = false;
        return false;
    }

    if (!EnsureCudaSurface(outWidth, outHeight)) {
        usingCudaLastFrame_ = false;
        return false;
    }

    auto persistRung = [&](const QString& rung, const QString& reason) {
        if (captureZeroCopyStatusPersisted_ || currentCameraAccelerationKey_.isEmpty()) {
            return;
        }
        auto& acceleration =
            settingsController_->MutableSettings().cameraAcceleration[
                currentCameraAccelerationKey_];
        acceleration.lastRung = rung;
        acceleration.reason = reason;
        acceleration.decidedOn =
            QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        SavePersistentSettings();
        captureZeroCopyStatusPersisted_ = true;
        UpdateCameraAccelerationUi();
    };

    if (frame.IsGpuResident() && captureZeroCopyAvailable_) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> cudaTexture;
        std::shared_ptr<void> cudaTextureLease;
        QElapsedTimer captureHandoffTimer;
        captureHandoffTimer.start();
        const GpuFramePreparationResult preparation =
            mediaCapture_.PrepareGpuFrameForCuda(frame, cudaTexture, cudaTextureLease);
        pipelineOrchestrator_->RecordStageSample(
            FrameTimingStage::CaptureHandoff,
            static_cast<float>(captureHandoffTimer.nsecsElapsed()) * 1e-6f);
        if (preparation == GpuFramePreparationResult::Ready && cudaTexture) {
            captureHandoffPolicy_.RecordReady();
            ProcessingInput gpuInput{};
            gpuInput.width = width;
            gpuInput.height = height;
            gpuInput.inputFormat = isNv12 ? 1 : (isYuy2 ? 2 : 0);
            gpuInput.pixelSizeBytes = sizeof(std::uint32_t);
            gpuInput.rotationQuarterTurns = turns;
            gpuInput.d3d11Texture = cudaTexture.Get();
            gpuInput.d3d11TextureLease = std::move(cudaTextureLease);
            gpuInput.d3d11Subresource = 0;
            gpuInput.publishOriginalFrame =
                LiveRecapActive() || (recordingManager_ && recordingManager_->IsActive());
            if (RunCudaPipeline(gpuInput, outWidth, outHeight)) {
                currentCaptureZeroCopyActive_ = true;
                persistRung(
                    QStringLiteral("zeroCopy"),
                    QStringLiteral(
                        "Direct GPU camera texture transfer to CUDA is active."));
                processedFrameWidth_ = outWidth;
                processedFrameHeight_ = outHeight;
                usingCudaLastFrame_ = true;
                pendingSceneCaptureClock100ns_ = currentCameraCaptureClock100ns_;
                ++startupProcessedScenes_;
                if (originalFrame) AdmitOriginalFrame(*originalFrame, true);
                PresentLatestCudaScene(true, originalFrame);
                return true;
            }
            if (!cudaSurface_ ||
                !cudaSurface_->LastFailureWasCaptureInterop()) {
                return false;
            }
            captureZeroCopyFailureReason_ =
                QString::fromStdString(cudaSurface_->LastError());
        } else if (preparation == GpuFramePreparationResult::Retry) {
            ++startupQueryRetryTicks_;
            // Keep this exact retained MF frame alive and retry its pending
            // D3D11 query from a later event-loop turn. Using the next frame
            // here would pair the completed conversion with the wrong capture.
            if (recordingManager_) {
                recordingManager_->NotifyCaptureGpuRetry();
            }
            if (outGpuCompletionPending) {
                *outGpuCompletionPending = CaptureGpuPending::D3D11Query;
            }
            return false;
        } else {
            captureZeroCopyFailureReason_ =
                QStringLiteral(
                    "The camera GPU texture could not be converted for CUDA.");
        }

        if (preparation != GpuFramePreparationResult::Retry) {
            captureZeroCopyAvailable_ = false;
            currentCaptureZeroCopyActive_ = false;
            persistRung(
                QStringLiteral("acceleratedCopy"),
                QStringLiteral(
                    "GPU camera capture is active with the safe copy fallback. %1")
                    .arg(captureZeroCopyFailureReason_));
            qWarning() << "Zero-copy camera rung unavailable:"
                       << captureZeroCopyFailureReason_;
        }
    }

    if (frame.data.empty() && frame.IsGpuResident()) {
        if (recordingManager_) {
            recordingManager_->NotifyCaptureSafeCopyFallback();
        }
        const auto result = mediaCapture_.ReadbackGpuFrame(frame);
        if (result != GpuFrameReadbackResult::Ready) {
            if (result == GpuFrameReadbackResult::Pending && outGpuCompletionPending)
                *outGpuCompletionPending = CaptureGpuPending::Readback;
            return false;
        }
    }
    if (frame.data.empty()) {
        return false;
    }
    if (!isNv12 && !isYuy2) {
        // A GPU BGRA frame that reached a lower rung is already in the
        // CPU pipeline's native format after ReadbackGpuFrame().
        return false;
    }

    UINT stride = static_cast<UINT>(frame.stride);
    const uint8_t* plane2 = nullptr;
    UINT plane2Stride = 0;
    if (isNv12) {
        stride = std::max(stride, width);
        const size_t yBytes = static_cast<size_t>(stride) * height;
        const size_t uvBytes =
            static_cast<size_t>(stride) * ((height + 1) / 2);
        if (frame.dataSize < yBytes + uvBytes) {
            return false;
        }
        plane2 = frame.data.data() + yBytes;
        plane2Stride = stride;
    } else {
        stride = std::max(stride, width * 2);
        if (frame.dataSize < static_cast<size_t>(stride) * height) {
            return false;
        }
    }

    ProcessingInput hostInput{};
    hostInput.hostPixels = frame.data.data();
    hostInput.hostStrideBytes = stride;
    hostInput.pixelSizeBytes = isNv12 ? 1u : 2u;
    hostInput.width = width;
    hostInput.height = height;
    hostInput.inputFormat = isNv12 ? 1 : 2;
    hostInput.yuvColor = frame.yuvColor;
    hostInput.hostPlane2 = plane2;
    hostInput.hostPlane2StrideBytes = plane2Stride;
    hostInput.rotationQuarterTurns = turns;
    hostInput.publishOriginalFrame =
        LiveRecapActive() || (recordingManager_ && recordingManager_->IsActive());

    if (!RunCudaPipeline(hostInput, outWidth, outHeight)) {
        if (cudaSubmissionBusy_) return false;
        if (!rawCudaPathWarned_) {
            qWarning() << "GPU raw-format path failed; falling back to CPU conversion for"
                       << (isNv12 ? "NV12" : "YUY2") << "frames";
            rawCudaPathWarned_ = true;
        }
        return false;
    }

    currentCaptureZeroCopyActive_ = false;
    if (currentCaptureAccelerated_) {
        persistRung(
            QStringLiteral("acceleratedCopy"),
            captureZeroCopyFailureReason_.isEmpty()
                ? QStringLiteral(
                      "GPU camera capture is active with the safe copy fallback.")
                : captureZeroCopyFailureReason_);
    }
    processedFrameWidth_ = outWidth;
    processedFrameHeight_ = outHeight;
    usingCudaLastFrame_ = true;
    pendingSceneCaptureClock100ns_ = currentCameraCaptureClock100ns_;
    ++startupProcessedScenes_;
    if (originalFrame) AdmitOriginalFrame(*originalFrame, true);
    PresentLatestCudaScene(true, originalFrame);
    return true;
}

ProcessingSettings OkuFlowApp::BuildProcessingSettings(UINT width, UINT height, UINT cacheWidth,
                                                         UINT cacheHeight, std::uint64_t frameSequence) const {
    ProcessingSettings settings{};
    if (controlService_) {
        const auto stamp = controlService_->Stamp();
        settings.controlFrame = {stamp.sourceEpoch,stamp.processingVersion,stamp.viewVersion,
            stamp.geometryEpoch,frameSequence,
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()};
    }
    settings.enableBlackWhite = blackWhiteEnabled_;
    settings.blackWhiteThreshold = blackWhiteThreshold_;
    // Viewport zoom is a presentation transform. Stateful CUDA stages process
    // each camera frame once at full-scene geometry.
    settings.enableZoom = false;
    // Supply viewing geometry for zoom-aware stabilization and the
    // camera-clock SuperRes ROI without applying zoom to the full scene.
    settings.zoomAmount = zoomEnabled_ && pipelineOrchestrator_->ViewportFitMode() ==
        settings::ViewportFitModeSetting::Fill ? zoomAmount_ : 1.0f;
    settings.zoomCenterX = zoomCenterX_;
    settings.zoomCenterY = zoomCenterY_;
    settings.enableBlur = blurEnabled_;
    settings.blurRadius = std::max(blurRadius_, 0);
    settings.blurSigma = blurSigma_;
    settings.drawFocusMarker = false;
    settings.enableSpatialSharpen = spatialSharpenEnabled_;
    settings.spatialUpscaler = spatialUpscaler_;
    settings.spatialSharpness = spatialSharpness_;
    settings.spatialViewportWidth = presenter_ ? presenter_->ViewportWidth() : width;
    settings.spatialViewportHeight = presenter_ ? presenter_->ViewportHeight() : height;
    settings.spatialViewTransform = ComputeViewTransform(
        width, height,
        settings.spatialViewportWidth, settings.spatialViewportHeight,
        settings.zoomAmount, settings.zoomCenterX, settings.zoomCenterY,
        pipelineOrchestrator_->ViewportFitMode() == settings::ViewportFitModeSetting::Fit
            ? ViewportFitMode::kFit : ViewportFitMode::kFill);
    settings.stagingFormat = cudaBufferFormat_;
    settings.enableTemporalSmoothing = temporalSmoothEnabled_;
    settings.temporalSmoothingAlpha = temporalSmoothAlpha_;
    settings.enableStabilization = stabilizationEnabled_;
    settings.enableBumpHold = stabilizationEnabled_ && bumpHoldEnabled_;
    if (displayColorScheme_.id == QStringLiteral("normal")) {
        settings.displayColorTransform = DisplayColorTransform::kNone;
    } else if (displayColorScheme_.id == QStringLiteral("inverted")) {
        settings.displayColorTransform = DisplayColorTransform::kInvert;
    } else {
        settings.displayColorTransform = DisplayColorTransform::kLumaLut;
    }
    settings.displayColorLut = displayColorLut_.data();
    settings.displayColorLutGeneration = displayColorLutGeneration_;
    settings.textForegroundBgra = color_schemes::TextForegroundBgra(displayColorScheme_);
    settings.textBackgroundBgra = color_schemes::TextBackgroundBgra(displayColorScheme_);
    settings.contrast = contrast_;
    settings.brightness = brightness_;
    settings.enableKeystone = keystoneEnabled_;
    settings.enableAutoContrast = autoContrastEnabled_;
    settings.autoContrastStrength = autoContrastStrength_;
    settings.enableAutoTextClarity = autoTextClarityEnabled_;
    settings.enableBackgroundFlatten = backgroundFlattenEnabled_;
    settings.backgroundFlattenStrength = backgroundFlattenStrength_;
    settings.enableAdaptiveBinarization = adaptiveBinarizationEnabled_;
    settings.sauvolaStrength = sauvolaStrength_;
    settings.binarizationSoftness = binarizationSoftness_;
    settings.textPolarityMode = textPolarityMode_;
    settings.strokeWeight = strokeWeight_;
    settings.enableSmartSharpen = smartSharpenEnabled_;
    settings.smartSharpenStrength = smartSharpenStrength_;
    settings.enableClahe = claheEnabled_;
    settings.claheClipLimit = claheClipLimit_;
    settings.enableTwoColorText = twoColorTextEnabled_;
    settings.enableTextHysteresis = textHysteresisEnabled_;
    settings.textHysteresisStrength = textHysteresisStrength_;
    settings.enableSelectiveSharpen = selectiveSharpenEnabled_;
    settings.enableFocusDetection = focusDetectionEnabled_;
    settings.focusThreshold = focusThreshold_;
    settings.enableGlareSuppression = glareSuppressionEnabled_;
    settings.glareSuppressionStrength = glareSuppressionStrength_;
    settings.enableMlSuperRes = mlTextSuperResolutionEnabled_;
    settings.deferMlSuperResForInteraction =
        pipelineOrchestrator_->IsViewportInteractionActive();
    settings.mlSuperResStrength = mlTextSuperResolutionStrength_;
    settings.mlSuperResUltra1440p = mlTextSuperResolutionUltra1440p_;
    if (settings.enableMlSuperRes && !settings.mlSuperResUltra1440p &&
        settings.zoomAmount >= 1.33f) {
        settings.spatialViewTransform = CanonicalizeSuperResViewTransform(
            settings.spatialViewTransform, width, height,
            cacheWidth, cacheHeight, settings.zoomAmount);
    }
    settings.ApplyTextClarityMaster();
    return settings;
}

// Shared tail of the CUDA path: builds ProcessingSettings from the live UI
// state, runs ProcessFrame with the fence dance, and presents the result.
// The interop surface must already exist at presentWidth x presentHeight.
bool OkuFlowApp::RunCudaPipeline(const ProcessingInput& input, UINT presentWidth, UINT presentHeight) {
    cudaSubmissionBusy_ = false;
    if (!cudaSurface_) {
        qWarning() << "CUDA pipeline disabled: surface not available";
        usingCudaLastFrame_ = false;
        return false;
    }

    ProcessingSettings settings = BuildProcessingSettings(presentWidth, presentHeight,
        cudaSuperResWidth_, cudaSuperResHeight_, currentCameraFrameSequence_);
    const bool hiddenLive = MediaViewSelected();
    if (hiddenLive) {
        // The selected file/held scene has its own effects cache. A camera
        // consumer here needs only conversion/orientation and Original output.
        settings = ProcessingSettings{};
        settings.stagingFormat = cudaBufferFormat_;
    }

    // The presenter owns reservations and queue dependencies for both APIs.
    FenceSyncParams cudaSyncParams{};
    if (pipelineOrchestrator_->FenceInteropEnabled()) {
        const auto waitValue = presenter_->LastGraphicsSignal();
        const auto signalValue = presenter_->ReserveExternalSignal();
        if (!signalValue) { HandlePresenterFault(); return false; }
        cudaSyncParams.enable = true;
        // Async readbacks copy from the shared texture on the graphics queue;
        // CUDA must not write the next frame until both the present and the
        // newest readback copy have retired (GPU-side wait only).
        cudaSyncParams.waitValue = waitValue;
        cudaSyncParams.signalValue = signalValue;
    }

    QElapsedTimer cudaSubmissionTimer;
    cudaSubmissionTimer.start();
    ProcessingInput stampedInput = input;
    stampedInput.cameraEpoch = cameraSessionId_;
    stampedInput.frameSequence = currentCameraFrameSequence_;
    stampedInput.settingsGeneration = cudaProcessingGeneration_;
#if OKUFLOW_ENABLE_CUDA
    cudaSurface_->EnableUctAnalysis(!hiddenLive && ultraClearText_ && ultraClearText_->IsEnabled());
    cudaSurface_->SetUctCompletionCaptureTicket(!hiddenLive && ultraClearText_
        ? ultraClearText_->CompletionProbeTicket(stampedInput.cameraEpoch, stampedInput.frameSequence) : 0);
#endif
    if (!cudaSurface_->ProcessFrame(stampedInput, settings, cudaSyncParams)) {
        pipelineOrchestrator_->RecordStageSample(
            FrameTimingStage::CudaSubmission,
            static_cast<float>(cudaSubmissionTimer.nsecsElapsed()) * 1e-6f);
        if (cudaSurface_->LastFailureWasBusy()) {
            cudaSubmissionBusy_ = true;
            // Admission queued nothing, so only the unused fence reservation
            // is canceled. Keep the last scene and all failure policy intact.
            if (cudaSyncParams.enable &&
                !presenter_->CancelExternalSignal(cudaSyncParams.signalValue)) {
                cudaSubmissionBusy_ = false;
                HandlePresenterFault();
            }
            return false;
        }
        if (cudaSurface_->IsFaulted()) {
            HandlePresenterFault();
            return false;
        }
        // A failed enqueue can leave earlier stream work in flight without
        // its promised signal. Retire it before cancelling the reservation;
        // unknown completion leaves the reservation and backing quarantined.
        if (!cudaSurface_->WaitForIdle()) {
            HandlePresenterFault();
            return false;
        }
        if (cudaSyncParams.enable) {
            if (!presenter_->CancelExternalSignal(cudaSyncParams.signalValue)) {
                HandlePresenterFault();
                return false;
            }
        }
        if (input.d3d11Texture &&
            cudaSurface_->LastFailureWasCaptureInterop()) {
            // This failure belongs only to the zero-copy top rung. Keep the
            // CUDA scene/pipeline alive so the caller can read this retained
            // texture back and retry through the accelerated-copy rung.
            usingCudaLastFrame_ = false;
            return false;
        }
        cudaPipelineAvailable_ = false;
        UpdateKeystoneTrackingUi();
        qWarning() << "CUDA pipeline processing failed, falling back to CPU";
        HandleCudaProcessingFailure();
        usingCudaLastFrame_ = false;
        cudaSceneReady_ = false;
        return false;
    }
    pipelineOrchestrator_->RecordStageSample(
        FrameTimingStage::CudaSubmission,
        static_cast<float>(cudaSubmissionTimer.nsecsElapsed()) * 1e-6f);
    pipelineOrchestrator_->ResetCudaFailures();

    if (cudaSyncParams.enable) {
        if (!presenter_->CommitExternalSignal(cudaSyncParams.signalValue)) {
            HandlePresenterFault(); return false;
        }
    }

    asyncSuperResPresentPending_ = false; // a new exact base scene supersedes enhancement
    // Stamp only the successfully admitted scene. A newer requested recipe,
    // failed upload or deferred presentation cannot rewrite displayed authority.
    const auto textStages = settings.TextClarityStages();
    cudaSceneViewRecipe_ = {
        !settings.enableBlur && !settings.enableSpatialSharpen &&
            !settings.enableTemporalSmoothing && !settings.enableStabilization &&
            !settings.enableBumpHold && !settings.enableKeystone && !settings.enableAutoContrast &&
            !textStages.background && !textStages.adaptive && !textStages.smartSharpen &&
            !textStages.clahe && !textStages.twoColor && !textStages.hysteresis &&
            !textStages.selectiveSharpen && !textStages.glare,
        settings.enableBlackWhite,
        settings.enableBlackWhite ? settings.blackWhiteThreshold : 0.5f,
        static_cast<int>(settings.displayColorTransform),
        settings.displayColorTransform == DisplayColorTransform::kLumaLut ? settings.displayColorLutGeneration : 0,
        settings.contrast, settings.brightness};
    cudaPipelineAvailable_ = true;
    UpdateKeystoneTrackingUi();
    usingCudaLastFrame_ = true;
    cudaSceneReady_ = true;
    // Ultra Clear Text provenance: exactly what this admitted scene was built
    // with. Busy/failed submissions above keep the previous snapshot, so
    // re-presents of the cached texture never borrow a newer frame/setting.
    if (!hiddenLive) {
        UctSceneSettings applied = UltraClearTextRequest();
        applied.keystone = settings.enableKeystone;
        applied.stabilization = settings.enableStabilization;
        ++annotationSceneRevision_;
        // Extra Stable remains a displayed composite for annotations, but UCT
        // supports it through each capture's hold record (heldFrames).
        uctProvenance_.OnCudaSceneProcessed(
            applied, presentWidth, presentHeight, currentCameraFrameSequence_,
            settings.enableTemporalSmoothing || (settings.enableStabilization && settings.enableBumpHold),
            false, settings.enableStabilization && settings.enableBumpHold);
    }
    if (!hiddenLive && controlTarget_) controlTarget_->FrameProcessed();
    // CPU pixels belong to the last CPU presentation, not this GPU scene.
    if (!hiddenLive) {
        presentationBuffer_.clear();
        presentationWidth_ = 0;
        presentationHeight_ = 0;
    }
    if (!hiddenLive) pipelineOrchestrator_->MarkSceneDirty();
    return true;
}

void OkuFlowApp::PresentLatestCudaScene(bool newCameraFrame,
                                         CapturedFrame* originalFrame) {
    if (MediaViewSelected()) {
        PresentMediaView();
        return;
    }
    if (!cudaSceneReady_ || !cudaSharedTexture_ || !presenter_ ||
        !presenter_->IsInitialized() ||
        processedFrameWidth_ == 0 || processedFrameHeight_ == 0) {
        return;
    }

    // Without external semaphore support, asynchronous cache publication
    // retires via a nonblocking stream poll before any graphics read begins.
    if (asyncSuperResPresentPending_) {
        if (!cudaSurface_ || !cudaSurface_->PollIdle()) {
            pipelineOrchestrator_->MarkSceneDirty();
            return;
        }
        asyncSuperResPresentPending_ = false;
    }
    const UINT viewportWidth = presenter_->ViewportWidth();
    const UINT viewportHeight = presenter_->ViewportHeight();
    ViewTransform transform =
        ComputeViewTransform(processedFrameWidth_,
                             processedFrameHeight_,
                             viewportWidth,
                             viewportHeight,
                             zoomEnabled_ ? zoomAmount_ : 1.0f,
                             zoomCenterX_,
                             zoomCenterY_,
                             pipelineOrchestrator_->ViewportFitMode() ==
                                     settings::ViewportFitModeSetting::Fit
                                 ? ViewportFitMode::kFit
                                 : ViewportFitMode::kFill);
    if (!transform.valid) {
        return;
    }
    if (mlTextSuperResolutionEnabled_ && !mlTextSuperResolutionUltra1440p_ &&
        zoomEnabled_ && zoomAmount_ >= 1.33f &&
        pipelineOrchestrator_->ViewportFitMode() == settings::ViewportFitModeSetting::Fill) {
        transform = CanonicalizeSuperResViewTransform(
            transform, processedFrameWidth_, processedFrameHeight_,
            cudaSuperResWidth_, cudaSuperResHeight_, zoomAmount_);
    }
    const ViewTransform annotationTransform = transform;
    if (mainWindow_) {
        mainWindow_->setAnnotationViewTransform(annotationTransform);
    }
    // Ultra Clear Text reprojects cached words on this presentation clock and
    // at most asks for one more asynchronous copy of the presented viewport.
    UctFrameContext uctContext = UltraClearTextContext(
        true, annotationTransform, viewportWidth, viewportHeight);

    ID3D12Resource* presentationTexture = cudaSharedTexture_.Get();
    UINT presentationSourceWidth = processedFrameWidth_;
    UINT presentationSourceHeight = processedFrameHeight_;
    float presentationFocusX = zoomCenterX_;
    float presentationFocusY = zoomCenterY_;
    const SuperResRoiMetadata superResRoi =
        cudaSurface_ ? cudaSurface_->SuperResRoi() : SuperResRoiMetadata{};
    const NormalizedSourceRect roiRect{
        superResRoi.sourceX,
        superResRoi.sourceY,
        superResRoi.sourceWidth,
        superResRoi.sourceHeight};
    ViewTransform roiTransform;
    bool presentingSuperRes = false;
    if (superResRoi.valid && cudaSuperResTexture_ &&
        RemapViewTransformToSourceRect(transform, roiRect, roiTransform)) {
        transform = roiTransform;
        presentationFocusX =
            (zoomCenterX_ - superResRoi.sourceX) /
            superResRoi.sourceWidth;
        presentationFocusY =
            (zoomCenterY_ - superResRoi.sourceY) /
            superResRoi.sourceHeight;
        // Spatial caches can occupy a bounded subrectangle of the shared
        // allocation. Normalize sampling against that allocation's extent.
        const float cacheFractionX = static_cast<float>(superResRoi.outputWidth) /
                                     static_cast<float>(cudaSuperResWidth_);
        const float cacheFractionY = static_cast<float>(superResRoi.outputHeight) /
                                     static_cast<float>(cudaSuperResHeight_);
        transform.sourceX *= cacheFractionX;
        transform.sourceY *= cacheFractionY;
        transform.sourceWidth *= cacheFractionX;
        transform.sourceHeight *= cacheFractionY;
        presentationFocusX *= cacheFractionX;
        presentationFocusY *= cacheFractionY;
        presentationTexture = cudaSuperResTexture_.Get();
        presentationSourceWidth = cudaSuperResWidth_;
        presentationSourceHeight = cudaSuperResHeight_;
        presentingSuperRes = cudaSurface_->IsSuperResActive();
    }
    // An asynchronous enhancement changes the displayed image even when the
    // camera frame/geometry did not change. Revoke older OCR/readback tickets.
    uctContext.geometry.neuralEnhancement = presentingSuperRes;
    auto uctAnalysisContext=uctContext;
    uctAnalysisContext.geometry.neuralEnhancement=false; // analysis precedes neural appearance
#if OKUFLOW_ENABLE_CUDA
    if (ultraClearText_) ultraClearText_->OnAnalysisHealth(cudaSurface_->UctAnalysisFailed());
#endif
    const bool uctWanted = ultraClearText_ && ultraClearText_->OnPresented(uctAnalysisContext);
    presentationFocusX = std::clamp(presentationFocusX, 0.0f, 1.0f);
    presentationFocusY = std::clamp(presentationFocusY, 0.0f, 1.0f);

    if (pendingPhotoReadbackId_ != 0 &&
        pendingPhotoReadbackTimer_.isValid() &&
        pendingPhotoReadbackTimer_.elapsed() > 1000) {
        // Resize drops old-dimension presenter readbacks by contract. Retry a
        // photo whose request never returned instead of leaving capture stuck.
        pendingPhotoReadbackId_ = 0;
        pendingPhotoOriginal_ = {};
        pendingPhotoOverlays_ = {};
        pendingPhotoReadbackTimer_.invalidate();
        photoCapturePending_ = true;
    }
    ExpireAnnotationReadback();
    if (pendingOnDemandReadbackId_ != 0 &&
        pendingOnDemandReadbackTimer_.isValid() &&
        pendingOnDemandReadbackTimer_.elapsed() > 1000) {
        pendingOnDemandReadbackId_ = 0;
        pendingOnDemandReadbackTimer_.invalidate();
        pipelineOrchestrator_->MarkViewportDirty();
    }
    if (pendingAssistantFrameReadbackId_ != 0 &&
        pendingAssistantFrameReadbackTimer_.isValid() &&
        pendingAssistantFrameReadbackTimer_.elapsed() > 1000) {
        pendingAssistantFrameReadbackId_ = 0;
        pendingAssistantFrameReadbackTimer_.invalidate();
        pipelineOrchestrator_->MarkViewportDirty();
    }
    const bool assistiveWanted =
        newCameraFrame && assistiveManager_->WantsPeriodicReadback(debugViewEnabled_);
    const bool photoWanted =
        newCameraFrame && photoCapturePending_ &&
        originalFrame && originalFrame->HasCpuPixels();
    const AnnotationGpuPresentation annotationPresentation{presentationTexture,
        presentationSourceWidth, presentationSourceHeight, transform,
        presentingSuperRes, focusMarkerEnabled_, presentationFocusX, presentationFocusY};
    if (!annotationCaptureQueue_.empty() &&
        (!AnnotationFrameMatches(uctContext) || !AnnotationGpuPresentationMatches(annotationPresentation))) {
        annotationCaptureQueue_.clear();
        ShowStatusMessage(QStringLiteral("Annotated view not saved: the viewport was unavailable."));
    }
    const bool annotationWanted = pendingAnnotationReadbackId_ == 0 &&
        !annotationCaptureQueue_.empty();
    const bool onDemandAssistiveWanted =
        pendingOnDemandReadbackId_ == 0 &&
        pendingOnDemandAnalysis_;
    const bool assistantFrameWanted =
        pendingAssistantFrameReadbackId_ == 0 &&
        pendingAssistantFramePrompt_.has_value();
    auto observationFrame = controlTarget_ ? controlTarget_->PresentedFrame(annotationTransform,
        QSize(processedFrameWidth_,processedFrameHeight_),QSize(viewportWidth,viewportHeight)) : agent::ObservationFrame{};
    observationFrame.diagnostics["enhancement"] = QJsonObject{
        {"kind",presentingSuperRes ? "maxine" : presentationTexture == cudaSuperResTexture_.Get() ? "spatial" : "base"},
        {"cacheGeneration",static_cast<qint64>(superResRoi.generation)},
        {"cameraEpoch",static_cast<qint64>(cameraSessionId_)},
        {"frameSequence",static_cast<qint64>(uctContext.frameSeq)}};
    const bool observationWanted = controlTarget_ && controlTarget_->WantsObservationReadback(observationFrame);

    FenceSyncParams presentSync{};
    if (pipelineOrchestrator_->FenceInteropEnabled()) {
        presentSync.enable = true;
        presentSync.waitValue =
            presenter_->LastExternalSignal();
    }
    ViewportPresentationOptions presentationOptions{};
    presentationOptions.drawFocusMarker = focusMarkerEnabled_;
    presentationOptions.focusX = presentationFocusX;
    presentationOptions.focusY = presentationFocusY;
    presentationOptions.requestReadback =
        assistiveWanted || photoWanted || annotationWanted ||
        onDemandAssistiveWanted || assistantFrameWanted || observationWanted;
    UINT64 readbackRequestId = 0;
    QElapsedTimer presentationTimer;
    presentationTimer.start();
    const bool presented = presenter_->PresentSceneTexture(
        presentationTexture,
        presentationSourceWidth,
        presentationSourceHeight,
        transform,
        presentSync.enable ? &presentSync : nullptr,
        &presentationOptions,
        &readbackRequestId);
    pipelineOrchestrator_->RecordStageSample(
        FrameTimingStage::Presentation,
        static_cast<float>(presentationTimer.nsecsElapsed()) * 1e-6f);
    if (!presented) {
        pipelineOrchestrator_->MarkViewportDirty();
        if (ultraClearText_) {
            if (!presenter_->IsFaulted() && presenter_->NeedsScenePresent())
                ultraClearText_->OnPresentationDeferred();
            else
                ultraClearText_->OnPresentationFailed();
        }
        if (presenter_->IsFaulted()) {
            HandlePresenterFault();
            return;
        }
    }
    if (presented) {
        ApplyUltraClearTextDisplayColors(cudaSceneViewRecipe_.colorTransform,
                                        cudaSceneViewRecipe_.colorLutGeneration);
        if (ultraClearText_) {
            ultraClearText_->OnPresentationSucceeded();
        }
        lastAnnotationPresentation_ = uctContext;
        presentedOriginalCache_.Presented(cameraSessionId_, uctContext.frameSeq, annotationTransform,
            presentationTexture == cudaSharedTexture_.Get() &&
            !focusMarkerEnabled_,
            pipelineOrchestrator_->ViewportFitMode() == settings::ViewportFitModeSetting::Fit
                ? ViewportFitMode::kFit : ViewportFitMode::kFill,
            zoomEnabled_ && zoomAmount_ <= kWholeSourceZoom);
        lastAnnotationGpuPresentation_ = annotationPresentation;
        lastAnnotationPresentation_->cameraActive = true;
        lastAnnotationSceneRevision_ = annotationSceneRevision_;
        RetainPresentedCameraScene(uctContext.geometry.settings.sourceEpoch,uctContext.frameSeq,pendingSceneCaptureClock100ns_,
            presentationTexture,presentationSourceWidth,presentationSourceHeight,transform,nullptr,superResRoi.generation,
            presentationOptions.drawFocusMarker,presentationOptions.focusX,presentationOptions.focusY);
        annotationPresentationCuda_ = true;
        cameraIntent_.MarkFirstFrame(startingCameraIntentGeneration_);
        if (controlTarget_) controlTarget_->FramePresented(observationFrame);
        cameraFramePresented_ = true;
        ++cameraFramesPresented_;
        RecordStartupFirstPresent();
        if (pendingSceneCaptureClock100ns_) {
            pipelineOrchestrator_->RecordCaptureToPresentSample(
                MeasureCaptureToPresentLatency(*pendingSceneCaptureClock100ns_));
            pendingSceneCaptureClock100ns_.reset();
        }
    }
    if (uctWanted && presented) {
#if OKUFLOW_ENABLE_CUDA
        auto analysis=cudaSurface_->TakeUctAnalysis();
        if(analysis && analysis->processingGeneration==cudaProcessingGeneration_ &&
            analysis->frameSequence==uctContext.frameSeq)
            ultraClearText_->OnDeviceScene(uctAnalysisContext,std::move(analysis));
#endif
    }
    if (readbackRequestId != 0) {
        if (observationWanted) controlTarget_->ObservationReadbackSubmitted(readbackRequestId,observationFrame);
        if (photoWanted) {
            if (controlTarget_) controlTarget_->PhotoState(photoOperationId_,agent::OperationState::Readback);
            pendingPhotoReadbackId_ = readbackRequestId;
            pendingPhotoOriginal_ = *originalFrame;
            pendingPhotoOverlays_ = CaptureViewOverlays(uctContext.transform);
            pendingPhotoReadbackTimer_.restart();
            photoCapturePending_ = false;
        }
        if (annotationWanted && presented) {
            activeAnnotationCapture_ =
                std::move(annotationCaptureQueue_.front());
            annotationCaptureQueue_.pop_front();
            pendingAnnotationReadbackId_ = readbackRequestId;
            pendingAnnotationReadbackTimer_.restart();
        }
        if (onDemandAssistiveWanted) {
            pendingOnDemandReadbackId_ = readbackRequestId;
            pendingOnDemandReadbackTimer_.restart();
        }
        if (assistantFrameWanted) {
            pendingAssistantFrameReadbackId_ = readbackRequestId;
            pendingAssistantFrameReadbackTimer_.restart();
        }
    } else if (presentationOptions.requestReadback) {
        // The four-slot readback ring was temporarily full. Keep the viewport
        // dirty so user-triggered requests retry instead of blocking.
        pipelineOrchestrator_->MarkViewportDirty();
    }

    if (presented) {
        pipelineOrchestrator_->MarkViewportPresented();
        superResPresentedLastFrame_ = presentingSuperRes;
        if (presentationOptions.requestReadback && readbackRequestId == 0)
            pipelineOrchestrator_->MarkViewportDirty();
    }

    if (newCameraFrame) {
        UpdateProcessingStatusLabel();
    }
}

// Drain completed asynchronous viewport copies for photos and assistive
// analysis. Original GPU admission owns a fenced full-source clone and does
// not consume this CPU readback ring.
void OkuFlowApp::RetirePendingMediaHoldReadback() {
    if (mediaHoldReadbackId_ != 0) {
        // The presenter admits at most one owned Original copy outstanding,
        // including canceled copies. Retain its exact id until it drains.
        if (retiredMediaHoldReadbackId_ == 0 || retiredMediaHoldReadbackId_ == mediaHoldReadbackId_) {
            retiredMediaHoldReadbackId_ = mediaHoldReadbackId_;
            mediaHoldReadbackId_ = 0;
            mediaHoldReadbackRetired_ = false;
        } else {
            // A resize may drop an older completed ring receipt before the
            // discard is observed. Keep a second bounded id in the active
            // slot, discard-only, rather than forgetting either provenance.
            // It blocks another hold until its own completion.
            mediaHoldReadbackRetired_ = true;
        }
    }
    mediaHoldReadbackTimer_.invalidate();
}

bool OkuFlowApp::DiscardRetiredMediaHoldReadback(UINT64 requestId) {
    if (requestId == 0) return false;
    if (requestId == retiredMediaHoldReadbackId_) {
        retiredMediaHoldReadbackId_ = 0;
        return true;
    }
    if (mediaHoldReadbackRetired_ && requestId == mediaHoldReadbackId_) {
        mediaHoldReadbackId_ = 0;
        mediaHoldReadbackRetired_ = false;
        return true;
    }
    return false;
}

void OkuFlowApp::DrainCompletedGpuReadbacks() {
    if (!presenter_) {
        return;
    }

    UINT readbackWidth = 0;
    UINT readbackHeight = 0;
    UINT64 requestId = 0;
    while (presenter_->TryGetCompletedReadback(asyncReadbackBuffer_,
                                               readbackWidth,
                                               readbackHeight,
                                               &requestId)) {
        if (ConsumeVideoGpuReadback(requestId,asyncReadbackBuffer_,readbackWidth,readbackHeight)) continue;
        if (DiscardRetiredMediaHoldReadback(requestId)) continue;
        if (requestId == mediaHoldReadbackId_) {
            mediaHoldReadbackId_ = 0;
            mediaHoldReadbackRetired_ = false;
            mediaHoldReadbackTimer_.invalidate();
            AcceptLiveMediaHold(std::move(asyncReadbackBuffer_), readbackWidth,
                readbackHeight, mediaHoldFrameSeq_, mediaHoldCaptureClock100ns_);
            // This was a full clean source copy, not a presented viewport or
            // an assistive/observation request. Never route it to those consumers.
            continue;
        }
        if (controlTarget_) controlTarget_->ConsumeObservationReadback(requestId,QImage(asyncReadbackBuffer_.data(),
            readbackWidth,readbackHeight,readbackWidth*4,QImage::Format_ARGB32));
        if (requestId == pendingPhotoReadbackId_ &&
            pendingPhotoOriginal_.HasCpuPixels()) {
            SaveCapturedPhotoPair(asyncReadbackBuffer_.data(),
                                  readbackWidth,
                                  readbackHeight,
                                  pendingPhotoOriginal_);
            pendingPhotoReadbackId_ = 0;
            pendingPhotoOriginal_ = {};
            pendingPhotoReadbackTimer_.invalidate();
        }
        if (requestId == pendingAnnotationReadbackId_ &&
            activeAnnotationCapture_) {
            SaveAnnotationSnapshot(asyncReadbackBuffer_.data(),
                                   readbackWidth,
                                   readbackHeight,
                                   activeAnnotationCapture_->strokes,
                                   activeAnnotationCapture_->transform,
                                   activeAnnotationCapture_->text,
                                   activeAnnotationCapture_->heading);
            pendingAnnotationReadbackId_ = 0;
            pendingAnnotationReadbackTimer_.invalidate();
            activeAnnotationCapture_.reset();
            if (!annotationCaptureQueue_.empty()) {
                pipelineOrchestrator_->MarkViewportDirty();
            }
        }
        if (pendingOnDemandAnalysis_ && pendingOnDemandReadbackId_ != 0 &&
            requestId == pendingOnDemandReadbackId_) {
            const bool readText = pendingOnDemandReadText_;
            pendingOnDemandAnalysis_ = false;
            ++assistantCaptureGeneration_;
            pendingOnDemandReadText_ = false;
            pendingOnDemandReadbackId_ = 0;
            pendingOnDemandReadbackTimer_.invalidate();
            assistiveManager_->Runtime().SubmitFrameForced(
                asyncReadbackBuffer_.data(),
                static_cast<int>(readbackWidth),
                static_cast<int>(readbackHeight),
                readText);
            if (mainWindow_) {
                mainWindow_->setExplainBusy(assistiveManager_->Runtime().IsBusy() &&
                                            !assistantResponseOpen_ &&
                                            !pendingAssistantFramePrompt_);
            }
        }
        if (requestId == pendingAssistantFrameReadbackId_ &&
            pendingAssistantFramePrompt_) {
            const PendingAssistantFramePrompt prompt =
                std::move(*pendingAssistantFramePrompt_);
            pendingAssistantFramePrompt_.reset();
            ++assistantCaptureGeneration_;
            pendingAssistantFrameReadbackId_ = 0;
            pendingAssistantFrameReadbackTimer_.invalidate();
            DispatchAssistantPrompt(
                prompt.prompt,
                prompt.clearAdvancedEditor,
                asyncReadbackBuffer_.data(),
                static_cast<int>(readbackWidth),
                static_cast<int>(readbackHeight),
                true);
        }
        const bool focusGateEnabled = autoTextClarityEnabled_;
        const bool focusAcceptable =
            !focusGateEnabled || !cudaSurface_ ||
            cudaSurface_->IsFocusAcceptable(focusThreshold_);
        if (!MediaViewSelected()) {
            assistiveManager_->MaybeRequestAnalysis(asyncReadbackBuffer_.data(),
                                                     readbackWidth,
                                                     readbackHeight,
                                                     debugViewEnabled_,
                                                     focusGateEnabled,
                                                     focusAcceptable);
        }
        // Last consumer: Ultra Clear Text takes the pixels by swapping the
        // vector with a recycled one, so no 4K copy happens on this thread.
        if (ultraClearText_ && ultraClearText_->OwnsReadback(requestId)) {
            ultraClearText_->OnReadbackCompleted(
                requestId, asyncReadbackBuffer_, static_cast<int>(readbackWidth),
                static_cast<int>(readbackHeight), static_cast<int>(readbackWidth * 4));
        }
    }
    PollSelectedVideoSave();
    if (mediaHoldReadbackId_ != 0 && mediaHoldReadbackTimer_.isValid() &&
        mediaHoldReadbackTimer_.elapsed() > 1000) {
        RetirePendingMediaHoldReadback();
        AcceptLiveMediaHold({}, 0, 0, mediaHoldFrameSeq_, mediaHoldCaptureClock100ns_);
        ShowStatusMessage(QStringLiteral("Pause unavailable: the displayed frame could not be retained."));
    }
}

bool OkuFlowApp::CaptureLiveForMediaHold() {
    if (MediaViewSelected() || mediaHoldReadbackId_ != 0 || !cameraFramePresented_) return false;
    if(presentedCameraScene_ && presentedCameraScene_->epoch==cameraSessionId_) {
        const auto& scene=*presentedCameraScene_;
        if(scene.captureClock100ns<0)return false;
        mediaHoldFrameSeq_=scene.sequence;mediaHoldCaptureClock100ns_=scene.captureClock100ns;
        mediaHoldViewTransform_=scene.transform;mediaHoldCameraRotation_=CameraOriginalRotationQuarterTurns();
        // Intent belongs to these successfully presented pixels, not to a
        // newer requested Fit/zoom change whose presentation was deferred.
        mediaHoldFitMode_=scene.fitMode;mediaHoldWholeSource_=scene.wholeSource;
        mediaHoldDisplayRecipe_=scene.recipe;
        mediaHoldBakedScene_=true;
        if(scene.gpu.IsValid()) {
            if(!presenter_ || presenter_->IsFaulted() || !presenter_->RequestReadback(scene.gpu,&mediaHoldReadbackId_))return false;
            mediaHoldReadbackTimer_.start();return true;
        }
        if(scene.pixels)return AcceptLiveMediaHold(*scene.pixels,scene.width,scene.height,scene.sequence,scene.captureClock100ns);
    }
    mediaHoldBakedScene_=false;
    const auto retained = presentedOriginalCache_.Displayed();
    const auto retentionId=LiveOriginalRetentionId();
    if (!retained || retained->cameraEpoch != cameraSessionId_ ||
        retentionId.isEmpty() || retained->recordingSessionId != retentionId ||
        !retained->transform.valid) return false;
    const auto& original = *retained->original;
    PresentedOriginalCache::ViewRecipe selectedRecipe;
    selectedRecipe.blackWhite = blackWhiteEnabled_;
    selectedRecipe.blackWhiteThreshold = blackWhiteEnabled_ ? blackWhiteThreshold_ : 0.5f;
    selectedRecipe.colorTransform = displayColorScheme_.id == QStringLiteral("normal") ? 0 :
        displayColorScheme_.id == QStringLiteral("inverted") ? 1 : 2;
    selectedRecipe.colorLutGeneration = selectedRecipe.colorTransform == 2 ? displayColorLutGeneration_ : 0;
    selectedRecipe.contrast = contrast_; selectedRecipe.brightness = brightness_;
    if (!retained->canReproduceCleanView || retained->recipe != selectedRecipe) return false;
    mediaHoldFrameSeq_ = original.identity.sequenceNumber;
    mediaHoldCaptureClock100ns_ = original.identity.captureClock100ns;
    mediaHoldViewTransform_ = retained->transform;
    mediaHoldCameraRotation_ = retained->rotationQuarterTurns;
    mediaHoldFitMode_ = retained->fitMode == ViewportFitMode::kFit
        ? settings::ViewportFitModeSetting::Fit : settings::ViewportFitModeSetting::Fill;
    mediaHoldWholeSource_ = retained->wholeSource;
    if (original.HasGpuScene()) {
        if (!presenter_ || presenter_->IsFaulted() ||
            !presenter_->RequestReadback(original.gpuScene, &mediaHoldReadbackId_)) return false;
        mediaHoldReadbackTimer_.start();
        return true;
    }
    if (!original.HasCpuPixels()) return false;
    return AcceptLiveMediaHold(original.pixels, original.width, original.height,
                               mediaHoldFrameSeq_, mediaHoldCaptureClock100ns_);
}

void OkuFlowApp::RetainPresentedCameraScene(std::uint64_t sceneEpoch,std::uint64_t sceneSequence,
    std::optional<std::int64_t> committedCaptureClock100ns,const void* texture,UINT width,UINT height,
    const ViewTransform& transform,const std::uint8_t* pixels,std::uint64_t contentGeneration,
    bool focusMarker,float focusX,float focusY) {
    if(!LiveRecapActive() || MediaViewSelected())return;
    if(!lastAnnotationPresentation_ || sceneEpoch!=cameraSessionId_ ||
        sceneSequence!=lastAnnotationPresentation_->frameSeq ||
        sceneEpoch!=lastAnnotationPresentation_->geometry.settings.sourceEpoch) {
        presentedCameraCapture_.reset();presentedCameraScene_.reset();return;
    }
    // A successful receipt binds the processed clock before latency accounting
    // consumes it. Keep this one stamp independently of pixel-pool admission,
    // and never retime the same acquisition from newer camera ingress.
    if(!presentedCameraCapture_ || presentedCameraCapture_->epoch!=sceneEpoch ||
        presentedCameraCapture_->sequence!=sceneSequence)
        presentedCameraCapture_=PresentedCameraCaptureStamp{sceneEpoch,sceneSequence,-1};
    if(presentedCameraCapture_->clock100ns<0 && committedCaptureClock100ns && *committedCaptureClock100ns>=0)
        presentedCameraCapture_->clock100ns=*committedCaptureClock100ns;
    const auto captureClock=presentedCameraCapture_->clock100ns;
    if(!transform.valid || !width || !height ||
        std::uint64_t(width)*height*4>48u*1024*1024) {
        presentedCameraScene_.reset();return;
    }
    if(presentedCameraScene_ && presentedCameraScene_->epoch==cameraSessionId_ &&
        presentedCameraScene_->sequence==lastAnnotationPresentation_->frameSeq &&
        presentedCameraScene_->sceneRevision==annotationSceneRevision_ &&
        presentedCameraScene_->contentGeneration==contentGeneration && presentedCameraScene_->sourceTexture==texture) {
        presentedCameraScene_->transform=transform;
        presentedCameraScene_->fitMode=pipelineOrchestrator_->ViewportFitMode();
        presentedCameraScene_->wholeSource=zoomEnabled_ && zoomAmount_<=kWholeSourceZoom;
        presentedCameraScene_->captureClock100ns=captureClock;
        presentedCameraScene_->recipe={0,texture!=nullptr,focusMarker,focusX,focusY};return;
    }
    FrozenCameraScene scene;scene.epoch=sceneEpoch;scene.sequence=sceneSequence;
    scene.sceneRevision=annotationSceneRevision_;scene.captureClock100ns=captureClock;
    scene.contentGeneration=contentGeneration;scene.sourceTexture=texture;
    scene.width=width;scene.height=height;scene.transform=transform;
    scene.fitMode=pipelineOrchestrator_->ViewportFitMode();
    scene.wholeSource=zoomEnabled_ && zoomAmount_<=kWholeSourceZoom;
    scene.recipe={0,texture!=nullptr,focusMarker,focusX,focusY};
    if(texture && presenter_ && pipelineOrchestrator_->FenceInteropEnabled()) {
        RecordingViewTransform full;full.valid=true;
        scene.gpu=presenter_->RequestRecordingFrame(static_cast<ID3D12Resource*>(const_cast<void*>(texture)),
            width,height,full,width,height,nullptr,0,nullptr,presenter_->LastExternalSignal());
    } else if(pixels)try{scene.pixels=std::make_shared<const std::vector<std::uint8_t>>(pixels,pixels+std::size_t(width)*height*4);}
        catch(const std::bad_alloc&){presentedCameraScene_.reset();return;}
    // A successful unretained newer display revokes the old one. Pool pressure
    // must never make Freeze silently pick a previous camera acquisition.
    if(scene.gpu.IsValid() || scene.pixels)presentedCameraScene_=std::move(scene);
    else presentedCameraScene_.reset();
}


} // namespace okuflow

#endif // _WIN32
