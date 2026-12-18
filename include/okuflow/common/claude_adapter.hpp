#pragma once

#include <QString>
#include <QUrl>
#include <atomic>
#include <memory>

namespace okuflow::claude {

// Pinned standalone Windows x64 adapter. The owner's own Claude Code remains
// responsible for sign-in. Never request or store a token here.
inline constexpr auto Version = "0.118.1";
inline constexpr qint64 ArchiveBytes = 218716864;
inline constexpr auto MinCodeVersion = "2.1.327";

struct Progress {
    std::atomic<bool> canceled{};
    std::atomic<qint64> bytes{};
};

struct VerifiedLaunch {
    QString code;
    std::shared_ptr<void> imageLock;
};

QString AdapterRoot();
QString AdapterPath(const QString& root, const QString& code);
bool IsManaged(const QString& program);
bool IsReleaseUrl(const QUrl& url);
QString CodeVersion(const QString& code);

// Blocking worker functions. The optional local archive is subject to the
// same immutable length and SHA-256 checks as the HTTPS download.
QString Install(const QString& root, const QString& code, Progress& progress, const QString& archive={});
VerifiedLaunch Verify(const QString& root, const QString& program);
} // namespace okuflow::claude
