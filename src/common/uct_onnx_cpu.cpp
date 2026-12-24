#include "okuflow/common/uct_paddle.hpp"
#include "uct_formula_ort.hpp"

#include <QFileInfo>
#include <mutex>
#include <stdexcept>

#if OKUFLOW_UCT_ORT && defined(_WIN32)
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>
#endif

namespace okuflow::uct
{
#if OKUFLOW_UCT_ORT && defined(_WIN32)
namespace
{
class OnnxCpuSession final : public PaddleInferenceSession
{
  public:
    OnnxCpuSession(const QString &runtime, const QByteArray &model)
    {
        // The DirectML build includes the CPU execution provider. Its graphics
        // libraries are delay-loaded and are never requested by this path.
        const QFileInfo library(runtime);
        if (library.fileName().compare("onnxruntime.dll", Qt::CaseInsensitive) != 0)
            throw std::runtime_error("Invalid ONNX runtime path.");
        const auto [api, environment] = LoadOrtRuntime(library.absolutePath(), false);
        static std::once_flag apiInitialized;
        std::call_once(apiInitialized, [api] { Ort::InitApi(api); });

        Ort::SessionOptions options;
        options.SetIntraOpNumThreads(2);
        options.SetInterOpNumThreads(1);
        options.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        OrtSession* raw{};
        Ort::ThrowOnError(api->CreateSessionFromArray(environment, model.constData(),
            static_cast<std::size_t>(model.size()), options, &raw));
        session_ = std::make_unique<Ort::Session>(raw);
        if (session_->GetInputCount() != 1 || session_->GetOutputCount() != 1)
            throw std::runtime_error("Unexpected PaddleOCR graph I/O.");
        Ort::AllocatorWithDefaultOptions allocator;
        input_ = session_->GetInputNameAllocated(0, allocator).get();
        output_ = session_->GetOutputNameAllocated(0, allocator).get();
        if (session_->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetElementType() !=
            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT)
            throw std::runtime_error("PaddleOCR requires a float32 input graph.");
    }
    PaddleTensor Run(std::span<const float> data, std::span<const std::int64_t> shape) override
    {
        auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        auto tensor = Ort::Value::CreateTensor<float>(memory, const_cast<float *>(data.data()),
                                                      data.size(), shape.data(), shape.size());
        const char *inputs[]{input_.c_str()};
        const char *outputs[]{output_.c_str()};
        auto values = session_->Run(Ort::RunOptions{nullptr}, inputs, &tensor, 1, outputs, 1);
        if (!values[0].IsTensor()) throw std::runtime_error("Missing PaddleOCR output tensor.");
        auto info = values[0].GetTensorTypeAndShapeInfo();
        if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
            !info.GetElementCount() || info.GetElementCount() > 64ull * 1024 * 1024)
            throw std::runtime_error("Invalid or oversized PaddleOCR output.");
        PaddleTensor result;
        result.shape = info.GetShape();
        const auto *begin = values[0].GetTensorData<float>();
        const auto count = info.GetElementCount();
        result.data.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const float value = begin[i];
            if (!(value >= -0.01f && value <= 1.01f))
                throw std::runtime_error("Invalid PaddleOCR probability.");
            result.data.push_back(value);
        }
        return result;
    }

  private:
    std::unique_ptr<Ort::Session> session_;
    std::string input_, output_;
};
} // namespace
#endif

std::unique_ptr<PaddleInferenceSession> OpenPaddleCpuSession(const QString &runtime, const QByteArray &model)
{
#if OKUFLOW_UCT_ORT && defined(_WIN32)
    return std::make_unique<OnnxCpuSession>(runtime, model);
#else
    Q_UNUSED(runtime);
    Q_UNUSED(model);
    throw std::runtime_error("This build has no ONNX Runtime CPU adapter.");
#endif
}
} // namespace okuflow::uct
