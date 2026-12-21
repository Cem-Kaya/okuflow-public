#pragma once

#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVersionNumber>

#include <optional>
#include <vector>

// In-app updates through WinGet for the MSI-installed Windows application.
// Detection asks WinGet for the catalog version; installation is delegated to
// a temporary copy of the launcher (src/launcher/update_helper.cpp) that waits
// for OkuFlow to close, runs WinGet and opens OkuFlow again.
namespace okuflow::app_update {

// WinGet identity published by scripts/generate_winget_manifest.ps1.
inline constexpr char kPackageIdentifier[] = "OkuFlow.OkuFlow";
// MSI UpgradeCode from scripts/windows-installer/tools.json. Every OkuFlow MSI
// version shares it, so Windows Installer finds the installed version.
inline constexpr char kUpgradeCode[] = "{D4CC720F-8EAB-4B6E-8CA4-4EEB195170E3}";
// Validation only: a local WinGet manifest directory replaces the catalog for
// both detection and installation (scripts/test_winget_update.ps1).
inline constexpr char kTestManifestVariable[] = "OKUFLOW_TEST_UPDATE_MANIFEST";
// Name of the temporary helper copy and its folder prefix under %TEMP%.
inline constexpr char kHelperFolderPrefix[] = "OkuFlowUpdate-";
inline constexpr char kHelperFileName[] = "OkuFlowUpdate.exe";

struct InstalledProduct {
    QString version;
    QString installLocation; // empty when the MSI did not record one
};

struct InstalledCopy {
    QVersionNumber version;
    QString root;     // installation folder holding oku_flow.exe
    QString launcher; // root/oku_flow.exe
};

// Strict dotted version with two to four numeric parts, otherwise null.
QVersionNumber ParseVersion(const QString& text);

// Folder holding oku_flow.exe for an application directory: the directory
// itself or its parent for the root/app layout. Empty when neither has it.
QString BundleRoot(const QString& applicationDirectory);

// Pure matching rule: the product whose install location (or the default
// Program Files folder when none was recorded) is the running bundle root.
std::optional<InstalledCopy> MatchInstalledCopy(const QString& bundleRoot,
                                                const std::vector<InstalledProduct>& products,
                                                const QString& programFiles);

// The MSI-installed copy this process runs from. Development builds, ZIP
// extractions and Store packages return nullopt and never offer updates.
std::optional<InstalledCopy> DetectInstalledCopy(const QString& applicationDirectory);

// The catalog version in `winget search --id <id> --exact` output. Column
// headings are localized, so only the row that names the identifier is read.
std::optional<QVersionNumber> ParseCatalogVersion(const QString& output,
                                                  const QString& packageIdentifier = QString::fromLatin1(kPackageIdentifier));
// PackageVersion from a WinGet version or installer manifest.
std::optional<QVersionNumber> ParseManifestVersion(const QString& yaml);
// The version declared by a local manifest directory, if readable.
std::optional<QVersionNumber> ReadManifestDirectoryVersion(const QString& directory);

QStringList SearchArguments();
// winget.exe from the App Installer execution alias or PATH; empty if absent.
QString FindWinget();

// The first run of a newer installed version announces the update. A missing
// last-run version announces it only when earlier settings existed, which is
// an update from a version before this notice; a fresh installation does not.
bool ShouldAnnounceUpdate(const QString& lastRunVersion, const QVersionNumber& current,
                          bool existingSettings);

QUrl ReleaseNotesUrl(const QVersionNumber& version);

struct HelperLaunch {
    qint64 waitProcessId{};
    QString root;
    QVersionNumber version;
    QString winget;
    QString manifestDirectory; // test manifest; empty uses the WinGet catalog
    QString logFile;
    QString language;          // app language code, e.g. "tr" or "pt-BR"
};
QStringList HelperArguments(const HelperLaunch& launch);

} // namespace okuflow::app_update
