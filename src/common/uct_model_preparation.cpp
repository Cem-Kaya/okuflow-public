#include "okuflow/common/uct_model_preparation.hpp"
#include "uct_portable.hpp"
#include <QElapsedTimer>
#include <QThread>

namespace okuflow::uct {
namespace {
class ReadyRecognizer final : public Recognizer {
public:
    explicit ReadyRecognizer(std::unique_ptr<Recognizer> ready):ready_(std::move(ready)){}
    BackendStatus Initialize() override{return ready_->Status();}
    BackendStatus Status() const override{return ready_->Status();}
    bool WantsDeviceInput() const override{return ready_->WantsDeviceInput();}
    bool Preparing() const override{return ready_->Preparing();}
    void SetDetailFocus(const std::optional<DetailFocus>& focus) override{ready_->SetDetailFocus(focus);}
    void SetCurvedRibbonInput(bool allowed) override{ready_->SetCurvedRibbonInput(allowed);}
    RecognitionOutput Recognize(const QImage& image,const std::atomic<bool>& cancel) override{return ready_->Recognize(image,cancel);}
    RecognitionOutput RecognizeDevice(const DeviceImage& image,const std::atomic<bool>& cancel) override{return ready_->RecognizeDevice(image,cancel);}
private:std::unique_ptr<Recognizer> ready_;
};
}
PreparedModels PrepareInstalledModels(const ModelSettings& models,const std::atomic<bool>& cancelled,
                                     const QString& preparationCache) {
    PreparedModels result;
    if(cancelled.load()){result.error="cancelled";return result;}
    std::vector<std::unique_ptr<Recognizer>> backends;
    QImage probe(96,96,QImage::Format_ARGB32);probe.fill(Qt::white);
    // Keep one warmed accelerator and the independently verified CPU pair.
    // Later GPU alternatives stay lazy until a full job actually needs them.
    for (auto& [kind, candidate] : PaddleCandidates(models, preparationCache)) {
        if (cancelled.load()) { result.error = "cancelled"; return result; }
        const bool cpu = kind == ComputeBackend::Cpu;
        if (!cpu && !backends.empty()) {
            backends.push_back(std::move(candidate));
            continue;
        }
        try {
            const auto status = candidate->Initialize();
            if (status.state != BackendState::kReady) {
                if (cpu) { result.error = status.detail; return result; }
                continue;
            }
            QElapsedTimer clock;
            clock.start();
            RecognitionOutput output;
            unsigned inputFaults = 0;
            do {
                if (cancelled.load()) { result.error = "cancelled"; return result; }
                output = candidate->Recognize(probe, cancelled);
                if (output.inputFault && !output.cancelled) {
                    // The engines remain usable; only this upload failed.
                    if (++inputFaults > 20) break;
                    QThread::msleep(100);
                    continue;
                }
                if (!output.backendPreparing) break;
                QThread::msleep(20);
            } while (clock.elapsed() < 600000);
            if (cancelled.load() || output.cancelled) { result.error = "cancelled"; return result; }
            if (output.inputFault) {
                // Do not silently replace a working accelerator. Setup fails
                // and the previously active recognizer stays in place.
                result.error = output.error.isEmpty() ? QStringLiteral("Recognition input unavailable.")
                                                      : output.error;
                return result;
            }
            if (!output.ok || output.backendPreparing || candidate->Status().state != BackendState::kReady) {
                if (cpu) {
                    result.error = output.error.isEmpty() ? candidate->Status().detail : output.error;
                    return result;
                }
                continue;
            }
            if (backends.empty()) result.backend = candidate->Status();
            backends.push_back(std::make_unique<ReadyRecognizer>(std::move(candidate)));
        } catch (const std::exception& error) {
            if (cancelled.load()) { result.error = "cancelled"; return result; }
            if (cpu) { result.error = QString::fromUtf8(error.what()); return result; }
        }
    }
    std::optional<std::size_t> bridge;
    if (auto windows = CreateWindowsRecognizer()) {
        bridge = backends.size();
        backends.push_back(std::move(windows));
    }
    if(cancelled.load()){result.error="cancelled";return result;}
    result.recognizer=CreateAutomaticRecognizer(std::move(backends), bridge);
    return result;
}
} // namespace okuflow::uct
