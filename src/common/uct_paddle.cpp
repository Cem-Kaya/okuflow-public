#include "okuflow/common/uct_paddle.hpp"
#include "uct_runtime_precision.hpp"
#include "uct_paddle_merge.hpp"
#include "uct_portable.hpp"

#include <QLineF>
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace okuflow::uct
{
namespace
{
class PaddleImageRecognizer final : public Recognizer
{
  public:
    PaddleImageRecognizer(ComputeBackend backend, QString root,ModelTier detector,ModelTier recognizer)
        : backend_(backend),root_(std::move(root)),detectorTier_(detector),recognizerTier_(recognizer)
    {
    }
    BackendStatus Initialize() override
    {
        status_.name = backend_ == ComputeBackend::DirectX ? "PaddleOCR / DirectML" :
                       backend_ == ComputeBackend::Vulkan ? "PaddleOCR / Vulkan" :
                       "PaddleOCR / ONNX CPU";
        status_.languageTag = "multilingual";
        status_.state = BackendState::kUnavailable;
        if (backend_ == ComputeBackend::Vulkan &&
            (detectorTier_ != ModelTier::Medium || recognizerTier_ != ModelTier::Medium)) {
            status_.detail = "Vulkan requires the medium detector and recognizer.";
            return status_;
        }
        PaddleGraphs graphs;
        assets_ = LoadPaddleAssets(root_,detectorTier_,recognizerTier_,
            backend_ == ComputeBackend::Vulkan ? nullptr : &graphs);
        if (!assets_.IsValid())
        {
            status_.detail = assets_.error;
            return status_;
        }
        try
        {
            auto open = [&](bool detector) {
                const auto& model = detector ? graphs.detector : graphs.recognizer;
                if (backend_ == ComputeBackend::DirectX)
                    return OpenDirectMlSession(root_, model, detector);
                if (backend_ == ComputeBackend::Vulkan)
                    return OpenVulkanSession(root_, detector);
                return OpenPaddleCpuSession(QDir(root_).filePath("directml/onnxruntime.dll"), model);
            };
            auto detection = open(true);
            auto recognition = open(false);
            // A blank setup probe can never exercise the recognition graph.
            // Compile and check its real fixed input before reporting readiness.
            {
                const std::vector<float> pixels(3 * 48 * 1024);
                const std::array<std::int64_t, 4> shape{1, 3, 48, 1024};
                const auto logits = recognition->Run(pixels, shape);
                if (logits.shape.size() != 3 || logits.shape[0] != 1 || logits.shape[1] <= 0 ||
                    logits.shape[2] != assets_.dictionary.size())
                    throw std::runtime_error("PaddleOCR recognition graph is incompatible.");
            }
            detector_ = std::move(detection);
            recognizer_ = std::move(recognition);
            status_.usesGpu = backend_ != ComputeBackend::Cpu;
            status_.state = BackendState::kReady;
            status_.detailFocus = true;
            status_.detail = "PP-OCRv6 "+ModelTierToken(detectorTier_)+" detector / "+ModelTierToken(recognizerTier_)+" recognizer.";
        }
        catch (const std::exception &e)
        {
            status_.detail = QString::fromUtf8(e.what());
        }
        return status_;
    }
    BackendStatus Status() const override
    {
        return status_;
    }
    void SetDetailFocus(const std::optional<DetailFocus> &focus) override
    {
        detail_ = focus;
    }
    void SetCurvedRibbonInput(bool allowed) override {
        curvedRibbon_ = PaddleRibbonEnabled(allowed, qEnvironmentVariable("OKUFLOW_UCT_CURVED_RIBBON"));
    }
    RecognitionOutput Recognize(const QImage &image, const std::atomic<bool> &cancelled) override
    {
        RecognitionOutput result;
        try
        {
            if (cancelled.load())
            {
                result.cancelled = true;
                return result;
            }
            if (!detector_ || !recognizer_ || image.isNull())
                throw std::runtime_error("PaddleOCR is not ready.");
            const auto regions = PaddleRecognitionRegions(image.size(), detail_);
            if (detail_ && regions.isEmpty()) {
                // An unusable view region is a dropped request, not a model fault.
                result.inputFault = true;
                result.error = QStringLiteral("Visible-detail region is outside the image.");
                return result;
            }
            const double magnification = detail_ ? PaddleDetailMagnification(*detail_) : 1.0;
            if (detail_) result.detailRegionPx = regions.first();
            detail::PaddleMergeAccumulator accumulator(result.lines);
            for (const QRect& region : regions) {
            if (cancelled.load()) { result.cancelled=true; result.lines.clear(); return result; }
            const QImage crop = region.size()==image.size() ? image : image.copy(region);
            const QSize size = PaddleDetectionSize(crop.size(), magnification, detail_ ? detail_->detectorLongEdge : 960);
            if (size.isEmpty()) {
                result.inputFault = true;
                result.lines.clear();
                result.error = QStringLiteral("Invalid detector image size.");
                return result;
            }
            const auto pixels = PaddleNormalize(crop, size, true);
            const std::array<std::int64_t, 4> shape{1, 3, size.height(), size.width()};
            const auto map = detector_->Run(pixels, shape);
            if (map.shape.size() != 4 || map.shape[0] != 1 || map.shape[1] != 1 ||
                map.shape[2] <= 0 || map.shape[3] <= 0)
                throw std::runtime_error("Unexpected detector output dimensions.");
            const auto quads =
                PaddleDetect(map.data, static_cast<int>(map.shape[3]),
                             static_cast<int>(map.shape[2]), crop.size(), cancelled, curvedRibbon_);
            for (const auto &detected : quads)
            for (const auto &quad : PaddleRecognitionWindows(detected))
            {
                if (cancelled.load())
                {
                    result.cancelled = true;
                    result.lines.clear();
                    return result;
                }
                const double w = PaddleRecognitionWidth(quad);
                const double h = PaddleRecognitionHeight(quad);
                if (w < 2 || h < 2)
                    continue;
                constexpr int width = 1024;
                const int validWidth =
                    std::clamp(static_cast<int>(std::ceil(48 * w / h)), 1, width);
                const auto normalized = PaddleRectify(crop, quad, width, validWidth);
                const std::array<std::int64_t, 4> recShape{1, 3, 48, width};
                const auto logits = recognizer_->Run(normalized, recShape);
                if (logits.shape.size() != 3 || logits.shape[0] != 1 || logits.shape[1] <= 0 ||
                    logits.shape[2] != assets_.dictionary.size())
                    throw std::runtime_error("PaddleOCR dictionary/output dimension mismatch.");
                const int steps = static_cast<int>(logits.shape[1]),
                          classes = static_cast<int>(logits.shape[2]);
                const int validSteps = std::min(
                    steps,
                    static_cast<int>(std::ceil(steps * validWidth / static_cast<double>(width))));
                auto line = PaddleDecode(
                    std::span(logits.data).first(static_cast<std::size_t>(validSteps) * classes),
                    validSteps, classes, quad, assets_.dictionary);
                accumulator.Append(std::move(line),region,image.size());
            }
            }
            result.ok = !cancelled.load();
            result.cancelled = cancelled.load();
        }
        catch (const std::exception &e)
        {
            result.error = QString::fromUtf8(e.what());
        }
        return result;
    }

  private:
    ComputeBackend backend_;
    QString root_;
    ModelTier detectorTier_,recognizerTier_;
    PaddleAssets assets_;
    BackendStatus status_;
    std::unique_ptr<PaddleInferenceSession> detector_, recognizer_;
    std::optional<DetailFocus> detail_;
    bool curvedRibbon_{};
};

class AutomaticRecognizer final : public Recognizer
{
  public:
    explicit AutomaticRecognizer(std::vector<std::unique_ptr<Recognizer>> candidates = {},ModelSettings models = {},
                                 std::optional<std::size_t> preparationBridge = {})
        : candidates_(std::move(candidates)),models_(models),preparationBridge_(preparationBridge)
    {
    }
    BackendStatus Initialize() override
    {
        if (initialized_)
            return status_;
        initialized_ = true;
        if (candidates_.empty())
        {
            for (auto& candidate : PaddleCandidates(models_))
                candidates_.push_back(std::move(candidate.recognizer));
            preparationBridge_ = candidates_.size();
            candidates_.push_back(CreateWindowsRecognizer());
        }
        states_.resize(candidates_.size(), CandidateState::kUninitialized);
        Advance();
        return status_;
    }
    BackendStatus Status() const override
    {
        return status_;
    }
    void SetDetailFocus(const std::optional<DetailFocus> &focus) override
    {
        supplemental_ = focus && focus->supplemental;
        // Every candidate sees the same request; only one runs this job.
        for (auto &candidate : candidates_)
            if (candidate) candidate->SetDetailFocus(focus);
    }
    void SetCurvedRibbonInput(bool allowed) override {
        for (auto& candidate : candidates_) if (candidate) candidate->SetCurvedRibbonInput(allowed);
    }
    bool WantsDeviceInput() const override
    {
        if (preparing_ && !candidates_[*preparing_]->Preparing() &&
            candidates_[*preparing_]->Status().state == BackendState::kReady)
            return candidates_[*preparing_]->WantsDeviceInput();
        if (preparing_ && HasPreparationBridge())
            return candidates_[*preparationBridge_]->WantsDeviceInput();
        return active_ < candidates_.size() && candidates_[active_] &&
               candidates_[active_]->WantsDeviceInput();
    }
    RecognitionOutput RecognizeDevice(const DeviceImage &image,
                                      const std::atomic<bool> &cancelled) override
    {
        QImage pixels;
        bool copied = false;
        return Run(
            [&](Recognizer &backend) {
                if (backend.WantsDeviceInput())
                    return backend.RecognizeDevice(image, cancelled);
                RecognitionOutput output;
                if (!copied)
                {
                    copied = true;
                    try
                    {
                        pixels = image.Readback(cancelled, output.error);
                    }
                    catch (const std::exception &error)
                    {
                        output.error = QString::fromUtf8(error.what());
                    }
                }
                if (pixels.isNull())
                {
                    output.inputFault = true;
                    output.cancelled = cancelled.load();
                    return output;
                }
                return backend.Recognize(pixels, cancelled);
            },
            cancelled);
    }
    RecognitionOutput Recognize(const QImage &image, const std::atomic<bool> &cancelled) override
    {
        return Run([&](Recognizer &backend) { return backend.Recognize(image, cancelled); },
                   cancelled);
    }

  private:
    RecognitionOutput Run(const std::function<RecognitionOutput(Recognizer &)> &operation,
                          const std::atomic<bool> &cancelled)
    {
        RecognitionOutput output;
        if (cancelled.load())
        {
            output.cancelled = true;
            return output;
        }
        if (supplemental_) {
            // No promotion, preparation bridge or failover for optional work.
            // A full read owns those policies on a later current input.
            if (preparing_ || active_ >= candidates_.size() ||
                !candidates_[active_] || candidates_[active_]->Preparing()) {
                output.backendPreparing = true;
                return output;
            }
            try { return operation(*candidates_[active_]); }
            catch (const std::exception& error) {
                output.error = QString::fromUtf8(error.what());
                return output;
            }
        }
        if (preparing_ && !candidates_[*preparing_]->Preparing())
        {
            const auto preferred = *preparing_;
            preparing_.reset();
            const auto preferredStatus = candidates_[preferred]->Status();
            if (preferredStatus.state == BackendState::kReady)
                active_ = preferred;
            else
            {
                states_[preferred] = CandidateState::kRetired;
                reasons_ += preferredStatus.name + ": " + preferredStatus.detail + "; ";
                // The deferred CPU fallback may not have initialized yet.
                Advance();
            }
        }
        if (preparing_ && HasPreparationBridge())
            return RunPreparationBridge(operation, cancelled);
        while (active_ < candidates_.size())
        {
            if (cancelled.load())
            {
                output.cancelled = true;
                return output;
            }
            if (candidates_[active_]->Preparing())
            {
                preparing_ = active_;
                ++active_;
                if (HasPreparationBridge())
                    return RunPreparationBridge(operation, cancelled);
                Advance();
                continue;
            }
            output = {};
            try
            {
                output = operation(*candidates_[active_]);
            }
            catch (const std::exception &error)
            {
                output.error = QString::fromUtf8(error.what());
            }
            if (output.backendPreparing)
            {
                preparing_ = active_;
                ++active_;
                if (HasPreparationBridge())
                    return RunPreparationBridge(operation, cancelled);
                Advance();
                continue;
            }
            if (output.ok || output.cancelled || output.inputFault || cancelled.load())
            {
                const auto current = candidates_[active_]->Status();
                if (current.state == BackendState::kReady)
                {
                    status_ = current;
                    status_.detail = reasons_ + status_.detail;
                }
                return output;
            }
            reasons_ += candidates_[active_]->Status().name + ": " + output.error + "; ";
            states_[active_] = CandidateState::kRetired;
            ++active_;
            Advance();
        }
        output.error = status_.detail;
        output.backendPreparing = preparing_.has_value();
        return output;
    }
    bool HasPreparationBridge() const
    {
        return preparationBridge_ && *preparationBridge_ < candidates_.size() &&
               candidates_[*preparationBridge_] &&
               (!preparing_ || *preparationBridge_ != *preparing_);
    }
    RecognitionOutput RunPreparationBridge(
        const std::function<RecognitionOutput(Recognizer &)> &operation,
        const std::atomic<bool> &cancelled)
    {
        RecognitionOutput output;
        if (cancelled.load())
        {
            output.cancelled = true;
            return output;
        }
        const auto bridge = *preparationBridge_;
        auto &backend = *candidates_[bridge];
        if (states_[bridge] != CandidateState::kRetired)
        {
            BackendStatus current;
            try
            {
                current = states_[bridge] == CandidateState::kReady ? backend.Status()
                                                                   : backend.Initialize();
                if (current.state == BackendState::kReady)
                {
                    states_[bridge] = CandidateState::kReady;
                    output = operation(backend);
                    if (output.ok || output.cancelled || output.inputFault || cancelled.load())
                    {
                        // A complete fallback result can be admitted normally,
                        // while a still source requests one preferred-backend
                        // refinement after GPU preparation has completed.
                        output.backendPreparing = true;
                        status_ = backend.Status();
                        status_.detail = reasons_ + status_.detail +
                                         " GPU text engines are preparing.";
                        return output;
                    }
                }
                reasons_ += current.name + ": " +
                            (output.error.isEmpty() ? current.detail : output.error) + "; ";
            }
            catch (const std::exception &error)
            {
                reasons_ += current.name + ": " + QString::fromUtf8(error.what()) + "; ";
            }
            states_[bridge] = CandidateState::kRetired;
        }
        // A slow CPU model initialization must not occupy the recognition
        // worker while the GPU is becoming ready. A missing bridge waits for
        // that preparation, then ordinary CPU/Windows fallback still applies.
        status_ = candidates_[*preparing_]->Status();
        status_.detail = reasons_ + status_.detail;
        output = {};
        output.backendPreparing = true;
        return output;
    }
    void Advance()
    {
        while (active_ < candidates_.size())
        {
            if (candidates_[active_] && states_[active_] != CandidateState::kRetired)
            {
                try
                {
                    status_ = states_[active_] == CandidateState::kReady
                                  ? candidates_[active_]->Status()
                                  : candidates_[active_]->Initialize();
                }
                catch (const std::exception &error)
                {
                    status_ = {};
                    status_.state = BackendState::kUnavailable;
                    status_.detail = QString::fromUtf8(error.what());
                }
                if (status_.state == BackendState::kReady)
                {
                    states_[active_] = CandidateState::kReady;
                    status_.detail = reasons_ + status_.detail;
                    return;
                }
                reasons_ += status_.name + ": " + status_.detail + "; ";
            }
            states_[active_] = CandidateState::kRetired;
            ++active_;
        }
        if (preparing_ && candidates_[*preparing_]->Preparing())
        {
            status_ = candidates_[*preparing_]->Status();
            return;
        }
        status_.state = BackendState::kUnavailable;
        status_.detail = reasons_;
    }
    enum class CandidateState
    {
        kUninitialized,
        kReady,
        kRetired
    };
    std::vector<std::unique_ptr<Recognizer>> candidates_;
    ModelSettings models_;
    std::vector<CandidateState> states_;
    std::size_t active_{};
    QString reasons_;
    BackendStatus status_;
    bool initialized_{};
    bool supplemental_{};
    std::optional<std::size_t> preparing_;
    std::optional<std::size_t> preparationBridge_;
};
} // namespace
std::unique_ptr<Recognizer> CreatePaddleCpuRecognizer(const QString &root,ModelTier detector,ModelTier recognizer)
{
    return std::make_unique<PaddleImageRecognizer>(ComputeBackend::Cpu,
        root.isEmpty() ? DefaultPaddleRoot() : root,detector,recognizer);
}
std::vector<PaddleCandidate> PaddleCandidates(const ModelSettings& models,
                                             const QString& cache, ComputeBackend first)
{
    std::vector<PaddleCandidate> result;
    for (const auto backend : kComputeOrder) {
        if (backend < first) continue;
        std::unique_ptr<Recognizer> candidate;
        switch (backend) {
        case ComputeBackend::Nvidia:
            candidate = CreateProductionTensorRtRecognizer(models.gpuDetector, models.gpuRecognizer, {}, cache);
            break;
        case ComputeBackend::DirectX:
        case ComputeBackend::Vulkan:
            candidate = std::make_unique<PaddleImageRecognizer>(backend, DefaultPaddleRoot(),
                models.gpuDetector, models.gpuRecognizer);
            break;
        case ComputeBackend::Cpu:
            candidate = CreatePaddleCpuRecognizer({}, models.cpuDetector, models.cpuRecognizer);
            break;
        }
        if (candidate) result.push_back({backend, std::move(candidate)});
    }
    return result;
}
std::unique_ptr<Recognizer> CreateAutomaticRecognizer(const ModelSettings& models)
{
    return std::make_unique<AutomaticRecognizer>(std::vector<std::unique_ptr<Recognizer>>{},models);
}
std::unique_ptr<Recognizer> CreateAutomaticRecognizer(
    std::vector<std::unique_ptr<Recognizer>> candidates,
    std::optional<std::size_t> preparationBridge)
{
    return std::make_unique<AutomaticRecognizer>(std::move(candidates), ModelSettings{},
                                                preparationBridge);
}
} // namespace okuflow::uct
