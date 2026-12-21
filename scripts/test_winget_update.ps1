#requires -Version 7.0
<#
.SYNOPSIS
End-to-end in-app update test in Windows Sandbox: an older OkuFlow MSI finds a
newer one through WinGet, updates itself and announces the update once.
.DESCRIPTION
Build two MSIs from the same bundle with different versions, for example
  scripts/build_msi.ps1 -Version 0.4.1 ... and -Version 0.4.3 ...
then run this script with both. The newer MSI is published to the sandbox
through a local WinGet manifest served on loopback and
OKUFLOW_TEST_UPDATE_MANIFEST, so the production code path from detection to
`winget install` and relaunch runs unchanged. WinGet itself comes from the
official microsoft/winget-cli release packages, downloaded once and verified
against the release's published SHA-256 values. The sandbox is online so that
SmartScreen judges the unsigned test installer as it would for a user; the
guest answers its prompt like that user and records it. -Offline disables the
sandbox network.

The Sandbox window opens on a private Win32 desktop (CreateDesktopW, never
switched to), so it does not appear on the owner's screen; the guest's own
session keeps running and the guest takes its screenshots itself. -Visible
opens it on the current desktop instead, for watching a run.

Nothing is installed on this PC. -Record writes
scripts/windows-installer/update_acceptance.json after a pass; commit it so
publish_windows_release.ps1 accepts the next releases (see update_acceptance.ps1).
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$OlderInstaller,
    [Parameter(Mandatory)][string]$NewerInstaller,
    [string]$WingetRelease = 'v1.30.320',
    [string]$WingetDirectory,
    [ValidateRange(300, 3600)][int]$TimeoutSeconds = 1800,
    [ValidateRange(1024, 65535)][int]$Port = 18765,
    # By default the sandbox is online so SmartScreen checks the installer as
    # it does for users. -Offline reproduces a PC without internet.
    [switch]$Offline,
    [switch]$Visible,
    [switch]$Record
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'windows-installer/update_acceptance.ps1')
. (Join-Path $PSScriptRoot 'windows-build/work_dir.ps1')
. (Join-Path $PSScriptRoot 'windows-installer/sandbox_session.ps1')
$repository = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$upgradeCode = '{' + (Get-Content (Join-Path $PSScriptRoot 'windows-installer/tools.json') -Raw | ConvertFrom-Json).upgradeCode + '}'

function Read-MsiProperties([string]$Path) {
    $installer = New-Object -ComObject WindowsInstaller.Installer
    $database = $installer.GetType().InvokeMember('OpenDatabase', 'InvokeMethod', $null, $installer, @($Path, 0))
    $view = $database.GetType().InvokeMember('OpenView', 'InvokeMethod', $null, $database,
        @("SELECT ``Property``, ``Value`` FROM ``Property``"))
    $view.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $view, $null) | Out-Null
    $properties = @{}
    while ($row = $view.GetType().InvokeMember('Fetch', 'InvokeMethod', $null, $view, $null)) {
        $name = $row.GetType().InvokeMember('StringData', 'GetProperty', $null, $row, 1)
        $properties[$name] = $row.GetType().InvokeMember('StringData', 'GetProperty', $null, $row, 2)
    }
    $view.GetType().InvokeMember('Close', 'InvokeMethod', $null, $view, $null) | Out-Null
    [Runtime.InteropServices.Marshal]::ReleaseComObject($database) | Out-Null
    return $properties
}

$older = (Resolve-Path -LiteralPath $OlderInstaller).Path
$newer = (Resolve-Path -LiteralPath $NewerInstaller).Path
$olderProperties = Read-MsiProperties $older
$newerProperties = Read-MsiProperties $newer
foreach ($properties in $olderProperties, $newerProperties) {
    if ($properties['UpgradeCode'] -ne $upgradeCode) { throw "Installer UpgradeCode $($properties['UpgradeCode']) is not OkuFlow's $upgradeCode." }
}
$olderVersion = $olderProperties['ProductVersion']
$newerVersion = $newerProperties['ProductVersion']
if ([version]$newerVersion -le [version]$olderVersion) { throw "The newer installer ($newerVersion) must have a higher version than the older one ($olderVersion)." }

# Windows Sandbox guards, as in test_msi_sandbox.ps1: never touch a session
# the owner already has open.
$sandbox = Get-Command WindowsSandbox.exe -ErrorAction SilentlyContinue
if (-not $sandbox) { throw 'Windows Sandbox is unavailable. Use a clean Windows VM; do not install the fixture on this PC.' }
if (Get-Process WindowsSandbox, WindowsSandboxRemoteSession -ErrorAction SilentlyContinue) { throw 'An existing Sandbox session must remain untouched. Close it before this separate acceptance run.' }
foreach ($server in @(Get-Process WindowsSandboxServer -ErrorAction SilentlyContinue)) {
    $inventoryTool = Join-Path (Split-Path $server.Path) 'wsb.exe'
    if (-not (Test-Path -LiteralPath $inventoryTool)) { throw 'A Sandbox server is present without a queryable guest inventory. Leave it untouched.' }
    $inventoryText = & $inventoryTool list --raw
    if ($LASTEXITCODE -ne 0) { throw 'Cannot verify that the existing Sandbox server has no guests. Leave it untouched.' }
    $inventory = $inventoryText | ConvertFrom-Json -ErrorAction Stop
    if (-not $inventory.PSObject.Properties['WindowsSandboxEnvironments'] -or @($inventory.WindowsSandboxEnvironments).Count -ne 0) {
        throw 'An existing Sandbox guest must remain untouched. Close it before this separate acceptance run.'
    }
}

# Official WinGet packages for the sandbox, cached in the checkout's ignored .build folder.
if (-not $WingetDirectory) { $WingetDirectory = Get-OkuFlowLocalPath "winget-offline/$WingetRelease" -RepoPath $repository }
$WingetDirectory = [IO.Path]::GetFullPath($WingetDirectory)
$bundleName = 'Microsoft.DesktopAppInstaller_8wekyb3d8bbwe.msixbundle'
if (-not (Test-Path -LiteralPath (Join-Path $WingetDirectory 'dependencies'))) {
    $download = Join-Path $WingetDirectory 'download'
    New-Item -ItemType Directory -Force -Path $download | Out-Null
    $base = "https://github.com/microsoft/winget-cli/releases/download/$WingetRelease"
    foreach ($pair in @(@($bundleName, 'Microsoft.DesktopAppInstaller_8wekyb3d8bbwe.txt'),
                        @('DesktopAppInstaller_Dependencies.zip', 'DesktopAppInstaller_Dependencies.txt'))) {
        $file = Join-Path $download $pair[0]
        Invoke-WebRequest -Uri "$base/$($pair[0])" -OutFile $file
        $checksum = Join-Path $download $pair[1]
        Invoke-WebRequest -Uri "$base/$($pair[1])" -OutFile $checksum
        $expected = (Get-Content -LiteralPath $checksum -Raw).Trim().ToLowerInvariant()
        if ($expected -notmatch '^[0-9a-f]{64}$') { throw "Unexpected WinGet checksum file: $($pair[1])" }
        if ((Get-FileHash -LiteralPath $file).Hash.ToLowerInvariant() -ne $expected) { throw "WinGet download does not match its published SHA-256: $($pair[0])" }
    }
    Move-Item (Join-Path $download $bundleName) (Join-Path $WingetDirectory $bundleName)
    Expand-Archive -LiteralPath (Join-Path $download 'DesktopAppInstaller_Dependencies.zip') -DestinationPath (Join-Path $WingetDirectory 'dependencies')
    Remove-Item -LiteralPath $download -Recurse -Force
}

$work = Get-OkuFlowLocalPath "update-sandbox\$([Guid]::NewGuid().ToString('N'))" -RepoPath $repository
$inputPath = Join-Path $work 'input'
$evidence = Join-Path $work 'evidence'
$manifest = Join-Path $inputPath 'manifest'
New-Item -ItemType Directory -Path $inputPath, $evidence, $manifest -Force | Out-Null
Copy-Item -LiteralPath $older -Destination (Join-Path $inputPath 'older.msi')
Copy-Item -LiteralPath $newer -Destination (Join-Path $inputPath 'newer.msi')
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'windows-installer/winget_update_sandbox.ps1') -Destination (Join-Path $inputPath 'run.ps1')

# Same manifest shape as generate_winget_manifest.ps1, with a loopback URL.
$installerPath = "/OkuFlow-$newerVersion-x64.msi"
$hash = (Get-FileHash -LiteralPath $newer).Hash
$schemaVersion = '1.28.0'
$utf8 = [Text.UTF8Encoding]::new($false)
$files = [ordered]@{
    'OkuFlow.OkuFlow.yaml' = @"
# yaml-language-server: `$schema=https://aka.ms/winget-manifest.version.$schemaVersion.schema.json

PackageIdentifier: OkuFlow.OkuFlow
PackageVersion: $newerVersion
DefaultLocale: en-US
ManifestType: version
ManifestVersion: $schemaVersion
"@
    'OkuFlow.OkuFlow.installer.yaml' = @"
# yaml-language-server: `$schema=https://aka.ms/winget-manifest.installer.$schemaVersion.schema.json

PackageIdentifier: OkuFlow.OkuFlow
PackageVersion: $newerVersion
InstallerType: wix
Scope: machine
InstallModes:
- interactive
- silent
- silentWithProgress
UpgradeBehavior: install
Installers:
- Architecture: x64
  InstallerUrl: http://127.0.0.1:$Port$installerPath
  InstallerSha256: $hash
  ProductCode: '$($newerProperties['ProductCode'])'
ManifestType: installer
ManifestVersion: $schemaVersion
"@
    'OkuFlow.OkuFlow.locale.en-US.yaml' = @"
# yaml-language-server: `$schema=https://aka.ms/winget-manifest.defaultLocale.$schemaVersion.schema.json

PackageIdentifier: OkuFlow.OkuFlow
PackageVersion: $newerVersion
PackageLocale: en-US
Publisher: OkuFlow
PackageName: OkuFlow
License: GPL-3.0-only OR commercial
ShortDescription: OkuFlow update acceptance fixture.
ManifestType: defaultLocale
ManifestVersion: $schemaVersion
"@
}
foreach ($entry in $files.GetEnumerator()) {
    [IO.File]::WriteAllText((Join-Path $manifest $entry.Key), (($entry.Value -replace "`r`n", "`n") + "`n"), $utf8)
}
$hostWinget = Get-Command winget.exe -ErrorAction SilentlyContinue
if ($hostWinget) {
    $validation = & $hostWinget.Source validate --manifest $manifest --disable-interactivity 2>&1
    $validation | Set-Content (Join-Path $evidence 'manifest-validation.txt') -Encoding utf8NoBOM
    if ($LASTEXITCODE -ne 0) { throw "The test manifest does not validate: $($validation -join ' ')" }
}
[ordered]@{
    olderVersion = $olderVersion; newerVersion = $newerVersion; upgradeCode = $upgradeCode
    port = $Port; installerPath = $installerPath
} | ConvertTo-Json | Set-Content (Join-Path $inputPath 'input.json') -Encoding utf8NoBOM

$escape = { param($value) [Security.SecurityElement]::Escape($value) }
$configuration = @"
<Configuration><VGpu>Disable</VGpu><Networking>$(if ($Offline) { 'Disable' } else { 'Default' })</Networking><MemoryInMB>6144</MemoryInMB><ClipboardRedirection>Disable</ClipboardRedirection><AudioInput>Disable</AudioInput><VideoInput>Disable</VideoInput>
<MappedFolders><MappedFolder><HostFolder>$(& $escape $inputPath)</HostFolder><SandboxFolder>C:\OkuFlowFixture</SandboxFolder><ReadOnly>true</ReadOnly></MappedFolder><MappedFolder><HostFolder>$(& $escape $WingetDirectory)</HostFolder><SandboxFolder>C:\OkuFlowWinget</SandboxFolder><ReadOnly>true</ReadOnly></MappedFolder><MappedFolder><HostFolder>$(& $escape $evidence)</HostFolder><SandboxFolder>C:\OkuFlowEvidence</SandboxFolder><ReadOnly>false</ReadOnly></MappedFolder></MappedFolders>
<LogonCommand><Command>powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\OkuFlowFixture\run.ps1</Command></LogonCommand></Configuration>
"@
$config = Join-Path $work 'update.wsb'
$configuration | Set-Content $config -Encoding utf8NoBOM
Write-Output "Starting disposable update acceptance $olderVersion -> $newerVersion; evidence: $evidence"
$result = Invoke-OkuFlowSandboxSession -SandboxExecutable $sandbox.Source -Configuration $config `
    -ResultPath (Join-Path $evidence 'result.json') -WorkDirectory $work -TimeoutSeconds $TimeoutSeconds -Visible:$Visible
$resultPath = Join-Path $evidence 'result.json'
foreach ($check in $result.checks) { Write-Output "  PASS $check" }
if (-not $result.pass) { throw "Update acceptance failed: $($result.failure). See $evidence" }
Write-Output "PASS: OkuFlow $olderVersion updated itself to $newerVersion through WinGet and announced it once ($($result.checks.Count) checks). Evidence: $resultPath"

if ($Record) {
    $baseline = @(& git -C $repository tag --list 'v*' | Where-Object { $_ -match '^v(\d+\.\d+\.\d+)$' } |
        ForEach-Object { [version]$Matches[1] } | Sort-Object)[-1]
    $recordPath = Get-OkuFlowUpdateAcceptancePath $repository
    [ordered]@{
        schemaVersion = 1
        testedUtc = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')
        baselineReleaseVersion = $baseline.ToString()
        updaterDigest = Get-OkuFlowUpdaterDigest $repository
        installers = [ordered]@{ older = $olderVersion; newer = $newerVersion }
        wingetRelease = $WingetRelease
        sandboxNetwork = -not $Offline
        smartScreen = @($result.smartScreen)
        checks = @($result.checks)
    } | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $recordPath -Encoding utf8NoBOM
    Write-Output "Recorded the acceptance in $recordPath; commit it with the tested source."
}
