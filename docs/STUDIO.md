# OpenOSV Studio (`osvgui`)

A small desktop app in front of [`osvtool`](../README.md#the-command-line-tool):
drop `.OSV` clips or whole folders on it, pick the output, press **Start**.
It renders the queue one clip at a time with the plug-ins' own engine, so a
render is the frame Premiere shows.

![OpenOSV Studio rendering a queue](../img/osvgui.png)

## Get it

* **Windows, this fork:** build the `openosv-remix` preset
  ([`BUILDING.md`](BUILDING.md#openosv-remix-amd-and-nvidia-in-one-build)) and
  run `build\openosv-remix\bin\osvgui.exe`. The GPU choices, encoder tuning and
  hints described here are only in this build.
* **Windows, the original:** `cli\osvgui.exe` in either release zip, beside
  `osvtool.exe`. Unzip the `cli` folder somewhere permanent and double-click
  `osvgui.exe`.
* **From source:** it builds with everything else when vcpkg provides the
  `imgui` (`glfw-binding`, `opengl3-binding`) and `glfw3` ports, which
  `vcpkg.json` asks for on Windows and macOS. `OSV_BUILD_GUI=OFF` leaves it
  out. On macOS it is `build/<preset>/bin/osvgui`, started from a terminal or
  Finder; it is not an `.app` bundle yet.

It finds `osvtool` next to itself first, then on your `PATH`, and says so
when there is none.

## Use it

1. **Queue clips.** Drag `.OSV` files or folders onto the window, or use
   **Add files** / **Add folder**. Folders are searched all the way down;
   `.LRF` proxies, empty files and macOS `._` metadata twins are skipped, and
   a clip already queued is not added twice.
2. **Pick the output** on the right. Every control is an `osvtool render`
   option (table below).
3. **Check the command.** The **Command** box shows exactly what runs for
   the next clip in the queue. **Whole folder** shows the same render as a
   `for` loop over the clip's folder (cmd on Windows, sh on macOS). **Copy**
   puts either on the clipboard.
4. **Start.** Each clip shows its progress ring, frames, speed and time left;
   the footer shows the whole batch. **Pause after this clip** lets the
   current clip finish and stops there (**Resume** carries on). **Stop** ends
   the clip now and deletes its unfinished file. **Log** opens osvtool's own
   output.

While a batch runs the settings are locked: every clip in it renders the
same way. The machine is kept from sleeping, the taskbar button shows the
progress, and the window asks for attention when the batch is done.

**In the queue:** click selects, `Delete` removes, drag reorders,
double-click opens a finished render (or shows the clip), right-click has
*Show in folder*, *Open render*, *Render again*, *Move to top* and *Remove*.
`Ctrl+O` adds files, `Ctrl+Shift+O` a folder, `Ctrl+Enter` starts.

## The controls and the options they set

| Control | `osvtool render` |
|---|---|
| 360 equirect / Reframed | `--mode equirect` / `--mode reframe` |
| Size | `--size WxH`; Native leaves it out (the camera's own resolution) |
| View | `--preset crystal-ball\|asteroid\|wide\|ultra-wide\|dewarping`, or Custom: `--fov` |
| Pan / Tilt / Roll | `--yaw` / `--pitch` / `--roll` (left out at 0) |
| Colour | Auto leaves `--color` out (D-Log M comes out HDR10, SDR stays SDR); HDR10 / HLG / SDR: `--color pq\|hlg\|709` |
| HDR style | `--tone` (with Auto, HDR10, HLG) |
| SDR look | `--look dji\|standard` (with Auto, SDR) |
| Stabilisation | `--stab off\|horizon\|full\|smooth\|smooth-horizon` (Direction lock is `full`) |
| Remove sun ghosts | `--flare` / `--no-flare` |
| Use my Premiere defaults | `--use-user-defaults`, and colour, stabilisation and sun ghosts are left to the saved defaults |
| Encoder | `--codec`; Auto is the encoder the start-up test found working |
| Encoder GPU | `--encoder-gpu`; Auto leaves it out (the discrete GPU). Shown for the GPU encoders |
| Encoder tuning | FFmpeg flags for the encoder in use: [below](#encoder-tuning) |
| Quality | `--crf` (18 looks like the source) |
| Keep audio | off: `--no-audio` |
| Tag as 360 video | off: `--no-spherical-metadata` (shown when osvtool has the option; equirect only) |
| Render device (Advanced) | `--device cuda\|hip\|opencl\|cpu`; Auto leaves it out (CUDA, then AMD HIP, then OpenCL, then the CPU) |
| Compute GPU (Advanced) | `--gpu`; Auto leaves it out (the discrete GPU) |
| HW decode (Advanced) | `--hw d3d11va\|cuda\|none`; Auto leaves it out (the GPU's decoder when there is one) |
| FFmpeg (Advanced) | `--ffmpeg` |
| Destination, File name | `--out`: next to each clip or in one folder; `{name}`, `{mode}`, `{preset}`, `{size}`; `.mp4` when there is no extension |
| Extra arguments (Advanced) | appended to every command |

**Rest the pointer on any setting** for what it does and what to choose. A
render device your `osvtool` was built without is marked *not in this
osvtool*: picking it makes renders stop with an error, not quietly use another
one.

Every render gets `--all` unless the extra arguments pick frames
themselves (`--range 0-299`, `--frame`). An option in the extra arguments
replaces the same option from the controls (either spelling, so
`--no-flare` there beats the switch), because osvtool refuses an option
given twice. Two clips that would write the same file in one batch get
` (2)`, ` (3)` added instead of overwriting each other. **Skip clips already
rendered** passes over a clip whose output is already there.

## FFmpeg and the encoder

Video goes out through FFmpeg, as with the command line. The app looks for
it where osvtool does (the FFmpeg you chose, `OSV_FFMPEG_EXE`, `PATH`) and in
the usual install places (winget, Scoop, Chocolatey, `C:\ffmpeg\bin`;
Homebrew and MacPorts on macOS), passing `--ffmpeg` when it is somewhere
osvtool would not look. Missing, it shows a banner with a download link and
a **Locate** button.

**Auto** picks the encoder by trying them: one tiny 10-bit test encode each
with `hevc_nvenc`, `hevc_amf`, `hevc_qsv`, `hevc_videotoolbox`, then
`libx265`, with the options osvtool uses, and the first that works wins.
The answer is remembered until the ffmpeg file changes.

## Encoder tuning

The drawer under **Quality** holds the settings of the encoder in use. The
defaults are a good final export; **Reset** brings them back.

| Drawer | Settings |
|---|---|
| **NVIDIA NVENC** | Preset, Tune, Rate control (with Target, Max and Buffer), Multipass, Split-frame encode, Lookahead, Spatial and Temporal AQ, B-frames, B-ref mode, GOP length |
| **AMD AMF** | Quality preset, Usage, Rate control (with Target, Max and Buffer), VBAQ, High-motion boost, Pre-encode, Pre-analysis, GOP length, B-frames |
| **Intel QSV** | Preset, Rate control (with Target, Max and Buffer), Extended BRC and its lookahead, Low-power mode, GOP length, B-frames, Async depth and more |
| **Software x265** | Preset, Tune, Rate control (with Target, Max and Buffer), AQ mode and strength, SAO, Strong intra smoothing, GOP length, B-frames, x265 params |

**Extra flags**, in every drawer, adds FFmpeg options of your own at the end.

**Only what your card can do is offered.** At start-up, and when you change the
encoder or its GPU, the app tries the 10-bit HEVC features on the card. It hides
the ones that fail, lists them at the bottom of the drawer, and moves a saved
setting your card can't use to one it can.

Worth knowing:

* **Split-frame encode** on *Forced* is the biggest speed-up on an NVIDIA card
  with two or more encoders (RTX 4070 Ti and up). Leave it on *Auto* with one.
* **A bitrate ceiling for VR headsets:** set **Max** to 150-200 Mbps and leave
  **Target** at 0. The Quality slider still sets the quality.
* **AMF on RX 6000 cards** ignores bitrate limits in QVBR and HQVBR, so those are
  hidden there. Use *VBR Peak*, and set a **Target**: at 0, FFmpeg's own default
  is low.
* **Tune UHQ** needs an RTX 40 or 50 card and a lot of video memory at 8K. See
  [Lookahead and video memory](OSVTOOL.md#lookahead-and-video-memory).

The settings reach `osvtool` as environment variables (`OPENOSV_NVENC_EXTRA` and
so on: [`OSVTOOL.md`](OSVTOOL.md#tuning-the-encoder)). The **Command** box puts
them in front of the command, so a copied command does the same render. On
Windows that's `cmd` syntax: paste it into Command Prompt, not PowerShell.

## Where things are kept

Everything you set, the window's place and the last command line:

* Windows: `%APPDATA%\OpenOSV\osvgui.json`
* macOS: `~/Library/Application Support/OpenOSV/osvgui.json`
* `OPENOSV_GUI_SETTINGS` names another file.

Saved a moment after each change and on exit; a damaged file is replaced
by the defaults, never trusted.

## Command line

```text
osvgui [files or folders...] [--start] [--screenshot out.png] [--screenshot-delay seconds]
```

Paths are queued as if dropped. `--start` starts the batch once they are
queued. `--screenshot` saves one frame of the settled window as a PNG and
quits (documentation, visual checks); `--screenshot-delay` waits that much
longer first.
