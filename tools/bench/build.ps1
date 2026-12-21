#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('ocr','rerender')][string]$Target,
    [Parameter(Mandatory)][ValidateSet('known','medium')][string]$Mode,
    [switch]$NoBuild
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
. (Join-Path $repo 'scripts/windows-build/work_dir.ps1')
. (Join-Path $repo 'scripts/windows-build/resolve_vs.ps1')
if ($Target -eq 'ocr' -and $Mode -eq 'known') { throw 'Known boxes apply to rendering only.' }
$layout = Get-OkuFlowWorkLayout -RepoPath $repo
$qt = Resolve-OkuFlowQtPrefix
if (!$qt) { throw "Qt development installation unavailable." }
$preset = if ($Mode -eq 'known') { 'msvc-cpu' } else { 'msvc-cuda-dev' }
$build = Join-Path $layout.BuildRoot "$preset-bench"
$name = "okuflow_${Target}_accuracy"
$exe = Join-Path $build "tools/bench/$name.exe"

if (!$NoBuild) {
    $vs = Initialize-OkuFlowVsDevShell -Range '[17.0,)'
    Push-Location -LiteralPath $repo
    try {
        $config = @('--preset', $preset, '-B', $build, '-DOKUFLOW_ENABLE_TESTS=OFF',
            '-DOKUFLOW_BUILD_BENCHMARKS=ON', "-DCMAKE_PREFIX_PATH=$qt")
        if ($Mode -eq 'medium') { $config += '-DOKUFLOW_UCT_REQUIRE_TENSORRT=ON' }
        & cmake @config
        if ($LASTEXITCODE) { throw 'Benchmark configuration failed.' }
        & cmake --build $build --target $name
        if ($LASTEXITCODE) { throw 'Benchmark build failed.' }
    } finally {
        Pop-Location
    }
}
if (!(Test-Path -LiteralPath $exe -PathType Leaf)) { throw "Missing benchmark executable $exe" }
$paths = [ordered]@{exe=$exe; work=$layout.WorkDir; qt=$qt; models=$layout.SharedModelsDir}
'BENCH_PATHS ' + ($paths | ConvertTo-Json -Compress)
