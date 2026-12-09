#Requires -Version 7.0
[CmdletBinding()]
param([string]$EnvironmentFile = $env:GITHUB_ENV)

$ErrorActionPreference = 'Stop'
if (!$IsWindows) { throw 'Visual Studio setup requires Windows.' }
if (!$EnvironmentFile) { throw 'An Actions environment file or explicit -EnvironmentFile is required.' }
. (Join-Path $PSScriptRoot 'windows-build\resolve_vs.ps1')

$vs = Resolve-OkuFlowVsInstallation -Range '[17.0,)'
$installation = $vs.InstallationPath
$vswhere = Get-OkuFlowVsWherePath
$before = @{}
Get-ChildItem Env: | ForEach-Object { $before[$_.Name] = $_.Value }

# Use Microsoft's installed shell directly, without a JavaScript setup action.
# VsDevCmd also invokes vswhere by name; do not depend on current-directory search.
if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
    $env:PATH = (Split-Path $vswhere -Parent) + ';' + $env:PATH
}
if ($vs.LaunchVsDevShell) {
    & $vs.LaunchVsDevShell -VsInstallationPath $installation -VsWherePath $vswhere -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
} else {
    [void](Initialize-OkuFlowVsDevShell -Range '[17.0,)')
}
if ($env:VisualStudioVersion -notmatch '^(17|18|19)\.' -or $env:VSCMD_ARG_TGT_ARCH -ne 'x64' -or $env:VSCMD_ARG_HOST_ARCH -ne 'x64') {
    throw "The developer shell did not select Visual Studio 2022/2026+ x64 host/target (got VisualStudioVersion='$env:VisualStudioVersion')."
}
$compiler = (Get-Command cl.exe -ErrorAction Stop).Source
if (!$compiler.StartsWith($installation + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'The selected compiler is outside the discovered Visual Studio installation.'
}

# Each Actions step has a fresh shell. Preserve only developer-shell changes.
$lines = [Collections.Generic.List[string]]::new()
foreach ($entry in (Get-ChildItem Env: | Sort-Object Name)) {
    if (!$before.ContainsKey($entry.Name) -or $before[$entry.Name] -cne $entry.Value) {
        $delimiter = 'OKUFLOW_ENV_' + [Guid]::NewGuid().ToString('N')
        $lines.Add($entry.Name + '<<' + $delimiter)
        $lines.Add($entry.Value)
        $lines.Add($delimiter)
    }
}
[IO.File]::AppendAllLines($EnvironmentFile, $lines, [Text.UTF8Encoding]::new($false))
Write-Host "Visual Studio $env:VisualStudioVersion x64: $compiler"
