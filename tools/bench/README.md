# Measuring Ultra Clear Text

Run these two benchmarks on demand from the repository root. They follow
the same separation as OkuRead. Each command builds its own executable and
measures a different stage of the production pipeline.

| Question | Command |
| --- | --- |
| What did the model recognize, and what text reached Read? | `python -B tools/bench/ocr_accuracy.py` |
| Did the overlay put the right letters in the right places? | `python -B tools/bench/rerender_accuracy.py` |
| What did the overlay draw from actual GPU reads? | `python -B tools/bench/rerender_accuracy.py --mode medium` |

The [rendering guide](RERENDER.md) covers the renderer-only CPU mode, ink
overlap, position, colors, spacing and background preservation. You can run
it without any OCR models or NVIDIA software.

These are local measurements. No CTest registration, installer step, CI job,
release threshold or automatic benchmark run is involved. The dedicated CMake
option `OKUFLOW_BUILD_BENCHMARKS` defaults to `OFF`. Even with it enabled,
the directory and executables are excluded from the default build. Keep
generated images, plans, logs and results under the ignored work area.

## First GPU measurement

Use the Windows [development toolchain](../../docs/developer_guide.md),
PowerShell 7, Python 3.11 or newer with Pillow and the regular Windows fonts.
The GPU mode uses the native CUDA build, Qt, TensorRT from `TENSORRT_ROOT`,
and a GPU supported by the production Medium BF16 path. Use a local approved
model root with `det/medium/inference.onnx`, `rec/medium/inference.onnx`
and `rec/medium/inference.yml`. Model lookup checks `--model-root`,
`OKUFLOW_UCT_ROOT`, then the optional private `.work/bench/models` folder
and finally the project work area's `models` folder, including read-only
inheritance for linked worktrees. Explicit roots must be complete. The tools
do not download models.

```powershell
# Permit local setup in the separate benchmark cache on the first use.
python -B tools/bench/ocr_accuracy.py --prepare-missing

# Point to a different folder of pinned models when necessary.
python -B tools/bench/ocr_accuracy.py --model-root 'D:\models' --prepare-missing

# Use existing plans and test the full 96-screen numeric challenge.
python -B tools/bench/ocr_accuracy.py --suite stress --passes 3

# Run the scorer and protocol checks without a compiler, models or GPU.
python -B tools/bench/test_benchmarks.py
```

The first call uses `tools/bench/build.ps1` to resolve the toolchain and build
only `okuflow_ocr_accuracy` and its dependencies. The GPU build directory
is `.work/build/msvc-cuda-dev-bench`. Use `--no-build` only with an executable
you have already rebuilt. `OKUFLOW_WORK_DIR` redirects the work area.

`--prepare-missing` permits a separate, untimed process to initialize the
local production plans. GPU measurements use an inference-only SDK copy and
a private `LOCALAPPDATA` under `.work/bench`. They check loaded plan keys,
payload hashes, GPU identity, the resident source fingerprint and an unchanged
cache inventory. Missing plans, a backend fallback or incomplete output fail
the measurement. Empty OCR on a valid input is a scoreable result, including
an empty read on a text-free control. A reading-only result is also scoreable:
the text was read, but no word qualified for replacement, as with tightly
curved text. Exit code zero means measurement finished,
regardless of the accuracy score.

## Choose a suite

| `--suite` | Screens | What it exercises |
| --- | ---: | --- |
| `quick` (default) | 8 | Prose, tables, shaded labels, blank and ruled controls |
| `desktop` | 20 | Six body fonts, twelve surfaces and both controls |
| `reading` | 12 | Notices up to 4K, 11–14 px type, URLs, paths, prices, times and score tables |
| `stress` | 96 | 18,240 cells with signs, punctuation, lookalikes, weak ink, repeated neighbors and letters |
| `shading` | 12 | Light and dark paper, gradients in both axes, steps, noise and texture |
| `full` | 128 | Desktop, reading and stress together, with 20,135 labeled words |

The screens come from `fixtures.py`. They are synthetic, with one recorded
source box and label per word. The generator uses Windows Arial, Calibri,
Segoe UI, Tahoma, Verdana, Trebuchet MS, Georgia, Times New Roman, Consolas
and Courier New faces, including some bold or light variants. Font and
Pillow differences can change pixels. Each run binds its generated PNGs,
ground truth and model inputs by digest.

## Give OkuRead the same screens

Use `export_okuread.py` with a completed run. It verifies the truth and PNG
hashes, then copies those exact PNGs with row-by-row reference text into
a new local evidence folder. The printed folder contains `index.json`
and numbered manifests of at most 16 screens and 128 MiB of decoded
pixels each. The stress suite produces six batches.

```powershell
# In OkuFlow, replace <id> and use the actual OkuRead work folder.
$source = '.work/evidence/ocr-accuracy-<id>/results.json'
$readWork = (Resolve-Path '<OkuRead checkout>/.work').Path
$folder = python -B tools/bench/export_okuread.py $source --work-dir $readWork
if ($LASTEXITCODE) { throw 'Export failed' }

# Run separately from the root of OkuRead, with its models already prepared.
Push-Location <OkuRead checkout>
try {
    foreach ($batch in (Get-Content -Raw "$folder/index.json" | ConvertFrom-Json).batches) {
        python -B tools/bench/ocr_accuracy.py --manifest (Join-Path $folder $batch.manifest) --mode both --precision fp16 --timing-runs 3
        if ($LASTEXITCODE) { throw "OkuRead failed on $($batch.manifest)" }
    }
} finally { Pop-Location }
```

OkuRead numbers each manifest from `local_001`. Match by the order in
`index.json`. Use `--mode medium` if the optional models are absent.
The export never starts a worker or reads an application profile.
A normal OkuRead run measures document text and analysis time. It does
not export the word boxes required for OkuFlow's spatial score. Do not
treat a matching word count as a matching cell count on a table. Report
model tiers, precision and the scope of each timer alongside comparisons.

## Measure a change

```powershell
# Compare normal Medium execution with isolated rows and ordinary enqueues.
python -B tools/bench/ocr_accuracy.py --paired --rounds 4 --passes 6

# Compare to a saved result from the same suite and mode.
python -B tools/bench/ocr_accuracy.py --baseline '.work/evidence/ocr-accuracy-<id>/results.json'
```

Replace `<id>` with the earlier run ID. Paired execution keeps the same
executable, sources, GPU, BF16 plans and batch capacity of eight. Its reference
turns off CUDA graph replay, row sharing and extra dense labels. Other work
such as detector kernels, ink fitting, CTC decoding and line merging is common
to both arms.

Use `--baseline` for a saved result with the same target, mode, generated
truth, rendering options, Pillow version and applicable model, plan, runtime
and font identities. The scorer skips timing differences if the pass count or
visit schedule changed. A JSON file is always data and cannot supply a program.

### Alternate two builds

Save a trusted copy of the standalone worker before making a change. Keep
its original file name under the configured work folder. The default layout
for the Medium OCR executable is shown below.

```powershell
python -B tools/bench/ocr_accuracy.py --suite quick
$folder = New-Item -ItemType Directory -Path (Join-Path .work/evidence ([guid]::NewGuid().ToString('N')))
$reference = Join-Path $folder.FullName 'okuflow_ocr_accuracy.exe'
Copy-Item -LiteralPath .work/build/msvc-cuda-dev-bench/tools/bench/okuflow_ocr_accuracy.exe -Destination $reference

# After editing the candidate, rebuild it and compare both executables.
python -B tools/bench/ocr_accuracy.py --reference $reference --suite reading --rounds 4 --passes 6
```

Use `--reference` only with a local executable you built and trust. It runs
code. Both programs must support the same request protocol. Both receive
identical inputs and settings. GPU measurements require the same two warm
plans. Prepare missing plans separately before comparing. The runner records
both executable hashes and rejects changes during the run. Passing the current
executable itself is a useful same-build noise check. Workers run serially
so that they do not compete for GPU memory.

For both `--reference` and `--paired`, each round uses fresh processes and one untimed warm-up per screen.
The first four rounds run reference/current, current/reference,
current/reference, reference/current. Choose 2, 4, 6, 8 or 10 rounds.
`--passes` selects 1–30 timed reads per screen and visit, with three by default.
Use a quiet GPU and keep the device, drivers, power policy and run settings
fixed for timing comparisons.

`schedulerWorkerMs` is reported as `workerMs`. It covers the production
`SubmitDevice` worker with immutable media, including model execution,
fingerprinting, reference fitting and line preparation. It excludes engine
setup, upload, the analysis copy, admission, painting and presentation. It
cannot establish camera FPS, user-visible latency or first-use time.

## Read the evidence

Open the printed `.work/evidence/ocr-accuracy-<id>/report.md` and
`results.json`. Each run also retains a plan, original inputs, truth,
per-visit native outputs and worker logs. A failed attempt keeps its own
directory. A scoring run never overwrites earlier evidence.

- **Exact cells** count case-sensitive NFC matches in the closest reference
  cell within 1.5 font sizes. Assignment uses geometry alone. The closest
  observation wins a collision and the others are extras. Decimal points,
  signs and leading zeros matter.
- **Reading text** comes from immutable overlay admission and production
  reading order. Character and word error rates use edit distance after
  folding whitespace. They include insertions, deletions and substitutions.
  A table read in another order can have a high reading error rate despite
  many correctly recognized cells. Inspect both measurements.
- **Blank controls** report spurious candidate and reading words. Empty
  denominators are null.
- **Reading-only screens** are counted separately. Each native case records
  its overlay `admission` as `accepted`, `readingOnly` or `empty`.
- **Matched changes** list the indices gained and lost on each screen,
  including losses hidden by a positive total.
- **Graph replay** reports whether the worker passed the replay check at
  setup, declined it or left it inactive. A verified worker can still use
  ordinary calls for short groups. Use the resident diagnostic when you need
  actual replay counts or packed-row counts.
- **Timing** reports per-screen medians and nearest-rank p95, the sum of
  screen medians and the pooled distribution. Accuracy uses the first
  timed read of the first visit. Repeated fingerprints and differing
  visits identify instability. Every visit preserves its raw output.
