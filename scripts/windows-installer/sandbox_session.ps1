#requires -Version 7.0
# Shared Windows Sandbox launch for the host-side acceptance scripts
# (test_msi_sandbox.ps1, test_winget_update.ps1). Dot-source it, then call
# Invoke-OkuFlowSandboxSession.
#
# The Sandbox client window inherits the desktop it is started on. By default
# it starts on a private Win32 desktop (CreateDesktopW, never switched to), so
# nothing appears on the owner's screen while the guest runs its own session,
# UI and screenshots normally. -Visible starts it on the current desktop for
# watching a run. Only the session started here is ever closed.

if (-not ('OkuFlow.SandboxDesktop' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
namespace OkuFlow {
public static class SandboxDesktop {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct STARTUPINFO {
        public int cb; public string lpReserved; public string lpDesktop; public string lpTitle;
        public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
        public short wShowWindow, cbReserved2; public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
    }
    [StructLayout(LayoutKind.Sequential)]
    struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public int dwProcessId, dwThreadId; }
    delegate bool EnumWindowsProc(IntPtr window, IntPtr parameter);
    [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr CreateDesktop(string name, IntPtr device, IntPtr mode, uint flags, uint access, IntPtr attributes);
    [DllImport("user32.dll")] static extern bool CloseDesktop(IntPtr desktop);
    [DllImport("user32.dll")] static extern bool EnumDesktopWindows(IntPtr desktop, EnumWindowsProc callback, IntPtr parameter);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumWindowsProc callback, IntPtr parameter);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr window);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool CreateProcess(string application, string commandLine, IntPtr processAttributes, IntPtr threadAttributes,
        bool inheritHandles, uint flags, IntPtr environment, string directory, ref STARTUPINFO startup, out PROCESS_INFORMATION information);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);

    public static IntPtr Create(string name) {
        IntPtr desktop = CreateDesktop(name, IntPtr.Zero, IntPtr.Zero, 0, 0x10000000, IntPtr.Zero);
        if (desktop == IntPtr.Zero) throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateDesktopW failed");
        return desktop;
    }
    public static void Close(IntPtr desktop) { if (desktop != IntPtr.Zero) CloseDesktop(desktop); }
    public static int Start(string desktopName, string commandLine, string directory) {
        STARTUPINFO startup = new STARTUPINFO();
        startup.cb = Marshal.SizeOf(startup);
        startup.lpDesktop = "WinSta0\\" + desktopName;
        PROCESS_INFORMATION information;
        if (!CreateProcess(null, commandLine, IntPtr.Zero, IntPtr.Zero, false, 0, IntPtr.Zero, directory, ref startup, out information))
            throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateProcessW failed");
        CloseHandle(information.hThread);
        CloseHandle(information.hProcess);
        return information.dwProcessId;
    }
    // Visible top-level windows of a process on the caller's desktop (desktop
    // Zero) or on the given desktop.
    public static int Windows(int processId, IntPtr desktop) {
        int count = 0;
        EnumWindowsProc callback = (window, parameter) => {
            uint owner;
            GetWindowThreadProcessId(window, out owner);
            if (owner == (uint)processId && IsWindowVisible(window)) count++;
            return true;
        };
        if (desktop == IntPtr.Zero) EnumWindows(callback, IntPtr.Zero); else EnumDesktopWindows(desktop, callback, IntPtr.Zero);
        return count;
    }
}
}
'@
}

# Starts the Sandbox described by $Configuration, waits for the guest to write
# $ResultPath and returns the parsed result. Throws when the guest produces no
# evidence in time. The guest shuts itself down after writing its evidence;
# the client window that may remain ("The remote environment is shutting
# down") is closed here. A hidden client cannot be seen or closed by the owner,
# so it is always ended, which also ends a guest that never finished.
function Invoke-OkuFlowSandboxSession {
    param(
        [Parameter(Mandatory)][string]$SandboxExecutable,
        [Parameter(Mandatory)][string]$Configuration,
        [Parameter(Mandatory)][string]$ResultPath,
        [Parameter(Mandatory)][string]$WorkDirectory,
        [Parameter(Mandatory)][int]$TimeoutSeconds,
        [switch]$Visible
    )
    $launched = Get-Date
    # Callers wrap it in @() so the result is an array also under
    # Set-StrictMode (common.ps1), where .Count on one unrolled process fails.
    $ownSessions = { Get-Process WindowsSandboxRemoteSession -ErrorAction SilentlyContinue | Where-Object { $_.StartTime -ge $launched } }
    $desktop = [IntPtr]::Zero
    $child = $null
    try {
        if ($Visible) {
            $child = Start-Process -FilePath $SandboxExecutable -ArgumentList "`"$Configuration`"" -PassThru
        } else {
            $desktopName = 'OkuFlowSandbox_' + [Guid]::NewGuid().ToString('N').Substring(0, 12)
            $desktop = [OkuFlow.SandboxDesktop]::Create($desktopName)
            [void][OkuFlow.SandboxDesktop]::Start($desktopName, "`"$SandboxExecutable`" `"$Configuration`"", $WorkDirectory)
            $clientDeadline = [DateTime]::UtcNow.AddSeconds(120)
            while (-not @(& $ownSessions).Count -and [DateTime]::UtcNow -lt $clientDeadline) { Start-Sleep -Seconds 1 }
            $clients = @(& $ownSessions)
            if (-not $clients.Count) { throw "The Sandbox client did not start. See $(Split-Path $ResultPath)" }
            Start-Sleep -Seconds 5
            $shown = @($clients | Where-Object { [OkuFlow.SandboxDesktop]::Windows($_.Id, [IntPtr]::Zero) -gt 0 }).Count
            $hidden = @($clients | Where-Object { [OkuFlow.SandboxDesktop]::Windows($_.Id, $desktop) -gt 0 }).Count
            if ($shown) { Write-Warning 'The Sandbox window opened on the visible desktop.' }
            else { Write-Host "The Sandbox window is on private desktop $desktopName ($hidden window(s))." }
        }
        # New Windows Sandbox versions detach their RemoteSession from the
        # launcher. Guest evidence, rather than launcher lifetime, determines
        # completion.
        $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
        while (-not (Test-Path -LiteralPath $ResultPath) -and [DateTime]::UtcNow -lt $deadline) {
            Start-Sleep -Seconds 2
            if ($child) {
                $child.Refresh()
                if ($child.HasExited -and $child.ExitCode -ne 0) { throw "Sandbox launch failed (exit $($child.ExitCode)). See $(Split-Path $ResultPath)" }
            }
        }
        if (-not (Test-Path -LiteralPath $ResultPath)) { throw "Sandbox did not produce guest evidence within $TimeoutSeconds seconds. See $(Split-Path $ResultPath)" }
        return Get-Content -LiteralPath $ResultPath -Raw | ConvertFrom-Json
    } finally {
        # Each step is guarded so a failure here can never leave a hidden
        # Sandbox running where the owner cannot see or close it.
        try {
            if (Test-Path -LiteralPath $ResultPath) {
                $sessionDeadline = [DateTime]::UtcNow.AddSeconds(60)
                while (@(& $ownSessions).Count -and [DateTime]::UtcNow -lt $sessionDeadline) { Start-Sleep -Seconds 2 }
            }
        } catch { Write-Warning "Waiting for the Sandbox to close failed: $($_.Exception.Message)" }
        foreach ($session in @(& $ownSessions)) {
            try {
                if ($Visible) { if (Test-Path -LiteralPath $ResultPath) { [void]$session.CloseMainWindow() } }
                else { Stop-Process -Id $session.Id -Force -ErrorAction Stop }
            } catch { Write-Warning "Closing Sandbox session $($session.Id) failed: $($_.Exception.Message)" }
        }
        if (-not $Visible) {
            try {
                $closeDeadline = [DateTime]::UtcNow.AddSeconds(30)
                while (@(& $ownSessions).Count -and [DateTime]::UtcNow -lt $closeDeadline) { Start-Sleep -Seconds 1 }
                if (@(& $ownSessions).Count) { Write-Warning 'A hidden Sandbox session is still running; end WindowsSandboxRemoteSession.exe in Task Manager.' }
            } finally { [OkuFlow.SandboxDesktop]::Close($desktop) }
        }
    }
}
