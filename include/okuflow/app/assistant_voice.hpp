#pragma once
#include <QAudioFormat>
#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <functional>

class QAudioSink;
class QAudioSource;
class QIODevice;
namespace okuflow {
class AssistantChatView;
namespace agent { class NativeControlFixture; }

// One transient voice draft shared by the two Assistant composers. Neither
// the input nor the player is opened until a user activates its button.
class AssistantVoice final : public QObject {
public:
    explicit AssistantVoice(std::function<void()> changed);
    ~AssistantVoice() override;
    void Toggle(AssistantChatView* view);
    void Clear();
    void Suspend();
    bool Recording() const { return input_ != nullptr; }
    bool Attached() const { return !wav_.isEmpty(); }
    bool Playing() const { return sink_ != nullptr; }
    int Seconds() const;
    const QString& Error() const { return error_; }
    QByteArray Prepare();
    void RestoreDraft(const QByteArray& wav);
    void Submitted(QByteArray wav);
    void Completed(bool unsupported);
protected:
    bool eventFilter(QObject* object,QEvent* event) override;
private:
    friend class agent::NativeControlFixture;
    void Start(AssistantChatView* view);
    void Listen(QIODevice* input, AssistantChatView* view);
    void Drain();
    void StopInput();
    void StopOutput();
    void Finish();
    void Preview();
    void Fail();
    std::function<void()> changed_;
    QPointer<AssistantChatView> origin_;
    QAudioSource* source_{};
    QAudioSink* sink_{};
    QIODevice* input_{};
    QAudioFormat format_;
    QTimer pulse_;
    QElapsedTimer clock_;
    int elapsed_{};
    QByteArray pcm_,wav_,submitted_;
    QString error_;
};
} // namespace okuflow
