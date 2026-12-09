#requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$RepositoryPath,
    [Parameter(Mandatory)][string]$BuildDirectory,
    [switch]$ConfigurationOnly
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'windows-build\resolve_vs.ps1')

if ($env:CMAKE_GENERATOR -and $env:CMAKE_GENERATOR -ne 'Ninja') {
    throw 'Release bundles require Ninja. Select a fresh OKUFLOW_BUNDLE_BUILD_DIR when changing generators; existing caches are never deleted automatically.'
}
if ($env:CMAKE_ARGS -match '(?i)(^|\s|\")(-G|--generator)(\S|\s|$)') {
    throw 'Select the required Ninja generator through CMAKE_GENERATOR, not CMAKE_ARGS. Set OKUFLOW_BUNDLE_BUILD_DIR to a fresh directory when changing generators; caches are never deleted automatically.'
}
$cachePath = Join-Path ([IO.Path]::GetFullPath($BuildDirectory)) 'CMakeCache.txt'
if (Test-Path -LiteralPath $cachePath) {
    $cache = @{}
    foreach ($line in Get-Content -LiteralPath $cachePath) {
        if ($line -match '^([^#/:][^:]*):[^=]*=(.*)$') { $cache[$Matches[1]] = $Matches[2] }
    }
    $source = [IO.Path]::GetFullPath($RepositoryPath).TrimEnd('\','/')
    if ($cache.CMAKE_GENERATOR -ne 'Ninja' -or
        -not $cache.CMAKE_HOME_DIRECTORY -or
        [IO.Path]::GetFullPath($cache.CMAKE_HOME_DIRECTORY).TrimEnd('\','/') -ne $source -or
        $cache.CMAKE_BUILD_TYPE -ne 'Release' -or
        $cache.OKUFLOW_CUDA_ARCH_PROFILE -eq 'native') {
        throw 'Bundle cache is incompatible with Ninja/Release (or uses native dev CUDA profile) or belongs to another checkout. Set OKUFLOW_BUNDLE_BUILD_DIR to a fresh directory; existing caches are never deleted automatically.'
    }
}
if ($ConfigurationOnly) {
    Write-Output 'PASS: bundle configuration only; toolchain identity and Qt readiness remain unchecked.'
    return
}
if ($env:VSCMD_VER -notmatch '^(17|18|19)\.' -or $env:VSCMD_ARG_TGT_ARCH -ne 'x64' -or $env:VSCMD_ARG_HOST_ARCH -ne 'x64') {
    throw 'Initialize the Visual Studio x64 developer environment before bundle validation.'
}
# Environment claims alone are not compiler identity. Independently confirm
# that the selected root is a registered VS 17+ C++ instance before trusting PATH.
$installations = @(Find-OkuFlowVsInstallations -Range '[17.0,)')
if (-not $installations.Count) { throw 'Installed Visual Studio C++ identity discovery failed.' }
$selectedRoot = if ($env:VSINSTALLDIR) { [IO.Path]::GetFullPath($env:VSINSTALLDIR).TrimEnd('\','/') } else { '' }
$registeredRoots = @($installations | ForEach-Object { $_.InstallationPath })
if (-not $selectedRoot -or $selectedRoot -notin $registeredRoots) {
    throw 'The claimed environment root is not a registered Visual Studio C++ installation.'
}
foreach ($tool in @('cmake.exe','ninja.exe','cl.exe')) {
    if (-not (Get-Command $tool -CommandType Application -ErrorAction SilentlyContinue)) {
        throw "Required bundle tool is unavailable after VS initialization: $tool"
    }
}
$compiler = (Get-Command cl.exe -CommandType Application).Source
$compilerRelative = [IO.Path]::GetRelativePath($selectedRoot,$compiler)
if ($compilerRelative -notmatch '^VC[\\/]Tools[\\/]MSVC[\\/][^\\/]+[\\/]bin[\\/]Hostx64[\\/]x64[\\/]cl\.exe$') {
    throw 'The active compiler is outside the selected Visual Studio x64 host/target toolchain.'
}
if (Test-Path -LiteralPath $cachePath) {
    $cachedCompiler = $cache.CMAKE_CXX_COMPILER
    if ($cachedCompiler -and -not [IO.Path]::GetFullPath($cachedCompiler).StartsWith($selectedRoot + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Bundle cache compiler belongs to a different Visual Studio installation. Select a fresh OKUFLOW_BUNDLE_BUILD_DIR.'
    }
}
Write-Output 'PASS: Ninja, Visual Studio x64 tools and existing bundle cache preflight. No configuration, compilation or dist mutation was performed.'
