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
    }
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
