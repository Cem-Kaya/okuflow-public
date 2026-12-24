#pragma once

#include "compute.hpp"

#include "okuflow/common/processing_settings.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace okuflow::processing {

// Optional measurements the caller carries between frames of one stream,
// independent of `hasHistory`. Assign a new value when the source changes.
struct EffectState {
    bool levelsValid{};      // Smoothed auto-contrast range below, 0..1.
    double low{};
    double high{1.0};
    float focusScore{-1.0f}; // Laplacian variance; negative while unavailable.
    unsigned focusDelay{};   // Frames until the next focus measurement.
};

// Translates the settings into shader passes for one tightly packed BGRA8
// frame. No passes means the image is unchanged (or the input is invalid).
// Zoom, viewport geometry, stabilization and ML enhancement are not included.
//
// `bgra` is the image the first pass receives; whole-image statistics are
// measured from a bounded sample of it. `hasHistory` says that Run will get the
// previous output of this same stream. Without `state`, auto contrast follows
// each frame directly and focus is not measured.
std::vector<Pass> BuildPasses(const ProcessingSettings& settings, unsigned width,
                              unsigned height, std::span<const std::uint8_t> bgra,
                              bool hasHistory, EffectState* state = nullptr);

// CreateCpuCompute(), declared in compute.hpp, runs the same passes on the CPU.

} // namespace okuflow::processing
