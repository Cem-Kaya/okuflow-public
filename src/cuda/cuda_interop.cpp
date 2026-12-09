#ifdef _WIN32

#include "cuda_interop_internal.hpp"

#if OKUFLOW_HAS_CUDA_EXT_MEMORY

namespace okuflow {

namespace cuda_interop_internal {
std::atomic<int> gInjectedUctTemporalFailures{0};
std::atomic<int> gInjectedUctSnapshotFailures{0};
bool EnsureCudaDriverInitialized()
{
    static std::once_flag initFlag;
    static CUresult initResult = CUDA_SUCCESS;
    std::call_once(initFlag, []() {
        initResult = cuInit(0);
    });
    if (initResult != CUDA_SUCCESS) {
        qWarning() << "cuInit failed" << static_cast<int>(initResult);
        return false;
    }
    return true;
}
} // namespace cuda_interop_internal

namespace {
static_assert(sizeof(BumpHoldProvenance) == sizeof(uct::HoldProvenanceRecord) &&
                  offsetof(BumpHoldProvenance, displayedFrame) == offsetof(uct::HoldProvenanceRecord, displayedFrame) &&
                  offsetof(BumpHoldProvenance, heldFrame) == offsetof(uct::HoldProvenanceRecord, heldFrame) &&
                  offsetof(BumpHoldProvenance, state) == offsetof(uct::HoldProvenanceRecord, state) &&
                  offsetof(BumpHoldProvenance, heldValid) == offsetof(uct::HoldProvenanceRecord, heldValid) &&
                  offsetof(BumpHoldProvenance, blendAlpha) == offsetof(uct::HoldProvenanceRecord, blendAlpha),
              "Extra Stable record layout differs between CUDA and UCT");
}


void CudaInteropSurface::InjectUctAllocationFailureForTesting(UctAllocationFault which)
{
    ++(which == UctAllocationFault::TemporalHistory ? gInjectedUctTemporalFailures
                                                    : gInjectedUctSnapshotFailures);
}

void CudaInteropSurface::EnableUctAnalysis(bool enabled)
{
    if (!enabled && uctAnalysisEnabled_) {
        uctAnalysisFrame_.reset();
        uctAnalysisPool_.reset(); // cleanup never waits on the presentation thread
        uctLastCaptureMs_ = 0;
    }
    if (enabled != uctAnalysisEnabled_) {
        ResetUctTemporalHistory();
        ClearUctAllocationFailures(); // an explicit toggle may retry once
    }
    uctAnalysisEnabled_ = enabled;
}


bool CudaInteropSurface::UctAnalysisFailed() const
{
    // A missing media replay snapshot stays reported while paired smoothing
    // is wanted, even when the live EMA itself keeps succeeding.
    const bool snapshotFailed = uctSnapshotFailed_ && uctAnalysisEnabled_ &&
        frameReprocessing_ && frameReprocessing_->uctSmoothedWanted;
    return uctTemporalFailed_ || snapshotFailed ||
           (uctAnalysisPool_ && uctAnalysisPool_->HasFailure());
}

void CudaInteropSurface::EnableFrameReprocessing() {
    if (frameReprocessing_ || !valid_) return;
    ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "Media replay CUDA device selection failed");
    auto state = std::make_unique<FrameReprocessingState>();
    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&state->geometry), &state->geometryPitch,
        static_cast<size_t>(width_) * sizeof(uchar4), height_), "Media geometry snapshot allocation failed");
    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&state->preKeystone), &state->preKeystonePitch,
        static_cast<size_t>(width_) * sizeof(uchar4), height_), "Media pre-keystone snapshot allocation failed");
    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&state->temporal), &state->temporalPitch,
        static_cast<size_t>(width_) * sizeof(float4), height_), "Media temporal snapshot allocation failed");
    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&state->mask), &state->maskPitch,
        width_, height_), "Media text snapshot allocation failed");
    // The UCT temporal/smoothed snapshots (~20 B/pixel) are intentionally
    // not allocated here: they stay null until EnsureUctSnapshotBuffers()
    // runs on the first frame that actually wants UCT temporal smoothing,
    // so media surfaces without UCT (or without smoothing) pay nothing.
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&state->levels), sizeof(float2)),
        "Media contrast snapshot allocation failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&state->hold), sizeof(BumpHoldProvenance)),
        "Media Extra Stable record allocation failed");
    frameReprocessing_ = std::move(state);
}

void CudaInteropSurface::ResetFrameHistory() {
    ResetTemporalHistory();
    ResetStabilization();
    ResetKeystone();
    ResetTextClarityHistory();
    autoLevelsValid_ = false;
    focusScoreValid_ = false;
    discardFocusCopy_ = focusCopyPending_;
    uctAnalysisFrame_.reset();
    uctLastCaptureMs_ = 0;
    if (frameReprocessing_) frameReprocessing_->holdRecorded = false;
    if (frameReprocessing_) { frameReprocessing_->valid = false; frameReprocessing_->keystoneDirty = false; frameReprocessing_->uctTemporalValid = false; frameReprocessing_->uctSmoothedValid = false; frameReprocessing_->uctSmoothedWanted = false; frameReprocessing_->uctPreFrameHistory = false; frameReprocessing_->uctSmoothedRevoked = false; }
    // Revocation preserves the independent model and performance/failure latches.
    InvalidateSuperResRequest();
}

bool CudaInteropSurface::RefreshUctAnalysis(const FenceSyncParams& sync) {
    if (!valid_ || !uctAnalysisEnabled_ || !frameReprocessing_ ||
        !frameReprocessing_->valid || uctAnalysisFrame_) return false;
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - uctLastCaptureMs_ < 80) return false;
    // A frame that wanted the temporal EMA never falls back to a raw capture
    // here. Only a true reset (such as a paused UCT re-enable) may rebuild
    // its paired image, as a new one-frame history seeded from the saved
    // current geometry. An actual smoothing or snapshot failure publishes
    // nothing and leaves the health state recorded by ProcessFrame intact.
    auto& saved = *frameReprocessing_;
    const bool regenerate = saved.uctSmoothedWanted && !saved.uctSmoothedValid &&
        saved.uctSmoothedRevoked;
    if (saved.uctSmoothedWanted && !saved.uctSmoothedValid && !regenerate)
        return false;
    try {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "Media analysis CUDA device selection failed");
        if (sync.enable && externalSemaphore_) {
            cudaExternalSemaphoreWaitParams wait{}; wait.params.fence.value = sync.waitValue;
            ThrowIfCudaFailed(cudaWaitExternalSemaphoresAsync(&externalSemaphore_, &wait, 1, stream_),
                "Media analysis graphics wait failed");
        }
        if (regenerate) RegenerateUctSmoothedSnapshot();
        if (!uctAnalysisPool_) uctAnalysisPool_ = std::make_unique<uct::AnalysisPool>();
        uct::SharedDeviceImage frame;
        if (saved.uctSmoothedValid)
            frame = uctAnalysisPool_->CapturePair(saved.uctSmoothed, saved.uctSmoothedPitch,
                saved.geometry, saved.geometryPitch, width_, height_, stream_,
                saved.epoch, saved.frame, saved.appearance,
                saved.uctSmoothedHistoryEpoch, saved.uctSmoothedSeedFrame,
                saved.uctSmoothedBlendCount, saved.uctSmoothedAlpha);
        else if (!saved.uctSmoothedWanted)
            frame = uctAnalysisPool_->Capture(saved.geometry, saved.geometryPitch, width_, height_,
                stream_, saved.epoch, saved.frame, saved.appearance,
                saved.holdRecorded ? saved.hold : nullptr);
        if (frame) { uctAnalysisFrame_ = std::move(frame); uctLastCaptureMs_ = now; }
        // Even a busy analysis pool may have queued a wait. Always close the
        // reservation once we begin submitting work to the private timeline.
        if (sync.enable && externalSemaphore_) {
            cudaExternalSemaphoreSignalParams signal{}; signal.params.fence.value = sync.signalValue;
            ThrowIfCudaFailed(cudaSignalExternalSemaphoresAsync(&externalSemaphore_, &signal, 1, stream_),
                "Media analysis signal failed");
        }
        return true;
    } catch (const std::exception& error) {
        lastError_ = error.what(); streamFaulted_ = true; valid_ = false;
        return false;
    }
}


void CudaInteropSurface::SwapMediaOutputBindings() noexcept {
    auto& other = *alternateOutput_;
    retainedMainTexture_.Swap(other.texture); retainedSuperResTexture_.Swap(other.cache);
    retainedSharedFence_.Swap(other.fence);
    std::swap(externalMemory_, other.memory); std::swap(mipArray_, other.mip);
    std::swap(level0Array_, other.array); std::swap(surfaceObject_, other.surface);
    std::swap(superResExternalMemory_, other.cacheMemory); std::swap(superResMipArray_, other.cacheMip);
    std::swap(superResLevel0Array_, other.cacheArray); std::swap(superResSurfaceObject_, other.cacheSurface);
    std::swap(externalSemaphore_, other.semaphore);
}

bool CudaInteropSurface::ConfigureMediaOutputBuffer(ID3D12Resource* texture,
    ID3D12Resource* cache, ID3D12Fence* fence) {
    if (!valid_ || !frameReprocessing_ || alternateOutput_ || !texture || !cache || !fence) return false;
    const auto desc = texture->GetDesc(); const auto cacheDesc = cache->GetDesc();
    if (desc.Width != width_ || desc.Height != height_ || desc.Format != format_ ||
        cacheDesc.Width != superResWidth_ || cacheDesc.Height != superResHeight_ || cacheDesc.Format != format_)
        return false;
    Microsoft::WRL::ComPtr<ID3D12Device> device, otherDevice, cacheDevice, fenceDevice;
    if (FAILED(retainedMainTexture_->GetDevice(IID_PPV_ARGS(&device))) ||
        FAILED(texture->GetDevice(IID_PPV_ARGS(&otherDevice))) ||
        FAILED(cache->GetDevice(IID_PPV_ARGS(&cacheDevice))) || FAILED(fence->GetDevice(IID_PPV_ARGS(&fenceDevice))) ||
        device.Get() != otherDevice.Get() || device.Get() != cacheDevice.Get() || device.Get() != fenceDevice.Get()) return false;
    alternateOutput_ = std::make_unique<AlternateOutput>();
    SwapMediaOutputBindings(); // park output zero, construct output one in the empty bindings
    retainedMainTexture_ = texture; retainedSuperResTexture_ = cache; retainedSharedFence_ = fence;
    bool configured = false;
    try {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "Alternate output device selection failed");
        CreateSurfaceFromResource(device.Get(), texture);
        CreateSuperResSurfaceFromResource(device.Get(), cache);
        ImportFenceSemaphore(device.Get(), fence);
        configured = true;
    } catch (const std::exception& error) { lastError_ = error.what(); }
    SwapMediaOutputBindings(); // output zero remains selected, including on partial failure
    if (!configured) alternateOutput_.reset(); // no work has ever referenced output one
    return configured;
}

bool CudaInteropSurface::SelectMediaOutputBuffer(unsigned index) {
    if (index == mediaOutputIndex_) return valid_ && !streamFaulted_;
    if (index > 1 || !alternateOutput_ || !PollIdle()) return false;
    SwapMediaOutputBindings();
    mediaOutputIndex_ = index;
    return true;
}

CudaInteropSurface::CudaInteropSurface(ID3D12Resource* texture,
                                       ID3D12Resource* superResTexture,
                                       ID3D12Fence* sharedFence,
                                       ID3D12Resource* originalTexture)
    : retainedMainTexture_(texture), retainedSuperResTexture_(superResTexture),
      retainedOriginalTexture_(originalTexture), retainedSharedFence_(sharedFence) {
    try {
        Initialize(texture, superResTexture, sharedFence, originalTexture);
        valid_ = true;
        lastError_.clear();
    } catch (const std::exception& e) {
        qWarning() << "CudaInteropSurface init failed:" << e.what();
        valid_ = false;
        lastError_ = e.what();
        if (!SynchronizeStream()) { QuarantineGpuResources(); return; }
        ReleaseMappedExternalImage(&surfaceObject_, mipArray_, level0Array_,
                                   externalMemory_, "scene");
        ReleaseMappedExternalImage(&superResSurfaceObject_, superResMipArray_,
                                   superResLevel0Array_, superResExternalMemory_,
                                   "SuperRes cache");
        ReleaseMappedExternalImage(nullptr, originalMipArray_,
                                   originalLevel0Array_, originalExternalMemory_,
                                   "original recording");
        if (externalSemaphore_ != nullptr) {
            cudaDestroyExternalSemaphore(externalSemaphore_);
            externalSemaphore_ = nullptr;
        }
        if (stream_ != nullptr) {
            cudaStreamDestroy(stream_);
            stream_ = nullptr;
        }
    }
}

// ProcessFrame() returns with kernels still queued on stream_ when fence sync is
// active, so every teardown path must drain the stream before releasing resources
// the queued work references (surface object, external memory, device buffers).
bool CudaInteropSurface::WaitForIdle() noexcept {
    return SynchronizeStream();
}

bool CudaInteropSurface::PollIdle() noexcept {
    if (streamFaulted_) return false;
    if (stream_ == nullptr) return true;
    if (cudaDeviceId_ >= 0 && cudaSetDevice(cudaDeviceId_) != cudaSuccess) {
        streamFaulted_ = true; valid_ = false; return false;
    }
    const auto status = cudaStreamQuery(stream_);
    if (status == cudaSuccess) return true;
    if (status != cudaErrorNotReady) { streamFaulted_ = true; valid_ = false; }
    return false;
}

std::shared_ptr<AsyncCleanup> CudaInteropSurface::BeginCaptureInteropCleanup(std::shared_ptr<void> producerKeepAlive, bool atProcessExit) {
    // Admission and detachment happen on the GUI thread only after both the
    // producer and full consumer stream are quiescent. The worker holds no
    // surface, presenter, app or facade pointer.
    if (d3d11PrepareSlot_) {
        ID3D11Texture2D* finishedIdentity = nullptr;
        std::string finishedError;
        (void)AdoptPreparedImport(finishedIdentity, finishedError);
        if (d3d11PrepareSlot_) return {}; // import worker still running
    }
    if (!PollIdle() || !PollCaptureCopy()) return {};
    auto imports = std::make_shared<std::vector<std::unique_ptr<D3D11InteropState>>>();
    if (d3d11Interop_) imports->push_back(std::move(d3d11Interop_));
    for (auto& entry : d3d11ImportCache_) {
        if (entry) imports->push_back(std::move(entry));
    }
    d3d11ImportCache_.clear();
    const auto device = cudaDeviceId_;
    return AsyncCleanup::Start([imports,device,atProcessExit,producerKeepAlive = std::move(producerKeepAlive)] {
        bool ok = true;
        for (auto& entry : *imports) {
            if (entry) ok = DestroyD3D11Import(*entry, device, atProcessExit) && ok;
        }
        return ok;
    });
}

bool CudaInteropSurface::SynchronizeStream() noexcept {
    if (streamFaulted_) return false;
    if (stream_ == nullptr) return true;
    if (cudaDeviceId_ >= 0 && cudaSetDevice(cudaDeviceId_) != cudaSuccess) {
        streamFaulted_ = true;
        valid_ = false;
        return false;
    }
    const auto started = GetTickCount64();
    for (;;) {
        const cudaError_t status = cudaStreamQuery(stream_);
        if (status == cudaSuccess) return true;
        if (status != cudaErrorNotReady || GetTickCount64() - started >= 1000) {
            qWarning() << "CUDA stream drain failed or exceeded its deadline; retaining GPU resources";
            streamFaulted_ = true;
            valid_ = false;
            return false;
        }
        Sleep(1);
    }
}

void CudaInteropSurface::QuarantineGpuResources() noexcept {
    // Raw CUDA allocations/handles deliberately remain allocated. Preserve
    // owning C++ states and D3D storage too: releasing either is unsafe while
    // queued work may still use the destination or imported camera source.
    (void)d3d11Interop_.release();
    for (auto& entry : d3d11ImportCache_) (void)entry.release();
    LeakPrepareSlot();
    (void)maxineProducer_.release();
    (void)asyncSuperRes_.release();
    (void)frameReprocessing_.release();
    (void)alternateOutput_.release();
    d3d12Device_.Detach();
    retainedMainTexture_.Detach();
    retainedSuperResTexture_.Detach();
    retainedOriginalTexture_.Detach();
    retainedSharedFence_.Detach();
}

CudaInteropSurface::~CudaInteropSurface() {
    if (!SynchronizeStream()) { QuarantineGpuResources(); return; }
    ResetCaptureInterop();
    RetirePrepareSlotAtDestruction();

    ReleaseSuperRes();
    if (streamFaulted_) { QuarantineGpuResources(); return; }
    ReleasePinnedUploadRing();
    ReleaseDeviceBuffers();

    frameReprocessing_.reset();
    alternateOutput_.reset();

    if (processTimingStartEvent_) {
        cudaEventDestroy(processTimingStartEvent_);
        processTimingStartEvent_ = nullptr;
    }
    if (processTimingInputEvent_) {
        cudaEventDestroy(processTimingInputEvent_);
        processTimingInputEvent_ = nullptr;
    }
    if (processTimingGeometryEvent_) {
        cudaEventDestroy(processTimingGeometryEvent_);
        processTimingGeometryEvent_ = nullptr;
    }
    if (processTimingEffectsEvent_) {
        cudaEventDestroy(processTimingEffectsEvent_);
        processTimingEffectsEvent_ = nullptr;
    }
    if (processTimingStopEvent_) {
        cudaEventDestroy(processTimingStopEvent_);
        processTimingStopEvent_ = nullptr;
    }
    processTimingPending_ = false;

    ReleaseMappedExternalImage(&surfaceObject_, mipArray_, level0Array_,
                               externalMemory_, "scene");
    ReleaseMappedExternalImage(&superResSurfaceObject_, superResMipArray_,
                               superResLevel0Array_, superResExternalMemory_,
                               "SuperRes cache");
    ReleaseMappedExternalImage(nullptr, originalMipArray_,
                               originalLevel0Array_, originalExternalMemory_,
                               "original recording");

    if (externalSemaphore_ != nullptr) {
        cudaDestroyExternalSemaphore(externalSemaphore_);
        externalSemaphore_ = nullptr;
    }

    if (stream_ != nullptr) {
        cudaStreamDestroy(stream_);
        stream_ = nullptr;
    }

}

void CudaInteropSurface::AbandonCaptureInterop() noexcept {
    // Losing producer quiescence must never enter CUDA/D3D release routines.
    // Preserve mappings, source storage, completion event, and session lease.
    (void)d3d11Interop_.release();
    for (auto& entry : d3d11ImportCache_) (void)entry.release();
    LeakPrepareSlot();
}

void CudaInteropSurface::ResetCaptureInterop(bool atProcessExit) {
    if (!d3d11Interop_ && d3d11ImportCache_.empty()) {
        return;
    }
    if (cudaDeviceId_ >= 0) {
        const cudaError_t deviceStatus = cudaSetDevice(cudaDeviceId_);
        if (deviceStatus != cudaSuccess) {
            qWarning() << "cudaSetDevice while releasing camera interop failed:"
                       << cudaGetErrorString(deviceStatus);
        }
    }
    // Each import is released only after its own copy proved complete.
    // Pending copies, the legacy atProcessExit retention, and unprovable
    // destruction keep their entry (or leak it) instead of freeing live work.
    const auto resetOne = [&](std::unique_ptr<D3D11InteropState>& entry) {
        if (!entry) return;
        if (!PollImportCopy(*entry)) return;
        if (DestroyD3D11Import(*entry, cudaDeviceId_, atProcessExit)) {
            entry.reset();
        } else if (atProcessExit && entry->resource) {
            (void)entry.release();
        }
    };
    resetOne(d3d11Interop_);
    for (auto& entry : d3d11ImportCache_) resetOne(entry);
    d3d11ImportCache_.erase(
        std::remove_if(d3d11ImportCache_.begin(), d3d11ImportCache_.end(),
                       [](const std::unique_ptr<D3D11InteropState>& entry) {
                           return !entry;
                       }),
        d3d11ImportCache_.end());
}

bool CudaInteropSurface::SelectCudaDeviceMatching(LUID adapterLuid) {
    int deviceCount = 0;
    ThrowIfCudaFailed(cudaGetDeviceCount(&deviceCount), "cudaGetDeviceCount failed");

    bool matched = false;
    cudaDeviceProp matchedProps{};

    for (int deviceId = 0; deviceId < deviceCount; ++deviceId) {
        cudaDeviceProp properties{};
        ThrowIfCudaFailed(cudaGetDeviceProperties(&properties, deviceId), "cudaGetDeviceProperties failed");

        LUID deviceLuid{};
        if (QueryDeviceLuid(deviceId, deviceLuid) &&
            std::memcmp(&adapterLuid, &deviceLuid, sizeof(LUID)) == 0) {
            matched = true;
            matchedProps = properties;
            ThrowIfCudaFailed(cudaSetDevice(deviceId), "cudaSetDevice failed");
            cudaDeviceId_ = deviceId;
            qInfo() << "CUDA device" << deviceId << properties.name << "matches DXGI adapter";
            break;
        }
    }

    if (!matched) {
        lastError_ =
            deviceCount > 0
                ? "No CUDA device matches the D3D12 adapter. GPU processing "
                  "was disabled to prevent cross-adapter interop corruption."
                : "No CUDA devices are available.";
        qWarning() << QString::fromStdString(lastError_);
        return false;
    }

    qInfo() << "Using CUDA device" << cudaDeviceId_ << matchedProps.name
            << "compute capability" << matchedProps.major << matchedProps.minor;
    return true;
}

bool CudaInteropSurface::CreateSurfaceFromResource(ID3D12Device* device, ID3D12Resource* texture) {
    WindowsSecurityAttributes securityAttributes;

    HANDLE sharedHandle = nullptr;
    ThrowIfFailed(device->CreateSharedHandle(texture,
                                             securityAttributes.get(),
                                             GENERIC_ALL,
                                             nullptr,
                                             &sharedHandle),
                  "Failed to create shared handle for D3D12 resource");
    qInfo() << "Created shared D3D12 resource handle for CUDA interop";

    D3D12_RESOURCE_DESC desc = texture->GetDesc();
    width_ = static_cast<UINT>(desc.Width);
    height_ = static_cast<UINT>(desc.Height);
    format_ = desc.Format;

    D3D12_RESOURCE_ALLOCATION_INFO allocationInfo = device->GetResourceAllocationInfo(0, 1, &desc);

    cudaExternalMemoryHandleDesc memoryDesc{};
    memoryDesc.type = cudaExternalMemoryHandleTypeD3D12Resource;
    memoryDesc.handle.win32.handle = sharedHandle;
    memoryDesc.size = allocationInfo.SizeInBytes;
    memoryDesc.flags = cudaExternalMemoryDedicated;

    auto cleanupHandle = [&sharedHandle]() {
        if (sharedHandle) {
            CloseHandle(sharedHandle);
            sharedHandle = nullptr;
        }
    };

    try {
        qInfo() << "Importing external memory (size" << static_cast<unsigned long long>(allocationInfo.SizeInBytes)
                << ", flags=cudaExternalMemoryDedicated)";
        ThrowIfCudaFailed(cudaImportExternalMemory(&externalMemory_, &memoryDesc),
                          "cudaImportExternalMemory failed");
        qInfo() << "Imported external memory for CUDA (size" << static_cast<unsigned long long>(allocationInfo.SizeInBytes) << ")";
        cleanupHandle();

        cudaExternalMemoryMipmappedArrayDesc arrayDesc{};
        arrayDesc.offset = 0;
        arrayDesc.numLevels = 1;
        arrayDesc.extent = make_cudaExtent(width_, height_, 1);
        arrayDesc.formatDesc = MakeChannelDescForFormat(format_);
        arrayDesc.flags = cudaArraySurfaceLoadStore | cudaArrayColorAttachment;

        ThrowIfCudaFailed(cudaExternalMemoryGetMappedMipmappedArray(&mipArray_, externalMemory_, &arrayDesc),
                          "cudaExternalMemoryGetMappedMipmappedArray failed");
        ThrowIfCudaFailed(cudaGetMipmappedArrayLevel(&level0Array_, mipArray_, 0),
                          "cudaGetMipmappedArrayLevel failed");

        cudaResourceDesc resourceDesc{};
        resourceDesc.resType = cudaResourceTypeArray;
        resourceDesc.res.array.array = level0Array_;
        ThrowIfCudaFailed(cudaCreateSurfaceObject(&surfaceObject_, &resourceDesc),
                          "cudaCreateSurfaceObject failed");

        if (!stream_) ThrowIfCudaFailed(cudaStreamCreate(&stream_), "cudaStreamCreate failed");
    } catch (const std::exception& e) {
        lastError_ = e.what();
        qWarning() << "CreateSurfaceFromResource exception:" << e.what();
        cleanupHandle();
        throw;
    }

    cachedKernelRadius_ = -1;
    cachedKernelSigma_ = 0.0f;
    kernelUploaded_ = false;
    qInfo() << "CUDA external memory imported successfully (" << width_ << "x" << height_ << ")";
    return true;
}

bool CudaInteropSurface::CreateSuperResSurfaceFromResource(
    ID3D12Device* device,
    ID3D12Resource* texture) {
    if (!texture) {
        return true;
    }

    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    if (desc.Format != format_) {
        throw std::invalid_argument(
            "SuperRes cache texture format must match the primary CUDA surface");
    }
    superResWidth_ = static_cast<UINT>(desc.Width);
    superResHeight_ = desc.Height;

    WindowsSecurityAttributes securityAttributes;
    HANDLE sharedHandle = nullptr;
    ThrowIfFailed(device->CreateSharedHandle(texture,
                                             securityAttributes.get(),
                                             GENERIC_ALL,
                                             nullptr,
                                             &sharedHandle),
                  "Failed to create shared handle for SuperRes cache");
    const D3D12_RESOURCE_ALLOCATION_INFO allocationInfo =
        device->GetResourceAllocationInfo(0, 1, &desc);

    cudaExternalMemoryHandleDesc memoryDesc{};
    memoryDesc.type = cudaExternalMemoryHandleTypeD3D12Resource;
    memoryDesc.handle.win32.handle = sharedHandle;
    memoryDesc.size = allocationInfo.SizeInBytes;
    memoryDesc.flags = cudaExternalMemoryDedicated;

    const auto closeHandle = [&sharedHandle]() {
        if (sharedHandle) {
            CloseHandle(sharedHandle);
            sharedHandle = nullptr;
        }
    };

    try {
        ThrowIfCudaFailed(
            cudaImportExternalMemory(&superResExternalMemory_, &memoryDesc),
            "cudaImportExternalMemory for SuperRes cache failed");
        closeHandle();

        cudaExternalMemoryMipmappedArrayDesc arrayDesc{};
        arrayDesc.offset = 0;
        arrayDesc.numLevels = 1;
        arrayDesc.extent = make_cudaExtent(superResWidth_, superResHeight_, 1);
        arrayDesc.formatDesc = MakeChannelDescForFormat(format_);
        arrayDesc.flags =
            cudaArraySurfaceLoadStore | cudaArrayColorAttachment;
        ThrowIfCudaFailed(
            cudaExternalMemoryGetMappedMipmappedArray(
                &superResMipArray_, superResExternalMemory_, &arrayDesc),
            "cudaExternalMemoryGetMappedMipmappedArray for SuperRes cache failed");
        ThrowIfCudaFailed(
            cudaGetMipmappedArrayLevel(
                &superResLevel0Array_, superResMipArray_, 0),
            "cudaGetMipmappedArrayLevel for SuperRes cache failed");

        cudaResourceDesc resourceDesc{};
        resourceDesc.resType = cudaResourceTypeArray;
        resourceDesc.res.array.array = superResLevel0Array_;
        ThrowIfCudaFailed(
            cudaCreateSurfaceObject(&superResSurfaceObject_, &resourceDesc),
            "cudaCreateSurfaceObject for SuperRes cache failed");
    } catch (...) {
        closeHandle();
        throw;
    }

    qInfo() << "CUDA SuperRes cache surface imported successfully ("
            << superResWidth_ << "x" << superResHeight_ << ")";
    return true;
}

bool CudaInteropSurface::CreateOriginalSurfaceFromResource(
    ID3D12Device* device,
    ID3D12Resource* texture) {
    if (!texture) {
        return true;
    }

    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    if (desc.Format != format_ ||
        desc.Width != width_ ||
        desc.Height != height_) {
        throw std::invalid_argument(
            "Original recording texture must match the primary CUDA surface");
    }
    originalWidth_ = static_cast<UINT>(desc.Width);
    originalHeight_ = desc.Height;

    WindowsSecurityAttributes securityAttributes;
    HANDLE sharedHandle = nullptr;
    ThrowIfFailed(device->CreateSharedHandle(texture,
                                             securityAttributes.get(),
                                             GENERIC_ALL,
                                             nullptr,
                                             &sharedHandle),
                  "Failed to create shared handle for original recording surface");
    const D3D12_RESOURCE_ALLOCATION_INFO allocationInfo =
        device->GetResourceAllocationInfo(0, 1, &desc);

    cudaExternalMemoryHandleDesc memoryDesc{};
    memoryDesc.type = cudaExternalMemoryHandleTypeD3D12Resource;
    memoryDesc.handle.win32.handle = sharedHandle;
    memoryDesc.size = allocationInfo.SizeInBytes;
    memoryDesc.flags = cudaExternalMemoryDedicated;

    const auto closeHandle = [&sharedHandle]() {
        if (sharedHandle) {
            CloseHandle(sharedHandle);
            sharedHandle = nullptr;
        }
    };

    try {
        ThrowIfCudaFailed(
            cudaImportExternalMemory(&originalExternalMemory_, &memoryDesc),
            "cudaImportExternalMemory for original recording surface failed");
        closeHandle();

        cudaExternalMemoryMipmappedArrayDesc arrayDesc{};
        arrayDesc.offset = 0;
        arrayDesc.numLevels = 1;
        arrayDesc.extent =
            make_cudaExtent(originalWidth_, originalHeight_, 1);
        arrayDesc.formatDesc = MakeChannelDescForFormat(format_);
        arrayDesc.flags =
            cudaArraySurfaceLoadStore | cudaArrayColorAttachment;
        ThrowIfCudaFailed(
            cudaExternalMemoryGetMappedMipmappedArray(
                &originalMipArray_, originalExternalMemory_, &arrayDesc),
            "cudaExternalMemoryGetMappedMipmappedArray for original recording surface failed");
        ThrowIfCudaFailed(
            cudaGetMipmappedArrayLevel(
                &originalLevel0Array_, originalMipArray_, 0),
            "cudaGetMipmappedArrayLevel for original recording surface failed");
    } catch (...) {
        closeHandle();
        throw;
    }

    qInfo() << "CUDA original recording surface imported successfully ("
            << originalWidth_ << "x" << originalHeight_ << ")";
    return true;
}

void CudaInteropSurface::Initialize(ID3D12Resource* texture,
                                    ID3D12Resource* superResTexture,
                                    ID3D12Fence* sharedFence,
                                    ID3D12Resource* originalTexture) {
    if (!texture) {
        throw std::invalid_argument("Cannot initialize CUDA interop with null resource");
    }

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    ThrowIfFailed(texture->GetDevice(IID_PPV_ARGS(&device)), "Failed to query ID3D12Device from resource");
    d3d12Device_ = device;

    LUID adapterLuid = device->GetAdapterLuid();
    if (!SelectCudaDeviceMatching(adapterLuid)) {
        throw std::runtime_error("No CUDA device matches the D3D12 adapter LUID");
    }

    CreateSurfaceFromResource(device.Get(), texture);
    CreateSuperResSurfaceFromResource(device.Get(), superResTexture);
    CreateOriginalSurfaceFromResource(device.Get(), originalTexture);

    if (sharedFence != nullptr) {
        ImportFenceSemaphore(device.Get(), sharedFence);
    }
}

bool CudaInteropSurface::EnsureDeviceBuffers(unsigned int width, unsigned int height, CudaBufferFormat format) {
    CudaBufferFormat resolvedFormat = format;
    if (format == CudaBufferFormat::kRgba16F) {
        if (!gWarnedFp16Unsupported) {
            qWarning() << "CUDA staging format RGBA16F not yet implemented; falling back to RGBA8";
            gWarnedFp16Unsupported = true;
        }
        resolvedFormat = CudaBufferFormat::kRgba8;
    }

    if (deviceBufferA_ && deviceBufferB_ &&
        deviceWidth_ == width && deviceHeight_ == height &&
        bufferFormat_ == resolvedFormat) {
        return true;
    }

    ReleaseDeviceBuffers();
    if (streamFaulted_) return false;

    size_t pitch = 0;
    if (cudaDeviceId_ >= 0) {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "cudaSetDevice failed");
    }

    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&deviceBufferA_), &devicePitchA_,
                                      static_cast<size_t>(width) * sizeof(uchar4), height),
                      "cudaMallocPitch buffer A failed");
    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&deviceBufferB_), &devicePitchB_,
                                      static_cast<size_t>(width) * sizeof(uchar4), height),
                      "cudaMallocPitch buffer B failed");
    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&deviceScratch_), &devicePitchScratch_,
                                      static_cast<size_t>(width) * sizeof(uchar4), height),
                      "cudaMallocPitch scratch buffer failed");

    deviceWidth_ = width;
    deviceHeight_ = height;
    bufferFormat_ = resolvedFormat;
    return true;
}

void CudaInteropSurface::ImportFenceSemaphore(ID3D12Device* device, ID3D12Fence* fence) {
    if (!device || !fence) {
        return;
    }

    WindowsSecurityAttributes securityAttributes;
    HANDLE fenceHandle = nullptr;
    ThrowIfFailed(device->CreateSharedHandle(fence,
                                            securityAttributes.get(),
                                            GENERIC_ALL,
                                            nullptr,
                                            &fenceHandle),
                  "Failed to create shared handle for D3D12 fence");

    auto cleanupHandle = [&]() {
        if (fenceHandle) {
            CloseHandle(fenceHandle);
            fenceHandle = nullptr;
        }
    };

    cudaExternalSemaphoreHandleDesc semaphoreDesc{};
    semaphoreDesc.type = cudaExternalSemaphoreHandleTypeD3D12Fence;
    semaphoreDesc.handle.win32.handle = fenceHandle;
    semaphoreDesc.flags = 0;

    try {
        ThrowIfCudaFailed(cudaImportExternalSemaphore(&externalSemaphore_, &semaphoreDesc),
                          "cudaImportExternalSemaphore failed");
        qInfo() << "Imported shared D3D12 fence into CUDA";
    } catch (...) {
        cleanupHandle();
        throw;
    }

    cleanupHandle();
}

void CudaInteropSurface::ReleaseDeviceBuffers() {
    if (deviceBufferA_ || deviceBufferB_ || deviceScratch_ || deviceTemporalHistory_) {
        if (!SynchronizeStream()) return;
    }
    if (deviceBufferA_) {
        cudaFree(deviceBufferA_);
        deviceBufferA_ = nullptr;
    }
    if (deviceBufferB_) {
        cudaFree(deviceBufferB_);
        deviceBufferB_ = nullptr;
    }
    if (deviceScratch_) {
        cudaFree(deviceScratch_);
        deviceScratch_ = nullptr;
    }
    devicePitchA_ = 0;
    devicePitchB_ = 0;
    devicePitchScratch_ = 0;
    deviceWidth_ = 0;
    deviceHeight_ = 0;
    bufferFormat_ = CudaBufferFormat::kRgba8;
    ReleaseTemporalHistory();
    ReleaseUctTemporalBuffers();
    ReleaseStabilization();
    ReleaseRawInput();
    ReleaseKeystone();
    ReleaseAutoContrast();
    ReleaseTextClarity();
    ReleaseSuperRes();
    kernelUploaded_ = false;
}


void CudaInteropSurface::ReleaseKeystone() {
    controlDiagnostics_ = {}; pendingControlDiagnostics_ = {};
    keystoneReferenceValid_ = false; keystoneLastCornerDelta_ = 0;
    if (deviceKeystoneLuma_ || hostKeystoneLuma_ || keystoneCopyEvent_ != nullptr) {
        // Drains the in-flight snapshot copy (if any) before its buffers vanish.
        if (!SynchronizeStream()) return;
    }
    if (deviceKeystoneLuma_) {
        cudaFree(deviceKeystoneLuma_);
        deviceKeystoneLuma_ = nullptr;
    }
    if (hostKeystoneLuma_) {
        cudaFreeHost(hostKeystoneLuma_);
        hostKeystoneLuma_ = nullptr;
    }
    if (keystoneCopyEvent_ != nullptr) {
        cudaEventDestroy(keystoneCopyEvent_);
        keystoneCopyEvent_ = nullptr;
    }
    keystoneCopyPending_ = false;
    keystoneSmallWidth_ = 0;
    keystoneSmallHeight_ = 0;
    keystoneFactorX_ = 0;
    keystoneFactorY_ = 0;
    keystoneFullWidth_ = 0;
    keystoneFullHeight_ = 0;
    keystoneFrameCounter_ = 0;
    keystoneFramesSinceDetection_ = 0;
    keystoneHistory_.clear();
    keystoneHistoryIndex_ = -1;
    keystoneTrackingPaused_ = false;
    keystoneSingleStepRequested_ = false;
    keystoneSingleStepInFlight_ = false;
}

void CudaInteropSurface::ResetKeystoneCornersToIdentity() {
    const float w = static_cast<float>(keystoneFullWidth_);
    const float h = static_cast<float>(keystoneFullHeight_);
    if (keystoneFullWidth_ == 0 || keystoneFullHeight_ == 0) {
        return;
    }
    keystoneCorners_[0] = make_float2(0.0f, 0.0f);
    keystoneCorners_[1] = make_float2(w - 1.0f, 0.0f);
    keystoneCorners_[2] = make_float2(w - 1.0f, h - 1.0f);
    keystoneCorners_[3] = make_float2(0.0f, h - 1.0f);
}

// Host-side state only: corners snap back to identity and any in-flight
// snapshot result is discarded. The stream-ordered device->host copy itself is
// left to finish harmlessly (its pinned buffer stays allocated), so no stream
// sync is needed here.
void CudaInteropSurface::ResetKeystone() {
    ResetKeystoneState();
    ResetUctTemporalHistory();
}

void CudaInteropSurface::ResetKeystoneState() {
    controlDiagnostics_ = {}; pendingControlDiagnostics_ = {};
    keystoneReferenceValid_ = false; keystoneLastCornerDelta_ = 0;
    keystoneCopyPending_ = false;
    keystoneFrameCounter_ = 0;
    keystoneFramesSinceDetection_ = 0;
    keystoneTrackingPaused_ = false;
    keystoneSingleStepRequested_ = false;
    keystoneSingleStepInFlight_ = false;
    keystoneHistory_.clear();
    keystoneHistoryIndex_ = -1;
    ResetKeystoneCornersToIdentity();
    RememberKeystoneCorrection();
}

void CudaInteropSurface::RememberKeystoneCorrection() {
    if (keystoneFullWidth_ == 0 || keystoneFullHeight_ == 0) {
        return;
    }

    std::array<float2, 4> correction{};
    for (int i = 0; i < 4; ++i) {
        correction[static_cast<size_t>(i)] = keystoneCorners_[i];
    }

    if (keystoneHistoryIndex_ >= 0 &&
        keystoneHistoryIndex_ < static_cast<int>(keystoneHistory_.size())) {
        float maxDelta = 0.0f;
        const auto& current = keystoneHistory_[static_cast<size_t>(keystoneHistoryIndex_)];
        for (int i = 0; i < 4; ++i) {
            maxDelta = std::max(maxDelta,
                                PointDistance(current[static_cast<size_t>(i)],
                                              correction[static_cast<size_t>(i)]));
        }
        if (maxDelta < kKeystoneIdentityEpsilonPx) {
            return;
        }
    }

    const size_t next = static_cast<size_t>(std::max(keystoneHistoryIndex_ + 1, 0));
    if (next < keystoneHistory_.size()) {
        keystoneHistory_.erase(keystoneHistory_.begin() + static_cast<ptrdiff_t>(next),
                               keystoneHistory_.end());
    }
    keystoneHistory_.push_back(correction);
    if (keystoneHistory_.size() > kKeystoneHistoryLimit) {
        keystoneHistory_.erase(keystoneHistory_.begin());
    }
    keystoneHistoryIndex_ = static_cast<int>(keystoneHistory_.size()) - 1;
}

void CudaInteropSurface::RestoreKeystoneCorrection() {
    if (keystoneHistoryIndex_ < 0 ||
        keystoneHistoryIndex_ >= static_cast<int>(keystoneHistory_.size())) {
        return;
    }
    const auto& correction = keystoneHistory_[static_cast<size_t>(keystoneHistoryIndex_)];
    for (int i = 0; i < 4; ++i) {
        keystoneCorners_[i] = correction[static_cast<size_t>(i)];
    }
    keystoneFramesSinceDetection_ = 0;
    ResetUctTemporalHistory();
    keystoneReferenceValid_ = keystoneHistoryIndex_ > 0;
    keystoneLastCornerDelta_ = 0;
}

void CudaInteropSurface::SetKeystoneTrackingPaused(bool paused) {
    if (paused && !keystoneTrackingPaused_) {
        RememberKeystoneCorrection();
    }
    keystoneTrackingPaused_ = paused;
    keystoneSingleStepRequested_ = false;
}

bool CudaInteropSurface::StepKeystoneCorrection(int direction) {
    if (direction == 0 || keystoneFullWidth_ == 0 || keystoneFullHeight_ == 0) {
        return false;
    }
    if (!keystoneTrackingPaused_) {
        RememberKeystoneCorrection();
        keystoneTrackingPaused_ = true;
    }

    if (direction < 0) {
        keystoneSingleStepRequested_ = false;
        if (keystoneHistoryIndex_ <= 0) {
            return false;
        }
        --keystoneHistoryIndex_;
        RestoreKeystoneCorrection();
        if (frameReprocessing_) frameReprocessing_->keystoneDirty = true;
        return true;
    }

    if (keystoneHistoryIndex_ + 1 < static_cast<int>(keystoneHistory_.size())) {
        ++keystoneHistoryIndex_;
        RestoreKeystoneCorrection();
        if (frameReprocessing_) frameReprocessing_->keystoneDirty = true;
        return true;
    }
    if (keystoneCopyPending_ || keystoneSingleStepRequested_ || keystoneSingleStepInFlight_) {
        return false;
    }
    keystoneSingleStepRequested_ = true;
    if (frameReprocessing_) frameReprocessing_->keystoneDirty = true;
    return true;
}

KeystoneTrackingState CudaInteropSurface::GetKeystoneTrackingState() const {
    KeystoneTrackingState state{};
    state.paused = keystoneTrackingPaused_;
    state.canStepBack = keystoneHistoryIndex_ > 0;
    state.stepPending = keystoneSingleStepRequested_ || keystoneSingleStepInFlight_;
    state.canStepForward = keystoneTrackingPaused_ &&
                           (keystoneHistoryIndex_ + 1 < static_cast<int>(keystoneHistory_.size()) ||
                            (!keystoneCopyPending_ && !state.stepPending && keystoneFullWidth_ != 0));
    state.position = keystoneHistoryIndex_ + 1;
    state.count = static_cast<int>(keystoneHistory_.size());
    return state;
}

bool CudaInteropSurface::EnsureAutoContrastBuffers() {
    if (deviceHistogram_ && deviceAutoLevels_) {
        return true;
    }

    ReleaseAutoContrast();
    if (streamFaulted_) return false;

    if (cudaDeviceId_ >= 0) {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "cudaSetDevice failed");
    }

    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceHistogram_),
                                 256 * sizeof(unsigned int)),
                      "cudaMalloc auto-contrast histogram failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceAutoLevels_), sizeof(float2)),
                      "cudaMalloc auto-contrast levels failed");
    autoLevelsValid_ = false;
    return true;
}

void CudaInteropSurface::ReleaseAutoContrast() {
    if (deviceHistogram_ || deviceAutoLevels_) {
        if (!SynchronizeStream()) return;
    }
    if (deviceHistogram_) {
        cudaFree(deviceHistogram_);
        deviceHistogram_ = nullptr;
    }
    if (deviceAutoLevels_) {
        cudaFree(deviceAutoLevels_);
        deviceAutoLevels_ = nullptr;
    }
    autoLevelsValid_ = false;
}

bool CudaInteropSurface::EnsureTextClarityBuffers(unsigned int width, unsigned int height) {
    if (deviceTextLuma_ && textWidth_ == width && textHeight_ == height) {
        return true;
    }

    ReleaseTextClarity();
    if (streamFaulted_) return false;
    if (cudaDeviceId_ >= 0) {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "cudaSetDevice failed");
    }

    // Allocate the five float planes and three mask planes as two pitched
    // slabs. Every plane in a slab consequently has exactly the same pitch.
    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&deviceTextLuma_),
                                      &deviceTextFloatPitch_,
                                      static_cast<size_t>(width) * sizeof(float),
                                      static_cast<size_t>(height) * 5),
                      "cudaMallocPitch text statistics failed");
    auto* floatBase = reinterpret_cast<unsigned char*>(deviceTextLuma_);
    const size_t floatPlaneBytes = deviceTextFloatPitch_ * height;
    deviceTextHorizontal_ = reinterpret_cast<float*>(floatBase + floatPlaneBytes);
    deviceTextMean_ = reinterpret_cast<float*>(floatBase + floatPlaneBytes * 2);
    deviceTextSqHorizontal_ = reinterpret_cast<float*>(floatBase + floatPlaneBytes * 3);
    deviceTextSqMean_ = reinterpret_cast<float*>(floatBase + floatPlaneBytes * 4);

    ThrowIfCudaFailed(cudaMallocPitch(reinterpret_cast<void**>(&deviceTextMaskA_),
                                      &deviceTextMaskPitch_, width,
                                      static_cast<size_t>(height) * 3),
                      "cudaMallocPitch text masks failed");
    const size_t maskPlaneBytes = deviceTextMaskPitch_ * height;
    deviceTextMaskB_ = deviceTextMaskA_ + maskPlaneBytes;
    deviceTextMaskHistory_ = deviceTextMaskA_ + maskPlaneBytes * 2;

    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceClaheHistogram_),
                                 64 * 256 * sizeof(unsigned int)),
                      "cudaMalloc CLAHE histograms failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceClaheMap_),
                                 64 * 256 * sizeof(float)),
                      "cudaMalloc CLAHE maps failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceTextAnalysis_), sizeof(int4)),
                      "cudaMalloc text analysis failed");
    ThrowIfCudaFailed(cudaMalloc(reinterpret_cast<void**>(&deviceFocusStats_), sizeof(float2)),
                      "cudaMalloc focus statistics failed");
    ThrowIfCudaFailed(cudaMallocHost(reinterpret_cast<void**>(&hostFocusStats_), sizeof(float2)),
                      "cudaMallocHost focus statistics failed");
    ThrowIfCudaFailed(cudaEventCreateWithFlags(&focusCopyEvent_, cudaEventDisableTiming),
                      "cudaEventCreate focus statistics failed");

    textWidth_ = width;
    textHeight_ = height;
    focusFrameCounter_ = 0;
    textMaskHistoryValid_ = false;
    focusCopyPending_ = false;
    discardFocusCopy_ = false;
    focusScoreValid_ = false;
    latestFocusScore_ = 0.0f;
    return true;
}

void CudaInteropSurface::ReleaseTextClarity() {
    if (deviceTextLuma_ || deviceTextMaskA_ || deviceClaheHistogram_ ||
        deviceClaheMap_ || deviceTextAnalysis_ || deviceFocusStats_) {
        if (!SynchronizeStream()) return;
    }
    if (focusCopyEvent_) cudaEventDestroy(focusCopyEvent_);
    if (hostFocusStats_) cudaFreeHost(hostFocusStats_);
    if (deviceFocusStats_) cudaFree(deviceFocusStats_);
    if (deviceTextAnalysis_) cudaFree(deviceTextAnalysis_);
    if (deviceClaheMap_) cudaFree(deviceClaheMap_);
    if (deviceClaheHistogram_) cudaFree(deviceClaheHistogram_);
    if (deviceTextMaskA_) cudaFree(deviceTextMaskA_);
    if (deviceTextLuma_) cudaFree(deviceTextLuma_);
    deviceTextLuma_ = nullptr;
    deviceTextHorizontal_ = nullptr;
    deviceTextMean_ = nullptr;
    deviceTextSqHorizontal_ = nullptr;
    deviceTextSqMean_ = nullptr;
    deviceTextMaskA_ = nullptr;
    deviceTextMaskB_ = nullptr;
    deviceTextMaskHistory_ = nullptr;
    deviceClaheHistogram_ = nullptr;
    deviceClaheMap_ = nullptr;
    deviceTextAnalysis_ = nullptr;
    deviceFocusStats_ = nullptr;
    hostFocusStats_ = nullptr;
    focusCopyEvent_ = nullptr;
    deviceTextFloatPitch_ = 0;
    deviceTextMaskPitch_ = 0;
    textWidth_ = 0;
    textHeight_ = 0;
    focusFrameCounter_ = 0;
    textMaskHistoryValid_ = false;
    focusCopyPending_ = false;
    discardFocusCopy_ = false;
    focusScoreValid_ = false;
    latestFocusScore_ = 0.0f;
}

void CudaInteropSurface::ResetTextClarityHistory() {
    textMaskHistoryValid_ = false;
    if (frameReprocessing_) frameReprocessing_->maskValid = false;
}

// Folds a finished small-luma snapshot into the smoothed corner state. Runs on
// the host, on a frame captured a few frames ago — never blocks the stream.
void CudaInteropSurface::ConsumeKeystoneDetection() {
    const KeystoneQuadDetection detection =
        DetectProjectedQuad(hostKeystoneLuma_,
                            static_cast<int>(keystoneSmallWidth_),
                            static_cast<int>(keystoneSmallHeight_));
    if (!detection.valid) {
        // Keep the previous corners (and thus the previous homography).
        return;
    }

    keystoneLastCornerDelta_ = 0;
    for (int i = 0; i < 4; ++i) {
        // Small-image cell centers -> full-resolution pixels.
        const float2 full = make_float2(
            (detection.corners[i].x + 0.5f) * static_cast<float>(keystoneFactorX_),
            (detection.corners[i].y + 0.5f) * static_cast<float>(keystoneFactorY_));
        const auto corrected = LerpPoint(keystoneCorners_[i], full, kKeystoneCornerLerp);
        keystoneLastCornerDelta_ = std::max(keystoneLastCornerDelta_, PointDistance(keystoneCorners_[i], corrected));
        keystoneCorners_[i] = corrected;
    }
    keystoneReferenceValid_ = true;
    keystoneFramesSinceDetection_ = 0;
    RememberKeystoneCorrection();
}

// Keystone stage body. Ordering guarantees the render loop never stalls:
//  - the snapshot copy is enqueued on stream_ and only *queried* (cudaEventQuery)
//    on later frames, never waited on;
//  - detection runs on the pinned host copy;
//  - the per-frame homography upload is 9 floats of kernel arguments.
void CudaInteropSurface::RunKeystoneStage(uchar4*& current, uchar4*& alternate,
                                          size_t& currentPitch, size_t& alternatePitch) {
    ++keystoneFrameCounter_;

    if (keystoneCopyPending_) {
        const cudaError_t status = cudaEventQuery(keystoneCopyEvent_);
        if (status == cudaSuccess) {
            keystoneCopyPending_ = false;
            if (!keystoneTrackingPaused_ || keystoneSingleStepInFlight_) {
                ConsumeKeystoneDetection();
            }
            keystoneSingleStepInFlight_ = false;
        } else if (status != cudaErrorNotReady) {
            ThrowIfCudaFailed(status, "cudaEventQuery keystone snapshot failed");
        }
    }

    const bool periodicCapture = !keystoneTrackingPaused_ &&
                                 (keystoneFrameCounter_ % kKeystoneSnapshotPeriod) == 0;
    if (!keystoneCopyPending_ && (periodicCapture || keystoneSingleStepRequested_)) {
        // Snapshot the *stabilized* frame so detection sees the same image the
        // warp will run on.
        LaunchStabilizationLumaDownsample(deviceKeystoneLuma_,
                                          static_cast<int>(keystoneSmallWidth_),
                                          static_cast<int>(keystoneSmallHeight_),
                                          current, currentPitch,
                                          static_cast<int>(keystoneFullWidth_),
                                          static_cast<int>(keystoneFullHeight_),
                                          static_cast<int>(keystoneFactorX_),
                                          static_cast<int>(keystoneFactorY_),
                                          stream_);
        const size_t lumaBytes =
            static_cast<size_t>(keystoneSmallWidth_) * keystoneSmallHeight_ * sizeof(float);
        ThrowIfCudaFailed(cudaMemcpyAsync(hostKeystoneLuma_, deviceKeystoneLuma_, lumaBytes,
                                          cudaMemcpyDeviceToHost, stream_),
                          "cudaMemcpyAsync keystone snapshot failed");
        ThrowIfCudaFailed(cudaEventRecord(keystoneCopyEvent_, stream_),
                          "cudaEventRecord keystone snapshot failed");
        keystoneCopyPending_ = true;
        keystoneSingleStepInFlight_ = keystoneSingleStepRequested_;
        keystoneSingleStepRequested_ = false;
    }

    if (!keystoneTrackingPaused_) {
        ++keystoneFramesSinceDetection_;
    }
    if (!keystoneTrackingPaused_ && keystoneFramesSinceDetection_ > kKeystoneStaleFrames) {
        keystoneReferenceValid_ = false;
        // Detection has been failing (scene changed, lights on, ...): ease the
        // warp back to identity instead of holding a stale perspective.
        const float w = static_cast<float>(keystoneFullWidth_);
        const float h = static_cast<float>(keystoneFullHeight_);
        const float2 identity[4] = {make_float2(0.0f, 0.0f), make_float2(w - 1.0f, 0.0f),
                                    make_float2(w - 1.0f, h - 1.0f), make_float2(0.0f, h - 1.0f)};
        for (int i = 0; i < 4; ++i) {
            keystoneCorners_[i] =
                LerpPoint(keystoneCorners_[i], identity[i], kKeystoneIdentityReturnLerp);
        }
    }

    // Skip the warp entirely while the corners sit on the identity rectangle
    // (startup, or eased back) — no kernel launch for a no-op stage.
    const float w = static_cast<float>(keystoneFullWidth_);
    const float h = static_cast<float>(keystoneFullHeight_);
    const float2 identity[4] = {make_float2(0.0f, 0.0f), make_float2(w - 1.0f, 0.0f),
                                make_float2(w - 1.0f, h - 1.0f), make_float2(0.0f, h - 1.0f)};
    float maxDeviation = 0.0f;
    for (int i = 0; i < 4; ++i) {
        maxDeviation = std::max(maxDeviation, PointDistance(keystoneCorners_[i], identity[i]));
    }
    if (maxDeviation < kKeystoneIdentityEpsilonPx) {
        return;
    }

    float homography[9];
    if (!SolveRectToQuadHomography(w, h, keystoneCorners_, homography)) {
        return;  // degenerate corner state; leave the frame unwarped
    }

    LaunchKeystoneWarp(alternate, alternatePitch,
                       current, currentPitch,
                       static_cast<int>(keystoneFullWidth_),
                       static_cast<int>(keystoneFullHeight_),
                       homography,
                       stream_);
    std::swap(current, alternate);
    std::swap(currentPitch, alternatePitch);
}

bool CudaInteropSurface::EnsureGaussianKernel(int radius, float sigma) {
    const int clampedRadius = std::min(std::max(radius, 1), kMaxCudaBlurRadius);
    const float clampedSigma = std::max(sigma, 0.001f);

    if (kernelUploaded_ && cachedKernelRadius_ == clampedRadius &&
        std::abs(cachedKernelSigma_ - clampedSigma) < 1e-4f) {
        return true;
    }

    if (cudaDeviceId_ >= 0) {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "cudaSetDevice failed");
    }

    if (!UploadGaussianKernel(clampedRadius, clampedSigma, stream_)) {
        kernelUploaded_ = false;
        return false;
    }

    cachedKernelRadius_ = clampedRadius;
    cachedKernelSigma_ = clampedSigma;
    kernelUploaded_ = true;
    return true;
}

bool CudaInteropSurface::EnsureDisplayColorLut(const std::uint32_t* lut,
                                                std::uint64_t generation) {
    if (!lut || generation == 0) {
        return false;
    }
    if (cachedDisplayColorLutGeneration_ == generation) {
        return true;
    }
    if (cudaDeviceId_ >= 0) {
        ThrowIfCudaFailed(cudaSetDevice(cudaDeviceId_), "cudaSetDevice failed");
    }
    if (!UploadDisplayColorLut(lut, stream_)) {
        return false;
    }
    cachedDisplayColorLutGeneration_ = generation;
    qInfo() << "Display color LUT uploaded for generation" << generation;
    return true;
}

bool CudaInteropSurface::PollImportCopy(D3D11InteropState& state) {
    if (streamFaulted_) return false;
    if (!state.copyLease.Pending()) return true;
    cudaError_t status = cudaDeviceId_ >= 0 ? cudaSetDevice(cudaDeviceId_) : cudaSuccess;
    if (status == cudaSuccess)
        status = state.copyEventRecorded ?
            cudaEventQuery(state.copyComplete) : cudaErrorUnknown;
    const auto completion = status == cudaSuccess ? GpuCopyCompletion::Complete :
        status == cudaErrorNotReady ? GpuCopyCompletion::Pending : GpuCopyCompletion::Failed;
    const bool complete = state.copyLease.Poll(completion, GetTickCount64());
    if (state.copyLease.Failed()) {
        streamFaulted_ = true;
        valid_ = false;
        captureInteropFailed_ = false;
        lastError_ = "Camera GPU copy failed or timed out; GPU resources retained until restart";
    }
    return complete;
}

bool CudaInteropSurface::PollAllImportCopies() {
    bool allComplete = true;
    if (d3d11Interop_) allComplete = PollImportCopy(*d3d11Interop_) && allComplete;
    for (auto& entry : d3d11ImportCache_) {
        if (entry) allComplete = PollImportCopy(*entry) && allComplete;
    }
    return allComplete;
}

bool CudaInteropSurface::PollCaptureCopy() {
    return PollAllImportCopies();
}

CudaInteropSurface::D3D11InteropState* CudaInteropSurface::FindImport(
    ID3D11Texture2D* texture, unsigned int subresource) {
    if (d3d11Interop_ && d3d11Interop_->identity == texture &&
        d3d11Interop_->subresource == subresource) {
        return d3d11Interop_.get();
    }
    for (auto& entry : d3d11ImportCache_) {
        if (entry && entry->identity == texture &&
            entry->subresource == subresource) {
            return entry.get();
        }
    }
    return nullptr;
}

void CudaInteropSurface::ActivateImport(D3D11InteropState* state) {
    if (!state || state == d3d11Interop_.get()) return;
    for (auto it = d3d11ImportCache_.begin(); it != d3d11ImportCache_.end(); ++it) {
        if (it->get() != state) continue;
        auto entry = std::move(*it);
        d3d11ImportCache_.erase(it);
        // The parked import keeps its own copy event and producer lease;
        // retiring it is a later poll's job, never this switch's.
        if (d3d11Interop_) d3d11ImportCache_.push_back(std::move(d3d11Interop_));
        d3d11Interop_ = std::move(entry);
        return;
    }
}

void CudaInteropSurface::DestroyImportAsync(
    std::unique_ptr<D3D11InteropState> state) {
    if (!state) return;
    auto owned = std::shared_ptr<D3D11InteropState>(std::move(state));
    const int device = cudaDeviceId_;
    // A still-running eviction keeps its own closure alive; replacing the
    // handle here never cancels it.
    d3d11EvictionCleanup_ = AsyncCleanup::Start([owned, device] {
        return DestroyD3D11Import(*owned, device, false);
    });
}

bool CudaInteropSurface::EvictOldestImport() {
    for (auto it = d3d11ImportCache_.begin(); it != d3d11ImportCache_.end(); ++it) {
        if (!*it) {
            d3d11ImportCache_.erase(it);
            return true;
        }
        if (!PollImportCopy(**it)) {
            if (streamFaulted_) return false;
            continue; // still retiring; a newer parked import may be free
        }
        auto evicted = std::move(*it);
        d3d11ImportCache_.erase(it);
        DestroyImportAsync(std::move(evicted));
        return true;
    }
    return false;
}

bool CudaInteropSurface::AdoptPreparedImport(
    ID3D11Texture2D*& finishedIdentity, std::string& finishedError) {
    finishedIdentity = nullptr;
    finishedError.clear();
    if (!d3d11PrepareSlot_) return false;
    std::unique_ptr<D3D11InteropState> entry;
    {
        std::lock_guard lock(d3d11PrepareSlot_->mutex);
        if (!d3d11PrepareSlot_->done) return false;
        entry = std::move(d3d11PrepareSlot_->entry);
        finishedError = d3d11PrepareSlot_->error;
        finishedIdentity = d3d11PrepareSlot_->identity;
        if (entry) {
            sourceStatistics_.asyncImportThread =
                d3d11PrepareSlot_->workerThread;
        }
    }
    d3d11PrepareSlot_.reset();
    if (!entry) {
        ++sourceStatistics_.importsFailed;
        return true;
    }
    ++sourceStatistics_.importsCompleted;
    if (FindImport(entry->identity, entry->subresource)) {
        DestroyImportAsync(std::move(entry)); // duplicate of a cached import
        return true;
    }
    // Capacity was reserved before the worker started; evict again in case
    // an inline camera import claimed the reserved slot meanwhile.
    while (d3d11ImportCache_.size() + (d3d11Interop_ ? 1u : 0u) >=
               kMaxD3D11SourceImports &&
           EvictOldestImport()) {
    }
    if (d3d11ImportCache_.size() + (d3d11Interop_ ? 1u : 0u) >=
        kMaxD3D11SourceImports) {
        DestroyImportAsync(std::move(entry)); // no evictable slot yet
        return true;
    }
    d3d11ImportCache_.push_back(std::move(entry));
    return true;
}

void CudaInteropSurface::EnableAsyncD3D11SourcePreparation(bool enabled) {
    asyncSourcePreparation_ = enabled;
}

D3D11SourceStatistics CudaInteropSurface::SourceStatistics() const {
    D3D11SourceStatistics stats = sourceStatistics_;
    stats.cachedImports =
        d3d11ImportCache_.size() + (d3d11Interop_ ? 1u : 0u);
    return stats;
}

D3D11SourceStatus CudaInteropSurface::PrepareD3D11Source(
    ID3D11Texture2D* texture, unsigned int subresource, unsigned int width,
    unsigned int height, std::shared_ptr<void> storageLease) {
    if (streamFaulted_ || !valid_) return D3D11SourceStatus::Failed;
    if (!texture || !storageLease || width == 0 || height == 0 ||
        !d3d12Device_) {
        captureInteropFailed_ = true;
        lastError_ = "Media source preparation: missing texture, storage "
                     "lease, or D3D12 device";
        return D3D11SourceStatus::Failed;
    }
    if (subresource != 0) {
        captureInteropFailed_ = true;
        lastError_ = "Media source preparation: shared texture must use "
                     "subresource zero";
        return D3D11SourceStatus::Failed;
    }
    D3D11_TEXTURE2D_DESC description{};
    texture->GetDesc(&description);
    if (description.Width < width || description.Height < height ||
        description.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        captureInteropFailed_ = true;
        lastError_ = "Media source preparation: expected a BGRA8 texture "
                     "matching the frame";
        return D3D11SourceStatus::Failed;
    }

    // Retire every completed source copy so producer leases release even
    // while this texture's own import is still being built.
    (void)PollAllImportCopies();
    if (streamFaulted_) return D3D11SourceStatus::Failed;

    ID3D11Texture2D* finishedIdentity = nullptr;
    std::string finishedError;
    if (AdoptPreparedImport(finishedIdentity, finishedError) &&
        !finishedError.empty() && finishedIdentity == texture) {
        captureInteropFailed_ = true;
        lastError_ = "Media source preparation: " + finishedError;
        return D3D11SourceStatus::Failed;
    }

    if (D3D11InteropState* existing = FindImport(texture, subresource)) {
        if (existing != d3d11Interop_.get()) {
            ActivateImport(existing);
            ++sourceStatistics_.cacheHits;
        }
        if (!PollImportCopy(*d3d11Interop_)) {
            return streamFaulted_ ? D3D11SourceStatus::Failed
                                  : D3D11SourceStatus::Pending;
        }
        return D3D11SourceStatus::Ready;
    }

    if (d3d11PrepareSlot_) return D3D11SourceStatus::Pending;
    while (d3d11ImportCache_.size() + (d3d11Interop_ ? 1u : 0u) >=
           kMaxD3D11SourceImports) {
        if (!EvictOldestImport()) {
            return streamFaulted_ ? D3D11SourceStatus::Failed
                                  : D3D11SourceStatus::Pending;
        }
    }

    auto slot = std::make_shared<D3D11PrepareSlot>();
    slot->identity = texture;
    const Microsoft::WRL::ComPtr<ID3D12Device> device = d3d12Device_;
    const Microsoft::WRL::ComPtr<ID3D11Texture2D> retainedTexture = texture;
    const int cudaDevice = cudaDeviceId_;
    try {
        std::thread([slot, device, retainedTexture,
                     storageLease = std::move(storageLease), cudaDevice,
                     subresource, width, height] {
            std::string error;
            auto entry = BuildD3D11Import(device.Get(), cudaDevice,
                                          retainedTexture.Get(), subresource,
                                          width, height, error);
            std::lock_guard lock(slot->mutex);
            slot->entry = std::move(entry);
            slot->error = std::move(error);
            slot->workerThread = static_cast<std::uint64_t>(
                std::hash<std::thread::id>{}(std::this_thread::get_id()));
            slot->done = true;
        }).detach();
    } catch (...) {
        captureInteropFailed_ = true;
        lastError_ = "Media source preparation: could not start the import "
                     "worker";
        return D3D11SourceStatus::Failed;
    }
    d3d11PrepareSlot_ = std::move(slot);
    ++sourceStatistics_.asyncPreparations;
    return D3D11SourceStatus::Pending;
}

void CudaInteropSurface::RetirePrepareSlotAtDestruction() {
    if (!d3d11PrepareSlot_) return;
    auto slot = std::move(d3d11PrepareSlot_);
    const int device = cudaDeviceId_;
    (void)AsyncCleanup::Start([slot, device] {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5);
        std::unique_ptr<D3D11InteropState> entry;
        for (;;) {
            {
                std::lock_guard lock(slot->mutex);
                if (slot->done) {
                    entry = std::move(slot->entry);
                    break;
                }
            }
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return !entry || DestroyD3D11Import(*entry, device, false);
    });
}

void CudaInteropSurface::LeakPrepareSlot() noexcept {
    // The worker may still be importing through this slot; retain it (and
    // any finished import) until process exit rather than racing it.
    if (d3d11PrepareSlot_) {
        (void)new std::shared_ptr<D3D11PrepareSlot>(std::move(d3d11PrepareSlot_));
    }
}

std::unique_ptr<CudaInteropSurface::D3D11InteropState>
CudaInteropSurface::BuildD3D11Import(ID3D12Device* device, int cudaDeviceId,
                                     ID3D11Texture2D* texture,
                                     unsigned int subresource,
                                     unsigned int width, unsigned int height,
                                     std::string& error) {
    auto state = std::make_unique<D3D11InteropState>();
    state->texture = texture;
    state->identity = texture;
    state->subresource = subresource;

    HANDLE d3d11SharedHandle = nullptr;
    HANDLE d3d12SharedHandle = nullptr;
    const auto closeSharedHandles = [&]() {
        if (d3d12SharedHandle) {
            CloseHandle(d3d12SharedHandle);
            d3d12SharedHandle = nullptr;
        }
        if (d3d11SharedHandle) {
            CloseHandle(d3d11SharedHandle);
            d3d11SharedHandle = nullptr;
        }
    };

    try {
        if (cudaDeviceId >= 0) {
            ThrowIfCudaFailed(
                cudaSetDevice(cudaDeviceId),
                "Camera external-memory cudaSetDevice failed");
        }
        D3D11_TEXTURE2D_DESC description{};
        texture->GetDesc(&description);
        if (description.Width < width || description.Height < height ||
            description.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            throw std::runtime_error(
                "expected a BGRA8 texture matching the frame");
        }

        Microsoft::WRL::ComPtr<IDXGIResource1> dxgiResource;
        ThrowIfFailed(
            texture->QueryInterface(
                IID_PPV_ARGS(dxgiResource.GetAddressOf())),
            "Camera shared texture does not expose IDXGIResource1");
        ThrowIfFailed(
            dxgiResource->CreateSharedHandle(
                nullptr,
                DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                nullptr,
                &d3d11SharedHandle),
            "Failed to create the D3D11 camera NT shared handle");
        ThrowIfFailed(
            device->OpenSharedHandle(
                d3d11SharedHandle,
                IID_PPV_ARGS(state->d3d12Resource.GetAddressOf())),
            "Failed to open the camera texture on D3D12");

        WindowsSecurityAttributes securityAttributes;
        ThrowIfFailed(
            device->CreateSharedHandle(
                state->d3d12Resource.Get(),
                securityAttributes.get(),
                GENERIC_ALL,
                nullptr,
                &d3d12SharedHandle),
            "Failed to create the D3D12 camera shared handle");

        const D3D12_RESOURCE_DESC resourceDescription =
            state->d3d12Resource->GetDesc();
        if (resourceDescription.Dimension !=
                D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            resourceDescription.Width != description.Width ||
            resourceDescription.Height != description.Height ||
            resourceDescription.Format != description.Format) {
            throw std::runtime_error(
                "D3D12 opened camera texture does not match its D3D11 "
                "allocation");
        }
        const D3D12_RESOURCE_ALLOCATION_INFO allocationInfo =
            device->GetResourceAllocationInfo(0, 1, &resourceDescription);
        if (allocationInfo.SizeInBytes == 0 ||
            allocationInfo.SizeInBytes == UINT64_MAX) {
            throw std::runtime_error(
                "D3D12 could not report the camera allocation size");
        }

        cudaExternalMemoryHandleDesc memoryDescription{};
        memoryDescription.type = cudaExternalMemoryHandleTypeD3D12Resource;
        memoryDescription.handle.win32.handle = d3d12SharedHandle;
        memoryDescription.size = allocationInfo.SizeInBytes;
        memoryDescription.flags = cudaExternalMemoryDedicated;
        ThrowIfCudaFailed(
            cudaImportExternalMemory(&state->externalMemory,
                                     &memoryDescription),
            "CUDA camera external-memory import failed");

        cudaExternalMemoryMipmappedArrayDesc arrayDescription{};
        arrayDescription.offset = 0;
        arrayDescription.numLevels = 1;
        arrayDescription.extent =
            make_cudaExtent(description.Width, description.Height, 1);
        arrayDescription.formatDesc =
            MakeChannelDescForFormat(description.Format);
        arrayDescription.flags =
            cudaArraySurfaceLoadStore | cudaArrayColorAttachment;
        ThrowIfCudaFailed(
            cudaExternalMemoryGetMappedMipmappedArray(
                &state->mipArray, state->externalMemory, &arrayDescription),
            "CUDA camera external-memory array mapping failed");
        ThrowIfCudaFailed(
            cudaGetMipmappedArrayLevel(&state->level0Array, state->mipArray, 0),
            "CUDA camera external-memory level query failed");
        ThrowIfCudaFailed(cudaEventCreateWithFlags(&state->copyComplete,
                                                   cudaEventDisableTiming),
                          "Camera copy event creation failed");
        closeSharedHandles();
        qInfo() << "Camera texture imported through "
                   "D3D11 -> D3D12 -> CUDA external memory ("
                << description.Width << "x" << description.Height << ")";
        return state;
    } catch (const std::exception& failure) {
        closeSharedHandles();
        error = failure.what();
        (void)cudaGetLastError();
        if (!DestroyD3D11Import(*state, cudaDeviceId, false)) {
            // Unprovable partial-import destruction: retain until exit.
            (void)state.release();
        }
        return nullptr;
    }
}

bool CudaInteropSurface::DestroyD3D11Import(D3D11InteropState& state,
                                            int cudaDeviceId,
                                            bool atProcessExit) noexcept {
    if (atProcessExit && state.resource) {
        // The installed NVIDIA driver faults inside the otherwise balanced
        // legacy unregister call after a VideoProcessor-written texture has
        // been used for capture. Keep both the registration and its texture
        // alive until Windows reclaims the process.
        qWarning() << "Retaining the legacy CUDA/D3D11 camera registration "
                      "until process exit due to an NVIDIA driver workaround";
        return false;
    }
    if (cudaDeviceId >= 0 && cudaSetDevice(cudaDeviceId) != cudaSuccess) {
        (void)cudaGetLastError();
        return false;
    }
    bool ok = true;
    if (state.resource) {
        const cudaError_t result =
            cudaGraphicsUnregisterResource(state.resource);
        if (result == cudaSuccess) {
            state.resource = nullptr;
        } else {
            qWarning() << "CUDA camera texture unregister failed:"
                       << cudaGetErrorString(result);
            ok = false;
        }
    }
    if (state.mipArray) {
        const cudaError_t result = cudaFreeMipmappedArray(state.mipArray);
        if (result == cudaSuccess) {
            state.mipArray = nullptr;
            state.level0Array = nullptr;
        } else {
            qWarning() << "CUDA camera external-memory array release failed:"
                       << cudaGetErrorString(result);
            ok = false;
        }
    }
    if (state.externalMemory) {
        const cudaError_t result =
            cudaDestroyExternalMemory(state.externalMemory);
        if (result == cudaSuccess) {
            state.externalMemory = nullptr;
        } else {
            qWarning() << "CUDA camera external-memory release failed:"
                       << cudaGetErrorString(result);
            ok = false;
        }
    }
    if (state.copyComplete) {
        if (cudaEventDestroy(state.copyComplete) == cudaSuccess) {
            state.copyComplete = nullptr;
        } else {
            ok = false;
        }
    }
    if (!ok) {
        (void)cudaGetLastError();
        return false;
    }
    state.texture.Reset();
    state.d3d12Resource.Reset();
    state.identity = nullptr;
    return true;
}

bool CudaInteropSurface::UploadD3D11Frame(
    const ProcessingInput& input,
    uchar4* destination,
    size_t destinationPitch) {
    if (!input.d3d11TextureLease || !input.d3d11Texture || !destination || stream_ == nullptr ||
        !d3d12Device_) {
        captureInteropFailed_ = true;
        lastError_ =
            "Camera external-memory interop: missing texture, CUDA "
            "destination, or D3D12 device";
        return false;
    }

    D3D11_TEXTURE2D_DESC description{};
    input.d3d11Texture->GetDesc(&description);
    if (description.Width < input.width ||
        description.Height < input.height ||
        description.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        captureInteropFailed_ = true;
        lastError_ =
            "Camera external-memory interop: expected a BGRA8 texture "
            "matching the camera frame";
        return false;
    }
    if (input.d3d11Subresource != 0) {
        captureInteropFailed_ = true;
        lastError_ =
            "Camera external-memory interop: shared conversion texture must "
            "use subresource zero";
        return false;
    }

    try {
        if (cudaDeviceId_ >= 0) {
            ThrowIfCudaFailed(
                cudaSetDevice(cudaDeviceId_),
                "Camera external-memory cudaSetDevice failed");
        }
        // Retire completed copies (releasing producer leases) without
        // blocking this frame on parked slots it does not read.
        (void)PollAllImportCopies();
        if (streamFaulted_) return false;

        if (D3D11InteropState* existing =
                FindImport(input.d3d11Texture, input.d3d11Subresource)) {
            if (existing != d3d11Interop_.get()) {
                ActivateImport(existing);
                ++sourceStatistics_.cacheHits;
            }
        } else if (asyncSourcePreparation_) {
            // Media contract: PrepareD3D11Source built this import on its
            // worker. Never import here; the caller retries as Pending.
            uploadAdmissionBusy_ = true;
            return false;
        } else {
            // Camera contract (unchanged): import the one conversion
            // texture inline. Previously imported textures are parked in
            // the bounded cache instead of being destroyed on switch.
            while (d3d11ImportCache_.size() + (d3d11Interop_ ? 1u : 0u) >=
                   kMaxD3D11SourceImports) {
                if (!EvictOldestImport()) {
                    captureInteropFailed_ = true;
                    lastError_ =
                        "Camera external-memory interop: source import "
                        "cache busy";
                    return false;
                }
            }
            std::string error;
            auto entry = BuildD3D11Import(
                d3d12Device_.Get(), cudaDeviceId_, input.d3d11Texture,
                input.d3d11Subresource, input.width, input.height, error);
            if (!entry) throw std::runtime_error(error);
            ++sourceStatistics_.importsCompleted;
            if (d3d11Interop_) {
                d3d11ImportCache_.push_back(std::move(d3d11Interop_));
            }
            d3d11Interop_ = std::move(entry);
        }

        if (!PollImportCopy(*d3d11Interop_)) {
            if (!streamFaulted_) uploadAdmissionBusy_ = true;
            return false;
        }
        if (!d3d11Interop_->copyLease.Begin(input.d3d11TextureLease, GetTickCount64())) {
            uploadAdmissionBusy_ = true;
            return false;
        }
        d3d11Interop_->copyEventRecorded = false;
        ThrowIfCudaFailed(
            cudaMemcpy2DFromArrayAsync(
                destination,
                destinationPitch,
                d3d11Interop_->level0Array,
                0,
                0,
                static_cast<size_t>(input.width) * sizeof(uchar4),
                input.height,
                cudaMemcpyDeviceToDevice,
                stream_),
            "Camera external-memory device copy failed");
        // The lease protects the producer texture while this copy is queued.
        // Later enhancement kernels stay asynchronous; only the copy event is
        // queried before capture attempts another conversion into this slot.
        ThrowIfCudaFailed(cudaEventRecord(d3d11Interop_->copyComplete, stream_),
                          "Camera copy completion event record failed");
        d3d11Interop_->copyEventRecorded = true;
        return true;
    } catch (const std::exception& error) {
        const bool copyMayBeInFlight = d3d11Interop_ && d3d11Interop_->copyLease.Pending();
        captureInteropFailed_ = !copyMayBeInFlight;
        if (copyMayBeInFlight) {
            d3d11Interop_->copyLease.Poll(GpuCopyCompletion::Failed, GetTickCount64());
            streamFaulted_ = true;
            valid_ = false;
        }
        lastError_ =
            std::string("Camera external-memory interop: ") + error.what();
        qWarning() << QString::fromStdString(lastError_);
        // The media surface destroys its imports on the bundle retirement
        // worker, never on this (UI) thread.
        if (!asyncSourcePreparation_) ResetCaptureInterop();
        // Import and device-copy failures are handled by the capture fallback
        // ladder. Clear CUDA's per-thread error slot so this frame can retry
        // through the pinned host-copy rung.
        (void)cudaGetLastError();
        return false;
    }
}


} // namespace okuflow

#endif // OKUFLOW_HAS_CUDA_EXT_MEMORY

#endif // _WIN32
