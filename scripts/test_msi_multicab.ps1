#requires -Version 7.0
<#
.SYNOPSIS
    End-to-end headless contract test for WiX 5.0.2 multi-CAB MSI packaging,
    content-keyed .work/cab-cache reuse/invalidation, path-bound extraction
    verification, and bounded PE import auditing.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$LauncherExe,
    [string]$McpExe = '',
    [string]$AppExe = '',
    [string]$QtBinDirectory = ''
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'windows-installer\pe_import_audit.ps1')

. (Join-Path $PSScriptRoot 'windows-build\work_dir.ps1')
$work = Get-OkuFlowLocalPath ('msi-multicab-contract\' + [Guid]::NewGuid().ToString('N'))
$bundle = Join-Path $work 'bundle'
$cabCache = Join-Path $work 'cab-cache'
$outCold = Join-Path $work 'out-cold'
$outWarm = Join-Path $work 'out-warm'
$outMut = Join-Path $work 'out-mut'
New-Item -ItemType Directory -Path $bundle, $cabCache -Force | Out-Null

function Write-BundleFile([string]$RelPath, [byte[]]$Bytes) {
    $dest = Join-Path $bundle $RelPath
    New-Item -ItemType Directory -Path (Split-Path $dest -Parent) -Force | Out-Null
    [IO.File]::WriteAllBytes($dest, $Bytes)
}

function Write-BundleManifest([string]$Root) {
    $allFiles = @(Get-ChildItem -LiteralPath $Root -File -Recurse | Where-Object {
        $_.Name -notin @('SHA256SUMS.txt', 'release-manifest.json', 'SBOM.spdx.json')
    } | Sort-Object FullName)
    $records = [Collections.Generic.List[object]]::new()
    $sums = [Collections.Generic.List[string]]::new()
    $mcpRecord = $null
    foreach ($f in $allFiles) {
        $rel = [IO.Path]::GetRelativePath($Root, $f.FullName).Replace('\', '/')
        $sha = (Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
        $rec = [ordered]@{ path = $rel; bytes = $f.Length; sha256 = $sha }
        $records.Add($rec)
        $sums.Add("$sha  $rel")
        if ($rel -eq 'app/okuflow_mcp.exe') { $mcpRecord = $rec }
    }
    $manifest = [ordered]@{
        schemaVersion   = 2
        sourceCommit    = ('a' * 40)
        sourceTreeDirty = $false
        generatedUtc    = [DateTime]::UtcNow.ToString('o')
        files           = @($records)
    }
    if ($mcpRecord) {
        $manifest.agentControl = [ordered]@{
            path      = 'app/okuflow_mcp.exe'
            sha256    = $mcpRecord.sha256
            buildInfo = [ordered]@{
                schema              = 1
                product             = 'OkuFlow MCP'
                protocol            = '2025-11-25'
                catalogEdition      = 'v1'
                deployedImagePolicy = $true
            }
        }
    }
    $manifest | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $Root 'release-manifest.json') -Encoding utf8NoBOM
    ($sums -join "`n") + "`n" | Set-Content -LiteralPath (Join-Path $Root 'SHA256SUMS.txt') -Encoding utf8NoBOM
    '{"spdxVersion":"SPDX-2.3"}' | Set-Content -LiteralPath (Join-Path $Root 'SBOM.spdx.json') -Encoding utf8NoBOM
}

try {
    $launcherBytes = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $LauncherExe).Path)
    Write-BundleFile 'oku_flow.exe' $launcherBytes
    Write-BundleFile 'app/OkuFlowApp.exe' $launcherBytes
    if ($McpExe -and (Test-Path -LiteralPath $McpExe -PathType Leaf)) {
        Write-BundleFile 'app/okuflow_mcp.exe' ([IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $McpExe).Path))
    } else {
        Write-BundleFile 'app/okuflow_mcp.exe' $launcherBytes
    }
    Write-BundleFile 'app/platform-tools/adb.exe' ([Text.Encoding]::UTF8.GetBytes('synthetic-adb'))
    Write-BundleFile 'app/sources/adb-37.0.0-okuflow-source.zip' ([Text.Encoding]::UTF8.GetBytes('synthetic-adb-src'))
    Write-BundleFile 'app/licenses/MICROSOFT_VC_RUNTIME_LICENSE.rtf' ([Text.Encoding]::UTF8.GetBytes('synthetic-license'))
    # Identical basenames in distinct directories with equal length and distinct content (tests path-binding!)
    Write-BundleFile 'app/dir_a/same_name.dat' ([Text.Encoding]::UTF8.GetBytes('AAAA-PAYLOAD-0001'))
    Write-BundleFile 'app/dir_b/same_name.dat' ([Text.Encoding]::UTF8.GetBytes('BBBB-PAYLOAD-0002'))
    # Distinct immutable CAB groups: Qt, TensorRT, and OCR Models
    Write-BundleFile 'app/Qt6Core.dll' ([byte[]]::new(200000))
    Write-BundleFile 'app/ocr/tensorrt/bin/nvinfer_11.dll' ([byte[]]::new(220000))
    Write-BundleFile 'app/ocr/det/medium/inference.onnx' ([byte[]]::new(180000))
    Write-BundleManifest $bundle

    Write-Host '=== 1. Bounded PE import audit on real first-party executables ==='
    $peTargets = @((Resolve-Path -LiteralPath $LauncherExe).Path)
    if ($McpExe -and (Test-Path -LiteralPath $McpExe -PathType Leaf)) {
        $peTargets += (Resolve-Path -LiteralPath $McpExe).Path
    }
    $auditReport = Invoke-OkuFlowPeImportAudit -Targets $peTargets -AuditCachePath (Join-Path $work 'pe-cache.json')
    if ($auditReport.Count -ne $peTargets.Count) { throw 'PE import audit count mismatch.' }
    Write-Host "PASS: PE import audit verified $($auditReport.Count) /MT executable(s) (zero dynamic CRT/Qt imports)."
    if ($AppExe) {
        # The build names the app like the /MT launcher; the bundle renames it.
        $appCopy = Join-Path $work 'pe-audit/OkuFlowApp.exe'
        New-Item -ItemType Directory -Path (Split-Path $appCopy -Parent) -Force | Out-Null
        Copy-Item -LiteralPath $AppExe -Destination $appCopy
        $qtDlls = @((Get-ChildItem -LiteralPath $QtBinDirectory -File -Filter 'Qt6*.dll').Name)
        if (-not $qtDlls.Count) { throw "No Qt runtime DLLs in $QtBinDirectory" }
        $appReport = @(Invoke-OkuFlowPeImportAudit -Targets $appCopy -BundleDllNames $qtDlls)
        if ($appReport.Count -ne 1 -or $appReport[0].staticCrt) { throw 'The app was not audited as an /MD executable.' }
        $refused = $false
        try { Invoke-OkuFlowPeImportAudit -Targets $appCopy | Out-Null }
        catch {
            if ($_.Exception.Message -notmatch 'unexpected dependencies: .*qt6') { throw }
            $refused = $true
        }
        if (-not $refused) { throw 'PE import audit accepted app imports missing from the bundle.' }
        Write-Host "PASS: PE import audit verified $($appReport[0].importCount) app imports and refused undeclared ones."
    }

    Write-Host '=== 2. Cold multi-CAB MSI build (WiX 5.0.2) ==='
    & (Join-Path $PSScriptRoot 'build_msi.ps1') -Version '0.9.1' -BundlePath $bundle -OutputDirectory $outCold -AllowUnsignedPreview -CabCacheRoot $cabCache -MaxCabBytes 150000
    if ($LASTEXITCODE) { throw 'Cold MSI build failed.' }
    $coldReceipt = Get-Content -LiteralPath (Join-Path $outCold 'OkuFlow-0.9.1-x64.msi.json') -Raw | ConvertFrom-Json
    if ($coldReceipt.wixVersion -ne '5.0.2') { throw "Expected WiX 5.0.2, got $($coldReceipt.wixVersion)" }
    if ($coldReceipt.cabCount -lt 4) { throw "Expected >=4 CABs (app/qt/trt/models), got $($coldReceipt.cabCount)" }
    if ($coldReceipt.cabCacheHits -ne 0 -or $coldReceipt.cabCacheMisses -ne $coldReceipt.cabCount) {
        throw "Cold build cache stats wrong: hits=$($coldReceipt.cabCacheHits) misses=$($coldReceipt.cabCacheMisses)"
    }
    Write-Host "PASS: Cold build created $($coldReceipt.cabCount) CABs with WiX $($coldReceipt.wixVersion) and passed path-bound verification."

    Write-Host '=== 3. Warm multi-CAB MSI build (100% CAB cache reuse) ==='
    & (Join-Path $PSScriptRoot 'build_msi.ps1') -Version '0.9.1' -BundlePath $bundle -OutputDirectory $outWarm -AllowUnsignedPreview -CabCacheRoot $cabCache -MaxCabBytes 150000 -SnapshotVerified
    if ($LASTEXITCODE) { throw 'Warm MSI build failed.' }
    $warmReceipt = Get-Content -LiteralPath (Join-Path $outWarm 'OkuFlow-0.9.1-x64.msi.json') -Raw | ConvertFrom-Json
    if ($warmReceipt.cabCacheHits -ne $warmReceipt.cabCount -or $warmReceipt.cabCacheMisses -ne 0) {
        throw "Warm build did not reuse all CABs: hits=$($warmReceipt.cabCacheHits) misses=$($warmReceipt.cabCacheMisses)"
    }
    Write-Host "PASS: Warm build reused $($warmReceipt.cabCacheHits)/$($warmReceipt.cabCount) CABs."

    Write-Host '=== 4. Same-length, same-timestamp mutation invalidates ONLY app CAB ==='
    $mutFile = Join-Path $bundle 'app/dir_a/same_name.dat'
    $origMtime = (Get-Item -LiteralPath $mutFile).LastWriteTimeUtc
    [IO.File]::WriteAllBytes($mutFile, [Text.Encoding]::UTF8.GetBytes('XXXX-PAYLOAD-0001'))
    [IO.File]::SetLastWriteTimeUtc($mutFile, $origMtime)
    Write-BundleManifest $bundle
    & (Join-Path $PSScriptRoot 'build_msi.ps1') -Version '0.9.1' -BundlePath $bundle -OutputDirectory $outMut -AllowUnsignedPreview -CabCacheRoot $cabCache -MaxCabBytes 150000 -SnapshotVerified
    if ($LASTEXITCODE) { throw 'Mutated MSI build failed.' }
    $mutReceipt = Get-Content -LiteralPath (Join-Path $outMut 'OkuFlow-0.9.1-x64.msi.json') -Raw | ConvertFrom-Json
    $immutableCabs = @($mutReceipt.cabinets.PSObject.Properties | Where-Object { $_.Value.group -in @('qt', 'trt', 'models') })
    $rebuiltImmutable = @($immutableCabs | Where-Object { -not $_.Value.cached })
    if (-not $immutableCabs.Count -or $rebuiltImmutable.Count -gt 0 -or $mutReceipt.cabCacheMisses -lt 1) {
        throw "Expected mutated app CAB(s) to rebuild while all $($immutableCabs.Count) immutable CABs (qt/trt/models) are reused; hits=$($mutReceipt.cabCacheHits) misses=$($mutReceipt.cabCacheMisses)"
    }
    Write-Host "PASS: Same-length/same-mtime mutation rebuilt $($mutReceipt.cabCacheMisses) app CAB(s) and reused all $($immutableCabs.Count) immutable CABs ($($mutReceipt.cabCacheHits)/$($mutReceipt.cabCount) total cached)."

    Write-Host '=== 5. Negative test: path-swap with identical hash multiset MUST FAIL ==='
    $fileA = Join-Path $bundle 'app/dir_a/same_name.dat'
    $fileB = Join-Path $bundle 'app/dir_b/same_name.dat'
    $bytesA = [IO.File]::ReadAllBytes($fileA)
    $bytesB = [IO.File]::ReadAllBytes($fileB)
    [IO.File]::WriteAllBytes($fileA, $bytesB)
    [IO.File]::WriteAllBytes($fileB, $bytesA)
    $swapRefused = $false
    try {
        & (Join-Path $PSScriptRoot 'test_msi_package.ps1') -InstallerPath (Join-Path $outMut 'OkuFlow-0.9.1-x64.msi') -BundlePath $bundle | Out-Null
    } catch {
        if ($_.Exception.Message -match 'Path-bound payload hash mismatch') { $swapRefused = $true }
        else { throw "Unexpected error on path-swap negative test: $($_.Exception.Message)" }
    }
    if (-not $swapRefused) { throw 'CRITICAL: test_msi_package.ps1 accepted swapped payload paths with identical hash multiset!' }
    Write-Host 'PASS: Path-swap negative test was refused by test_msi_package.ps1.'
    Write-Host 'ALL MULTI-CAB MSI + CAB-CACHE + PATH-BOUND + PE-IMPORT-AUDIT CHECKS PASSED!'
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
