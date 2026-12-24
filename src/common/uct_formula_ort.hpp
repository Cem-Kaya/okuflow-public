#pragma once

#include "okuflow/common/compute_backend.hpp"
#include "okuflow/common/uct_formula.hpp"

#include <QString>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

struct OrtApi;
struct OrtEnv;
struct OrtSessionOptions;

namespace okuflow::uct {

// Process-lifetime handles to the one pinned ONNX Runtime. Never released.
struct OrtRuntime {
    const OrtApi* api{};
    OrtEnv* environment{};
};
struct DirectMlAdapter {
    std::string name;
    std::uint64_t luid{}; // (HighPart << 32) | LowPart
};

// Implemented by uct_directml.cpp, which owns the pinned runtime and DXGI.
// Worker-only. Each one throws std::runtime_error with a readable reason.
// The CPU path passes directMl=false and must not load any graphics library.
OrtRuntime LoadOrtRuntime(const QString& directory, bool directMl);
// Hardware adapters in the same order OCR tries them. May be empty.
std::vector<DirectMlAdapter> DirectMlAdapters();
// Appends only the DirectML provider; the caller sets every other option.
void AppendDirectMlProvider(OrtSessionOptions* options, std::uint64_t adapterLuid);

namespace formula {
// Blocking worker-only preparation from the exact pinned partitions, in FP32.
// Tries DirectML on each adapter, then the CPU. An attempt counts only after
// both graphs load and a bounded probe completes. DirectML sessions refuse any
// graph that would place a node on the CPU provider.
//
// first: OKUFLOW_BACKEND's starting point. Vulkan and Cpu skip DirectML; there
// is no Vulkan formula engine, so Vulkan resolves to the CPU and says so.
// allowCpuDecoder: also try the encoder on DirectML with the whole decoder on
// the CPU, before the CPU alone. The returned detail names that placement.
//
// A DirectML failure after preparation retires it for the engine's lifetime.
// The same request then continues on the CPU, within its original deadline.
Prepared PreparePortable(Model model, const QString& sourceRoot, const QString& runtimeDirectory,
                         ComputeBackend first, const std::atomic<bool>& cancelled,
                         std::chrono::steady_clock::time_point deadline,
                         bool allowCpuDecoder = true);
} // namespace formula
} // namespace okuflow::uct
