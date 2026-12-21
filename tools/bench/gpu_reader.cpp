#include "bench.hpp"
#include "okuflow/common/async_cleanup.hpp"
#include "okuflow/cuda/uct_analysis_pool.hpp"
#include "uct_runtime_precision.hpp"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <cuda_runtime_api.h>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace okuflow::uct::bench {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

void Check(cudaError_t error)
{
    Require(error == cudaSuccess, QString::fromLatin1(cudaGetErrorString(error)));
}

// Only generated fixture pixels are uploaded. The production analysis
// pool and worker own the copy used for recognition and reference fitting.
struct Upload {
    cudaStream_t stream{};
    void* pixels{};

    ~Upload()
    {
        if (pixels) cudaFree(pixels);
        if (stream) cudaStreamDestroy(stream);
    }

    void Set(const QImage& image)
    {
        Check(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking));
        Check(cudaMalloc(&pixels, image.sizeInBytes()));
        Check(cudaMemcpyAsync(pixels, image.constBits(), image.sizeInBytes(), cudaMemcpyHostToDevice, stream));
        Check(cudaStreamSynchronize(stream));
    }
};

struct Mailbox {
    std::mutex mutex;
    std::condition_variable ready;
    BackendStatus backend;
    std::optional<RecognitionResult> result;
    QVector<std::shared_ptr<AsyncCleanup>> retirements;
};

QJsonArray Candidates(const RecognitionOutput& output)
{
    QJsonArray records;
    for (int line = 0; line < output.lines.size(); ++line) {
        for (const auto& word : output.lines[line].words) {
            if (word.disposition != TokenDisposition::kCandidate || word.text.isEmpty()) continue;
            records.append(QJsonObject{{"text", word.text}, {"box", Rect(word.boundsPx)},
                                       {"line", line}, {"confidence", word.confidence}});
        }
    }
    return records;
}

class GpuReader final : public Reader {
public:
    explicit GpuReader(bool prepare) : prepare_(prepare)
    {
        int gpu = 0, driver = 0;
        cudaDeviceProp properties{};
        Check(cudaGetDevice(&gpu));
        Check(cudaGetDeviceProperties(&properties, gpu));
        Check(cudaDriverGetVersion(&driver));
        device_ = {{"gpu", properties.name}, {"driverApi", driver},
                   {"uuid", QString::fromLatin1(QByteArray(properties.uuid.bytes, 16).toHex())}};
        auto recognizer = CreateProductionTensorRtRecognizer(ModelTier::Medium, ModelTier::Medium,
            [box = box_](std::shared_ptr<AsyncCleanup> receipt) {
                const std::lock_guard lock(box->mutex);
                box->retirements.push_back(std::move(receipt));
            });
        Require(bool(recognizer), "No production TensorRT recognizer.");
        worker_ = std::make_unique<RecognitionScheduler>(std::move(recognizer),
            [box = box_](RecognitionResult result) {
                const std::lock_guard lock(box->mutex);
                box->result = std::move(result);
                box->ready.notify_one();
            },
            [box = box_](BackendStatus status) {
                const std::lock_guard lock(box->mutex);
                box->backend = std::move(status);
            });
    }

    void Read(Frame& frame) override
    {
        Upload upload;
        upload.Set(frame.source);
        ++epoch_;
        QJsonArray measurements, fingerprints;
        QByteArray originalDigest;
        // The first submission for every image is an untimed warm-up.
        // Cold setup, when explicitly requested, runs in a separate process.
        for (int pass = 0; pass <= frame.passes; ++pass) {
            auto result = Submit(frame.source, upload);
            if (prepare_) return;
            if (!pass) {
                originalDigest = result.sourcePixelDigest;
                continue;
            }
            Require(originalDigest == result.sourcePixelDigest, "Input fingerprint changed between reads.");
            measurements.append(result.durationMs);
            OverlayModel model;
            const auto& stamp = result.stamp;
            const auto verdict = model.AdmitImmutable(result, stamp, stamp.timestampMs, nullptr,
                                                       ImmutableAdmission::Standalone);
            // kPending on a still image is the app's reading-only outcome:
            // text is readable but no word qualifies for glyph replacement
            // (for example tightly curved text). Record it instead of failing.
            Require(verdict == AdmitVerdict::kAccepted || verdict == AdmitVerdict::kPending ||
                        verdict == AdmitVerdict::kEmpty,
                    QString("The worker result did not match the selected immutable source "
                            "(verdict %1, ok %2, detail region %3x%4, error \"%5\").")
                        .arg(int(verdict)).arg(result.output.ok)
                        .arg(result.output.detailRegionPx.width()).arg(result.output.detailRegionPx.height())
                        .arg(result.output.error));
            const auto reading = model.ReadingText(stamp.timestampMs, stamp.frameSeq);
            const auto words = Candidates(result.output);
            const QJsonObject signature{{"reading", reading}, {"candidates", words}};
            const auto bytes = QJsonDocument(signature).toJson(QJsonDocument::Compact);
            fingerprints.append(QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()));
            if (pass == 1) {
                frame.evidence["admission"] = verdict == AdmitVerdict::kAccepted ? "accepted"
                                            : verdict == AdmitVerdict::kPending  ? "readingOnly"
                                                                                 : "empty";
                frame.evidence["candidates"] = words;
                frame.evidence["reading"] = reading;
                frame.evidence["treeDigest"] = QString::fromLatin1(result.sourcePixelDigest.toHex());
                frame.words = model.SceneWords(stamp.timestampMs, stamp.frameSeq);
                frame.outlines = model.SceneInkOutlines(stamp.timestampMs, stamp.frameSeq);
            }
        }
        frame.evidence["workerMs"] = measurements;
        frame.evidence["outputDigests"] = fingerprints;
    }

    QJsonObject Close() override
    {
        worker_.reset();
        const auto deadline = Clock::now() + 15s;
        for (;;) {
            bool done = false;
            {
                const std::lock_guard lock(box_->mutex);
                done = !box_->retirements.isEmpty();
                for (const auto& receipt : box_->retirements) {
                    Require(receipt && receipt->Poll() != AsyncCleanup::Status::Failed,
                            "GPU cleanup failed.");
                    done &= receipt->Poll() == AsyncCleanup::Status::Completed;
                }
            }
            if (done) break;
            Require(Clock::now() < deadline, "No completed TensorRT retirement receipt.");
            std::this_thread::sleep_for(5ms);
        }
        device_["detail"] = detail_;
        return device_;
    }

private:
    RecognitionResult Submit(const QImage& image, const Upload& upload)
    {
        const auto deadline = Clock::now() + (prepare_ ? 600s : 60s);
        do {
            auto input = pool_.Capture(upload.pixels, image.bytesPerLine(), image.width(), image.height(),
                                       upload.stream, epoch_, ++sequence_, 1);
            Require(bool(input), "The analysis pool did not accept the fixture.");
            Check(cudaStreamSynchronize(upload.stream));
            SourceStamp stamp;
            stamp.sourceEpoch = epoch_;
            stamp.geometryGeneration = 1;
            stamp.frameSeq = sequence_;
            stamp.timestampMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    Clock::now().time_since_epoch()).count();
            stamp.viewportWidth = image.width();
            stamp.viewportHeight = image.height();
            stamp.viewTransform = {0, 0, 1, 1, 0, 0, 1, 1, true};
            stamp.liveCameraCapture = false;
            stamp.immutableSelectedInput = true;
            const auto id = worker_->SubmitDevice(stamp, std::move(input));
            Require(id != 0, "The recognition worker refused the input.");
            std::unique_lock lock(box_->mutex);
            Require(box_->ready.wait_until(lock, deadline, [&] { return box_->result.has_value(); }),
                    "Timed out waiting for a GPU read.");
            auto result = std::move(*box_->result);
            box_->result.reset();
            const auto backend = box_->backend;
            lock.unlock();
            Require(result.jobId == id && result.stamp.frameSeq == sequence_, "Unexpected completion.");
            if (result.output.backendPreparing && !result.output.ok) {
                std::this_thread::sleep_for(20ms);
                continue;
            }
            Require(result.output.ok && !result.output.cancelled && !result.output.inputFault,
                    result.output.error + "\n" + backend.detail);
            Require(backend.usesGpu && backend.name == "PaddleOCR / TensorRT CUDA [BF16 / BF16]" &&
                    backend.detail.contains("recognizer batch=8.") &&
                    backend.detail.contains("Selected detector=medium/BF16-linear; selected recognizer=medium;"),
                    "Medium BF16 on both roles at batch 8 is required.\n" + backend.detail);
            if (!prepare_) {
                Require(backend.detail.contains("detectorPlanCache=loaded;") &&
                        backend.detail.contains("recognizerPlanCache=loaded;"), "The benchmark requires warm plans.");
            }
            if (detail_.isEmpty()) detail_ = backend.detail;
            Require(detail_ == backend.detail, "The backend changed during measurement.");
            Require(result.deviceInput && result.reference.IsValid() && result.reference.resident &&
                    result.reference.luma.isNull() && result.reference.integral.isEmpty() &&
                    result.sourcePixelDigestKind == RecognitionResult::DigestKind::GpuTreeSha256V1 &&
                    result.sourcePixelDigest.size() == 32, "The reference did not stay on the GPU.");
            return result;
        } while (Clock::now() < deadline);
        throw std::runtime_error("GPU engine initialization timed out.");
    }

    const bool prepare_;
    QJsonObject device_;
    QString detail_;
    std::uint64_t epoch_{}, sequence_{};
    AnalysisPool pool_;
    const std::shared_ptr<Mailbox> box_ = std::make_shared<Mailbox>();
    std::unique_ptr<RecognitionScheduler> worker_;
};

} // namespace

std::unique_ptr<Reader> OpenGpuReader(bool prepare)
{
    return std::make_unique<GpuReader>(prepare);
}

} // namespace okuflow::uct::bench
