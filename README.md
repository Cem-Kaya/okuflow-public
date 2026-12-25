<p align="center">
  <img src="https://okuflow.com/assets/okuflow-icon-a49f3da6e643.png" width="96" alt="OkuFlow star magnifier logo">
</p>

# OkuFlow

**Agentic accessibility.**

**Built by the legally blind, for the legally blind.**

Point a webcam, a document camera or your phone at the board. OkuFlow magnifies it live, sharpens the text and holds the picture steady. When you ask, its assistant reads the text, explains what it shows and keeps your lecture notes. Choose Read Aloud to hear an answer.

[Website](https://okuflow.com) · [Download MSI](https://github.com/Cem-Kaya/okuflow-public/releases/download/v0.4.4/OkuFlow-0.4.4-x64.msi) · [Portable ZIP](https://github.com/Cem-Kaya/okuflow-public/releases/download/v0.4.4/OkuFlow-0.4.4-windows-x64.zip) · [Release notes](https://github.com/Cem-Kaya/okuflow-public/releases/tag/v0.4.4)

![OkuFlow Simple view showing a classroom chalkboard, with large camera controls](https://okuflow.com/media/okuflow-simple-206165dcd785.webp)

| At a glance | |
| --- | --- |
| Desktop | Windows 10 and 11, x64, on laptops and desktop PCs |
| Cameras | Compatible USB/document cameras; optional Android USB companion in testing |
| Enhancement | CUDA, DirectCompute or Vulkan accelerate the image, with CPU fallback |
| Languages | 25 interface languages, including Dutch, with system default and a saved choice |
| Cost | Free and open source; hardware and optional AI provider access are separate |

## Accessibility should be accessible

Assistive technology is too often expensive, tied to special hardware and hard to set up, even though the people who need it most cannot read the small print. OkuFlow grows from lived experience of low vision. We want affordable, independent use with cameras you already have, large high-contrast controls and spoken answers.

- **It sees:** follow the class from any seat with a live, steady, magnified view, Text Clarity, comfortable reading colors and correction for screens seen at an angle.
- **It understands:** ask the assistant to read the text in view, explain the scene or answer follow-up questions.
- **It remembers:** photos, recordings and answers gather in lecture notes you can review after class; add transcripts from saved recordings when you choose.

OkuFlow is a **live camera magnifier**, for a page on your desk, a whiteboard or a projected slide. It does not magnify your computer's desktop.

Choose **View video or picture** or the separate **View PDF** source,
with PDF page navigation and accessible embedded text. Enabled Ultra Clear Text
can read scanned content. See [file viewing](docs/file_documents.md).
Drawings stay attached to pictures and individual PDF pages. Save updates one
annotated copy in the OkuFlow Documents folder, including all edited pages,
while keeping your original file unchanged.

## One live view. Every adjustment within reach.

**Text Clarity** helps camera text stand out with background flattening, glare suppression, automatic text polarity, sharpening and stroke-weight controls. It chooses a paper, board or mixed-content treatment, with two-color reading when you prefer it.

![OkuFlow Text Clarity applied to a classroom chalkboard](https://okuflow.com/media/okuflow-text-162a80541c93.webp)

**Display colors** turn the picture into a high-contrast pair. Choose colors such as yellow on black, white on black or black on cyan, then adjust contrast and brightness for your eyes.

![OkuFlow high-contrast display colors on a classroom chalkboard](https://okuflow.com/media/okuflow-colors-4655e6a5b477.webp)

**Start simple. Go deeper when you need to.** Simple gives the camera the whole window, with quick modes such as Read a Page, Projector Screen and Whiteboard. Advanced keeps the live view beside every setting. Zoom and pan, stabilize a mounted camera, or straighten a screen viewed at an angle.

**Zoom into the detail.** Magnify the desktop camera view up to 16x in Fill framing. Keep the controls within reach while a single equation fills the view.

![OkuFlow showing the enlarged kinetic-energy equation with its Simple controls](https://okuflow.com/media/okuflow-equation-79862fa42241.webp)

![OkuFlow Advanced view with the live chalkboard image beside the settings inspector](https://okuflow.com/media/okuflow-advanced-13b63c54fa43.webp)

## Keep the whole lecture

Photos save the original camera image and OkuFlow's processed view. New recordings
save one clean Original video with optional microphone audio. You can open a saved
video or rewind an ongoing recording, magnify it and use UCT. Opening a saved
video first finishes the current recording. The bottom transport names the
selected source and keeps your held position. Processed photos and saved drawings
include eligible UCT text and ink; Original photos stay clean.
See [video playback](docs/accessible_video_implementation.md).

OkuFlow also keeps a silent **Live recap** while the camera is on,
even with recording off. Pause the displayed scene, rewind or scrub the actual
available window, then jump back to live. Up to five minutes of compressed
video stays in a bounded RAM buffer; it starts empty and resets when the camera
stops or changes source/format. It creates no temporary video file or microphone
capture. See [quality, memory and acceptance limits](docs/live_ram_recap.md).

UCT remembers your opt-in across launches. The Text Clarity switch
pauses it without clearing your choice and restores it when switched on again.

UCT ships medium OCR models by default. Choose other tiers in UCT
advanced settings and select **Install and set up** to download and prepare them
locally. Your current OCR stays active until setup succeeds.
See [model setup](docs/model_installation.md).

UCT automatically follows gently curved text in live camera,
playing video, Freeze and paused frames. Supported words are placed back on
the original page; bends it cannot represent keep their original ink. This
uses the existing OCR jobs and does not run recognition on every camera frame.
See [curved-page OCR and samples](docs/uct_ribbon_and_current_ink.md).

UCT can also sharpen some unread source ink, including stacked and
raised marks, by tracing source edges without repositioning them. Blurred strokes
can look thinner. These outlines add no recognized or screen-reader text.
See [scope and limits](docs/uct_ink_outlines.md).

Optional local **Math (experimental)** lives under UCT advanced settings. Select
a model and **Install and set up**, pause/freeze and frame one whole formula,
then choose **Read formula in this view**. The default plus-L model uses TF32
on a compatible NVIDIA GPU. Other PCs try DirectML and then CPU. Fractions and exponents keep their 2D layout.
Source colors and selected reading palettes apply. Compare predictions with
the original. Math downloads separately and stays off until you request it.
See [Math setup and limits](docs/uct_native_formula.md).

Record microphone audio or choose no microphone for silent video. Captures, readings and explanations gather in local HTML lecture notes. The default folder is `Documents\OkuFlow\`; you can choose another location.

**Transcribe a saved recording (development build).** After recording stops,
open **Settings → Notes and files → Transcribe video audio**. Select the
recording, check the AI provider and choose **Send audio**. OkuFlow extracts the
audio on your computer. Only audio and a transcription request go to the
provider. Choose **Add to lecture notes** to keep the text in your current
notes or **Save (.txt)** to export a text file. Recording never starts transcription.

Ask permission before recording a lecture or other people.

## Get started

You need three things:

1. **A Windows 10 or 11 x64 PC.** Choose one option.

   - **WinGet**. Run `winget install --id OkuFlow.OkuFlow --exact`. WinGet currently installs 0.4.3; use one of the downloads below for 0.4.4.
   - **Manual installation**. Download the [v0.4.4 MSI installer](https://github.com/Cem-Kaya/okuflow-public/releases/download/v0.4.4/OkuFlow-0.4.4-x64.msi), open it and follow the prompts.
   - **Portable ZIP**. Extract the complete [portable ZIP](https://github.com/Cem-Kaya/okuflow-public/releases/download/v0.4.4/OkuFlow-0.4.4-windows-x64.zip) and run `oku_flow.exe`. Keep its adjacent runtime files together.

2. **A compatible camera.** Use a USB or document camera with Windows Media Foundation support, or the optional Android companion described below.
3. **Graphics support.** A compatible NVIDIA card can use CUDA and TensorRT. Other Windows GPUs can accelerate image effects with DirectCompute or Vulkan. Ultra Clear Text tries DirectML, then Vulkan with the included medium models. A CPU fallback keeps both features available when GPU processing fails, though it can be slower. The viewer still needs Direct3D 12. NVIDIA Super Resolution requires the optional NVIDIA runtime.

**v0.4.4 is an unsigned preview.** Windows SmartScreen may say "Windows protected your PC"; select **More info**, then **Run anyway**. Check the [release notes and known issues](https://github.com/Cem-Kaya/okuflow-public/releases/tag/v0.4.4) before installing. Development documentation may describe changes newer than this download.

In the portable ZIP, open **oku_flow.exe**. It starts the required
`app/OkuFlowApp.exe` component automatically. Keep all ZIP contents together.
WinGet and the MSI installer both create an **OkuFlow** shortcut. To update an existing installation, run `winget upgrade --id OkuFlow.OkuFlow --exact`.
The portable ZIP puts supporting files in an `app` folder, leaving one EXE
at the top level. Keep that folder beside `oku_flow.exe`.

The app supports 25 languages, including Dutch, a system-language
default and a saved manual choice. See the
[language coverage and validation notes](docs/localization.md).

Optional extras, including the Codex CLI for Read and Explain and NVIDIA Super Resolution, are available through **Setup & Downloads** inside the app. Super Resolution requires the separately installed supported NVIDIA runtime. SuperRes powered by NVIDIA Maxine™.

### Your Android phone as the camera

The phone source has a separate phone-camera zoom control and
Auto/ultrawide/main/telephoto choices where Android exposes the lenses.
[Details and device limits](docs/phone_camera_zoom.md).

OkuFlow Camera sends your phone's camera to the Windows app over USB. It is optional; compatible USB/document cameras work without it.

The companion is on [Google Play](https://play.google.com/store/apps/details?id=com.okuflow). **Android 0.1.6 (version code 7)**, with the Google Play update banner and a burn-in screen saver, was released to the production track for all users on 21 December 2026; until Google's review finishes, the store page may still offer 0.1.5.

Install OkuFlow Camera, enable USB debugging and authorize your computer on the phone. Connect the cable, keep the phone app open and select **Advanced → Settings → Camera → OkuFlow Camera**. Phone and desktop compatibility testing continues; see the [Android guide](android/README.md) for setup and current limits.

## Your camera. Your PC. Your assistant.

The magnifier works without AI. **Read** transcribes the text in view, **Explain** describes the scene, and **Assistant** supports follow-up questions. Requests run when you ask. Answers appear in large text; **Read Aloud** speaks only when you choose it, using a Windows voice installed on your PC.

In the development build, choose the **harness** (the program that runs
your assistant), **model** and **effort** above the message box. Use
**Ctrl+Shift+M** to search models or **Ctrl+Shift+E** to pick a reasoning
level when the model offers one. You can [save several agents](docs/acp.md#choose-a-harness-model-and-effort)
and switch between them here. Logos help identify programs and models.
The checkmark shows your selection. A microphone beside a model means it
advertises voice input.

New Codex configurations use **GPT-6-Luna** with **Low** effort. Your saved
model choice takes precedence. If you have Claude Code for Windows, select
**+ Claude** in the harness list to [connect it](docs/acp.md#connect-claude-code).

Ask “Where is the orange button?” for a description. To make a change,
open the model picker with **Ctrl+Shift+M**. Choose **Assistant control**
at the bottom, review the permissions and ask “Zoom in on the orange button”
or “Zoom in on the word START and make the text pink on black.”
Changing models leaves the control setting alone.

Click the microphone in Assistant or press
**Ctrl+Shift+D** to record up to 90 seconds. Stop, listen and choose **Send**.
During recording or playback, Enter in the message box stops it for review.
Try saying “Set zoom to three times.” [Voice messages](docs/acp.md#send-a-voice-message)
require an audio-capable model or agent. The same control permissions apply
to typed and spoken requests.

For a transcript, choose **Transcribe voice message** after recording or
**Transcribe video audio** in an empty chat or Assistant settings for a saved MP4, M4A or WAV.
[Audio transcription](docs/acp.md#transcribe-a-recording) sends the sound in
short sections. Video frames stay on your computer. After stopping partway
through a file, choose **Continue** to pick up from the last completed section.
For a voice message, choose **Use in message** to replace the audio attachment
with editable text. You can review the draft before sending it.

With Codex Assistant control enabled, Send lets Codex observe the current
view for that turn. With a local ACP agent, you choose when to attach a
view. Sharing OkuFlow tools also requires External MCP control and your
approval of a time-limited connection. Photos and recording have separate grants.

Choose where the requested image goes:

| Provider | What to expect |
| --- | --- |
| Codex / ChatGPT | Uses your signed-in Codex CLI and an online service. Requests can send text, voice messages and attached camera images to the provider. Access, usage limits and any charges are separate. |
| [Local agent (ACP)](docs/acp.md) | Choose a trusted, signed-in agent or adapter. It runs with your Windows permissions and can use online services. Read and Explain need an agent that accepts images. |

Check your provider's privacy terms before sending sensitive material. This also applies to transcription. The selected provider may process or retain audio remotely.

## What's next

| Work | Status |
| --- | --- |
| Ultra Clear Text: local recognition with sharp overlaid letters | Included as an experimental option; [scope and limits](docs/ultra_clear_text.md) |
| Claude for Read, Explain and Assistant | Included since 0.4.3 through a [local agent (ACP)](docs/acp.md) |
| More AMD and Intel device testing | In progress |
| Android USB camera companion | On Google Play; compatibility testing continues |
| WinGet (`OkuFlow.OkuFlow`) | [0.4.3 available](https://github.com/microsoft/winget-pkgs/tree/master/manifests/o/OkuFlow/OkuFlow/0.4.3) |

Microsoft Store submission remains future work. OkuFlow installed with its installer or WinGet checks WinGet once a day and can update itself from inside the app.

## Free and open source

OkuFlow is free under [GPL-3.0-only](LICENSE), with additional permissions for Microsoft DirectML, NVIDIA's GPU libraries on Windows and Google Play's update library in the Android app. [Commercial licensing](COMMERCIAL.md) is also available. We do not make money from OkuFlow yet. To support the project or discuss commercial use, contact [info@okuflow.com](mailto:info@okuflow.com).

Found a problem or have an idea? [Open a GitHub issue](https://github.com/Cem-Kaya/oku_flow/issues).

Developers and contributors: the complete technical README has moved to the [developer guide](docs/developer_guide.md), covering builds, runtime controls, tests and contribution terms. The [documentation index](docs/README.md) covers architecture, setup and distribution; [third-party notices](docs/THIRD_PARTY_LICENSES.md) describe dependencies and redistribution obligations.
