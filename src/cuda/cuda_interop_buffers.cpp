#ifdef _WIN32

#include "cuda_interop_internal.hpp"

#if OKUFLOW_HAS_CUDA_EXT_MEMORY

namespace okuflow {

bool CudaInteropSurface::EnsureTemporalHistory(unsigned int width, unsigned int height) {
    if (deviceTemporalHistory_ && historyWidth_ == width && historyHeight_ == height) {
        return true;
    }

    ReleaseTemporalHistory();
    if (streamFaulted_) return false;

    if (cudaDeviceId_ >= 0) {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "cudaSetDevice failed");
    }

    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&deviceTemporalHistory_), &devicePitchHistory_,
                                      static_cast<size_t>(width) * sizeof(float4), height),
                      "cudaMallocPitch history buffer failed");
    historyWidth_ = width;
    historyHeight_ = height;
    temporalHistoryValid_ = false;
    return true;
}

void CudaInteropSurface::ReleaseTemporalHistory() {
    if (deviceTemporalHistory_) {
        if (!SynchronizeStream()) return;
        cudaFree(deviceTemporalHistory_);
        deviceTemporalHistory_ = nullptr;
    }
    devicePitchHistory_ = 0;
    historyWidth_ = 0;
    historyHeight_ = 0;
    temporalHistoryValid_ = false;
}

void CudaInteropSurface::ResetTemporalHistory() {
    temporalHistoryValid_ = false;
    ResetUctTemporalHistory();
    ClearUctAllocationFailures(); // explicit reset: one bounded UCT retry
}

bool CudaInteropSurface::EnsureUctTemporalBuffers(unsigned int width, unsigned int height) {
    if (deviceUctTemporalHistory_ && deviceUctSmoothed_ &&
        uctTemporalWidth_ == width && uctTemporalHeight_ == height) {
        return true;
    }
    // Sustained VRAM pressure: a failed size is not retried, so no
    // allocation, free or stream drain repeats per frame.
    if (uctAllocationFailedWidth_ == width && uctAllocationFailedHeight_ == height) return false;
    ReleaseUctTemporalBuffers(); // size change only; drains like EnsureTemporalHistory
    if (streamFaulted_ || deviceUctTemporalHistory_ || deviceUctSmoothed_) return false;
    // First use (or a new size) is a legacy pitched allocation that may
    // implicitly synchronize the device; it is never repeated per frame.
    float4* history = nullptr;
    uchar4* smoothed = nullptr;
    size_t historyPitch = 0, smoothedPitch = 0;
    cudaError_t status = cudaDeviceId_ >= 0 ? cudaSetDevice(cudaDeviceId_) : cudaSuccess;
    if (status == cudaSuccess && ConsumeInjectedUctFailure(gInjectedUctTemporalFailures))
        status = cudaErrorMemoryAllocation;
    if (status == cudaSuccess)
        status = cudaMallocPitch(reinterpret_cast<void**>(&history), &historyPitch,
                                 static_cast<size_t>(width) * sizeof(float4), height);
    if (status == cudaSuccess) {
        status = cudaMallocPitch(reinterpret_cast<void**>(&smoothed), &smoothedPitch,
                                 static_cast<size_t>(width) * sizeof(uchar4), height);
        // Nothing was ever queued against the fresh half: free it at once.
        if (status != cudaSuccess) cudaFree(history);
    }
    if (status != cudaSuccess) {
        // UCT-only: clear the per-thread error so the display kernels'
        // launch checks never inherit this failure.
        (void)cudaGetLastError();
        uctAllocationFailedWidth_ = width;
        uctAllocationFailedHeight_ = height;
        return false;
    }
    deviceUctTemporalHistory_ = history;
    deviceUctHistoryPitch_ = historyPitch;
    deviceUctSmoothed_ = smoothed;
    deviceUctSmoothedPitch_ = smoothedPitch;
    uctTemporalWidth_ = width;
    uctTemporalHeight_ = height;
    return true;
}

// One-time lazy allocation on the first UCT-temporal frame, matching the
// legacy pitched allocation/free lifetime of the other media snapshots
// (FrameReprocessingState frees with cudaFree after the surface drain).
// Legacy cudaMallocPitch may implicitly synchronize the device, so this is
// not free: it runs once per surface, never in steady state, and a failure
// degrades only UCT. Stream-ordered pool allocation would avoid that sync
// but changes the free contract (cudaFreeAsync on the owning stream) and
// would need a flat allocation with a self-computed pitch, so it is not a
// drop-in replacement for these two buffers. The pair is allocated and, on
// failure, freed together (nothing was queued against it), so a partial pair
// never persists. A failure is latched per surface, whose size is fixed,
// until an explicit reset; it is reported separately from the live EMA.
bool CudaInteropSurface::EnsureUctSnapshotBuffers() {
    if (!frameReprocessing_) return false;
    auto& saved = *frameReprocessing_;
    if (saved.uctTemporal && saved.uctSmoothed) return true;
    if (uctSnapshotFailed_) return false;
    float4* temporal = nullptr;
    uchar4* smoothed = nullptr;
    size_t temporalPitch = 0, smoothedPitch = 0;
    cudaError_t status = ConsumeInjectedUctFailure(gInjectedUctSnapshotFailures)
        ? cudaErrorMemoryAllocation
        : cudaMallocPitch(reinterpret_cast<void**>(&temporal), &temporalPitch,
                          static_cast<size_t>(width_) * sizeof(float4), height_);
    if (status == cudaSuccess) {
        status = cudaMallocPitch(reinterpret_cast<void**>(&smoothed), &smoothedPitch,
                                 static_cast<size_t>(width_) * sizeof(uchar4), height_);
        if (status != cudaSuccess) cudaFree(temporal);
    }
    if (status != cudaSuccess) {
        (void)cudaGetLastError(); // UCT-only; never inherited by display checks
        uctSnapshotFailed_ = true;
        return false;
    }
    saved.uctTemporal = temporal;
    saved.uctTemporalPitch = temporalPitch;
    saved.uctSmoothed = smoothed;
    saved.uctSmoothedPitch = smoothedPitch;
    saved.uctTemporalValid = false;
    saved.uctSmoothedValid = false;
    return true;
}

void CudaInteropSurface::ReleaseUctTemporalBuffers() {
    // Any later seed starts a new history, so it carries a new epoch.
    if (uctTemporalValid_ || uctBlendCount_ != 0) ++uctHistoryEpoch_;
    uctTemporalValid_ = false;
    uctBlendCount_ = 0;
    uctIdentityValid_ = false;
    if (deviceUctTemporalHistory_ || deviceUctSmoothed_) {
        if (!SynchronizeStream()) return; // faulted: retained with the surface
        if (deviceUctTemporalHistory_) cudaFree(deviceUctTemporalHistory_);
        if (deviceUctSmoothed_) cudaFree(deviceUctSmoothed_);
        deviceUctTemporalHistory_ = nullptr;
        deviceUctSmoothed_ = nullptr;
    }
    deviceUctHistoryPitch_ = 0;
    deviceUctSmoothedPitch_ = 0;
    uctTemporalWidth_ = 0;
    uctTemporalHeight_ = 0;
}

void CudaInteropSurface::ResetUctTemporalHistory() {
    uctTemporalValid_ = false;
    uctBlendCount_ = 0;
    uctSeedFrame_ = 0;
    uctTemporalFailed_ = false;
    uctIdentityValid_ = false;
    ++uctHistoryEpoch_;
    // A true reset also revokes the saved pre-frame snapshot: media replay
    // must not resurrect a history (or its identity/epoch) from before a
    // UCT toggle, alpha/geometry reseed or smoothing gap. A paused refresh
    // may instead rebuild this frame's pair as a new one-frame history.
    if (frameReprocessing_) {
        frameReprocessing_->uctSmoothedValid = false;
        frameReprocessing_->uctTemporalValid = false;
        frameReprocessing_->uctPreFrameHistory = false;
        frameReprocessing_->uctIdentityValid = false;
        frameReprocessing_->uctSmoothedRevoked = true;
    }
}

void CudaInteropSurface::ClearUctAllocationFailures() {
    uctAllocationFailedWidth_ = 0;
    uctAllocationFailedHeight_ = 0;
    uctSnapshotFailed_ = false;
}

// Runs inside RefreshUctAnalysis after its graphics wait. The reset already
// advanced the history epoch; this seeds exactly what processing the saved
// frame now would (a one-frame EMA of its current geometry), keeps the live
// history continuous for the next frame and leaves display state untouched.
// A failure is UCT-only and refuses; it is not retried until another reset.
bool CudaInteropSurface::RegenerateUctSmoothedSnapshot() {
    auto& saved = *frameReprocessing_;
    saved.uctSmoothedRevoked = false;
    if (!EnsureUctSnapshotBuffers()) return false;
    bool seeded = false;
    if (EnsureUctTemporalBuffers(width_, height_)) {
        try {
            LaunchTemporalSmoothLinear(saved.uctSmoothed, saved.uctSmoothedPitch,
                                       saved.geometry, saved.geometryPitch,
                                       deviceUctTemporalHistory_, deviceUctHistoryPitch_,
                                       static_cast<int>(width_), static_cast<int>(height_),
                                       saved.uctWantedAlpha, false, stream_);
            seeded = true;
        } catch (const std::exception&) {
        }
    }
    if (!seeded) {
        uctTemporalFailed_ = true;
        if (uctTemporalValid_ || uctBlendCount_ != 0) ++uctHistoryEpoch_;
        uctTemporalValid_ = false;
        uctBlendCount_ = 0;
        uctIdentityValid_ = false;
        return false;
    }
    uctTemporalValid_ = true;
    uctSeedFrame_ = saved.frame;
    uctBlendCount_ = 1;
    uctTemporalAlpha_ = saved.uctWantedAlpha;
    uctIdentityEpoch_ = saved.epoch;
    uctIdentityRotation_ = saved.uctWantedRotation;
    uctIdentityStabilization_ = saved.uctWantedStabilization;
    uctIdentityKeystone_ = saved.uctWantedKeystone;
    uctIdentityValid_ = true;
    uctTemporalFailed_ = false;
    saved.uctSmoothedHistoryEpoch = uctHistoryEpoch_;
    saved.uctSmoothedSeedFrame = saved.frame;
    saved.uctSmoothedBlendCount = 1;
    saved.uctSmoothedAlpha = saved.uctWantedAlpha;
    saved.uctSmoothedValid = true;
    return true;
}

bool CudaInteropSurface::EnsureStabilizationBuffers(unsigned int width,
                                                    unsigned int height) {
    if (deviceStabState_ && stabFullWidth_ == width &&
        stabFullHeight_ == height) {
        return true;
    }

    ReleaseStabilization();
    if (streamFaulted_) return false;

    if (cudaDeviceId_ >= 0) {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "cudaSetDevice failed");
    }

    unsigned int factorX = 0;
    unsigned int factorY = 0;
    unsigned int smallWidth = 0;
    unsigned int smallHeight = 0;
    ComputeStabilizationLumaDims(
        width, height, factorX, factorY, smallWidth, smallHeight);

    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceStabLuma_),
                                 static_cast<size_t>(smallWidth) * smallHeight * sizeof(float)),
                      "cudaMalloc stabilization luma buffer failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceStabLumaPrevious_),
                                 static_cast<size_t>(smallWidth) * smallHeight * sizeof(float)),
                      "cudaMalloc stabilization previous luma buffer failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceStabLumaReference_),
                                 static_cast<size_t>(smallWidth) * smallHeight * sizeof(float)),
                      "cudaMalloc stabilization reference luma buffer failed");
    const unsigned int pyramid1Width = (smallWidth + 1u) / 2u;
    const unsigned int pyramid1Height = (smallHeight + 1u) / 2u;
    const unsigned int pyramid2Width = (pyramid1Width + 1u) / 2u;
    const unsigned int pyramid2Height = (pyramid1Height + 1u) / 2u;
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceTripodCurrentPyramid1_),
                          static_cast<size_t>(pyramid1Width) * pyramid1Height *
                              sizeof(float)),
                      "cudaMalloc tripod current pyramid level 1 failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceTripodCurrentPyramid2_),
                          static_cast<size_t>(pyramid2Width) * pyramid2Height *
                              sizeof(float)),
                      "cudaMalloc tripod current pyramid level 2 failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceTripodReferencePyramid1_),
                          static_cast<size_t>(pyramid1Width) * pyramid1Height *
                              sizeof(float)),
                      "cudaMalloc tripod reference pyramid level 1 failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceTripodReferencePyramid2_),
                          static_cast<size_t>(pyramid2Width) * pyramid2Height *
                              sizeof(float)),
                      "cudaMalloc tripod reference pyramid level 2 failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceTripodReferenceFeatures_),
                          static_cast<size_t>(kMaximumStabilizationPairs) *
                              sizeof(TripodReferenceFeature)),
                      "cudaMalloc tripod prepared reference features failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(
                              &deviceTripodReferenceFeatureCount_),
                          sizeof(unsigned int)),
                      "cudaMalloc tripod prepared feature count failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceTripodRecoveryLuma_),
                          static_cast<size_t>(kTripodRecoveryKeyframeCount) *
                              smallWidth * smallHeight * sizeof(float)),
                      "cudaMalloc tripod recovery luma failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(
                              &deviceTripodRecoveryPyramid1_),
                          static_cast<size_t>(kTripodRecoveryKeyframeCount) *
                              pyramid1Width * pyramid1Height * sizeof(float)),
                      "cudaMalloc tripod recovery pyramid level 1 failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(
                              &deviceTripodRecoveryPyramid2_),
                          static_cast<size_t>(kTripodRecoveryKeyframeCount) *
                              pyramid2Width * pyramid2Height * sizeof(float)),
                      "cudaMalloc tripod recovery pyramid level 2 failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(
                              &deviceTripodRecoveryFeatures_),
                          static_cast<size_t>(kTripodRecoveryKeyframeCount) *
                              kMaximumStabilizationPairs *
                              sizeof(TripodReferenceFeature)),
                      "cudaMalloc tripod recovery features failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(
                              &deviceTripodRecoveryFeatureCounts_),
                          kTripodRecoveryKeyframeCount *
                              sizeof(unsigned int)),
                      "cudaMalloc tripod recovery feature counts failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(
                              &deviceTripodKeyframeOrigins_),
                          kTripodKeyframeCount * sizeof(float4)),
                      "cudaMalloc tripod keyframe origins failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(
                              &deviceTripodKeyframeValid_),
                          kTripodKeyframeCount * sizeof(unsigned int)),
                      "cudaMalloc tripod keyframe validity failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(
                              &deviceTripodMatchCandidates_),
                          kTripodKeyframeCount *
                              sizeof(TripodMatchCandidate)),
                      "cudaMalloc tripod match candidates failed");
    ThrowIfCudaFailed(
        cudaMemsetAsync(deviceTripodKeyframeValid_, 0,
                        kTripodKeyframeCount * sizeof(unsigned int), stream_),
        "cudaMemsetAsync tripod keyframe validity failed");
    ThrowIfCudaFailed(
        cudaMemsetAsync(deviceTripodMatchCandidates_, 0,
                        kTripodKeyframeCount *
                            sizeof(TripodMatchCandidate),
                        stream_),
        "cudaMemsetAsync tripod match candidates failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(
                              &deviceTripodReferenceAccumulator_),
                          static_cast<size_t>(smallWidth) * smallHeight *
                              sizeof(float)),
                      "cudaMalloc tripod reference accumulator failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(
                              &deviceTripodReferenceSampleCounts_),
                          static_cast<size_t>(smallWidth) * smallHeight *
                              sizeof(unsigned int)),
                      "cudaMalloc tripod reference sample counts failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceTripodFocusScore_),
                          sizeof(float)),
                      "cudaMalloc tripod focus score failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceTripodBestFocusScore_),
                          sizeof(float)),
                      "cudaMalloc tripod best focus score failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceTripodSelectionFlag_),
                          sizeof(unsigned int)),
                      "cudaMalloc tripod selection flag failed");
    ThrowIfCudaFailed(
        cudaMallocPitch(reinterpret_cast<void**>(&deviceBumpHoldFrame_),
                        &deviceBumpHoldPitch_,
                        static_cast<size_t>(width) * sizeof(uchar4), height),
        "cudaMallocPitch bump hold frame failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceStabColProjCurr_),
                                 static_cast<size_t>(smallWidth) * sizeof(float)),
                      "cudaMalloc stabilization column projection failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceStabRowProjCurr_),
                                 static_cast<size_t>(smallHeight) * sizeof(float)),
                      "cudaMalloc stabilization row projection failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceStabColProjPrev_),
                                 static_cast<size_t>(smallWidth) * sizeof(float)),
                      "cudaMalloc stabilization previous column projection failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceStabRowProjPrev_),
                                 static_cast<size_t>(smallHeight) * sizeof(float)),
                      "cudaMalloc stabilization previous row projection failed");
    // Allocated last so a partially built set is re-released on the next call.
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceStabState_),
                                 sizeof(StabilizationState)),
                      "cudaMalloc stabilization state failed");
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceBumpHoldState_),
                          sizeof(BumpHoldState)),
                      "cudaMalloc bump hold state failed");
    LaunchResetBumpHoldState(deviceBumpHoldState_, stream_);
    ThrowIfCudaFailed(cudaMalloc(
                          reinterpret_cast<void**>(&deviceBumpHoldProvenance_),
                          sizeof(BumpHoldProvenance)),
                      "cudaMalloc bump hold provenance failed");
    ThrowIfCudaFailed(cudaMemsetAsync(deviceBumpHoldProvenance_, 0,
                                      sizeof(BumpHoldProvenance), stream_),
                      "cudaMemsetAsync bump hold provenance failed");
    ThrowIfCudaFailed(cudaMallocHost(
                          reinterpret_cast<void**>(&hostStabDiagnostics_),
                          5 * sizeof(float4)),
                      "cudaMallocHost stabilization diagnostics failed");
    std::memset(hostStabDiagnostics_, 0, 5 * sizeof(float4));
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceStabPairs_),
                                 static_cast<size_t>(kMaximumStabilizationPairs) *
                                     sizeof(float4)),
                      "cudaMalloc stabilization motion pairs failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceStabPairCount_),
                                 sizeof(unsigned int)),
                      "cudaMalloc stabilization pair count failed");

    stabSmallWidth_ = smallWidth;
    stabSmallHeight_ = smallHeight;
    stabFactorX_ = factorX;
    stabFactorY_ = factorY;
    stabFullWidth_ = width;
    stabFullHeight_ = height;
    stabPrevValid_ = false;
    tripodReferenceValid_ = false;
    tripodRelockPending_ = false;
    virtualTripodActive_ = false;
    bumpHoldActive_ = false;
    tripodReferencePrepared_ = false;
    tripodReferenceBuildFrame_ = 0;
    tripodReferenceAccumulationFrame_ = 0;
    tripodKeyframeAdmissionFrames_ = 0;
    tripodNextRecoverySlot_ = 1u;
    return true;
}

void CudaInteropSurface::ReleaseStabilization() {
    controlDiagnostics_ = {}; pendingControlDiagnostics_ = {};
    if (deviceStabLuma_ || deviceStabLumaPrevious_ || deviceStabLumaReference_ ||
        deviceTripodCurrentPyramid1_ || deviceTripodCurrentPyramid2_ ||
        deviceTripodReferencePyramid1_ || deviceTripodReferencePyramid2_ ||
        deviceTripodReferenceFeatures_ ||
        deviceTripodReferenceFeatureCount_ ||
        deviceTripodRecoveryLuma_ ||
        deviceTripodRecoveryPyramid1_ ||
        deviceTripodRecoveryPyramid2_ ||
        deviceTripodRecoveryFeatures_ ||
        deviceTripodRecoveryFeatureCounts_ ||
        deviceTripodKeyframeOrigins_ ||
        deviceTripodKeyframeValid_ ||
        deviceTripodMatchCandidates_ ||
        deviceTripodReferenceAccumulator_ ||
        deviceTripodReferenceSampleCounts_ || deviceTripodFocusScore_ ||
        deviceTripodBestFocusScore_ || deviceTripodSelectionFlag_ ||
        deviceBumpHoldFrame_ || deviceBumpHoldState_ || deviceBumpHoldProvenance_ ||
        deviceStabColProjCurr_ || deviceStabRowProjCurr_ ||
        deviceStabColProjPrev_ || deviceStabRowProjPrev_ || deviceStabState_ ||
        hostStabDiagnostics_ ||
        deviceStabPairs_ || deviceStabPairCount_) {
        if (!SynchronizeStream()) return;
    }
    if (deviceStabLuma_) {
        cudaFree(deviceStabLuma_);
        deviceStabLuma_ = nullptr;
    }
    if (deviceStabLumaPrevious_) {
        cudaFree(deviceStabLumaPrevious_);
        deviceStabLumaPrevious_ = nullptr;
    }
    if (deviceStabLumaReference_) {
        cudaFree(deviceStabLumaReference_);
        deviceStabLumaReference_ = nullptr;
    }
    if (deviceTripodCurrentPyramid1_) {
        cudaFree(deviceTripodCurrentPyramid1_);
        deviceTripodCurrentPyramid1_ = nullptr;
    }
    if (deviceTripodCurrentPyramid2_) {
        cudaFree(deviceTripodCurrentPyramid2_);
        deviceTripodCurrentPyramid2_ = nullptr;
    }
    if (deviceTripodReferencePyramid1_) {
        cudaFree(deviceTripodReferencePyramid1_);
        deviceTripodReferencePyramid1_ = nullptr;
    }
    if (deviceTripodReferencePyramid2_) {
        cudaFree(deviceTripodReferencePyramid2_);
        deviceTripodReferencePyramid2_ = nullptr;
    }
    if (deviceTripodReferenceFeatures_) {
        cudaFree(deviceTripodReferenceFeatures_);
        deviceTripodReferenceFeatures_ = nullptr;
    }
    if (deviceTripodReferenceFeatureCount_) {
        cudaFree(deviceTripodReferenceFeatureCount_);
        deviceTripodReferenceFeatureCount_ = nullptr;
    }
    if (deviceTripodRecoveryLuma_) {
        cudaFree(deviceTripodRecoveryLuma_);
        deviceTripodRecoveryLuma_ = nullptr;
    }
    if (deviceTripodRecoveryPyramid1_) {
        cudaFree(deviceTripodRecoveryPyramid1_);
        deviceTripodRecoveryPyramid1_ = nullptr;
    }
    if (deviceTripodRecoveryPyramid2_) {
        cudaFree(deviceTripodRecoveryPyramid2_);
        deviceTripodRecoveryPyramid2_ = nullptr;
    }
    if (deviceTripodRecoveryFeatures_) {
        cudaFree(deviceTripodRecoveryFeatures_);
        deviceTripodRecoveryFeatures_ = nullptr;
    }
    if (deviceTripodRecoveryFeatureCounts_) {
        cudaFree(deviceTripodRecoveryFeatureCounts_);
        deviceTripodRecoveryFeatureCounts_ = nullptr;
    }
    if (deviceTripodKeyframeOrigins_) {
        cudaFree(deviceTripodKeyframeOrigins_);
        deviceTripodKeyframeOrigins_ = nullptr;
    }
    if (deviceTripodKeyframeValid_) {
        cudaFree(deviceTripodKeyframeValid_);
        deviceTripodKeyframeValid_ = nullptr;
    }
    if (deviceTripodMatchCandidates_) {
        cudaFree(deviceTripodMatchCandidates_);
        deviceTripodMatchCandidates_ = nullptr;
    }
    if (deviceTripodReferenceAccumulator_) {
        cudaFree(deviceTripodReferenceAccumulator_);
        deviceTripodReferenceAccumulator_ = nullptr;
    }
    if (deviceTripodReferenceSampleCounts_) {
        cudaFree(deviceTripodReferenceSampleCounts_);
        deviceTripodReferenceSampleCounts_ = nullptr;
    }
    if (deviceTripodFocusScore_) {
        cudaFree(deviceTripodFocusScore_);
        deviceTripodFocusScore_ = nullptr;
    }
    if (deviceTripodBestFocusScore_) {
        cudaFree(deviceTripodBestFocusScore_);
        deviceTripodBestFocusScore_ = nullptr;
    }
    if (deviceTripodSelectionFlag_) {
        cudaFree(deviceTripodSelectionFlag_);
        deviceTripodSelectionFlag_ = nullptr;
    }
    if (deviceBumpHoldFrame_) {
        cudaFree(deviceBumpHoldFrame_);
        deviceBumpHoldFrame_ = nullptr;
    }
    deviceBumpHoldPitch_ = 0;
    if (deviceBumpHoldState_) {
        cudaFree(deviceBumpHoldState_);
        deviceBumpHoldState_ = nullptr;
    }
    if (deviceBumpHoldProvenance_) {
        cudaFree(deviceBumpHoldProvenance_);
        deviceBumpHoldProvenance_ = nullptr;
    }
    if (deviceStabColProjCurr_) {
        cudaFree(deviceStabColProjCurr_);
        deviceStabColProjCurr_ = nullptr;
    }
    if (deviceStabRowProjCurr_) {
        cudaFree(deviceStabRowProjCurr_);
        deviceStabRowProjCurr_ = nullptr;
    }
    if (deviceStabColProjPrev_) {
        cudaFree(deviceStabColProjPrev_);
        deviceStabColProjPrev_ = nullptr;
    }
    if (deviceStabRowProjPrev_) {
        cudaFree(deviceStabRowProjPrev_);
        deviceStabRowProjPrev_ = nullptr;
    }
    if (deviceStabState_) {
        cudaFree(deviceStabState_);
        deviceStabState_ = nullptr;
    }
    if (hostStabDiagnostics_) {
        cudaFreeHost(hostStabDiagnostics_);
        hostStabDiagnostics_ = nullptr;
    }
    if (deviceStabPairs_) {
        cudaFree(deviceStabPairs_);
        deviceStabPairs_ = nullptr;
    }
    if (deviceStabPairCount_) {
        cudaFree(deviceStabPairCount_);
        deviceStabPairCount_ = nullptr;
    }
    if (stabilizerTimingStartEvent_) {
        cudaEventDestroy(stabilizerTimingStartEvent_);
        stabilizerTimingStartEvent_ = nullptr;
    }
    if (stabilizerTimingStopEvent_) {
        cudaEventDestroy(stabilizerTimingStopEvent_);
        stabilizerTimingStopEvent_ = nullptr;
    }
    stabilizerTimingPending_ = false;
    stabilizerTimingFrameCounter_ = 0;
    lastStabilizerMs_ = -1.0f;
    stabSmallWidth_ = 0;
    stabSmallHeight_ = 0;
    stabFactorX_ = 0;
    stabFactorY_ = 0;
    stabFullWidth_ = 0;
    stabFullHeight_ = 0;
    stabPrevValid_ = false;
    tripodReferenceValid_ = false;
    tripodRelockPending_ = false;
    virtualTripodActive_ = false;
    bumpHoldActive_ = false;
    tripodReferencePrepared_ = false;
    tripodReferenceBuildFrame_ = 0;
    tripodReferenceAccumulationFrame_ = 0;
    tripodKeyframeAdmissionFrames_ = 0;
    tripodNextRecoverySlot_ = 1u;
    activeStabilizerEngine_ = -1;
    stabilizerStatus_ = "Stabilizer off";
}

// Host-side flag only: with previousValid false the estimate kernel zeroes the
// motion state and re-seeds the previous projections on the next frame, so no
// device work (and no stream sync) is needed here.
void CudaInteropSurface::ResetStabilization() {
    controlDiagnostics_ = {}; pendingControlDiagnostics_ = {};
    stabPrevValid_ = false;
    tripodReferenceValid_ = false;
    tripodRelockPending_ = false;
    virtualTripodActive_ = false;
    bumpHoldActive_ = false;
    tripodReferencePrepared_ = false;
    tripodReferenceBuildFrame_ = 0;
    tripodReferenceAccumulationFrame_ = 0;
    tripodKeyframeAdmissionFrames_ = 0;
    tripodNextRecoverySlot_ = 1u;
    activeStabilizerEngine_ = -1;
    lastStabilizerMs_ = -1.0f;
    ResetUctTemporalHistory();
    stabilizerStatus_ = "Stabilizer resetting";
}

// Device staging for raw camera formats (NV12 / YUY2). Plane row widths:
//   NV12  plane1 = Y (width bytes), plane2 = interleaved UV (2*ceil(w/2) bytes,
//          ceil(h/2) rows)
//   YUY2  plane1 = packed Y0 U Y1 V (4*ceil(w/2) bytes), plane2 unused
bool CudaInteropSurface::EnsureRawInputBuffers(unsigned int width, unsigned int height, int format) {
    if (deviceRawPlane1_ && rawWidth_ == width && rawHeight_ == height && rawFormat_ == format) {
        return true;
    }

    ReleaseRawInput();
    if (streamFaulted_) return false;

    if (cudaDeviceId_ >= 0) {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "cudaSetDevice failed");
    }

    if (format == 1) {
        ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&deviceRawPlane1_), &rawPlane1Pitch_,
                                          static_cast<size_t>(width), height),
                          "cudaMallocPitch NV12 Y plane failed");
        const size_t uvRowBytes = (static_cast<size_t>(width) + 1) / 2 * 2;
        const size_t uvRows = (static_cast<size_t>(height) + 1) / 2;
        ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&deviceRawPlane2_), &rawPlane2Pitch_,
                                          uvRowBytes, uvRows),
                          "cudaMallocPitch NV12 UV plane failed");
    } else {
        const size_t rowBytes = (static_cast<size_t>(width) + 1) / 2 * 4;
        ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&deviceRawPlane1_), &rawPlane1Pitch_,
                                          rowBytes, height),
                          "cudaMallocPitch YUY2 buffer failed");
    }

    rawWidth_ = width;
    rawHeight_ = height;
    rawFormat_ = format;
    return true;
}

bool CudaInteropSurface::EnsurePinnedUploadRing(size_t requiredBytes, bool streamAlreadyIdle) {
    if (requiredBytes == 0) {
        return false;
    }
    if (pinnedUploadCapacity_ >= requiredBytes &&
        std::all_of(pinnedUploadSlots_.begin(), pinnedUploadSlots_.end(),
                    [](const PinnedUploadSlot& slot) { return slot.data != nullptr; })) {
        return true;
    }

    // Reallocation is resolution/format-change work, never steady-state work.
    // Camera callers drain; media admission has already proved idle BEFORE
    // queuing its graphics-fence wait and must never wait on the UI thread.
    if (!streamAlreadyIdle && !SynchronizeStream()) return false;
    ReleasePinnedUploadRing();

    try {
        for (PinnedUploadSlot& slot : pinnedUploadSlots_) {
            ThrowIfCudaFailed(cudaMallocHost(reinterpret_cast<void**>(&slot.data), requiredBytes),
                              "cudaMallocHost upload staging slot failed");
            ThrowIfCudaFailed(cudaEventCreateWithFlags(&slot.uploadComplete, cudaEventDisableTiming),
                              "cudaEventCreate upload staging slot failed");
        }
    } catch (...) {
        ReleasePinnedUploadRing();
        throw;
    }
    pinnedUploadCapacity_ = requiredBytes;
    pinnedUploadNextSlot_ = 0;
    return true;
}

void CudaInteropSurface::ReleasePinnedUploadRing() {
    for (PinnedUploadSlot& slot : pinnedUploadSlots_) {
        if (slot.uploadComplete) {
            cudaEventDestroy(slot.uploadComplete);
            slot.uploadComplete = nullptr;
        }
        if (slot.data) {
            cudaFreeHost(slot.data);
            slot.data = nullptr;
        }
        slot.uploadPending = false;
    }
    pinnedUploadCapacity_ = 0;
    pinnedUploadNextSlot_ = 0;
}

// Conversion target at pre-rotation extent; only allocated when the GPU also
// rotates (for turns == 0 the converter writes straight into buffer A).
bool CudaInteropSurface::EnsurePreRotateBuffer(unsigned int width, unsigned int height,
                                               bool streamAlreadyIdle) {
    if (devicePreRotate_ && preRotateWidth_ == width && preRotateHeight_ == height) {
        return true;
    }

    if (devicePreRotate_) {
        if (!streamAlreadyIdle && !SynchronizeStream()) return false;
        cudaFree(devicePreRotate_);
        devicePreRotate_ = nullptr;
    }

    if (cudaDeviceId_ >= 0) {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "cudaSetDevice failed");
    }

    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&devicePreRotate_), &devicePitchPreRotate_,
                                      static_cast<size_t>(width) * sizeof(uchar4), height),
                      "cudaMallocPitch pre-rotate buffer failed");
    preRotateWidth_ = width;
    preRotateHeight_ = height;
    return true;
}

bool CudaInteropSurface::PrepareMediaBgraInput(unsigned int width, unsigned int height,
                                               int rotationQuarterTurns, bool deviceResident) {
    uploadAdmissionBusy_ = false;
    const int turns = rotationQuarterTurns & 3;
    if (!valid_ || width == 0 || height == 0 || width > kMaxInputExtent || height > kMaxInputExtent ||
        ((turns & 1) ? height : width) != width_ || ((turns & 1) ? width : height) != height_) {
        lastError_ = "Media BGRA input does not match the post-rotation scene extent";
        return false;
    }
    try {
        // Also selects the construction worker's CUDA device on this thread.
        const bool idle = PollIdle();
        if (streamFaulted_) return false;
        if (!deviceResident && pinnedUploadCapacity_ != 0) {
            bool available = false;
            for (auto& slot : pinnedUploadSlots_) {
                if (!slot.uploadPending) { available = true; break; }
                const auto status = cudaEventQuery(slot.uploadComplete);
                if (status == cudaErrorNotReady) continue;
                ThrowIfCudaFailed(status, "cudaEventQuery media upload admission failed");
                slot.uploadPending = false;
                available = true;
                break;
            }
            if (!available) {
                uploadAdmissionBusy_ = true; lastError_.clear(); return false;
            }
        }
        const size_t bytes = static_cast<size_t>(width) * height * sizeof(uchar4);
        const bool needsUpload = !deviceResident && (pinnedUploadCapacity_ < bytes ||
            std::any_of(pinnedUploadSlots_.begin(), pinnedUploadSlots_.end(),
                        [](const PinnedUploadSlot& slot) { return !slot.data; }));
        const bool needsRotation = turns != 0 &&
            (!devicePreRotate_ || preRotateWidth_ != width || preRotateHeight_ != height);
        const bool needsBuffers = !deviceBufferA_ || !deviceBufferB_ ||
            deviceWidth_ != width_ || deviceHeight_ != height_ || bufferFormat_ != CudaBufferFormat::kRgba8;
        if (needsUpload || needsRotation || needsBuffers) {
            // Never drain or free storage still referenced by this stream.
            // This proof precedes the new graphics-fence wait and any work.
            if (!idle) { uploadAdmissionBusy_ = true; lastError_.clear(); return false; }
            // Working-buffer initialization releases raw/rotation scratch;
            // do it first, before preparing this input's pre-rotation target.
            if ((needsBuffers && !EnsureDeviceBuffers(width_, height_, CudaBufferFormat::kRgba8)) ||
                (needsUpload && !EnsurePinnedUploadRing(bytes, true)) ||
                (turns != 0 && !EnsurePreRotateBuffer(width, height, true))) {
                throw std::runtime_error("Could not prepare media BGRA upload storage");
            }
        }
        return true;
    } catch (const std::exception& error) {
        lastError_ = error.what(); streamFaulted_ = true; valid_ = false;
        return false;
    }
}

void CudaInteropSurface::ReleaseRawInput() {
    if (deviceRawPlane1_ || deviceRawPlane2_ || devicePreRotate_) {
        if (!SynchronizeStream()) return;
    }
    if (deviceRawPlane1_) {
        cudaFree(deviceRawPlane1_);
        deviceRawPlane1_ = nullptr;
    }
    if (deviceRawPlane2_) {
        cudaFree(deviceRawPlane2_);
        deviceRawPlane2_ = nullptr;
    }
    if (devicePreRotate_) {
        cudaFree(devicePreRotate_);
        devicePreRotate_ = nullptr;
    }
    rawPlane1Pitch_ = 0;
    rawPlane2Pitch_ = 0;
    rawWidth_ = 0;
    rawHeight_ = 0;
    rawFormat_ = -1;
    devicePitchPreRotate_ = 0;
    preRotateWidth_ = 0;
    preRotateHeight_ = 0;
}

bool CudaInteropSurface::EnsureKeystoneResources(unsigned int width, unsigned int height) {
    if (deviceKeystoneLuma_ && keystoneFullWidth_ == width && keystoneFullHeight_ == height) {
        return true;
    }

    ReleaseKeystone();
    if (streamFaulted_) return false;

    if (cudaDeviceId_ >= 0) {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "cudaSetDevice failed");
    }

    unsigned int factorX = 0;
    unsigned int factorY = 0;
    unsigned int smallWidth = 0;
    unsigned int smallHeight = 0;
    ComputeSmallLumaDims(width, height, factorX, factorY, smallWidth, smallHeight);

    const size_t lumaBytes = static_cast<size_t>(smallWidth) * smallHeight * sizeof(float);
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceKeystoneLuma_), lumaBytes),
                      "cudaMalloc keystone luma buffer failed");
    // Pinned so the device->host snapshot copy can run truly asynchronously.
    ThrowIfCudaFailed(cudaMallocHost(reinterpret_cast<void**>(&hostKeystoneLuma_), lumaBytes),
                      "cudaMallocHost keystone snapshot buffer failed");
    ThrowIfCudaFailed(cudaEventCreateWithFlags(&keystoneCopyEvent_, cudaEventDisableTiming),
                      "cudaEventCreate keystone event failed");

    keystoneSmallWidth_ = smallWidth;
    keystoneSmallHeight_ = smallHeight;
    keystoneFactorX_ = factorX;
    keystoneFactorY_ = factorY;
    keystoneFullWidth_ = width;
    keystoneFullHeight_ = height;
    ResetKeystone();
    return true;
}

void CudaInteropSurface::ReleaseSuperRes() {
    // Revocation only: producer retirement and GPU/SDK cleanup stay off UI.
    if (maxineProducer_) maxineProducer_->Invalidate();
    if (asyncSuperRes_) asyncSuperRes_->enabled = false;
    ++superResRequestGeneration_;
    superResTimingStrength_ = -1.0f;
    superResRequestedStrength_ = -1.0f;
    superResAutoDisabled_ = false;
    superResFailureLatched_ = false;
    superResFailSrcWidth_ = 0;
    superResFailSrcHeight_ = 0;
    superResFailFactorNum_ = 0;
    superResFailFactorDen_ = 0;
    superResRequestedLastFrame_ = false;
    superResActive_ = false;
    superResSourceWidth_ = 0;
    superResSourceHeight_ = 0;
    superResFactorValue_ = 0.0f;
    superResRoi_ = {};
    superResWarmupSamples_ = 0;
    superResTimingSamples_ = 0;
    superResTimingTotalMs_ = 0.0f;
    superResLastAverageMs_ = -1.0f;
    superResStatus_.clear();
}

void CudaInteropSurface::SetSuperResPerformanceOverride(bool enabled) {
    superResPerformanceOverride_ = enabled;
    if (enabled) {
        superResAutoDisabled_ = false;
        superResWarmupSamples_ = 0;
        superResTimingSamples_ = 0;
        superResTimingTotalMs_ = 0.0f;
        superResStatus_ = "SuperRes performance guard overridden by user";
    } else if (superResLastAverageMs_ > kSuperResLatencyTargetMs) {
        superResAutoDisabled_ = true;
        superResStatus_ = SuperResTimingStatus(
            "SuperRes disabled after exceeding the performance target;",
            superResLastAverageMs_);
    }
}

void CudaInteropSurface::InvalidateSuperResRequest() {
    if (maxineProducer_) maxineProducer_->Invalidate(false);
    if (asyncSuperRes_) asyncSuperRes_->enabled = false;
    ++superResRequestGeneration_;
    superResActive_ = false;
    superResRoi_.valid = false;
}

void CudaInteropSurface::ResetSuperRes() {
    ReleaseSuperRes();
}

void CudaInteropSurface::AccumulateSuperResTiming(float elapsedMs) {
    if (!std::isfinite(elapsedMs) || elapsedMs < 0) return;
    if (superResWarmupSamples_ < kSuperResWarmupFrames) ++superResWarmupSamples_;
    else { superResTimingTotalMs_ += elapsedMs; ++superResTimingSamples_; }
    if (superResTimingSamples_ >= kSuperResTimingFrames) {
        const float average = superResTimingTotalMs_ / superResTimingSamples_;
        superResLastAverageMs_ = average;
        superResAutoDisabled_ = average > kSuperResLatencyTargetMs && !superResPerformanceOverride_;
        superResStatus_ = SuperResTimingStatus(superResAutoDisabled_
            ? "SuperRes disabled after exceeding the performance target;"
            : "NVIDIA Video Effects SuperRes active;", average);
        superResTimingSamples_ = 0; superResTimingTotalMs_ = 0;
    }
}

bool CudaInteropSurface::NeedsSuperResPolling() const {
    return valid_ && asyncSuperRes_ && asyncSuperRes_->enabled && maxineProducer_ &&
        !superResAutoDisabled_ && !superResFailureLatched_ &&
        (!superResActive_ || maxineProducer_->HasWork() || maxineProducer_->IsFaulted());
}

bool CudaInteropSurface::HasSuperResWork() const {
    return valid_ && asyncSuperRes_ && asyncSuperRes_->enabled && maxineProducer_ &&
        !superResAutoDisabled_ && !superResFailureLatched_ &&
        (maxineProducer_->HasWork() || maxineProducer_->IsFaulted());
}

SuperResAsyncStatistics CudaInteropSurface::SuperResStatistics() const {
    if (!maxineProducer_) return {};
    const auto stats = maxineProducer_->Stats();
    return {stats.submitted,stats.completed,stats.staleDiscarded,stats.desiredOverwritten,
            asyncSuperRes_ ? asyncSuperRes_->publishedAgeMs : -1.0f};
}

SuperResRefreshResult CudaInteropSurface::RefreshSuperRes(const FenceSyncParams& sync) {
    if (!HasSuperResWork() || !PollIdle()) return SuperResRefreshResult::NoWork;
    const auto latchFailure = [&] {
        superResFailureLatched_ = true;
        superResFailSrcWidth_ = asyncSuperRes_->config.sourceWidth;
        superResFailSrcHeight_ = asyncSuperRes_->config.sourceHeight;
        superResFailFactorNum_ = asyncSuperRes_->factorNumerator;
        superResFailFactorDen_ = asyncSuperRes_->factorDenominator;
    };
    if (maxineProducer_->IsFaulted()) {
        superResStatus_ = maxineProducer_->LastError();
        latchFailure();
        return SuperResRefreshResult::NoWork; // private failure never faults base presentation
    }
    MaxineAsyncProducer::Output output;
    const bool taken = maxineProducer_->TryTake(asyncSuperRes_->ticket, output);
    // Stale output never publishes, but its GPU cost still belongs to the
    // matching configuration's performance window (no starvation loophole).
    if (output.config == asyncSuperRes_->config) AccumulateSuperResTiming(output.gpuMs);
    bool leased = taken;
    bool queued = false;
    try {
        // Reserve/wait/signal uses the same shared graphics fence as a camera
        // submission. The private SDK stream never waits on graphics or lends
        // mutable A/B processing buffers to inference.
        if (sync.enable && externalSemaphore_) {
            cudaExternalSemaphoreWaitParams wait{}; wait.params.fence.value = sync.waitValue;
            ThrowIfCudaFailed(cudaWaitExternalSemaphoresAsync(&externalSemaphore_, &wait, 1, stream_),
                              "SuperRes publication graphics wait failed");
            queued = true;
        }
        bool published = false;
        if (taken) {
            if (output.success) {
                if (!superResAutoDisabled_) {
                    LaunchOpaqueAlphaLinear(static_cast<uchar4*>(output.pixels), output.pitch,
                                            output.width, output.height, stream_);
                    queued = true;
                    ThrowIfCudaFailed(cudaMemcpy2DToArrayAsync(superResLevel0Array_, 0, 0,
                        output.pixels, output.pitch, static_cast<std::size_t>(output.width) * sizeof(uchar4),
                        output.height, cudaMemcpyDeviceToDevice, stream_), "SuperRes private output publication failed");
                    superResActive_ = true;
                    superResSourceWidth_ = asyncSuperRes_->config.sourceWidth;
                    superResSourceHeight_ = asyncSuperRes_->config.sourceHeight;
                    superResFactorValue_ = asyncSuperRes_->roi.scaleFactor;
                    superResRoi_ = asyncSuperRes_->roi;
                    superResRoi_.generation = ++superResGeneration_;
                    asyncSuperRes_->publishedAgeMs = std::chrono::duration<float,std::milli>(
                        std::chrono::steady_clock::now() - asyncSuperRes_->requestedAt).count();
                    if (superResLastAverageMs_ < 0)
                        superResStatus_ = "NVIDIA Video Effects SuperRes active";
                    published = true;
                }
            } else {
                superResStatus_ = output.error;
                latchFailure();
            }
            const bool released = maxineProducer_->ReleaseOutput(stream_);
            leased = false;
            ThrowIfCudaFailed(released ? cudaSuccess : cudaErrorUnknown, "SuperRes consumer retirement event failed");
            queued = true;
        } else if (!superResAutoDisabled_ && !maxineProducer_->TrySubmit(level0Array_, asyncSuperRes_->sourceX,
                    asyncSuperRes_->sourceY, stream_, asyncSuperRes_->ticket)) {
            if (maxineProducer_->IsFaulted()) {
                // A failed input snapshot may have queued work before its
                // event failed. Keep the caller's reservation until full drain.
                lastError_ = maxineProducer_->LastError();
                streamFaulted_ = true; valid_ = false;
                return SuperResRefreshResult::Failed;
            }
        } else if (!superResAutoDisabled_) queued = true;
        if (!queued) return SuperResRefreshResult::NoWork;
        if (sync.enable && externalSemaphore_) {
            cudaExternalSemaphoreSignalParams signal{}; signal.params.fence.value = sync.signalValue;
            ThrowIfCudaFailed(cudaSignalExternalSemaphoresAsync(&externalSemaphore_, &signal, 1, stream_),
                              "SuperRes publication signal failed");
        }
        return published ? SuperResRefreshResult::Published : SuperResRefreshResult::Submitted;
    } catch (const std::exception& error) {
        if (leased) (void)maxineProducer_->ReleaseOutput(stream_);
        lastError_ = error.what();
        streamFaulted_ = true; valid_ = false;
        superResRoi_.valid = false; superResActive_ = false;
        return SuperResRefreshResult::Failed;
    }
}

void CudaInteropSurface::UpdateSuperResCache(
    const uchar4* source,
    size_t sourcePitch,
    uchar4* destination,
    size_t destinationPitch,
    unsigned int width,
    unsigned int height,
    const ProcessingSettings& settings) {
    superResActive_ = false;
    superResRoi_.valid = false;
    if (asyncSuperRes_) asyncSuperRes_->enabled = false;

    // SuperRes is a camera-clock cache, not the viewport transform itself.
    // settings.zoomAmount/center describe the requested viewport ROI even
    // though settings.enableZoom remains false for the full-scene pipeline.
    const bool ultraNeedsUpscale =
        settings.mlSuperResUltra1440p &&
        (superResWidth_ > width || superResHeight_ > height);
    const bool requested =
        settings.enableMlSuperRes && superResLevel0Array_ != nullptr &&
        (ultraNeedsUpscale ||
         (!settings.mlSuperResUltra1440p &&
          settings.zoomAmount >= 1.33f));
    if (!requested && superResRequestedLastFrame_) {
        superResAutoDisabled_ = false;
        superResFailureLatched_ = false;
        superResWarmupSamples_ = 0;
        superResTimingSamples_ = 0;
        superResTimingTotalMs_ = 0.0f;
        superResLastAverageMs_ = -1.0f;
        superResStatus_.clear();
    }
    superResRequestedLastFrame_ = requested;
    if (!requested) {
        if (settings.enableMlSuperRes && settings.mlSuperResUltra1440p) {
            superResStatus_ =
                "Ultra uses the native full frame; the camera is already 1440p or higher";
        }
        return;
    }

#if OKUFLOW_ENABLE_TEXT_SR
    if (settings.deferMlSuperResForInteraction) {
        // Never admit a new private model/inference request while the user is
        // navigating. The ordinary spatial cache below uses this same camera
        // frame, so captures/observations cannot inherit an older SR result.
        // Keep the model, failure latch and performance window across input;
        // navigation is not a user toggle and must not defeat the guard.
        if (!superResAutoDisabled_ && !superResFailureLatched_)
            superResStatus_ = "NVIDIA SuperRes paused during viewport navigation";
        return;
    }

    struct SuperResScale {
        unsigned int numerator;
        unsigned int denominator;
    };
    // In viewport-target mode, descending order selects the strongest
    // supported factor that does not exceed the user's requested
    // magnification. Ultra mode instead matches the separately allocated
    // full-frame cache exactly (720p -> 1440p at 2x, 1080p -> 1440p at 4/3x).
    constexpr SuperResScale kSupportedScales[] = {
        {4u, 1u}, {3u, 1u}, {2u, 1u}, {3u, 2u}, {4u, 3u}};
    unsigned int factorNum = 0;
    unsigned int factorDen = 0;
    unsigned int sourceWidth = 0;
    unsigned int sourceHeight = 0;
    unsigned int sourceX = 0;
    unsigned int sourceY = 0;
    const ViewTransform requestedView = settings.spatialViewTransform.valid
        ? settings.spatialViewTransform
        : ComputeViewTransform(width, height, width, height,
                               settings.zoomAmount, settings.zoomCenterX,
                               settings.zoomCenterY, ViewportFitMode::kFill);
    const unsigned int outputWidth = superResWidth_;
    const unsigned int outputHeight = superResHeight_;
    for (const SuperResScale& scale : kSupportedScales) {
        const float factor =
            static_cast<float>(scale.numerator) /
            static_cast<float>(scale.denominator);
        unsigned int candidateWidth = 0;
        unsigned int candidateHeight = 0;
        if (settings.mlSuperResUltra1440p) {
            if (static_cast<std::uint64_t>(width) * scale.numerator !=
                    static_cast<std::uint64_t>(outputWidth) *
                        scale.denominator ||
                static_cast<std::uint64_t>(height) * scale.numerator !=
                    static_cast<std::uint64_t>(outputHeight) *
                        scale.denominator) {
                continue;
            }
            candidateWidth = width;
            candidateHeight = height;
        } else {
            if (settings.zoomAmount + 0.005f < factor ||
                (outputWidth * scale.denominator) % scale.numerator != 0u ||
                (outputHeight * scale.denominator) % scale.numerator != 0u) {
                continue;
            }
            candidateWidth =
                outputWidth * scale.denominator / scale.numerator;
            candidateHeight =
                outputHeight * scale.denominator / scale.numerator;
        }
        if (candidateWidth > width || candidateHeight > height) {
            continue;
        }
        if ((candidateWidth & 1u) != 0u ||
            (candidateHeight & 1u) != 0u ||
            candidateWidth < 160u ||
            !IsSuperResInputHeightSupported(candidateHeight,
                                           scale.numerator, scale.denominator)) {
            continue;
        }
        if (!settings.mlSuperResUltra1440p &&
            !ComputeContainingSourceCrop(requestedView, width, height,
                                         candidateWidth, candidateHeight,
                                         sourceX, sourceY)) {
            continue;
        }
        factorNum = scale.numerator;
        factorDen = scale.denominator;
        sourceWidth = candidateWidth;
        sourceHeight = candidateHeight;
        break;
    }

    if (superResFailureLatched_ &&
        (superResFailSrcWidth_ != sourceWidth ||
         superResFailSrcHeight_ != sourceHeight ||
         superResFailFactorNum_ != factorNum ||
         superResFailFactorDen_ != factorDen ||
         superResTimingStrength_ != std::clamp(settings.mlSuperResStrength, 0.0f, 1.0f))) {
        superResFailureLatched_ = false;
    }
    const auto latchFailure = [&]() {
        superResFailureLatched_ = true;
        superResFailSrcWidth_ = sourceWidth;
        superResFailSrcHeight_ = sourceHeight;
        superResFailFactorNum_ = factorNum;
        superResFailFactorDen_ = factorDen;
    };
    if (superResFailureLatched_) {
        return;
    }
    if (factorNum == 0u) {
        superResStatus_ =
            "Scene dimensions do not support an exact NVIDIA SuperRes scale";
        latchFailure();
        return;
    }

    const float requestedStrength = std::clamp(settings.mlSuperResStrength, 0.0f, 1.0f);
    const auto now = GetTickCount64();
    if (superResRequestedStrength_ != requestedStrength) {
        superResRequestedStrength_ = requestedStrength;
        superResStrengthChangedAt_ = now;
    }
    // Keep the current model while the slider is moving. Only load its final
    // value after 200 ms, instead of reloading on every camera frame.
    const float effectiveStrength = superResTimingStrength_ >= 0.0f &&
            now - superResStrengthChangedAt_ < 200
        ? superResTimingStrength_ : requestedStrength;
    const bool configurationChanged = superResTimingSourceWidth_ != sourceWidth ||
        superResTimingSourceHeight_ != sourceHeight ||
        superResTimingOutputWidth_ != outputWidth ||
        superResTimingOutputHeight_ != outputHeight ||
        superResTimingStrength_ != effectiveStrength;
    if (configurationChanged) {
        // The producer owns model/image reconfiguration after both private
        // producer and consumer work retire; this path only resets accounting.
        superResTimingSourceWidth_ = sourceWidth;
        superResTimingSourceHeight_ = sourceHeight;
        superResTimingOutputWidth_ = outputWidth;
        superResTimingOutputHeight_ = outputHeight;
        superResTimingStrength_ = effectiveStrength;
        superResWarmupSamples_ = 0;
        superResTimingSamples_ = 0;
        superResTimingTotalMs_ = 0.0f;
        superResLastAverageMs_ = -1.0f;
        superResAutoDisabled_ = false;
    }
    if (superResAutoDisabled_) return;

    (void)source; (void)sourcePitch; (void)destination; (void)destinationPitch;
    if (!maxineProducer_) maxineProducer_ = std::make_unique<MaxineAsyncProducer>(cudaDeviceId_);
    if (!asyncSuperRes_) asyncSuperRes_ = std::make_unique<AsyncSuperResState>();
    auto& state = *asyncSuperRes_;
    state.ticket = {currentCameraEpoch_, currentFrameSequence_, processedSceneSerial_,
                    currentSettingsGeneration_, ++superResRequestGeneration_};
    state.config = {sourceWidth, sourceHeight, outputWidth, outputHeight, effectiveStrength};
    state.sourceX = static_cast<std::size_t>(sourceX) * sizeof(uchar4);
    state.sourceY = sourceY;
    state.factorNumerator = factorNum; state.factorDenominator = factorDen;
    state.roi = {true, 0, static_cast<float>(sourceX) / width, static_cast<float>(sourceY) / height,
        static_cast<float>(sourceWidth) / width, static_cast<float>(sourceHeight) / height,
        outputWidth, outputHeight, static_cast<float>(factorNum) / factorDen};
    state.requestedAt = std::chrono::steady_clock::now();
    state.publishedAgeMs = -1;
    state.enabled = true;
    maxineProducer_->Request(state.ticket, state.config);
    // Preparing/loading and inference are independent. The presentation clock
    // snapshots this exact full-scene array only after the private slot is ready.
    superResStatus_ = "NVIDIA Video Effects SuperRes processing asynchronously";

#else
    superResStatus_ =
        "SuperRes support is disabled in this build";
#endif
}

void CudaInteropSurface::UpdateSpatialCache(
    const uchar4* source, size_t sourcePitch,
    uchar4* destination, size_t destinationPitch,
    unsigned int width, unsigned int height,
    const SpatialCacheGeometry& geometry,
    const ProcessingSettings& settings) {
    if (!geometry.valid || !superResLevel0Array_ || superResRoi_.valid) {
        return;
    }
    const auto* roi = reinterpret_cast<const uchar4*>(
        reinterpret_cast<const unsigned char*>(source) +
        static_cast<size_t>(geometry.sourceY) * sourcePitch) + geometry.sourceX;
    if (settings.spatialUpscaler == SpatialUpscaler::kNis) {
        LaunchNisLinear(destination, destinationPitch, roi, sourcePitch,
                        geometry.sourceWidth, geometry.sourceHeight,
                        geometry.outputWidth, geometry.outputHeight,
                        settings.spatialSharpness, stream_);
    } else {
        LaunchFsrEasuRcasLinear(destination, destinationPitch,
                                deviceScratch_, devicePitchScratch_,
                                roi, sourcePitch,
                                geometry.sourceWidth, geometry.sourceHeight,
                                geometry.outputWidth, geometry.outputHeight,
                                settings.spatialSharpness, stream_);
    }
    ThrowIfCudaFailed(cudaMemcpy2DToArrayAsync(
        superResLevel0Array_, 0, 0, destination, destinationPitch,
        static_cast<size_t>(geometry.outputWidth) * sizeof(uchar4),
        geometry.outputHeight, cudaMemcpyDeviceToDevice, stream_),
        "cudaMemcpy2DToArrayAsync spatial cache failed");
    PadSpatialCacheBorder(superResLevel0Array_, destination, destinationPitch,
                          geometry.outputWidth, geometry.outputHeight,
                          superResWidth_, superResHeight_, stream_);
    superResRoi_ = {
        true, ++superResGeneration_,
        static_cast<float>(geometry.sourceX) / width,
        static_cast<float>(geometry.sourceY) / height,
        static_cast<float>(geometry.sourceWidth) / width,
        static_cast<float>(geometry.sourceHeight) / height,
        geometry.outputWidth, geometry.outputHeight,
        static_cast<float>(geometry.outputWidth) / geometry.sourceWidth};
    // IsSuperResActive describes the AI backend, not shared cache validity.
}

// P8 GPU timing consumer: polls (never waits on) the stop event recorded by a
// previous sampled frame and folds the elapsed time into lastGpuFrameMs_.
void CudaInteropSurface::ConsumeProcessTiming() {
    if (!processTimingPending_ || !processTimingStopEvent_) {
        return;
    }
    const cudaError_t query = cudaEventQuery(processTimingStopEvent_);
    if (query == cudaErrorNotReady) {
        return;
    }
    processTimingPending_ = false;
    if (query != cudaSuccess) {
        return;
    }
    float elapsedMs = 0.0f;
    if (cudaEventElapsedTime(&elapsedMs, processTimingStartEvent_,
                             processTimingStopEvent_) == cudaSuccess) {
        lastGpuFrameMs_ = elapsedMs;
    }
    float inputMs = 0.0f;
    float geometryMs = 0.0f;
    float effectsMs = 0.0f;
    float outputMs = 0.0f;
    if (processTimingInputEvent_ && processTimingGeometryEvent_ &&
        processTimingEffectsEvent_ &&
        cudaEventElapsedTime(&inputMs,
                             processTimingStartEvent_,
                             processTimingInputEvent_) == cudaSuccess &&
        cudaEventElapsedTime(&geometryMs,
                             processTimingInputEvent_,
                             processTimingGeometryEvent_) == cudaSuccess &&
        cudaEventElapsedTime(&effectsMs,
                             processTimingGeometryEvent_,
                             processTimingEffectsEvent_) == cudaSuccess &&
        cudaEventElapsedTime(&outputMs,
                             processTimingEffectsEvent_,
                             processTimingStopEvent_) == cudaSuccess) {
        lastGpuStageTimings_ = {
            inputMs,
            geometryMs,
            effectsMs,
            outputMs,
            lastGpuStageTimings_.generation + 1,
        };
    }
}

void CudaInteropSurface::ConsumeStabilizerTiming() {
    if (!stabilizerTimingPending_ || !stabilizerTimingStopEvent_) {
        return;
    }
    const cudaError_t query = cudaEventQuery(stabilizerTimingStopEvent_);
    if (query == cudaErrorNotReady) {
        return;
    }
    stabilizerTimingPending_ = false;
    if (query != cudaSuccess) {
        return;
    }
    float elapsedMs = 0.0f;
    if (cudaEventElapsedTime(&elapsedMs, stabilizerTimingStartEvent_,
                             stabilizerTimingStopEvent_) == cudaSuccess) {
        lastStabilizerMs_ = elapsedMs;
    }
    if (!hostStabDiagnostics_) {
        return;
    }
    const float4 diagnostics = hostStabDiagnostics_[0];
    const float4 correction = hostStabDiagnostics_[1];
    const float4 frameMotion = hostStabDiagnostics_[2];
    const float4 tripodDiagnostics = hostStabDiagnostics_[3];
    const float4 bumpHoldDiagnostics = hostStabDiagnostics_[4];
    if (pendingControlDiagnostics_.frame.sourceEpoch &&
        pendingControlDiagnostics_.frame.submittedAtMs >= controlDiagnostics_.frame.submittedAtMs) {
        auto snapshot = pendingControlDiagnostics_;
        snapshot.readyAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        DecodeControlDiagnosticValues(snapshot,diagnostics.y,tripodDiagnostics.z,
            pendingDiagnosticBumpHold_,bumpHoldDiagnostics.x,bumpHoldDiagnostics.w);
        controlDiagnostics_ = std::move(snapshot);
    }
    pendingControlDiagnostics_ = {};
    const int estimatorTag = static_cast<int>(std::lround(diagnostics.w));
    activeStabilizerEngine_ =
        estimatorTag >= 1 && estimatorTag <= 4 ? estimatorTag - 1 : -1;
    const char* engineName = activeStabilizerEngine_ == 3
                                 ? "CUDA fixed reference"
                                 : "Tracking confidence too low";
    const float correctionPixels =
        std::hypot(correction.x, correction.y);
    char status[320]{};
    if (virtualTripodActive_) {
        if (tripodDiagnostics.z >= 3.5f) {
            std::snprintf(
                status, sizeof(status),
                "Virtual Tripod recovered through reference map | %.0f inliers | correction %.1f px",
                static_cast<double>(diagnostics.x),
                static_cast<double>(correctionPixels));
        } else if (tripodDiagnostics.z >= 2.5f) {
            std::snprintf(
                status, sizeof(status),
                "Virtual Tripod crop limit reached | %.0f inliers | correction %.1f px",
                static_cast<double>(diagnostics.x),
                static_cast<double>(correctionPixels));
        } else if (tripodDiagnostics.z >= 1.5f) {
            std::snprintf(
                status, sizeof(status),
                "Virtual Tripod recovering from a brief reference loss | %.0f rejected frames",
                static_cast<double>(tripodDiagnostics.y));
        } else {
            std::snprintf(
                status, sizeof(status),
                "Virtual Tripod locked | %.0f inliers | correction %.1f px, %.2f deg",
                static_cast<double>(diagnostics.x),
                static_cast<double>(correctionPixels),
                static_cast<double>(correction.z * 57.2957795f));
        }
    } else {
        std::snprintf(
            status, sizeof(status),
            "%s | %.0f inliers | correction %.1f px, %.2f deg",
            engineName, static_cast<double>(diagnostics.x),
            static_cast<double>(correctionPixels),
            static_cast<double>(correction.z * 57.2957795f));
    }
    if (bumpHoldActive_ && bumpHoldDiagnostics.w >= 0.5f) {
        const int bumpMode =
            static_cast<int>(std::lround(bumpHoldDiagnostics.x));
        if (bumpHoldDiagnostics.w < 1.5f) {
            std::snprintf(
                status, sizeof(status),
                "Extra Stable: preparing a sharp, settled frame | sharpness %.0f%%",
                static_cast<double>(bumpHoldDiagnostics.y * 100.0f));
        } else if (bumpMode == 1) {
            std::snprintf(
                status, sizeof(status),
                "Extra Stable: showing the last sharp view | sharpness %.0f%% | motion step %.1f px",
                static_cast<double>(bumpHoldDiagnostics.y * 100.0f),
                static_cast<double>(bumpHoldDiagnostics.z));
        } else if (bumpMode == 2) {
            std::snprintf(
                status, sizeof(status),
                "Extra Stable: returning to the live view | sharpness %.0f%%",
                static_cast<double>(bumpHoldDiagnostics.y * 100.0f));
        } else {
            const std::string tripodStatus(status);
            std::snprintf(status, sizeof(status),
                          "Extra Stable armed (live) | %s",
                          tripodStatus.c_str());
        }
    }
    stabilizerStatus_ = status;

    QString diagnosticLine =
        QString(
            "Stabilizer sample | engine %1 | analysis %2x%3 (%4x%5 source "
            "pixels/sample) | inliers %6 | residual %7 px^2 | "
            "motion %8,%9 px %10 deg | correction %11,%12 px %13 deg | "
            "tripod valid/invalid %14/%15 state %16 | %17 ms")
            .arg(engineName)
            .arg(stabSmallWidth_)
            .arg(stabSmallHeight_)
            .arg(stabFactorX_)
            .arg(stabFactorY_)
            .arg(diagnostics.x, 0, 'f', 0)
            .arg(diagnostics.z, 0, 'f', 3)
            .arg(frameMotion.x, 0, 'f', 2)
            .arg(frameMotion.y, 0, 'f', 2)
            .arg(frameMotion.z * 57.2957795f, 0, 'f', 3)
            .arg(correction.x, 0, 'f', 2)
            .arg(correction.y, 0, 'f', 2)
            .arg(correction.z * 57.2957795f, 0, 'f', 3)
            .arg(tripodDiagnostics.x, 0, 'f', 0)
            .arg(tripodDiagnostics.y, 0, 'f', 0)
            .arg(tripodDiagnostics.z, 0, 'f', 0)
            .arg(lastStabilizerMs_, 0, 'f', 2);
    if (bumpHoldActive_) {
        diagnosticLine +=
            QString(" | bump mode %1 sharp %2% step %3 px")
                .arg(bumpHoldDiagnostics.x, 0, 'f', 0)
                .arg(bumpHoldDiagnostics.y * 100.0f, 0, 'f', 0)
                .arg(bumpHoldDiagnostics.z, 0, 'f', 2);
    }
    qInfo().noquote() << diagnosticLine;
}

ControlDiagnosticSnapshot CudaInteropSurface::ControlDiagnostics() {
    if (!valid_ || streamFaulted_) return {};
    ConsumeStabilizerTiming();
    return controlDiagnostics_;
}


} // namespace okuflow

#endif // OKUFLOW_HAS_CUDA_EXT_MEMORY

#endif // _WIN32
