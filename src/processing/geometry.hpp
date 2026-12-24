#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace okuflow {
struct ProcessingSettings;
}

namespace okuflow::processing {

// Host fallback for the CUDA geometry stages, in the same order: fixed-reference
// stabilization, Extra Stable (bump hold), then keystone. Confine one instance
// to one worker and submit each camera frame once, because history advances
// with every call.
class Geometry {
public:
    Geometry();
    ~Geometry();

    // Forgets the reference, held picture and keystone corners. Buffers are
    // kept for reuse. Changed dimensions and toggled stages reset themselves.
    void Reset();

    // bgra is tightly packed, width * height * 4 bytes, and must not alias
    // output. Returns true when output holds the corrected, tightly packed
    // opaque picture. On false the caller shows bgra; output is unspecified.
    bool Apply(unsigned width, unsigned height, std::span<const std::uint8_t> bgra,
               const ProcessingSettings& settings, std::vector<std::uint8_t>& output);

    // True while the last result contained retained pixels, including the
    // short blend back to the live picture.
    bool Held() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace okuflow::processing
