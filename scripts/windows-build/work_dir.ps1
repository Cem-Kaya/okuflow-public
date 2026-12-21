#Requires -Version 7.0
<#
.SYNOPSIS
    Project-local .work/ workspace resolver with Git worktree inheritance.
.DESCRIPTION
    Resolves per-checkout local work storage (<repo>\.work by default, overridable
    via absolute OKUFLOW_WORK_DIR) and shared read-only asset storage
    (OKUFLOW_SHARED_WORK_DIR or <primary-checkout>\.work when running inside a
    linked Git worktree).

    In a linked Git worktree:
      - build/, evidence/, scratch/, and writable engine overlays stay local.
      - models/, engines/ (read-only seed), sdk/, and cab-cache/ (read-only seed)
        are auto-inherited from the primary checkout without duplicating caches.

    LocalRoot is the primary checkout's ignored .build folder: build inputs
    (WiX, qpdf, WinGet packages, OCR SDKs, adb), test evidence and script
    scratch. Linked worktrees share it, so nothing is downloaded twice and
    nothing is written outside the checkout.
#>
[CmdletBinding()]
param(
    [string]$RepositoryRoot,
    [switch]$PrintWorkDir,
    [switch]$PrintSharedWorkDir,
    [switch]$Json
)

function Resolve-OkuFlowPrimaryCheckout([string]$RepoPath) {
    $fullRepo = [IO.Path]::GetFullPath($RepoPath).TrimEnd('\', '/')
    # Fast path: inspect .git file/directory directly without spawning git if possible,
    # falling back to git rev-parse for full fidelity.
    $dotGit = Join-Path $fullRepo '.git'
    if (Test-Path -LiteralPath $dotGit -PathType Container) {
        return $fullRepo
    }
    if (Test-Path -LiteralPath $dotGit -PathType Leaf) {
        $line = (Get-Content -LiteralPath $dotGit -TotalCount 1 -ErrorAction SilentlyContinue)
        if ($line -match '^gitdir:\s*(.+)$') {
            $gitDir = $Matches[1].Trim()
            if (-not [IO.Path]::IsPathRooted($gitDir)) {
                $gitDir = Join-Path $fullRepo $gitDir
            }
            $gitDir = [IO.Path]::GetFullPath($gitDir).TrimEnd('\', '/')
            $commonFile = Join-Path $gitDir 'commondir'
            if (Test-Path -LiteralPath $commonFile -PathType Leaf) {
                $commonRel = (Get-Content -LiteralPath $commonFile -Raw).Trim()
                $commonDir = if ([IO.Path]::IsPathRooted($commonRel)) {
                    [IO.Path]::GetFullPath($commonRel).TrimEnd('\', '/')
                } else {
                    [IO.Path]::GetFullPath((Join-Path $gitDir $commonRel)).TrimEnd('\', '/')
                }
                if ((Split-Path $commonDir -Leaf) -ieq '.git') {
                    $primary = Split-Path $commonDir -Parent
                    if (Test-Path -LiteralPath $primary -PathType Container) {
                        return $primary
                    }
                }
            }
        }
    }
    $gitExe = Get-Command git -CommandType Application -ErrorAction SilentlyContinue
    if ($gitExe) {
        $common = (& $gitExe.Source -C $fullRepo rev-parse --path-format=absolute --git-common-dir 2>$null)
        if ($LASTEXITCODE -eq 0 -and -not [string]::IsNullOrWhiteSpace($common)) {
            $commonPath = [IO.Path]::GetFullPath($common.Trim()).TrimEnd('\', '/')
            if ((Split-Path $commonPath -Leaf) -ieq '.git') {
                return (Split-Path $commonPath -Parent)
            }
        }
    }
    return $fullRepo
}

function Get-OkuFlowWorkLayout {
    [CmdletBinding()]
    param([string]$RepoPath)
    if ([string]::IsNullOrWhiteSpace($RepoPath)) {
        $RepoPath = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
    }
    $fullRepo = [IO.Path]::GetFullPath($RepoPath).TrimEnd('\', '/')
    $primaryRepo = Resolve-OkuFlowPrimaryCheckout $fullRepo
    $isWorktree = -not $fullRepo.Equals($primaryRepo, [StringComparison]::OrdinalIgnoreCase)

    $workDir = $env:OKUFLOW_WORK_DIR
    if (-not [string]::IsNullOrWhiteSpace($workDir)) {
        if (-not [IO.Path]::IsPathRooted($workDir)) {
            throw "OKUFLOW_WORK_DIR must be an absolute path; got '$workDir'."
        }
        $workDir = [IO.Path]::GetFullPath($workDir).TrimEnd('\', '/')
    } else {
        $workDir = Join-Path $fullRepo '.work'
    }

    $sharedWorkDir = $env:OKUFLOW_SHARED_WORK_DIR
    if (-not [string]::IsNullOrWhiteSpace($sharedWorkDir)) {
        if (-not [IO.Path]::IsPathRooted($sharedWorkDir)) {
            throw "OKUFLOW_SHARED_WORK_DIR must be an absolute path; got '$sharedWorkDir'."
        }
        $sharedWorkDir = [IO.Path]::GetFullPath($sharedWorkDir).TrimEnd('\', '/')
    } elseif ($isWorktree) {
        $sharedWorkDir = Join-Path $primaryRepo '.work'
    } else {
        $sharedWorkDir = $workDir
    }

    [pscustomobject]@{
        RepositoryRoot     = $fullRepo
        PrimaryCheckout    = $primaryRepo
        IsWorktree         = $isWorktree
        WorkDir            = $workDir
        SharedWorkDir      = $sharedWorkDir
        BuildRoot          = Join-Path $workDir 'build'
        EvidenceRoot       = Join-Path $workDir 'evidence'
        ScratchRoot        = Join-Path $workDir 'scratch'
        LocalEnginesDir    = Join-Path $workDir 'engines'
        LocalCabCacheDir   = Join-Path $workDir 'cab-cache'
        SharedModelsDir    = Join-Path $sharedWorkDir 'models'
        SharedEnginesDir   = Join-Path $sharedWorkDir 'engines'
        SharedSdkDir       = Join-Path $sharedWorkDir 'sdk'
        SharedCabCacheDir  = Join-Path $sharedWorkDir 'cab-cache'
        LocalRoot          = Join-Path $primaryRepo '.build'
    }
}

# <primary checkout>\.build\<Name>: build inputs, evidence and scratch.
function Get-OkuFlowLocalPath {
    [CmdletBinding()]
    param([Parameter(Mandatory)][string]$Name, [string]$RepoPath)
    Join-Path (Get-OkuFlowWorkLayout -RepoPath $RepoPath).LocalRoot $Name
}

# Gate evidence and native test evidence. OKUFLOW_TEST_EVIDENCE_ROOT (absolute)
# moves it; run_test_gate.ps1 passes the resolved root to every test it runs.
function Get-OkuFlowTestEvidenceRoot {
    [CmdletBinding()]
    param([string]$RepoPath)
    if (-not [string]::IsNullOrWhiteSpace($env:OKUFLOW_TEST_EVIDENCE_ROOT)) {
        if (-not [IO.Path]::IsPathRooted($env:OKUFLOW_TEST_EVIDENCE_ROOT)) {
            throw "OKUFLOW_TEST_EVIDENCE_ROOT must be an absolute path; got '$env:OKUFLOW_TEST_EVIDENCE_ROOT'."
        }
        return [IO.Path]::GetFullPath($env:OKUFLOW_TEST_EVIDENCE_ROOT).TrimEnd('\', '/')
    }
    Get-OkuFlowLocalPath -Name 'test-evidence' -RepoPath $RepoPath
}

# The tracked-runner lease is a named mutex in this logon session, not a file:
# gates in other build trees, worktrees and checkouts never overlap, and a
# crashed holder releases it. OKUFLOW_TEST_RUNNER_LEASE names a separate scope
# (the gate contract test uses one so it never waits for its parent gate).
function Get-OkuFlowRunnerLeaseName {
    $scope = $env:OKUFLOW_TEST_RUNNER_LEASE
    if ([string]::IsNullOrWhiteSpace($scope)) { return 'Local\OkuFlowTestRunner' }
    if ($scope -notmatch '^[A-Za-z0-9_-]{1,64}$') { throw "OKUFLOW_TEST_RUNNER_LEASE must be 1-64 letters, digits, '_' or '-'." }
    return "Local\OkuFlowTestRunner-$scope"
}

# Returns the held mutex, or $null when another runner kept it for $TimeoutSeconds.
function Enter-OkuFlowRunnerLease {
    [CmdletBinding()]
    param([int]$TimeoutSeconds = 0, [string]$WaitMessage)
    $mutex = [Threading.Mutex]::new($false, (Get-OkuFlowRunnerLeaseName))
    try {
        $held = try { $mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $true }
        if (-not $held -and $TimeoutSeconds -gt 0) {
            if ($WaitMessage) { Write-Host $WaitMessage }
            $held = try { $mutex.WaitOne([TimeSpan]::FromSeconds($TimeoutSeconds)) } catch [Threading.AbandonedMutexException] { $true }
        }
    } catch { $mutex.Dispose(); throw }
    if (-not $held) { $mutex.Dispose(); return $null }
    return $mutex
}

function Exit-OkuFlowRunnerLease($Lease) {
    if (-not $Lease) { return }
    try { $Lease.ReleaseMutex() } finally { $Lease.Dispose() }
}

function Resolve-OkuFlowPresetBuildDir {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)][string]$RepoPath,
        [Parameter(Mandatory)][string]$ConfigurePresetName,
        [string]$PresetBinaryDir
    )
    $layout = Get-OkuFlowWorkLayout -RepoPath $RepoPath
    if (-not [string]::IsNullOrWhiteSpace($env:OKUFLOW_WORK_DIR)) {
        return Join-Path $layout.BuildRoot $ConfigurePresetName
    }
    if (-not [string]::IsNullOrWhiteSpace($PresetBinaryDir)) {
        $resolved = $PresetBinaryDir.Replace('${sourceDir}', $layout.RepositoryRoot).Replace('${presetName}', $ConfigurePresetName)
        return [IO.Path]::GetFullPath($resolved)
    }
    return Join-Path $layout.BuildRoot $ConfigurePresetName
}

if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    $layout = Get-OkuFlowWorkLayout -RepoPath $RepositoryRoot
    if ($PrintWorkDir) { Write-Output $layout.WorkDir; exit 0 }
    if ($PrintSharedWorkDir) { Write-Output $layout.SharedWorkDir; exit 0 }
    if ($Json) { $layout | ConvertTo-Json -Depth 4; exit 0 }
}
