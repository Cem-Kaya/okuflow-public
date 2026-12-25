# Portable processing and recognition

OkuFlow chooses image processing and text recognition independently. A working
GPU effect does not establish that an OCR model runs on that adapter.

| Workload | Automatic order |
| --- | --- |
| Live camera and media enhancement | CUDA, DirectCompute, Vulkan, CPU |
| Ultra Clear Text | TensorRT, DirectML, Vulkan, ONNX Runtime CPU, Windows OCR |
| Optional Math | TensorRT with TF32 permitted (L and plus-L), DirectML, ONNX Runtime CPU |

DirectCompute runs the non-neural image operations on Windows. It shares an
HLSL implementation with the Vulkan compute path. Windows uses D3D11 compute
on hardware adapters, and the Vulkan SDK's glslc compiles the shader to SPIR-V
at build time. The Windows viewer still requires Direct3D 12. A Vulkan backend
alone does not provide a Linux or Arm build. The WinGet package description
therefore lists Direct3D 12 as the viewer requirement and describes CPU
fallback for both enhancement and recognition.

## Scope and differences

- The worker keeps the latest pending frame, a running job and one completed
  frame. Source changes invalidate pending results and temporal history. A
  failed dispatch retries the original owned pixels on a lower provider.
  A cooldown lets a previously failed GPU recover without probing every frame.
  The worker keeps its device across source changes and releases it after ten
  seconds without a new frame.
  After three device losses without one completed frame, DirectCompute stays
  off until OkuFlow restarts.
- Portable processing uses BGRA8. The CPU handles stabilization by translation,
  bump hold, screen correction and sampled image statistics. GPU passes include
  Gaussian blur, adaptive thresholding, local contrast, sharpening, reading
  colors and temporal blending. The CPU can run the same passes. Intermediate
  rounding and the sampled statistics can differ from CUDA.
- The portable spatial filters use NIS sharpening or RCAS at scene resolution.
  Viewport scaling stays in presentation. NVIDIA Maxine Super Resolution and
  CUDA interop remain NVIDIA-specific. Selective sharpening ignores Stroke
  weight on the portable path; CUDA applies it. Text hysteresis uses the
  previous adaptive result. Selected portable media frames have no temporal,
  stabilization or hold history across seeks.
- Ultra Clear Text processes neutral owned images. DirectML and CPU use one
  ONNX Runtime 1.24.4 library, one process environment and separate execution
  providers. DirectML 1.15.4 is a separate dependency. Hardware sessions refuse
  implicit CPU graph fallback. The CPU path needs no DirectML DLL.
- Vulkan OCR uses ncnn 20261020 and pinned conversions of the medium models.
  Other selected GPU tiers skip Vulkan. The independent CPU model selection is
  preserved. Math has no ncnn conversion. If DirectML cannot run both
  partitions, it can still run the encoder with a CPU decoder. A final
  attempt uses CPU for both graphs. The setup probe checks compatibility,
  not recognition accuracy.

## Build and diagnose

Follow [the deployment guide](uct_distribution.md) to prepare the runtime,
model and SDK inputs. Run `scripts/prepare_uct_runtime.ps1` for the base SDK and
models. Use `scripts/prepare_portable_ocr.ps1` with the verified DirectML
package, ncnn SDK and converted graphs. Configure again after preparation.
Shipping builds require `OKUFLOW_REQUIRE_PORTABLE_GPU=ON` and the Vulkan SDK
with glslc. The official x64 ncnn libraries use the dynamic release MSVC
runtime. Debug builds omit ncnn. The native preflight launcher stays static.

Set `OKUFLOW_BACKEND` before launching to start at `directml` (DirectCompute
for effects), `vulkan` or `cpu`. Lower fallbacks remain available. Unset the
variable for automatic selection. The override is process-local and does not
change saved settings. Existing GPU sessions are never switched by editing
the environment after launch.

The scoped CTest cases are `portable_geometry`, `portable_compute`,
`portable_directcompute`, `portable_vulkan` and `uct_paddle_processing`.
The two hardware shader cases report a skip if no matching device is present.
For model acceptance use the built `uct_paddle_tests` executable with Qt on
PATH, `QT_QPA_PLATFORM=offscreen` and an absolute `OKUFLOW_UCT_ROOT`.

- Set `OKUFLOW_TEST_PORTABLE_OCR=1` and run `optionalPortableOcr` to request
  real recognition on each provider. Each row must initialize that provider.
- For `optionalPortableFailover`, start at `directml` and use an isolated
  copy without DirectML.dll. Set `OKUFLOW_TEST_FALLBACK` to
  `PaddleOCR / Vulkan`, or `PaddleOCR / ONNX CPU` if ncnn graphs are absent.
  The check covers both the automatic worker and the setup transaction.
- Point `OKUFLOW_TEST_PORTABLE_MATH` at a directory of verified formula packs
  named after their models. Run `optionalPortableMath` in separate processes
  starting at `directml` and `cpu`. Inspect the reported placement for each
  graph pair. This verifies bounded execution and setup only.

Clear diagnostic overrides before running the shipping matrix. Keep measured
hardware coverage separate from the list of supported APIs.
