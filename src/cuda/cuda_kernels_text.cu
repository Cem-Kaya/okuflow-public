#ifdef _WIN32

#include "cuda_kernel_common.cuh"

namespace okuflow {

namespace {

__device__ inline const float* FloatRow(const float* base, size_t pitch, int y) {
    return reinterpret_cast<const float*>(reinterpret_cast<const char*>(base) + static_cast<size_t>(y) * pitch);
}

__device__ inline float* FloatRow(float* base, size_t pitch, int y) {
    return reinterpret_cast<float*>(reinterpret_cast<char*>(base) + static_cast<size_t>(y) * pitch);
}

__device__ inline const unsigned char* ByteRow(const unsigned char* base, size_t pitch, int y) {
    return reinterpret_cast<const unsigned char*>(reinterpret_cast<const char*>(base) + static_cast<size_t>(y) * pitch);
}

__device__ inline unsigned char* ByteRow(unsigned char* base, size_t pitch, int y) {
    return reinterpret_cast<unsigned char*>(reinterpret_cast<char*>(base) + static_cast<size_t>(y) * pitch);
}

__device__ inline float PixelLuma(const uchar4& p) {
    return (0.114f * static_cast<float>(p.x) +
            0.587f * static_cast<float>(p.y) +
            0.299f * static_cast<float>(p.z)) / 255.0f;
}

__global__ void TextLumaKernel(float* luma, size_t floatPitch,
                               const uchar4* src, size_t srcPitch,
                               int width, int height) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    FloatRow(luma, floatPitch, y)[x] = PixelLuma(RowAt(src, srcPitch, y)[x]);
}

// One thread per row/column gives an O(N) sliding window without integral-image
// overflow or a wide per-pixel loop. Camera rows/columns run independently.
template<bool WithSquares>
__global__ void TextBoxHorizontalKernel(const float* luma, size_t pitch,
                                        float* horizontal, float* sqHorizontal,
                                        int width, int height, int radius) {
    const int y = blockIdx.x * blockDim.x + threadIdx.x;
    if (y >= height) return;
    const float* in = FloatRow(luma, pitch, y);
    float* out = FloatRow(horizontal, pitch, y);
    float* sqOut = WithSquares ? FloatRow(sqHorizontal, pitch, y) : nullptr;
    float sum = 0.0f;
    float sq = 0.0f;
    int count = 0;
    for (int i = 0; i <= min(radius, width - 1); ++i) {
        sum += in[i]; if constexpr (WithSquares) sq += in[i] * in[i]; ++count;
    }
    for (int x = 0; x < width; ++x) {
        if (x > 0) {
            const int add = x + radius;
            const int remove = x - radius - 1;
            if (add < width) { sum += in[add]; if constexpr (WithSquares) sq += in[add] * in[add]; ++count; }
            if (remove >= 0) { sum -= in[remove]; if constexpr (WithSquares) sq -= in[remove] * in[remove]; --count; }
        }
        out[x] = sum / static_cast<float>(max(count, 1));
        if constexpr (WithSquares) sqOut[x] = sq / static_cast<float>(max(count, 1));
    }
}

template<bool WithSquares>
__global__ void TextBoxVerticalKernel(const float* horizontal,
                                      const float* sqHorizontal,
                                      size_t pitch, float* mean, float* sqMean,
                                      int width, int height, int radius) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    if (x >= width) return;
    float sum = 0.0f;
    float sq = 0.0f;
    int count = 0;
    for (int i = 0; i <= min(radius, height - 1); ++i) {
        sum += FloatRow(horizontal, pitch, i)[x];
        if constexpr (WithSquares) sq += FloatRow(sqHorizontal, pitch, i)[x];
        ++count;
    }
    for (int y = 0; y < height; ++y) {
        if (y > 0) {
            const int add = y + radius;
            const int remove = y - radius - 1;
            if (add < height) {
                sum += FloatRow(horizontal, pitch, add)[x];
                if constexpr (WithSquares) sq += FloatRow(sqHorizontal, pitch, add)[x];
                ++count;
            }
            if (remove >= 0) {
                sum -= FloatRow(horizontal, pitch, remove)[x];
                if constexpr (WithSquares) sq -= FloatRow(sqHorizontal, pitch, remove)[x];
                --count;
            }
        }
        FloatRow(mean, pitch, y)[x] = sum / static_cast<float>(max(count, 1));
        if constexpr (WithSquares) FloatRow(sqMean, pitch, y)[x] = sq / static_cast<float>(max(count, 1));
    }
}

__global__ void TextSceneAnalysisKernel(const unsigned int* histogram,
                                        int pixelCount, int4* analysis) {
    if (blockIdx.x != 0 || threadIdx.x != 0 || pixelCount <= 0) return;
    double sum = 0.0;
    double sumSq = 0.0;
    for (int i = 0; i < 256; ++i) {
        const double n = static_cast<double>(histogram[i]);
        const double v = static_cast<double>(i) / 255.0;
        sum += n * v;
        sumSq += n * v * v;
    }
    const float mean = static_cast<float>(sum / static_cast<double>(pixelCount));
    const float variance = fmaxf(static_cast<float>(sumSq / static_cast<double>(pixelCount)) - mean * mean, 0.0f);
    const float contrast = sqrtf(variance);
    double thirdMoment = 0.0;
    for (int i = 0; i < 256; ++i) {
        const double centered = static_cast<double>(i) / 255.0 - static_cast<double>(mean);
        thirdMoment += static_cast<double>(histogram[i]) * centered * centered * centered;
    }
    thirdMoment /= static_cast<double>(pixelCount);
    // Bright strokes on a dark field create a positive luma tail; dark ink on
    // pale paper creates a negative one. Near-symmetric scenes use mean as a
    // stable fallback instead of letting tiny histogram changes flip polarity.
    const int lightText = fabs(thirdMoment) > 1.0e-5 ? (thirdMoment > 0.0 ? 1 : 0)
                                                     : (mean < 0.46f ? 1 : 0);
    const int scene = mean > 0.62f ? 1 : (mean < 0.34f ? 2 : 0);
    *analysis = make_int4(lightText, scene,
                          static_cast<int>(mean * 10000.0f),
                          static_cast<int>(contrast * 10000.0f));
}

__global__ void BackgroundFlattenKernel(uchar4* dst, size_t dstPitch,
                                        const uchar4* src, size_t srcPitch,
                                        const float* luma, const float* mean,
                                        size_t floatPitch, int width, int height,
                                        float strength, int suppressGlare,
                                        float glareStrength, const int4* analysis) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    const uchar4 p = RowAt(src, srcPitch, y)[x];
    const float lum = FloatRow(luma, floatPitch, y)[x];
    const float background = FloatRow(mean, floatPitch, y)[x];
    const int scene = analysis ? analysis->y : 0;
    const float backgroundTarget = scene == 1 ? 0.78f : (scene == 2 ? 0.28f : 0.55f);
    float corrected = fminf(fmaxf(lum + fminf(fmaxf(strength, 0.0f), 1.0f) *
                                  (backgroundTarget - background), 0.0f), 1.0f);
    if (suppressGlare && lum > 0.94f && background < 0.91f) {
        const float replacement = fminf(background + 0.08f, 0.94f);
        const float glare = fminf(fmaxf((lum - 0.94f) / 0.06f, 0.0f), 1.0f) *
                            fminf(fmaxf(glareStrength, 0.0f), 1.0f);
        corrected += glare * (replacement - corrected);
    }
    const float delta = (corrected - lum) * 255.0f;
    uchar4* row = RowAt(dst, dstPitch, y);
    row[x] = make_uchar4(static_cast<unsigned char>(fminf(fmaxf(static_cast<float>(p.x) + delta, 0.0f), 255.0f)),
                         static_cast<unsigned char>(fminf(fmaxf(static_cast<float>(p.y) + delta, 0.0f), 255.0f)),
                         static_cast<unsigned char>(fminf(fmaxf(static_cast<float>(p.z) + delta, 0.0f), 255.0f)), p.w);
}

constexpr int kClaheTilesX = 8;
constexpr int kClaheTilesY = 8;

__global__ void ClaheHistogramKernel(unsigned int* histograms,
                                     const uchar4* src, size_t srcPitch,
                                     int width, int height) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    const int tx = min((x * kClaheTilesX) / max(width, 1), kClaheTilesX - 1);
    const int ty = min((y * kClaheTilesY) / max(height, 1), kClaheTilesY - 1);
    const int bin = min(static_cast<int>(PixelLuma(RowAt(src, srcPitch, y)[x]) * 255.0f), 255);
    atomicAdd(&histograms[(ty * kClaheTilesX + tx) * 256 + bin], 1u);
}

__global__ void ClaheMapKernel(const unsigned int* histograms, float* maps,
                               int width, int height, float clipLimit) {
    const int tile = blockIdx.x;
    const int bin = threadIdx.x;
    __shared__ unsigned int scan[256];
    __shared__ unsigned int clippedTotal;
    if (bin == 0) clippedTotal = 0;
    __syncthreads();
    const int tilePixels = max(1, ((width + 7) / 8) * ((height + 7) / 8));
    const unsigned int clip = max(1u, static_cast<unsigned int>(fmaxf(clipLimit, 1.0f) * tilePixels / 256.0f));
    unsigned int value = histograms[tile * 256 + bin];
    if (value > clip) atomicAdd(&clippedTotal, value - clip);
    value = min(value, clip);
    scan[bin] = value;
    __syncthreads();
    value += clippedTotal / 256u + (static_cast<unsigned int>(bin) < (clippedTotal % 256u) ? 1u : 0u);
    scan[bin] = value;
    __syncthreads();
    for (int offset = 1; offset < 256; offset <<= 1) {
        const unsigned int add = bin >= offset ? scan[bin - offset] : 0u;
        __syncthreads();
        scan[bin] += add;
        __syncthreads();
    }
    const unsigned int total = max(scan[255], 1u);
    maps[tile * 256 + bin] = static_cast<float>(scan[bin]) / static_cast<float>(total);
}

__global__ void ClaheApplyKernel(uchar4* dst, size_t dstPitch,
                                 const uchar4* src, size_t srcPitch,
                                 const float* maps, int width, int height) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    const uchar4 p = RowAt(src, srcPitch, y)[x];
    const float lum = PixelLuma(p);
    const int bin = min(static_cast<int>(lum * 255.0f), 255);
    const float gx = (static_cast<float>(x) + 0.5f) * kClaheTilesX / max(width, 1) - 0.5f;
    const float gy = (static_cast<float>(y) + 0.5f) * kClaheTilesY / max(height, 1) - 0.5f;
    const int x0 = max(0, min(kClaheTilesX - 1, static_cast<int>(floorf(gx))));
    const int y0 = max(0, min(kClaheTilesY - 1, static_cast<int>(floorf(gy))));
    const int x1 = max(0, min(static_cast<int>(floorf(gx)) + 1, kClaheTilesX - 1));
    const int y1 = max(0, min(static_cast<int>(floorf(gy)) + 1, kClaheTilesY - 1));
    const float tx = fminf(fmaxf(gx - floorf(gx), 0.0f), 1.0f);
    const float ty = fminf(fmaxf(gy - floorf(gy), 0.0f), 1.0f);
    const float a = maps[(y0 * 8 + x0) * 256 + bin];
    const float b = maps[(y0 * 8 + x1) * 256 + bin];
    const float c = maps[(y1 * 8 + x0) * 256 + bin];
    const float d = maps[(y1 * 8 + x1) * 256 + bin];
    const float mapped = (a + tx * (b - a)) + ty * ((c + tx * (d - c)) - (a + tx * (b - a)));
    const float delta = (mapped - lum) * 255.0f;
    RowAt(dst, dstPitch, y)[x] = make_uchar4(
        static_cast<unsigned char>(fminf(fmaxf(p.x + delta, 0.0f), 255.0f)),
        static_cast<unsigned char>(fminf(fmaxf(p.y + delta, 0.0f), 255.0f)),
        static_cast<unsigned char>(fminf(fmaxf(p.z + delta, 0.0f), 255.0f)), p.w);
}

__device__ inline float SmoothStep(float edge0, float edge1, float x) {
    const float t = fminf(fmaxf((x - edge0) / fmaxf(edge1 - edge0, 1.0e-5f), 0.0f), 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

__global__ void SauvolaMaskKernel(unsigned char* mask, size_t maskPitch,
                                  const float* luma, const float* mean,
                                  const float* sqMean, size_t floatPitch,
                                  int width, int height, float k, float softness,
                                  int polarityMode, const int4* analysis) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    const float lum = FloatRow(luma, floatPitch, y)[x];
    const float m = FloatRow(mean, floatPitch, y)[x];
    const float variance = fmaxf(FloatRow(sqMean, floatPitch, y)[x] - m * m, 0.0f);
    const float sauvolaFactor = 1.0f + fminf(fmaxf(k, 0.1f), 0.5f) * (sqrtf(variance) / 0.5f - 1.0f);
    const float threshold = m * sauvolaFactor;
    const float s = fminf(fmaxf(softness, 0.002f), 0.25f);
    const bool lightText = polarityMode == 2 || (polarityMode == 0 && analysis && analysis->x != 0);
    // Sauvola assumes dark ink on a light background. Apply it to inverted
    // intensity and mean for light text; variance is unchanged by inversion.
    // Reversing only the comparison would classify a uniform dark field as ink.
    const float invertedThreshold = (1.0f - m) * sauvolaFactor;
    const float ink = lightText ? 1.0f - SmoothStep(invertedThreshold - s, invertedThreshold + s, 1.0f - lum)
                                : 1.0f - SmoothStep(threshold - s, threshold + s, lum);
    ByteRow(mask, maskPitch, y)[x] = FloatToByte(ink);
}

__global__ void StrokeWeightKernel(unsigned char* dst, size_t dstPitch,
                                   const unsigned char* src, size_t srcPitch,
                                   int width, int height, int radius, int dilate) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    int result = dilate ? 0 : 255;
    for (int j = -radius; j <= radius; ++j) {
        const unsigned char* row = ByteRow(src, srcPitch, max(0, min(height - 1, y + j)));
        for (int i = -radius; i <= radius; ++i) {
            const int v = row[max(0, min(width - 1, x + i))];
            result = dilate ? max(result, v) : min(result, v);
        }
    }
    ByteRow(dst, dstPitch, y)[x] = static_cast<unsigned char>(result);
}

__global__ void TextHysteresisKernel(unsigned char* mask, size_t pitch,
                                     unsigned char* history, int width, int height,
                                     float strength, int historyValid) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    unsigned char* current = ByteRow(mask, pitch, y);
    unsigned char* previous = ByteRow(history, pitch, y);
    // Preserve Sauvola's soft coverage. Only an uncertain classification holds
    // its previous coverage, so anti-shimmer does not erase edge softness.
    unsigned char stable = current[x];
    if (historyValid && fabsf(stable / 255.0f - 0.5f) < strength) stable = previous[x];
    current[x] = stable;
    previous[x] = stable;
}

__device__ inline uchar4 TextColors(float ink,
                                    std::uint32_t foregroundBgra,
                                    std::uint32_t backgroundBgra) {
    const uchar4 foreground = UnpackBgra(foregroundBgra);
    const uchar4 background = UnpackBgra(backgroundBgra);
    return make_uchar4(
        static_cast<unsigned char>(background.x + ink * (foreground.x - background.x)),
        static_cast<unsigned char>(background.y + ink * (foreground.y - background.y)),
        static_cast<unsigned char>(background.z + ink * (foreground.z - background.z)), 255u);
}

__global__ void TextMaskCompositeKernel(uchar4* dst, size_t dstPitch,
                                        const uchar4* src, size_t srcPitch,
                                        const unsigned char* mask, size_t maskPitch,
                                        int width, int height,
                                        std::uint32_t foregroundBgra,
                                        std::uint32_t backgroundBgra,
                                        int compositeMode, const int4* analysis) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    const bool replaceImage = compositeMode == 1 ||
                              (compositeMode == 2 && analysis && analysis->y != 0);
    if (compositeMode == 2 && !replaceImage) {
        // Mixed scenes already contain the flattened/sharpened image. Exact
        // in-place aliasing needs no pixel or mask access; out-of-place keeps
        // the public copy behavior. Partial overlap is not supported.
        if (dst != src || dstPitch != srcPitch) {
            RowAt(dst, dstPitch, y)[x] = RowAt(src, srcPitch, y)[x];
        }
        return;
    }
    const float ink = ByteRow(mask, maskPitch, y)[x] / 255.0f;
    const uchar4 mapped = TextColors(ink, foregroundBgra, backgroundBgra);
    if (replaceImage) {
        // Replacement consumes only the mask and always produces opaque BGRA.
        RowAt(dst, dstPitch, y)[x] = mapped;
    } else {
        const uchar4 p = RowAt(src, srcPitch, y)[x];
        const float blend = 0.7f * ink;
        RowAt(dst, dstPitch, y)[x] = make_uchar4(
            static_cast<unsigned char>(p.x + blend * (mapped.x - p.x)),
            static_cast<unsigned char>(p.y + blend * (mapped.y - p.y)),
            static_cast<unsigned char>(p.z + blend * (mapped.z - p.z)), p.w);
    }
}

__global__ void Bilateral3x3Kernel(uchar4* dst, size_t dstPitch,
                                   const uchar4* src, size_t srcPitch,
                                   int width, int height,
                                   const int4* replacementAnalysis) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    // Same class test as composite mode 2, which then rewrites every pixel
    // from the mask alone; sharpening a document scene would be discarded.
    if (replacementAnalysis && replacementAnalysis->y != 0) return;
    const float3 center = ReadPixelLinear(src, srcPitch, x, y, width, height);
    float3 sum = make_float3(0.0f, 0.0f, 0.0f);
    float weights = 0.0f;
    for (int j = -1; j <= 1; ++j) {
        for (int i = -1; i <= 1; ++i) {
            const float3 p = ReadPixelLinear(src, srcPitch, x + i, y + j, width, height);
            const float db = p.x - center.x, dg = p.y - center.y, dr = p.z - center.z;
            const float spatial = (i == 0 && j == 0) ? 1.0f : ((i == 0 || j == 0) ? 0.78f : 0.61f);
            const float range = expf(-(db * db + dg * dg + dr * dr) / (3.0f * 28.0f * 28.0f));
            const float w = spatial * range;
            sum.x += p.x * w; sum.y += p.y * w; sum.z += p.z * w; weights += w;
        }
    }
    RowAt(dst, dstPitch, y)[x] = make_uchar4(
        static_cast<unsigned char>(sum.x / weights + 0.5f),
        static_cast<unsigned char>(sum.y / weights + 0.5f),
        static_cast<unsigned char>(sum.z / weights + 0.5f), 255u);
}

__global__ void SmartSharpenKernel(uchar4* dst, size_t dstPitch,
                                   const uchar4* src, size_t srcPitch,
                                   const unsigned char* mask, size_t maskPitch,
                                   int width, int height, float strength, int selective,
                                   const int4* replacementAnalysis) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    if (replacementAnalysis && replacementAnalysis->y != 0) return;
    const float3 center = ReadPixelLinear(src, srcPitch, x, y, width, height);
    const float3 blurred = BoxBlur3x3(src, srcPitch, x, y, width, height);
    float factor = fminf(fmaxf(strength, 0.0f), 1.0f) * 1.6f;
    if (selective && mask) {
        int lo = 255, hi = 0;
        for (int j = -1; j <= 1; ++j) {
            const unsigned char* row = ByteRow(mask, maskPitch, max(0, min(height - 1, y + j)));
            for (int i = -1; i <= 1; ++i) {
                const int v = row[max(0, min(width - 1, x + i))]; lo = min(lo, v); hi = max(hi, v);
            }
        }
        factor *= static_cast<float>(hi - lo) / 255.0f;
    }
    const float clampAmount = 28.0f;
    const float db = fminf(fmaxf((center.x - blurred.x) * factor, -clampAmount), clampAmount);
    const float dg = fminf(fmaxf((center.y - blurred.y) * factor, -clampAmount), clampAmount);
    const float dr = fminf(fmaxf((center.z - blurred.z) * factor, -clampAmount), clampAmount);
    RowAt(dst, dstPitch, y)[x] = make_uchar4(
        static_cast<unsigned char>(fminf(fmaxf(center.x + db, 0.0f), 255.0f)),
        static_cast<unsigned char>(fminf(fmaxf(center.y + dg, 0.0f), 255.0f)),
        static_cast<unsigned char>(fminf(fmaxf(center.z + dr, 0.0f), 255.0f)), 255u);
}

__global__ void FocusMetricKernel(const float* luma, size_t pitch,
                                  int width, int height, float2* stats) {
    const int sx = blockIdx.x * blockDim.x + threadIdx.x;
    const int sy = blockIdx.y * blockDim.y + threadIdx.y;
    const int x = sx * 4 + 2;
    const int y = sy * 4 + 2;
    if (x >= width - 1 || y >= height - 1) return;
    const float center = FloatRow(luma, pitch, y)[x];
    const float lap = FloatRow(luma, pitch, y)[x - 1] + FloatRow(luma, pitch, y)[x + 1] +
                      FloatRow(luma, pitch, y - 1)[x] + FloatRow(luma, pitch, y + 1)[x] - 4.0f * center;
    atomicAdd(&stats->x, lap);
    atomicAdd(&stats->y, lap * lap);
}

} // namespace

void LaunchTextLocalMean(float* luma, size_t floatPitchBytes,
                         float* horizontal, float* mean,
                         const uchar4* src, size_t srcPitchBytes,
                         int width, int height, int radius,
                         cudaStream_t stream) {
    const dim3 block(16, 16);
    const dim3 grid((width + 15) / 16, (height + 15) / 16);
    TextLumaKernel<<<grid, block, 0, stream>>>(luma, floatPitchBytes, src, srcPitchBytes, width, height);
    TextBoxHorizontalKernel<false><<<(height + 127) / 128, 128, 0, stream>>>(luma, floatPitchBytes,
        horizontal, nullptr, width, height, max(1, radius));
    TextBoxVerticalKernel<false><<<(width + 127) / 128, 128, 0, stream>>>(horizontal, nullptr,
        floatPitchBytes, mean, nullptr, width, height, max(1, radius));
    CheckCuda("text local-mean launch failed");
}

void LaunchTextLocalStatistics(float* luma, size_t floatPitchBytes,
                               float* horizontal, float* mean,
                               float* sqHorizontal, float* sqMean,
                               const uchar4* src, size_t srcPitchBytes,
                               int width, int height, int radius,
                               cudaStream_t stream) {
    const dim3 block(16, 16);
    const dim3 grid((width + 15) / 16, (height + 15) / 16);
    TextLumaKernel<<<grid, block, 0, stream>>>(luma, floatPitchBytes, src, srcPitchBytes, width, height);
    TextBoxHorizontalKernel<true><<<(height + 127) / 128, 128, 0, stream>>>(luma, floatPitchBytes,
        horizontal, sqHorizontal, width, height, max(1, radius));
    TextBoxVerticalKernel<true><<<(width + 127) / 128, 128, 0, stream>>>(horizontal, sqHorizontal,
        floatPitchBytes, mean, sqMean, width, height, max(1, radius));
    CheckCuda("text local-statistics launch failed");
}

void LaunchTextSceneAnalysis(const unsigned int* histogram256, int pixelCount,
                             int4* analysis, cudaStream_t stream) {
    TextSceneAnalysisKernel<<<1, 1, 0, stream>>>(histogram256, pixelCount, analysis);
    CheckCuda("text scene analysis launch failed");
}

void LaunchBackgroundFlattenLinear(uchar4* dst, size_t dstPitchBytes,
                                   const uchar4* src, size_t srcPitchBytes,
                                   const float* luma, const float* mean,
                                   size_t floatPitchBytes, int width, int height,
                                   float strength, bool suppressGlare,
                                   float glareStrength, const int4* analysis,
                                   cudaStream_t stream) {
    const dim3 block(16, 16), grid((width + 15) / 16, (height + 15) / 16);
    BackgroundFlattenKernel<<<grid, block, 0, stream>>>(dst, dstPitchBytes, src, srcPitchBytes,
        luma, mean, floatPitchBytes, width, height, strength,
        suppressGlare ? 1 : 0, glareStrength, analysis);
    CheckCuda("background flatten launch failed");
}

void LaunchClaheLinear(uchar4* dst, size_t dstPitchBytes,
                       const uchar4* src, size_t srcPitchBytes,
                       unsigned int* tileHistograms, float* tileMaps,
                       int width, int height, float clipLimit,
                       cudaStream_t stream) {
    CheckCudaStatus(cudaMemsetAsync(tileHistograms, 0, 64 * 256 * sizeof(unsigned int), stream),
                    "CLAHE histogram clear failed");
    const dim3 block(16, 16), grid((width + 15) / 16, (height + 15) / 16);
    ClaheHistogramKernel<<<grid, block, 0, stream>>>(tileHistograms, src, srcPitchBytes, width, height);
    ClaheMapKernel<<<64, 256, 0, stream>>>(tileHistograms, tileMaps, width, height, clipLimit);
    ClaheApplyKernel<<<grid, block, 0, stream>>>(dst, dstPitchBytes, src, srcPitchBytes, tileMaps, width, height);
    CheckCuda("CLAHE launch failed");
}

void LaunchSauvolaMask(unsigned char* mask, size_t maskPitchBytes,
                       const float* luma, const float* mean, const float* sqMean,
                       size_t floatPitchBytes, int width, int height,
                       float strength, float softness, int polarityMode,
                       const int4* analysis, cudaStream_t stream) {
    const dim3 block(16, 16), grid((width + 15) / 16, (height + 15) / 16);
    SauvolaMaskKernel<<<grid, block, 0, stream>>>(mask, maskPitchBytes, luma, mean, sqMean,
        floatPitchBytes, width, height, strength, softness, polarityMode, analysis);
    CheckCuda("Sauvola mask launch failed");
}

void LaunchStrokeWeight(unsigned char* dst, size_t dstPitchBytes,
                        const unsigned char* src, size_t srcPitchBytes,
                        int width, int height, int strokeWeight,
                        cudaStream_t stream) {
    if (strokeWeight == 0) return;
    const dim3 block(16, 16), grid((width + 15) / 16, (height + 15) / 16);
    StrokeWeightKernel<<<grid, block, 0, stream>>>(dst, dstPitchBytes, src, srcPitchBytes,
        width, height, min(abs(strokeWeight), 3), strokeWeight > 0 ? 1 : 0);
    CheckCuda("stroke-weight launch failed");
}

void LaunchTextMaskHysteresis(unsigned char* mask, size_t maskPitchBytes,
                              unsigned char* history, int width, int height,
                              float strength, bool historyValid,
                              cudaStream_t stream) {
    const dim3 block(16, 16), grid((width + 15) / 16, (height + 15) / 16);
    TextHysteresisKernel<<<grid, block, 0, stream>>>(mask, maskPitchBytes, history,
        width, height, strength, historyValid ? 1 : 0);
    CheckCuda("text hysteresis launch failed");
}

void LaunchTextMaskComposite(uchar4* dst, size_t dstPitchBytes,
                             const uchar4* src, size_t srcPitchBytes,
                             const unsigned char* mask, size_t maskPitchBytes,
                             int width, int height,
                             std::uint32_t foregroundBgra,
                             std::uint32_t backgroundBgra,
                             int compositeMode, const int4* analysis,
                             cudaStream_t stream) {
    const dim3 block(16, 16), grid((width + 15) / 16, (height + 15) / 16);
    TextMaskCompositeKernel<<<grid, block, 0, stream>>>(dst, dstPitchBytes, src, srcPitchBytes,
        mask, maskPitchBytes, width, height, foregroundBgra, backgroundBgra,
        compositeMode, analysis);
    CheckCuda("text-mask composite launch failed");
}

void LaunchSmartSharpenLinear(uchar4* dst, size_t dstPitchBytes,
                              uchar4* scratch, size_t scratchPitchBytes,
                              const uchar4* src, size_t srcPitchBytes,
                              const unsigned char* mask, size_t maskPitchBytes,
                              int width, int height, float strength,
                              bool selective, cudaStream_t stream,
                              const int4* replacementAnalysis) {
    const dim3 block(16, 16), grid((width + 15) / 16, (height + 15) / 16);
    Bilateral3x3Kernel<<<grid, block, 0, stream>>>(scratch, scratchPitchBytes, src, srcPitchBytes,
        width, height, replacementAnalysis);
    SmartSharpenKernel<<<grid, block, 0, stream>>>(dst, dstPitchBytes, scratch, scratchPitchBytes,
        mask, maskPitchBytes, width, height, strength, selective ? 1 : 0, replacementAnalysis);
    CheckCuda("smart-sharpen launch failed");
}

void LaunchFocusMetric(const float* luma, size_t floatPitchBytes,
                       int width, int height, float2* stats,
                       cudaStream_t stream) {
    CheckCudaStatus(cudaMemsetAsync(stats, 0, sizeof(float2), stream), "focus metric clear failed");
    const int sampleWidth = (width + 3) / 4;
    const int sampleHeight = (height + 3) / 4;
    const dim3 block(16, 16), grid((sampleWidth + 15) / 16, (sampleHeight + 15) / 16);
    FocusMetricKernel<<<grid, block, 0, stream>>>(luma, floatPitchBytes, width, height, stats);
    CheckCuda("focus metric launch failed");
}

} // namespace okuflow

#endif // _WIN32
