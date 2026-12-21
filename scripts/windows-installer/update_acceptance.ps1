# In-app WinGet update acceptance policy.
#
# The full upgrade (older MSI -> Update available -> WinGet -> OkuFlow opens
# again with its one-time notice) runs in Windows Sandbox through
# scripts/test_winget_update.ps1. It is not part of every release: one passing
# run covers releases until the updater files below change or five releases
# have shipped since that run. publish_windows_release.ps1 enforces this.

$script:OkuFlowUpdaterFiles = @(
    'include/okuflow/app/app_update.hpp'
    'include/okuflow/app/update_controller.hpp'
    'scripts/build_msi.ps1'
    'scripts/generate_winget_manifest.ps1'
    'scripts/test_winget_update.ps1'
    'scripts/windows-installer/sandbox_session.ps1'
    'scripts/windows-installer/tools.json'
    'scripts/windows-installer/winget_update_sandbox.ps1'
    'src/app/app_update.cpp'
    'src/app/app_updates.cpp'
    'src/app/update_controller.cpp'
    'src/launcher/main.cpp'
    'src/launcher/update_helper.cpp'
    'src/launcher/update_helper.hpp'
)
$script:OkuFlowUpdateReleasesPerAcceptance = 5

function Get-OkuFlowUpdaterDigest([string]$Repository) {
    # Line endings are normalized so CRLF and LF checkouts agree.
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        $stream = [IO.MemoryStream]::new()
        foreach ($relative in $script:OkuFlowUpdaterFiles) {
            $path = Join-Path $Repository $relative
            if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "Updater file is missing: $relative" }
            $text = [IO.File]::ReadAllText($path).Replace("`r`n", "`n")
            $bytes = [Text.Encoding]::UTF8.GetBytes("$relative`n$($text.Length)`n$text`n")
            $stream.Write($bytes, 0, $bytes.Length)
        }
        return ([BitConverter]::ToString($sha.ComputeHash($stream.ToArray())) -replace '-', '').ToLowerInvariant()
    } finally { $sha.Dispose() }
}

function Get-OkuFlowUpdateAcceptancePath([string]$Repository) {
    Join-Path $Repository 'scripts/windows-installer/update_acceptance.json'
}

# Releases tagged after the accepted baseline, plus the one being published.
function Get-OkuFlowReleasesSinceUpdateAcceptance([string]$Repository, [string]$BaselineVersion, [string]$Version) {
    $baseline = [version]$BaselineVersion
    $tags = @(& git -C $Repository tag --list 'v*')
    if ($LASTEXITCODE -ne 0) { throw 'Cannot list release tags.' }
    $later = @($tags | Where-Object { $_ -match '^v(\d+\.\d+\.\d+)$' } |
        ForEach-Object { [version]$Matches[1] } | Where-Object { $_ -gt $baseline -and $_ -ne [version]$Version })
    return $later.Count + 1
}

function Assert-OkuFlowUpdateAcceptance([string]$Repository, [string]$Version) {
    $path = Get-OkuFlowUpdateAcceptancePath $Repository
    $retest = 'Run scripts/test_winget_update.ps1 with two MSIs built from this source and -Record, then commit scripts/windows-installer/update_acceptance.json.'
    if (-not (Test-Path -LiteralPath $path)) { throw "No in-app update acceptance is recorded. $retest" }
    $record = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json
    if ($record.schemaVersion -ne 1 -or $record.updaterDigest -notmatch '^[0-9a-f]{64}$' -or
        $record.baselineReleaseVersion -notmatch '^\d+\.\d+\.\d+$') {
        throw "Invalid in-app update acceptance record: $path"
    }
    $digest = Get-OkuFlowUpdaterDigest $Repository
    if ($digest -ne $record.updaterDigest) {
        throw "In-app update code changed since its Windows Sandbox acceptance ($($record.testedUtc)). $retest"
    }
    $count = Get-OkuFlowReleasesSinceUpdateAcceptance $Repository $record.baselineReleaseVersion $Version
    if ($count -gt $script:OkuFlowUpdateReleasesPerAcceptance) {
        throw "OkuFlow $Version would be release $count since the last in-app update acceptance (after $($record.baselineReleaseVersion)); one acceptance covers $($script:OkuFlowUpdateReleasesPerAcceptance). $retest"
    }
    return [pscustomobject]@{ digest = $digest; releasesSinceAcceptance = $count; record = $record }
}
