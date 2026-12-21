#pragma once

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QLockFile>
#include <QtTest>

#include "test_evidence.hpp"

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <string>
#endif

namespace okuflow::test {

#ifdef Q_OS_WIN
inline QString CurrentDesktopName()
{
    HDESK desktop = GetThreadDesktop(GetCurrentThreadId());
    if (!desktop) return {};
    wchar_t name[256]{};
    DWORD needed = 0;
    if (!GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &needed)) return {};
    return QString::fromWCharArray(name);
}

// True when launched on a Win32 CreateDesktopW isolated desktop rather than
// WinSta0\Default. Inactive Win32 desktops have their own HWND hierarchy,
// activation state and Z-order, while GetForegroundWindow() returns nullptr
// and GetCursorPos()/SetCursorPos() require the active input desktop.
inline bool IsIsolatedPrivateDesktop()
{
    const QString name = CurrentDesktopName();
    return !name.isEmpty() && name.compare(QStringLiteral("Default"), Qt::CaseInsensitive) != 0;
}

inline QString DesktopLeaseName()
{
    if (!IsIsolatedPrivateDesktop()) return QStringLiteral("desktop");
    QString safe = CurrentDesktopName();
    for (QChar& ch : safe) {
        if (!ch.isLetterOrNumber() && ch != QLatin1Char('_') && ch != QLatin1Char('-')) {
            ch = QLatin1Char('_');
        }
    }
    return QStringLiteral("desktop-%1").arg(safe);
}
#else
inline bool IsIsolatedPrivateDesktop() { return false; }
inline QString DesktopLeaseName() { return QStringLiteral("desktop"); }
#endif

// Shared by every native GUI fixture on one desktop, including direct CTest
// invocations from other build trees, worktrees and checkouts. Refuse
// contention before constructing QApplication. On Windows the lease is a named
// mutex in this logon session: no lock file is left anywhere, and Windows
// releases it when a fixture process ends without releasing it.
class DesktopLease final {
public:
#ifdef Q_OS_WIN
    DesktopLease()
    {
        const std::wstring name = (QStringLiteral("Local\\OkuFlowTest-") + DesktopLeaseName()).toStdWString();
        mutex_ = CreateMutexW(nullptr, FALSE, name.c_str());
        if (!mutex_) return;
        const DWORD wait = WaitForSingleObject(mutex_, 0);
        acquired_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
    }
    ~DesktopLease()
    {
        if (acquired_) ReleaseMutex(mutex_);
        if (mutex_) CloseHandle(mutex_);
    }
#else
    DesktopLease()
        : lock_(TestEvidencePath(DesktopLeaseName() + QStringLiteral(".lock")))
    {
        if (QDir().mkpath(TestEvidenceRoot())) {
            lock_.setStaleLockTime(0);
            acquired_ = lock_.tryLock(0);
        }
    }
#endif
    DesktopLease(const DesktopLease&) = delete;
    DesktopLease& operator=(const DesktopLease&) = delete;
    bool acquired() const { return acquired_; }
private:
#ifdef Q_OS_WIN
    HANDLE mutex_{};
#else
    QLockFile lock_;
#endif
    bool acquired_{};
};

// A native activation failure is a harness precondition failure, never a pass.
// Another process can hold the foreground for a few seconds without anyone at
// the desk, such as a Windows notification banner, so activation is retried
// for up to 8 s while a foreign window is in front. A window that never lets
// go still ends as an interruption, never as a pass.
inline bool ActivateFixtureWindow(QWidget* widget)
{
    QWidget* window = widget->window();
    window->raise();
#ifdef Q_OS_WIN
    const HWND handle = reinterpret_cast<HWND>(window->winId());
    const bool privateDesktop = IsIsolatedPrivateDesktop();
    const auto isActivated = [&] {
        const HWND foreground = GetForegroundWindow();
        if (foreground == handle) return window->isActiveWindow();
        if (privateDesktop && foreground == nullptr) {
            return GetActiveWindow() == handle && window->isActiveWindow();
        }
        return false;
    };
    const auto tryActivate = [&] {
        const DWORD thread = GetCurrentThreadId();
        const DWORD foregroundThread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
        const bool attached = foregroundThread && foregroundThread != thread &&
                              AttachThreadInput(thread, foregroundThread, TRUE);
        SetForegroundWindow(handle);
        SetActiveWindow(handle);
        window->activateWindow();
        if (privateDesktop) QApplication::setActiveWindow(window);
        if (attached) AttachThreadInput(thread, foregroundThread, FALSE);
        return QTest::qWaitFor(isActivated, 1000);
    };
    if (tryActivate()) return true;
    QElapsedTimer retry;
    retry.start();
    while (retry.elapsed() < 8000) {
        DWORD foregroundProcess = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &foregroundProcess);
        if (!foregroundProcess || foregroundProcess == GetCurrentProcessId()) break;
        QTest::qWait(250);
        if (tryActivate()) return true;
    }
    return false;
#else
    window->activateWindow();
    return QTest::qWaitForWindowActive(window, 1000);
#endif
}

inline const char* ActivationFailureMessage()
{
#ifdef Q_OS_WIN
    DWORD foregroundProcess = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foregroundProcess);
    if (foregroundProcess && foregroundProcess != GetCurrentProcessId()) {
        return "OKUFLOW_DESKTOP_INTERRUPTED: another process owns native foreground";
    }
#endif
    return "Fixture activation failed without confirmed foreign foreground ownership";
}

} // namespace okuflow::test

// Keep Qt's standard main setup (including AA_Use96Dpi and source-path data).
#define OKUFLOW_GUI_TEST_MAIN(TestObject) \
    QTEST_MAIN_WRAPPER(TestObject, \
        okuflow::test::DesktopLease desktopLease; \
        if (!desktopLease.acquired()) { \
            fprintf(stderr, "OKUFLOW_DESKTOP_INTERRUPTED: desktop lease unavailable\n"); \
            return 73; \
        } \
        QTEST_MAIN_SETUP())
