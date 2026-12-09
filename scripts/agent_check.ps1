#Requires -Version 7.0
[CmdletBinding()]
param(
    [ValidateSet('msvc-cpu', 'msvc-cuda-dev', 'msvc-cuda-tests')][string]$Preset = 'msvc-cpu',
    [string]$Base,
    [string[]]$Files,
    [string[]]$Test,
    [string]$WorkDir,
    [switch]$IncludeGui,
    [switch]$AllowFull
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$repo = Split-Path $PSScriptRoot -Parent
if (!$IsWindows) { throw 'The fast development check requires Windows and Visual Studio 2022/2026+.' }

if ($WorkDir) {
    $env:OKUFLOW_WORK_DIR = [IO.Path]::GetFullPath($WorkDir)
}

. (Join-Path $PSScriptRoot 'windows-build\resolve_vs.ps1')
. (Join-Path $PSScriptRoot 'windows-build\work_dir.ps1')

$vs = Initialize-OkuFlowVsDevShell -Range '[17.0,)'
$layout = Get-OkuFlowWorkLayout -RepoPath $repo
$buildDir = Join-Path $layout.BuildRoot $Preset
$testPreset = switch ($Preset) {
    'msvc-cpu'        { 'msvc-cpu-tests' }
    'msvc-cuda-dev'   { 'msvc-cuda-dev-tests' }
    'msvc-cuda-tests' { 'msvc-cuda-tests' }
}

# Worktree read-only inheritance for models/engines without mutating the primary checkout.
if ($layout.IsWorktree -and (Test-Path -LiteralPath $layout.SharedEnginesDir -PathType Container)) {
    if (-not $env:OKUFLOW_UCT_ENGINE_CACHE_READONLY) {
        $env:OKUFLOW_UCT_ENGINE_CACHE_READONLY = $layout.SharedEnginesDir
    }
}

Push-Location -LiteralPath $repo
try {
    $selectionArgs = @{ Preset = $testPreset; BuildDirectory = $buildDir }
    if ($Base) { $selectionArgs.Base = $Base }
    if ($PSBoundParameters.ContainsKey('Files')) { $selectionArgs.Files = $Files }

    # Direct exact-test inner loop skips change-selection overhead.
    if ($Test -and $Test.Count) {
        if (!(Test-Path -LiteralPath "$buildDir/build.ninja")) {
            & cmake --preset $Preset -B $buildDir
            if ($LASTEXITCODE) { throw "$Preset configure failed." }
        }
        & cmake --build $buildDir
        if ($LASTEXITCODE) { throw "$Preset build failed." }
        $gate = @{ BuildDirectory = $buildDir; Test = $Test }
        if (!$IncludeGui) { $gate.ExcludeGui = $true }
        & "$PSScriptRoot/run_test_gate.ps1" @gate
        if ($LASTEXITCODE) { throw 'Selected test gate failed.' }
        Write-Host "INNER-LOOP PASS ($Preset, VS $($vs.Major)). Tests ran: $($Test -join ', ')"
        Write-Host 'Development inner-loop validation only. This is not the release gate.'
        exit 0
    }

    # Documentation/Android-only changes do not require configuring Qt.
    $selection = & "$PSScriptRoot/select_tests.ps1" @selectionArgs | ConvertFrom-Json
    if ($selection.mode -eq 'none') {
        Write-Host "SCOPED: no Windows build/tests required. $($selection.reasons -join '; ')"
        Write-Host 'This is not the release gate.'
        exit 0
    }
    if (($selection.mode -eq 'full' -or $selection.tests.Count -or $selection.targets.Count) -and
        !(Test-Path -LiteralPath "$buildDir/build.ninja")) {
        & cmake --preset $Preset -B $buildDir
        if ($LASTEXITCODE) { throw "$Preset configure failed." }
        $selection = & "$PSScriptRoot/select_tests.ps1" @selectionArgs | ConvertFrom-Json
    }
    if ($selection.mode -eq 'full' -and !$AllowFull) {
        Write-Host "FULL required: $($selection.reasons -join '; ')"
        Write-Host 'Run scripts/agent_build.bat for the release gate, or use -AllowFull for background validation.'
        exit 2
    }
    if ($selection.mode -eq 'full') {
        & cmake --build $buildDir
        if ($LASTEXITCODE) { throw "$Preset build failed." }
        $inventory = (& ctest --test-dir $buildDir -C Release --show-only=json-v1) -join "`n" | ConvertFrom-Json
        if ($LASTEXITCODE) { throw 'CTest discovery failed.' }
        $selection.tests = @($inventory.tests.name)
        $selection.guiTests = @($inventory.tests | Where-Object {
            'gui' -in @($_.properties | Where-Object name -eq LABELS | ForEach-Object value)
        } | ForEach-Object name)
        $selection.extraChecks = @('translations', 'android-host-protocol')
    } elseif ($selection.targets.Count) {
        & cmake --build $buildDir --target @($selection.targets)
        if ($LASTEXITCODE) { throw "Selected $Preset build failed." }
    }
    # -AllowFull deliberately remains background-only even with -IncludeGui.
    $allowGui = $IncludeGui -and $selection.mode -ne 'full'
    $pending = if ($allowGui) { @() } else { @($selection.guiTests) }
    $run = @($selection.tests | Where-Object { $_ -notin $pending })
    if ($run.Count) {
        $gate = @{ BuildDirectory = $buildDir; Test = $run }
        if (!$allowGui) { $gate.ExcludeGui = $true }
        # Never delete a live runner lease. Only wait for sharing violations;
        # application/test failures are returned unchanged and never retried.
        $lockPath = Join-Path $env:LOCALAPPDATA 'OkuFlow/test-evidence/runner.lock'
        $deadline = [DateTime]::UtcNow.AddMinutes(10)
        while (Test-Path -LiteralPath $lockPath) {
            try {
                $lease = [IO.File]::Open($lockPath, 'Open', 'ReadWrite', 'None')
                $lease.Dispose()
                break
            } catch [IO.IOException] {
                if ([DateTime]::UtcNow -ge $deadline) { throw 'Timed out waiting for the test runner lease; leave it intact.' }
                Write-Host 'Waiting for the existing test runner lease.'
                Start-Sleep -Seconds 5
            }
        }
        & "$PSScriptRoot/run_test_gate.ps1" @gate
        if ($LASTEXITCODE) { throw 'Selected test gate failed.' }
    }
    foreach ($check in $selection.extraChecks) {
        switch ($check) {
            'translations' {
                & "$PSScriptRoot/check_translations.ps1"
                if ($LASTEXITCODE) { throw 'Translation check failed.' }
            }
            'android-host-protocol' {
                & python -B -m unittest discover -s android/tests -v
                if ($LASTEXITCODE) { throw 'Android host protocol check failed.' }
            }
            default { throw "Unknown extra check: $check" }
        }
    }
    Write-Host "SCOPED PASS ($Preset, $($selection.mode) selection). Tests ran ($($run.Count)): $($run -join ', ')"
    Write-Host "Extra checks: $($selection.extraChecks -join ', ')"
    Write-Host "GUI PENDING ($($pending.Count)): $($pending -join ', ')"
    Write-Host 'Development validation only. This is not the release gate.'
} finally {
    Pop-Location
}
