#include "compute.hpp"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "effects_hlsl.hpp"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace okuflow::processing {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

constexpr UINT kPixelBytes = 4;
constexpr UINT kGroupSize = 16;
constexpr UINT kParameterSlot = 3;
constexpr UINT kOutputSlot = 2;
constexpr UINT kMaxExtent = D3D11_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION * kGroupSize;
// Structured views address at most 2^27 elements, so byte sizes fit in UINT.
constexpr std::uint64_t kMaxPixels = 1ull << D3D11_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP;
// Buffers up to this size are kept when a smaller image arrives. Larger ones
// are released once they are at least four times too big.
constexpr UINT kRetainedBytes = 64u * 1024u * 1024u;
// Submitting large jobs in pieces keeps each GPU packet clear of the Windows
// hang watchdog. Typical live frames need only one or two submissions.
constexpr std::uint64_t kPixelsPerSubmission = 32ull * 1024ull * 1024ull;
// Repeated losses without one good frame mean this work is probably the cause.
// Stop before Windows gives up on the display driver.
constexpr unsigned kMaxConsecutiveLosses = 3;
// Outlives an executor: the pipeline recreates one after repeated failures.
std::atomic<unsigned> consecutiveLosses{};
constexpr auto kReopenDelay = std::chrono::seconds(1);

void Log(const char* message, HRESULT hr) noexcept {
    char text[192];
    std::snprintf(text, sizeof(text), "OkuFlow DirectCompute: %s (hr=0x%08lX)\n", message,
                  static_cast<unsigned long>(hr));
    OutputDebugStringA(text);
}

// Compiled on first use and shared by every executor and replacement device.
// Empty means the shader does not compile, which no retry can change.
const std::vector<std::uint8_t>& ShaderBytecode() {
    static const std::vector<std::uint8_t> bytecode = [] {
        std::string_view source(kEffectsHlsl, std::size(kEffectsHlsl));
        while (!source.empty() && source.back() == '\0') source.remove_suffix(1);

        ComPtr<ID3DBlob> code;
        ComPtr<ID3DBlob> errors;
        const HRESULT hr = D3DCompile(source.data(), source.size(), "effects.hlsl", nullptr, nullptr,
                                      "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code,
                                      &errors);
        std::vector<std::uint8_t> result;
        if (FAILED(hr)) {
            Log("effects shader compilation failed", hr);
            if (errors) {
                const std::string detail(static_cast<const char*>(errors->GetBufferPointer()),
                                         errors->GetBufferSize());
                OutputDebugStringA(detail.c_str());
            }
            return result;
        }
        const auto* first = static_cast<const std::uint8_t*>(code->GetBufferPointer());
        result.assign(first, first + code->GetBufferSize());
        return result;
    }();
    return bytecode;
}

bool NeedsAllocation(UINT capacity, UINT bytes) {
    return bytes > capacity || (capacity > kRetainedBytes && bytes <= capacity / 4);
}

// GPU-local packed pixels. The allocation may be larger than the image, but
// the views always cover exactly the current image.
struct ImageBuffer {
    ComPtr<ID3D11Buffer> buffer;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    UINT capacity{};
    UINT pixels{};

    HRESULT Prepare(ID3D11Device* device, UINT count, bool writable) {
        const UINT bytes = count * kPixelBytes;
        if (NeedsAllocation(capacity, bytes)) {
            *this = {}; // release first so a resize never holds both sizes
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = bytes;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (writable ? D3D11_BIND_UNORDERED_ACCESS : 0u);
            desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            desc.StructureByteStride = kPixelBytes;
            if (const HRESULT hr = device->CreateBuffer(&desc, nullptr, &buffer); FAILED(hr)) return hr;
            capacity = bytes;
        }
        if (pixels == count) return S_OK;

        pixels = 0;
        srv.Reset();
        uav.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_UNKNOWN;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        srvDesc.Buffer.FirstElement = 0;
        srvDesc.Buffer.NumElements = count;
        if (const HRESULT hr = device->CreateShaderResourceView(buffer.Get(), &srvDesc, &srv); FAILED(hr))
            return hr;
        if (writable) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
            uavDesc.Format = DXGI_FORMAT_UNKNOWN;
            uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            uavDesc.Buffer.FirstElement = 0;
            uavDesc.Buffer.NumElements = count;
            if (const HRESULT hr = device->CreateUnorderedAccessView(buffer.Get(), &uavDesc, &uav); FAILED(hr))
                return hr;
        }
        pixels = count;
        return S_OK;
    }
};

struct StagingBuffer {
    ComPtr<ID3D11Buffer> buffer;
    UINT capacity{};

    HRESULT Prepare(ID3D11Device* device, UINT bytes, D3D11_CPU_ACCESS_FLAG access) {
        if (!NeedsAllocation(capacity, bytes)) return S_OK;
        *this = {};
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = bytes;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = access;
        if (const HRESULT hr = device->CreateBuffer(&desc, nullptr, &buffer); FAILED(hr)) return hr;
        capacity = bytes;
        return S_OK;
    }
};

struct Images {
    ImageBuffer input; // never written by a pass, so it can also serve as history
    ImageBuffer history;
    ImageBuffer targets[2];
    StagingBuffer inputUpload;
    StagingBuffer historyUpload;
    StagingBuffer readback;
};

struct Gpu {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11ComputeShader> shader;
    ComPtr<ID3D11Buffer> parameters;
};

HRESULT OpenAdapter(IDXGIAdapter1* adapter, const std::vector<std::uint8_t>& bytecode, Gpu& result) {
    Gpu gpu;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (const HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1,
                                             D3D11_SDK_VERSION, &gpu.device, nullptr, &gpu.context);
        FAILED(hr))
        return hr;
    if (const HRESULT hr = gpu.device->CreateComputeShader(bytecode.data(), bytecode.size(), nullptr,
                                                           &gpu.shader);
        FAILED(hr))
        return hr;

    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = sizeof(Pass);
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (const HRESULT hr = gpu.device->CreateBuffer(&desc, nullptr, &gpu.parameters); FAILED(hr)) return hr;

    // The device is private, so these bindings hold for its whole life.
    gpu.context->CSSetShader(gpu.shader.Get(), nullptr, 0);
    gpu.context->CSSetConstantBuffers(kParameterSlot, 1, gpu.parameters.GetAddressOf());
    result = std::move(gpu);
    return S_OK;
}

// Opens the fastest physical adapter that works. WARP and the Microsoft Basic
// Render Driver are refused; the caller has its own CPU executor.
bool OpenHardware(Gpu& result) {
    const auto& bytecode = ShaderBytecode();
    if (bytecode.empty()) return false;

    // A new factory each time also sees adapters that changed after a loss.
    ComPtr<IDXGIFactory1> factory;
    if (const HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory)); FAILED(hr)) {
        Log("adapter enumeration failed", hr);
        return false;
    }
    ComPtr<IDXGIFactory6> ranked;
    (void)factory.As(&ranked);

    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT found =
            ranked ? ranked->EnumAdapterByGpuPreference(index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                        IID_PPV_ARGS(&adapter))
                   : factory->EnumAdapters1(index, &adapter);
        if (FAILED(found)) break;

        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) continue;
        const bool basicRender = desc.VendorId == 0x1414 && desc.DeviceId == 0x8c;
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || basicRender) continue;

        const HRESULT hr = OpenAdapter(adapter.Get(), bytecode, result);
        if (SUCCEEDED(hr)) return true;
        Log("a hardware adapter could not be used", hr);
    }
    return false;
}

// Run blocks until the result is in system memory, and creation may compile the
// shader. Both belong on the caller's processing worker, never the UI thread.
// The lock only makes accidental concurrent calls safe.
class DirectXCompute final : public Compute {
public:
    bool Open() { return consecutiveLosses < kMaxConsecutiveLosses && OpenHardware(gpu_); }

    bool Run(unsigned width, unsigned height, std::span<const std::uint8_t> bgra,
             std::span<const std::uint8_t> history, std::span<const Pass> passes,
             std::span<std::uint8_t> output) override {
        if (width == 0 || height == 0 || width > kMaxExtent || height > kMaxExtent) return false;
        const std::uint64_t pixels = std::uint64_t(width) * height;
        if (pixels > kMaxPixels) return false;
        const std::size_t bytes = static_cast<std::size_t>(pixels) * kPixelBytes;
        if (bgra.size() != bytes || output.size() < bytes) return false;
        if (!history.empty() && history.size() != bytes) return false;
        if (passes.empty()) {
            std::memmove(output.data(), bgra.data(), bytes);
            return true;
        }

        try {
            std::lock_guard lock(mutex_);
            if (!EnsureDevice()) return false;
            const HRESULT hr = Execute(width, height, bgra, history, passes, output);
            if (SUCCEEDED(hr)) {
                consecutiveLosses = 0;
                return true;
            }
            HandleFailure(hr);
        } catch (...) {
            Log("unexpected failure", E_FAIL);
        }
        return false;
    }

private:
    bool EnsureDevice() {
        if (gpu_.device) return true;
        if (consecutiveLosses >= kMaxConsecutiveLosses || Clock::now() < reopenAfter_) return false;
        if (OpenHardware(gpu_)) return true;
        reopenAfter_ = Clock::now() + kReopenDelay;
        return false;
    }

    void HandleFailure(HRESULT hr) {
        const HRESULT removed = gpu_.device->GetDeviceRemovedReason();
        Unbind();
        images_ = {}; // also returns memory after a failed large allocation
        if (SUCCEEDED(removed)) {
            Log("processing failed", hr);
            return;
        }
        Log("device lost", removed);
        gpu_ = {};
        ++consecutiveLosses;
    }

    void Unbind() {
        ID3D11UnorderedAccessView* noTarget = nullptr;
        ID3D11ShaderResourceView* noSources[2]{};
        gpu_.context->CSSetUnorderedAccessViews(kOutputSlot, 1, &noTarget, nullptr);
        gpu_.context->CSSetShaderResources(0, 2, noSources);
    }

    HRESULT Upload(ImageBuffer& image, StagingBuffer& staging, std::span<const std::uint8_t> source) {
        const UINT bytes = static_cast<UINT>(source.size());
        if (const HRESULT hr = image.Prepare(gpu_.device.Get(), bytes / kPixelBytes, false); FAILED(hr)) return hr;
        if (const HRESULT hr = staging.Prepare(gpu_.device.Get(), bytes, D3D11_CPU_ACCESS_WRITE); FAILED(hr))
            return hr;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (const HRESULT hr = gpu_.context->Map(staging.buffer.Get(), 0, D3D11_MAP_WRITE, 0, &mapped); FAILED(hr))
            return hr;
        std::memcpy(mapped.pData, source.data(), source.size());
        gpu_.context->Unmap(staging.buffer.Get(), 0);
        const D3D11_BOX range{0, 0, 0, bytes, 1, 1};
        gpu_.context->CopySubresourceRegion(image.buffer.Get(), 0, 0, 0, 0, staging.buffer.Get(), 0, &range);
        return S_OK;
    }

    HRESULT Execute(unsigned width, unsigned height, std::span<const std::uint8_t> bgra,
                    std::span<const std::uint8_t> history, std::span<const Pass> passes,
                    std::span<std::uint8_t> output) {
        ID3D11Device* device = gpu_.device.Get();
        ID3D11DeviceContext* context = gpu_.context.Get();
        const UINT bytes = static_cast<UINT>(bgra.size());
        const UINT pixels = bytes / kPixelBytes;

        // Allocate everything before submitting any work.
        const std::size_t targetCount = std::min<std::size_t>(passes.size(), std::size(images_.targets));
        for (std::size_t index = 0; index < targetCount; ++index)
            if (const HRESULT hr = images_.targets[index].Prepare(device, pixels, true); FAILED(hr)) return hr;
        if (const HRESULT hr = images_.readback.Prepare(device, bytes, D3D11_CPU_ACCESS_READ); FAILED(hr)) return hr;

        if (const HRESULT hr = Upload(images_.input, images_.inputUpload, bgra); FAILED(hr)) return hr;
        ID3D11ShaderResourceView* historyView = images_.input.srv.Get();
        if (!history.empty() && history.data() != bgra.data()) {
            if (const HRESULT hr = Upload(images_.history, images_.historyUpload, history); FAILED(hr)) return hr;
            historyView = images_.history.srv.Get();
        }

        const UINT groupsX = (width + kGroupSize - 1) / kGroupSize;
        const UINT groupsY = (height + kGroupSize - 1) / kGroupSize;
        const ImageBuffer* source = &images_.input;
        std::uint64_t unsubmitted = 0;
        for (std::size_t index = 0; index < passes.size(); ++index) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (const HRESULT hr = context->Map(gpu_.parameters.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
                FAILED(hr))
                return hr;
            std::memcpy(mapped.pData, passes[index].words.data(), sizeof(Pass));
            context->Unmap(gpu_.parameters.Get(), 0);

            // The previous target becomes the source. D3D11 silently drops a
            // source view whose buffer is still bound for writing, so the
            // target slot is cleared first.
            const ImageBuffer& target = images_.targets[index % 2];
            ID3D11UnorderedAccessView* noTarget = nullptr;
            context->CSSetUnorderedAccessViews(kOutputSlot, 1, &noTarget, nullptr);
            ID3D11ShaderResourceView* sources[]{source->srv.Get(), historyView};
            context->CSSetShaderResources(0, 2, sources);
            context->CSSetUnorderedAccessViews(kOutputSlot, 1, target.uav.GetAddressOf(), nullptr);
            context->Dispatch(groupsX, groupsY, 1);
            source = &target;

            unsubmitted += pixels;
            if (unsubmitted >= kPixelsPerSubmission) {
                context->Flush();
                unsubmitted = 0;
            }
        }
        Unbind();

        const D3D11_BOX range{0, 0, 0, bytes, 1, 1};
        context->CopySubresourceRegion(images_.readback.buffer.Get(), 0, 0, 0, 0, source->buffer.Get(), 0, &range);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (const HRESULT hr = context->Map(images_.readback.buffer.Get(), 0, D3D11_MAP_READ, 0, &mapped); FAILED(hr))
            return hr;
        // Dispatch and copy report nothing, so confirm the device survived them
        // before touching the caller's buffer.
        const HRESULT removed = device->GetDeviceRemovedReason();
        if (SUCCEEDED(removed)) std::memcpy(output.data(), mapped.pData, bytes);
        context->Unmap(images_.readback.buffer.Get(), 0);
        return removed;
    }

    std::mutex mutex_;
    Gpu gpu_;
    Images images_;
    Clock::time_point reopenAfter_{};
};

} // namespace

std::unique_ptr<Compute> CreateDirectXCompute() {
    try {
        auto compute = std::make_unique<DirectXCompute>();
        if (compute->Open()) return compute;
    } catch (...) {
        Log("initialization failed", E_FAIL);
    }
    return nullptr;
}

} // namespace okuflow::processing

#else

namespace okuflow::processing {

std::unique_ptr<Compute> CreateDirectXCompute() { return nullptr; }

} // namespace okuflow::processing

#endif
