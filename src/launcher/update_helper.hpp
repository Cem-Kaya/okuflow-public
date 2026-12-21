#pragma once

// Update mode of the launcher. OkuFlow copies oku_flow.exe to a private
// temporary folder and starts it with --okuflow-update; the copy waits for
// OkuFlow to close, runs WinGet and opens the installed OkuFlow again. Only
// Windows and the static C++ runtime are needed, so the installer can replace
// every file in the installation folder meanwhile.
#include <windows.h>

#include <optional>
#include <string>
#include <vector>

namespace okuflow::launcher {

struct UpdateRequest {
    DWORD waitProcessId{};
    std::wstring root;     // installation folder holding oku_flow.exe
    std::wstring version;  // version being installed, shown to the user
    std::wstring winget;   // winget.exe resolved by OkuFlow
    std::wstring manifest; // validation only: a local manifest directory
    std::wstring log;      // optional log file for WinGet output and steps
    std::wstring language; // OkuFlow UI language code, e.g. "tr" or "pt-BR"
    bool showWindows{true};
};

enum UpdateExit : int {
    kUpdateFinished = 0,
    kUpdateInvalid = 1,
    kUpdateStillRunning = 2,
    kUpdateInstallFailed = 3,
    kUpdateRestartRequired = 4,
    kUpdateRelaunchFailed = 5,
};

// True when the command line asks for update mode (first argument).
bool IsUpdateCommandLine(int count, wchar_t** arguments);
// Validated request, or nullopt when an option is missing or malformed.
std::optional<UpdateRequest> ParseUpdateRequest(int count, wchar_t** arguments);
// WinGet command line for the request (catalog package or local manifest).
std::wstring WingetInstallCommandLine(const UpdateRequest& request);
int RunUpdate(const UpdateRequest& request);

} // namespace okuflow::launcher
