#Requires -Version 7.0
<#
.SYNOPSIS
    Unified Visual Studio 2022/2026+ and Qt 6 discovery for OkuFlow scripts.
.DESCRIPTION
    Discovers installed Visual Studio C++ x64 toolchains (VS 17.x and 18.x+,
    defaulting to '[17.0,)') via vswhere -all and file-level verification of
    VsDevCmd.bat, Microsoft.VCToolsVersion.default.txt, and Hostx64\x64\cl.exe.
    Also normalizes Qt 6 prefix / CMake package paths (resolving the Windows
    case-insensitive QT6_DIR vs Qt6_DIR collision).

    Can be dot-sourced for PowerShell helpers or invoked directly from batch
    scripts with -PrintVsDevCmd / -PrintInstallationPath / -PrintDumpbin /
    -PrintQtPrefix / -Json.
#>
[CmdletBinding()]
param(
    [string]$VersionRange = '[17.0,)',
    [int]$Major = 0,
    [switch]$PrintVsDevCmd,
    [switch]$PrintInstallationPath,
    [switch]$PrintDumpbin,
    [switch]$PrintQtPrefix,
    [switch]$Json
)

function Get-OkuFlowVsWherePath {
    Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
}

function Test-OkuFlowVsCandidate([string]$InstallationPath, [string]$InstallationVersion, [bool]$IsComplete) {
    if ([string]::IsNullOrWhiteSpace($InstallationPath)) { return $null }
    $root = [IO.Path]::GetFullPath($InstallationPath.Trim()).TrimEnd('\', '/')
    $vsDevCmd = Join-Path $root 'Common7\Tools\VsDevCmd.bat'
    $launchPs1 = Join-Path $root 'Common7\Tools\Launch-VsDevShell.ps1'
    $defaultVerFile = Join-Path $root 'VC\Auxiliary\Build\Microsoft.VCToolsVersion.default.txt'
    if (-not (Test-Path -LiteralPath $vsDevCmd -PathType Leaf)) { return $null }
    if (-not (Test-Path -LiteralPath $defaultVerFile -PathType Leaf)) { return $null }
    $vcToolsVersion = (Get-Content -LiteralPath $defaultVerFile -Raw).Trim()
    if ([string]::IsNullOrWhiteSpace($vcToolsVersion)) { return $null }
    $clPath = Join-Path $root "VC\Tools\MSVC\$vcToolsVersion\bin\Hostx64\x64\cl.exe"
    $dumpbinPath = Join-Path $root "VC\Tools\MSVC\$vcToolsVersion\bin\Hostx64\x64\dumpbin.exe"
    if (-not (Test-Path -LiteralPath $clPath -PathType Leaf)) { return $null }

    $parsedVersion = $null
    if (-not [string]::IsNullOrWhiteSpace($InstallationVersion)) {
        try { $parsedVersion = [version]($InstallationVersion -replace '[^0-9.].*$', '') } catch {}
    }
    $majorVersion = if ($parsedVersion) { $parsedVersion.Major } else { 0 }
    if ($majorVersion -eq 0) {
        if ($root -match '\\(18|2026)\\') { $majorVersion = 18 }
        elseif ($root -match '\\(17|2022)\\') { $majorVersion = 17 }
    }
    $cmakeBin = Join-Path $root 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin'
    $ninjaBin = Join-Path $root 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja'

    [pscustomobject]@{
        InstallationPath    = $root
        InstallationVersion = $InstallationVersion
        ParsedVersion       = if ($parsedVersion) { $parsedVersion } else { [version]'0.0.0.0' }
        Major               = $majorVersion
        IsComplete          = $IsComplete
        VsDevCmd            = $vsDevCmd
        LaunchVsDevShell    = if (Test-Path -LiteralPath $launchPs1 -PathType Leaf) { $launchPs1 } else { $null }
        VcToolsVersion      = $vcToolsVersion
        ClPath              = $clPath
        DumpbinPath         = if (Test-Path -LiteralPath $dumpbinPath -PathType Leaf) { $dumpbinPath } else { $null }
        CmakeBinDir         = if (Test-Path -LiteralPath (Join-Path $cmakeBin 'cmake.exe') -PathType Leaf) { $cmakeBin } else { $null }
        NinjaBinDir         = if (Test-Path -LiteralPath (Join-Path $ninjaBin 'ninja.exe') -PathType Leaf) { $ninjaBin } else { $null }
    }
}

function Find-OkuFlowVsInstallations {
    [CmdletBinding()]
    param(
        [string]$Range = '[17.0,)',
        [int]$RequiredMajor = 0
    )
    if ($RequiredMajor -eq 0 -and $env:OKUFLOW_VS_MAJOR -match '^\d+$') {
        $RequiredMajor = [int]$env:OKUFLOW_VS_MAJOR
    }
    $vswhere = Get-OkuFlowVsWherePath
    $candidates = [Collections.Generic.List[object]]::new()
    $seenRoots = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)

    if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
        $raw = & $vswhere -all -products '*' -version $Range -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -format json 2>$null
        if ($LASTEXITCODE -eq 0 -and -not [string]::IsNullOrWhiteSpace(($raw -join ''))) {
            $parsed = ($raw -join "`n") | ConvertFrom-Json
            foreach ($item in @($parsed)) {
                $cand = Test-OkuFlowVsCandidate -InstallationPath ([string]$item.installationPath) `
                    -InstallationVersion ([string]$item.installationVersion) `
                    -IsComplete ([bool]$item.isComplete)
                if ($cand -and $seenRoots.Add($cand.InstallationPath)) {
                    $candidates.Add($cand)
                }
            }
        }
    }

    # Standard installation fallbacks when vswhere is absent or an instance is mid-update.
    foreach ($fallback in @(
        @{ Path = 'C:\Program Files\Microsoft Visual Studio\18\Community'; Ver = '18.0.0.0' },
        @{ Path = 'C:\Program Files\Microsoft Visual Studio\18\Professional'; Ver = '18.0.0.0' },
        @{ Path = 'C:\Program Files\Microsoft Visual Studio\18\Enterprise'; Ver = '18.0.0.0' },
        @{ Path = 'C:\Program Files\Microsoft Visual Studio\18\BuildTools'; Ver = '18.0.0.0' },
        @{ Path = 'C:\Program Files\Microsoft Visual Studio\2022\Community'; Ver = '17.0.0.0' },
        @{ Path = 'C:\Program Files\Microsoft Visual Studio\2022\Professional'; Ver = '17.0.0.0' },
        @{ Path = 'C:\Program Files\Microsoft Visual Studio\2022\Enterprise'; Ver = '17.0.0.0' },
        @{ Path = 'C:\Program Files\Microsoft Visual Studio\2022\BuildTools'; Ver = '17.0.0.0' }
    )) {
        if (Test-Path -LiteralPath $fallback.Path -PathType Container) {
            $cand = Test-OkuFlowVsCandidate -InstallationPath $fallback.Path -InstallationVersion $fallback.Ver -IsComplete $false
            if ($cand -and $seenRoots.Add($cand.InstallationPath)) {
                $candidates.Add($cand)
            }
        }
    }

    if ($RequiredMajor -gt 0) {
        $candidates = [Collections.Generic.List[object]]::new([object[]]@($candidates | Where-Object { $_.Major -eq $RequiredMajor }))
    }

    # Prefer highest major/version, breaking ties in favor of complete installations.
    @($candidates | Sort-Object -Property @{ Expression = { $_.ParsedVersion }; Descending = $true }, @{ Expression = { [int]$_.IsComplete }; Descending = $true })
}

function Resolve-OkuFlowVsInstallation {
    [CmdletBinding()]
    param(
        [string]$Range = '[17.0,)',
        [int]$RequiredMajor = 0
    )
    $all = @(Find-OkuFlowVsInstallations -Range $Range -RequiredMajor $RequiredMajor)
    if (-not $all.Count) {
        $detail = if ($RequiredMajor -gt 0) { "Visual Studio $RequiredMajor.x" } else { "Visual Studio 2022/2026+ ($Range)" }
        throw "$detail C++ x64 build tools were not found. Install the Desktop development with C++ workload."
    }
    return $all[0]
}

function Initialize-OkuFlowVsDevShell {
    [CmdletBinding()]
    param(
        [string]$Range = '[17.0,)',
        [int]$RequiredMajor = 0
    )
    $vs = Resolve-OkuFlowVsInstallation -Range $Range -RequiredMajor $RequiredMajor
    $vswhere = Get-OkuFlowVsWherePath
    if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
        $env:PATH = (Split-Path $vswhere -Parent) + ';' + $env:PATH
    }
    $env:VSCMD_SKIP_SENDTELEMETRY = '1'
    $env:VSINSTALLDIR = $null
    $environment = & $env:ComSpec /d /c "call `"$($vs.VsDevCmd)`" -no_logo -arch=x64 -host_arch=x64 >nul && set"
    if ($LASTEXITCODE -ne 0) { throw "VsDevCmd failed for $($vs.InstallationPath)." }
    foreach ($line in $environment) {
        if ($line -match '^([^=]+)=(.*)$') {
            [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process')
        }
    }
    if ($env:VSCMD_ARG_TGT_ARCH -ne 'x64' -or $env:VSCMD_ARG_HOST_ARCH -ne 'x64') {
        throw "Developer shell did not select x64 host/target for $($vs.InstallationPath)."
    }
    if ($vs.Major -ge 17 -and $env:VisualStudioVersion -and $env:VisualStudioVersion -notmatch "^$($vs.Major)\.") {
        throw "Expected Visual Studio $($vs.Major).x environment; got '$env:VisualStudioVersion'."
    }
    $cl = (Get-Command cl.exe -CommandType Application -ErrorAction Stop).Source
    if (-not $cl.StartsWith($vs.InstallationPath + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw "Active compiler '$cl' is outside selected Visual Studio root '$($vs.InstallationPath)'."
    }
    return $vs
}

function Resolve-OkuFlowQtPrefix {
    [CmdletBinding()]
    param(
        [string]$ExplicitPrefix = '',
        [string]$DefaultPrefix = 'C:\Qt\6.12.0\msvc2022_64'
    )
    $userQt6 = [Environment]::GetEnvironmentVariable('QT6_DIR', 'User')
    $machineQt6 = [Environment]::GetEnvironmentVariable('QT6_DIR', 'Machine')
    $candidates = @(
        $ExplicitPrefix,
        $env:QT_PREFIX,
        $env:QT6_DIR,
        $env:QT_ROOT_DIR,
        $userQt6,
        $machineQt6,
        $DefaultPrefix
    ) | Where-Object { -not [string]::IsNullOrWhiteSpace($_) }

    foreach ($raw in $candidates) {
        $p = [IO.Path]::GetFullPath($raw.Trim().Trim('"')).TrimEnd('\', '/')
        # Case 1: path is already the Qt prefix (contains lib/cmake/Qt6/Qt6Config.cmake or bin/qmake.exe)
        if ((Test-Path -LiteralPath (Join-Path $p 'lib\cmake\Qt6\Qt6Config.cmake') -PathType Leaf) -or
            (Test-Path -LiteralPath (Join-Path $p 'bin\qmake.exe') -PathType Leaf)) {
            return $p
        }
        # Case 2: path is the CMake package dir (<prefix>/lib/cmake/Qt6)
        if (Test-Path -LiteralPath (Join-Path $p 'Qt6Config.cmake') -PathType Leaf) {
            $prefix = [IO.Path]::GetFullPath((Join-Path $p '..\..\..')).TrimEnd('\', '/')
            if (Test-Path -LiteralPath (Join-Path $prefix 'bin\qmake.exe') -PathType Leaf) {
                return $prefix
            }
        }
    }
    return $null
}

# CLI invocation mode (when executed directly rather than dot-sourced)
if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    if ($PrintQtPrefix) {
        $qt = Resolve-OkuFlowQtPrefix
        if (-not $qt) { throw 'Qt 6 prefix could not be resolved.' }
        Write-Output $qt
        exit 0
    }
    $vs = Resolve-OkuFlowVsInstallation -Range $VersionRange -RequiredMajor $Major
    if ($PrintVsDevCmd) { Write-Output $vs.VsDevCmd; exit 0 }
    if ($PrintInstallationPath) { Write-Output $vs.InstallationPath; exit 0 }
    if ($PrintDumpbin) {
        if (-not $vs.DumpbinPath) { throw "dumpbin.exe not found under $($vs.InstallationPath)." }
        Write-Output $vs.DumpbinPath
        exit 0
    }
    if ($Json) { $vs | ConvertTo-Json -Depth 4; exit 0 }
}
