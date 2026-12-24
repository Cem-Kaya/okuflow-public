#include "uct_formula_ort.hpp"

#if OKUFLOW_UCT_ORT
#include "okuflow/common/async_cleanup.hpp"
#include "uct_formula_internal.hpp"

#include <onnxruntime_c_api.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>
#endif

namespace okuflow::uct::formula {
#if OKUFLOW_UCT_ORT
namespace {
using Clock = std::chrono::steady_clock;
static_assert(ORT_API_VERSION == 24);

constexpr std::size_t kImageElements = 768 * 768;

struct Release {
    const OrtApi* api{};
    void operator()(OrtStatus* value) const noexcept { api->ReleaseStatus(value); }
    void operator()(OrtSession* value) const noexcept { api->ReleaseSession(value); }
    void operator()(OrtSessionOptions* value) const noexcept { api->ReleaseSessionOptions(value); }
    void operator()(OrtRunOptions* value) const noexcept { api->ReleaseRunOptions(value); }
    void operator()(OrtMemoryInfo* value) const noexcept { api->ReleaseMemoryInfo(value); }
    void operator()(OrtValue* value) const noexcept { api->ReleaseValue(value); }
    void operator()(OrtTypeInfo* value) const noexcept { api->ReleaseTypeInfo(value); }
    void operator()(OrtTensorTypeAndShapeInfo* value) const noexcept { api->ReleaseTensorTypeAndShapeInfo(value); }
};
template <class T> using Handle = std::unique_ptr<T, Release>;
template <class T> Handle<T> Own(const OrtApi& api, T* value) { return Handle<T>(value, Release{&api}); }

void Check(const OrtApi& api, OrtStatus* status, const char* operation) {
    if (!status) return;
    const auto owned = Own(api, status);
    throw std::runtime_error(std::string(operation) + ": " + api.GetErrorMessage(status));
}
void Require(bool value, const char* reason) {
    if (!value) throw std::runtime_error(reason);
}
void CheckTime(const std::atomic<bool>& cancel, Clock::time_point deadline) {
    Require(!cancel.load(), "Formula operation cancelled.");
    Require(Clock::now() < deadline, "Formula operation deadline expired.");
}

// A completed DirectML submission that reported failure. Its session may hold
// recorded commands or a removed device, so it is never run again.
struct DirectMlFault final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Requests a stop inside one long ONNX Runtime call. The destructor joins, so
// neither the cancellation flag nor the options can outlive their owner.
class Watch {
public:
    Watch(const std::atomic<bool>& cancel, Clock::time_point deadline, std::function<void()> stop)
        : thread_([&cancel, deadline, stop = std::move(stop)](std::stop_token done) {
              std::mutex mutex;
              std::condition_variable_any wake;
              std::unique_lock lock(mutex);
              while (!done.stop_requested()) {
                  if (cancel.load() || Clock::now() >= deadline) {
                      stop();
                      return;
                  }
                  wake.wait_for(lock, done, std::chrono::milliseconds(10), [] { return false; });
              }
          }) {}

private:
    std::jthread thread_;
};

ONNXTensorElementDataType ElementType(const QByteArray& dtype) {
    if (dtype == "float32") return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
    if (dtype == "int64") return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
    if (dtype == "bool") return ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL;
    throw std::runtime_error("Unsupported formula tensor type.");
}

struct TensorInfo {
    ONNXTensorElementDataType type{};
    QVector<qint64> shape; // -1 marks a symbolic dimension of a graph port
};
using Ports = std::map<QByteArray, TensorInfo>;

// Whole-partition placement; a partition is never divided between providers.
struct Placement {
    std::optional<DirectMlAdapter> adapter;
    bool decoderOnGpu{};
};

struct State {
    OrtRuntime runtime;
    Handle<OrtMemoryInfo> memory;
    Handle<OrtSession> encoder, decoder;
    bool encoderOnGpu{}, decoderOnGpu{};
    QByteArray imageName;
    QVector<QByteArray> vocabulary;
};

class PortableFormulaEngine final : public Engine {
public:
    PortableFormulaEngine(Definition model, QString sourceRoot, QString runtimeDirectory)
        : model_(std::move(model)), sourceRoot_(std::move(sourceRoot)),
          runtimeDirectory_(std::move(runtimeDirectory)) {}
    ~PortableFormulaEngine() override { Retire(); }

    void Open(const Placement& placement, const std::atomic<bool>& cancel, Clock::time_point deadline) {
        Retire();
        CheckTime(cancel, deadline);
        auto state = std::make_unique<State>();
        state->runtime = LoadOrtRuntime(runtimeDirectory_, placement.adapter.has_value());
        const auto& api = *state->runtime.api;
        OrtMemoryInfo* memory{};
        Check(api, api.CreateCpuMemoryInfo(OrtDeviceAllocator, OrtMemTypeDefault, &memory), "Formula host memory");
        state->memory = Own(api, memory);
        state->vocabulary = LoadVocabulary(ReadPinned(model_, sourceRoot_, "config.json", cancel));
        state->encoderOnGpu = placement.adapter.has_value();
        state->decoderOnGpu = placement.adapter && placement.decoderOnGpu;
        const auto* adapter = placement.adapter ? &*placement.adapter : nullptr;
        // Growing recurrent shapes make the decoder the likelier refusal.
        state->decoder = OpenSession(state->runtime, "decoder.onnx", state->decoderOnGpu ? adapter : nullptr,
                                     cancel, deadline);
        CheckDecoder(api, state->decoder.get());
        state->encoder = OpenSession(state->runtime, "encoder.onnx", adapter, cancel, deadline);
        state->imageName = CheckEncoder(api, state->encoder.get());
        CheckTime(cancel, deadline);
        state_ = state.release();
    }

    // Two iterations cover the empty and the first grown recurrent state. This
    // proves tensor execution only, never recognition accuracy.
    void Probe(const std::atomic<bool>& cancel, Clock::time_point deadline) {
        const std::vector<float> neutral(kImageElements, (1.f - .7931f) / .1738f);
        Result result;
        try {
            Decode(neutral, cancel, deadline, std::min(2, model_.maxTokens), result);
        } catch (const DirectMlFault&) {
            throw;
        } catch (const std::exception&) {
            if (!result.compatible) throw; // a blank image has no valid text
        }
        CheckTime(cancel, deadline);
        Require(result.compatible, "Formula execution compatibility check failed.");
    }

    Result Recognize(std::span<const float> tensor, const std::atomic<bool>& cancel, Clock::time_point deadline,
                     int tokenLimit) override {
        const auto started = Clock::now();
        Result result;
        try {
            CheckTime(cancel, deadline);
            if (tokenLimit == 0) tokenLimit = model_.maxTokens;
            Require(tokenLimit >= 1 && tokenLimit <= model_.maxTokens, "Invalid formula token limit.");
            Require(tensor.size() == kImageElements &&
                        std::all_of(tensor.begin(), tensor.end(),
                                    [](float v) { return std::isfinite(v) && v >= -16 && v <= 16; }),
                    "Invalid formula input tensor.");
            QString retired;
            // The replacement has no DirectML partition, so this runs at most twice.
            for (;;) {
                if (!state_) Open({}, cancel, deadline);
                try {
                    Decode(tensor, cancel, deadline, tokenLimit, result);
                    break;
                } catch (const DirectMlFault& fault) {
                    Retire();
                    retired = "DirectML stopped, so Math now uses the CPU. " + QString::fromUtf8(fault.what());
                    result = {};
                }
            }
            result.detail = retired;
        } catch (const std::exception& error) {
            result.ok = false;
            result.cancelled = cancel.load();
            result.code = result.cancelled ? "cancelled" : Clock::now() >= deadline ? "formula_deadline" : "formula_refused";
            result.detail = QString::fromUtf8(error.what());
        }
        result.milliseconds = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        return result;
    }

    // Reads the exact current frame, never the temporally smoothed OCR half.
    Result RecognizeDevice(SharedDeviceImage image, const QRect& selection, const std::atomic<bool>& cancel,
                           Clock::time_point deadline) override {
        QString error;
        QImage pixels;
        if (image && !cancel.load()) pixels = image->ReadValidation(cancel, error);
        if (cancel.load() || pixels.isNull() || pixels.size() != QSize(image->width, image->height)) {
            Result result;
            result.cancelled = cancel.load();
            result.code = result.cancelled ? "cancelled" : "formula_input";
            result.detail = error.isEmpty() ? "Formula validation pixels are unavailable." : error;
            return result;
        }
        return RecognizeImage(pixels, selection, cancel, deadline);
    }

private:
    // Session teardown can wait for a driver or a thread pool, and the last
    // owner may be the UI. A failed handoff keeps the state until process exit.
    void Retire() noexcept {
        auto* state = std::exchange(state_, nullptr);
        if (!state) return;
        try {
            AsyncCleanup::Start([state] {
                delete state;
                return true;
            });
        } catch (...) {
        }
    }

    Handle<OrtSession> OpenSession(const OrtRuntime& runtime, const QString& file, const DirectMlAdapter* adapter,
                                   const std::atomic<bool>& cancel, Clock::time_point deadline) const {
        const auto& api = *runtime.api;
        OrtSessionOptions* options{};
        Check(api, api.CreateSessionOptions(&options), "Formula session options");
        const auto owned = Own(api, options);
        const auto set = [&](OrtStatus* status) { Check(api, status, "Formula session options"); };
        set(api.SetSessionExecutionMode(options, ORT_SEQUENTIAL));
        set(api.SetSessionGraphOptimizationLevel(options, ORT_ENABLE_ALL));
        set(api.SetInterOpNumThreads(options, 1));
        // DirectML requires this. On the CPU the shapes grow every iteration,
        // so patterns and arena blocks would only accumulate.
        set(api.DisableMemPattern(options));
        set(api.DisableCpuMemArena(options));
        if (adapter) {
            set(api.SetIntraOpNumThreads(options, 1));
            // Fail instead of quietly running any node on the CPU.
            set(api.AddSessionConfigEntry(options, "session.disable_cpu_ep_fallback", "1"));
            AppendDirectMlProvider(options, adapter->luid);
        } else {
            // Leave most of the processor to the magnifier.
            set(api.SetIntraOpNumThreads(options, std::clamp(int(std::thread::hardware_concurrency()) / 2, 1, 4)));
            set(api.AddSessionConfigEntry(options, "session.intra_op.allow_spinning", "0"));
        }
        const auto graph = ReadPinned(model_, sourceRoot_, file, cancel);
        CheckTime(cancel, deadline);
        OrtSession* session{};
        OrtStatus* status{};
        {
            const Watch watch(cancel, deadline, [&api, options] {
                if (auto* failure = api.SessionOptionsSetLoadCancellationFlag(options, true)) api.ReleaseStatus(failure);
            });
            status = api.CreateSessionFromArray(runtime.environment, graph.constData(), std::size_t(graph.size()),
                                                options, &session);
        }
        auto result = Own(api, session);
        const auto failure = Own(api, status);
        CheckTime(cancel, deadline);
        if (failure)
            throw std::runtime_error(file.toStdString() + " cannot be loaded: " + api.GetErrorMessage(failure.get()));
        return result;
    }

    static TensorInfo Describe(const OrtApi& api, const OrtTensorTypeAndShapeInfo* info) {
        TensorInfo result;
        std::size_t rank{};
        Check(api, api.GetTensorElementType(info, &result.type), "Formula tensor type");
        Check(api, api.GetDimensionsCount(info, &rank), "Formula tensor rank");
        Require(rank <= 4, "Invalid formula tensor rank.");
        result.shape.resize(qsizetype(rank));
        Check(api, api.GetDimensions(info, result.shape.data(), rank), "Formula tensor shape");
        return result;
    }

    static Ports Inspect(const OrtApi& api, const OrtSession* session, bool outputs) {
        std::size_t count{};
        Check(api, outputs ? api.SessionGetOutputCount(session, &count) : api.SessionGetInputCount(session, &count),
              "Formula graph ports");
        OrtAllocator* allocator{}; // process-wide default, not owned
        Check(api, api.GetAllocatorWithDefaultOptions(&allocator), "ONNX Runtime allocator");
        auto discard = [&](char* value) {
            if (auto* failure = api.AllocatorFree(allocator, value)) api.ReleaseStatus(failure);
        };
        Ports result;
        for (std::size_t i = 0; i < count; ++i) {
            char* rawName{};
            Check(api, outputs ? api.SessionGetOutputName(session, i, allocator, &rawName)
                               : api.SessionGetInputName(session, i, allocator, &rawName),
                  "Formula graph port name");
            const std::unique_ptr<char, decltype(discard)> name(rawName, discard);
            OrtTypeInfo* rawType{};
            Check(api, outputs ? api.SessionGetOutputTypeInfo(session, i, &rawType)
                               : api.SessionGetInputTypeInfo(session, i, &rawType),
                  "Formula graph port type");
            const auto type = Own(api, rawType);
            const OrtTensorTypeAndShapeInfo* info{}; // owned by type
            Check(api, api.CastTypeInfoToTensorInfo(rawType, &info), "Formula graph port type");
            Require(info, "Formula graph ports must be tensors.");
            result.emplace(QByteArray(name.get()), Describe(api, info));
        }
        Require(result.size() == count, "Duplicate formula graph port.");
        return result;
    }

    static bool Accepts(const TensorInfo& port, const Profile& profile) {
        if (port.type != ElementType(profile.dtype) || port.shape.size() != profile.maximum.size()) return false;
        for (qsizetype i = 0; i < port.shape.size(); ++i)
            if (port.shape[i] >= 0 && (profile.minimum[i] != port.shape[i] || profile.maximum[i] != port.shape[i]))
                return false;
        return true;
    }

    QByteArray CheckEncoder(const OrtApi& api, const OrtSession* session) const {
        const auto inputs = Inspect(api, session, false), outputs = Inspect(api, session, true);
        Profile image;
        image.dtype = "float32";
        image.minimum = image.maximum = {1, 1, ImageSide(), ImageSide()};
        Require(inputs.size() == 1 && Accepts(inputs.begin()->second, image), "Unexpected formula encoder input.");
        Require(outputs.size() == std::size_t(model_.invariants.size()), "Unexpected formula encoder outputs.");
        for (const auto& p : model_.invariants) {
            const auto found = outputs.find(p.input);
            Require(found != outputs.end() && found->second.type == ElementType(p.dtype),
                    "Unexpected formula encoder output.");
        }
        return inputs.begin()->first;
    }

    void CheckDecoder(const OrtApi& api, const OrtSession* session) const {
        const auto inputs = Inspect(api, session, false), outputs = Inspect(api, session, true);
        Require(inputs.size() == std::size_t(model_.states.size() + model_.invariants.size()) &&
                    outputs.size() == std::size_t(model_.states.size() + 1),
                "Unexpected formula decoder tensor count.");
        for (const auto* group : {&model_.states, &model_.invariants})
            for (const auto& p : *group) {
                const auto found = inputs.find(p.input);
                Require(found != inputs.end() && Accepts(found->second, p), "Unexpected formula decoder input.");
            }
        for (const auto& p : model_.states) {
            const auto found = outputs.find(p.output);
            Require(found != outputs.end() && found->second.type == ElementType(p.dtype),
                    "Unexpected formula decoder output.");
        }
        const auto condition = outputs.find(model_.condition);
        Require(condition != outputs.end() && condition->second.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL,
                "Unexpected formula stop output.");
    }

    // Borrows data, which must outlive the returned value. ONNX Runtime never
    // writes to a graph input.
    Handle<OrtValue> Borrow(const void* data, std::size_t bytes, const QVector<qint64>& shape,
                            const QByteArray& dtype) const {
        const auto& api = *state_->runtime.api;
        static const std::int64_t empty{}; // some initial caches have zero length
        OrtValue* value{};
        Check(api, api.CreateTensorWithDataAsOrtValue(state_->memory.get(), const_cast<void*>(bytes ? data : &empty),
                                                      bytes, shape.constData(), std::size_t(shape.size()),
                                                      ElementType(dtype), &value),
              "Formula input tensor");
        return Own(api, value);
    }

    TensorInfo Describe(const OrtValue* value) const {
        const auto& api = *state_->runtime.api;
        OrtTensorTypeAndShapeInfo* info{};
        Check(api, api.GetTensorTypeAndShape(value, &info), "Formula output");
        const auto owned = Own(api, info);
        return Describe(api, info);
    }

    const void* Data(OrtValue* value) const {
        const auto& api = *state_->runtime.api;
        void* data{};
        Check(api, api.GetTensorMutableData(value, &data), "Formula output data");
        Require(data, "Formula output data is missing.");
        return data;
    }

    // Returns the tensor's size after checking it against its pinned profile.
    qint64 CheckOutput(const OrtValue* value, const Profile& profile, const char* reason) const {
        const auto info = Describe(value);
        Require(info.type == ElementType(profile.dtype) && ShapeWithin(info.shape, profile), reason);
        return TensorBytes(info.shape, profile.dtype);
    }

    // Outputs are requested as host tensors, so a completed DirectML call
    // leaves no GPU work behind.
    std::vector<Handle<OrtValue>> Run(OrtSession* session, bool gpu, const OrtRunOptions* options,
                                      const std::vector<const char*>& inputNames,
                                      const std::vector<const OrtValue*>& inputs,
                                      const std::vector<const char*>& outputNames, const std::atomic<bool>& cancel,
                                      Clock::time_point deadline) const {
        const auto& api = *state_->runtime.api;
        CheckTime(cancel, deadline);
        std::vector<OrtValue*> raw(outputNames.size());
        std::vector<Handle<OrtValue>> outputs;
        outputs.reserve(raw.size());
        // Interrupting DirectML between nodes could strand recorded commands,
        // so only CPU calls can be stopped partway.
        auto* status = api.Run(session, gpu ? nullptr : options, inputNames.data(), inputs.data(), inputs.size(),
                               outputNames.data(), outputNames.size(), raw.data());
        for (auto* value : raw) outputs.push_back(Own(api, value));
        const auto failure = Own(api, status);
        if (failure && gpu) throw DirectMlFault(api.GetErrorMessage(failure.get()));
        CheckTime(cancel, deadline);
        if (failure) throw std::runtime_error(std::string("Formula inference failed: ") + api.GetErrorMessage(failure.get()));
        for (const auto& value : outputs) Require(bool(value), "Formula output is missing.");
        return outputs;
    }

    int ImageSide() const {
        return model_.name == ModelName(Model::PlusS) || model_.name == ModelName(Model::PlusM)
            ? 384 : 768;
    }

    void Decode(std::span<const float> tensor, const std::atomic<bool>& cancel, Clock::time_point deadline,
                int tokenLimit, Result& result) const {
        const auto& s = *state_;
        const auto& api = *s.runtime.api;
        OrtRunOptions* options{};
        Check(api, api.CreateRunOptions(&options), "Formula run options");
        const auto ownedOptions = Own(api, options);
        const Watch watch(cancel, deadline, [&api, options] {
            if (auto* failure = api.RunOptionsSetTerminate(options)) api.ReleaseStatus(failure);
        });

        // Public validation tensors use 768 square pixels. The two smaller
        // pinned encoders consume a 2x area reduction of the same crop.
        const int side = ImageSide();
        std::vector<float> reduced;
        if (side == 384) {
            reduced.resize(side * side);
            for (int y = 0; y < side; ++y) {
                const auto* row = tensor.data() + y * 2 * 768;
                for (int x = 0; x < side; ++x) {
                    const auto* src = row + 2 * x;
                    reduced[y * side + x] = (src[0] + src[1] + src[768] + src[769]) * .25f;
                }
            }
            tensor = reduced;
        }
        const auto image = Borrow(tensor.data(), tensor.size_bytes(), {1, 1, side, side}, "float32");
        std::vector<const char*> invariantNames;
        for (const auto& p : model_.invariants) invariantNames.push_back(p.input.constData());
        const auto invariants = Run(s.encoder.get(), s.encoderOnGpu, options, {s.imageName.constData()}, {image.get()},
                                    invariantNames, cancel, deadline);
        auto fixedBytes = qint64(tensor.size_bytes());
        for (std::size_t i = 0; i < invariants.size(); ++i)
            fixedBytes += CheckOutput(invariants[i].get(), model_.invariants[qsizetype(i)], "Invalid formula invariant shape.");

        std::vector<const char*> inputNames, outputNames;
        std::vector<Handle<OrtValue>> states;
        std::size_t tokenIndex = std::size_t(model_.states.size());
        qint64 stateBytes{};
        for (const auto& p : model_.states) {
            if (p.output == model_.tokens) tokenIndex = states.size();
            inputNames.push_back(p.input.constData());
            outputNames.push_back(p.output.constData());
            states.push_back(Borrow(p.initialData.constData(), std::size_t(p.initialData.size()), p.initial, p.dtype));
            stateBytes += p.initialData.size();
        }
        Require(tokenIndex < states.size(), "Incomplete formula partition.");
        inputNames.insert(inputNames.end(), invariantNames.begin(), invariantNames.end());
        outputNames.push_back(model_.condition.constData());

        for (int iteration = 0; iteration < tokenLimit; ++iteration) {
            std::vector<const OrtValue*> inputs;
            for (const auto& value : states) inputs.push_back(value.get());
            for (const auto& value : invariants) inputs.push_back(value.get());
            auto next = Run(s.decoder.get(), s.decoderOnGpu, options, inputNames, inputs, outputNames, cancel, deadline);
            result.iterations = iteration + 1;

            const auto stop = Describe(next.back().get());
            Require(stop.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL &&
                        std::all_of(stop.shape.begin(), stop.shape.end(), [](qint64 d) { return d == 1; }),
                    "Invalid formula stop output.");
            const bool keepGoing = *static_cast<const unsigned char*>(Data(next.back().get())) != 0;
            next.pop_back();
            if (!keepGoing) {
                const auto tokens = Describe(next[tokenIndex].get());
                Require(tokens.type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 && tokens.shape.size() == 2 &&
                            tokens.shape[0] == 1 && tokens.shape[1] > 0 && tokens.shape[1] <= model_.maxTokens + 8,
                        "Invalid formula token output shape.");
                const auto* ids = static_cast<const qint64*>(Data(next[tokenIndex].get()));
                result.tokens = QVector<qint64>(ids, ids + tokens.shape[1]);
                result.compatible = true;
                result.latex = DecodeTokens(result.tokens, s.vocabulary);
                result.ok = true;
                return;
            }
            qint64 nextBytes{};
            for (std::size_t i = 0; i < next.size(); ++i)
                nextBytes += CheckOutput(next[i].get(), model_.states[qsizetype(i)], "Formula recurrent state escaped its profile.");
            // Old and new caches are both alive here.
            Require(fixedBytes + stateBytes + nextBytes <= kTotalBufferLimit, "Formula buffer budget exceeded.");
            states = std::move(next);
            stateBytes = nextBytes;
            result.compatible = true;
        }
        result.code = "formula_token_limit";
    }

    const Definition model_;
    const QString sourceRoot_, runtimeDirectory_;
    State* state_{}; // owned; released only through Retire
};

QString PlacementName(const Placement& placement) {
    if (!placement.adapter) return "ONNX Runtime CPU";
    const auto adapter = QString::fromStdString(placement.adapter->name);
    return placement.decoderOnGpu ? "DirectML on " + adapter
                                  : "DirectML encoder on " + adapter + " with the decoder on the CPU";
}
} // namespace

Prepared PreparePortable(Model model, const QString& sourceRoot, const QString& runtimeDirectory, ComputeBackend first,
                         const std::atomic<bool>& cancelled, Clock::time_point deadline, bool allowCpuDecoder) {
    Prepared result;
    QString refused;
    try {
        const auto definition = Describe(model);
        VerifySources(definition, sourceRoot, cancelled);
        std::vector<Placement> placements;
        if (first == ComputeBackend::Nvidia || first == ComputeBackend::DirectX) {
            try {
                const auto adapters = DirectMlAdapters();
                if (adapters.empty()) refused += " No hardware adapter is available for DirectML.";
                for (const auto& adapter : adapters) placements.push_back({adapter, true});
                if (allowCpuDecoder)
                    for (const auto& adapter : adapters) placements.push_back({adapter, false});
            } catch (const std::exception& error) {
                refused += " DirectML: " + QString::fromUtf8(error.what());
            }
        } else if (first == ComputeBackend::Vulkan) {
            refused += " Math has no Vulkan engine.";
        }
        placements.push_back({});

        for (const auto& placement : placements) {
            CheckTime(cancelled, deadline);
            try {
                auto engine = std::make_unique<PortableFormulaEngine>(definition, sourceRoot, runtimeDirectory);
                engine->Open(placement, cancelled, deadline);
                engine->Probe(cancelled, deadline);
                result.engine = std::move(engine);
                result.detail = PlacementName(placement) +
                                "; FP32. Compatibility is checked separately from text accuracy." + refused;
                return result;
            } catch (const std::exception& error) {
                CheckTime(cancelled, deadline);
                refused += " " + PlacementName(placement) + ": " + QString::fromUtf8(error.what()).left(512);
            }
        }
        result.code = "formula_setup_failed";
        result.detail = "Math cannot run on this computer." + refused;
    } catch (const std::exception& error) {
        result.cancelled = cancelled.load();
        result.code = result.cancelled ? "cancelled" : "formula_setup_failed";
        result.detail = QString::fromUtf8(error.what()) + refused;
    }
    return result;
}
#else
Prepared PreparePortable(Model, const QString&, const QString&, ComputeBackend, const std::atomic<bool>&,
                         std::chrono::steady_clock::time_point, bool) {
    return {{}, "formula_runtime_unavailable", "This build has no ONNX Runtime adapter for Math.", false};
}
#endif
} // namespace okuflow::uct::formula
