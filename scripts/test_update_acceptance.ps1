#Requires -Version 7.0
# Contract for windows-installer/update_acceptance.ps1: a Windows Sandbox update
# acceptance covers five releases and no updater change.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'windows-installer/update_acceptance.ps1')
$repository = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$fixture = Join-Path ([IO.Path]::GetTempPath()) ('okuflow-update-acceptance-' + [Guid]::NewGuid().ToString('N'))
function Assert-Throws([scriptblock]$Action, [string]$Pattern, [string]$Message) {
    try { & $Action } catch {
        if ($_.Exception.Message -notmatch $Pattern) { throw "$Message (unexpected error: $($_.Exception.Message))" }
        return
    }
    throw $Message
}
try {
    # The real checkout lists only files that exist.
    $realDigest = Get-OkuFlowUpdaterDigest $repository
    if ($realDigest -notmatch '^[0-9a-f]{64}$') { throw 'Updater digest is not SHA-256.' }

    New-Item -ItemType Directory -Path $fixture | Out-Null
    foreach ($relative in $script:OkuFlowUpdaterFiles) {
        $target = Join-Path $fixture $relative
        New-Item -ItemType Directory -Force -Path (Split-Path $target) | Out-Null
        Copy-Item -LiteralPath (Join-Path $repository $relative) -Destination $target
    }
    & git -C $fixture init --quiet
    & git -C $fixture -c user.name=fixture -c user.email=fixture@invalid commit --quiet --allow-empty -m fixture
    foreach ($tag in 'v0.4.1', 'v0.4.2', 'not-a-release') { & git -C $fixture tag $tag }
    if ($LASTEXITCODE -ne 0) { throw 'Fixture repository setup failed.' }

    Assert-Throws { Assert-OkuFlowUpdateAcceptance $fixture '0.4.3' } 'No in-app update acceptance' 'A missing record was accepted.'
    $record = [ordered]@{ schemaVersion = 1; testedUtc = '2026-12-20T00:00:00Z'; baselineReleaseVersion = '0.4.2'
                          updaterDigest = (Get-OkuFlowUpdaterDigest $fixture) }
    $recordPath = Get-OkuFlowUpdateAcceptancePath $fixture
    $record | ConvertTo-Json | Set-Content -LiteralPath $recordPath -Encoding utf8NoBOM
    if ((Assert-OkuFlowUpdateAcceptance $fixture '0.4.3').releasesSinceAcceptance -ne 1) { throw 'The first release after acceptance was miscounted.' }
    foreach ($tag in 'v0.4.3', 'v0.4.4', 'v0.4.5', 'v0.4.6') { & git -C $fixture tag $tag }
    if ((Assert-OkuFlowUpdateAcceptance $fixture '0.4.7').releasesSinceAcceptance -ne 5) { throw 'The fifth release was refused or miscounted.' }
    # Rerunning a release script for an already tagged version counts it once.
    if ((Assert-OkuFlowUpdateAcceptance $fixture '0.4.6').releasesSinceAcceptance -ne 4) { throw 'A tagged version was counted twice.' }
    & git -C $fixture tag v0.4.7
    Assert-Throws { Assert-OkuFlowUpdateAcceptance $fixture '0.4.8' } 'release 6 since' 'A sixth release passed without a new acceptance.'

    # Line endings do not matter; content does.
    $record.baselineReleaseVersion = '0.4.7'
    $record | ConvertTo-Json | Set-Content -LiteralPath $recordPath -Encoding utf8NoBOM
    $helper = Join-Path $fixture 'src/launcher/update_helper.cpp'
    $text = [IO.File]::ReadAllText($helper).Replace("`r`n", "`n")
    [IO.File]::WriteAllText($helper, $text.Replace("`n", "`r`n"))
    [void](Assert-OkuFlowUpdateAcceptance $fixture '0.4.8')
    [IO.File]::WriteAllText($helper, $text + "// changed`n")
    Assert-Throws { Assert-OkuFlowUpdateAcceptance $fixture '0.4.8' } 'changed since' 'An updater change passed without a new acceptance.'
    Remove-Item -LiteralPath $helper
    Assert-Throws { Get-OkuFlowUpdaterDigest $fixture } 'missing' 'A missing updater file was ignored.'

    $record.updaterDigest = 'not-a-digest'
    $record | ConvertTo-Json | Set-Content -LiteralPath $recordPath -Encoding utf8NoBOM
    Assert-Throws { Assert-OkuFlowUpdateAcceptance $fixture '0.4.8' } 'Invalid' 'A malformed record was accepted.'
    Write-Output "PASS: update acceptance covers five releases, ignores line endings and refuses updater changes ($($script:OkuFlowUpdaterFiles.Count) files)."
} finally {
    if (Test-Path -LiteralPath $fixture) { Remove-Item -LiteralPath $fixture -Recurse -Force }
}
