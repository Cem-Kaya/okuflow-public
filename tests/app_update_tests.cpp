#include "okuflow/app/app_update.hpp"
#include "okuflow/app/update_controller.hpp"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace okuflow;
using namespace okuflow::app_update;

namespace {

bool WriteText(const QString& path, const QByteArray& text)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
}

QByteArray ReadSource(const char* relative)
{
    QFile file(QDir(QStringLiteral(OKUFLOW_SOURCE_DIR)).filePath(QString::fromLatin1(relative)));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

InstalledCopy Installed(const char* version)
{
    return {QVersionNumber::fromString(QString::fromLatin1(version)), QStringLiteral("C:/Program Files/OkuFlow"),
            QStringLiteral("C:/Program Files/OkuFlow/oku_flow.exe")};
}

// Replaces `winget search` with `cmd /c type <file>` and a chosen exit code.
void PrintFile(UpdateController& controller, const QString& file, int exitCode = 0)
{
    controller.SetSearchCommandForTesting(
        QStringLiteral("cmd.exe"),
        {QStringLiteral("/d"), QStringLiteral("/c"), QStringLiteral("type"), QDir::toNativeSeparators(file),
         QStringLiteral("&"), QStringLiteral("exit"), QString::number(exitCode)});
}

class ScopedVariable {
public:
    ScopedVariable(const char* name, const QByteArray& value) : name_(name), old_(qgetenv(name)), had_(qEnvironmentVariableIsSet(name))
    {
        qputenv(name_, value);
    }
    ~ScopedVariable()
    {
        if (had_) qputenv(name_, old_);
        else qunsetenv(name_);
    }

private:
    const char* name_;
    QByteArray old_;
    bool had_;
};

} // namespace

class AppUpdateTests : public QObject {
    Q_OBJECT
private slots:
    void parseVersion_data()
    {
        QTest::addColumn<QString>("text");
        QTest::addColumn<QString>("expected");
        QTest::newRow("three parts") << "0.4.2" << "0.4.2";
        QTest::newRow("two parts") << "1.0" << "1.0";
        QTest::newRow("four parts") << "1.2.3.4" << "1.2.3.4";
        QTest::newRow("trimmed") << " 0.4.3\r" << "0.4.3";
        QTest::newRow("one part") << "4" << "";
        QTest::newRow("five parts") << "1.2.3.4.5" << "";
        QTest::newRow("prefix") << "v0.4.2" << "";
        QTest::newRow("prerelease") << "0.4.2-beta" << "";
        QTest::newRow("ellipsis") << "0.4…" << "";
        QTest::newRow("empty") << "" << "";
    }
    void parseVersion()
    {
        QFETCH(QString, text);
        QFETCH(QString, expected);
        QCOMPARE(ParseVersion(text).toString(), expected);
    }

    void catalogVersion_data()
    {
        QTest::addColumn<QString>("output");
        QTest::addColumn<QString>("expected");
        // Captured from winget 1.30 with redirected output.
        QTest::newRow("captured") << QString::fromLatin1(
            "Name    Id              Version\r\n"
            "-------------------------------\r\n"
            "OkuFlow OkuFlow.OkuFlow 0.4.2\r\n") << "0.4.2";
        QTest::newRow("localized headings") << QString::fromUtf8(
            "Ad      Kimlik          Sürüm  Kaynak\n"
            "------------------------------------\n"
            "OkuFlow OkuFlow.OkuFlow 0.4.3  winget\n") << "0.4.3";
        QTest::newRow("progress before table") << QString::fromLatin1(
            "\r   - \r   \\ \r\r\nName Id Version\r\n----\r\nOkuFlow OkuFlow.OkuFlow 1.2.0.0\r\n") << "1.2.0.0";
        QTest::newRow("case") << QString::fromLatin1("OkuFlow okuflow.okuflow 0.5.0\n") << "0.5.0";
        QTest::newRow("other package") << QString::fromLatin1("OkuFlow Beta OkuFlow.OkuFlow.Beta 9.0.0\n") << "";
        QTest::newRow("not found") << QString::fromLatin1("No package found matching input criteria.\r\n") << "";
        QTest::newRow("no version") << QString::fromLatin1("OkuFlow OkuFlow.OkuFlow Unknown\n") << "";
        QTest::newRow("empty") << QString() << "";
    }
    void catalogVersion()
    {
        QFETCH(QString, output);
        QFETCH(QString, expected);
        const auto version = ParseCatalogVersion(output);
        QCOMPARE(version.has_value(), !expected.isEmpty());
        if (version) QCOMPARE(version->toString(), expected);
    }

    void manifestVersion()
    {
        QCOMPARE(ParseManifestVersion("PackageIdentifier: OkuFlow.OkuFlow\nPackageVersion: 0.4.3\n")->toString(),
                 QString("0.4.3"));
        QCOMPARE(ParseManifestVersion("PackageVersion: '1.0.1'\r\n")->toString(), QString("1.0.1"));
        QVERIFY(!ParseManifestVersion("PackageVersion: latest\n"));
        QVERIFY(!ParseManifestVersion("MinimumOSVersion: 10.0.0.0\n"));

        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QVERIFY(!ReadManifestDirectoryVersion(directory.path()));
        QVERIFY(WriteText(directory.filePath("OkuFlow.OkuFlow.yaml"),
                          "PackageIdentifier: OkuFlow.OkuFlow\nPackageVersion: 0.4.3\nManifestType: version\n"));
        QCOMPARE(ReadManifestDirectoryVersion(directory.path())->toString(), QString("0.4.3"));
        QVERIFY(WriteText(directory.filePath("OkuFlow.OkuFlow.yaml"), QByteArray(70 * 1024, ' ')));
        QVERIFY(!ReadManifestDirectoryVersion(directory.path()));
    }

    void bundleRootAndInstalledCopy()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString root = directory.filePath("Program Files/OkuFlow");
        QVERIFY(QDir().mkpath(root + "/app"));
        QVERIFY(BundleRoot(root + "/app").isEmpty());
        QVERIFY(WriteText(root + "/oku_flow.exe", "launcher"));
        QCOMPARE(QDir(BundleRoot(root + "/app")).absolutePath(), QDir(root).absolutePath());
        QCOMPARE(QDir(BundleRoot(root)).absolutePath(), QDir(root).absolutePath());
        QVERIFY(BundleRoot(directory.path()).isEmpty());
        QVERIFY(BundleRoot(QString()).isEmpty());

        const QString programFiles = directory.filePath("Program Files");
        // Recorded install location, matched regardless of case and separators.
        auto copy = MatchInstalledCopy(root, {{"0.4.1", QDir::toNativeSeparators(root.toUpper()) + "\\"}}, QString());
        QVERIFY(copy);
        QCOMPARE(copy->version.toString(), QString("0.4.1"));
        QCOMPARE(QDir::cleanPath(copy->launcher), QDir::cleanPath(root + "/oku_flow.exe"));
        // No recorded location: the default Program Files folder.
        copy = MatchInstalledCopy(root, {{"0.4.2", QString()}}, programFiles);
        QVERIFY(copy);
        QCOMPARE(copy->version.toString(), QString("0.4.2"));
        // Another folder, an unreadable version or no products: no updates.
        QVERIFY(!MatchInstalledCopy(root, {{"0.4.2", directory.filePath("elsewhere")}}, programFiles));
        QVERIFY(!MatchInstalledCopy(root, {{"", root}}, programFiles));
        QVERIFY(!MatchInstalledCopy(root, {}, programFiles));
        QVERIFY(!MatchInstalledCopy(root, {{"0.4.2", QString()}}, QString()));
        // A development build is not an installed copy.
        QVERIFY(!DetectInstalledCopy(QCoreApplication::applicationDirPath()));
    }

    void announceOnlyOnFirstRunOfNewerVersion_data()
    {
        QTest::addColumn<QString>("lastRun");
        QTest::addColumn<QString>("current");
        QTest::addColumn<bool>("existingSettings");
        QTest::addColumn<bool>("announce");
        QTest::newRow("updated") << "0.4.1" << "0.4.3" << true << true;
        QTest::newRow("same version") << "0.4.3" << "0.4.3" << true << false;
        QTest::newRow("trailing zero") << "0.4.3" << "0.4.3.0" << true << false;
        QTest::newRow("downgraded") << "0.5.0" << "0.4.3" << true << false;
        QTest::newRow("fresh install") << "" << "0.4.3" << false << false;
        QTest::newRow("update from version without notice") << "" << "0.4.3" << true << true;
        QTest::newRow("corrupt last run") << "garbage" << "0.4.3" << true << false;
        QTest::newRow("unknown current") << "0.4.1" << "" << true << false;
    }
    void announceOnlyOnFirstRunOfNewerVersion()
    {
        QFETCH(QString, lastRun);
        QFETCH(QString, current);
        QFETCH(bool, existingSettings);
        QFETCH(bool, announce);
        QCOMPARE(ShouldAnnounceUpdate(lastRun, ParseVersion(current), existingSettings), announce);
    }

    void helperArguments()
    {
        HelperLaunch launch;
        launch.waitProcessId = 4242;
        launch.root = "C:/Program Files/OkuFlow";
        launch.version = QVersionNumber(0, 4, 3);
        launch.winget = "C:/Users/test/AppData/Local/Microsoft/WindowsApps/winget.exe";
        QCOMPARE(HelperArguments(launch),
                 QStringList({"--okuflow-update", "--wait", "4242", "--root", "C:\\Program Files\\OkuFlow",
                              "--version", "0.4.3", "--winget",
                              "C:\\Users\\test\\AppData\\Local\\Microsoft\\WindowsApps\\winget.exe"}));
        launch.manifestDirectory = "D:/manifest dir";
        launch.logFile = "C:/Users/test/update.log";
        launch.language = "pt-BR";
        const QStringList arguments = HelperArguments(launch);
        QCOMPARE(arguments.mid(9), QStringList({"--manifest", "D:\\manifest dir", "--log", "C:\\Users\\test\\update.log",
                                                "--language", "pt-BR"}));
        QCOMPARE(SearchArguments(), QStringList({"search", "--id", "OkuFlow.OkuFlow", "--exact", "--source", "winget",
                                                 "--accept-source-agreements", "--disable-interactivity"}));
        QCOMPARE(ReleaseNotesUrl(QVersionNumber(0, 4, 3)).toString(),
                 QString("https://github.com/Cem-Kaya/okuflow-public/releases/tag/v0.4.3"));
    }

    // The identifiers must stay those the installer and the manifests publish.
    void identityMatchesInstallerAndManifests()
    {
        const auto tools = QJsonDocument::fromJson(ReadSource("scripts/windows-installer/tools.json")).object();
        QCOMPARE(QStringLiteral("{%1}").arg(tools.value("upgradeCode").toString()), QString::fromLatin1(kUpgradeCode));
        const QByteArray manifests = ReadSource("scripts/generate_winget_manifest.ps1").replace("\r\n", "\n");
        QVERIFY(manifests.contains(QByteArray("PackageIdentifier: ") + kPackageIdentifier + "\n"));
        QVERIFY(manifests.contains("'OkuFlow.OkuFlow.yaml'"));
        QVERIFY(manifests.contains(
            "ReleaseNotesUrl: " + ReleaseNotesUrl(QVersionNumber(9, 9, 9)).toString().replace("9.9.9", "$version").toUtf8()));
    }

    void controllerWithoutInstalledCopyNeverChecks()
    {
        UpdateController controller(std::nullopt);
        QCOMPARE(controller.state(), UpdateController::State::Unsupported);
        controller.SetAutomaticChecks(true, 0);
        controller.CheckNow();
        QTest::qWait(50);
        QCOMPARE(controller.state(), UpdateController::State::Unsupported);
        QString error;
        QVERIFY(!controller.LaunchUpdate("en", QString(), &error));
        QVERIFY(!error.isEmpty());
    }

    void controllerReadsCatalog_data()
    {
        QTest::addColumn<QByteArray>("output");
        QTest::addColumn<int>("exitCode");
        QTest::addColumn<int>("state");
        QTest::addColumn<QString>("available");
        QTest::newRow("newer") << QByteArray("Name Id Version\r\n---\r\nOkuFlow OkuFlow.OkuFlow 0.4.3\r\n") << 0
                               << int(UpdateController::State::Available) << "0.4.3";
        QTest::newRow("same") << QByteArray("OkuFlow OkuFlow.OkuFlow 0.4.2\r\n") << 0
                              << int(UpdateController::State::UpToDate) << "";
        QTest::newRow("same with trailing zero") << QByteArray("OkuFlow OkuFlow.OkuFlow 0.4.2.0\r\n") << 0
                                                 << int(UpdateController::State::UpToDate) << "";
        QTest::newRow("older") << QByteArray("OkuFlow OkuFlow.OkuFlow 0.4.1\r\n") << 0
                               << int(UpdateController::State::UpToDate) << "";
        QTest::newRow("not found") << QByteArray("No package found matching input criteria.\r\n") << 20
                                   << int(UpdateController::State::Failed) << "";
    }
    void controllerReadsCatalog()
    {
        QFETCH(QByteArray, output);
        QFETCH(int, exitCode);
        QFETCH(int, state);
        QFETCH(QString, available);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString file = directory.filePath("search-output.txt");
        QVERIFY(WriteText(file, output));
        UpdateController controller(Installed("0.4.2"));
        PrintFile(controller, file, exitCode);
        QSignalSpy changed(&controller, &UpdateController::StateChanged);
        controller.CheckNow();
        QCOMPARE(controller.state(), UpdateController::State::Checking);
        QTRY_VERIFY_WITH_TIMEOUT(controller.state() != UpdateController::State::Checking, 15000);
        QCOMPARE(int(controller.state()), state);
        QCOMPARE(controller.availableVersion().toString(), available);
        QCOMPARE(changed.size(), 2);
        if (controller.state() == UpdateController::State::Failed)
            QCOMPARE(controller.failureDetail(), QStringLiteral("WinGet 0x%1").arg(exitCode, 8, 16, QLatin1Char('0')));
    }

    void controllerReportsMissingSearchProgram()
    {
        UpdateController controller(Installed("0.4.2"));
        controller.SetSearchCommandForTesting(QDir::temp().filePath("okuflow-missing-winget-7f3a.exe"), {});
        controller.CheckNow();
        QTRY_COMPARE_WITH_TIMEOUT(controller.state(), UpdateController::State::Failed, 5000);
        QCOMPARE(controller.failureDetail(), QString("WinGet could not start"));
    }

    void automaticChecksStartOnceEnabled()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString file = directory.filePath("search.txt");
        QVERIFY(WriteText(file, "OkuFlow OkuFlow.OkuFlow 0.5.0\n"));
        UpdateController disabled(Installed("0.4.2"));
        PrintFile(disabled, file);
        disabled.SetAutomaticChecks(false, 0);
        QTest::qWait(200);
        QCOMPARE(disabled.state(), UpdateController::State::Idle);

        UpdateController enabled(Installed("0.4.2"));
        PrintFile(enabled, file);
        enabled.SetAutomaticChecks(true, 0);
        QTRY_COMPARE_WITH_TIMEOUT(enabled.state(), UpdateController::State::Available, 15000);
        QCOMPARE(enabled.availableVersion(), QVersionNumber(0, 5, 0));
        // Turning checks off afterwards keeps the result.
        enabled.SetAutomaticChecks(false);
        QCOMPARE(enabled.state(), UpdateController::State::Available);
    }

    void testManifestReplacesCatalog()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QVERIFY(WriteText(directory.filePath("OkuFlow.OkuFlow.yaml"),
                          "PackageIdentifier: OkuFlow.OkuFlow\nPackageVersion: 0.4.3\nManifestType: version\n"));
        {
            const ScopedVariable manifest(kTestManifestVariable, directory.path().toUtf8());
            UpdateController older(Installed("0.4.1"));
            older.CheckNow();
            QCOMPARE(older.state(), UpdateController::State::Available);
            QCOMPARE(older.availableVersion(), QVersionNumber(0, 4, 3));
            UpdateController current(Installed("0.4.3"));
            current.CheckNow();
            QCOMPARE(current.state(), UpdateController::State::UpToDate);
        }
        {
            const ScopedVariable manifest(kTestManifestVariable, directory.filePath("missing").toUtf8());
            UpdateController controller(Installed("0.4.1"));
            controller.CheckNow();
            QCOMPARE(controller.state(), UpdateController::State::Failed);
        }
    }

    void staleHelperCopiesAreRemoved()
    {
        const QString fresh = QDir::temp().filePath(QLatin1String(kHelperFolderPrefix) + "app-update-tests-fresh");
        QVERIFY(QDir().mkpath(fresh));
        UpdateController::RemoveStaleHelperCopies();
        QVERIFY(QDir(fresh).exists());
        QVERIFY(QDir(fresh).removeRecursively());
    }
};

QTEST_GUILESS_MAIN(AppUpdateTests)
#include "app_update_tests.moc"
