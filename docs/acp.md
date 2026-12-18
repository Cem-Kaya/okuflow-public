# Connect a local ACP agent

In builds with this change, **Settings → AI and downloads → AI Settings**
offers **Local agent (ACP)** alongside **ChatGPT subscription (Codex)**.
The agent handles sign-in and advertises any choices it supports. It runs
locally with your Windows permissions. It may still use a cloud service,
load its own integrations, run commands and keep its own logs.

## Connect Claude Code

1. Install and sign in to **Claude Code** for Windows x64. The
   [standalone adapter](https://github.com/agentclientprotocol/claude-agent-acp#standalone-executables)
   requires Claude Code 2.1.327 or later. OkuFlow looks for `claude.exe`
   on PATH and in `%USERPROFILE%\.local\bin`. Detection never starts it.
2. Open the Assistant model picker (**Ctrl+Shift+M**) and select
   **+ Claude** under **Harness**. Review the path and choose **Install and
   set up**. Cancel is the default. If you already have a native adapter
   on PATH, the picker offers that program for review instead.
3. OkuFlow downloads the [0.118.1 Windows x64 archive](https://github.com/agentclientprotocol/claude-agent-acp/releases/tag/v0.118.1)
   if needed (about 219 MB). It verifies the archive, extracts only the
   adapter and checks its executable. Your Claude installation, credentials
   and PATH remain in place. Setup requests the model list with no prompt,
   audio, camera view or OkuFlow tools. The adapter can contact its service.
4. When discovery succeeds, the new **Claude** profile becomes active.
   Choose an advertised model and effort. A listed model may still require
   sign-in or account access. Review and send the draft yourself. Tool
   sharing starts off. On cancellation or failure the prior assistant stays
   selected. Check the Claude Code version, sign-in and network, then retry.

The verified adapter is cached per user. You can remove its saved profile
in AI Settings. For another build of the adapter, use the manual setup below.

## Set up the connection

1. Install an agent or adapter you trust that speaks
   [Agent Client Protocol v1 over stdio](https://agentclientprotocol.com/protocol/initialization).
   Complete its normal sign-in separately. Check its file, network, tool
   and retention settings before sharing private material.
2. Choose **Local agent (ACP)**. Give the profile a recognizable name.
   Browse to its local `.exe` or enter a name
   available on PATH. Prefer a full path so you know which program will run.
   OkuFlow launches it directly in a fresh temporary folder.
3. Enter one literal argument per line, without shell quotes. Keep spaces
   inside one argument on the same line. Empty lines are ignored. Arguments
   are saved in plain text and can be visible in process listings. Never
   enter passwords, keys or tokens.
4. Save, open Assistant and send a short text question. An ordinary chat CLI
   needs an ACP mode or a compatible adapter. Agent-specific login prompts,
   installers and interactive terminal sessions belong outside OkuFlow.

| Installed agent | Executable | Arguments in order |
| --- | --- | --- |
| [Grok](https://github.com/xai-org/grok-build/blob/main/crates/codegen/xai-grok-pager/docs/user-guide/15-agent-mode.md) | `grok.exe` | `agent` on the first line and `stdio` on the second |
| [Antigravity CLI with ACP](https://antigravity.google/docs/changelog/?tab=cli) | `agy.exe` | `acp` |
| [OpenCode](https://opencode.ai/docs/cli/acp/) | `opencode.exe` | `acp` |
| [Claude Agent ACP adapter](https://github.com/agentclientprotocol/claude-agent-acp) | A locally installed native adapter, or `node.exe` | For Node, enter the full path of the installed adapter's JavaScript entry point on one line |

These are setup examples. Check the installed version's documentation for
its ACP command. Manual profiles never run an installer, npm, PowerShell
or a batch launcher during setup.

## Choose a harness, model and effort

In the development build, open any of the selectors above the message box.
The three columns work in Advanced and floating chat. They become tabs
when the screen is too narrow to fit the names. Use the arrow keys, Tab
and Enter, or click a choice. Escape dismisses the menu. Selection alone
never sends the draft.

The checkmarks show the saved choices as you browse. The program and
model can have different logos. For example, OpenCode can offer a Claude
model. The microphone stays separate and indicates advertised voice input.
Icons are bundled with OkuFlow. They are visual cues only. Check the
program path and arguments before trusting a profile.

- **Harness** chooses Codex or a saved ACP agent. A plus sign opens a
  setup screen. The **New** menu in AI Settings also offers command
  templates. Verify the executable and arguments before saving. Up to 16
  profiles can have independent model, effort and tool preferences.
  Editing a command clears its model, effort and tool selection.
- **Model** opens with **Ctrl+Shift+M**. Type part of a name or identifier.
  For ACP, **Load models** starts the selected agent for discovery without
  a prompt, audio, images or an OkuFlow MCP server. An agent can contact
  its own services during startup. If it offers no models, use **Default**
  and configure that agent directly.
- **Effort** opens with **Ctrl+Shift+E** where available. Use
  **Ctrl+Shift+,** or **Ctrl+Shift+.** to step down or up. The available
  levels depend on the provider. Selecting a different ACP model clears
  the previous effort override. If the agent refuses an explicit selection,
  the request stops before the prompt goes out.
  When you switch Codex models, OkuFlow keeps your current effort if the
  new model offers it. Otherwise it uses the model's advertised default or
  the first valid option if that default is unavailable. If the new model
  lists no usable efforts, chat keeps your choice and AI Settings offers
  its built-in levels. Assistant controls decline the model change until
  they can verify an effort.

Switching programs starts a fresh conversation and keeps unsent text for
review. The previous chat and camera attachment stay behind. Finish a
recording and use or remove the voice draft before switching programs.
You can change model and effort with a voice draft attached. Choose a model
that accepts the attachments you intend to send.

## Send a voice message

In the development build, choose **Record voice message** in an empty
conversation, use the microphone beside the message box or press
**Ctrl+Shift+D** in chat. Press again to stop. Play the draft to check it,
remove it, or add text and an optional view. **Send** or **Enter** shares the
recording with the selected provider and can run the same approved controls
as a typed request. For example, try “Set zoom to three times.” While
recording or listening, **Send** is disabled. Enter in the message box or
Escape in chat stops the microphone or playback for review. Use **Play** to
listen or **Remove** to discard the clip. Check **Attach current view** before
sending a message. When enabled, the permission is shown above the switch.
Recording stops after 90 seconds,
when chat is hidden or when the app loses focus. Playback stays local.
A new chat, history change, provider change or shutdown discards the draft.

This is a voice message, separate from dictation, Read Aloud and video
transcription. OkuFlow uses the default Windows microphone and keeps audio
in memory. The local conversation stores a voice label and any typed text.
The receiving CLI and its provider may keep the audio under their own policies.
Wait for a reply before starting another clip. If audio is unsupported, remove
the draft to send a text request or choose a compatible provider and record again.

* Native Codex requires the reviewed 0.178.0 profile and a model advertising
  audio. Look for **Voice message** next to its name in AI Settings.
  Older versions in a family can differ.
* [ACP audio blocks](https://agentclientprotocol.com/protocol/v1/content)
  require the agent to declare `promptCapabilities.audio`. An adapter can
  still reject audio for a particular model.
  A combined image and voice request requires both capabilities.

The [T3 voice message interaction](https://github.com/pingdotgg/t3code/pull/55091)
informed recording, preview and explicit submission.

## Transcribe a recording

1. Select an audio-capable Codex model or a trusted audio-capable ACP agent.
   Stop recording and wait for the file to finish saving. Open **Settings →
   Notes and files → Transcribe video audio** next to **Open Notes**, or use
   the same button in an empty chat or the Assistant settings drawer. Select an MP4, M4A
   or WAV. For an unsent microphone clip choose **Transcribe voice message**
   after recording stops.
2. Check the provider in the confirmation window. Hover over the question
   to see a configured executable path. Choose **Send audio** to start
   or **Cancel** to leave without sending anything. Transcription is separate
   from chat. The normal chat **Send** button can still issue app commands.
3. Completed text appears progressively. File transcripts show the start time
   of each section in hours, minutes and seconds of decoded audio. Choose
   **Stop** to keep just the finished sections. **Save (.txt)** writes a UTF-8 text
   file. With lecture notes enabled, **Add to lecture notes** appends the
   visible text to the current notes document. You can keep a partial result
   after stopping. OkuFlow asks before discarding unsaved text on close.
   If no section finished, **Try again** starts over when available.
   Otherwise **Continue** rechecks the completed audio locally and sends
   only unfinished sections. If the completed audio no longer matches,
   save the partial transcript and reopen the recording. Continue works
   while the dialog remains open. Adding to notes again in that dialog
   appends only the new text.
4. For a voice clip, **Use in message** appends the transcript to your
   existing draft and removes the audio attachment. Review and edit the text
   before sending. Closing the window instead keeps the microphone draft.

OkuFlow decodes the audio track locally and requests a verbatim transcript
in the source language. Each request contains the transcription instruction
and one audio clip. OkuFlow sends no file name, video frames, camera image,
previous chat or control tools. Each section uses a fresh session. Your CLI
or provider may retain requests, and each clip can count toward usage limits.
An ACP agent remains an independent program running with your permissions.

A microphone message can last up to 90 seconds. OkuFlow sends it as one
mono WAV, up to 8.64 MB of audio at 48 kHz. Files use 16 kHz mono audio in
sections up to 90 seconds. A 15-minute recording takes about ten requests.
Cuts favor quiet passages, but words may span a cut. Check names, technical
terms and numbers. Timestamps locate sections.

Transcription starts only on explicit submission. There is no live
transcription. New notes contain no transcription website or folder access
prompt. Older HTML files keep their original controls. For older recordings,
select the original MP4 in OkuFlow. If a verified version-2 transcript is
available beside it, you can read and save that text without resending audio.

## Send text, images and follow-ups

The first request starts a chat session. OkuFlow negotiates image support before
sending a JPEG. A text-only agent can answer typed questions. **Read**,
**Explain** and **Attach current view** need image support. An unsupported
image request fails without forwarding the prompt to a different provider.

Read has its own temporary process. Explain and Assistant reuse the current
session while its command, model, effort and tool access stay unchanged. New, Stop, errors,
changing agents or switching between tool-enabled and tool-free sessions
retire that session. A visible transcript can outlive the agent session.
Reopening a local transcript does not restore a remote ACP session.
OkuFlow sends no periodic camera feed to ACP.

## Let an agent use OkuFlow tools

Tool sharing is off by default. Select the agent, open the model picker
and choose **Assistant control** at the bottom to open AI Settings.
Enable **External MCP control**, then
**Offer OkuFlow tools to ACP** directly below it. Save and use **Send**.
Read, Explain and **Send without control** omit the bridge.

1. At [session creation](https://agentclientprotocol.com/protocol/session-setup),
   OkuFlow offers a single stdio server named `okuflow`. The agent starts the
   adjacent `okuflow_mcp.exe` with `--instance` and the current app selector.
   The bridge must be installed with the app. Its catalog depends on the build.
2. If the agent asks permission for a tool call, review its title and details.
   **Allow once** answers only that [ACP request](https://agentclientprotocol.com/protocol/tool-calls).
   The agent supplies that description. Decline anything unclear. Requests
   without a reviewable input or a one-time option are cancelled. Reviews
   expire after one minute. OkuFlow offers no ACP terminal or filesystem methods.
3. When the bridge connects, choose **Review lease permissions** in chat.
   Check the pending client, select only the access you intend and choose
   **Approve lease**. You may need to repeat your request after approval.
   An app instance identifier,
   discovery of a tool or an ACP decision grants no control by itself.
4. Try asking for a small change to zoom. Camera views, source changes,
   photos and recording have separate controls. Use **Revoke lease** to end
   access or **Stop and undo** to request rollback of supported view changes.
   Access ends when the agent finishes or you cancel. An approval made between
   prompts can apply to the next message while the lease is valid. Ending the
   lease also stops recordings started through it.
   See [MCP permissions and limits](mcp_control.md).

The [T3 Code ACP provider](https://github.com/pingdotgg/t3code/blob/main/docs/user/providers-acp.md)
and its [session runtime](https://github.com/pingdotgg/t3code/blob/main/packages/provider-acp/src/server/AcpSessionRuntime.ts)
informed the command and per-session tool configuration. OkuFlow uses its
existing native bridge and approval service. No global MCP configuration
is modified. Restricting what OkuFlow supplies cannot disable an agent's own
tools, inherited environment, plugins or other MCP servers.

The local bridge declares dotted names such as `view.zoom.set`.
An agent may expose the same operation under another name in its tool
catalog. For example, OpenCode can present `tools.okuflow.view_zoom_set`.
Use the exact spelling and arguments advertised by that host.

The model and effort columns use ACP
[session config options](https://agentclientprotocol.com/protocol/v1/session-config-options)
for `model` and `thought_level`. Older agents can offer `availableModels`.
The menu does not change the agent's permission mode. Keyboard commands
follow the [T3 Code shortcuts](https://t3.codes/docs/keybindings).

## Migrating from an API endpoint

A missing provider setting uses Codex. If the saved provider is malformed
or no longer supported, OkuFlow opens with an unconfigured ACP connection
and turns off Assistant control. Choose the program you trust before sending.

The old VLM server URL, model, HTTP transport and key editor have been
removed. A saved endpoint opens with no ACP command selected. Choose a trusted
agent or Codex before sending a new request. Obsolete fields are omitted on
the next save. Old credential entries in Windows Credential Manager are left
untouched. An HTTP inference server alone cannot speak ACP.

Native Codex remains an independent option with reviewed CLI profiles for
0.160.1 and 0.178.0. Its coding mode requires a trusted workspace and a
configured Windows sandbox. Unknown CLI versions or mismatched feature
inventories fail the profile check. Those checks apply only to native Codex.
