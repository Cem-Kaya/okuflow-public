#include "okuflow/app/app_update.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStandardPaths>

#ifdef _WIN32
#include <windows.h>
#include <msi.h>
#endif

namespace okuflow::app_update {
namespace {

QString ComparablePath(const QString& path)
{
    if (path.trimmed().isEmpty()) return {};
    const QFileInfo info(path);
    QString resolved = info.exists() ? info.canonicalFilePath() : info.absoluteFilePath();
    if (resolved.isEmpty()) resolved = info.absoluteFilePath();
    resolved = QDir::cleanPath(QDir::fromNativeSeparators(resolved));
    while (resolved.size() > 3 && resolved.endsWith(QLatin1Char('/'))) resolved.chop(1);
    return resolved.toCaseFolded();
}

#ifdef _WIN32
QString ProductProperty(const wchar_t* productCode, const wchar_t* property)
{
    DWORD length = 0;
    wchar_t empty[1]{};
    UINT status = MsiGetProductInfoW(productCode, property, empty, &length);
    if (status != ERROR_MORE_DATA && status != ERROR_SUCCESS) return {};
    std::wstring value(static_cast<size_t>(length) + 1, L'\0');
    DWORD capacity = length + 1;
    status = MsiGetProductInfoW(productCode, property, value.data(), &capacity);
    if (status != ERROR_SUCCESS) return {};
    value.resize(capacity);
    return QString::fromStdWString(value);
}

std::vector<InstalledProduct> InstalledProducts()
{
    std::vector<InstalledProduct> products;
    const std::wstring upgradeCode = QString::fromLatin1(kUpgradeCode).toStdWString();
    for (DWORD index = 0; index < 64; ++index) {
        wchar_t productCode[39]{};
        const UINT status = MsiEnumRelatedProductsW(upgradeCode.c_str(), 0, index, productCode);
        if (status != ERROR_SUCCESS) break;
        products.push_back({ProductProperty(productCode, INSTALLPROPERTY_VERSIONSTRING),
                            ProductProperty(productCode, INSTALLPROPERTY_INSTALLLOCATION)});
    }
    return products;
}
#endif

} // namespace

QVersionNumber ParseVersion(const QString& text)
{
    static const QRegularExpression pattern(QStringLiteral("^\\d{1,9}(\\.\\d{1,9}){1,3}$"));
    const QString trimmed = text.trimmed();
    if (!pattern.match(trimmed).hasMatch()) return {};
    return QVersionNumber::fromString(trimmed);
}

QString BundleRoot(const QString& applicationDirectory)
{
    if (applicationDirectory.trimmed().isEmpty()) return {};
    const QDir directory(applicationDirectory);
    if (directory.exists(QStringLiteral("oku_flow.exe"))) return directory.absolutePath();
    if (directory.dirName().compare(QStringLiteral("app"), Qt::CaseInsensitive) == 0) {
        QDir parent = directory;
        if (parent.cdUp() && parent.exists(QStringLiteral("oku_flow.exe"))) return parent.absolutePath();
    }
    return {};
}

std::optional<InstalledCopy> MatchInstalledCopy(const QString& bundleRoot,
                                                const std::vector<InstalledProduct>& products,
                                                const QString& programFiles)
{
    const QString root = ComparablePath(bundleRoot);
    if (root.isEmpty()) return std::nullopt;
    const QString defaultRoot = programFiles.trimmed().isEmpty()
        ? QString() : ComparablePath(QDir(programFiles).filePath(QStringLiteral("OkuFlow")));
    for (const auto& product : products) {
        const QVersionNumber version = ParseVersion(product.version);
        if (version.isNull()) continue;
        const QString expected = product.installLocation.trimmed().isEmpty()
            ? defaultRoot : ComparablePath(product.installLocation);
        if (expected.isEmpty() || expected != root) continue;
        const QString nativeRoot = QDir(bundleRoot).absolutePath();
        return InstalledCopy{version, nativeRoot, QDir(nativeRoot).filePath(QStringLiteral("oku_flow.exe"))};
    }
    return std::nullopt;
}

std::optional<InstalledCopy> DetectInstalledCopy(const QString& applicationDirectory)
{
#ifdef _WIN32
    const QString root = BundleRoot(applicationDirectory);
    if (root.isEmpty()) return std::nullopt;
    // A 64-bit process sees the 64-bit Program Files; ProgramW6432 names it
    // even for a 32-bit observer.
    QString programFiles = qEnvironmentVariable("ProgramW6432");
    if (programFiles.isEmpty()) programFiles = qEnvironmentVariable("ProgramFiles");
    return MatchInstalledCopy(root, InstalledProducts(), programFiles);
#else
    Q_UNUSED(applicationDirectory);
    return std::nullopt;
#endif
}

std::optional<QVersionNumber> ParseCatalogVersion(const QString& output, const QString& packageIdentifier)
{
    static const QRegularExpression lineBreaks(QStringLiteral("[\\r\\n]+"));
    static const QRegularExpression spaces(QStringLiteral("\\s+"));
    for (const QString& line : output.split(lineBreaks, Qt::SkipEmptyParts)) {
        const QStringList tokens = line.split(spaces, Qt::SkipEmptyParts);
        qsizetype identifier = -1;
        for (qsizetype index = 0; index < tokens.size(); ++index) {
            if (tokens.at(index).compare(packageIdentifier, Qt::CaseInsensitive) == 0) {
                identifier = index;
                break;
            }
        }
        if (identifier < 0) continue;
        for (qsizetype index = identifier + 1; index < tokens.size(); ++index) {
            const QVersionNumber version = ParseVersion(tokens.at(index));
            if (!version.isNull()) return version;
        }
    }
    return std::nullopt;
}

std::optional<QVersionNumber> ParseManifestVersion(const QString& yaml)
{
    static const QRegularExpression line(
        QStringLiteral("^PackageVersion:\\s*['\"]?([0-9.]+)['\"]?\\s*$"),
        QRegularExpression::MultilineOption);
    const auto match = line.match(yaml);
    if (!match.hasMatch()) return std::nullopt;
    const QVersionNumber version = ParseVersion(match.captured(1));
    if (version.isNull()) return std::nullopt;
    return version;
}

std::optional<QVersionNumber> ReadManifestDirectoryVersion(const QString& directory)
{
    QFile file(QDir(directory).filePath(QStringLiteral("%1.yaml").arg(QLatin1String(kPackageIdentifier))));
    if (!file.open(QIODevice::ReadOnly) || file.size() > 64 * 1024) return std::nullopt;
    return ParseManifestVersion(QString::fromUtf8(file.readAll()));
}

QStringList SearchArguments()
{
    return {QStringLiteral("search"), QStringLiteral("--id"), QString::fromLatin1(kPackageIdentifier),
            QStringLiteral("--exact"), QStringLiteral("--source"), QStringLiteral("winget"),
            QStringLiteral("--accept-source-agreements"), QStringLiteral("--disable-interactivity")};
}

QString FindWinget()
{
#ifdef _WIN32
    const QString localAppData = qEnvironmentVariable("LOCALAPPDATA");
    if (!localAppData.isEmpty()) {
        // App Installer's execution alias is a reparse point; read its own
        // attributes instead of following it.
        const QString alias = QDir::toNativeSeparators(
            QDir(localAppData).filePath(QStringLiteral("Microsoft/WindowsApps/winget.exe")));
        const DWORD attributes = GetFileAttributesW(reinterpret_cast<const wchar_t*>(alias.utf16()));
        if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY)) return alias;
    }
#endif
    return QDir::toNativeSeparators(QStandardPaths::findExecutable(QStringLiteral("winget")));
}

bool ShouldAnnounceUpdate(const QString& lastRunVersion, const QVersionNumber& current, bool existingSettings)
{
    if (current.isNull()) return false;
    const QVersionNumber previous = ParseVersion(lastRunVersion);
    if (previous.isNull()) return existingSettings && lastRunVersion.trimmed().isEmpty();
    return QVersionNumber::compare(current.normalized(), previous.normalized()) > 0;
}

QUrl ReleaseNotesUrl(const QVersionNumber& version)
{
    return QUrl(QStringLiteral("https://github.com/Cem-Kaya/okuflow-public/releases/tag/v%1")
                    .arg(version.toString()));
}

QStringList HelperArguments(const HelperLaunch& launch)
{
    QStringList arguments{QStringLiteral("--okuflow-update"),
                          QStringLiteral("--wait"), QString::number(launch.waitProcessId),
                          QStringLiteral("--root"), QDir::toNativeSeparators(launch.root),
                          QStringLiteral("--version"), launch.version.toString(),
                          QStringLiteral("--winget"), QDir::toNativeSeparators(launch.winget)};
    if (!launch.manifestDirectory.isEmpty())
        arguments << QStringLiteral("--manifest") << QDir::toNativeSeparators(launch.manifestDirectory);
    if (!launch.logFile.isEmpty())
        arguments << QStringLiteral("--log") << QDir::toNativeSeparators(launch.logFile);
    if (!launch.language.isEmpty())
        arguments << QStringLiteral("--language") << launch.language;
    return arguments;
}

} // namespace okuflow::app_update
