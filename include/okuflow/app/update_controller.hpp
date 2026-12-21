#pragma once

#if defined(_WIN32) || defined(Q_MOC_RUN)

#include "okuflow/app/app_update.hpp"

#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVersionNumber>

#include <optional>

QT_BEGIN_NAMESPACE
class QProcess;
class QTimer;
QT_END_NAMESPACE

namespace okuflow {

// Owns update detection for the MSI-installed copy and the hand-off to the
// temporary launcher helper. It never installs anything itself.
class UpdateController : public QObject {
    Q_OBJECT
public:
    enum class State { Unsupported, Idle, Checking, UpToDate, Available, Failed };

    explicit UpdateController(std::optional<app_update::InstalledCopy> installed,
                              QObject* parent = nullptr);
    ~UpdateController() override;

    State state() const { return state_; }
    QVersionNumber availableVersion() const { return available_; }
    // Diagnostic detail of the last failed check (WinGet exit code or reason).
    QString failureDetail() const { return failure_; }
    const std::optional<app_update::InstalledCopy>& installed() const { return installed_; }

    // Daily checks while enabled; the first one waits for start-up to settle.
    void SetAutomaticChecks(bool enabled, int firstDelayMs = 60 * 1000);
    void CheckNow();

    // Copies the launcher to a private temporary folder and starts its update
    // mode, which waits for this process to exit. The caller then quits.
    bool LaunchUpdate(const QString& language, const QString& logFile, QString* error);

    // Removes helper copies left by earlier updates (best effort).
    static void RemoveStaleHelperCopies();

    // Tests replace `winget search` with another command printing its output.
    void SetSearchCommandForTesting(const QString& program, const QStringList& arguments);

signals:
    void StateChanged();

private:
    void Finish(State state, const QVersionNumber& version = {}, const QString& failure = {});
    void OnSearchFinished(int exitCode);

    std::optional<app_update::InstalledCopy> installed_;
    State state_{State::Unsupported};
    QVersionNumber available_;
    QString failure_;
    QTimer* dailyTimer_{};
    QTimer* firstCheckTimer_{};
    QPointer<QProcess> search_;
    QTimer* searchDeadline_{};
    QString searchProgram_;
    QStringList searchArguments_;
};

} // namespace okuflow

#endif // defined(_WIN32) || defined(Q_MOC_RUN)
