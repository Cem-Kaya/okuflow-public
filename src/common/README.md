# common module

This module contains shared processing and output helpers that are reused across the app.

The private public-BF16 preparation path and atomic local attestation cache are
authored but UNBUILT/UNRUN. Production approval remains empty; explicit candidate
validation retains model/inputs/staging/output in the existing State through
completion or quarantine. See [contract and held gates](../../docs/uct_public_bf16.md).

`ComputeFitZoom` and `EffectiveFillZoom` share aspect-aware whole-picture Fill
geometry with input and readouts. Restricted Codex profiles replace the child
MCP table with an empty map so invalid unrelated transports cannot abort startup.
The UCT model's exact immutable-to-advancing handoff retains proven references
without manufacturing another acquisition. See
[zoom and Resume ownership](../../docs/viewport_zoom_and_resume.md).

`ComputeZoomAnchorCenter` shares the real cropped view geometry with native
wheel/keyboard zoom. Its desktop-free fixture verifies anchor position across
landscape/portrait/aspect changes and clamped old centers, rejecting malformed
points. `AsyncCleanup` owns detached driver-resource closures and retains
failed cleanup resources; camera callers must acknowledge release only after
its completed status. These development changes still require hardware gates.

Current contents:
- bounded TensorRT recognition-group look-ahead using two pinned metadata
  slots and per-group events on the existing worker stream; equal-shape
  groups overlap host merging, while cancellation drains issued work before
  releasing input. See [measurement and scope](../../docs/uct_recognition_lookahead.md).
- Zero-admission pressure segments are discarded without fake timeline credit;
  later real segments can recover. Nonempty finalization/seal/publication errors
  still latch, with explicit permanent-failure metadata distinct from native busy.
- bounded heap-backed H.264 live recap segments and a five-minute time/byte
  ring independent of Record, reusing the native player through OpenMemory;
  no recap audio or media files. See [ownership and limits](../../docs/live_ram_recap.md).
  Initial camera sequence zero is valid; later duplicate/backward/wrapped IDs
  remain invalid. Native finalization/seal/publication failures retain a reason
  and latch input until source reset.
- opt-in supplemental UCT region execution on the existing recognition worker,
  with full-deadline priority, current owned inputs and per-observation pending
  evidence; shadow-only observation remains separate. See
  [execution contract](../../docs/uct_active_regional_ocr.md).
- optional saved-file FFmpeg/dav1d decoding behind an explicit private SDK and
  runtime opt-in, feeding the existing selected-video worker/leases/PCM path;
  native/archive fallback remains default. See
  [development limits](../../docs/video_ffmpeg_playback.md).
- shared annotation rendering preserves caller clip regions, including the
  live Assistant exclusion, while restricting ink to the scene destination
- on-demand Read transcribes through the vision provider, using Luna 6/low as
  the Codex default; Explain retains its scene prompt. Both share bounded
  image preparation, busy/cancel handling, notes, and manual Read Aloud.
  Read uses a temporary Codex thread or separate ACP child. Explain reuses
  the current provider session until reset, configuration or tool scope changes.
- asynchronous assistive analysis in `assistive_runtime.cpp`, including shared
  response instructions for Codex and ACP requests plus
  incrementally maintained HTML lecture notes; ordered bounded background
  storage handles note creation, image encoding, appends, flushes, and closing
  tags with asynchronous failure reporting
- the permission-aware native `codex app-server` JSON-RPC transport in
  `codex_app_server_client.cpp`, with full image-model catalog/reasoning
  metadata forwarding, a shared built-in identity prompt, guarded
  user-configured response preferences, generation-owned turn opening, and
  identity-checked cancellation/notifications. Initialization and transport
  failures retire the failed child before a fresh request can retry
- CPU frame conversion and image effects in `image_processing.cpp`
- stage orchestration and debug compositing in `frame_pipeline.cpp`
  (the unused `ResampleToFill` path and its private dimension cache were removed;
  presentation uses the canonical viewport transform)
- recording PCM feeds the AAC encoder. Transcription reads only a saved
  file or a finished microphone draft after explicit submission. The notes
  writer appends escaped transcript text on request.
- live AV1/H.264 Media Foundation sink-writer recording in `media_writer.cpp`;
  the app owns two instances for synchronized original/processed output. An
  automatic stop retains its terminal result and original failure; an early
  encoder sample release cannot recycle a D3D11 source texture until its
  independent GPU read query completes. Nonempty failed output is preserved
- a `LoadLibrary`/`GetProcAddress`-only NVIDIA Video Effects SuperRes adapter in
  `maxine_superres.cpp`, with validated pitched crop views, synchronous
  inference to prevent stale-frame ghosting, and clean NIS fallback when the
  optional runtime is absent, fails, or exceeds its measured 24 ms latency
  target; the application may explicitly override latency-only fallback
- canonical camera-to-viewport geometry in `view_transform.cpp`; D3D12,
  passthrough presentation, pointer mapping, and cached SuperRes ROI checks
  derive from the same uniform transform

If additional cross-cutting helpers land later, keep them small and explicitly reusable rather than turning this directory into a misc bucket.

CPU quarter-turn rotation keeps its two BGRA vector allocations between
frames, swaps the completed destination into the raw stage, and overwrites
all destination pixels. No bulk zero-fill is required for an equal-size
frame. The byte-exact regression includes padded source rows, changing
non-square dimensions, alpha, negative turns and no-op turns. Peak capacities
remain retained; this does not establish an application FPS improvement.

The dedicated agent profile is isolated from the ordinary Codex client. Its
offline version/feature gate produces no live provider traffic. Agent controls
and MCP remain under development, not public release capability.
Profile-driven periodic analysis changes preserve user-requested reply ownership
through `SetPeriodicAnalysisEnabled`, while explicit Stop stays unconditional.

`acp_client.cpp` runs a [local ACP v1 agent](../../docs/acp.md), negotiates
image and audio input, streams text and cancels pending turns. Explicit tool sharing offers
a single stdio bridge. Native MCP review stays separate from ACP permission
requests. The client exposes no file or terminal operations.
`voice_message.hpp` validates one bounded PCM WAV and checks live model
capabilities for the two Codex clients. The chat model stores only the label.
The ACP bridge scope follows the active prompt and the native grant.
`claude_adapter.cpp` handles worker-side download and verification for
the optional [Claude connection](../../docs/acp.md#connect-claude-code).
`audio_transcription.cpp` decodes only audio, uses a dedicated restricted
provider session per section and returns timestamps and text. Continue
rechecks the completed audio against an in-memory SHA-256 checkpoint before
uploading any remaining sections. Closing the dialog ends that checkpoint.

Shared chat presentation lives in `visible_chat_session.cpp`, independent of
widgets and credentials. The runtime admits generation-tagged Explain/followup
turns, replaces streamed replies once, and keeps Read/periodic analysis outside
the transcript. Completed text context can bridge isolated backend segments;
historical frames and control grants cannot cross that bridge. Explicit
attachments remain turn-scoped. Notes/media ownership remains runtime-owned.

`visible_chat_session_store.cpp` persists bounded mixed logical chat text via
atomic QSaveFile records in an owned app-data directory. Restart restores the
full shared transcript and draft without backend IDs, images or authority.
Legacy provider histories remain separate; pending streamed rows are not saved
as completed answers. Failed/interrupted rows stay outside followup context.

The scoped scene lane in AssistiveRuntime is independent from shared chat and
native Read ownership. Its app-issued frame guard fences delayed Codex
turn/start and terminal presentation/notes. It stays
tool-free, temporary, silent and bounded by the requesting core context.

Ultra Clear Text core lives in `ultra_clear_text.cpp` (stamps, probes,
box-filtered residual matching, latest-only scheduler, overlay model). The
built-in Windows OCR backend is split into the Qt-free C++/WinRT unit
`uct_windows_ocr.cpp` (no precompiled header) and the adapter
`uct_default_recognizer.cpp`, so fixtures can link the core without WinRT.
See [`docs/ultra_clear_text.md`](../../docs/ultra_clear_text.md).

UCT `PixelPool`/`SharedPixels` retain immutable buffers across its two latest-only
workers. `ProbeWorker` builds bounded probes and residual checks off the UI;
`RecognitionScheduler` prepares OCR lines. Budget-exhausted validation remains
unverified. Reading order uses strict sorting plus explicit row clustering.

Visible chat history commits a new/replacement record atomically before old
retention entries can be deleted. Failed publication preserves previous files.
A cleanup failure permits one bounded committed overflow and blocks further
writes until retention cleanup succeeds; restart can recover that overflow.

All Codex children use the pinned launch checks before inference. The coding
child inventories MCP in the selected workspace and disables each configured
server before startup. New and resumed coding threads must report no active
integrations before receiving input. Read/Explain stay offline after a coding session. Optional
ordinary Assistant web search requires its internet preference. Changing
coding/network/workspace permissions retires and replaces the child. The coding
profile remains an explicit persistent-request opt-in with workspace sandbox
and network policy. Protocol fixtures verify argv and lifecycle; they do not
establish live model behavior or OS sandbox acceptance. Upstream
[App Server documentation](https://learn.chatgpt.com/docs/app-server) describes
thread/turn sandbox policies. Separate feature lists pin 0.160.1 and 0.178.0.

Math builds a bounded tree of native MicroTeX layout atoms. Never pass recognized
text to the TeX parser, including as a fallback. The picture viewer and annotation
export share `picture_reader.hpp` to pin the decoder before checking dimensions.

The worker's optional `RefineWordSurface` recovers four-corner geometry from a
closed uniform surface around already fitted text. Source-supported shear/taper
survives preparation and admission. Ambiguous edges retain previous geometry;
see [surface perspective](../../docs/uct_surface_perspective.md).
