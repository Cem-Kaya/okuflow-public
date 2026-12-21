#ifdef _WIN32

#include "app_internal.hpp"
#include "okuflow/app/app_update.hpp"
#include "okuflow/app/update_controller.hpp"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>

namespace okuflow {

void OkuFlowApp::InitializeUpdates()
{
    if (updateController_ || !mainWindow_) return;
    UpdateController::RemoveStaleHelperCopies();
    auto installed = app_update::DetectInstalledCopy(QCoreApplication::applicationDirPath());
    updateController_ = std::make_unique<UpdateController>(installed);
    connect(updateController_.get(), &UpdateController::StateChanged, this, &OkuFlowApp::RefreshUpdateUi);
    connect(mainWindow_.get(), &MainWindow::updateRequested, this, &OkuFlowApp::RequestUpdate);
    connect(mainWindow_.get(), &MainWindow::checkForUpdatesRequested, this, [this] {
        if (updateController_) updateController_->CheckNow();
    });
    auto& settings = settingsController_->MutableSettings();
    if (auto* automatic = mainWindow_->automaticUpdatesCheckbox()) {
        const QSignalBlocker blocker(automatic);
        automatic->setChecked(settings.automaticUpdateChecks);
    }
    connect(mainWindow_.get(), &MainWindow::automaticUpdateChecksChanged, this, [this](bool enabled) {
        settingsController_->MutableSettings().automaticUpdateChecks = enabled;
        SavePersistentSettings();
        if (updateController_) updateController_->SetAutomaticChecks(enabled);
    });
    RefreshUpdateUi();
    if (installed) {
        const bool announce = app_update::ShouldAnnounceUpdate(
            settings.lastRunVersion, installed->version, settingsExistedAtStartup_);
        settings.lastRunVersion = installed->version.toString();
        SavePersistentSettings();
        qInfo() << "Installed OkuFlow" << installed->version.toString() << "update notice" << announce;
        if (announce) AnnounceInstalledUpdate(installed->version);
    }
    updateController_->SetAutomaticChecks(settings.automaticUpdateChecks);
}

void OkuFlowApp::RefreshUpdateUi()
{
    if (!updateController_ || !mainWindow_) return;
    const auto& installed = updateController_->installed();
    const QString current = installed ? installed->version.toString() : QString();
    const QVersionNumber available = updateController_->availableVersion();
    QString status;
    switch (updateController_->state()) {
    case UpdateController::State::Unsupported:
        status = QStringLiteral("Updates through WinGet work when OkuFlow was installed "
                                "with its installer or WinGet.");
        break;
    case UpdateController::State::Idle:
        status = QStringLiteral("OkuFlow %1 is installed.").arg(current);
        break;
    case UpdateController::State::Checking:
        status = QStringLiteral("Checking for updates…");
        break;
    case UpdateController::State::UpToDate:
        status = QStringLiteral("OkuFlow %1 is up to date.").arg(current);
        break;
    case UpdateController::State::Available:
        status = QStringLiteral("OkuFlow %1 is available. Select Update available at the top left to install it.")
                     .arg(available.toString());
        break;
    case UpdateController::State::Failed:
        status = QStringLiteral("Could not check for updates. Make sure WinGet is installed and the PC is online.");
        qWarning() << "Update check failed:" << updateController_->failureDetail();
        break;
    }
    mainWindow_->setUpdateStatus(status, installed.has_value() &&
                                             updateController_->state() != UpdateController::State::Checking);
    mainWindow_->setAvailableUpdate(available.isNull() ? QString() : available.toString());
    if (!available.isNull() && available != announcedAvailableUpdate_) {
        announcedAvailableUpdate_ = available;
        ShowStatusMessage(status, 15000);
    }
}

void OkuFlowApp::RequestUpdate()
{
    if (!updateController_ || updateController_->state() != UpdateController::State::Available) return;
    const QString title = TranslateUi(QStringLiteral("Update OkuFlow"));
    if (recordingManager_ && recordingManager_->IsActive()) {
        QMessageBox::information(mainWindow_.get(), title,
                                 TranslateUi(QStringLiteral("Stop the recording before updating OkuFlow.")));
        return;
    }
    const QVersionNumber available = updateController_->availableVersion();
    const QString current = updateController_->installed()->version.toString();
    QMessageBox question(QMessageBox::Question, title,
                         TranslateUi(QStringLiteral("OkuFlow %1 is available. You have %2."))
                             .arg(available.toString(), current),
                         QMessageBox::NoButton, mainWindow_.get());
    // Unsigned installers meet SmartScreen; the helper's progress window
    // repeats this hint while WinGet runs.
    question.setInformativeText(
        TranslateUi(QStringLiteral(
            "OkuFlow closes, WinGet downloads and installs the update, and OkuFlow opens again. "
            "Windows may ask for administrator approval.")) +
        QStringLiteral("\n\n") +
        TranslateUi(QStringLiteral("If Windows says it protected your PC, select More info, then Run anyway.")));
    auto* update = question.addButton(TranslateUi(QStringLiteral("Update now")), QMessageBox::AcceptRole);
    auto* notes = question.addButton(TranslateUi(QStringLiteral("Release notes")), QMessageBox::ActionRole);
    auto* later = question.addButton(TranslateUi(QStringLiteral("Not now")), QMessageBox::RejectRole);
    update->setObjectName(QStringLiteral("updateNowButton"));
    question.setDefaultButton(update);
    question.setEscapeButton(later);
    for (;;) {
        question.exec();
        if (question.clickedButton() != notes) break;
        QDesktopServices::openUrl(app_update::ReleaseNotesUrl(available));
    }
    if (question.clickedButton() != update) return;
    QString logFile;
    if (userDataPaths_) {
        const QString debug = userDataPaths_->Debug();
        if (!debug.isEmpty()) logFile = QDir(debug).filePath(QStringLiteral("update.log"));
    }
    const QString language = languageManager_ ? languageManager_->languageCode() : QString();
    QString error;
    if (!updateController_->LaunchUpdate(language, logFile, &error)) {
        qWarning() << "Update could not start:" << error;
        QMessageBox::warning(mainWindow_.get(), title,
                             TranslateUi(QStringLiteral("The update could not start. Try again later.")));
        return;
    }
    qInfo() << "Closing OkuFlow for the WinGet update to" << available.toString();
    SavePersistentSettings();
    QTimer::singleShot(0, qtApp_, &QCoreApplication::quit);
}

void OkuFlowApp::AnnounceInstalledUpdate(const QVersionNumber& version)
{
    QMessageBox notice(QMessageBox::Information, TranslateUi(QStringLiteral("OkuFlow updated")),
                       TranslateUi(QStringLiteral("OkuFlow was updated to version %1.")).arg(version.toString()),
                       QMessageBox::NoButton, mainWindow_.get());
    notice.setObjectName(QStringLiteral("updatedNotice"));
    auto* notes = notice.addButton(TranslateUi(QStringLiteral("Release notes")), QMessageBox::ActionRole);
    auto* ok = notice.addButton(TranslateUi(QStringLiteral("OK")), QMessageBox::AcceptRole);
    notice.setDefaultButton(ok);
    notice.setEscapeButton(ok);
    notice.exec();
    if (notice.clickedButton() == notes) QDesktopServices::openUrl(app_update::ReleaseNotesUrl(version));
}

} // namespace okuflow

#endif // _WIN32
