#pragma once

#include "okuflow/app/settings_store.hpp"
#include <QDir>
#include <QFileInfo>

namespace okuflow::settings {
inline std::vector<AcpProfile> AcpTemplates()
{
    return {{"Grok","grok.exe",{"agent","stdio"}},
            {"Antigravity","agy.exe",{"acp"}},
            {"Claude Agent ACP","claude-agent-acp.exe",{}},
            {"OpenCode","opencode.exe",{"acp"}}};
}

// Offer drafts for review, never run a program (including --version) or
// evaluate a script launcher merely to populate the list. Search off the UI
// thread because the owner's PATH can include slow or disconnected drives.
inline bool NeedsClaudeAdapter(const AcpProfile& candidate)
{
    return QFileInfo(candidate.executable).fileName().compare("claude.exe",Qt::CaseInsensitive)==0;
}

inline std::vector<AcpProfile> FindAcpPrograms(const QStringList& paths,const QString& home={})
{
    std::vector<AcpProfile> installed;
    for (auto profile : AcpTemplates()) {
        const bool claude=profile.executable=="claude-agent-acp.exe";
        auto directories=paths;
        if (claude && !home.isEmpty()) directories.append(QDir(home).filePath(".local/bin"));
        QString cli;
        for (const auto& raw : directories) {
            const auto path=QDir::fromNativeSeparators(raw.trimmed());
            if (path.size()<3 || !path.at(0).isLetter() || path.mid(1,2)!=":/") continue;
            const QDir dir(path);
            if (claude && cli.isEmpty()) {
                const QFileInfo code(dir.filePath("claude.exe"));
                if (code.isFile()) cli=QDir::toNativeSeparators(code.absoluteFilePath());
            }
            auto file=dir.filePath(profile.executable);
            if (profile.executable=="opencode.exe" && !QFileInfo(file).isFile() &&
                (QFileInfo(dir.filePath("opencode.cmd")).isFile() || QFileInfo(dir.filePath("opencode.ps1")).isFile())) {
                // The Windows package ships a native binary next to the shim.
                file=dir.filePath("node_modules/@opencode/cli/bin/opencode.exe");
            }
            const QFileInfo info(file);
            if (!info.isFile()) continue;
            profile.executable=QDir::toNativeSeparators(info.absoluteFilePath());
            installed.push_back(std::move(profile));
            cli.clear();
            break;
        }
        // This entry opens a setup dialog. claude.exe itself is not an ACP server.
        if (!cli.isEmpty()) installed.push_back({"Claude",cli,{}});
    }
    return installed;
}
} // namespace okuflow::settings
