#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace okuflow::processing {

// One packed BGRA image in and out per pass. The kernel implementation owns
// the parameter layout. Executors only move it and dispatch the shared shader.
struct Pass {
    std::array<std::uint32_t, 384> words{};
};
static_assert(sizeof(Pass) == 1536);

class Compute {
public:
    virtual ~Compute() = default;
    virtual bool Run(unsigned width, unsigned height, std::span<const std::uint8_t> bgra,
                     std::span<const std::uint8_t> history, std::span<const Pass> passes,
                     std::span<std::uint8_t> output) = 0;
};

std::unique_ptr<Compute> CreateDirectXCompute();
std::unique_ptr<Compute> CreateVulkanCompute();
std::unique_ptr<Compute> CreateCpuCompute();

} // namespace okuflow::processing
