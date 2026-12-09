#ifdef _WIN32

#include "cuda_kernel_common.cuh"

namespace okuflow {

namespace {

__constant__ std::uint32_t gDisplayColorLut[256];

__device__ float ApplyContrastBrightness(float normalized, float contrast, float brightness) {
    return fminf(fmaxf((normalized - 0.5f) * contrast + 0.5f + brightness, 0.0f), 1.0f);
}

// Auto-contrast remap: stretch [lo, hi] to [0, 1], blended with the original
// value by `strength` (0 = untouched, 1 = full stretch). The range floor
// (16/255) prevents blowups on nearly flat frames.
__device__ float ApplyAutoContrast(float value, float lo, float hi, float strength) {
    const float range = fmaxf(hi - lo, 16.0f / 255.0f);
    const float stretched = fminf(fmaxf((value - lo) / range, 0.0f), 1.0f);
    return value + strength * (stretched - value);
}

// Contrast/brightness plus display color mode. Operates in place: each thread
// reads and writes only its own pixel, so no ping-pong buffer swap is needed.
// When enabled, the auto-contrast level stretch runs first (levels are read
// straight from device memory — no host readback), then contrast/brightness.
// Transform 0 preserves full color, transform 1 inverts each channel, and
// transform 2 maps luma through the app-provided constant-memory LUT.
__global__ void DisplayColorGradeKernel(uchar4* buffer, size_t pitchBytes,
                                        int width, int height,
                                        int colorTransform, float contrast, float brightness,
                                        const float2* autoContrastLevels,
                                        float autoContrastStrength) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) {
        return;
    }

    uchar4* row = RowAt(buffer, pitchBytes, y);
    const uchar4 pixel = row[x];

    float b = static_cast<float>(pixel.x) / 255.0f;
    float g = static_cast<float>(pixel.y) / 255.0f;
    float r = static_cast<float>(pixel.z) / 255.0f;

    if (autoContrastLevels != nullptr) {
        // One coalesced broadcast read per thread; the L2 cache absorbs it.
        const float2 levels = *autoContrastLevels;
        const float strength = fminf(fmaxf(autoContrastStrength, 0.0f), 1.0f);
        b = ApplyAutoContrast(b, levels.x, levels.y, strength);
        g = ApplyAutoContrast(g, levels.x, levels.y, strength);
        r = ApplyAutoContrast(r, levels.x, levels.y, strength);
    }

    b = ApplyContrastBrightness(b, contrast, brightness);
    g = ApplyContrastBrightness(g, contrast, brightness);
    r = ApplyContrastBrightness(r, contrast, brightness);

    switch (colorTransform) {
    case 1: {
        b = 1.0f - b;
        g = 1.0f - g;
        r = 1.0f - r;
        break;
    }
    case 2: {
        const float luma = 0.299f * r + 0.587f * g + 0.114f * b;
        const uchar4 mapped = UnpackBgra(gDisplayColorLut[FloatToByte(luma)]);
        b = static_cast<float>(mapped.x) / 255.0f;
        g = static_cast<float>(mapped.y) / 255.0f;
        r = static_cast<float>(mapped.z) / 255.0f;
        break;
    }
    default: break;
    }

    row[x] = make_uchar4(FloatToByte(b), FloatToByte(g), FloatToByte(r), pixel.w);
}

__device__ inline uchar4 YuvToBgra(int yValue, int u, int v,
                                 const YuvCoefficients& coefficients) {
    const auto pixel = ConvertYuvPixel(yValue, u, v, coefficients);
    return make_uchar4(pixel.b, pixel.g, pixel.r, 255u);
}

__global__ void Nv12ToBgraKernel(uchar4* dst, size_t dstPitch,
                                 const unsigned char* yPlane, size_t yPitch,
                                 const unsigned char* uvPlane, size_t uvPitch,
                                 int width, int height, YuvCoefficients coefficients) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) {
        return;
    }

    const unsigned char* yRow = yPlane + static_cast<size_t>(y) * yPitch;
    const unsigned char* uvRow = uvPlane + static_cast<size_t>(y >> 1) * uvPitch;
    const int uvIndex = x & ~1;
    const int u = uvRow[uvIndex];
    const int v = uvRow[uvIndex + 1];

    uchar4* dstRow = RowAt(dst, dstPitch, y);
    dstRow[x] = YuvToBgra(static_cast<int>(yRow[x]), u, v, coefficients);
}

// One thread per horizontal pixel pair (YUY2 stores Y0 U Y1 V per 2 pixels).
__global__ void Yuy2ToBgraKernel(uchar4* dst, size_t dstPitch,
                                 const unsigned char* src, size_t srcPitch,
                                 int width, int height, YuvCoefficients coefficients) {
    const int pairX = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    const int x0 = pairX * 2;
    if (x0 >= width || y >= height) {
        return;
    }

    const unsigned char* srcPtr = src + static_cast<size_t>(y) * srcPitch +
                                  static_cast<size_t>(pairX) * 4u;
    const int y0 = srcPtr[0];
    const int u = srcPtr[1];
    const int y1 = srcPtr[2];
    const int v = srcPtr[3];

    uchar4* dstRow = RowAt(dst, dstPitch, y);
    dstRow[x0] = YuvToBgra(y0, u, v, coefficients);
    if (x0 + 1 < width) {
        dstRow[x0 + 1] = YuvToBgra(y1, u, v, coefficients);
    }
}

// Clockwise quarter-turn rotation, gathered from the destination side so writes
// stay coalesced. dstWidth/dstHeight are the post-rotation extents.
__global__ void RotateQuarterKernel(uchar4* dst, size_t dstPitch,
                                    const uchar4* src, size_t srcPitch,
                                    int srcWidth, int srcHeight,
                                    int dstWidth, int dstHeight,
                                    int turns) {
    const int ox = blockIdx.x * blockDim.x + threadIdx.x;
    const int oy = blockIdx.y * blockDim.y + threadIdx.y;
    if (ox >= dstWidth || oy >= dstHeight) {
        return;
    }

    int ix = ox;
    int iy = oy;
    switch (turns) {
    case 1:  // 90 CW: dst(ox,oy) = src(oy, srcHeight-1-ox)
        ix = oy;
        iy = srcHeight - 1 - ox;
        break;
    case 2:  // 180
        ix = srcWidth - 1 - ox;
        iy = srcHeight - 1 - oy;
        break;
    case 3:  // 270 CW: dst(ox,oy) = src(srcWidth-1-oy, ox)
        ix = srcWidth - 1 - oy;
        iy = ox;
        break;
    default:
        break;
    }

    uchar4* dstRow = RowAt(dst, dstPitch, oy);
    dstRow[ox] = RowAt(src, srcPitch, iy)[ix];
}

// Perspective warp: each output pixel is mapped through the 3x3 homography
// (output px -> source px, row major, passed by value as kernel arguments so no
// constant-memory synchronization is needed) and sampled bilinearly. Pixels
// mapping outside the source rect are painted black.
struct KeystoneHomography {
    float m[9];
};

__global__ void KeystoneWarpKernel(uchar4* dst, size_t dstPitch,
                                   const uchar4* src, size_t srcPitch,
                                   int width, int height,
                                   KeystoneHomography h) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) {
        return;
    }

    const float fx = static_cast<float>(x);
    const float fy = static_cast<float>(y);
    const float w = h.m[6] * fx + h.m[7] * fy + h.m[8];

    uchar4* dstRow = RowAt(dst, dstPitch, y);
    if (fabsf(w) < 1e-8f) {
        dstRow[x] = make_uchar4(0, 0, 0, 255u);
        return;
    }

    const float invW = 1.0f / w;
    const float sx = (h.m[0] * fx + h.m[1] * fy + h.m[2]) * invW;
    const float sy = (h.m[3] * fx + h.m[4] * fy + h.m[5]) * invW;

    if (sx < 0.0f || sy < 0.0f ||
        sx > static_cast<float>(width - 1) || sy > static_cast<float>(height - 1)) {
        dstRow[x] = make_uchar4(0, 0, 0, 255u);
        return;
    }

    const float3 color = BilinearSample(src, srcPitch, sx, sy, width, height);
    dstRow[x] = make_uchar4(static_cast<unsigned char>(fminf(color.x + 0.5f, 255.0f)),
                            static_cast<unsigned char>(fminf(color.y + 0.5f, 255.0f)),
                            static_cast<unsigned char>(fminf(color.z + 0.5f, 255.0f)),
                            255u);
}

// 256-bin luma histogram. Full-frame rather than the small stabilization luma:
// the small image is produced by box-averaging, which squeezes the extremes and
// would bias the percentile levels inward; a full-frame pass is a single read
// per pixel (about the cost of the downsample itself) and measures the true
// distribution. Shared-memory block histograms keep global atomics to
// 256 per block. Requires blockDim.x * blockDim.y == 256.
__global__ void AutoContrastHistogramKernel(unsigned int* histogram,
                                            const uchar4* src, size_t srcPitch,
                                            int width, int height) {
    __shared__ unsigned int blockHist[256];
    const int tid = threadIdx.y * blockDim.x + threadIdx.x;
    blockHist[tid] = 0;
    __syncthreads();

    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x < width && y < height) {
        const uchar4 pixel = RowAt(src, srcPitch, y)[x];
        const float luma = 0.299f * static_cast<float>(pixel.z) +
                           0.587f * static_cast<float>(pixel.y) +
                           0.114f * static_cast<float>(pixel.x);
        const int bin = min(255, max(0, __float2int_rn(luma)));
        atomicAdd(&blockHist[bin], 1u);
    }
    __syncthreads();

    if (blockHist[tid] != 0) {
        atomicAdd(&histogram[tid], blockHist[tid]);
    }
}

// Single-thread scan over 256 bins (nanoseconds) that finds the 2nd/98th
// percentile levels and low-passes them in device memory; the grade kernel
// reads the result directly, so auto contrast never touches the host.
__global__ void AutoContrastAnalysisKernel(const unsigned int* histogram,
                                           int pixelCount,
                                           float2* levels,
                                           int levelsValid) {
    if (threadIdx.x != 0 || blockIdx.x != 0) {
        return;
    }

    const unsigned int total = static_cast<unsigned int>(max(pixelCount, 1));
    const unsigned int lowTarget = static_cast<unsigned int>(
        (static_cast<unsigned long long>(total) * 2ull) / 100ull);
    const unsigned int highTarget = static_cast<unsigned int>(
        (static_cast<unsigned long long>(total) * 98ull) / 100ull);

    int lo = 0;
    int hi = 255;
    unsigned int cumulative = 0;
    bool loFound = false;
    for (int bin = 0; bin < 256; ++bin) {
        cumulative += histogram[bin];
        if (!loFound && cumulative > lowTarget) {
            lo = bin;
            loFound = true;
        }
        if (cumulative >= highTarget) {
            hi = bin;
            break;
        }
    }
    if (hi <= lo) {
        hi = min(lo + 1, 255);
    }

    const float2 measured = make_float2(static_cast<float>(lo) / 255.0f,
                                        static_cast<float>(hi) / 255.0f);
    if (levelsValid != 0) {
        // Temporal smoothing (lerp 0.1) so slide transitions do not flash.
        const float2 previous = *levels;
        *levels = make_float2(previous.x + 0.1f * (measured.x - previous.x),
                              previous.y + 0.1f * (measured.y - previous.y));
    } else {
        *levels = measured;
    }
}

} // namespace

void LaunchDisplayColorGradeLinear(uchar4* buffer, size_t pitchBytes,
                                   int width, int height,
                                   int colorTransform, float contrast, float brightness,
                                   const float2* autoContrastLevels,
                                   float autoContrastStrength,
                                   cudaStream_t stream) {
    if (width <= 0 || height <= 0) {
        return;
    }
    const dim3 blockSize(16, 16);
    const dim3 gridSize((width + blockSize.x - 1) / blockSize.x,
                        (height + blockSize.y - 1) / blockSize.y);
    DisplayColorGradeKernel<<<gridSize, blockSize, 0, stream>>>(buffer, pitchBytes,
                                                                width, height,
                                                                colorTransform, contrast, brightness,
                                                                autoContrastLevels,
                                                                autoContrastStrength);
    CheckCuda("DisplayColorGradeKernel launch failed");
}

void LaunchNv12ToBgraLinear(uchar4* dst, size_t dstPitchBytes,
                            const unsigned char* yPlane, size_t yPitchBytes,
                            const unsigned char* uvPlane, size_t uvPitchBytes,
                            int width, int height,
                            cudaStream_t stream, YuvColorInfo color) {
    if (width <= 0 || height <= 0) {
        return;
    }
    const dim3 blockSize(16, 16);
    const dim3 gridSize((width + blockSize.x - 1) / blockSize.x,
                        (height + blockSize.y - 1) / blockSize.y);
    Nv12ToBgraKernel<<<gridSize, blockSize, 0, stream>>>(dst, dstPitchBytes,
                                                         yPlane, yPitchBytes,
                                                         uvPlane, uvPitchBytes,
                                                         width, height, GetYuvCoefficients(color));
    CheckCuda("Nv12ToBgraKernel launch failed");
}

void LaunchYuy2ToBgraLinear(uchar4* dst, size_t dstPitchBytes,
                            const unsigned char* src, size_t srcPitchBytes,
                            int width, int height,
                            cudaStream_t stream, YuvColorInfo color) {
    if (width <= 0 || height <= 0) {
        return;
    }
    const int pairCount = (width + 1) / 2;
    const dim3 blockSize(16, 16);
    const dim3 gridSize((pairCount + blockSize.x - 1) / blockSize.x,
                        (height + blockSize.y - 1) / blockSize.y);
    Yuy2ToBgraKernel<<<gridSize, blockSize, 0, stream>>>(dst, dstPitchBytes,
                                                         src, srcPitchBytes,
                                                         width, height, GetYuvCoefficients(color));
    CheckCuda("Yuy2ToBgraKernel launch failed");
}

void LaunchRotateQuarterLinear(uchar4* dst, size_t dstPitchBytes,
                               const uchar4* src, size_t srcPitchBytes,
                               int srcWidth, int srcHeight,
                               int quarterTurnsClockwise,
                               cudaStream_t stream) {
    if (srcWidth <= 0 || srcHeight <= 0 ||
        quarterTurnsClockwise < 1 || quarterTurnsClockwise > 3) {
        return;
    }
    const bool swapExtent = (quarterTurnsClockwise & 1) != 0;
    const int dstWidth = swapExtent ? srcHeight : srcWidth;
    const int dstHeight = swapExtent ? srcWidth : srcHeight;
    const dim3 blockSize(16, 16);
    const dim3 gridSize((dstWidth + blockSize.x - 1) / blockSize.x,
                        (dstHeight + blockSize.y - 1) / blockSize.y);
    RotateQuarterKernel<<<gridSize, blockSize, 0, stream>>>(dst, dstPitchBytes,
                                                            src, srcPitchBytes,
                                                            srcWidth, srcHeight,
                                                            dstWidth, dstHeight,
                                                            quarterTurnsClockwise);
    CheckCuda("RotateQuarterKernel launch failed");
}

void LaunchKeystoneWarp(uchar4* dst, size_t dstPitchBytes,
                        const uchar4* src, size_t srcPitchBytes,
                        int width, int height,
                        const float homography[9],
                        cudaStream_t stream) {
    if (width <= 0 || height <= 0 || homography == nullptr) {
        return;
    }
    KeystoneHomography h{};
    for (int i = 0; i < 9; ++i) {
        h.m[i] = homography[i];
    }
    const dim3 blockSize(16, 16);
    const dim3 gridSize((width + blockSize.x - 1) / blockSize.x,
                        (height + blockSize.y - 1) / blockSize.y);
    KeystoneWarpKernel<<<gridSize, blockSize, 0, stream>>>(dst, dstPitchBytes,
                                                           src, srcPitchBytes,
                                                           width, height,
                                                           h);
    CheckCuda("KeystoneWarpKernel launch failed");
}

void LaunchAutoContrastHistogram(unsigned int* histogram256,
                                 const uchar4* src, size_t srcPitchBytes,
                                 int width, int height,
                                 cudaStream_t stream) {
    if (width <= 0 || height <= 0) {
        return;
    }
    CheckCudaStatus(cudaMemsetAsync(histogram256, 0, 256 * sizeof(unsigned int), stream),
                    "cudaMemsetAsync histogram failed");
    // 16x16 = 256 threads per block: one shared bin per thread.
    const dim3 blockSize(16, 16);
    const dim3 gridSize((width + blockSize.x - 1) / blockSize.x,
                        (height + blockSize.y - 1) / blockSize.y);
    AutoContrastHistogramKernel<<<gridSize, blockSize, 0, stream>>>(histogram256,
                                                                    src, srcPitchBytes,
                                                                    width, height);
    CheckCuda("AutoContrastHistogramKernel launch failed");
}

void LaunchAutoContrastAnalysis(const unsigned int* histogram256,
                                int pixelCount,
                                float2* levels,
                                bool levelsValid,
                                cudaStream_t stream) {
    if (pixelCount <= 0) {
        return;
    }
    AutoContrastAnalysisKernel<<<1, 1, 0, stream>>>(histogram256,
                                                    pixelCount,
                                                    levels,
                                                    levelsValid ? 1 : 0);
    CheckCuda("AutoContrastAnalysisKernel launch failed");
}

bool UploadDisplayColorLut(const std::uint32_t* lut256, cudaStream_t stream) {
    if (!lut256) {
        return false;
    }
    return cudaMemcpyToSymbolAsync(gDisplayColorLut, lut256,
                                   sizeof(gDisplayColorLut), 0,
                                   cudaMemcpyHostToDevice, stream) == cudaSuccess;
}

} // namespace okuflow

#endif // _WIN32
