#requires -Version 7.0
[CmdletBinding()]
param([Parameter(Mandatory)][string]$InstallerPath,[Parameter(Mandatory)][string]$BundlePath)
. (Join-Path $PSScriptRoot 'windows-installer\common.ps1')
. (Join-Path $PSScriptRoot 'windows-installer\wix_tool.ps1')

$fullInstaller = (Resolve-Path -LiteralPath $InstallerPath).Path
$fullBundle = (Resolve-Path -LiteralPath $BundlePath).Path

$installer = New-Object -ComObject WindowsInstaller.Installer
$database = $installer.OpenDatabase($fullInstaller, 0)
$properties = @{}
foreach($row in (Read-InstallerTable $database 'SELECT `Property`, `Value` FROM `Property`')) { $properties[$row[0]]=$row[1] }
if ($properties['ProductName'] -ne 'OkuFlow' -or $properties['ALLUSERS'] -ne '1' -or $properties['MSIRESTARTMANAGERCONTROL'] -ne 'DisableShutdown') {
    throw 'Incorrect product, scope or application-shutdown policy.'
}
$shortcuts = @(Read-InstallerTable $database 'SELECT `Name`, `Directory_`, `Icon_`, `WkDir` FROM `Shortcut`')
if ($shortcuts.Count -ne 2 -or (@($shortcuts | Where-Object {$_[1] -in @('DesktopFolder','ApplicationPrograms') -and $_[2] -eq 'OkuFlowIcon.exe' -and $_[3] -eq 'INSTALLFOLDER'})).Count -ne 2) {
    throw 'Desktop/Start menu shortcuts are incomplete.'
}
$tables = @(Read-InstallerTable $database 'SELECT `Name` FROM `_Tables`' | ForEach-Object {$_[0]})
if ('CustomAction' -in $tables) { throw 'Installer must not contain custom actions or third-party action binaries.' }
$sequence = @{}
foreach($row in (Read-InstallerTable $database 'SELECT `Action`, `Sequence` FROM `InstallExecuteSequence`')) {$sequence[$row[0]]=[int]$row[1]}
if ($sequence['RemoveExistingProducts'] -le $sequence['InstallInitialize'] -or $sequence['RemoveExistingProducts'] -ge $sequence['InstallFinalize']) {
    throw 'Major upgrade must remain inside the rollback transaction.'
}

# Reconstruct exact relative install paths via File -> Component -> Directory join.
$dirParent = @{}
$dirName = @{}
foreach ($row in (Read-InstallerTable $database 'SELECT `Directory`, `Directory_Parent`, `DefaultDir` FROM `Directory`')) {
    $dirId = $row[0]
    $dirParent[$dirId] = $row[1]
    $rawDef = ($row[2] -split ':')[0]
    $longName = if ($rawDef.Contains('|')) { ($rawDef -split '\|')[-1] } else { $rawDef }
    $dirName[$dirId] = $longName
}
function Resolve-InstallRelativeDir([string]$DirId) {
    $parts = [Collections.Generic.List[string]]::new()
    $cur = $DirId
    $guard = 0
    while ($cur -and $cur -ne 'INSTALLFOLDER') {
        if (++$guard -gt 64) { throw "Cycle in MSI Directory table at $DirId" }
        $seg = $dirName[$cur]
        if ($seg -and $seg -ne '.') { $parts.Add($seg) }
        $cur = $dirParent[$cur]
    }
    if ($cur -ne 'INSTALLFOLDER') { throw "Component directory $DirId does not resolve under INSTALLFOLDER." }
    $parts.Reverse()
    return ($parts -join '/')
}

$compDir = @{}
foreach ($row in (Read-InstallerTable $database 'SELECT `Component`, `Directory_` FROM `Component`')) {
    $compDir[$row[0]] = $row[1]
}

$mediaRows = @(Read-InstallerTable $database 'SELECT `DiskId`, `LastSequence`, `Cabinet` FROM `Media`' |
    ForEach-Object { [pscustomobject]@{ DiskId = [int]$_[0]; LastSequence = [int]$_[1]; Cabinet = $_[2] } } |
    Sort-Object DiskId)
if (-not $mediaRows.Count) { throw 'MSI contains no Media rows.' }
$maxMediaSeq = ($mediaRows | Select-Object -Last 1).LastSequence

$files = @(Read-InstallerTable $database 'SELECT `File`, `FileName`, `Component_`, `FileSize`, `Sequence` FROM `File`')
$snapshotFiles = @(Get-ChildItem -LiteralPath $fullBundle -File -Recurse)
if ($files.Count -ne $snapshotFiles.Count) { throw "MSI file count ($($files.Count)) differs from bundle ($($snapshotFiles.Count))." }

$expectedByPath = @{}
foreach ($sf in $snapshotFiles) {
    $rel = [IO.Path]::GetRelativePath($fullBundle, $sf.FullName).Replace('\', '/')
    $expectedByPath[$rel] = [pscustomobject]@{
        Length = $sf.Length
        Sha256 = (Get-FileHash -LiteralPath $sf.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    }
}

$fileIdToRelPath = @{}
$seenPaths = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($row in $files) {
    $fileId = $row[0]
    $rawFileName = $row[1]
    $longFileName = if ($rawFileName.Contains('|')) { ($rawFileName -split '\|')[-1] } else { $rawFileName }
    $compId = $row[2]
    $fileSize = [long]$row[3]
    $seq = [int]$row[4]
    if ($seq -lt 1 -or $seq -gt $maxMediaSeq) { throw "File $fileId sequence $seq falls outside Media range 1..$maxMediaSeq." }
    $relDir = Resolve-InstallRelativeDir $compDir[$compId]
    $relPath = if ($relDir) { "$relDir/$longFileName" } else { $longFileName }
    if (-not $seenPaths.Add($relPath)) { throw "Duplicate MSI install path: $relPath" }
    if (-not $expectedByPath.ContainsKey($relPath)) { throw "Unexpected MSI install path: $relPath" }
    if ($expectedByPath[$relPath].Length -ne $fileSize) { throw "MSI FileSize mismatch for $relPath ($fileSize vs $($expectedByPath[$relPath].Length))." }
    $fileIdToRelPath[$fileId] = $relPath
}

# WiX extraction reads the cabinets without installation, registry writes or UAC.
$pins = Get-Content (Join-Path $PSScriptRoot 'windows-installer\tools.json') -Raw | ConvertFrom-Json
. (Join-Path $PSScriptRoot 'windows-build\work_dir.ps1')
$wix = Get-VerifiedWixTool $pins.wix (Get-OkuFlowLocalPath "installer-tools\wix-$($pins.wix.version)")
$extract = Get-OkuFlowLocalPath "installer-validation\$([Guid]::NewGuid().ToString('N'))"
$decompiledWxs = "$extract.wxs"
Invoke-VerifiedWix $wix -Arguments @('msi', 'decompile', $fullInstaller, '-x', $extract, '-o', $decompiledWxs)

# Parse decompiled WXS to bind each File/@Id directly to its extracted Source file,
# proving path-specific byte identity (swapping two payloads between paths MUST fail).
[xml]$wxsDoc = Get-Content -LiteralPath $decompiledWxs -Raw
$ns = [Xml.XmlNamespaceManager]::new($wxsDoc.NameTable)
$ns.AddNamespace('w', $wxsDoc.DocumentElement.NamespaceURI)
$fileNodes = $wxsDoc.SelectNodes('//w:File', $ns)
if ($fileNodes.Count -ne $files.Count) { throw "Decompiled WXS File count ($($fileNodes.Count)) differs from File table ($($files.Count))." }

$verifiedCount = 0
foreach ($node in $fileNodes) {
    $fileId = $node.GetAttribute('Id')
    $srcAttr = $node.GetAttribute('Source')
    if (-not $fileIdToRelPath.ContainsKey($fileId)) { throw "Decompiled File/@Id '$fileId' missing from File table." }
    $relPath = $fileIdToRelPath[$fileId]
    $extractedFile = $srcAttr -replace '^SourceDir\\', ''
    $extractedPath = if ([IO.Path]::IsPathRooted($extractedFile)) { $extractedFile } else { Join-Path $extract $extractedFile }
    if (-not (Test-Path -LiteralPath $extractedPath -PathType Leaf)) {
        # WiX decompile may place extracted payload directly under $extract\<relativeSource>
        $fallback = Join-Path $extract ($srcAttr -replace '^[^\\]+\\', '')
        if (Test-Path -LiteralPath $fallback -PathType Leaf) { $extractedPath = $fallback }
        else { throw "Extracted payload file missing for $relPath ($fileId): $extractedPath" }
    }
    $actualHash = (Get-FileHash -LiteralPath $extractedPath -Algorithm SHA256).Hash.ToLowerInvariant()
    $expectedHash = $expectedByPath[$relPath].Sha256
    if ($actualHash -cne $expectedHash) {
        throw "Path-bound payload hash mismatch for '$relPath' ($fileId): expected $expectedHash, got $actualHash"
    }
    $verifiedCount++
}
if ($verifiedCount -ne $snapshotFiles.Count) { throw "Verified file count ($verifiedCount) differs from snapshot ($($snapshotFiles.Count))." }

Write-Output "PASS: machine scope, two branded shortcuts, rollback upgrade, no custom actions, $($mediaRows.Count) Media cabinet(s), and $verifiedCount path-bound byte-identical payload files. Installation is not exercised."
