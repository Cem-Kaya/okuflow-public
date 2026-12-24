#requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$InstallerPath,
    [Parameter(Mandatory)][ValidatePattern('^https://github\.com/Cem-Kaya/(okuflow-public|oku_flow)/releases/download/[^/]+/[^/]+\.msi$')][string]$InstallerUrl,
    [Parameter(Mandatory)][string]$OutputDirectory
)
$ErrorActionPreference='Stop'
$receipt=Get-Content -LiteralPath "$InstallerPath.json" -Raw | ConvertFrom-Json
$hash=(Get-FileHash -LiteralPath $InstallerPath).Hash
if($hash.ToLowerInvariant() -ne $receipt.sha256){throw 'Installer no longer matches its build receipt.'}
if([Uri]::UnescapeDataString(([Uri]$InstallerUrl).Segments[-1]) -ne (Split-Path $InstallerPath -Leaf)){throw 'Installer URL filename differs from the actual package.'}
$version=$receipt.version
$target=Join-Path ([IO.Path]::GetFullPath($OutputDirectory)) $version
New-Item -ItemType Directory -Path $target -Force | Out-Null
# The community catalog accepts manifest schema 1.12.0 or 1.28.0 (December 2026).
$schemaVersion='1.28.0'
$utf8NoBom=[Text.UTF8Encoding]::new($false)
$installer=(@"
# yaml-language-server: `$schema=https://aka.ms/winget-manifest.installer.$schemaVersion.schema.json

PackageIdentifier: OkuFlow.OkuFlow
PackageVersion: $version
InstallerType: wix
Scope: machine
InstallModes:
- interactive
- silent
- silentWithProgress
UpgradeBehavior: install
Installers:
- Architecture: x64
  InstallerUrl: $InstallerUrl
  InstallerSha256: $hash
  ProductCode: '$($receipt.productCode)'
ManifestType: installer
ManifestVersion: $schemaVersion
"@ -replace "`r`n","`n") + "`n"
$locale=(@"
# yaml-language-server: `$schema=https://aka.ms/winget-manifest.defaultLocale.$schemaVersion.schema.json

PackageIdentifier: OkuFlow.OkuFlow
PackageVersion: $version
PackageLocale: en-US
Publisher: OkuFlow
PublisherUrl: https://okuflow.com/
PublisherSupportUrl: https://github.com/Cem-Kaya/okuflow-public/issues
PackageName: OkuFlow
PackageUrl: https://okuflow.com/
License: GPL-3.0-only OR commercial
LicenseUrl: https://okuflow.com/license/
PrivacyUrl: https://okuflow.com/privacy/
ShortDescription: AI-assisted camera magnifier for people with low vision.
Description: 'Windows camera magnifier with local recording, text recognition and optional AI assistance. The viewer requires Direct3D 12. Image enhancement and recognition can use compatible NVIDIA, AMD or Intel graphics or fall back to the CPU. AI providers require separate configuration. The USB Android companion is optional.'
Tags:
- accessibility
- magnifier
- low-vision
ReleaseNotesUrl: https://github.com/Cem-Kaya/okuflow-public/releases/tag/v$version
ManifestType: defaultLocale
ManifestVersion: $schemaVersion
"@ -replace "`r`n","`n") + "`n"
$versionManifest=(@"
# yaml-language-server: `$schema=https://aka.ms/winget-manifest.version.$schemaVersion.schema.json

PackageIdentifier: OkuFlow.OkuFlow
PackageVersion: $version
DefaultLocale: en-US
ManifestType: version
ManifestVersion: $schemaVersion
"@ -replace "`r`n","`n") + "`n"
[IO.File]::WriteAllText((Join-Path $target 'OkuFlow.OkuFlow.installer.yaml'), $installer, $utf8NoBom)
[IO.File]::WriteAllText((Join-Path $target 'OkuFlow.OkuFlow.locale.en-US.yaml'), $locale, $utf8NoBom)
[IO.File]::WriteAllText((Join-Path $target 'OkuFlow.OkuFlow.yaml'), $versionManifest, $utf8NoBom)
Write-Output "Draft winget manifests: $target (not submitted to the catalog)"
