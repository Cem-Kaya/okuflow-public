#pragma once

#include <QJsonObject>
#include <QJsonArray>
#include <QDeadlineTimer>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <functional>
#include <memory>
#include <utility>

namespace okuflow {

struct AcpConnection {
    QString executable;
    QStringList arguments;
    QString bridge;
    QString instance;
    QString model;
    QString effort;
    bool operator==(const AcpConnection&) const = default;
};

// One local ACP v1 session. The agent owns its authentication and sandbox.
// The only host integration offered is OkuFlow's optional, separately leased MCP bridge.
class AcpClient final : public QObject {
public:
    explicit AcpClient(QObject* parent = nullptr);
    ~AcpClient() override;
    using Completion = std::function<void(QString text, QString error, bool canceled)>;
    bool Submit(const AcpConnection& connection, QString prompt, QByteArray jpeg,
                std::function<void(QString)> delta, Completion done, QByteArray wav = {});
    using ModelList = std::function<void(const QJsonArray&, const QString&, const QJsonArray&, const QString&)>;
    void SetModelListHandler(ModelList handler) { modelList_ = std::move(handler); }
    // Explicit discovery never receives a user message or an MCP bridge.
    bool DiscoverModels(const QString& executable, const QStringList& arguments, Completion done);
    bool Busy() const { return bool(completion_); }
    QJsonObject PendingPermission() const;
    bool ResolvePermission(const QString& token, bool allow);
    using ToolScope = std::function<void(const QString&,bool)>;
    void SetToolScope(ToolScope scope) { toolScope_ = std::move(scope); }
    void Cancel();
    void Reset();

private:
    enum class Stage { Idle, Initialize, Options, Session, SetModel, SetLegacyModel, SetEffort, Prompt };
    void Launch(const AcpConnection& connection);
    void StartProcess(const QString& executable,const QString& claudeCode={});
    void SelectModel();
    void SelectEffort();
    void UpdateOptions(const QJsonObject& result);
    void Send(QJsonObject message);
    void Request(Stage stage, const QString& method, const QJsonObject& params);
    void Prompt();
    void PromptProgress();
    void Read();
    void Handle(const QJsonObject& message);
    void Finish(QString error = {}, bool canceled = false);
    void Close();
    AcpConnection connection_;
    quint64 launchGeneration_{};
    std::shared_ptr<void> verifiedAdapter_;
    std::unique_ptr<QTemporaryDir> workspace_;
    QProcess* child_{};
    QTimer timeout_, permissionTimeout_;
    QDeadlineTimer permissionDeadline_,promptDeadline_;
    QJsonObject permission_;
    QJsonValue permissionRequestId_;
    QString allowOnce_;
    Stage stage_{Stage::Idle};
    qint64 requestId_{};
    bool images_{}, audio_{};
    QByteArray buffer_, jpeg_, wav_;
    QString session_, prompt_, text_;
    std::function<void(QString)> delta_;
    Completion completion_;
    ModelList modelList_;
    bool discovering_{};
    QString currentModel_, modelOption_;
    QJsonArray models_;
    QString currentEffort_, effortOption_;
    QJsonArray efforts_;
    ToolScope toolScope_;
    QString bridgeSession_;
};
} // namespace okuflow
