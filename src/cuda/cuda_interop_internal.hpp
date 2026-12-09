#pragma once
#ifdef _WIN32

#include "okuflow/cuda/cuda_interop.hpp"
#include "okuflow/cuda/uct_analysis_pool.hpp"
#include "okuflow/cuda/timing_event_pair.hpp"
#include "okuflow/common/gpu_copy_lease.hpp"

#include <d3d12.h>
#include <dxgi1_2.h>

#if OKUFLOW_HAS_CUDA_EXT_MEMORY

#include <d3d11.h>
#include <cuda_d3d11_interop.h>

#include "okuflow/cuda/cuda_kernels.hpp"
#include "okuflow/common/maxine_async_producer.hpp"
#include "okuflow/common/superres_scale_policy.hpp"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <chrono>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <mutex>
#include <atomic>
#include <thread>
#include <vector>

#include <QDebug>
#include <QString>

namespace okuflow {


namespace cuda_interop_internal {
extern std::atomic<int> gInjectedUctTemporalFailures;
extern std::atomic<int> gInjectedUctSnapshotFailures;
inline bool ConsumeInjectedUctFailure(std::atomic<int>& pending)
{
    int value = pending.load();
    while (value > 0 && !pending.compare_exchange_weak(value, value - 1)) {
    }
    return value > 0;
}
bool EnsureCudaDriverInitialized();
} // namespace cuda_interop_internal

using cuda_interop_internal::gInjectedUctTemporalFailures;
using cuda_interop_internal::gInjectedUctSnapshotFailures;
using cuda_interop_internal::ConsumeInjectedUctFailure;
using cuda_interop_internal::EnsureCudaDriverInitialized;

namespace { void ThrowIfCudaFailed(cudaError_t status, const char* message); }

struct CudaInteropSurface::AsyncSuperResState {
    MaxineAsyncProducer::Ticket ticket;
    MaxineAsyncProducer::Config config;
    SuperResRoiMetadata roi;
    std::size_t sourceX{}, sourceY{};
    unsigned factorNumerator{}, factorDenominator{};
    std::chrono::steady_clock::time_point requestedAt;
    float publishedAgeMs{-1};
    bool enabled{};
};

// Only media surfaces allocate this workspace, on their construction worker.
// Storage and all snapshot copies belong to the processing stream. Destroyed
// only after the surface's bounded drain, or retained with a quarantined surface.
struct CudaInteropSurface::FrameReprocessingState {
    uchar4* geometry{};
    uchar4* preKeystone{};
    float4* temporal{};
    float4* uctTemporal{};
    uchar4* uctSmoothed{};
    unsigned char* mask{};
    float2* levels{};
    size_t geometryPitch{}, preKeystonePitch{}, temporalPitch{}, maskPitch{}, uctTemporalPitch{}, uctSmoothedPitch{};
    bool valid{}, temporalValid{}, maskValid{}, levelsValid{};
    bool uctTemporalValid{}, uctSmoothedValid{}, uctSmoothedWanted{};
    // uctPreFrameHistory: a live pre-frame history existed, even if its
    // pixels could not be saved. uctSmoothedRevoked: only a true reset
    // dropped the smoothed snapshot, so a paused refresh may rebuild it.
    bool uctPreFrameHistory{}, uctSmoothedRevoked{};
    // This frame's settings-level request and EMA identity, recorded even
    // while UCT is off so a paused re-enable can seed a truthful history.
    float uctWantedAlpha{};
    int uctWantedRotation{};
    bool uctWantedStabilization{}, uctWantedKeystone{};
    std::uint64_t uctHistoryEpoch{}, uctSeedFrame{}, uctBlendCount{};
    std::uint64_t uctSmoothedHistoryEpoch{}, uctSmoothedSeedFrame{}, uctSmoothedBlendCount{};
    float uctSmoothedAlpha{};
    std::uint64_t uctIdentityEpoch{};
    int uctIdentityRotation{};
    bool uctIdentityStabilization{}, uctIdentityKeystone{}, uctIdentityValid{};
    float uctAlpha{};
    bool keystoneDirty{};
    std::uint64_t epoch{}, frame{}, appearance{};
    // Extra Stable record of the saved geometry: replay/refresh captures of
    // these held or crossfaded pixels carry the identity they were shown with.
    BumpHoldProvenance* hold{};
    bool holdRecorded{};
    ~FrameReprocessingState() {
        if (hold) cudaFree(hold);
        if (geometry) cudaFree(geometry);
        if (preKeystone) cudaFree(preKeystone);
        if (temporal) cudaFree(temporal);
        if (uctTemporal) cudaFree(uctTemporal);
        if (uctSmoothed) cudaFree(uctSmoothed);
        if (mask) cudaFree(mask);
        if (levels) cudaFree(levels);
    }
};


struct CudaInteropSurface::D3D11InteropState {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D12Resource> d3d12Resource;
    cudaExternalMemory_t externalMemory{};
    cudaMipmappedArray_t mipArray{};
    cudaArray_t level0Array{};
    // Retained solely for the isolated legacy-driver diagnostic path. The
    // production camera path never creates a legacy registration.
    cudaGraphicsResource_t resource{};
    ID3D11Texture2D* identity{};
    unsigned int subresource{};
    cudaEvent_t copyComplete{};
    bool copyEventRecorded{};
    GpuCopyLease copyLease;
};

// One bounded in-flight source preparation. The worker owns the slot
// through the shared_ptr captured by its closure and never references the
// surface; the calling thread adopts the finished import under the mutex.
struct CudaInteropSurface::D3D11PrepareSlot {
    std::mutex mutex;
    bool done{};
    std::unique_ptr<D3D11InteropState> entry;
    std::string error;
    ID3D11Texture2D* identity{};
    std::uint64_t workerThread{};
};

// Decoder rotation ceiling: at most eight imported source textures
// (active + parked) per surface, separate from scene/analysis pools.
constexpr std::size_t kMaxD3D11SourceImports = 8;


namespace {

bool gWarnedFp16Unsupported = false;
constexpr unsigned int kSuperResWarmupFrames = 10u;
constexpr unsigned int kSuperResTimingFrames = 60u;
constexpr float kSuperResLatencyTargetMs = 24.0f;
constexpr unsigned int kMaximumStabilizationPairs = 4096u;
constexpr unsigned int kTripodFocusSelectionFrames = 5u;
constexpr unsigned int kTripodKeyframeCount = 4u;
constexpr unsigned int kTripodRecoveryKeyframeCount =
    kTripodKeyframeCount - 1u;
constexpr unsigned int kTripodKeyframeAdmissionIntervalFrames = 300u;
constexpr unsigned int kTripodKeyframeMinimumValidFrames = 30u;
// Extra Stable enters its hold state on a larger transform step than the
// original 1.25-pixel gate, reducing premature holds by 20%. Recovery remains
// deliberately tighter so the live view returns only after it settles.
constexpr float kBumpHoldMotionEnterAnalysisPixels = 1.50f;
constexpr float kBumpHoldMotionExitAnalysisPixels = 0.55f;
// Multi-frame reference accumulation remains disabled until alignment quality
// can be rejected reliably. A misregistered accumulated keyframe performs
// worse than the selected sharp frame on real low-texture camera footage.
constexpr unsigned int kTripodReferenceAccumulationFrames = 0u;

std::string SuperResTimingStatus(const char* prefix, float averageMs)
{
    char buffer[160]{};
    std::snprintf(buffer,
                  sizeof(buffer),
                  "%s %.1f ms average (%.1f ms target)",
                  prefix,
                  static_cast<double>(averageMs),
                  static_cast<double>(kSuperResLatencyTargetMs));
    return buffer;
}

void ThrowIfFailed(HRESULT hr, const char* message) {
    if (FAILED(hr)) {
        qWarning() << message << "hr=0x" << Qt::hex << static_cast<unsigned long>(hr);
        throw std::runtime_error(std::string(message) + " (hr=0x" + std::to_string(static_cast<unsigned long>(hr)) + ")");
    }
}

void ThrowIfCudaFailed(cudaError_t status, const char* message) {
    if (status != cudaSuccess) {
        const char* err = cudaGetErrorString(status);
        qWarning() << message << "cudaError=" << status << err;
        throw std::runtime_error(std::string(message) + ": " + err);
    }
}

class WindowsSecurityAttributes {
public:
    WindowsSecurityAttributes() {
        InitializeSecurityDescriptor(&securityDescriptor_, SECURITY_DESCRIPTOR_REVISION);
        SetSecurityDescriptorDacl(&securityDescriptor_, TRUE, nullptr, FALSE);
        attributes_.nLength = sizeof(attributes_);
        attributes_.lpSecurityDescriptor = &securityDescriptor_;
        attributes_.bInheritHandle = FALSE;
    }

    SECURITY_ATTRIBUTES* get() { return &attributes_; }

private:
    SECURITY_ATTRIBUTES attributes_{};
    SECURITY_DESCRIPTOR securityDescriptor_{};
};

cudaChannelFormatDesc MakeChannelDescForFormat(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return cudaCreateChannelDesc<uchar4>();
    default:
        throw std::runtime_error("Unsupported DXGI format for CUDA interop");
    }
}

constexpr int kMaxCudaBlurRadius = 50;

// Defensive ceiling for driver-supplied frame dimensions; anything above this
// is treated as a corrupt input descriptor (also keeps width*height*4 far away
// from 32-bit overflow).
constexpr unsigned int kMaxInputExtent = 16384;

// Keystone tuning. A snapshot of the small luma image is exported roughly once
// per second (at 30 fps); after kKeystoneStaleFrames without an accepted
// detection the warp eases back to identity.
constexpr unsigned int kKeystoneSnapshotPeriod = 30;
constexpr unsigned int kKeystoneStaleFrames = 150;   // ~5 s at 30 fps
constexpr float kKeystoneCornerLerp = 0.15f;         // per accepted detection
constexpr float kKeystoneIdentityReturnLerp = 0.03f; // per frame once stale
constexpr float kKeystoneThresholdSigmaK = 0.5f;
constexpr float kKeystoneMinAreaFraction = 0.15f;
constexpr float kKeystoneIdentityEpsilonPx = 0.75f;
constexpr size_t kKeystoneHistoryLimit = 32;

bool gWarnedBgraRotationIgnored = false;
bool gWarnedInvalidInput = false;

// Pick integer downsample factors (ceil division for the factor, then again
// for the resulting extent). Keystone stays inexpensive at 320x180, while
// stabilization retains twice the linear detail so small pre-zoom tremor is
// not averaged away before feature tracking.
void ComputeAnalysisDims(unsigned int width, unsigned int height,
                         unsigned int targetWidth, unsigned int targetHeight,
                         unsigned int& factorX, unsigned int& factorY,
                         unsigned int& smallWidth, unsigned int& smallHeight) {
    factorX = (width + targetWidth - 1) / targetWidth;
    factorY = (height + targetHeight - 1) / targetHeight;
    smallWidth = (width + factorX - 1) / factorX;
    smallHeight = (height + factorY - 1) / factorY;
}

void ComputeSmallLumaDims(unsigned int width, unsigned int height,
                          unsigned int& factorX, unsigned int& factorY,
                          unsigned int& smallWidth, unsigned int& smallHeight) {
    ComputeAnalysisDims(width, height, 320, 180, factorX, factorY,
                        smallWidth, smallHeight);
}

void ComputeStabilizationLumaDims(
    unsigned int width, unsigned int height,
    unsigned int& factorX, unsigned int& factorY,
    unsigned int& smallWidth, unsigned int& smallHeight) {
    ComputeAnalysisDims(width, height, 640, 360, factorX, factorY,
                        smallWidth, smallHeight);
}

struct KeystoneQuadDetection {
    float2 corners[4]{};  // TL, TR, BR, BL in small-image pixel coordinates
    bool valid{false};
};

float2 LerpPoint(const float2& a, const float2& b, float t) {
    return make_float2(a.x + t * (b.x - a.x), a.y + t * (b.y - a.y));
}

float PointDistance(const float2& a, const float2& b) {
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

// TL->TR->BR->BL must turn consistently clockwise (positive cross products in
// y-down image coordinates); near-degenerate quads are rejected too.
bool QuadIsConvexClockwise(const float2 quad[4]) {
    for (int i = 0; i < 4; ++i) {
        const float2& p0 = quad[i];
        const float2& p1 = quad[(i + 1) & 3];
        const float2& p2 = quad[(i + 2) & 3];
        const float cross = (p1.x - p0.x) * (p2.y - p1.y) - (p1.y - p0.y) * (p2.x - p1.x);
        if (cross <= 1.0f) {
            return false;
        }
    }
    return true;
}

// CPU detection of the bright projected-slide quadrilateral on the tiny
// (<=320x180) luma snapshot. Runs a few times per second on a frame that was
// copied out asynchronously, so it never touches the GPU timeline.
// Steps: threshold at mean + k*sigma, largest 4-connected bright component via
// flood fill, corners from the component's x+y / x-y extremes, then area,
// convexity and aspect validation.
KeystoneQuadDetection DetectProjectedQuad(const float* luma, int width, int height) {
    KeystoneQuadDetection detection{};
    if (luma == nullptr || width <= 0 || height <= 0) {
        return detection;
    }
    const int count = width * height;

    double sum = 0.0;
    double sumSq = 0.0;
    for (int i = 0; i < count; ++i) {
        sum += luma[i];
        sumSq += static_cast<double>(luma[i]) * luma[i];
    }
    const double mean = sum / count;
    const double variance = std::max(sumSq / count - mean * mean, 0.0);
    const double sigma = std::sqrt(variance);
    // k is deliberately small: when the slide dominates the frame the mean sits
    // close to the slide brightness and a large k would push the threshold
    // above it. The area/shape validation below rejects bad segmentations.
    const float threshold =
        static_cast<float>(std::min(mean + kKeystoneThresholdSigmaK * sigma, 250.0));

    // 0 = below threshold, 1 = bright & unvisited, 2 = visited.
    std::vector<uint8_t> state(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        state[static_cast<size_t>(i)] = (luma[i] >= threshold) ? 1u : 0u;
    }

    std::vector<int> stack;
    stack.reserve(1024);

    int bestArea = 0;
    float2 bestCorners[4]{};

    for (int seed = 0; seed < count; ++seed) {
        if (state[static_cast<size_t>(seed)] != 1u) {
            continue;
        }

        int area = 0;
        int minSum = std::numeric_limits<int>::max();
        int maxSum = std::numeric_limits<int>::min();
        int minDiff = std::numeric_limits<int>::max();
        int maxDiff = std::numeric_limits<int>::min();
        float2 tl{}, tr{}, br{}, bl{};

        state[static_cast<size_t>(seed)] = 2u;
        stack.clear();
        stack.push_back(seed);
        while (!stack.empty()) {
            const int idx = stack.back();
            stack.pop_back();
            const int x = idx % width;
            const int y = idx / width;
            ++area;

            // Cheap robust corner picker: extremes of x+y and x-y.
            const int s = x + y;
            const int d = x - y;
            const float2 p = make_float2(static_cast<float>(x), static_cast<float>(y));
            if (s < minSum) { minSum = s; tl = p; }
            if (s > maxSum) { maxSum = s; br = p; }
            if (d > maxDiff) { maxDiff = d; tr = p; }
            if (d < minDiff) { minDiff = d; bl = p; }

            if (x > 0 && state[static_cast<size_t>(idx - 1)] == 1u) {
                state[static_cast<size_t>(idx - 1)] = 2u;
                stack.push_back(idx - 1);
            }
            if (x + 1 < width && state[static_cast<size_t>(idx + 1)] == 1u) {
                state[static_cast<size_t>(idx + 1)] = 2u;
                stack.push_back(idx + 1);
            }
            if (y > 0 && state[static_cast<size_t>(idx - width)] == 1u) {
                state[static_cast<size_t>(idx - width)] = 2u;
                stack.push_back(idx - width);
            }
            if (y + 1 < height && state[static_cast<size_t>(idx + width)] == 1u) {
                state[static_cast<size_t>(idx + width)] = 2u;
                stack.push_back(idx + width);
            }
        }

        if (area > bestArea) {
            bestArea = area;
            bestCorners[0] = tl;
            bestCorners[1] = tr;
            bestCorners[2] = br;
            bestCorners[3] = bl;
        }
    }

    if (bestArea < static_cast<int>(kKeystoneMinAreaFraction * static_cast<float>(count))) {
        return detection;
    }
    if (!QuadIsConvexClockwise(bestCorners)) {
        return detection;
    }

    const float avgWidth = 0.5f * (PointDistance(bestCorners[0], bestCorners[1]) +
                                   PointDistance(bestCorners[3], bestCorners[2]));
    const float avgHeight = 0.5f * (PointDistance(bestCorners[0], bestCorners[3]) +
                                    PointDistance(bestCorners[1], bestCorners[2]));
    if (avgWidth < 0.25f * static_cast<float>(width) ||
        avgHeight < 0.25f * static_cast<float>(height)) {
        return detection;
    }
    const float aspect = avgWidth / std::max(avgHeight, 1.0f);
    if (aspect < 0.3f || aspect > 4.0f) {
        return detection;
    }

    for (int i = 0; i < 4; ++i) {
        detection.corners[i] = bestCorners[i];
    }
    detection.valid = true;
    return detection;
}

// 4-point DLT: homography H with H * (rect corner) ~ quad corner, where the
// rect corners are (0,0), (w-1,0), (w-1,h-1), (0,h-1) and h22 is fixed to 1.
// The 8x8 system is solved with Gauss-Jordan elimination and partial pivoting
// in double precision — 4 correspondences, so this costs microseconds on the
// host and needs no external dependency.
bool SolveRectToQuadHomography(float width, float height, const float2 quad[4], float out[9]) {
    const double rectX[4] = {0.0, static_cast<double>(width) - 1.0,
                             static_cast<double>(width) - 1.0, 0.0};
    const double rectY[4] = {0.0, 0.0,
                             static_cast<double>(height) - 1.0, static_cast<double>(height) - 1.0};

    double a[8][9] = {};
    for (int i = 0; i < 4; ++i) {
        const double x = rectX[i];
        const double y = rectY[i];
        const double u = static_cast<double>(quad[i].x);
        const double v = static_cast<double>(quad[i].y);
        double* row0 = a[2 * i];
        double* row1 = a[2 * i + 1];
        row0[0] = x;  row0[1] = y;  row0[2] = 1.0;
        row0[6] = -u * x;  row0[7] = -u * y;  row0[8] = u;
        row1[3] = x;  row1[4] = y;  row1[5] = 1.0;
        row1[6] = -v * x;  row1[7] = -v * y;  row1[8] = v;
    }

    for (int col = 0; col < 8; ++col) {
        int pivot = col;
        for (int row = col + 1; row < 8; ++row) {
            if (std::abs(a[row][col]) > std::abs(a[pivot][col])) {
                pivot = row;
            }
        }
        if (std::abs(a[pivot][col]) < 1e-9) {
            return false;
        }
        if (pivot != col) {
            for (int c = 0; c < 9; ++c) {
                std::swap(a[pivot][c], a[col][c]);
            }
        }
        const double inv = 1.0 / a[col][col];
        for (int c = col; c < 9; ++c) {
            a[col][c] *= inv;
        }
        for (int row = 0; row < 8; ++row) {
            if (row == col) {
                continue;
            }
            const double factor = a[row][col];
            if (factor == 0.0) {
                continue;
            }
            for (int c = col; c < 9; ++c) {
                a[row][c] -= factor * a[col][c];
            }
        }
    }

    for (int i = 0; i < 8; ++i) {
        out[i] = static_cast<float>(a[i][8]);
    }
    out[8] = 1.0f;
    return true;
}


bool QueryDeviceLuid(int deviceId, LUID& luidOut)
{
#if defined(CUDA_VERSION) && CUDA_VERSION >= 11030
    if (!EnsureCudaDriverInitialized()) {
        return false;
    }

    CUdevice cuDevice{};
    if (cuDeviceGet(&cuDevice, deviceId) != CUDA_SUCCESS) {
        return false;
    }

    char luidBuffer[sizeof(LUID)] = {};
    unsigned int nodeMask = 0;
    if (cuDeviceGetLuid(luidBuffer, &nodeMask, cuDevice) == CUDA_SUCCESS) {
        std::memcpy(&luidOut, luidBuffer, sizeof(LUID));
        return true;
    }
#endif
    return false;
}

// Callers must have proven the stream drained. A mapped mipmapped array is a
// separate allocation that cudaDestroyExternalMemory does not release, so it
// is freed after its surface object and before its external-memory import.
// The level-zero array is a non-owning view into the mipmapped array. The
// original recording image has no surface object, so it passes nullptr.
void ReleaseMappedExternalImage(cudaSurfaceObject_t* surfaceObject,
                                cudaMipmappedArray_t& mipArray,
                                cudaArray_t& level0Array,
                                cudaExternalMemory_t& externalMemory,
                                const char* label) noexcept
{
    if (surfaceObject != nullptr && *surfaceObject != 0) {
        cudaDestroySurfaceObject(*surfaceObject);
        *surfaceObject = 0;
    }
    level0Array = nullptr;
    if (mipArray != nullptr) {
        const cudaError_t result = cudaFreeMipmappedArray(mipArray);
        if (result != cudaSuccess) {
            qWarning() << "CUDA" << label << "external-memory array release failed:"
                       << cudaGetErrorString(result);
        }
        mipArray = nullptr;
    }
    if (externalMemory != nullptr) {
        cudaDestroyExternalMemory(externalMemory);
        externalMemory = nullptr;
    }
}


} // namespace

struct CudaInteropSurface::AlternateOutput {
    Microsoft::WRL::ComPtr<ID3D12Resource> texture, cache;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    cudaExternalMemory_t memory{}, cacheMemory{};
    cudaMipmappedArray_t mip{}, cacheMip{};
    cudaArray_t array{}, cacheArray{};
    cudaSurfaceObject_t surface{}, cacheSurface{};
    cudaExternalSemaphore_t semaphore{};
    ~AlternateOutput() {
        ReleaseMappedExternalImage(&surface, mip, array, memory, "alternate scene");
        ReleaseMappedExternalImage(&cacheSurface, cacheMip, cacheArray, cacheMemory, "alternate cache");
        if (semaphore) cudaDestroyExternalSemaphore(semaphore);
    }
};


} // namespace okuflow

#endif // OKUFLOW_HAS_CUDA_EXT_MEMORY

#endif // _WIN32
