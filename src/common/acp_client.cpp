#include "okuflow/common/acp_client.hpp"

#include "okuflow/common/voice_message.hpp"
#include "okuflow/common/claude_adapter.hpp"
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPromise>
#include <QStandardPaths>
#include <QThreadPool>
#include <QUuid>
#include <QSet>
#include <algorithm>
#include <utility>

namespace okuflow {
namespace {
constexpr qsizetype kMaxLine = 4 * 1024 * 1024;
// A 90 s, 48 kHz WAV plus a 2 MiB JPEG and text, after base64 encoding.
constexpr qsizetype kMaxPrompt = 16 * 1024 * 1024;
constexpr qsizetype kMaxAnswer = 128 * 1024;
const QString kProtocolError = QStringLiteral("Invalid ACP response.");
const QString kModelError = QStringLiteral("This model or effort is unavailable. Choose another option.");

// Only a model selector is eligible. Never map an agent's permission or
// execution mode selector onto the model picker.
struct Models {
    QString option, current;
    QJsonArray items;
};

bool HasChoice(const QJsonArray& options,const QString& id)
{
    return std::any_of(options.constBegin(),options.constEnd(),[&](const QJsonValue& value) {
        return value.toObject().value("id")==id;
    });
}

Models ReadOptions(const QJsonObject& result, bool effort)
{
    Models models;
    QSet<QString> ids;
    const auto add=[&](const QJsonValue& value, const char* key) {
        const auto item=value.toObject();
        const auto id=item.value(key).toString();
        if (id.trimmed().isEmpty() || id.size()>512 || id.contains(QChar::Null) ||
            id.simplified()!=id || ids.contains(id) || ids.size()>=512) return;
        ids.insert(id);
        const auto name=item.value("name").toString().remove(QChar::Null).simplified().left(160);
        models.items.append(QJsonObject{{"id",id},{"displayName",name.isEmpty()?id:name}});
    };
    for (const auto& value : result.value("configOptions").toArray()) {
        const auto option=value.toObject();
        const auto id=option.value("id").toString();
        const auto category=option.value("category").toString();
        const bool match=effort ? (category=="thought_level" ||
            (category.isEmpty() && (id=="reasoning_effort" || id=="thought_level"))) :
            (category=="model" || (category.isEmpty() && id=="model"));
        if (option.value("type")!="select" || id.isEmpty() || id.size()>256 || !match) continue;
        models.option=id;
        models.current=option.value("currentValue").toString();
        for (const auto& entry : option.value("options").toArray()) {
            const auto group=entry.toObject().value("options");
            if (group.isArray()) {
                for (const auto& member : group.toArray()) add(member,"value");
            } else add(entry,"value");
        }
        if (!ids.contains(models.current)) models.current.clear();
        return models;
    }
    if (effort) return {};
    // Several v1 adapters still use the older models extension.
    const auto legacy=result.value("models").toObject();
    models.current=legacy.value("currentModelId").toString();
    for (const auto& entry : legacy.value("availableModels").toArray()) add(entry,"modelId");
    if (!ids.contains(models.current)) models.current.clear();
    return models;
}
}

AcpClient::AcpClient(QObject* parent) : QObject(parent)
{
    permissionTimeout_.setSingleShot(true);
    connect(&permissionTimeout_, &QTimer::timeout, this, [this] {
        ResolvePermission(permission_.value("approvalId").toString(), false);
    });
    timeout_.setSingleShot(true);
    connect(&timeout_, &QTimer::timeout, this, [this] { Finish("ACP agent timed out."); });
}

AcpClient::~AcpClient()
{
    completion_ = {};
    toolScope_ = {};
    Close();
    // Shutdown may precede the next event loop iteration.
    for (auto* child : findChildren<QProcess*>(Qt::FindDirectChildrenOnly)) {
        if (child->state() != QProcess::NotRunning) {
            child->kill();
            child->waitForFinished(500);
        }
    }
}

bool AcpClient::Submit(const AcpConnection& connection, QString prompt, QByteArray jpeg,
                       std::function<void(QString)> delta, Completion done, QByteArray wav)
{
    if ((!wav.isEmpty() && !voice::Valid(wav)) || Busy() || !done || prompt.trimmed().isEmpty() || prompt.size() > kMaxAnswer ||
        jpeg.size() > 2 * 1024 * 1024 || connection.arguments.size() > 64) return false;
    if (child_ && !(connection == connection_)) Close();
    completion_ = std::move(done);
    delta_ = std::move(delta);
    prompt_ = std::move(prompt);
    jpeg_ = std::move(jpeg);
    wav_ = std::move(wav);
    text_.clear();
    if (child_) SelectModel();
    else Launch(connection);
    return true;
}

bool AcpClient::DiscoverModels(const QString& executable, const QStringList& arguments, Completion done)
{
    if (Busy() || !done || arguments.size()>64) return false;
    Close();
    discovering_=true;
    completion_=std::move(done);
    Launch({executable,arguments,{},{},{}});
    return true;
}

void AcpClient::Launch(const AcpConnection& connection)
{
    connection_ = connection;
    auto executable = connection.executable.trimmed();
    if (QFileInfo(executable).fileName() == executable && !executable.isEmpty()) {
        if (!executable.endsWith(".exe", Qt::CaseInsensitive)) executable += ".exe";
        executable = QStandardPaths::findExecutable(executable);
    }
    const QFileInfo file(executable);
    if (!file.isAbsolute() || !file.isFile() || file.suffix().compare("exe", Qt::CaseInsensitive) ||
        executable.contains(QChar::Null) || executable.startsWith("//") || executable.startsWith("\\\\")) {
        Finish("Choose a local ACP executable in AI Settings."); return;
    }
    for (const auto& argument : connection.arguments) {
        if (argument.contains(QChar::Null) || argument.size() > 4096) {
            Finish("Invalid ACP argument."); return;
        }
    }
    if ((!connection.bridge.isEmpty() || !connection.instance.isEmpty()) &&
        (connection.instance.isEmpty() || !QFileInfo(connection.bridge).isAbsolute() ||
         !QFileInfo(connection.bridge).isFile())) {
        Finish("OkuFlow MCP bridge unavailable."); return;
    }
    const auto program=file.absoluteFilePath();
    if (!claude::IsManaged(program)) {
        StartProcess(program);
        return;
    }
    // Re-check a managed adapter on every new process, including discovery
    // and transcription. Never hash a large executable on the GUI thread.
    const auto generation=++launchGeneration_;
    auto* check=new QFutureWatcher<claude::VerifiedLaunch>(this);
    connect(check,&QFutureWatcher<claude::VerifiedLaunch>::finished,this,[this,check,generation,program] {
        check->deleteLater();
        if (generation!=launchGeneration_ || !Busy()) return;
        const auto launch=check->result();
        if (!launch.imageLock) { Finish("ACP agent unavailable. Check its command and sign-in."); return; }
        verifiedAdapter_=launch.imageLock;
        StartProcess(program,launch.code);
    });
    QPromise<claude::VerifiedLaunch> promise;
    check->setFuture(promise.future());
    timeout_.start(30000);
    QThreadPool::globalInstance()->start([program,root=claude::AdapterRoot(),result=std::move(promise)]() mutable {
        result.start();
        result.addResult(claude::Verify(root,program));
        result.finish();
    });
}

void AcpClient::StartProcess(const QString& executable,const QString& claudeCode)
{
    workspace_ = std::make_unique<QTemporaryDir>();
    if (!workspace_->isValid()) { Finish("ACP working directory unavailable."); return; }
    auto* child = child_ = new QProcess(this);
    child->setWorkingDirectory(workspace_->path());
    child->setStandardErrorFile(QProcess::nullDevice());
    auto env = QProcessEnvironment::systemEnvironment();
    for (const auto& key : env.keys())
        if (key.startsWith("OKUFLOW_", Qt::CaseInsensitive)) env.remove(key);
    if (!claudeCode.isEmpty()) {
        env.insert("CLAUDE_CODE_EXECUTABLE",claudeCode);
        env.insert("CLAUDE_AGENT_ACP_PROTOCOL","v1");
    }
    child->setProcessEnvironment(env);
    connect(child, &QProcess::started, this, [this] {
        Request(Stage::Initialize, "initialize", {{"protocolVersion", 1}, {"clientCapabilities", QJsonObject{}},
            {"clientInfo", QJsonObject{{"name", "okuflow"}, {"version", "1"}}}});
    });
    connect(child, &QProcess::readyReadStandardOutput, this, &AcpClient::Read);
    connect(child, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        Finish("ACP agent unavailable. Check its command and sign-in.");
    });
    connect(child, &QProcess::finished, this, [this] { Finish("ACP agent disconnected."); });
    timeout_.start(30000);
    child->start(executable, connection_.arguments);
}

void AcpClient::SelectModel()
{
    if (discovering_) { Finish(); return; }
    const auto& requested=connection_.model;
    if (requested.isEmpty()) { SelectEffort(); return; }
    if (!HasChoice(models_,requested)) { Finish(kModelError); return; }
    if (requested==currentModel_) { SelectEffort(); return; }
    if (modelOption_.isEmpty())
        Request(Stage::SetLegacyModel,"session/set_model",{{"sessionId",session_},{"modelId",requested}});
    else
        Request(Stage::SetModel,"session/set_config_option",
            {{"sessionId",session_},{"configId",modelOption_},{"value",requested}});
}

void AcpClient::SelectEffort()
{
    const auto& requested=connection_.effort;
    if (requested.isEmpty()) { Prompt(); return; }
    if (effortOption_.isEmpty() || !HasChoice(efforts_,requested)) {
        Finish(kModelError);
        return;
    }
    if (requested==currentEffort_) { Prompt(); return; }
    Request(Stage::SetEffort,"session/set_config_option",
            {{"sessionId",session_},{"configId",effortOption_},{"value",requested}});
}

void AcpClient::UpdateOptions(const QJsonObject& result)
{
    const auto models=ReadOptions(result,false);
    const auto efforts=ReadOptions(result,true);
    // A legacy model extension can coexist with modern reasoning options.
    if (stage_==Stage::Session || stage_==Stage::Options || !models.option.isEmpty() ||
        !modelOption_.isEmpty() || result.contains("models")) {
        models_=models.items;
        currentModel_=models.current;
        modelOption_=models.option;
    }
    efforts_=efforts.items;
    currentEffort_=efforts.current;
    effortOption_=efforts.option;
    if (modelList_) modelList_(models_,currentModel_,efforts_,currentEffort_);
}

void AcpClient::Send(QJsonObject message)
{
    message.insert("jsonrpc", "2.0");
    const auto bytes = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    if (!child_ || bytes.size() > kMaxPrompt || child_->bytesToWrite() > kMaxPrompt - bytes.size() ||
        child_->write(bytes) != bytes.size()) Finish(kProtocolError);
}

void AcpClient::Request(Stage stage, const QString& method, const QJsonObject& params)
{
    stage_ = stage;
    if (stage==Stage::Prompt) {
        promptDeadline_=QDeadlineTimer(300000,Qt::PreciseTimer);
        PromptProgress();
    } else timeout_.start(30000);
    Send({{"id", ++requestId_}, {"method", method}, {"params", params}});
}

void AcpClient::PromptProgress()
{
    if (stage_==Stage::Prompt)
        timeout_.start(int(std::clamp<qint64>(promptDeadline_.remainingTime(),1,180000)));
}

void AcpClient::Prompt()
{
    QJsonArray blocks{QJsonObject{{"type","text"},{"text",prompt_}}};
    if (!jpeg_.isEmpty()) {
        if (!images_) { Finish("This ACP agent does not support images."); return; }
        blocks.append(QJsonObject{{"type","image"},{"mimeType","image/jpeg"},
                                  {"data",QString::fromLatin1(jpeg_.toBase64())}});
    }
    if (!wav_.isEmpty()) {
        if (!audio_) { Finish("Audio input is unavailable."); return; }
        blocks.append(QJsonObject{{"type","audio"},{"mimeType","audio/wav"},
                                  {"data",QString::fromLatin1(wav_.toBase64())}});
        wav_.clear();
    }
    prompt_.clear();
    jpeg_.clear();
    if (toolScope_ && !bridgeSession_.isEmpty()) toolScope_(bridgeSession_,true);
    Request(Stage::Prompt, "session/prompt", {{"sessionId",session_},{"prompt",blocks}});
}

void AcpClient::Read()
{
    auto* const source = child_;
    if (!source) return;
    int slices = 0;
    while (child_ == source && source->bytesAvailable() > 0) {
        if (++slices > 4) {
            QTimer::singleShot(0, source, [this,source] { if (source == child_) Read(); });
            return;
        }
        buffer_.append(source->read(65536));
        for (;;) {
            const auto end = buffer_.indexOf('\n');
            if (end < 0) break;
            auto line = buffer_.left(end).trimmed();
            buffer_.remove(0, end + 1);
            if (line.isEmpty()) continue;
            if (line.size() > kMaxLine) { Finish(kProtocolError); return; }
            Handle(QJsonDocument::fromJson(line).object());
            if (child_ != source) return;
        }
        if (buffer_.size() > kMaxLine) { Finish(kProtocolError); return; }
    }
}

QJsonObject AcpClient::PendingPermission() const
{
    if (permission_.isEmpty()) return {};
    auto record = permission_;
    record.insert("expiresInMs",permissionDeadline_.remainingTime());
    return record;
}

bool AcpClient::ResolvePermission(const QString& token, bool allow)
{
    if (token.isEmpty() || permission_.value("approvalId") != token) return false;
    const bool accepted = allow && !permissionDeadline_.hasExpired() && !promptDeadline_.hasExpired();
    PromptProgress();
    permissionTimeout_.stop();
    permission_ = {};
    const auto id = std::exchange(permissionRequestId_, {});
    const auto option = std::exchange(allowOnce_, {});
    const auto outcome = accepted ? QJsonObject{{"outcome","selected"},{"optionId",option}}
                                  : QJsonObject{{"outcome","cancelled"}};
    Send({{"id",id},{"result",QJsonObject{{"outcome",outcome}}}});
    return true;
}

void AcpClient::Handle(const QJsonObject& message)
{
    if (message["jsonrpc"] != "2.0") { Finish(kProtocolError); return; }
    const auto id = message.value("id");
    const auto method = message.value("method").toString();
    if (!method.isEmpty()) {
        const auto params = message["params"].toObject();
        if (!id.isUndefined()) {
            if (!id.isDouble() && !id.isString()) { Finish(kProtocolError); return; }
            // ACP permissions are separate from the native, per-peer MCP grants.
            if (method == "session/request_permission") {
                // Only opt-in Send sessions can ask. Never infer authority from a
                // name supplied by the agent or present it as a native tool.
                const auto call = params["toolCall"].toObject();
                const auto options = params["options"].toArray();
                QSet<QString> ids;
                QString once;
                bool valid = options.size() <= 16;
                for (const auto& entry : options) {
                    if (!valid) break;
                    const auto option = entry.toObject();
                    const auto key = option["optionId"].toString();
                    if (key.isEmpty() || key.size() > 256 || ids.contains(key)) { valid = false; break; }
                    ids.insert(key);
                    if (option["kind"] == "allow_once") {
                        if (!once.isEmpty()) { valid = false; break; }
                        once = key;
                    }
                }
                const auto title = call["title"].toString().trimmed();
                const auto kind = call.contains("kind") ? call["kind"].toString() : QStringLiteral("other");
                if (kind == "other" && !connection_.bridge.isEmpty() && stage_ == Stage::Prompt && params["sessionId"] == session_ &&
                    permission_.isEmpty() && valid && !once.isEmpty() && !title.isEmpty() && title.size() <= 240 &&
                    !call["toolCallId"].toString().isEmpty() && call.contains("rawInput") &&
                    !call["rawInput"].isNull() && QJsonDocument(call).toJson(QJsonDocument::Indented).size() <= 16000) {
                    permissionRequestId_ = id;
                    allowOnce_ = once;
                    permission_ = {{"approvalId","acp-" + QUuid::createUuid().toString(QUuid::Id128)},
                        {"kind","acp"},{"tool","ACP"},{"targetDisplay",title},{"arguments",call}};
                    permissionDeadline_ = QDeadlineTimer(60000,Qt::PreciseTimer);
                    PromptProgress();
                    permissionTimeout_.start(60000);
                } else {
                    Send({{"id", id}, {"result", QJsonObject{{"outcome", QJsonObject{{"outcome","cancelled"}}}}}});
                }
            } else {
                Send({{"id",id},{"error",QJsonObject{{"code",-32601},{"message","Method not found"}}}});
            }
            return;
        }
        if (method != "session/update" || session_.isEmpty() || params["sessionId"] != session_) return;
        const auto update = params["update"].toObject();
        if (update["sessionUpdate"]=="config_option_update") {
            UpdateOptions(update);
            return;
        }
        if (stage_ != Stage::Prompt) return;
        if (update["sessionUpdate"]=="tool_call" || update["sessionUpdate"]=="tool_call_update") PromptProgress();
        const auto content = update["content"].toObject();
        if (update["sessionUpdate"] != "agent_message_chunk" || content["type"] != "text") return;
        const auto chunk = content["text"].toString();
        if (chunk.size() > kMaxAnswer - text_.size()) { Finish(kProtocolError); return; }
        if (!chunk.isEmpty()) PromptProgress();
        text_ += chunk;
        if (delta_ && !chunk.isEmpty()) delta_(chunk);
        return;
    }
    if (!Busy() || !permission_.isEmpty() || id != QJsonValue(requestId_)) { Finish(kProtocolError); return; }
    if (message.contains("error")) {
        if (stage_==Stage::SetModel || stage_==Stage::SetLegacyModel || stage_==Stage::SetEffort) {
            Finish(kModelError);
            return;
        }
        Finish(message["error"].toObject()["code"].toInt() == -32000 ?
            "Sign in to the ACP agent outside OkuFlow first." : "ACP request failed. Check agent settings and sign-in.");
        return;
    }
    if (!message["result"].isObject()) { Finish(kProtocolError); return; }
    const auto result = message["result"].toObject();
    if (stage_ == Stage::Initialize) {
        if (result["protocolVersion"] != 1) { Finish("This agent must support ACP version 1."); return; }
        const auto modes = result["agentCapabilities"].toObject()["promptCapabilities"].toObject();
        images_ = modes["image"].toBool();
        audio_ = modes["audio"].toBool();
        if (!wav_.isEmpty() && !audio_) { Finish("Audio input is unavailable."); return; }
        if (discovering_ && result["agentCapabilities"].toObject()["sessionCapabilities"].toObject()["options"].isObject()) {
            Request(Stage::Options,"session/options",{{"cwd",workspace_->path()}});
            return;
        }
        QJsonArray servers;
        if (!connection_.bridge.isEmpty()) {
            bridgeSession_=QUuid::createUuid().toString(QUuid::Id128);
            if (toolScope_) toolScope_(bridgeSession_,false);
            const QJsonObject binding{{"name","OKUFLOW_ACP_SESSION"},{"value",bridgeSession_}};
            servers.append(QJsonObject{{"name","okuflow"}, {"command",connection_.bridge},
                {"args",QJsonArray{"--instance",connection_.instance}}, {"env",QJsonArray{binding}}});
        }
        Request(Stage::Session, "session/new", {{"cwd",workspace_->path()}, {"mcpServers",servers}});
    } else if (stage_ == Stage::Session || stage_ == Stage::Options) {
        if (stage_ == Stage::Session) {
            session_ = result["sessionId"].toString();
            if (session_.trimmed().isEmpty() || session_.size() > 1024) { Finish(kProtocolError); return; }
        }
        UpdateOptions(result);
        if (Busy()) SelectModel();
    } else if (stage_ == Stage::SetModel || stage_ == Stage::SetLegacyModel) {
        // A config_option_update notification can arrive before this reply.
        // Never interpret a missing config response as a legacy success.
        if (stage_==Stage::SetModel) {
            UpdateOptions(result);
            if (modelOption_.isEmpty() || currentModel_!=connection_.model) { Finish(kModelError); return; }
        } else {
            currentModel_=connection_.model;
            if (modelList_) modelList_(models_,currentModel_,efforts_,currentEffort_);
        }
        if (Busy()) SelectEffort();
    } else if (stage_ == Stage::SetEffort) {
        UpdateOptions(result);
        if (effortOption_.isEmpty() || currentEffort_!=connection_.effort ||
            (!connection_.model.isEmpty() && currentModel_!=connection_.model)) { Finish(kModelError); return; }
        if (Busy()) Prompt();
    } else if (stage_ == Stage::Prompt) {
        const auto reason = result["stopReason"].toString();
        if (reason == "cancelled") Finish({}, true);
        else if (reason != "end_turn" || text_.trimmed().isEmpty()) Finish("ACP agent returned no complete answer.");
        else Finish();
    } else Finish(kProtocolError);
}

void AcpClient::Finish(QString error, bool canceled)
{
    auto done = std::exchange(completion_, {});
    timeout_.stop();
    permissionTimeout_.stop();
    permission_ = {};
    permissionRequestId_ = {};
    allowOnce_.clear();
    stage_ = Stage::Idle;
    delta_ = {};
    prompt_.clear();
    jpeg_.clear();
    wav_.clear();
    auto text = std::exchange(text_, {});
    const bool discovery=std::exchange(discovering_,false);
    if (discovery || canceled || !error.isEmpty()) { text.clear(); Close(); }
    else if (toolScope_ && !bridgeSession_.isEmpty()) toolScope_(bridgeSession_,false);
    if (done) done(std::move(text), std::move(error), canceled);
}

void AcpClient::Cancel()
{
    if (!Busy()) return;
    // A cancel is best effort. If a large prompt is still queued, close the
    // session without flushing it or replacing cancellation with a write error.
    if (stage_ == Stage::Prompt && child_) {
        if (child_->bytesToWrite()) {
            child_->disconnect(this);
            child_->kill();
        } else {
            const auto notify = [this](QJsonObject message) {
                message.insert("jsonrpc", "2.0");
                child_->write(QJsonDocument(message).toJson(QJsonDocument::Compact)+'\n');
            };
            if (!permission_.isEmpty()) {
                const QJsonObject denied{{"outcome","cancelled"}};
                notify({{"id",permissionRequestId_},{"result",QJsonObject{{"outcome",denied}}}});
            }
            notify({{"method","session/cancel"},{"params",QJsonObject{{"sessionId",session_}}}});
        }
    }
    Finish({}, true);
}

void AcpClient::Reset()
{
    Cancel();
    Close();
}

void AcpClient::Close()
{
    ++launchGeneration_;
    verifiedAdapter_.reset();
    timeout_.stop();
    buffer_.clear();
    session_.clear();
    currentModel_.clear();
    modelOption_.clear();
    models_={};
    currentEffort_.clear();
    effortOption_.clear();
    efforts_={};
    if (!std::exchange(bridgeSession_,{}).isEmpty() && toolScope_) toolScope_({},false);
    if (auto* child = std::exchange(child_, nullptr)) {
        child->disconnect(this);
        // A detached cleanup handler keeps the working folder until the agent exits.
        auto workspace = std::shared_ptr<QTemporaryDir>(std::move(workspace_));
        if (child->state() != QProcess::NotRunning) {
            connect(child, &QProcess::finished, child, [child, workspace] { child->deleteLater(); });
            connect(child, &QProcess::errorOccurred, child, [child](QProcess::ProcessError error) {
                if (error == QProcess::FailedToStart) child->deleteLater();
            });
            child->closeWriteChannel();
            QTimer::singleShot(500, child, [child] { if (child->state() != QProcess::NotRunning) child->kill(); });
        } else child->deleteLater();
    }
}
} // namespace okuflow
