# Ultra Clear Text speed and accuracy

OkuFlow keeps the user's model tiers and the usual recognition worker. On
supported GPUs the Medium pair can share a recognition row between several
short labels. Every accepted region keeps its own word geometry. The CPU
path also benefits from faster host merging. The optional
[background shading control](ultra_clear_text.md#preserve-background-shading)
applies only to supported still inputs.

Run the [OCR workflow](../tools/bench/README.md) to measure recognition and
the [rendering workflow](../tools/bench/RERENDER.md) to measure what appears
on screen. These are opt-in development tools. Standard builds, CTest,
installers and release validation omit them. The ordinary UCT contract tests
use small deterministic inputs.

## Architecture

**Preparation.** The production factory resolves and verifies the selected
model pair. The accelerated path requires both native Medium BF16 roles,
the fixed 1,024-pixel canvas, capacity eight and 128 recognizer time steps.
It uses the existing model cache and stream. Alternate tier, precision
and width policies retain their own preparation and fallback contracts.

**Detection.** The GPU joins adjacent foreground runs, reduces integer
moments and scores components in a deterministic order. Curved text and
window seams keep their existing geometry. The larger detection allowance
is provisional. It does not imply permission to publish extra words.

**Recognition.** A crop describes a source word or window. A row is one
network input. A group of up to eight rows is one network call. Ordinary
rows retain the existing rectification and CTC token spans. Their argmax
pass skips the suffix outside the useful crop. The full-extent test oracle
also checks that padding cannot affect ordinary output.

Shared rows apply only to regular numeric regions. The policy is kept in
`uct_recognition_plan.hpp` and the CPU/CUDA layout contract is in
`uct_row_layout.hpp`.

1. Consider 32–128 upright windows with widths 24–128 and a coefficient of
   variation at most one sixth. Reject seams and ribbon windows. The first
   eight independent reads must agree on a length of two to four digits.
   Per-token confidence must reach 0.97 and the mean must reach 0.994.
2. Compare projected ink runs to the expected length before sharing rows.
   More than 5% disagreement keeps the work independent. Tiled regions
   also exclude too many marginal fits. A scene with mixed lengths loses
   eligibility to share rows on later tiles.
3. Place short crops in source order at multiples of eight pixels. Separate
   them by at least 64 blank pixels and limit useful row width to 640.
   Decode each span independently. Never include a separator in a word.
4. If a separator carries a token, a count is invalid, a read is blank or
   the length, ink or confidence test fails, read the affected span of the
   original group independently. A mixed region can require all remaining
   crops to be repeated. A retry replaces the speculative result even
   when the independent read is empty. Merge only after the decision, in
   original detector order. No crop retries twice.

**Crowded tables.** OkuRead splits an overflowing detector region into
overlapping subregions. The usual OkuFlow tile already has the remaining
components in GPU memory. It retains up to 64 more short, straight
detections when at least 120 of the first 128 are eligible and the
coefficient of variation of their widths is at most one sixth. A short
crop here spans up to 160 normalized pixels. An ordinary long-line window
sequence always takes priority. On a tiled page the two-region budget
is reserved for detail tiles. A single region may also recover its tail.

This decision is independent of numeric row sharing. Letters, prices and
mixed labels keep their own 1,024-pixel recognition rows in the extension.
Extra results are held until all ordinary tiles have merged. They can fill
gaps without competing against already recognized words. Explicit
visible-detail requests and frozen-crop diagnostics bypass both
optimizations. The worker reads no pixels back to make these decisions.

A gap by itself cannot isolate the model's context. In an early unrestricted
experiment, `14.54` became `1454` and `19:32` became `1932` at high
confidence. The current gates are deliberately narrow. Re-run the stress
and typography comparisons after changing the recognizer, packing policy
or geometry. A strict capacity comparison still uses independent inputs
as described in [GPU batching](uct_gpu_batching.md).

**Graph replay.** Full-size stable submissions can reuse a CUDA graph.
Preparation compares varying synthetic inputs under ordinary enqueue and
replay. An input or output address change or reshape discards the graph.
Short tails keep their true row count. Insufficient free memory or an
oversized graph declines capture. A capture or replay failure disables
further attempts in the process so retiring a worker cannot create a
recapture loop. GPU failure handling still owns the stream and buffers.

**Fitting and display.** The ink pass links occupied 2 by 2 tiles using
eight-neighbor connectivity. This avoids a propagation limit for winding
strokes. CPU and CUDA share the same background sampler. It stores a
bounded one-bit mask and two rows of local colors. Rejection retains the
normal solid plate, including on live cameras. Cover evidence stays tied
to the measured fit. The renderer rechecks contrast in the selected display
palette, including intermediate indices of custom lookup tables. It checks
neighbors in the existing overlap pass.

**Host merge.** Each job keeps a bounded accumulator of exact overlap
metrics. Bounds exclude rows that cannot match. Any uncertain case follows
the existing matching rules. See [merge measurements](uct_merge_optimization.md).

## Controls and reproducibility

The app needs no new speed setting. For a diagnostic process, each optional
variable takes `0` or `1`. The normal eligible configuration enables all
three. Dense coverage and row sharing can be tested independently.
An invalid set of overrides selects independent execution without replay in
the application. The resident diagnostic rejects inconsistent selections.

| Variable | Purpose |
| --- | --- |
| `OKUFLOW_UCT_TRT_GRAPH` | Replay compatible full-size recognition calls |
| `OKUFLOW_UCT_TRT_PACK` | Consider numeric row sharing |
| `OKUFLOW_UCT_TRT_DENSE` | Read bounded short-label overflow on crowded tables |

Use the [resident diagnostic](uct_resident_baseline.md#production-medium-measurements)
for per-stage CUDA timing and row accounting. Count actual submitted rows
and retries when computing padding. Detection descriptors, raw recognition
order, admitted reading text and painted pixels measure different things.
Keep their results separate.

## Development comparisons

All figures here describe synthetic fixtures on one RTX 4090 with TensorRT
11.4 and native BF16 Medium plans. Warm worker times exclude model setup,
source upload and display. They do not establish camera frame rate, first
presentation time or performance on another GPU.

- A same-plan trial capped actual calls at one, four and eight rows across
  eight screens. Three alternating visits with five timed passes per screen
  gave sums of screen medians of 2,469, 1,094 and 948 ms respectively.
  On a 240-number table the corresponding medians were 668, 280 and 236 ms.
  Recognized text stayed the same. Capacity eight remains the default.
- A smaller recognizer gave 3,254 exact matches on a 4,118-item sample,
  against 3,410 for Medium. A trial narrow engine changed overlap winners
  outside the accepted geometry tolerance. Neither experiment changed
  production defaults or added a second required plan.
- An isolated graph-replay comparison used 16 screens, four balanced paired
  visits and six warm samples per visit. The sum of per-screen medians fell
  from 2,513 to 2,290 ms, with identical output on all 16 screens. This
  comparison isolates replay in the development build.
- A 305-screen regression sweep compared the original worker at `bc2745c`
  with the current worker. On the 276 table screens, exact matches rose
  from 48,049 to 51,304 of 52,014 located cells: from 16,877 to 17,952 on
  the 96 stress screens and from 31,172 to 33,352 on 180 validation grids.
  No previously correct cell became wrong or missing, no matched cell
  changed its text and the number of unmatched extra words did not change.
  Twenty cells that the original worker left unread are now read
  incorrectly. Most are lookalikes such as `O0` read as `o0`, `L0` read as
  `Lo`, a minus sign read as a hyphen or a 13-pixel Georgia old-style `0`
  read as `º`. Cells correct in both runs moved at most 3.85 pixels and
  changed confidence by at most 0.138. Of the 29 other screens, 28 kept
  identical recognition records. The last, a calendar, recovered five
  missing day numbers in its bottom row. A 306th screen with tightly curved
  text is reading-only. It was excluded because the original benchmark
  driver could not record that outcome. The 96 stress screens are
  reproducible with `--suite stress`. The other screens come from
  additional local OkuRead and calibration fixtures. The standalone suite
  has its own fixed inventory.
- On the stress screens, a single pass summed per-screen medians of
  18,558 ms before and 18,655 ms after while reading 1,080 more crops. The
  crowded-table extension spends that time on coverage. A single pass is
  not a balanced timing comparison.
- An alternative retry policy was measured and not adopted. It accepted
  regions where seven of the first eight reads agreed, retried each
  uncertain crop individually in gathered batches and also retried
  marginal ink fits. In the resident diagnostic it packed 14,152 crops
  instead of 4,259 and reduced the 210-screen total from 33.6 to 29.3 s.
  It also added two spurious words on one screen. On another screen, five
  cells moved by up to 12 pixels when a different overlapping detection
  won the merge.
