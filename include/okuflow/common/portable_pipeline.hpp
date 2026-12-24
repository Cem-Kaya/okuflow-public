#pragma once

#include "okuflow/common/compute_backend.hpp"
#include "okuflow/common/processing_settings.hpp"
#include <array>
#include <functional>
#include <memory>
#include <vector>

namespace okuflow::processing {

std::uint64_t AppearanceSignature(const ProcessingSettings& settings);

// Source changes and recipe edits fence queued and in-flight work.
// The owner polls completions on its presentation clock. No vendor call runs
// under the mailbox lock or on the thread that submits/receives frames.
class PortablePipeline {
public:
    struct Key {
        std::uint64_t epoch{}, sequence{}, appearance{};
        unsigned width{}, height{};
        int rotation{};
        bool operator==(const Key&) const = default;
    };
    struct Result {
        Key key;
        std::vector<std::uint8_t> pixels;
        std::vector<std::uint8_t> analysis;
        ComputeBackend backend{ComputeBackend::Cpu};
        float focusScore{-1.0f};
        bool held{}, composite{}, success{};
    };
    using Completion = std::function<void(Result&&)>;

    PortablePipeline() = default;
    PortablePipeline(const PortablePipeline&) = delete;
    PortablePipeline& operator=(const PortablePipeline&) = delete;
    ~PortablePipeline();
    void Submit(Key key, ProcessingSettings settings, std::vector<std::uint8_t> pixels,
                Completion completion);
    void Reset();
    void Drain();
    bool Busy() const;
private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace okuflow::processing
