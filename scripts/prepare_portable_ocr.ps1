#Requires -Version 7.0
<#
.SYNOPSIS
    Prepare the shared ONNX Runtime/DirectML files, ncnn graphs and ncnn SDK from local copies.
.DESCRIPTION
    Offline and optional: each input is prepared only when its path is given.
    Archives must match scripts/uct/portable-ocr.json and every runtime file
    must match scripts/uct/distribution.json. Existing exact files are kept,
    a differing file is refused, and nothing else in the outputs is touched.
.EXAMPLE
    pwsh -NoProfile -File scripts/prepare_portable_ocr.ps1 -OnnxRuntimePackage <nupkg or zip> `
        -DirectMLPackage <nupkg or zip> -NcnnModels <folder with det/medium and rec/medium> -NcnnSdk <zip>
#>
[CmdletBinding()]
param(
    [string]$OnnxRuntimePackage,
    [string]$DirectMLPackage,
    [string]$NcnnModels,
    [string]$NcnnSdk,
    [string]$RuntimeRoot,
    [string]$SdkRoot
)
$ErrorActionPreference = 'Stop'
# stage_uct_payload.ps1 declares its own RuntimeRoot parameter, which dot-sourcing resets.
$requestedRuntimeRoot = $RuntimeRoot
. (Join-Path $PSScriptRoot 'windows-build\work_dir.ps1')
# Definitions only: path, hash and new-file rules shared with release staging.
. (Join-Path $PSScriptRoot 'stage_uct_payload.ps1')

function Open-PortableArchive([string]$Path, [string]$Sha256) {
    Assert-UctRegularPath $Path
    $stream = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
    try {
        if ([Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($stream)).ToLowerInvariant() -cne $Sha256) {
            throw "Portable OCR archive hash mismatch: $Path"
        }
        $stream.Position = 0
        # The archive owns the verified handle, so its bytes cannot change before extraction.
        return [IO.Compression.ZipArchive]::new($stream, [IO.Compression.ZipArchiveMode]::Read)
    } catch { $stream.Dispose(); throw }
}

function Get-PortableStreamHash([IO.Stream]$Stream) {
    try { return [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($Stream)).ToLowerInvariant() }
    finally { $Stream.Dispose() }
}

# Returns 'kept' for an exact existing file and 'written' for a new one.
function Save-PortableFile([string]$Root, [string]$Relative, [long]$Bytes, [string]$Sha256, [scriptblock]$Open) {
    $target = Join-UctContainedPath $Root $Relative
    if (Test-Path -LiteralPath $target) {
        Assert-UctRegularPath $target -File
        if ((Get-Item -LiteralPath $target).Length -ne $Bytes -or
            (Get-PortableStreamHash ([IO.File]::OpenRead($target))) -cne $Sha256) {
            throw "Existing portable OCR file differs; preserved: $target"
        }
        return 'kept'
    }
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($target))
    Assert-UctRegularPath $target
    # An interrupted run leaves only an unused .partial file, never a wrong target.
    $partial = "$target.$([Guid]::NewGuid().ToString('N')).partial"
    $source = & $Open
    try {
        $output = [IO.File]::Open($partial, [IO.FileMode]::CreateNew, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
        try {
            $source.CopyTo($output)
            $output.Flush($true)
            $output.Position = 0
            $hash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($output)).ToLowerInvariant()
            if ($output.Length -ne $Bytes -or $hash -cne $Sha256) { throw "Portable OCR source does not match its pin: $Relative" }
        } finally { $output.Dispose() }
        [IO.File]::Move($partial, $target)
    } catch {
        # Only this attempt's own unique file is removed.
        if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath $partial -Force }
        throw
    } finally { $source.Dispose() }
    return 'written'
}

function Get-PortableRuntimePin([hashtable]$Distribution, [string]$Relative) {
    $pins = @($Distribution.files | Where-Object { $_.root -ceq 'runtime' -and $_.source -ceq $Relative })
    if ($pins.Count -ne 1) { throw "Portable OCR file is not pinned for distribution: $Relative" }
    return $pins[0]
}

function Expand-PortablePackage([string]$Archive, [hashtable]$Source, [hashtable]$Distribution, [string]$Runtime) {
    $zip = Open-PortableArchive $Archive $Source.sha256
    try {
        foreach ($relative in @($Source.entries.Keys | Sort-Object -CaseSensitive)) {
            $pin = Get-PortableRuntimePin $Distribution $relative
            $entry = $zip.GetEntry($Source.entries[$relative])
            if (!$entry) { throw "Portable OCR archive entry missing: $($Source.entries[$relative])" }
            Save-PortableFile $Runtime $relative $pin.bytes $pin.sha256 { $entry.Open() }
        }
    } finally { $zip.Dispose() }
}

function Copy-PortableModels([string]$Models, [hashtable]$Distribution, [string]$Runtime) {
    foreach ($pin in @($Distribution.files | Where-Object { $_.root -ceq 'runtime' -and $_.source -clike 'vulkan/*' })) {
        $path = Join-UctContainedPath $Models $pin.source.Substring('vulkan/'.Length)
        Assert-UctRegularPath $path -File
        Save-PortableFile $Runtime $pin.source $pin.bytes $pin.sha256 {
            [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
        }
    }
}

function Expand-PortableSdk([string]$Archive, [hashtable]$Source, [string]$Destination) {
    $zip = Open-PortableArchive $Archive $Source.sha256
    try {
        $entries = @($zip.Entries | Where-Object { $_.Name -and $_.FullName.StartsWith($Source.prefix, [StringComparison]::Ordinal) })
        if (!$entries.Count) { throw "Portable OCR SDK archive has no $($Source.prefix) files." }
        foreach ($entry in $entries) {
            # The authenticated archive supplies each entry's identity.
            Save-PortableFile $Destination $entry.FullName $entry.Length (Get-PortableStreamHash $entry.Open()) { $entry.Open() }
        }
    } finally { $zip.Dispose() }
}

if ($MyInvocation.InvocationName -ne '.') {
    if (!($OnnxRuntimePackage -or $DirectMLPackage -or $NcnnModels -or $NcnnSdk)) {
        throw 'Give at least one of -OnnxRuntimePackage, -DirectMLPackage, -NcnnModels or -NcnnSdk.'
    }
    if (!$requestedRuntimeRoot) { $requestedRuntimeRoot = Get-OkuFlowLocalPath 'ocr-runtime' }
    if (!$SdkRoot) { $SdkRoot = Get-OkuFlowLocalPath 'ocr-deps' }
    # Relative input is convenient here; the shared rules then require a physical local path.
    $resolve = { param($path) Get-UctAbsolutePath ($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($path)) }
    $sources = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'uct/portable-ocr.json') -Raw | ConvertFrom-Json -AsHashtable
    $distribution = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'uct/distribution.json') -Raw | ConvertFrom-Json -AsHashtable
    $runtime = & $resolve $requestedRuntimeRoot
    $sdk = & $resolve $SdkRoot
    function Write-PortableResult([string]$Name, [object[]]$States, [string]$Path) {
        Write-Host "PASS ${Name}: $(@($States -ceq 'written').Count) written, $(@($States -ceq 'kept').Count) already exact. $Path"
    }
    if ($OnnxRuntimePackage) {
        Write-PortableResult 'ONNX Runtime' (Expand-PortablePackage (& $resolve $OnnxRuntimePackage) $sources.archives.onnxruntime $distribution $runtime) (Join-Path $runtime 'directml')
    }
    if ($DirectMLPackage) {
        Write-PortableResult 'DirectML' (Expand-PortablePackage (& $resolve $DirectMLPackage) $sources.archives.directml $distribution $runtime) (Join-Path $runtime 'directml')
    }
    if ($NcnnModels) {
        Write-PortableResult 'ncnn graphs' (Copy-PortableModels (& $resolve $NcnnModels) $distribution $runtime) (Join-Path $runtime 'vulkan')
    }
    if ($NcnnSdk) {
        Write-PortableResult 'ncnn SDK' (Expand-PortableSdk (& $resolve $NcnnSdk) $sources.ncnnSdk $sdk) (Join-Path $sdk $sources.ncnnSdk.prefix)
    }
}
