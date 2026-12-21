#include "okuflow/app/windows_runtime_contract.hpp"
#include <QFile>
#include <QDir>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>
#include <windows.h>
#include <shellapi.h>

class WindowsRuntimeTests : public QObject {
    Q_OBJECT
private slots:
    void applicationExitPreservesCleanupAndStatus_data() {
        QTest::addColumn<int>("status");
        QTest::newRow("success") << 0;
        QTest::newRow("failure") << 42;
    }
    void applicationExitPreservesCleanupAndStatus() {
        QFETCH(int, status);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto receipt = directory.filePath("application-exit.txt");
        QProcess child;
        child.start(QString::fromUtf8(OKUFLOW_LAUNCHER_TEST_CHILD),
            {"--application-exit", receipt, QString::number(status)});
        QVERIFY(child.waitForStarted());
        QVERIFY(child.waitForFinished(5000));
        QCOMPARE(child.exitCode(), status);
        QFile file(receipt);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("application cleanup complete\n"));
    }
    void versions() {
        QVERIFY(!okuflow::SupportsWindowsRuntimeVersion({14, 43, 0, 0}));
        QVERIFY(okuflow::SupportsWindowsRuntimeVersion({14, 99, 0, 0}));
        QVERIFY(!okuflow::SupportsWindowsRuntimeVersion({15, 0, 0, 0}));
    }
    void installerResults() {
        using Result = okuflow::WindowsRuntimeInstallResult;
        for (std::uint32_t code : {1602u, 1223u, 0x80070642u, 0x800704c7u})
            QVERIFY(okuflow::ClassifyWindowsRuntimeInstallResult(code, false) == Result::Canceled);
        QVERIFY(okuflow::ClassifyWindowsRuntimeInstallResult(0, false) == Result::Failed);
        QVERIFY(okuflow::ClassifyWindowsRuntimeInstallResult(0, true) == Result::Success);
        for (std::uint32_t code : {1638u, 0x80070666u}) {
            QVERIFY(okuflow::ClassifyWindowsRuntimeInstallResult(code, false) == Result::Failed);
            QVERIFY(okuflow::ClassifyWindowsRuntimeInstallResult(code, true) == Result::Success);
        }
        QVERIFY(okuflow::ClassifyWindowsRuntimeInstallResult(3010, false) == Result::RestartRequired);
        QVERIFY(okuflow::ClassifyWindowsRuntimeInstallResult(1618, true) == Result::Failed);
    }
    void rejectUnreviewedInstaller() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto path = directory.filePath("vc_redist.x64.exe");
        QVERIFY(!okuflow::VerifyWindowsRuntimeInstallerFile(path.toStdWString()));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("unreviewed executable");
        file.close();
        QVERIFY(!okuflow::VerifyWindowsRuntimeInstallerFile(path.toStdWString()));
    }
    void commandLineRoundTrip() {
        const QStringList arguments{"", "plain", "with spaces", "quoted \"text\"", "trailing\\", "\\\\server\\share\\", "Türkçe"};
        std::wstring command = L"fixture.exe";
        for (const auto& argument : arguments) command += L" " + okuflow::QuoteWindowsArgument(argument.toStdWString());
        int count = 0;
        auto parsed = CommandLineToArgvW(command.c_str(), &count);
        QVERIFY(parsed);
        QCOMPARE(count, arguments.size() + 1);
        for (int i = 1; i < count; ++i) QCOMPARE(QString::fromWCharArray(parsed[i]), arguments[i - 1]);
        LocalFree(parsed);
    }
    void payloadDirectory() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto root = directory.path();
        QCOMPARE(QString::fromStdWString(okuflow::WindowsRuntimePayloadDirectory(root.toStdWString())), root);
        QVERIFY(QDir().mkdir(directory.filePath("app")));
        QCOMPARE(QDir::cleanPath(QString::fromStdWString(okuflow::WindowsRuntimePayloadDirectory(root.toStdWString()))),
                 directory.filePath("app"));
    }
    void launcherPreservesChildContract_data() {
        QTest::addColumn<bool>("nested");
        QTest::newRow("legacy-flat") << false;
        QTest::newRow("nested-runtime") << true;
    }
    void launcherPreservesChildContract() {
        QFETCH(bool, nested);
        // Never trigger UAC or change a machine with a missing runtime.
        if (!okuflow::IsSystemWindowsRuntimeReady()) QSKIP("Installed runtime needed for owned child forwarding fixture.");
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString working = directory.filePath("working directory");
        QVERIFY(QDir().mkdir(working));
        const QString launcher = directory.filePath("oku_flow.exe");
        QVERIFY(QFile::copy(QString::fromUtf8(OKUFLOW_LAUNCHER_TEST_BINARY), launcher));
        const QString payload = nested ? directory.filePath("app") : directory.path();
        QVERIFY(QDir().mkpath(payload));
        QVERIFY(QFile::copy(QString::fromUtf8(OKUFLOW_LAUNCHER_TEST_CHILD), QDir(payload).filePath("OkuFlowApp.exe")));
        QProcess process;
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("OKUFLOW_LAUNCHER_FIXTURE", "inherited environment");
        process.setProcessEnvironment(environment);
        process.setWorkingDirectory(working);
        const QStringList arguments{"--console", "--startup-profile", "file with spaces.json", "", "quoted \"text\"", "trailing\\", "Türkçe"};
        process.start(launcher, arguments);
        QVERIFY(process.waitForStarted());
        QVERIFY(process.waitForFinished(15000));
        QCOMPARE(process.exitCode(), 42);
        QCOMPARE(process.readAllStandardError(), QByteArray("fixture stderr"));
        const auto output = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
        QCOMPARE(output["arguments"].toArray(), QJsonArray::fromStringList(arguments));
        QCOMPARE(QDir::cleanPath(output["directory"].toString()), QDir::cleanPath(working));
        QCOMPARE(output["environment"].toString(), QString("inherited environment"));
    }
    void updateHelperRunsWingetAndReopens_data() {
        QTest::addColumn<QString>("wingetExit");
        QTest::addColumn<bool>("manifest");
        QTest::addColumn<int>("helperExit");
        QTest::addColumn<bool>("reopened");
        QTest::newRow("installed") << "0" << false << 0 << true;
        QTest::newRow("local-manifest") << "0" << true << 0 << true;
        QTest::newRow("already-current") << "0x8A15002B" << false << 0 << true;
        QTest::newRow("install-failed") << "0x8A150101" << false << 3 << true;
        QTest::newRow("restart-required") << "0x8A150109" << false << 4 << false;
    }
    // The temporary launcher copy waits for OkuFlow, runs WinGet without a
    // window and opens the installed launcher again (src/launcher/update_helper.cpp).
    void updateHelperRunsWingetAndReopens() {
        QFETCH(QString, wingetExit);
        QFETCH(bool, manifest);
        QFETCH(int, helperExit);
        QFETCH(bool, reopened);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString child = QString::fromUtf8(OKUFLOW_LAUNCHER_TEST_CHILD);
        const QString root = QDir::toNativeSeparators(directory.filePath("Program Files/OkuFlow"));
        const QString tools = directory.filePath("tools");
        const QString helperFolder = directory.filePath("OkuFlowUpdate-test");
        QVERIFY(QDir().mkpath(root) && QDir().mkpath(tools) && QDir().mkpath(helperFolder));
        QVERIFY(QFile::copy(child, QDir(root).filePath("oku_flow.exe")));
        const QString winget = QDir::toNativeSeparators(QDir(tools).filePath("winget.exe"));
        QVERIFY(QFile::copy(child, winget));
        const QString helper = QDir(helperFolder).filePath("OkuFlowUpdate.exe");
        QVERIFY(QFile::copy(QString::fromUtf8(OKUFLOW_LAUNCHER_TEST_BINARY), helper));
        const QString receipt = directory.filePath("receipt.txt");
        const QString log = QDir::toNativeSeparators(directory.filePath("update.log"));
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("OKUFLOW_LAUNCHER_FIXTURE_RECEIPT", QDir::toNativeSeparators(receipt));
        environment.insert("OKUFLOW_LAUNCHER_FIXTURE_EXIT", wingetExit);

        QProcess application; // stands in for OkuFlow closing after the hand-off
        application.setProcessEnvironment(environment);
        application.start(child, {"--sleep", "1500"});
        QVERIFY(application.waitForStarted());
        QStringList arguments{"--okuflow-update", "--wait", QString::number(application.processId()),
                              "--root", root, "--version", "0.4.3", "--winget", winget, "--log", log,
                              "--language", "tr", "--no-window"};
        const QString manifestDirectory = QDir::toNativeSeparators(directory.filePath("manifest dir"));
        if (manifest) arguments << "--manifest" << manifestDirectory;
        QProcess update;
        update.setProcessEnvironment(environment);
        update.start(helper, arguments);
        QVERIFY(update.waitForStarted());
        QVERIFY(update.waitForFinished(20000));
        QCOMPARE(update.exitCode(), helperExit);
        QVERIFY(application.waitForFinished(5000));

        QStringList expected{"sleeper exited"};
        QStringList install{"winget.exe", "install"};
        if (manifest) install << "--manifest" << manifestDirectory;
        else install << "--id" << "OkuFlow.OkuFlow" << "--exact" << "--source" << "winget";
        install << "--accept-package-agreements" << "--accept-source-agreements" << "--disable-interactivity";
        expected << install.join('|');
        if (reopened) expected << "oku_flow.exe";
        const auto lines = [&receipt] {
            QFile file(receipt);
            if (!file.open(QIODevice::ReadOnly)) return QStringList();
            return QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts);
        };
        QTRY_COMPARE_WITH_TIMEOUT(lines(), expected, 10000);
        if (!reopened) {
            QTest::qWait(500);
            QCOMPARE(lines(), expected);
        }
        QFile logFile(log);
        QVERIFY(logFile.open(QIODevice::ReadOnly));
        const QString written = QString::fromUtf8(logFile.readAll());
        QVERIFY2(written.contains("[okuflow-update]"), qPrintable(written));
        QVERIFY2(written.contains(QString("WinGet exit code 0x%1")
            .arg(wingetExit == "0" ? QString("00000000") : wingetExit.mid(2).toUpper())), qPrintable(written));
    }
    void updateHelperRejectsInvalidRequests() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString helper = directory.filePath("OkuFlowUpdate.exe");
        QVERIFY(QFile::copy(QString::fromUtf8(OKUFLOW_LAUNCHER_TEST_BINARY), helper));
        const QString root = QDir::toNativeSeparators(directory.path());
        const QString winget = QDir::toNativeSeparators(QString::fromUtf8(OKUFLOW_LAUNCHER_TEST_CHILD));
        const QList<QStringList> requests{
            {"--okuflow-update", "--wait", "1", "--root", root, "--version", "0.4.3", "--winget", winget},
            {"--okuflow-update", "--wait", "x", "--root", root, "--version", "0.4.3", "--winget", winget},
            {"--okuflow-update", "--wait", "1", "--root", "relative", "--version", "0.4.3", "--winget", winget},
            {"--okuflow-update", "--wait", "1", "--root", root, "--version", "latest", "--winget", winget},
            {"--okuflow-update", "--wait", "1", "--root", root, "--version", "0.4.3", "--winget", "winget.exe"},
        };
        for (const auto& arguments : requests) {
            QProcess update;
            update.start(helper, arguments + QStringList{"--no-window"});
            QVERIFY(update.waitForStarted());
            QVERIFY(update.waitForFinished(5000));
            QCOMPARE(update.exitCode(), 1); // no oku_flow.exe in root or an invalid value
        }
    }
};
QTEST_GUILESS_MAIN(WindowsRuntimeTests)
#include "windows_runtime_tests.moc"
