#Requires -Version 7.0
# Isolated Win32 desktop runner (CreateDesktopW on WinSta0, no SwitchDesktop).
# Launches a child command (such as ctest.exe) on a dedicated private desktop
# with a Job Object (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) so GUI tests run with
# real Win32 HWNDs, Qt Windows QPA, and D3D12 without ever stealing foreground
# focus or appearing on the owner's Default desktop.

function Initialize-OkuFlowPrivateDesktopType {
    if ('OkuFlow.PrivateDesktopRunner' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace OkuFlow {
    public static class PrivateDesktopRunner {
        private const uint GENERIC_ALL = 0x10000000;
        private const uint STARTF_USESTDHANDLES = 0x00000100;
        private const uint CREATE_NO_WINDOW = 0x08000000;
        private const uint CREATE_SUSPENDED = 0x00000004;
        private const uint CREATE_BREAKAWAY_FROM_JOB = 0x01000000;
        private const uint HANDLE_FLAG_INHERIT = 0x00000001;
        private const uint JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x00002000;
        private const int JobObjectExtendedLimitInformation = 9;
        private const uint INFINITE = 0xFFFFFFFF;
        private const uint WAIT_TIMEOUT = 0x00000102;

        [StructLayout(LayoutKind.Sequential)]
        private struct SECURITY_ATTRIBUTES {
            public int nLength;
            public IntPtr lpSecurityDescriptor;
            [MarshalAs(UnmanagedType.Bool)]
            public bool bInheritHandle;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct STARTUPINFO {
            public int cb;
            public string lpReserved;
            public string lpDesktop;
            public string lpTitle;
            public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute;
            public uint dwFlags;
            public short wShowWindow, cbReserved2;
            public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct PROCESS_INFORMATION {
            public IntPtr hProcess;
            public IntPtr hThread;
            public uint dwProcessId;
            public uint dwThreadId;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct JOBOBJECT_BASIC_LIMIT_INFORMATION {
            public long PerProcessUserTimeLimit;
            public long PerJobUserTimeLimit;
            public uint LimitFlags;
            public UIntPtr MinimumWorkingSetSize;
            public UIntPtr MaximumWorkingSetSize;
            public uint ActiveProcessLimit;
            public UIntPtr Affinity;
            public uint PriorityClass;
            public uint SchedulingClass;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct IO_COUNTERS {
            public ulong ReadOperationCount, WriteOperationCount, OtherOperationCount;
            public ulong ReadTransferCount, WriteTransferCount, OtherTransferCount;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct JOBOBJECT_EXTENDED_LIMIT_INFORMATION {
            public JOBOBJECT_BASIC_LIMIT_INFORMATION BasicLimitInformation;
            public IO_COUNTERS IoInfo;
            public UIntPtr ProcessMemoryLimit;
            public UIntPtr JobMemoryLimit;
            public UIntPtr PeakProcessMemoryUsed;
            public UIntPtr PeakJobMemoryUsed;
        }

        [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr CreateDesktop(string lpszDesktop, IntPtr lpszDevice, IntPtr pDevmode, uint dwFlags, uint dwDesiredAccess, IntPtr lpsa);

        [DllImport("user32.dll", SetLastError = true)]
        private static extern bool CloseDesktop(IntPtr hDesktop);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr CreateJobObject(IntPtr lpJobAttributes, string lpName);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool SetInformationJobObject(IntPtr hJob, int infoType, ref JOBOBJECT_EXTENDED_LIMIT_INFORMATION lpJobObjectInfo, uint cbJobObjectInfoLength);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool AssignProcessToJobObject(IntPtr hJob, IntPtr hProcess);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool TerminateJobObject(IntPtr hJob, uint uExitCode);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern uint ResumeThread(IntPtr hThread);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool CreatePipe(out IntPtr hReadPipe, out IntPtr hWritePipe, ref SECURITY_ATTRIBUTES lpPipeAttributes, uint nSize);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool SetHandleInformation(IntPtr hObject, uint dwMask, uint dwFlags);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool CreateProcess(string lpApplicationName, string lpCommandLine, IntPtr lpProcessAttributes, IntPtr lpThreadAttributes, bool bInheritHandles, uint dwCreationFlags, IntPtr lpEnvironment, string lpCurrentDirectory, ref STARTUPINFO lpStartupInfo, out PROCESS_INFORMATION lpProcessInformation);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern uint WaitForSingleObject(IntPtr hHandle, uint dwMilliseconds);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool GetExitCodeProcess(IntPtr hProcess, out uint lpExitCode);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool CloseHandle(IntPtr hObject);

        public static string QuoteArgument(string arg) {
            if (arg == null) return "\"\"";
            if (arg.Length > 0 && arg.IndexOfAny(new[] { ' ', '\t', '\n', '\v', '"' }) == -1) return arg;
            var sb = new StringBuilder();
            sb.Append('"');
            int backslashes = 0;
            foreach (char c in arg) {
                if (c == '\\') {
                    backslashes++;
                } else if (c == '"') {
                    sb.Append('\\', backslashes * 2 + 1);
                    sb.Append('"');
                    backslashes = 0;
                } else {
                    if (backslashes > 0) {
                        sb.Append('\\', backslashes);
                        backslashes = 0;
                    }
                    sb.Append(c);
                }
            }
            if (backslashes > 0) sb.Append('\\', backslashes * 2);
            sb.Append('"');
            return sb.ToString();
        }

        public static int Run(string desktopName, string executable, string[] args, string workingDirectory, string logFile, bool echoToConsole, int timeoutMs) {
            if (string.IsNullOrWhiteSpace(desktopName)) throw new ArgumentException("Desktop name is required.", nameof(desktopName));
            if (string.IsNullOrWhiteSpace(executable)) throw new ArgumentException("Executable is required.", nameof(executable));

            IntPtr hDesk = CreateDesktop(desktopName, IntPtr.Zero, IntPtr.Zero, 0, GENERIC_ALL, IntPtr.Zero);
            if (hDesk == IntPtr.Zero) {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateDesktopW failed for '" + desktopName + "'");
            }

            IntPtr hJob = IntPtr.Zero;
            IntPtr hRead = IntPtr.Zero;
            IntPtr hWrite = IntPtr.Zero;
            StreamWriter logWriter = null;
            try {
                hJob = CreateJobObject(IntPtr.Zero, null);
                if (hJob != IntPtr.Zero) {
                    var info = new JOBOBJECT_EXTENDED_LIMIT_INFORMATION();
                    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                    SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, ref info, (uint)Marshal.SizeOf(info));
                }

                var sa = new SECURITY_ATTRIBUTES {
                    nLength = Marshal.SizeOf(typeof(SECURITY_ATTRIBUTES)),
                    lpSecurityDescriptor = IntPtr.Zero,
                    bInheritHandle = true
                };
                if (!CreatePipe(out hRead, out hWrite, ref sa, 0)) {
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "CreatePipe failed");
                }
                SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

                var cmdParts = new List<string> { QuoteArgument(executable) };
                if (args != null) {
                    foreach (var a in args) cmdParts.Add(QuoteArgument(a));
                }
                string cmdLine = string.Join(" ", cmdParts);

                var si = new STARTUPINFO();
                si.cb = Marshal.SizeOf(si);
                si.lpDesktop = "WinSta0\\" + desktopName;
                si.dwFlags = STARTF_USESTDHANDLES;
                si.hStdOutput = hWrite;
                si.hStdError = hWrite;

                PROCESS_INFORMATION pi;
                uint flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
                if (!CreateProcess(null, cmdLine, IntPtr.Zero, IntPtr.Zero, true, flags, IntPtr.Zero, workingDirectory, ref si, out pi)) {
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateProcessW failed for '" + executable + "'");
                }

                CloseHandle(hWrite);
                hWrite = IntPtr.Zero;

                if (hJob != IntPtr.Zero) {
                    AssignProcessToJobObject(hJob, pi.hProcess);
                }

                if (!string.IsNullOrWhiteSpace(logFile)) {
                    var dir = Path.GetDirectoryName(logFile);
                    if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
                    logWriter = new StreamWriter(new FileStream(logFile, FileMode.Create, FileAccess.Write, FileShare.ReadWrite), new UTF8Encoding(false)) { AutoFlush = true };
                }

                var safeRead = new Microsoft.Win32.SafeHandles.SafeFileHandle(hRead, true);
                hRead = IntPtr.Zero;
                var readerThread = new Thread(() => {
                    using (var fs = new FileStream(safeRead, FileAccess.Read, 4096, false))
                    using (var sr = new StreamReader(fs, Encoding.UTF8, true)) {
                        string line;
                        while ((line = sr.ReadLine()) != null) {
                            if (logWriter != null) logWriter.WriteLine(line);
                            if (echoToConsole) Console.Out.WriteLine(line);
                        }
                    }
                }) { IsBackground = true };
                readerThread.Start();

                ResumeThread(pi.hThread);
                try {
                    uint waitMs = timeoutMs > 0 ? (uint)timeoutMs : INFINITE;
                    uint waited = WaitForSingleObject(pi.hProcess, waitMs);
                    if (waited == WAIT_TIMEOUT) {
                        if (hJob != IntPtr.Zero) TerminateJobObject(hJob, 124);
                        WaitForSingleObject(pi.hProcess, 5000);
                        readerThread.Join(5000);
                        return 124;
                    }
                    uint exitCode = 1;
                    GetExitCodeProcess(pi.hProcess, out exitCode);
                    if (hJob != IntPtr.Zero) TerminateJobObject(hJob, exitCode);
                    readerThread.Join(5000);
                    return (int)exitCode;
                } finally {
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                }
            } finally {
                if (logWriter != null) logWriter.Dispose();
                if (hWrite != IntPtr.Zero) CloseHandle(hWrite);
                if (hRead != IntPtr.Zero) CloseHandle(hRead);
                if (hJob != IntPtr.Zero) CloseHandle(hJob);
                CloseDesktop(hDesk);
            }
        }
    }
}
'@
}

function Invoke-OkuFlowOnPrivateDesktop {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)][string]$Executable,
        [string[]]$ArgumentList = @(),
        [string]$WorkingDirectory = (Get-Location).Path,
        [string]$LogFile = '',
        [string]$DesktopName = ('OkuFlowTest_' + [Guid]::NewGuid().ToString('N').Substring(0, 12)),
        [int]$TimeoutSeconds = 0,
        [switch]$Quiet
    )
    Initialize-OkuFlowPrivateDesktopType
    $timeoutMs = if ($TimeoutSeconds -gt 0) { $TimeoutSeconds * 1000 } else { 0 }
    return [OkuFlow.PrivateDesktopRunner]::Run($DesktopName, $Executable, $ArgumentList, $WorkingDirectory, $LogFile, (-not $Quiet), $timeoutMs)
}
