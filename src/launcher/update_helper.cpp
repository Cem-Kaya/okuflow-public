#ifdef _WIN32
#include "update_helper.hpp"

#include "launcher_text.hpp"
#include "okuflow/app/windows_runtime_contract.hpp"

#include <commctrl.h>
#include <tlhelp32.h>

#include <atomic>
#include <cwctype>
#include <thread>

namespace okuflow::launcher {
namespace {

constexpr DWORD kApplicationExitMs = 2 * 60 * 1000;
constexpr DWORD kSiblingExitMs = 30 * 1000;
constexpr DWORD kInstallLimitMs = 2 * 60 * 60 * 1000;
constexpr DWORD kRebootRequiredToFinish = 0x8A150109;
constexpr DWORD kRebootInitiated = 0x8A15010B;
constexpr DWORD kCancelledByUser = 0x8A15010C;
constexpr DWORD kUpdateNotApplicable = 0x8A15002B;
constexpr DWORD kAlreadyInstalled = 0x8A150061;

std::wstring Lower(std::wstring text) {
    if (!text.empty()) CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
    return text;
}

// Lower-case absolute folder with one trailing separator, for prefix tests.
std::wstring FolderPrefix(const std::wstring& path) {
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    std::wstring full = length && length < buffer.size() ? buffer.substr(0, length) : path;
    for (auto& character : full) if (character == L'/') character = L'\\';
    while (full.size() > 3 && full.back() == L'\\') full.pop_back();
    return Lower(full) + L"\\";
}

bool Exists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

bool IsAbsolute(const std::wstring& path) {
    return path.size() > 2 && ((path[1] == L':' && (path[2] == L'\\' || path[2] == L'/')) ||
                               (path[0] == L'\\' && path[1] == L'\\'));
}

bool IsVersion(const std::wstring& text) {
    if (text.empty() || text.size() > 32 || text.front() == L'.' || text.back() == L'.') return false;
    int dots = 0;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] == L'.') {
            if (text[index - 1] == L'.') return false;
            ++dots;
        } else if (!std::iswdigit(text[index])) {
            return false;
        }
    }
    return dots >= 1 && dots <= 3;
}

class UpdateLog {
public:
    explicit UpdateLog(const std::wstring& path) {
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        if (!path.empty())
            file_ = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE)
            file_ = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    ~UpdateLog() { if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_); }
    UpdateLog(const UpdateLog&) = delete;
    UpdateLog& operator=(const UpdateLog&) = delete;

    HANDLE handle() const { return file_; }
    void Write(const std::wstring& line) {
        if (file_ == INVALID_HANDLE_VALUE) return;
        SYSTEMTIME time{};
        GetSystemTime(&time);
        wchar_t stamp[40]{};
        swprintf_s(stamp, L"%04u-%02u-%02uT%02u:%02u:%02uZ ", time.wYear, time.wMonth, time.wDay,
                   time.wHour, time.wMinute, time.wSecond);
        const std::wstring text = std::wstring(L"[okuflow-update] ") + stamp + line + L"\r\n";
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                              nullptr, 0, nullptr, nullptr);
        std::string utf8(static_cast<std::size_t>(bytes), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), utf8.data(), bytes,
                            nullptr, nullptr);
        DWORD written = 0;
        WriteFile(file_, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }

private:
    HANDLE file_{INVALID_HANDLE_VALUE};
};

// Image names of other processes started from the installation folder, such
// as a second OkuFlow window, its MCP server or the bundled adb.exe.
std::vector<std::wstring> ProcessesUnder(const std::wstring& rootPrefix) {
    std::vector<std::wstring> names;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return names;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    const DWORD self = GetCurrentProcessId();
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (entry.th32ProcessID == 0 || entry.th32ProcessID == self) continue;
        const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        if (!process) continue;
        std::wstring image(32768, L'\0');
        DWORD size = static_cast<DWORD>(image.size());
        if (QueryFullProcessImageNameW(process, 0, image.data(), &size)) {
            image.resize(size);
            if (Lower(image).rfind(rootPrefix, 0) == 0) names.push_back(entry.szExeFile);
        }
        CloseHandle(process);
    }
    CloseHandle(snapshot);
    return names;
}

std::wstring Hex(DWORD value) {
    wchar_t text[16]{};
    swprintf_s(text, L"0x%08X", value);
    return text;
}

std::wstring Format(Language language, Message message, const std::wstring& value) {
    std::wstring text = Translate(language, message);
    const std::size_t placeholder = text.find(L"%1");
    if (placeholder != std::wstring::npos) text.replace(placeholder, 2, value);
    return text;
}

void Inform(Language language, const std::wstring& heading, const std::wstring& body) {
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof(config);
    config.dwFlags = IsRightToLeft(language) ? TDF_RTL_LAYOUT : 0;
    config.dwCommonButtons = TDCBF_OK_BUTTON;
    config.pszWindowTitle = L"OkuFlow";
    config.pszMainIcon = TD_WARNING_ICON;
    config.pszMainInstruction = heading.c_str();
    config.pszContent = body.c_str();
    TaskDialogIndirect(&config, nullptr, nullptr, nullptr);
}

struct Outcome {
    int exit{kUpdateFinished};
    DWORD wingetExit{};
    std::wstring stillRunning;
};

Outcome PerformUpdate(const UpdateRequest& request, UpdateLog& log) {
    Outcome outcome;
    log.Write(L"updating to " + request.version + L" in " + request.root);
    if (const HANDLE application = OpenProcess(SYNCHRONIZE, FALSE, request.waitProcessId)) {
        const DWORD wait = WaitForSingleObject(application, kApplicationExitMs);
        CloseHandle(application);
        if (wait != WAIT_OBJECT_0) {
            log.Write(L"OkuFlow did not exit");
            outcome.exit = kUpdateStillRunning;
            outcome.stillRunning = L"OkuFlowApp.exe";
            return outcome;
        }
    }
    const std::wstring prefix = FolderPrefix(request.root);
    std::vector<std::wstring> running = ProcessesUnder(prefix);
    for (DWORD waited = 0; !running.empty() && waited < kSiblingExitMs; waited += 500) {
        Sleep(500);
        running = ProcessesUnder(prefix);
    }
    if (!running.empty()) {
        for (const auto& name : running) {
            if (outcome.stillRunning.find(name) != std::wstring::npos) continue;
            if (!outcome.stillRunning.empty()) outcome.stillRunning += L", ";
            outcome.stillRunning += name;
        }
        log.Write(L"still running from the installation folder: " + outcome.stillRunning);
        outcome.exit = kUpdateStillRunning;
        return outcome;
    }
    std::wstring command = WingetInstallCommandLine(request);
    log.Write(L"running " + command);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = log.handle();
    startup.hStdError = log.handle();
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                        &startup, &process)) {
        outcome.wingetExit = GetLastError();
        log.Write(L"WinGet could not start: " + Hex(outcome.wingetExit));
        outcome.exit = kUpdateInstallFailed;
        return outcome;
    }
    CloseHandle(process.hThread);
    const DWORD wait = WaitForSingleObject(process.hProcess, kInstallLimitMs);
    DWORD code = WAIT_TIMEOUT;
    if (wait == WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    outcome.wingetExit = code;
    log.Write(L"WinGet exit code " + Hex(code));
    if (code == 0 || code == kUpdateNotApplicable || code == kAlreadyInstalled) outcome.exit = kUpdateFinished;
    else if (code == kRebootRequiredToFinish || code == kRebootInitiated) outcome.exit = kUpdateRestartRequired;
    else outcome.exit = kUpdateInstallFailed;
    return outcome;
}

struct ProgressState {
    std::atomic<bool> done{false};
};

HRESULT CALLBACK ProgressCallback(HWND window, UINT notification, WPARAM, LPARAM, LONG_PTR data) {
    auto* state = reinterpret_cast<ProgressState*>(data);
    switch (notification) {
    case TDN_CREATED:
        SendMessageW(window, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 30);
        SendMessageW(window, TDM_ENABLE_BUTTON, IDCANCEL, FALSE);
        break;
    case TDN_TIMER:
        if (state->done.load()) {
            SendMessageW(window, TDM_ENABLE_BUTTON, IDCANCEL, TRUE);
            SendMessageW(window, TDM_CLICK_BUTTON, IDCANCEL, 0);
        }
        break;
    case TDN_BUTTON_CLICKED:
        // Closing the window cannot stop WinGet or the installer.
        return state->done.load() ? S_OK : S_FALSE;
    default:
        break;
    }
    return S_OK;
}

bool Relaunch(const std::wstring& root, UpdateLog& log) {
    const std::wstring launcher = root + L"\\oku_flow.exe";
    std::wstring command = QuoteWindowsArgument(launcher);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(launcher.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, root.c_str(),
                        &startup, &process)) {
        log.Write(L"could not open OkuFlow again: " + Hex(GetLastError()));
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    log.Write(L"opened OkuFlow again");
    return true;
}

std::wstring Value(int count, wchar_t** arguments, const wchar_t* name, bool* present = nullptr) {
    for (int index = 2; index + 1 < count; ++index) {
        if (std::wstring(arguments[index]) == name) {
            if (present) *present = true;
            return arguments[index + 1];
        }
    }
    if (present) *present = false;
    return {};
}

} // namespace

bool IsUpdateCommandLine(int count, wchar_t** arguments) {
    return count >= 2 && std::wstring(arguments[1]) == L"--okuflow-update";
}

std::optional<UpdateRequest> ParseUpdateRequest(int count, wchar_t** arguments) {
    if (!IsUpdateCommandLine(count, arguments)) return std::nullopt;
    UpdateRequest request;
    const std::wstring wait = Value(count, arguments, L"--wait");
    if (wait.empty() || wait.size() > 10) return std::nullopt;
    for (const wchar_t character : wait) if (!std::iswdigit(character)) return std::nullopt;
    const unsigned long long processId = std::wcstoull(wait.c_str(), nullptr, 10);
    if (processId == 0 || processId > MAXDWORD) return std::nullopt;
    request.waitProcessId = static_cast<DWORD>(processId);
    request.root = Value(count, arguments, L"--root");
    while (request.root.size() > 3 && (request.root.back() == L'\\' || request.root.back() == L'/'))
        request.root.pop_back();
    request.version = Value(count, arguments, L"--version");
    request.winget = Value(count, arguments, L"--winget");
    request.manifest = Value(count, arguments, L"--manifest");
    request.log = Value(count, arguments, L"--log");
    request.language = Value(count, arguments, L"--language");
    for (int index = 2; index < count; ++index)
        if (std::wstring(arguments[index]) == L"--no-window") request.showWindows = false;
    if (!IsAbsolute(request.root) || !Exists(request.root + L"\\oku_flow.exe") || !IsVersion(request.version) ||
        !IsAbsolute(request.winget) || (!request.manifest.empty() && !IsAbsolute(request.manifest)) ||
        (!request.log.empty() && !IsAbsolute(request.log)))
        return std::nullopt;
    return request;
}

std::wstring WingetInstallCommandLine(const UpdateRequest& request) {
    std::wstring command = QuoteWindowsArgument(request.winget) + L" install";
    if (request.manifest.empty())
        command += L" --id OkuFlow.OkuFlow --exact --source winget";
    else
        command += L" --manifest " + QuoteWindowsArgument(request.manifest);
    // Default silent-with-progress mode: the MSI shows its progress and
    // Windows can ask for administrator approval.
    command += L" --accept-package-agreements --accept-source-agreements --disable-interactivity";
    return command;
}

int RunUpdate(const UpdateRequest& request) {
    const Language language = request.language.empty()
        ? LanguageFromWindows(GetUserDefaultUILanguage())
        : LanguageFromCode(request.language);
    UpdateLog log(request.log);
    Outcome outcome;
    if (request.showWindows) {
        ProgressState state;
        std::thread worker([&] {
            outcome = PerformUpdate(request, log);
            state.done.store(true);
        });
        const std::wstring heading = Format(language, Message::UpdatingTitle, request.version);
        const std::wstring body = Translate(language, Message::UpdatingBody);
        // SmartScreen checks an unsigned installer while this window is open.
        const std::wstring footer = Translate(language, Message::SmartScreenHint);
        TASKDIALOGCONFIG config{};
        config.cbSize = sizeof(config);
        config.dwFlags = TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_CALLBACK_TIMER |
                         (IsRightToLeft(language) ? TDF_RTL_LAYOUT : 0);
        config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
        config.pszWindowTitle = L"OkuFlow";
        config.pszMainIcon = TD_INFORMATION_ICON;
        config.pszMainInstruction = heading.c_str();
        config.pszContent = body.c_str();
        config.pszFooter = footer.c_str();
        config.pszFooterIcon = TD_INFORMATION_ICON;
        config.pfCallback = ProgressCallback;
        config.lpCallbackData = reinterpret_cast<LONG_PTR>(&state);
        if (FAILED(TaskDialogIndirect(&config, nullptr, nullptr, nullptr))) {
            // Without a progress window the update still completes.
        }
        worker.join();
    } else {
        outcome = PerformUpdate(request, log);
    }

    switch (outcome.exit) {
    case kUpdateStillRunning:
        if (request.showWindows)
            Inform(language, Translate(language, Message::StillRunningTitle),
                   Format(language, Message::StillRunningBody, outcome.stillRunning));
        return kUpdateStillRunning;
    case kUpdateRestartRequired:
        if (request.showWindows)
            Inform(language, Translate(language, Message::RestartTitle), Translate(language, Message::RestartBody));
        return kUpdateRestartRequired;
    case kUpdateInstallFailed:
        // Cancelling administrator approval is the user's choice; reopen quietly.
        if (request.showWindows && outcome.wingetExit != kCancelledByUser)
            Inform(language, Translate(language, Message::UpdateFailedTitle),
                   Format(language, Message::UpdateFailedBody, Hex(outcome.wingetExit)));
        return Relaunch(request.root, log) ? kUpdateInstallFailed : kUpdateRelaunchFailed;
    default:
        return Relaunch(request.root, log) ? kUpdateFinished : kUpdateRelaunchFailed;
    }
}

} // namespace okuflow::launcher
#endif
