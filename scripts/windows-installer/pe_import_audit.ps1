#requires -Version 7.0
<#
.SYNOPSIS
    Bounded PE import auditor for OkuFlow first-party executables and staged runtimes.
.DESCRIPTION
    Uses Visual Studio dumpbin.exe (/nologo /dependents) via resolve_vs.ps1 to audit
    first-party binaries (oku_flow.exe, OkuFlowApp.exe, okuflow_mcp.exe) against
    declared Windows system libraries and staged bundle DLLs. Enforces that /MT
    binaries (oku_flow.exe launcher and okuflow_mcp.exe) import zero Qt or dynamic
    VC runtime DLLs. Results are cached by (peSha256, policyDigest) under .work/scratch/.
#>
[CmdletBinding()]
param(
    [string]$BundlePath,
    [string[]]$ExecutablePaths,
    [string]$CachePath
)

. (Join-Path $PSScriptRoot '..\windows-build\resolve_vs.ps1')
. (Join-Path $PSScriptRoot '..\windows-build\work_dir.ps1')

$script:AllowedWindowsSystemDlls = [Collections.Generic.HashSet[string]]::new([string[]]@(
    'kernel32.dll', 'user32.dll', 'gdi32.dll', 'advapi32.dll', 'shell32.dll',
    'ole32.dll', 'oleaut32.dll', 'comctl32.dll', 'comdlg32.dll', 'shlwapi.dll',
    'version.dll', 'bcrypt.dll', 'crypt32.dll', 'ws2_32.dll', 'iphlpapi.dll',
    'setupapi.dll', 'winmm.dll', 'imm32.dll', 'dwmapi.dll', 'uxtheme.dll',
    'd3d11.dll', 'd3d12.dll', 'dxgi.dll', 'd3dcompiler_47.dll', 'windowscodecs.dll',
    'mf.dll', 'mfplat.dll', 'mfreadwrite.dll', 'propsys.dll', 'userenv.dll',
    'mpr.dll', 'netapi32.dll', 'wtsapi32.dll', 'secur32.dll', 'rpcrt4.dll',
    'winspool.drv', 'cfgmgr32.dll', 'powrprof.dll', 'shcore.dll', 'winhttp.dll',
    'ntdll.dll', 'api-ms-win-core-synch-l1-2-0.dll', 'api-ms-win-core-winrt-l1-1-0.dll',
    'api-ms-win-core-winrt-string-l1-1-0.dll', 'api-ms-win-core-com-l1-1-0.dll',
    'runtimeobject.dll', 'nvcuda.dll', 'opengl32.dll', 'usp10.dll', 'dwrite.dll',
    'd2d1.dll', 'ucrtbase.dll', 'vcruntime140.dll', 'vcruntime140_1.dll', 'msvcp140.dll',
    # Windows Installer: in-app updates find the installed OkuFlow by its MSI UpgradeCode.
    'msi.dll'
), [StringComparer]::OrdinalIgnoreCase)

# The launcher checks every pinned Microsoft runtime file before it starts the
# app, so the /MD app may import any of them. /MT executables may not.
$script:PinnedVcRuntimeDlls = [Collections.Generic.HashSet[string]]::new([string[]]@(
    (Get-Content -LiteralPath (Join-Path $PSScriptRoot '../vc-runtime/pins.json') -Raw | ConvertFrom-Json).files.name
), [StringComparer]::OrdinalIgnoreCase)
if (-not $script:PinnedVcRuntimeDlls.Count) { throw 'The Microsoft runtime pins list no files.' }

$script:StaticRuntimeForbiddenPattern = '^(qt6|vcruntime140|msvcp140|ucrtbase|concrt140|mfc140|vcomp140).*\.dll$'

function Get-PeDirectImports([string]$PePath, [string]$DumpbinPath) {
    $lines = @(& $DumpbinPath /nologo /dependents $PePath)
    if ($LASTEXITCODE -ne 0) { throw "dumpbin /dependents failed for $PePath" }
    $imports = [Collections.Generic.List[string]]::new()
    $delayed = $false
    $isApp = (Split-Path $PePath -Leaf) -eq 'OkuFlowApp.exe'
    foreach ($line in $lines) {
        if ($line -match 'image has the following (delay load )?dependencies:') {
            $delayed = [bool]$Matches[1]
            continue
        }
        if ($line -match '^\s+([A-Za-z0-9_.\-+]+\.(?:dll|drv))\s*$') {
            $name = $Matches[1].ToLowerInvariant()
            if ($isApp -and $name -eq 'vcomp140.dll') {
                # OpenMP is optional and resolved from System32 on first use.
                if (-not $delayed) { throw "Mandatory import of optional runtime $name in $PePath" }
                continue
            }
            $imports.Add($name)
        }
    }
    @($imports | Sort-Object -Unique)
}

function Invoke-OkuFlowPeImportAudit {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)][string[]]$Targets,
        [string[]]$BundleDllNames = @(),
        [string]$AuditCachePath = ''
    )
    $vs = Resolve-OkuFlowVsInstallation -Range '[17.0,)'
    if (-not $vs.DumpbinPath) { throw 'dumpbin.exe is unavailable for PE import auditing.' }

    $bundleSet = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($dll in $BundleDllNames) { [void]$bundleSet.Add($dll.ToLowerInvariant()) }

    $policyText = 'pe-audit-v3|' + (($script:AllowedWindowsSystemDlls | Sort-Object) -join ',') + '|' +
        (($script:PinnedVcRuntimeDlls | Sort-Object) -join ',') + '|' + (($bundleSet | Sort-Object) -join ',')
    $policyDigest = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($policyText))).ToLowerInvariant()

    $cache = @{}
    if ($AuditCachePath -and (Test-Path -LiteralPath $AuditCachePath -PathType Leaf)) {
        try { $cache = Get-Content -LiteralPath $AuditCachePath -Raw | ConvertFrom-Json -AsHashtable } catch { $cache = @{} }
    }
    $dirty = $false
    $results = [Collections.Generic.List[object]]::new()

    foreach ($pe in $Targets) {
        $full = (Resolve-Path -LiteralPath $pe).Path
        $leaf = (Split-Path $full -Leaf).ToLowerInvariant()
        $sha = (Get-FileHash -LiteralPath $full -Algorithm SHA256).Hash.ToLowerInvariant()
        $cacheKey = "$leaf|$sha|$policyDigest"
        $isStaticBinary = $leaf -in @('oku_flow.exe', 'okuflow_launcher.exe', 'okuflow_mcp.exe')

        if ($cache.ContainsKey($cacheKey)) {
            $entry = $cache[$cacheKey]
            $imports = @($entry.imports)
        } else {
            $imports = @(Get-PeDirectImports -PePath $full -DumpbinPath $vs.DumpbinPath)
            $cache[$cacheKey] = @{ pe = $leaf; sha256 = $sha; imports = $imports }
            $dirty = $true
        }

        if (-not $imports.Count -or 'kernel32.dll' -notin $imports) {
            throw "PE import audit failed for $leaf : missing expected kernel32.dll import."
        }
        $unexpected = [Collections.Generic.List[string]]::new()
        foreach ($imp in $imports) {
            if ($isStaticBinary -and $imp -match $script:StaticRuntimeForbiddenPattern) {
                $unexpected.Add("$imp (forbidden on /MT executable)")
                continue
            }
            if ($imp -match '^api-ms-win-') { continue }
            if ($script:AllowedWindowsSystemDlls.Contains($imp)) { continue }
            if (-not $isStaticBinary -and
                ($script:PinnedVcRuntimeDlls.Contains($imp) -or $bundleSet.Contains($imp))) { continue }
            $unexpected.Add($imp)
        }
        if ($unexpected.Count) {
            throw "PE import audit refused $leaf : unexpected dependencies: $($unexpected -join ', ')"
        }
        $results.Add([pscustomobject]@{
            executable  = $leaf
            sha256      = $sha
            staticCrt   = $isStaticBinary
            importCount = $imports.Count
            imports     = $imports
        })
    }

    if ($dirty -and $AuditCachePath) {
        New-Item -ItemType Directory -Path (Split-Path $AuditCachePath -Parent) -Force | Out-Null
        $tmp = "$AuditCachePath.$([Guid]::NewGuid().ToString('N')).tmp"
        $cache | ConvertTo-Json -Depth 6 -Compress | Set-Content -LiteralPath $tmp -Encoding utf8NoBOM
        [IO.File]::Move($tmp, $AuditCachePath, $true)
    }
    return $results
}

if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    $targets = [Collections.Generic.List[string]]::new()
    $bundleDlls = [Collections.Generic.List[string]]::new()
    if ($BundlePath) {
        $fullBundle = (Resolve-Path -LiteralPath $BundlePath).Path
        foreach ($dll in (Get-ChildItem -LiteralPath $fullBundle -File -Recurse -Filter '*.dll')) {
            $bundleDlls.Add($dll.Name.ToLowerInvariant())
        }
        foreach ($rel in @('oku_flow.exe', 'app\OkuFlowApp.exe', 'app\okuflow_mcp.exe', 'OkuFlowApp.exe', 'okuflow_mcp.exe')) {
            $p = Join-Path $fullBundle $rel
            if (Test-Path -LiteralPath $p -PathType Leaf) { $targets.Add($p) }
        }
    }
    if ($ExecutablePaths) {
        foreach ($e in $ExecutablePaths) { $targets.Add($e) }
    }
    if (-not $targets.Count) { throw 'Supply -BundlePath or -ExecutablePaths.' }
    if (-not $CachePath) {
        $layout = Get-OkuFlowWorkLayout
        $CachePath = Join-Path $layout.ScratchRoot 'pe-import-audit-cache.json'
    }
    $report = Invoke-OkuFlowPeImportAudit -Targets @($targets) -BundleDllNames @($bundleDlls) -AuditCachePath $CachePath
    Write-Output "PASS: bounded PE import audit verified $($report.Count) executable(s)."
}
