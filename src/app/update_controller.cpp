#ifdef _WIN32

#include "okuflow/app/update_controller.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QTimer>
#include <QUuid>

#include <windows.h>

#include <algorithm>

namespace okuflow {
namespace {
// A first WinGet run may refresh its source index before answering.
constexpr int kSearchTimeoutMs = 3 * 60 * 1000;
constexpr int kDailyMs = 24 * 60 * 60 * 1000;

// MSI records three parts while a catalog may add ".0"; trailing zeros do not
// make a version newer.
bool IsNewer(const QVersionNumber& candidate, const QVersionNumber& installed)
{
    return QVersionNumber::compare(candidate.normalized(), installed.normalized()) > 0;
}
} // namespace

UpdateController::UpdateController(std::optional<app_update::InstalledCopy> installed, QObject* parent)
    : QObject(parent)
    , installed_(std::move(installed))
    , state_(installed_ ? State::Idle : State::Unsupported)
{
    dailyTimer_ = new QTimer(this);
    dailyTimer_->setInterval(kDailyMs);
    connect(dailyTimer_, &QTimer::timeout, this, &UpdateController::CheckNow);
    firstCheckTimer_ = new QTimer(this);
    firstCheckTimer_->setSingleShot(true);
    connect(firstCheckTimer_, &QTimer::timeout, this, &UpdateController::CheckNow);
    searchDeadline_ = new QTimer(this);
    searchDeadline_->setSingleShot(true);
    connect(searchDeadline_, &QTimer::timeout, this, [this] {
        if (search_) {
            search_->disconnect(this);
            search_->kill();
            search_->deleteLater();
        }
        Finish(State::Failed, {}, QStringLiteral("timeout"));
    });
}

UpdateController::~UpdateController()
{
    if (search_) {
        search_->disconnect(this);
        search_->kill();
        search_->waitForFinished(2000);
    }
}

void UpdateController::SetAutomaticChecks(bool enabled, int firstDelayMs)
{
    if (!installed_ || !enabled) {
        dailyTimer_->stop();
        firstCheckTimer_->stop();
        return;
    }
    if (!dailyTimer_->isActive()) dailyTimer_->start();
    if (state_ == State::Idle) firstCheckTimer_->start(std::max(0, firstDelayMs));
}

void UpdateController::SetSearchCommandForTesting(const QString& program, const QStringList& arguments)
{
    searchProgram_ = program;
    searchArguments_ = arguments;
}

void UpdateController::CheckNow()
{
    if (!installed_ || state_ == State::Checking) return;
    firstCheckTimer_->stop();
    const QString manifest = qEnvironmentVariable(app_update::kTestManifestVariable);
    if (!manifest.isEmpty() && searchProgram_.isEmpty()) {
        const auto version = app_update::ReadManifestDirectoryVersion(manifest);
        if (!version) {
            Finish(State::Failed, {}, QStringLiteral("unreadable test manifest"));
            return;
        }
        Finish(IsNewer(*version, installed_->version) ? State::Available : State::UpToDate,
               *version);
        return;
    }
    QString program = searchProgram_;
    QStringList arguments = searchArguments_;
    if (program.isEmpty()) {
        program = app_update::FindWinget();
        arguments = app_update::SearchArguments();
    }
    if (program.isEmpty()) {
        Finish(State::Failed, {}, QStringLiteral("WinGet is not installed"));
        return;
    }
    state_ = State::Checking;
    failure_.clear();
    emit StateChanged();
    auto* process = new QProcess(this);
    search_ = process;
    process->setProcessChannelMode(QProcess::MergedChannels);
    process->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* arguments) {
        arguments->flags |= CREATE_NO_WINDOW;
    });
    connect(process, &QProcess::finished, this, [this, process](int exitCode, QProcess::ExitStatus status) {
        searchDeadline_->stop();
        if (process != search_) return;
        if (status != QProcess::NormalExit) {
            process->deleteLater();
            Finish(State::Failed, {}, QStringLiteral("WinGet stopped unexpectedly"));
            return;
        }
        OnSearchFinished(exitCode);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || process != search_) return;
        searchDeadline_->stop();
        process->deleteLater();
        Finish(State::Failed, {}, QStringLiteral("WinGet could not start"));
    });
    searchDeadline_->start(kSearchTimeoutMs);
    process->start(program, arguments, QIODevice::ReadOnly);
}

void UpdateController::OnSearchFinished(int exitCode)
{
    QProcess* process = search_;
    const QString output = process ? QString::fromUtf8(process->readAll()) : QString();
    if (process) process->deleteLater();
    const auto version = app_update::ParseCatalogVersion(output);
    if (!version) {
        Finish(State::Failed, {},
               QStringLiteral("WinGet 0x%1").arg(static_cast<quint32>(exitCode), 8, 16, QLatin1Char('0')));
        return;
    }
    Finish(IsNewer(*version, installed_->version) ? State::Available : State::UpToDate,
           *version);
}

void UpdateController::Finish(State state, const QVersionNumber& version, const QString& failure)
{
    state_ = state;
    available_ = state == State::Available ? version : QVersionNumber();
    failure_ = failure;
    emit StateChanged();
}

bool UpdateController::LaunchUpdate(const QString& language, const QString& logFile, QString* error)
{
    const auto fail = [error](const QString& message) {
        if (error) *error = message;
        return false;
    };
    if (!installed_ || state_ != State::Available || available_.isNull())
        return fail(QStringLiteral("No update is available."));
    const QString winget = app_update::FindWinget();
    if (winget.isEmpty()) return fail(QStringLiteral("WinGet is not installed."));
    if (!QFileInfo::exists(installed_->launcher)) return fail(QStringLiteral("The OkuFlow launcher is missing."));
    // The installer replaces the launcher, so the helper runs from a private
    // copy that the MSI does not own.
    const QString folder = QDir::temp().filePath(QLatin1String(app_update::kHelperFolderPrefix) +
                                                 QUuid::createUuid().toString(QUuid::Id128));
    if (!QDir().mkpath(folder)) return fail(QStringLiteral("Could not create a temporary folder."));
    const QString helper = QDir(folder).filePath(QLatin1String(app_update::kHelperFileName));
    if (!QFile::copy(installed_->launcher, helper)) {
        QDir(folder).removeRecursively();
        return fail(QStringLiteral("Could not prepare the update helper."));
    }
    app_update::HelperLaunch launch;
    launch.waitProcessId = QCoreApplication::applicationPid();
    launch.root = installed_->root;
    launch.version = available_;
    launch.winget = winget;
    launch.manifestDirectory = qEnvironmentVariable(app_update::kTestManifestVariable);
    launch.logFile = logFile;
    launch.language = language;
    if (!QProcess::startDetached(helper, app_update::HelperArguments(launch), folder)) {
        QDir(folder).removeRecursively();
        return fail(QStringLiteral("Could not start the update helper."));
    }
    return true;
}

void UpdateController::RemoveStaleHelperCopies()
{
    const QDir temp = QDir::temp();
    const auto cutoff = QDateTime::currentDateTimeUtc().addSecs(-60 * 60);
    for (const QFileInfo& entry : temp.entryInfoList(
             {QLatin1String(app_update::kHelperFolderPrefix) + QLatin1Char('*')}, QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (entry.isSymLink() || entry.lastModified().toUTC() > cutoff) continue;
        // A helper still running keeps its executable locked; skip it.
        QDir(entry.absoluteFilePath()).removeRecursively();
    }
}

} // namespace okuflow

#endif // _WIN32
