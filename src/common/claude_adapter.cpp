#include "okuflow/common/claude_adapter.hpp"

#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QVersionNumber>
#include <windows.h>
#include <winver.h>

namespace okuflow::claude {
namespace {
constexpr auto ArchiveHash = "85c91056fc299783b94dbb2bf73589b8f13b5ed77320baefcf75f867ea39222b";
constexpr auto BinaryHash = "7adc6ca126d65b8b7b354c387f5cfc4f91532235347668a48b02357fa7954ffa";
constexpr qint64 BinaryBytes = 119037952;
constexpr auto Binary = "claude-agent-acp.exe";
constexpr auto Receipt = "claude.path";

QString Clean(const QString& value)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(value));
}

bool Local(const QString& path)
{
    return path.size()>=3 && path[0].isLetter() && path.mid(1,2)==":/" &&
           !path.mid(2).contains(':') && !path.contains(QChar::Null) && !path.contains('\n') && !path.contains('\r') &&
           GetDriveTypeW(path.left(3).toStdWString().c_str())!=DRIVE_REMOTE;
}

// Refuse links and junctions, including existing parents of a new cache.
bool Ordinary(QString path)
{
    path=Clean(path);
    if (!Local(path)) return false;
    while (path.size()>3) {
        const auto attrs=GetFileAttributesW(QDir::toNativeSeparators(path).toStdWString().c_str());
        if (attrs==INVALID_FILE_ATTRIBUTES) {
            const auto error=GetLastError();
            if (error!=ERROR_FILE_NOT_FOUND && error!=ERROR_PATH_NOT_FOUND) return false;
        } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
            return false;
        }
        path=QFileInfo(path).absolutePath();
    }
    return true;
}

// Deny write/delete sharing from hash verification through extraction/launch.
std::shared_ptr<void> LockVerified(const QString& path,qint64 size,const char* digest,const Progress* progress=nullptr)
{
    if (!Ordinary(path)) return {};
    const auto file=CreateFileW(QDir::toNativeSeparators(path).toStdWString().c_str(),GENERIC_READ,FILE_SHARE_READ,
                                nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
    if (file==INVALID_HANDLE_VALUE) return {};
    std::shared_ptr<void> locked(file,CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file,&info) || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))
        || info.nFileSizeHigh || info.nFileSizeLow!=size) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    QByteArray chunk(512*1024,Qt::Uninitialized);
    while (size>0) {
        DWORD n=0;
        if ((progress && progress->canceled) || !ReadFile(file,chunk.data(),DWORD(chunk.size()),&n,nullptr) || !n) return {};
        hash.addData(QByteArrayView(chunk.constData(),n));
        size-=n;
    }
    if (size || hash.result().toHex()!=digest) return {};
    return locked;
}

bool Download(const QString& file,Progress& progress)
{
    QFile out(file);
    if (!out.open(QIODevice::WriteOnly|QIODevice::NewOnly)) return false;
    const QUrl url(QStringLiteral("https://github.com/agentclientprotocol/claude-agent-acp/releases/download/"
                                 "v%1/claude-agent-acp-windows-x64.zip").arg(Version));
    QNetworkAccessManager manager;
    QNetworkRequest request(url);
    request.setTransferTimeout(30000);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,QNetworkRequest::UserVerifiedRedirectPolicy);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute,QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute,QNetworkRequest::Manual);
    request.setMaximumRedirectsAllowed(3);
    auto* reply=manager.get(request);
    reply->setReadBufferSize(512*1024);
    QEventLoop loop;
    QObject::connect(reply,&QNetworkReply::redirected,reply,[reply](const QUrl& target) {
        if (IsReleaseUrl(target)) reply->redirectAllowed();
        else reply->abort();
    });
    const auto drain=[&] {
        const auto bytes=reply->readAll();
        if (progress.canceled || out.size()+bytes.size()>ArchiveBytes || out.write(bytes)!=bytes.size()) {
            reply->abort();
            return false;
        }
        progress.bytes=out.size();
        return true;
    };
    QObject::connect(reply,&QNetworkReply::readyRead,&loop,drain);
    QObject::connect(reply,&QNetworkReply::finished,&loop,&QEventLoop::quit);
    QTimer cancel;
    QObject::connect(&cancel,&QTimer::timeout,&loop,[&] {if (progress.canceled) reply->abort();});
    cancel.start(100);
    QTimer::singleShot(10*60*1000,reply,&QNetworkReply::abort);
    if (!reply->isFinished()) loop.exec();
    return reply->error()==QNetworkReply::NoError && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()==200 &&
        IsReleaseUrl(reply->url()) && drain() && out.flush() && out.size()==ArchiveBytes;
}

bool Extract(const QString& archive,const QString& program,Progress& progress)
{
    const auto locked=LockVerified(archive,ArchiveBytes,ArchiveHash,&progress);
    if (!locked || progress.canceled) return false;
    wchar_t system[MAX_PATH]{};
    const auto length=GetSystemDirectoryW(system,MAX_PATH);
    if (!length || length>=MAX_PATH) return false;
    const auto directory=QString::fromWCharArray(system);
    QProcess tar;
    tar.setWorkingDirectory(directory);
    tar.setStandardOutputFile(program);
    tar.setStandardErrorFile(QProcess::nullDevice());
    tar.setStandardInputFile(QProcess::nullDevice());
    // Extract exactly one member to stdout. Never deploy the bundled Claude
    // executable or use paths from archive entries as local destinations.
    tar.start(directory+"/tar.exe",{"-xOf",QDir::toNativeSeparators(archive),Binary});
    if (!tar.waitForStarted(5000)) return false;
    QDeadlineTimer deadline(60000);
    while (tar.state()!=QProcess::NotRunning) {
        if (progress.canceled || deadline.hasExpired() || QFileInfo(program).size()>BinaryBytes) {
            tar.kill();
            tar.waitForFinished(2000);
            return false;
        }
        tar.waitForFinished(100);
    }
    return tar.exitStatus()==QProcess::NormalExit && tar.exitCode()==0 &&
           bool(LockVerified(program,BinaryBytes,BinaryHash,&progress));
}
} // namespace

QString AdapterRoot()
{
    const auto local=QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    return local.isEmpty() ? QString() : Clean(local+"/OkuFlow/agents/claude-agent-acp");
}

QString AdapterPath(const QString& root,const QString& code)
{
    if (root.isEmpty() || code.isEmpty()) return {};
    const auto key=QCryptographicHash::hash(Clean(code).toCaseFolded().toUtf8(),QCryptographicHash::Sha256);
    return Clean(root)+"/"+Version+"/"+QString::fromLatin1(key.toHex())+"/"+Binary;
}

bool IsManaged(const QString& program)
{
    const auto root=AdapterRoot();
    return !root.isEmpty() && Clean(program).startsWith(root+"/",Qt::CaseInsensitive);
}

bool IsReleaseUrl(const QUrl& url)
{
    return url.isValid() && url.scheme()=="https" && url.userInfo().isEmpty() && url.port(443)==443 &&
           (url.host()=="github.com" || url.host()=="release-assets.githubusercontent.com");
}

QString CodeVersion(const QString& code)
{
    const auto path=Clean(code);
    if (!Local(path) || QFileInfo(path).fileName().compare("claude.exe",Qt::CaseInsensitive) || !QFileInfo(path).isFile()) return {};
    const auto file=QDir::toNativeSeparators(path).toStdWString();
    DWORD ignored{};
    const auto size=GetFileVersionInfoSizeW(file.c_str(),&ignored);
    if (!size || size>4*1024*1024) return {};
    QByteArray buffer(size,Qt::Uninitialized);
    void* value=nullptr;
    UINT length=0;
    if (!GetFileVersionInfoW(file.c_str(),0,size,buffer.data()) ||
        !VerQueryValueW(buffer.data(),L"\\",&value,&length) || length<sizeof(VS_FIXEDFILEINFO)) return {};
    const auto* info=static_cast<const VS_FIXEDFILEINFO*>(value);
    if (info->dwSignature!=VS_FFI_SIGNATURE) return {};
    return QVersionNumber(HIWORD(info->dwProductVersionMS),LOWORD(info->dwProductVersionMS),
                          HIWORD(info->dwProductVersionLS)).toString();
}

VerifiedLaunch Verify(const QString& root,const QString& program)
{
    const auto receipt=QFileInfo(program).dir().filePath(Receipt);
    if (!Ordinary(receipt)) return {};
    QFile binding(receipt);
    if (!binding.open(QIODevice::ReadOnly) || binding.size()>32768) return {};
    const auto code=QString::fromUtf8(binding.readAll());
    if (Clean(program).compare(AdapterPath(root,code),Qt::CaseInsensitive) ||
        QVersionNumber::fromString(CodeVersion(code))<QVersionNumber::fromString(MinCodeVersion)) return {};
    auto lock=LockVerified(program,BinaryBytes,BinaryHash);
    if (!lock) return {};
    return {QDir::toNativeSeparators(code),std::move(lock)};
}

QString Install(const QString& root,const QString& code,Progress& progress,const QString& archive)
{
    const auto program=AdapterPath(root,code);
    if (progress.canceled || program.isEmpty() || !Ordinary(program) ||
        QVersionNumber::fromString(CodeVersion(code))<QVersionNumber::fromString(MinCodeVersion)) return {};
    const auto directory=QFileInfo(program).absolutePath();
    if (QFileInfo::exists(directory)) {
        // Reuse only a complete, exact match. Never overwrite an unknown file.
        return Verify(root,program).imageLock && !progress.canceled ? program : QString();
    }
    const auto parent=QFileInfo(directory).absolutePath();
    if (!QDir().mkpath(parent) || !Ordinary(parent)) return {};
    QTemporaryDir stage(parent+"/setup-XXXXXX");
    if (!stage.isValid() || !Ordinary(stage.path())) return {};
    const auto zip=archive.isEmpty() ? stage.filePath("release.zip") : archive;
    if (archive.isEmpty() && !Download(zip,progress)) return {};
    if (!Extract(zip,stage.filePath(Binary),progress) || progress.canceled) return {};
    if (archive.isEmpty() && !QFile::remove(zip)) return {};
    QFile binding(stage.filePath(Receipt));
    const auto bytes=Clean(code).toUtf8();
    if (!binding.open(QIODevice::WriteOnly|QIODevice::NewOnly) || binding.write(bytes)!=bytes.size() || !binding.flush()) return {};
    binding.close();
    if (progress.canceled || !QDir().rename(stage.path(),directory)) return {};
    stage.setAutoRemove(false);
    return program;
}

} // namespace okuflow::claude
