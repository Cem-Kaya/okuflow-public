#ifdef _WIN32
#include "okuflow/app/assistant_voice.hpp"
#include "okuflow/common/voice_message.hpp"
#include "okuflow/ui/assistant_chat_view.hpp"
#include <QApplication>
#include <QAudioDevice>
#include <QAudioSink>
#include <QAudioSource>
#include <QBuffer>
#include <QMediaDevices>
#include <algorithm>
#include <utility>

namespace okuflow {
AssistantVoice::AssistantVoice(std::function<void()> changed) : changed_(std::move(changed))
{
    pulse_.setInterval(100);
    connect(&pulse_, &QTimer::timeout, this, [this] {
        if (!Recording()) return;
        Drain();
        if (!Recording()) return;
        const int now = int(clock_.elapsed()/1000);
        if (now >= voice::Seconds) Finish();
        else if (elapsed_ != now) { elapsed_=now; changed_(); }
    });
    connect(qApp,&QGuiApplication::applicationStateChanged,this,[this](Qt::ApplicationState state) {
        if (state != Qt::ApplicationActive && (Recording() || Playing())) Suspend();
    });
}
AssistantVoice::~AssistantVoice()
{
    StopInput();
    StopOutput();
}
bool AssistantVoice::eventFilter(QObject* object,QEvent* event)
{
    if (object==origin_ && event->type()==QEvent::Hide && (Recording() || Playing())) Suspend();
    return false;
}
int AssistantVoice::Seconds() const
{
    if (Recording()) return elapsed_;
    if (!Attached()) return 0;
    const int bytes = format_.sampleRate()*2;
    return int((wav_.size()-voice::Header+bytes-1)/bytes);
}
void AssistantVoice::Toggle(AssistantChatView* view)
{
    if (Recording()) { Drain(); if (Recording()) Finish(); }
    else if (Playing()) { StopOutput(); changed_(); }
    else if (Attached()) {
        origin_=view;
        view->installEventFilter(this);
        Preview();
    } else Start(view);
}
void AssistantVoice::Start(AssistantChatView* view)
{
    error_.clear();
    const auto device=QMediaDevices::defaultAudioInput();
    if (device.isNull()) { Fail(); return; }
    format_.setChannelCount(1);
    format_.setSampleFormat(QAudioFormat::Int16);
    for (int rate : {16000,48000,44100}) {
        format_.setSampleRate(rate);
        if (device.isFormatSupported(format_)) break;
    }
    if (!device.isFormatSupported(format_)) { Fail(); return; }
    source_=new QAudioSource(device,format_,this);
    auto* input=source_->start();
    if (!input || source_->error()!=QtAudio::NoError) { Fail(); return; }
    connect(source_,&QAudioSource::stateChanged,this,[this,current=QPointer(source_)](QtAudio::State state) {
        if (current && current==source_ && state==QtAudio::StoppedState) Fail();
    },Qt::QueuedConnection);
    Listen(input,view);
}
void AssistantVoice::Listen(QIODevice* input,AssistantChatView* view)
{
    input_=input;
    origin_=view;
    view->installEventFilter(this);
    elapsed_=0;
    clock_.start();
    connect(input_,&QIODevice::readyRead,this,&AssistantVoice::Drain);
    pulse_.start();
    changed_();
}
void AssistantVoice::Drain()
{
    if (!input_) return;
    const auto room=voice::Seconds*format_.sampleRate()*2-pcm_.size();
    const auto count=std::min<qint64>(room,input_->bytesAvailable());
    if (count>0) pcm_+=input_->read(count);
    if (pcm_.size()>=voice::Seconds*format_.sampleRate()*2) Finish();
}
void AssistantVoice::Suspend()
{
    if (Recording()) {
        Drain();
        if (Recording()) Finish();
    } else if (Playing()) {
        StopOutput();
        changed_();
    }
}
void AssistantVoice::StopInput()
{
    pulse_.stop();
    if (origin_) origin_->removeEventFilter(this);
    origin_.clear();
    if (input_) input_->disconnect(this);
    input_=nullptr;
    if (auto* source=std::exchange(source_,nullptr)) {
        source->disconnect(this);
        source->reset();
        source->deleteLater();
    }
    pcm_.clear();
}
void AssistantVoice::Finish()
{
    if (source_ && source_->error()!=QtAudio::NoError) { Fail(); return; }
    if (pcm_.size()%2) pcm_.chop(1);
    wav_=voice::Wave(pcm_,format_.sampleRate());
    StopInput();
    if (wav_.isEmpty()) error_=QStringLiteral("Microphone unavailable.");
    changed_();
}
void AssistantVoice::Preview()
{
    error_.clear();
    const auto device=QMediaDevices::defaultAudioOutput();
    if (device.isNull() || !device.isFormatSupported(format_)) {
        StopOutput();
        error_=QStringLiteral("Cannot play voice message.");
        changed_();
        return;
    }
    sink_=new QAudioSink(device,format_,this);
    auto* audio=new QBuffer(sink_);
    audio->setData(wav_.mid(voice::Header));
    audio->open(QIODevice::ReadOnly);
    connect(sink_,&QAudioSink::stateChanged,this,[this,current=QPointer(sink_)](QtAudio::State state) {
        if (!current || current!=sink_ || (state!=QtAudio::IdleState && state!=QtAudio::StoppedState)) return;
        if (sink_->error()!=QtAudio::NoError) error_=QStringLiteral("Cannot play voice message.");
        StopOutput();
        changed_();
    },Qt::QueuedConnection);
    sink_->start(audio);
    if (sink_->error()!=QtAudio::NoError) { StopOutput(); error_=QStringLiteral("Cannot play voice message."); }
    changed_();
}
void AssistantVoice::StopOutput()
{
    if (origin_) origin_->removeEventFilter(this);
    origin_.clear();
    if (auto* sink=std::exchange(sink_,nullptr)) {
        sink->disconnect(this);
        sink->reset();
        sink->deleteLater();
    }
}
void AssistantVoice::Fail()
{
    StopInput();
    error_=QStringLiteral("Microphone unavailable.");
    changed_();
}
void AssistantVoice::Clear()
{
    StopInput();
    StopOutput();
    submitted_.clear();
    wav_.clear();
    error_.clear();
    changed_();
}
QByteArray AssistantVoice::Prepare()
{
    Suspend();
    return wav_;
}
void AssistantVoice::RestoreDraft(const QByteArray& wav)
{
    if (!voice::Valid(wav)) return;
    wav_=wav;
    changed_();
}
void AssistantVoice::Submitted(QByteArray wav)
{
    submitted_=std::move(wav);
    wav_.clear();
    error_.clear();
    changed_();
}
void AssistantVoice::Completed(bool unsupported)
{
    if (submitted_.isEmpty()) return;
    if (unsupported) {
        wav_=std::move(submitted_);
        error_=QStringLiteral("Audio input is unavailable.");
    }
    submitted_.clear();
    changed_();
}
} // namespace okuflow
#endif
