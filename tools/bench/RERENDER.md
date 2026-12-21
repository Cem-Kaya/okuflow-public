# Measuring the UCT overlay

Run this workflow independently of the [OCR benchmark](README.md).
It renders offscreen with Qt using the production overlay, view transform,
painted-word geometry and snapshot commands. It never opens a camera, captures
the desktop or launches the OkuFlow application. There is no release or CTest
dependency.

```powershell
# CPU only, with known words, boxes, foreground and background colors.
python -B tools/bench/rerender_accuracy.py

# Compare solid backgrounds with the optional letter cover on the same scenes.
python -B tools/bench/rerender_accuracy.py --suite shading --paired --rounds 2

# Measure production GPU recognition, admission and the resulting overlay.
python -B tools/bench/rerender_accuracy.py --mode medium --prepare-missing

# Repeat on all 128 scenes after building and warming the GPU executable.
python -B tools/bench/rerender_accuracy.py --mode medium --suite full --no-build

# Exercise the scorers independently.
python -B tools/bench/test_benchmarks.py
```

Use the Windows C++ and Qt toolchain, PowerShell 7, Python 3.11+ with Pillow
and the fonts listed in the [suite guide](README.md). The renderer registers
Segoe UI from the local Windows fonts directory, checks that the active face
has real glyphs and binds the font files to the report. The default `known`
mode builds `okuflow_rerender_accuracy` in `.work/build/msvc-cpu-bench`.
It supplies the source layout directly to the production renderer, measuring
letter masks from the synthetic input. This isolates layout, color and
painting from OCR mistakes. `--mode medium` uses the GPU build directory
and pinned models described in the OCR guide. Its native worker receives
only the generated image and identification data. All drawn words, contours,
omissions and local paper measurements come from real reads.

The default benchmark setting is `--background preserve` to exercise
**Preserve background shading**. The application setting defaults to off.
Use `--background solid` for the usual solid background. Paired rendering
changes only that setting between visits, even in Medium mode. To hold
settings fixed and alternate builds, use `--reference` with a trusted
`okuflow_rerender_accuracy.exe` saved under the work folder. Keep the same
mode for both builds. All of `--suite`, `--passes`, `--paired`, `--rounds`,
`--reference` and `--baseline` follow the [common protocol](README.md).

## Inspect a run

Find `report.md` and `results.json` in the printed
`.work/evidence/rerender-accuracy-<id>` directory. For each case, compare
the original source, unlettered paper and reference ink under `inputs` with
the native `.painted.png` and transparent `.layer.png` in each visit. The
transparent layer prevents untouched original text from counting as drawn ink.

| Measure | Interpretation |
| --- | --- |
| Drawn cells, omissions and local washes | Production paint decisions, matched to the expected words by position |
| Center and gap error | Mean absolute displacement in pixels for correct cells and adjacent correct pairs in the same row |
| Ink IoU | Intersection divided by union of the reference and rendered stroke masks |
| 1 px recall and precision | Stroke alignment allowing one pixel horizontally and vertically |
| Uncovered original ink | Share of the original letter mask with overlay alpha below 128 |
| Ink color error | Mean absolute channel difference on overlapping strokes with reference coverage at least 245 |
| Paper color error | Mean absolute channel difference outside a one-pixel margin around both masks |
| Changed paper pixels | Background pixels where any channel changed by more than eight levels |
| Snapshot timing | Vector snapshot creation and rasterization after initial Qt layout, in milliseconds |

The report breaks omissions down by the painter's decision, including
geometry or size, collisions and protected ink. These are replacements the
painter withheld. A word missing from OCR or dropped before painting has no
paint decision. Inspect the separate OCR and drawn scores for that case.

The reference mask uses coverage of at least 128. The rendered mask requires
overlay alpha of at least 128 and at least 80 levels of grayscale contrast
against the known bare paper. This threshold is specific to the generated
palette. Large hue changes at the same luminance, faint ink and photographic
backgrounds need separate evaluation. Inspect the saved images when comparing
fonts or colors. The controlled metric is not a guarantee of perceptual
quality. Timing excludes file encoding, scoring, OCR, first layout, desktop
composition and display refresh. Empty denominators are null.
