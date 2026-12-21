#requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^\d+\.\d+\.\d+$')][string]$Version,
    [string]$BundlePath = (Join-Path $PSScriptRoot '..\dist\OkuFlow'),
    [string]$OutputDirectory = (Join-Path $PSScriptRoot '..\dist\Installers'),
    [switch]$AllowUnsignedPreview,
    [switch]$SnapshotVerified,
    [string]$CabCacheRoot = '',
    [ValidateRange(65536, 1073741824)][long]$MaxCabBytes = 188743680
)
. (Join-Path $PSScriptRoot 'windows-installer\common.ps1')
. (Join-Path $PSScriptRoot 'windows-installer\wix_tool.ps1')
. (Join-Path $PSScriptRoot 'windows-build\work_dir.ps1')

$parsedVersion = [version]$Version
if ($parsedVersion.Major -gt 255 -or $parsedVersion.Minor -gt 255 -or $parsedVersion.Build -gt 65535) {
    throw 'MSI version fields exceed Windows Installer limits.'
}
$repository = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$workLayout = Get-OkuFlowWorkLayout -RepoPath $repository
$pins = Get-Content (Join-Path $PSScriptRoot 'windows-installer\tools.json') -Raw | ConvertFrom-Json
$toolDirectory = Get-OkuFlowLocalPath "installer-tools\wix-$($pins.wix.version)" -RepoPath $repository
$wix = Get-VerifiedWixTool $pins.wix $toolDirectory
$actualVersion = Invoke-VerifiedWix $wix -Arguments @('--version')
if ($actualVersion -notlike "$($pins.wix.version)+*") { throw "Unexpected WiX tool version: $actualVersion (expected $($pins.wix.version))" }
$wixExeSha256 = (Get-FileHash -LiteralPath $wix.Executable -Algorithm SHA256).Hash.ToLowerInvariant()

$work = Get-OkuFlowLocalPath "installer-build\$Version-$([Guid]::NewGuid().ToString('N'))" -RepoPath $repository
New-Item -ItemType Directory -Path $work -Force | Out-Null

# Reuse an already-verified snapshot from publish_windows_release.ps1 to avoid
# duplicating a multi-GB bundle copy; standalone callers still build a fresh snapshot.
if ($SnapshotVerified) {
    $verifiedRoot = (Resolve-Path -LiteralPath $BundlePath).Path
    $manifest = Get-Content -LiteralPath (Join-Path $verifiedRoot 'release-manifest.json') -Raw | ConvertFrom-Json
    if ($manifest.schemaVersion -ne 2 -or $manifest.sourceTreeDirty -or $manifest.sourceCommit -notmatch '^[a-f0-9]{40}$') {
        throw 'Installer requires a clean, tracked release bundle with schema-2 provenance.'
    }
    $records = [Collections.Generic.List[object]]::new()
    foreach ($r in $manifest.files) { $records.Add($r) }
    foreach ($name in @('SHA256SUMS.txt', 'release-manifest.json', 'SBOM.spdx.json')) {
        $f = Get-Item -LiteralPath (Join-Path $verifiedRoot $name)
        $records.Add([pscustomobject]@{ path = $name; bytes = $f.Length; sha256 = (Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash.ToLowerInvariant() })
    }
    $layout = Get-OkuFlowBundleLayout $verifiedRoot
    $snapshot = [pscustomobject]@{ manifest = $manifest; records = @($records); path = $verifiedRoot; layout = $layout }
} else {
    $snapshot = New-VerifiedBundleSnapshot $BundlePath (Join-Path $work 'payload')
}

if ($parsedVersion -ge [version]'0.3.1' -and -not $snapshot.manifest.PSObject.Properties['agentControl']) {
    throw 'OkuFlow 0.3.1 and later require the accepted MCP executable and release inventory.'
}
if (-not $AllowUnsignedPreview) {
    $ownedExecutables = @('oku_flow.exe', $snapshot.layout.ApplicationRelativePath)
    if ($snapshot.manifest.PSObject.Properties['agentControl']) { $ownedExecutables += $snapshot.layout.Prefix + 'okuflow_mcp.exe' }
    foreach ($name in $ownedExecutables) {
        if ((Get-AuthenticodeSignature -LiteralPath (Join-Path $snapshot.path $name)).Status -ne 'Valid') { throw "Unsigned application: $name" }
    }
}

# Deterministic multi-CAB partitioning separates mutable app files from large
# immutable Qt, TensorRT/CUDA/ORT, and OCR model payloads so WiX 5 builds CABs
# in parallel and a 1-file app edit invalidates only app.cab.
function Get-CabinetGroup([string]$RelativePath) {
    $p = $RelativePath.ToLowerInvariant()
    if ($p -match '(^|/)ocr/tensorrt/' -or $p -match '(nvinfer|nvonnxparser|nvrtc|cudart|onnxruntime).*\.dll$') { return 'trt' }
    if ($p -match '(^|/)ocr/(det|rec)/' -or $p -match '\.onnx$') { return 'models' }
    if ($p -match '(^|/)qt6.*\.dll$' -or $p -match '(^|/)(plugins|platforms|styles|imageformats|multimedia|texttospeech|tls|networkinformation|iconengines)/') { return 'qt' }
    return 'app'
}

$sortedRecords = @($snapshot.records | Sort-Object { $_.path.ToLowerInvariant() })
$groupOrder = @('app', 'qt', 'trt', 'models')
$cabinets = [Collections.Generic.List[object]]::new()
$diskId = 1
foreach ($grp in $groupOrder) {
    $members = @($sortedRecords | Where-Object { (Get-CabinetGroup $_.path) -eq $grp })
    if (-not $members.Count) { continue }
    $chunkIndex = 1
    $current = [Collections.Generic.List[object]]::new()
    $currentBytes = [long]0
    foreach ($rec in $members) {
        $sz = [long]$rec.bytes
        if ($current.Count -gt 0 -and ($currentBytes + $sz) -gt $MaxCabBytes) {
            $cabName = "okuflow_${grp}_${chunkIndex}.cab"
            $cabinets.Add([pscustomobject]@{ DiskId = $diskId++; Name = $cabName; Group = $grp; Records = @($current) })
            $current = [Collections.Generic.List[object]]::new()
            $currentBytes = 0
            $chunkIndex++
        }
        $current.Add($rec)
        $currentBytes += $sz
    }
    if ($current.Count -gt 0) {
        $cabName = "okuflow_${grp}_${chunkIndex}.cab"
        $cabinets.Add([pscustomobject]@{ DiskId = $diskId++; Name = $cabName; Group = $grp; Records = @($current) })
    }
}

$compressionLevel = 'high'
$localCabCache = if ($CabCacheRoot) { [IO.Path]::GetFullPath($CabCacheRoot) } else { $workLayout.LocalCabCacheDir }
$sharedCabCache = if ($CabCacheRoot) { $localCabCache } else { $workLayout.SharedCabCacheDir }
New-Item -ItemType Directory -Path $localCabCache -Force | Out-Null

# Compute strict content-keyed digests per cabinet and seed a fresh private -cc
# directory ONLY with CABs whose stored content key AND .cab SHA-256 match.
$privateCabCache = Join-Path $work 'cabcache'
New-Item -ItemType Directory -Path $privateCabCache -Force | Out-Null
$cabMetadata = [ordered]@{}
$cabCacheHits = 0
$cabCacheMisses = 0
$fileDiskMap = @{}

foreach ($cab in $cabinets) {
    $keyLines = [Collections.Generic.List[string]]::new()
    $keyLines.Add("v1|$wixExeSha256|$compressionLevel|$($cab.Name)|$($cab.DiskId)")
    foreach ($rec in $cab.Records) {
        $rel = [string]$rec.path
        $fid = 'F_' + (Get-InstallerStableId "file.$rel").Substring(0, 24)
        $fileDiskMap[$rel] = $cab.DiskId
        $keyLines.Add("$fid|$rel|$($rec.bytes)|$($rec.sha256)")
    }
    $cabKey = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes(($keyLines -join "`n")))).ToLowerInvariant()
    $cabMetadata[$cab.Name] = [ordered]@{ diskId = $cab.DiskId; group = $cab.Group; fileCount = $cab.Records.Count; contentKey = $cabKey; cached = $false }

    # Check local cache first, then read-only inherited primary worktree cache.
    $seeded = $false
    foreach ($cacheRoot in (@($localCabCache, $sharedCabCache) | Select-Object -Unique)) {
        $cachedCab = Join-Path $cacheRoot "$cabKey.cab"
        $cachedMeta = Join-Path $cacheRoot "$cabKey.json"
        if ((Test-Path -LiteralPath $cachedCab -PathType Leaf) -and (Test-Path -LiteralPath $cachedMeta -PathType Leaf)) {
            try {
                $meta = Get-Content -LiteralPath $cachedMeta -Raw | ConvertFrom-Json
                if ($meta.contentKey -ceq $cabKey -and
                    ((Get-FileHash -LiteralPath $cachedCab -Algorithm SHA256).Hash.ToLowerInvariant() -ceq $meta.cabSha256)) {
                    Copy-Item -LiteralPath $cachedCab -Destination (Join-Path $privateCabCache "#$($cab.Name)") -Force
                    $seeded = $true
                    break
                }
            } catch {
                # Corrupt cache entry is ignored and rebuilt cleanly.
            }
        }
    }
    if ($seeded) {
        $cabMetadata[$cab.Name].cached = $true
        $cabCacheHits++
    } else {
        $cabCacheMisses++
    }
}

$productCode = Get-InstallerStableGuid "OkuFlow.MSI.x64.product.$Version"
$sourcePath = Join-Path $work 'OkuFlow.wxs'
$xml = [Xml.XmlWriter]::Create($sourcePath,[Xml.XmlWriterSettings]@{Indent=$true;Encoding=[Text.UTF8Encoding]::new($false)})
$namespace = 'http://wixtoolset.org/schemas/v4/wxs'
function Start-Element([string]$Name, [hashtable]$Attributes=@{}) {
    $xml.WriteStartElement($Name,$namespace)
    foreach($key in ($Attributes.Keys | Sort-Object)) { $xml.WriteAttributeString($key,[string]$Attributes[$key]) }
}
function Write-Element([string]$Name, [hashtable]$Attributes) { Start-Element $Name $Attributes; $xml.WriteEndElement() }
$componentIds = [Collections.Generic.List[string]]::new()
$directories = @{''='INSTALLFOLDER'}
try {
    Start-Element 'Wix'
    Start-Element 'Package' @{Name='OkuFlow';Manufacturer='OkuFlow';Version=$Version;Language='1033';Scope='perMachine';InstallerVersion='500';ProductCode=$productCode;UpgradeCode=$pins.upgradeCode}
    Write-Element 'MajorUpgrade' @{Schedule='afterInstallInitialize';DowngradeErrorMessage='A newer version of OkuFlow is already installed.'}
    foreach ($cab in $cabinets) {
        Write-Element 'Media' @{Id=[string]$cab.DiskId;Cabinet=$cab.Name;EmbedCab='yes';CompressionLevel=$compressionLevel}
    }
    # Advertised shortcuts require PE icon data and the target's .exe extension.
    # Reuse the verified first-party launcher resource, not a bare ICO stream.
    Write-Element 'Icon' @{Id='OkuFlowIcon.exe';SourceFile=(Join-Path $snapshot.path 'oku_flow.exe')}
    Write-Element 'Property' @{Id='ARPPRODUCTICON';Value='OkuFlowIcon.exe'}
    Write-Element 'Property' @{Id='ARPURLINFOABOUT';Value='https://okuflow.com'}
    Write-Element 'Property' @{Id='ARPNOREPAIR';Value='1'}
    Write-Element 'Property' @{Id='MSIRESTARTMANAGERCONTROL';Value='DisableShutdown'}
    Start-Element 'Property' @{Id='OKUFLOW_WINDOWS_BUILD';Secure='yes'}
    Write-Element 'RegistrySearch' @{Id='WindowsBuildSearch';Root='HKLM';Key='SOFTWARE\Microsoft\Windows NT\CurrentVersion';Name='CurrentBuildNumber';Type='raw';Bitness='always64'}
    $xml.WriteEndElement()
    Write-Element 'Launch' @{Condition='Installed OR (VersionNT64 AND OKUFLOW_WINDOWS_BUILD >= 10240)';Message='OkuFlow requires 64-bit Windows 10 or later.'}
    Start-Element 'StandardDirectory' @{Id='DesktopFolder'}; $xml.WriteEndElement()
    Start-Element 'StandardDirectory' @{Id='ProgramMenuFolder'}
    Start-Element 'Directory' @{Id='ApplicationPrograms';Name='OkuFlow'}; $xml.WriteEndElement(); $xml.WriteEndElement()
    Start-Element 'StandardDirectory' @{Id='ProgramFiles64Folder'}
    Start-Element 'Directory' @{Id='INSTALLFOLDER';Name='OkuFlow'}
    $allDirectories = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($record in $sortedRecords) {
        $parts = $record.path.Split('/')
        for($count=1;$count -lt $parts.Count;$count++) { [void]$allDirectories.Add(($parts[0..($count-1)] -join '/')) }
    }
    $xml.WriteEndElement(); $xml.WriteEndElement()
    foreach ($relative in ($allDirectories | Sort-Object { $_.Split('/').Count }, { $_ })) {
        $parent = ($relative -split '/')[0..(($relative -split '/').Count-2)] -join '/'
        if (-not $relative.Contains('/')) { $parent='' }
        $id = 'D_' + (Get-InstallerStableId "directory.$relative").Substring(0,24)
        $directories[$relative]=$id
        Start-Element 'DirectoryRef' @{Id=$directories[$parent]}
        Start-Element 'Directory' @{Id=$id;Name=($relative.Split('/')[-1])}; $xml.WriteEndElement(); $xml.WriteEndElement()
    }
    foreach ($record in $sortedRecords) {
        $relative = [string]$record.path
        $parent = if($relative.Contains('/')) { $relative.Substring(0,$relative.LastIndexOf('/')) } else { '' }
        $id = (Get-InstallerStableId "file.$relative").Substring(0,24)
        $componentId = 'C_' + $id
        $componentIds.Add($componentId)
        Start-Element 'DirectoryRef' @{Id=$directories[$parent]}
        Start-Element 'Component' @{Id=$componentId;Guid=(Get-InstallerStableGuid "OkuFlow.MSI.x64.component.$relative");Bitness='always64'}
        Start-Element 'File' @{Id=('F_'+$id);Source=(Join-Path $snapshot.path $relative);Name=$relative.Split('/')[-1];DiskId=[string]$fileDiskMap[$relative];KeyPath='yes'}
        if ($relative -eq 'oku_flow.exe') {
            foreach($shortcut in @(@{Id='DesktopShortcut';Directory='DesktopFolder'},@{Id='StartMenuShortcut';Directory='ApplicationPrograms'})) {
                $shortcut += @{Name='OkuFlow';Advertise='yes';Icon='OkuFlowIcon.exe';IconIndex='0';WorkingDirectory='INSTALLFOLDER';Description='OkuFlow camera magnifier'}
                Write-Element 'Shortcut' $shortcut
            }
        }
        $xml.WriteEndElement()
        if ($relative -eq 'oku_flow.exe') { Write-Element 'RemoveFolder' @{Id='RemoveApplicationPrograms';Directory='ApplicationPrograms';On='uninstall'} }
        $xml.WriteEndElement(); $xml.WriteEndElement()
    }
    Start-Element 'Feature' @{Id='Complete';Title='OkuFlow';Level='1'}
    foreach($id in $componentIds) { Write-Element 'ComponentRef' @{Id=$id} }
    $xml.WriteEndElement(); $xml.WriteEndElement(); $xml.WriteEndElement()
} finally { $xml.Dispose() }

New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$output = Join-Path ([IO.Path]::GetFullPath($OutputDirectory)) "OkuFlow-$Version-x64.msi"
if (Test-Path -LiteralPath $output) { throw 'Versioned installer already exists; choose a new output folder or version.' }

$cabThreads = [Math]::Max(2, [Math]::Min(16, [Environment]::ProcessorCount))
$wixArgs = @('build', $sourcePath, '-arch', 'x64', '-out', $output, '-intermediateFolder', (Join-Path $work 'intermediate'), '-cc', $privateCabCache, '-ct', [string]$cabThreads)
Invoke-VerifiedWix $wix -Arguments $wixArgs

# Validate MSI tables and path-bound extracted bytes BEFORE promoting built CABs to cache.
& (Join-Path $PSScriptRoot 'test_msi_package.ps1') -InstallerPath $output -BundlePath $snapshot.path

# Atomically promote verified newly built CABs into local .work/cab-cache.
foreach ($cab in $cabinets) {
    $info = $cabMetadata[$cab.Name]
    if ($info.cached) { continue }
    $builtCab = Join-Path $privateCabCache "#$($cab.Name)"
    if (-not (Test-Path -LiteralPath $builtCab -PathType Leaf)) {
        $builtCab = Join-Path $privateCabCache $cab.Name
    }
    if (Test-Path -LiteralPath $builtCab -PathType Leaf) {
        $cabSha = (Get-FileHash -LiteralPath $builtCab -Algorithm SHA256).Hash.ToLowerInvariant()
        $targetCab = Join-Path $localCabCache "$($info.contentKey).cab"
        $targetMeta = Join-Path $localCabCache "$($info.contentKey).json"
        $tmpCab = "$targetCab.$([Guid]::NewGuid().ToString('N')).tmp"
        $tmpMeta = "$targetMeta.$([Guid]::NewGuid().ToString('N')).tmp"
        Copy-Item -LiteralPath $builtCab -Destination $tmpCab
        [ordered]@{ schema = 1; cabinet = $cab.Name; contentKey = $info.contentKey; cabSha256 = $cabSha; wixVersion = $pins.wix.version } |
            ConvertTo-Json -Depth 4 -Compress | Set-Content -LiteralPath $tmpMeta -Encoding utf8NoBOM
        [IO.File]::Move($tmpCab, $targetCab, $true)
        [IO.File]::Move($tmpMeta, $targetMeta, $true)
    }
}

$signature = Set-InstallerSignature $output -AllowUnsignedPreview:$AllowUnsignedPreview
$receipt = [ordered]@{
    schema                = 1
    product               = 'OkuFlow'
    version               = $Version
    architecture          = 'x64'
    productCode           = $productCode
    upgradeCode           = $pins.upgradeCode
    sourceCommit          = $snapshot.manifest.sourceCommit
    installer             = (Split-Path $output -Leaf)
    sha256                = (Get-FileHash -LiteralPath $output).Hash.ToLowerInvariant()
    authenticode          = $signature
    unsignedPreview       = [bool]$AllowUnsignedPreview
    wixVersion            = $pins.wix.version
    wixPackageSha256      = $wix.Sha256
    wixExecutableSha256   = $wixExeSha256
    cabCount              = $cabinets.Count
    cabCacheHits          = $cabCacheHits
    cabCacheMisses        = $cabCacheMisses
    cabinets              = $cabMetadata
    buildDirectory        = $work
    validation            = 'MSI tables, multi-CAB layout and path-bound extracted payload; VM install/upgrade/uninstall pending'
}
$receipt | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath "$output.json" -Encoding utf8NoBOM
Write-Output "MSI ready: $output ($($cabinets.Count) CAB(s): $cabCacheHits cached, $cabCacheMisses built)"
