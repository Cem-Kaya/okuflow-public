#pragma once

#include <array>
#include <cstdlib>
#include <string_view>

namespace okuflow {

// Preference is a starting point, not a claim about available hardware.
// Inference and image processing own independent instances and failure state.
enum class ComputeBackend { Nvidia, DirectX, Vulkan, Cpu };
inline constexpr std::array kComputeOrder{
    ComputeBackend::Nvidia, ComputeBackend::DirectX, ComputeBackend::Vulkan, ComputeBackend::Cpu};

inline ComputeBackend PreferredComputeBackend() {
    static const auto preferred = [] {
        const auto* value = std::getenv("OKUFLOW_BACKEND");
        const std::string_view token = value ? value : "";
        if (token == "cpu") return ComputeBackend::Cpu;
        if (token == "vulkan") return ComputeBackend::Vulkan;
        if (token == "directml") return ComputeBackend::DirectX;
        return ComputeBackend::Nvidia;
    }();
    return preferred;
}

} // namespace okuflow
