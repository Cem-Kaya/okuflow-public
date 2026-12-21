# Assistant chat and control consent

This describes the Windows Assistant, including unreleased development changes.
The [runtime contract](mcp_control.md) and [control inventory](control_inventory.md)
describe current authority.
All controls are native Qt widgets; no design concept image is painted as the UI.

Advanced keeps the Image, Assistant and Settings tabs. The Assistant header
shows connection status, New, History and Settings. Below the transcript,
the harness, model and effort selectors sit above the message box.
History opens a drawer where you can rename, export or delete the selected chat.
The settings drawer overlays the transcript, closes with Escape and restores
focus. AI Settings and chat share the stored Assistant control preference.
AI Settings owns the External MCP control switch. Assistant control starts
on and External MCP control starts off. OkuFlow preserves saved choices.
Enabling Assistant control unchecks/disables ordinary coding and internet
permissions; saving cannot retain conflicting enabled bits. Session permissions
are never duplicated as master switches.

Advanced and floating Explain render the same app-owned `VisibleChatSession`:
conversation identity, rows, draft, attachment and busy state. Each view retains
its own selection and scroll. Incoming snapshots never raise, focus or reopen
the floating window. Only an explicit admitted Explain action shows it. Read
uses a separate result pane and never overwrites or selects Explain chat.
Enter submits once; Shift+Enter inserts a newline. A refused submission keeps
its draft until the model accepts it. Chat text, including affirmative phrases,
never authorizes an action. Read Aloud is manual and resolves completed assistant
messages only. Explicit Explain-origin rows carry a small translated Explain
camera tag from finite app-owned metadata, never a backend identity.
The body uses root-level paragraphs instead of HTML table cells: Qt accessibility
must report the actual word positions in both docked and floating views.
Image-bearing Explain/follow-up and authorized control turns display the prepared camera frame
as a bounded thumbnail. Up to eight previews remain in memory only; local chat
history, exported history and subsequent text context exclude their bytes.
Control thumbnails use the same preparation worker and size limits; a retired
turn cannot publish a late preview or start a provider request. The initial
control image is rechecked against its source epoch and current frame grant
after preparation, before provider submission.

The composer footer places manual Read Aloud at the leading edge, followed by
flexible space, a compact camera attachment switch and Send. Read Aloud stays
visible but disabled until a completed answer is available. The switch retains
native checkbox accessibility, Space activation, a 44px hit target, visible
keyboard focus and the existing camera-permission tooltip. Its thumb position
and palette colors distinguish on/off; the row mirrors in right-to-left layouts.
When space permits, a label identifies the attachment and shows Off or On.
The selectors precede the composer in Tab order. The control switch is
in the picker footer, outside its scrolling lists. Voice
controls, Read Aloud, attachment and Send follow. Stop and undo remain in a
separate strip while needed.
Floating chat uses native Qt traversal within its full view, including routing,
approval, Stop/Undo and drawer controls, rather than the outer chrome's short
focus list. Routing and approval controls precede the composer in that chain.
Attach current view adds an initial image. Embedded Codex control
independently permits observations during an explicit Send turn.
Photos and control-owned recordings have separate session grants in
the settings drawer, with the recording-permission reminder. No grant is saved.
Source changes and retired contexts revoke authority in the app service.
The drawer also contains external permissions, explicit endpoint tool testing,
lease identity/times/budgets/revoke and collapsed About control and Activity log.
Incoming traffic never opens or issues a lease; fresh optional grants start off,
and active bundles cannot be widened. The capability test uses synthetic input,
no camera image and no settings mutation.
When control is enabled and tool support is unknown, Send runs the capability
test before continuing that message. The settings drawer also offers an
explicit test. Both chat views share connection status,
and each Connect ChatGPT button reaches the same login action. A provider
configuration change invalidates stale capability readiness.

Assistant settings actions and the icon-only History/Settings buttons expose
explicit accessible names. Approval questions/expiry, external identity and lease
budgets update visible and accessible text together through `SetLiveText`.
Countdown changes invalidate the accessible name without announcing every tick.
The main Photo/Record/Explain/Draw layout refresh uses the same path, so a resize
cannot leave Record's spoken action behind Stop or Finishing. Setup's installed,
install/update and folder/guide actions also keep their spoken captions current.
Headless contracts query Qt accessible interfaces in Advanced and floating chat
and exercise state changes and translation restoration. Native NVDA/Narrator
acceptance remains separate.

The selected Codex model may require Code Mode as its tool transport (the
installed `gpt-6-luna` catalog reports `code_mode_only`). The restricted child
explicitly enables `code_mode_host`, supplied alongside Codex, while shell,
computer/browser use, unrelated MCP servers, apps/plugins and delegation remain
disabled. This does not enable OkuFlow's optional coding permission or change
the selected model. The explicit no-camera ping still has to succeed before
offering control; an ordinary chat answer cannot establish control.

Approvals are contextual native chat cards with a human action question,
optional app-owned target display, expiry, Allow once and Deny. The question uses an explicit 20px native font;
secondary expiry uses 16px and retains measurable width when decisions stack
at narrow sizes. Details starts
collapsed and exposes exact canonical tool/target/normalized JSON as plain text.
Only the explicit buttons emit the opaque immutable approval identity; the
runtime rechecks expiry, source, revisions and stored arguments. Allow clears
the row before emitting and cannot fire twice. Arrival changes no focus.
Ctrl+Shift+A deliberately reveals Assistant and focuses Deny; Escape on the
approval controls denies. Ctrl+Shift+U and Stop and undo share the app-owned
stop/undo path, including when the ordinary chrome is hidden.

First-party human action receipts appear in their original assistant row,
separate from provider text/context. The expandable activity log is bounded to
128 blocks /32 KiB, with each entry at most 2 KiB; it contains no image data and
is never automatically written to notes. MainWindow owns a persistent live
region outside hideable chrome; approval announcements have distinct request
numbers. Normal status is polite, high-frequency status coalesced.

## Wording and validation

The active wording manifests contain 39 retained control keys and 32 new chat
keys. All768 new target entries (32×24)
have independent read-only Luna verdicts;73 vetted replacements were applied.
Five obsolete tab/approval keys were removed. Retained control wording already
received complete review in the initial iteration. No entries remain unread.
Drafts/reports and `ui-chat-redesign-reconciliation.json` remain under
`%LOCALAPPDATA%/OkuFlow/agentic-control/`. Parity and lrelease pass all 24 catalogs
with 799 finished sources. German/Dutch Details are reviewed cognates with narrow
locale-specific validator exceptions. Model wording review does not establish
native-speaker, font, RTL or screen-reader acceptance.

The 2026-10-16 default change removes the obsolete default-off sentence from
the control explanation. Read-only Luna reviews covered that changed entry in
all 24 languages; dangling references and misleading screenshot terms were
corrected. This wording review remains separate from rendered/native acceptance.

`agent_control_panel_headless` runs Qt offscreen with no camera, provider, bridge,
settings store or native foreground window. It covers user-only grants, exact
single-use/expired approvals, canonical 90° orientation, lease defaults/no widening,
bounded plain text, explicit capability test, refusal drafts, shared views,
Enter/Shift+Enter, escaped messages, selection retention, manual TTS and Read
isolation. Serial native desktop behavior remains a separate gate.

## Opt-in production-widget captures

Explicitly build `agent_control_capture` (excluded from default builds), then
run `agent_control_capture.exe --output <absolute folder below .build\test-evidence>`.
For the bottom-control layout alone, use `--chrome-output` with the same
evidence-root-only destination. It captures the real Image inspector and corner
widgets at 1440, 1100 and 720 px: mode name above its navigation controls, one
action row with beside/below-icon labels, and the smallest icon-only row.
Full button text, accessible names and tooltips survive the compact faces.
The fixture forces offscreen and constructs real MainWindow/AiSettingsDialog
with in-memory defaults. At1672×941, matching the concept viewport, it captures
chat with a pending photo approval, the direct approval card, the settings drawer
and AI Settings masters (Assistant control on, External MCP control off), plus a separate 360px Arabic RTL chat
and floating Explain view. The fixture also checks master/coding exclusivity. Connection/message text is synthetic and
clearly fixture-labelled; no provider is contacted. MainWindow capture composes
actual native widget peers; approval/dialog captures are direct QWidget grabs.

The Windows offscreen backend registers the installed
`C:/Windows/Fonts/segoeui.ttf` before rendering. No font is bundled or image
pixels repaired. Retain unsuitable captures and render fresh widgets. These
images prove the disconnected development layout only. Record actual comparison
findings before declaring visual acceptance; native focus, hardware and shipping
bundle acceptance remain separate.

## Development visual comparison (2026-10-14)

Offscreen 100% captures at 1672×941 were actually compared side by side with the
approved image. The initial render clipped the newest reply due to nested rich
text table spacing and an oversized approval row; it was retained, then rebuilt
with compact tables and an adaptive card. The inspected result shows all five
sample messages, one header, fixed composer and unresolved native photo card.
Intentional native differences include rectangular bubbles, an explicit attachment
label, manual Read Aloud and approval expiry/Details. The original camera chrome
remains intact. The approval stays visible below the transcript while it is
pending, including when ordinary chat text says Yes, go ahead.

The LocalAppData `chat-first-comparison-r5/` artifact contains full and sidebar
concept-left/native-right compositions, original hashes and viewport/state facts.
Originals were not repaired. Offscreen dark and 200% chat captures were inspected
for readable chat and reachable consent/composer controls. The restricted platform
can truncate existing native camera-chrome labels; this is not a native GUI gate.
A narrow Arabic capture exposed a collapsed expiry column, which was repaired
with a minimum width. Fresh r5 captures verified visible expiry and reachable
Allow once/Deny at 360px Arabic RTL at both 100% and 200%, alongside the completed
20px question/font and Explain camera tag. Actual Windows focus, accessibility and mixed-monitor behavior
remain unverified locally.

Approval Details display the complete canonical normalized change set, including
implicit dependent changes, and the native target display name as plain text.
Requests exceeding the bounded review payload fail closed; raw arguments remain
bound to the service approval independently of this presentation.
Countdown and service-event refreshes retain the existing Details document when
its exact contents have not changed. This preserves the user's selection,
caret and scroll position; changed contents still replace the document, and a
different approval identity collapses Details for a fresh review.

Known app-normalized image changes also show existing translated native field
labels with localized boolean/numeric values in the card (including Super
Resolution, its strength and coupled zoom). Unknown keys and arbitrary request
strings remain in exact Details and confer no grant. Native target labels are
plain text; the six reviewed grouped settings questions remain unchanged.

Explicit Escape from the floating chat activates the camera owner and returns
keyboard focus to its render surface. Streaming snapshots do not activate or
reopen either chat view. Native regression fixtures use the current visible
header for pointer dragging and the shared chat model for streamed and hidden
updates; Read results remain a separate presentation.
The outer Tab bridge defers to native history/settings drawer traversal.
Controlled annotation toggles and tool changes preserve the user's current
focus; ordinary manual drawing retains its canvas/tool focus behavior.

The interrupted 2026-10-15 native gate exposed the Escape handoff bug and stale
legacy toolbar/result selectors. Its failed and unfinished evidence is retained.
Scoped repairs require a fresh serial native check; earlier offscreen visual
approval does not establish native focus or docking acceptance.
That gate's native screenshots include foreign magnifier/toolbar content and
cannot be used as clean visual evidence; no foreign process or pixels were changed.

Streaming and reflow retain selection endpoints by message/paragraph identity
and preserve their direction, including repeated identical text. The viewport
keeps its top message anchor while an earlier message changes height.
Tool-capability failures retain an internal reason code in the activity/status
view. A completed provider response without the required tool call reports
`probe_tool_not_called`; provider error messages, account details and request
payloads are not copied into those diagnostics. The visible unavailable state
still means control has not been established.

Restricted Codex children replace each inventoried MCP entry with a complete disabled inert transport. This is process-local; it does not edit the user's Codex configuration. Offline startup verification must see no MCP-server startup notifications before the explicit live tool test.

## Voice messages and permissions

Both composers share one in-memory microphone draft. Ctrl+Shift+D starts and
stops capture or preview. Escape in the composer stops capture or playback.
The separate remove button discards the clip. The time display and provider
disclosure stay visible while attached. A clip can be sent without typing.
See [Voice messages](acp.md#send-a-voice-message).

A pending ACP bridge exposes **Review lease permissions** in chat. Activating
it opens the grants and puts keyboard focus on the first optional permission.
Approving returns to the pending decision or composer. Ctrl+Shift+A focuses
the pending approval with Deny selected. Escape on that row declines it.

## Asking about the view and changing it

Both chat views show the [harness, model and effort](acp.md#choose-a-harness-model-and-effort)
above the message box. Open any selector or press **Ctrl+Shift+M**.
The **Assistant control** switch at the bottom shows the active harness's
permission state. Turn it on to review access. Turning it off for an ACP
agent stops sharing tools with that profile and leaves other profiles alone.
Browsing choices never grants control. A ready connection means chat
is available. A successful tool result confirms a change. Codex skill-budget
and under-development feature notices remain readable in the settings drawer.

The program and model lists pair local logos with text. The selected
items keep checkmarks as keyboard focus moves. A separate microphone
indicates a model that advertises audio input. With less than 480 logical
pixels of available screen width after margins, the popup uses tabs.
Left and Right move between lists when the search field is empty.

1. For a question such as “What does the orange button say?”, share the
   view you intend to discuss. The assistant should describe, read or
   calculate as requested, leaving settings alone.
2. For “Zoom in on the orange button”, enable **Assistant control** and
   send the request. The assistant can locate a target in a current
   observation and zoom around that point. “Make the view black and white”
   means grayscale. For a custom pair, try “Zoom in on START and make
   the text pink on a black background.” Use **Stop and undo** during a
   turn to revert eligible changes.
3. If control is off, the assistant should explain how to enable it.
   The Codex confirmation defaults to Cancel. Coding or internet settings
   that conflict with embedded controls open AI Settings for review.
   A local agent also needs the connection and grants described below.
   Enabling controls never replays a previous message. Send it again.

Sending with native Codex control enabled permits a view observation for
that turn, including when the initial camera attachment switch is off.
Photos and recording require their own permission. **Ctrl+Shift+U**
requests Stop and undo for supported changes. The picker keeps control
permission separate from model and effort.

## Local ACP agents

[ACP setup](acp.md) groups **External MCP control** with the selected
profile's **Offer OkuFlow tools to ACP** checkbox. A Send turn can offer the
local bridge when both opt-ins are set. The agent may then ask permission for
one action. Its review card labels the action as ACP and exposes the supplied
input in expanded Details. Allow once selects a single-use option. Deny, timeout, Stop
and a session reset discard that request. A separate external lease determines
what the connected bridge can do inside OkuFlow. Native app approvals take
priority when both kinds are pending. Tool sharing grants no implicit view of
the current screen.

## Native Codex Send and current-view policy (owner revision, 2026-10-24)

With embedded Assistant control enabled, sending a message initializes tool
support when needed and continues that exact pending message. The capability
button in settings is optional diagnostics. The user no longer has to choose a
separate control conversation; visible completed text remains bounded context,
not a reused permission or backend authority. No startup/configuration change
alone sends a model request.

The submitted embedded request permits the selected AI to observe the current
view during that turn without an image-sharing approval card. The attachment
checkbox only chooses an initial image. A later source/geometry change still
invalidates old image authority; explicit revocation denies subsequent delivery.
External MCP leases, photos and recordings retain their independent grants.
The former mandatory routing/attachment-grant descriptions above are historical.

Typed image controls now include `image.uct.enabled` and
`image.uct.showOriginal`, alongside four CPU/GPU model selectors. UCT remains
subject to the native Text Clarity master and real backend readiness. Requested
on/off state persists; Show original is a session comparison setting.
Both providers receive the product vocabulary: Ultra Clear Text, UCT and OCR
text replacement refer to `image.uct.enabled`, with
`image.textClarity.enabled` required for activation. Quick modes are presets,
not the complete list of controllable options. The Assistant should read these
fields and use the image settings tools rather than search `mode_list` for UCT.
The Text Clarity master preference is writable on CPU camera/media paths because
it also gates CPU OCR. Its CUDA enhancement still reports ineffective with
`cuda_unavailable` there; GPU-only refinement controls remain unavailable.
Receipts distinguish requested UCT enablement from a ready OCR backend. Sending
from a restored provider conversation automatically starts the appropriate
logical conversation with the same question, preserving the old history.
