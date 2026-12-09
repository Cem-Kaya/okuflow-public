#pragma once
#ifdef _WIN32

#include "okuflow/cuda/cuda_kernels.hpp"

#include <cuda_runtime.h>
#include <cuda_runtime_api.h>
#include <math_constants.h>
#if __has_include(<cuda_surface_types.h>)
#include <cuda_surface_types.h>
#elif __has_include(<surface_types.h>)
#include <surface_types.h>
#else
#error "cuda surface type header not found"
#endif
#if __has_include(<surface_functions.h>)
#include <surface_functions.h>
#endif
#include <math.h>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>
#include <cmath>

namespace okuflow {

namespace {

__device__ unsigned char FloatToByte(float value) {
    const float clamped = fminf(fmaxf(value, 0.0f), 1.0f);
    return static_cast<unsigned char>(clamped * 255.0f);
}

__device__ float3 ReadPixelLinear(const uchar4* src, size_t pitchBytes, int x, int y, int width, int height) {
    const int clampedX = max(0, min(width - 1, x));
    const int clampedY = max(0, min(height - 1, y));
    const auto* row = reinterpret_cast<const uchar4*>(reinterpret_cast<const uint8_t*>(src) + pitchBytes * clampedY);
    const uchar4 value = row[clampedX];
    return make_float3(value.x, value.y, value.z);
}

__device__ float3 BilinearSample(const uchar4* src, size_t pitchBytes,
                                 float sampleX, float sampleY,
                                 int width, int height) {
    const float fx = floorf(sampleX);
    const float fy = floorf(sampleY);
    const int x0 = static_cast<int>(fx);
    const int y0 = static_cast<int>(fy);
    const int x1 = x0 + 1;
    const int y1 = y0 + 1;
    const float tx = sampleX - fx;
    const float ty = sampleY - fy;
    const float3 c00 = ReadPixelLinear(src, pitchBytes, x0, y0, width, height);
    const float3 c10 = ReadPixelLinear(src, pitchBytes, x1, y0, width, height);
    const float3 c01 = ReadPixelLinear(src, pitchBytes, x0, y1, width, height);
    const float3 c11 = ReadPixelLinear(src, pitchBytes, x1, y1, width, height);

    const float3 c0 = make_float3(c00.x + tx * (c10.x - c00.x),
                                  c00.y + tx * (c10.y - c00.y),
                                  c00.z + tx * (c10.z - c00.z));
    const float3 c1 = make_float3(c01.x + tx * (c11.x - c01.x),
                                  c01.y + tx * (c11.y - c01.y),
                                  c01.z + tx * (c11.z - c01.z));

    return make_float3(c0.x + ty * (c1.x - c0.x),
                       c0.y + ty * (c1.y - c0.y),
                       c0.z + ty * (c1.z - c0.z));
}

__device__ float3 BoxBlur3x3(const uchar4* src, size_t pitchBytes,
                             int x, int y, int width, int height) {
    float3 accum = make_float3(0.0f, 0.0f, 0.0f);
    for (int j = -1; j <= 1; ++j) {
        for (int i = -1; i <= 1; ++i) {
            const float3 c = ReadPixelLinear(src, pitchBytes, x + i, y + j, width, height);
            accum.x += c.x;
            accum.y += c.y;
            accum.z += c.z;
        }
    }
    const float inv = 1.0f / 9.0f;
    accum.x *= inv;
    accum.y *= inv;
    accum.z *= inv;
    return accum;
}

__device__ unsigned char ToGrayscaleChannel(const uchar4& pixel) {
    const float r = static_cast<float>(pixel.z) / 255.0f;
    const float g = static_cast<float>(pixel.y) / 255.0f;
    const float b = static_cast<float>(pixel.x) / 255.0f;
    const float luminance = 0.299f * r + 0.587f * g + 0.114f * b;
    return FloatToByte(luminance);
}

__device__ inline const uchar4* RowAt(const uchar4* base, size_t pitchBytes, int y) {
    return reinterpret_cast<const uchar4*>(reinterpret_cast<const char*>(base) + static_cast<size_t>(y) * pitchBytes);
}

__device__ inline uchar4* RowAt(uchar4* base, size_t pitchBytes, int y) {
    return reinterpret_cast<uchar4*>(reinterpret_cast<char*>(base) + static_cast<size_t>(y) * pitchBytes);
}

__device__ inline float4* RowAt(float4* base, size_t pitchBytes, int y) {
    return reinterpret_cast<float4*>(reinterpret_cast<char*>(base) + static_cast<size_t>(y) * pitchBytes);
}

__device__ uchar4 UnpackBgra(std::uint32_t packed) {
    return make_uchar4(static_cast<unsigned char>(packed & 0xffu),
                       static_cast<unsigned char>((packed >> 8) & 0xffu),
                       static_cast<unsigned char>((packed >> 16) & 0xffu),
                       static_cast<unsigned char>((packed >> 24) & 0xffu));
}

inline void CheckCuda(const char* message) {
    cudaError_t status = cudaGetLastError();
    if (status != cudaSuccess) {
        throw std::runtime_error(std::string(message) + ": " + cudaGetErrorString(status));
    }
}

inline void CheckCudaStatus(cudaError_t status, const char* message) {
    if (status != cudaSuccess) {
        throw std::runtime_error(std::string(message) + ": " + cudaGetErrorString(status));
    }
}

} // namespace

} // namespace okuflow

#endif // _WIN32
