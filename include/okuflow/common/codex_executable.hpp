#pragma once

#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

namespace okuflow {
// npm installs script launchers on PATH. Locate the bundled native CLI without
// evaluating a script or passing user configuration through a command shell.
inline QString NativeCodexExecutable(const QString& path)
{
    const QFileInfo launcher(path);
    const auto name = launcher.fileName().toLower();
    if (name != "codex.cmd" && name != "codex.ps1" && name != "codex") return path;
    if (!launcher.isFile()) return {};
#if defined(Q_PROCESSOR_ARM_64)
    const QString platform = "codex-win32-arm64";
    const QString target = "aarch64-pc-windows-msvc";
#else
    const QString platform = "codex-win32-x64";
    const QString target = "x86_64-pc-windows-msvc";
#endif
    const QDir packages(launcher.dir().filePath("node_modules/@openai"));
    for (const auto& package : QStringList{"codex/node_modules/@openai/" + platform, platform, "codex"}) {
        const auto candidate = packages.filePath(package + "/vendor/" + target + "/bin/codex.exe");
        if (QFileInfo(candidate).isFile()) return candidate;
    }
    return {};
}

inline QString FindCodexOnPath()
{
    for (const auto& name : {"codex.exe", "codex.cmd", "codex.ps1"}) {
        const auto file = QStandardPaths::findExecutable(QString::fromLatin1(name));
        if (!file.isEmpty()) {
            const auto native = NativeCodexExecutable(file);
            if (!native.isEmpty()) return native;
        }
    }
    return {};
}
} // namespace okuflow
