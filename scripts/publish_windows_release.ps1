#requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^\d+\.\d+\.\d+$')][string]$Version,
    [Parameter(Mandatory)][string]$NotesFile,
    [string]$PreviousInstallerPath,
    [string]$OutputDirectory,
    [switch]$AllowUnsignedPreview,
    # The public repository holds a filtered copy of this source with its own
    # commits. Name the public commit that matches the commit being built.
    [ValidatePattern('^[0-9a-f]{40}$')][string]$PublicSourceCommit,
    [switch]$Publish
)
. (Join-Path $PSScriptRoot 'windows-installer/common.ps1')
. (Join-Path $PSScriptRoot 'windows-installer/publication_time.ps1')
. (Join-Path $PSScriptRoot 'windows-installer/update_acceptance.ps1')
$repository = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$notes = (Resolve-Path -LiteralPath $NotesFile).Path
$tag = "v$Version"
$parsedVersion = [version]$Version
if ($parsedVersion.Major -gt 255 -or $parsedVersion.Minor -gt 255 -or $parsedVersion.Build -gt 65535) { throw 'Version exceeds MSI field limits.' }
if ($env:OKUFLOW_AGENT_EXCLUDE_GUI -eq '1' -or $env:OKUFLOW_SKIP_BUNDLE_TESTS -eq '1') { throw 'Release automation refuses excluded GUI or bypassed bundle tests.' }
if ($env:OKUFLOW_ENABLE_CUDA -and $env:OKUFLOW_ENABLE_CUDA -ne 'ON') { throw 'Shipping releases require CUDA enabled.' }
if (-not $AllowUnsignedPreview -and -not $env:OKUFLOW_SIGN_CERT_SHA1) { throw 'Supply a trusted signing identity or explicitly choose -AllowUnsignedPreview.' }
if ($Publish -and -not $PreviousInstallerPath) { throw 'Publication requires a previous installer for disposable-VM upgrade/uninstall acceptance.' }
if ($Publish -and -not $PublicSourceCommit) { throw 'Publication requires -PublicSourceCommit, the public commit that matches this source.' }
$publicRepository = 'Cem-Kaya/okuflow-public'
$publicUrl = "https://github.com/$publicRepository.git"
# Paths the public copy may leave out or word differently: notes, plans,
# private test fixtures, the opt-in benchmarks and documentation that
# neither the release build nor the bundle reads. Everything else, including
# the README, COMMERCIAL.md, LICENSE and THIRD_PARTY_LICENSES.md copied into
# the bundle, must be identical.
$publicCopyMayDiffer = @(
    '^(Notes|improvement_ideas|android|tests/data|tools/bench)/',
    '^docs/(?!THIRD_PARTY_LICENSES\.md$)',
    '^(agents|CLAUDE|TODO|CHANGELOG)\.md$',
    '^tests/(README\.md|test_impact\.json)$',
    '^src/[^/]+/README\.md$',
    '^scripts/uct/formula-pack-NOTICE\.txt$'
)
if ($PreviousInstallerPath) { $PreviousInstallerPath = (Resolve-Path -LiteralPath $PreviousInstallerPath).Path }
. (Join-Path $PSScriptRoot 'windows-build\work_dir.ps1')
# Release artifacts go to the checkout's ignored .release/<version> folder.
if (-not $OutputDirectory) { $OutputDirectory = Join-Path (Get-OkuFlowWorkLayout -RepoPath $repository).PrimaryCheckout ".release/$Version" }
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a fresh output directory; existing release artifacts are never overwritten.' }
function Assert-CleanSource {
    $commit = & git -C $repository rev-parse HEAD
    if ($LASTEXITCODE -ne 0) { throw 'Cannot identify source commit.' }
    $status = @(& git -C $repository status --porcelain --untracked-files=normal)
    if ($LASTEXITCODE -ne 0 -or $status.Count) { throw 'Release automation requires a clean source checkout.' }
    if ($script:sourceCommit -and $commit -ne $script:sourceCommit) { throw 'Source commit changed during release.' }
    $commit
}
$script:sourceCommit = $null
$script:sourceCommit = Assert-CleanSource
# In-app updates are accepted in Windows Sandbox once per five releases or
# whenever the updater changes (scripts/test_winget_update.ps1).
$updateAcceptance = Assert-OkuFlowUpdateAcceptance $repository $Version
if ($PublicSourceCommit) {
    & git -C $repository fetch --quiet --no-tags $publicUrl $PublicSourceCommit
    if ($LASTEXITCODE -ne 0) { throw "Commit $PublicSourceCommit is not on $publicRepository." }
    $differing = @(& git -C $repository diff --no-renames --name-only $script:sourceCommit $PublicSourceCommit)
    if ($LASTEXITCODE -ne 0) { throw 'Cannot compare the public commit with this source.' }
    $buildInputs = @($differing | Where-Object { $path = $_; -not ($publicCopyMayDiffer | Where-Object { $path -match $_ }) })
    if ($buildInputs.Count) { throw "Public commit $PublicSourceCommit differs in build or bundle inputs: $($buildInputs -join ', ')" }
    $publicTag = @(& git -C $repository ls-remote --tags $publicUrl "refs/tags/$tag")
    if ($LASTEXITCODE -ne 0) { throw 'Cannot check public version immutability.' }
    if ($publicTag.Count) { throw "Public $tag already exists; choose a new version." }
    Write-Output "Public commit $PublicSourceCommit matches this source in every build and bundle input ($($differing.Count) documentation or private-only paths differ)."
}
Write-Output "In-app update acceptance from $($updateAcceptance.record.testedUtc) covers this release ($($updateAcceptance.releasesSinceAcceptance) of $script:OkuFlowUpdateReleasesPerAcceptance)."
$remoteTag = @(& git -C $repository ls-remote --tags origin "refs/tags/$tag")
if ($LASTEXITCODE -ne 0) { throw 'Cannot check remote version immutability.' }
if ($remoteTag.Count) { throw "Remote $tag already exists; choose a new version." }
if ($Publish) {
    & gh auth status
    if ($LASTEXITCODE -ne 0) { throw 'GitHub CLI authentication is required.' }
}
. (Join-Path $PSScriptRoot 'windows-build/resolve_vs.ps1')
$vs = Resolve-OkuFlowVsInstallation -Range '[17.0,)'
$vsDevCmd = $vs.VsDevCmd
$work = Get-OkuFlowLocalPath "release-runs/$Version-$([Guid]::NewGuid().ToString('N'))" -RepoPath $repository
New-Item -ItemType Directory -Path $work -Force | Out-Null
$started = [DateTime]::UtcNow
Push-Location $repository
try {
    & (Join-Path $PSScriptRoot 'agent_build.bat') 2>&1 | Tee-Object -FilePath (Join-Path $work 'matrix.log')
    if ($LASTEXITCODE -ne 0) { throw 'Shipping/CPU/CUDA matrix failed; no release published.' }
    [void](Assert-CleanSource)
    $bundleScript = Join-Path $PSScriptRoot 'build_release_bundle.bat'
    # The tracked batch owns staging and its locked-bundle fallback. Only tool
    # invocations cross into cmd; no generated filesystem commands are used.
    & $env:ComSpec /d /s /c "call `"$vsDevCmd`" -arch=x64 -host_arch=x64 && call `"$bundleScript`"" 2>&1 |
        Tee-Object -FilePath (Join-Path $work 'bundle.log')
    if ($LASTEXITCODE -ne 0) { throw 'Shipping bundle gate/deployment failed; no release published.' }
    [void](Assert-CleanSource)
    $bundle = @('OkuFlow', 'OkuFlow2') | ForEach-Object {
        $path = Join-Path $repository "dist/$_"
        $manifestPath = Join-Path $path 'release-manifest.json'
        if (Test-Path -LiteralPath $manifestPath) {
            $manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
            if ($manifest.sourceCommit -eq $sourceCommit -and -not $manifest.sourceTreeDirty -and
                (Get-PublicationUtcTimestamp $manifest.generatedUtc) -ge $started) { $path }
        }
    } | Select-Object -Last 1
    if (-not $bundle) { throw 'No freshly tested, clean bundle matches this source commit.' }
    $snapshot = New-VerifiedBundleSnapshot $bundle (Join-Path $work 'payload')
    & (Join-Path $PSScriptRoot 'windows-installer/pe_import_audit.ps1') -BundlePath $snapshot.path
    New-Item -ItemType Directory -Path $OutputDirectory | Out-Null
    & (Join-Path $PSScriptRoot 'build_msi.ps1') -Version $Version -BundlePath $snapshot.path -OutputDirectory $OutputDirectory -AllowUnsignedPreview:$AllowUnsignedPreview -SnapshotVerified
    $msi = Join-Path $OutputDirectory "OkuFlow-$Version-x64.msi"
    $installerAcceptance = 'MSI tables and every extracted payload file verified; clean-VM installation is not established.'
    if ($PreviousInstallerPath) {
        & (Join-Path $PSScriptRoot 'test_msi_sandbox.ps1') -InstallerPath $msi -PreviousInstallerPath $PreviousInstallerPath -BundlePath $snapshot.path 2>&1 |
            Tee-Object -FilePath (Join-Path $work 'installer-vm.log')
        $installerAcceptance = 'Disposable Windows VM install, upgrade, downgrade rejection, shortcuts, uninstall and user-data preservation passed.'
    }
    $zip = Join-Path $OutputDirectory "OkuFlow-$Version-windows-x64.zip"
    [IO.Compression.ZipFile]::CreateFromDirectory($snapshot.path, $zip)
    $archive = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        $entries = @($archive.Entries | Where-Object { $_.Name })
        if ($entries.Count -ne $snapshot.records.Count) { throw 'ZIP payload count differs from the verified bundle.' }
        foreach ($record in $snapshot.records) {
            $entry = $archive.GetEntry($record.path)
            if (-not $entry -or $entry.Length -ne $record.bytes) { throw "Missing/changed ZIP entry: $($record.path)" }
            $stream = $entry.Open()
            $sha = [Security.Cryptography.SHA256]::Create()
            try { $hash = [Convert]::ToHexString($sha.ComputeHash($stream)).ToLowerInvariant() }
            finally { $sha.Dispose(); $stream.Dispose() }
            if ($hash -ne $record.sha256) { throw "ZIP hash mismatch: $($record.path)" }
        }
    } finally { $archive.Dispose() }
    $assets = @($msi, $zip)
    $checksums = Join-Path $OutputDirectory 'SHA256SUMS.txt'
    $assets | ForEach-Object { '{0} *{1}' -f (Get-FileHash -LiteralPath $_).Hash.ToLowerInvariant(), (Split-Path $_ -Leaf) } |
        Set-Content -LiteralPath $checksums -Encoding utf8NoBOM
    $title = "OkuFlow $Version"
    $publishedNotes = Join-Path $work 'release-notes.md'
    $trust = if ($AllowUnsignedPreview) { $title += ' (unsigned preview)'; 'Unsigned preview: when the installer starts, Windows SmartScreen may say "Windows protected your PC". Select **More info**, then **Run anyway**. Updates from inside OkuFlow can show the same prompt.' }
        else { 'Application executables and MSI use the configured trusted signing identity.' }
    $publishedSource = if ($PublicSourceCommit) { $PublicSourceCommit } else { $sourceCommit }
    @((Get-Content -LiteralPath $notes -Raw), '', $trust, '', "Source: $publishedSource", '',
        'Shipping compilation and complete CPU, CUDA and shipping-bundle CTest gates passed.', '', $installerAcceptance) -join "`n" |
        Set-Content -LiteralPath $publishedNotes -Encoding utf8NoBOM
    [void](Assert-CleanSource)
    $receipt = [ordered]@{version=$Version;sourceCommit=$sourceCommit;publicSourceCommit=$PublicSourceCommit;bundle=$bundle;workDirectory=$work;installerAcceptance=$installerAcceptance;published=$false}
    if ($Publish) {
        & gh release create $tag @assets $checksums --repo $publicRepository --target $PublicSourceCommit --draft --title $title --notes-file $publishedNotes
        if ($LASTEXITCODE -ne 0) { throw 'Draft creation/upload failed; do not replace any existing assets.' }
        $download = Join-Path $work 'download-verification'
        & gh release download $tag --repo $publicRepository --dir $download --pattern '*.msi' --pattern '*.zip' --pattern SHA256SUMS.txt
        if ($LASTEXITCODE -ne 0) { throw 'Draft assets could not be verified; release remains a draft.' }
        foreach ($asset in @($assets) + @($checksums)) {
            if ((Get-FileHash -LiteralPath $asset).Hash -ne (Get-FileHash -LiteralPath (Join-Path $download (Split-Path $asset -Leaf))).Hash) { throw 'Uploaded asset hash differs; release remains a draft.' }
        }
        & gh release edit $tag --repo $publicRepository --draft=false --latest
        if ($LASTEXITCODE -ne 0) { throw 'Publishing failed; inspect the existing draft before retrying.' }
        $receipt.published = $true
    }
    $receipt | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $OutputDirectory 'publication.json') -Encoding utf8NoBOM
    Write-Output "Release ready: $OutputDirectory; published=$($receipt.published). Logs: $work"
} finally { Pop-Location }
