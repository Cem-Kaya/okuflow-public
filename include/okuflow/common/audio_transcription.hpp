#pragma once

#include "okuflow/common/assistant_provider.hpp"
#include <QAudioDecoder>
#include <QCryptographicHash>
#include <QFile>
#include <QTimer>
#include "okuflow/common/acp_client.hpp"
#include "okuflow/common/codex_app_server_client.hpp"

namespace okuflow {

// One user-approved job. No image, conversation, workspace, or MCP configuration
// crosses this interface. The input stays local and only audio is decoded.
class AudioTranscription final : public QObject {
    Q_OBJECT
public:
    struct Provider {
        AssistantProvider id{AssistantProvider::Unsupported};
        QString executable;
        QStringList arguments;
        QString model;
        QString effort;
    };
    explicit AudioTranscription(Provider provider, QObject* parent = nullptr);
    ~AudioTranscription() override;
    struct Checkpoint {
        qint64 samples{};
        QByteArray digest;
    };
    void StartFile(const QString& path, Checkpoint resume);
    void StartFile(const QString& path) { StartFile(path,{}); }
    Checkpoint CompletedAudio() const { return completed_; }
    void StartVoice(QByteArray wav);
    void Cancel();
signals:
    void Segment(qint64 fromMs, qint64 toMs, const QString& text);
    void Finished(const QString& error, bool canceled);
private:
    void Pump();
    void Send(QByteArray wav);
    void Accept(QString text, QString error, bool canceled);
    void Finish(const QString& error, bool canceled = false);

    Provider provider_;
    QFile file_;
    QAudioDecoder decoder_;
    QTimer decodeDeadline_;
    AcpClient acp_;
    CodexAppServerClient codex_;
    QByteArray pcm_;
    QCryptographicHash audioHash_{QCryptographicHash::Sha256};
    Checkpoint completed_;
    qint64 samples_{}, endSample_{};
    bool started_{}, ended_{}, waiting_{}, done_{}, voiceOnly_{};
};
} // namespace okuflow
