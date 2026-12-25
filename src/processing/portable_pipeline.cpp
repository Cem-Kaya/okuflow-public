#include "okuflow/common/portable_pipeline.hpp"
#include "compute.hpp"
#include "effects.hpp"
#include "geometry.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

namespace okuflow::processing {

std::uint64_t AppearanceSignature(const ProcessingSettings& s) {
    std::uint64_t signature = 14695981039346656037ull;
    const auto mix = [&](auto value) {
        using T = decltype(value);
        const auto bits = [&]() -> std::uint64_t {
            if constexpr (std::is_floating_point_v<T>) return std::bit_cast<std::uint32_t>(value);
            else return static_cast<std::uint64_t>(value);
        }();
        signature = (signature ^ bits) * 1099511628211ull;
    };
    // Explicit members, never struct padding, pointers, frame-clock diagnostics
    // or view-only geometry. Every actual effect setting participates.
    mix(s.enableBlackWhite); mix(s.blackWhiteThreshold);
    mix(s.enableBlur); mix(s.blurRadius); mix(s.blurSigma);
    mix(s.enableSpatialSharpen); mix(s.spatialUpscaler); mix(s.spatialSharpness); mix(s.stagingFormat);
    mix(s.enableTemporalSmoothing); mix(s.temporalSmoothingAlpha);
    mix(s.enableStabilization); mix(s.enableBumpHold);
    mix(s.displayColorTransform); mix(s.displayColorLutGeneration);
    mix(s.textForegroundBgra); mix(s.textBackgroundBgra); mix(s.contrast); mix(s.brightness);
    mix(s.enableKeystone); mix(s.enableAutoContrast); mix(s.autoContrastStrength);
    mix(s.enableAutoTextClarity); mix(s.enableBackgroundFlatten); mix(s.backgroundFlattenStrength);
    mix(s.enableAdaptiveBinarization); mix(s.sauvolaStrength); mix(s.binarizationSoftness);
    mix(s.textPolarityMode); mix(s.strokeWeight); mix(s.enableSmartSharpen); mix(s.smartSharpenStrength);
    mix(s.enableClahe); mix(s.claheClipLimit); mix(s.enableTwoColorText);
    mix(s.enableTextHysteresis); mix(s.textHysteresisStrength); mix(s.enableSelectiveSharpen);
    mix(s.enableFocusDetection); mix(s.focusThreshold); mix(s.enableGlareSuppression); mix(s.glareSuppressionStrength);
    mix(s.enableMlSuperRes); mix(s.mlSuperResStrength); mix(s.mlSuperResUltra1440p);
    return signature;
}

namespace {
struct Job {
    PortablePipeline::Key key;
    ProcessingSettings settings;
    std::array<std::uint32_t, 256> lut{};
    std::vector<std::uint8_t> pixels;
    PortablePipeline::Completion completion;
    std::uint64_t generation{};
    bool hasLut{};
};
struct Finished {
    PortablePipeline::Result result;
    PortablePipeline::Completion completion;
};

class Processor {
public:
    void Run(Job& job, PortablePipeline::Result& result) {
        const auto& key = job.key;
        auto& s = job.settings;
        s.displayColorLut = job.hasLut ? job.lut.data() : nullptr;
        if (!key.width || !key.height || key.width > 32768 || key.height > 32768 ||
            job.pixels.size() != std::size_t(key.width) * key.height * 4) return;
        if (generation_ != job.generation || key.epoch != last_.epoch ||
            key.width != last_.width || key.height != last_.height || key.rotation != last_.rotation ||
            key.sequence <= last_.sequence) {
            geometry_.Reset();
            effects_ = {};
            history_.clear();
        } else if (key.appearance != last_.appearance) {
            // Never blend two display recipes. Geometry tracks the source independently.
            history_.clear();
        }
        generation_ = job.generation;
        last_ = key;
        if (!geometry_.Apply(key.width, key.height, job.pixels, s, result.analysis))
            result.analysis = std::move(job.pixels);
        result.held = geometry_.Held();
        const auto text = s.TextClarityStages();
        const bool remember = s.enableTemporalSmoothing || (text.adaptive && text.hysteresis);
        result.composite = result.held || (remember && !history_.empty());
        const auto passes = BuildPasses(s, key.width, key.height, result.analysis, !history_.empty(), &effects_);
        result.focusScore = effects_.focusScore;
        if (passes.empty()) {
            result.pixels = std::move(result.analysis);
            result.success = true;
        } else {
            result.pixels.resize(result.analysis.size());
            const auto now = std::chrono::steady_clock::now();
            for (const auto backend : kComputeOrder) {
                if (backend < preferred_ || backend == ComputeBackend::Nvidia) continue;
                auto& slot = slots_[static_cast<std::size_t>(backend)];
                if (now < slot.retry) continue;
                try {
                    if (!slot.executor) {
                        switch (backend) {
                        case ComputeBackend::DirectX: slot.executor = CreateDirectXCompute(); break;
                        case ComputeBackend::Vulkan: slot.executor = CreateVulkanCompute(); break;
                        case ComputeBackend::Cpu: slot.executor = CreateCpuCompute(); break;
                        default: break;
                        }
                    }
                    if (slot.executor && slot.executor->Run(key.width, key.height, result.analysis,
                                                             history_, passes, result.pixels)) {
                        slot.failures = 0;
                        result.backend = backend;
                        result.success = true;
                        // Do not retain a second device after the preferred one recovers.
                        for (const auto lower : kComputeOrder)
                            if (lower > backend) slots_[static_cast<std::size_t>(lower)].executor.reset();
                        break;
                    }
                } catch (...) {
                    slot.executor.reset();
                }
                // A missing adapter should not be probed every frame. A live
                // executor gets one retry after loss before we recreate it.
                if (backend != ComputeBackend::Cpu) {
                    slot.failures = std::min(slot.failures + 1u, 5u);
                    if (slot.failures > 1) slot.executor.reset();
                    const auto seconds = slot.executor ? 2u : (5u << slot.failures);
                    slot.retry = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
                }
            }
        }
        if (remember && result.success) history_ = result.pixels;
        else history_.clear();
    }
private:
    Geometry geometry_;
    EffectState effects_;
    std::vector<std::uint8_t> history_;
    PortablePipeline::Key last_{};
    std::uint64_t generation_{};
    struct Slot {
        std::unique_ptr<Compute> executor;
        std::chrono::steady_clock::time_point retry{};
        unsigned failures{};
    };
    const ComputeBackend preferred_{PreferredComputeBackend()};
    std::array<Slot, kComputeOrder.size()> slots_;
};
} // namespace

struct PortablePipeline::State {
    static constexpr auto kIdleRelease = std::chrono::seconds(10);
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::optional<Job> pending;
    std::optional<Finished> ready;
    std::uint64_t generation{1};
    bool stop{}, running{};

    void Work() {
        std::optional<Processor> processor;
        for (;;) {
            std::unique_lock lock(mutex);
            const auto due = [&] { return stop || pending; };
            // Reset fences results by generation, and Processor drops its
            // source history on a new generation. Keep the device and its
            // retry backoff across sources; cancelling one frame must not
            // make the following frame start cold. Release them only after
            // the pipeline stays unused.
            if (!processor) wake.wait(lock, due);
            else if (!wake.wait_for(lock, kIdleRelease, due)) {
                lock.unlock();
                processor.reset();
                continue;
            }
            if (stop) return;
            auto job = std::move(*pending);
            pending.reset();
            running = true;
            lock.unlock();
            Finished frame{{}, std::move(job.completion)};
            frame.result.key = job.key;
            try {
                if (!processor) processor.emplace();
                processor->Run(job, frame.result);
            }
            catch (...) { frame.result.success = false; }
            if (!frame.result.success)
                frame.result.pixels = frame.result.analysis.empty()
                    ? std::move(job.pixels) : std::move(frame.result.analysis);
            lock.lock();
            running = false;
            if (stop) return;
            if (generation == job.generation) ready = std::move(frame);
        }
    }
};

PortablePipeline::~PortablePipeline() {
    if (!state_) return;
    std::lock_guard lock(state_->mutex);
    state_->stop = true;
    state_->pending.reset();
    state_->ready.reset();
    state_->wake.notify_one();
}
void PortablePipeline::Reset() {
    if (!state_) return;
    std::lock_guard lock(state_->mutex);
    ++state_->generation;
    state_->pending.reset();
    state_->ready.reset();
}
void PortablePipeline::Submit(Key key, ProcessingSettings settings,
                              std::vector<std::uint8_t> pixels, Completion completion) {
    if (!state_) {
        auto state = std::make_shared<State>();
        std::thread([state] { state->Work(); }).detach();
        state_ = std::move(state);
    }
    Job job{key, settings, {}, std::move(pixels), std::move(completion)};
    job.hasLut = settings.displayColorLut != nullptr;
    if (job.hasLut)
        std::copy_n(settings.displayColorLut, job.lut.size(), job.lut.begin());
    job.settings.displayColorLut = nullptr;
    std::lock_guard lock(state_->mutex);
    job.generation = state_->generation;
    state_->pending = std::move(job);
    state_->wake.notify_one();
}
void PortablePipeline::Drain() {
    if (!state_) return;
    std::unique_lock lock(state_->mutex);
    auto ready = std::exchange(state_->ready, std::nullopt);
    lock.unlock();
    if (ready && ready->completion) ready->completion(std::move(ready->result));
}
bool PortablePipeline::Busy() const {
    if (!state_) return false;
    std::lock_guard lock(state_->mutex);
    return state_->running || state_->pending || state_->ready;
}

} // namespace okuflow::processing
