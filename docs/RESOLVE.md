# DaVinci Resolve (OpenFX)

**Status: a preview.** OpenOSV Source has been used inside Resolve 21 (free)
and Resolve 21.2.2 on Windows. OpenOSV 360 Reframe loads there but
hasn't been tried in a real edit yet. On macOS,
[one user](https://github.com/Kemerd/OpenOSV/issues/2) has the plug-ins
working on an M4. Both effects pass their tests
against a strict mock OpenFX host that loads the real `OpenOSV.ofx` and
drives it the way a host does (`tests/ofx`). If you try it, especially on a
Mac, please report what you see, or send a fix: see
[Reporting a problem](#reporting-a-problem).

`OpenOSV.ofx.bundle` holds two OpenFX effects, both in the **OpenOSV**
group: the generator under **Open FX > Generators**, the filter under
**Open FX > Filters**. Resolve's search box looks only inside the category
selected on its left, so select **Open FX** first and search for `OpenOSV`.
The filter is Premiere's Open 360 Reframe, named **OpenOSV 360 Reframe** here
so that one search finds both:

| Effect | Kind | What it does |
|---|---|---|
| **OpenOSV Source** | Generator | Opens a DJI Osmo 360 `.OSV` (or its `.LRF` proxy) and stitches it with the Premiere importer's engine. It outputs either a reframed view or the whole 360 sphere. |
| **OpenOSV 360 Reframe** | Filter | Points the Premiere effect's virtual camera into any equirectangular clip. On Windows it renders on the GPU when Resolve hands over CUDA images (NVIDIA) or OpenCL ones (AMD, Intel); otherwise, and on a Mac, on all CPU cores. |

Both effects compile the Premiere plug-ins' own source files, not a port of
them:

- the importer's clip engine: stitch, seam, parallax, sky seam fix, lens
  shading, sun ghosts, stabilisation, colour;
- the reframe effect's camera: DJI and Classic lenses, presets, Keyframe
  Easing;
- the Source Settings mapping.

So a clip stitched and framed in Resolve is the clip Premiere shows. The
tests check this frame for frame.

## Install

Resolve only looks for plug-ins when it starts, so close it first.

**From the release** (0.2.0 and later): download
`OpenOSV-x.y.z-resolve-windows-x64.zip`, unzip it and double-click
**`Install.cmd`**. It asks for admin rights once. **`Uninstall.cmd`** takes
the plug-ins out again. The Premiere Pro plug-ins are the other download;
the two install independently.

The release is the original OpenOSV's. The viewer controls and the AMD support
described here are only in this fork, so build it from source.

**From source.** The bundle needs **no Adobe SDK**: every build makes it
(`OSV_BUILD_OFX`, on by default), with or without the Premiere plug-ins.

OpenOSV Remix on Windows, for NVIDIA and AMD
([what it needs](BUILDING.md#openosv-remix-amd-and-nvidia-in-one-build)):

```powershell
$env:VCPKG_ROOT = "C:\vcpkg"
scripts\vsdev.cmd cmake --preset openosv-remix
scripts\vsdev.cmd cmake --build --preset openosv-remix
scripts\vsdev.cmd cmake --build build\openosv-remix --target OpenOSVBundleTool
scripts\install_ofx.ps1 -StageDir build\openosv-remix\plugins\ofx\OpenOSV.ofx.bundle
```

Windows, without AMD's HIP (Visual Studio 2022, CMake, vcpkg; CUDA for the GPU
path):

```powershell
$env:VCPKG_ROOT = "C:\vcpkg"
cmake --preset windows-msvc-cuda-release
cmake --build --preset windows-msvc-cuda-release
scripts\install_ofx.ps1            # into C:\Program Files\Common Files\OFX\Plugins
```

macOS on Apple Silicon (Xcode command line tools, CMake, Ninja, vcpkg; see
[`BUILDING_MAC.md`](BUILDING_MAC.md)):

```sh
export VCPKG_ROOT=~/vcpkg
cmake --preset macos-release
cmake --build --preset macos-release
scripts/install_ofx.sh             # into /Library/OFX/Plugins
```

`-Uninstall` / `--uninstall` removes it again. The bundle is self-contained.
On Windows, its FFmpeg, OpenCL, fmt and spdlog DLLs sit in
`Contents\Libraries\Win64` (with `osvtool.exe`), beside `Contents\Win64`
where `OpenOSV.ofx` lives alone, and the module loads them from there, never
from Resolve's own folder. The split is for VEGAS Pro, whose plug-in scan
loads every DLL it finds under `Contents\Win64`. On a Mac, FFmpeg is embedded in `Contents/Frameworks` under
OpenOSV-prefixed names, and the installer clears the download quarantine and
signs the bundle ad hoc. To install by hand, copy the whole
`OpenOSV.ofx.bundle` folder from `<build>/plugins/ofx/` into the OpenFX
folder.

Third-party OpenFX plug-ins run in the free version of Resolve as well as in
Studio.

## Editing an .OSV clip in Resolve

Resolve can't open `.OSV` files, so the clip comes in through the generator.

1. Drag **OpenOSV Source** from the Effects Library onto the timeline.
2. In the Inspector, click **Choose .OSV File...** and pick the clip.
   Resolve's own file field has no Browse button. Pasting a path works too,
   quotes and all.
3. **Clip** now shows the clip's length (for example
   `K6 - 1234 frames at 59.940 fps (20.59 s)`). Trim the generator to that
   length: OpenFX gives a generator no way to tell Resolve how long it is.
   Past the end of the clip the generator renders transparent black.
4. Frame the shot with the **Camera** controls. They are OpenOSV 360 Reframe's
   controls: Preset, Lens, Pan / Tilt / Roll, FOV, Correction Angle and Zoom
   (DJI lens), Classic FOV / Distortion (Classic lens), Keyframe Easing and
   Smooth Keyframes. They keyframe in the Inspector. Choosing a preset,
   switching lens or typing a Zoom behaves exactly as in Premiere. Or
   [drag the picture](#aiming-in-the-viewer).

### Aiming in the viewer

Both effects have the Premiere effect's on-screen controls. Select the clip,
then choose **Open FX Overlay** in the menu at the viewer's lower left. A
crosshair, two side arcs and four corner grips appear, and the one under the
pointer turns amber.

| Drag | Does |
|---|---|
| The open picture | **Pan and tilt**: the scene follows the pointer |
| `Shift` + the picture | Pan or tilt only, whichever way you move first |
| A side arc, or `Alt` + the picture | **Roll** |
| A corner grip, or `Ctrl` + the picture | **Zoom**: down is wider, up is tighter |

* **`Shift`, `Ctrl` and `Alt`** can be pressed or let go mid-drag on the open
  picture. If Resolve keeps one for itself, use the arcs and grips.
* **Zoom on the DJI lens** moves FOV and Correction Angle together, as DJI
  Studio does. On the Classic lens it moves the FOV alone.
* **Keyframes:** a drag adds a keyframe only to a control that already has one.
  Otherwise it changes the whole clip. To animate a move, first set a keyframe
  in the Inspector on each control you want to move.
* **Undo:** each drag is one step.
* **OpenOSV Source** shows the overlay in **Reframed view** only; 360 equirect
  has no camera to aim.
* **The numbers:** a read-out of the angles appears where the host has OpenFX
  1.5's drawing suite. Resolve 21.2.2 reports OpenFX 1.4, so expect the handles
  without it there. The Inspector always has the values.

**Output**

- **Reframed view** (the default) renders the camera's view straight from the
  clip's native sphere, at the timeline's size.
- **360 equirect** renders the whole sphere at the timeline's size. Use it
  for a 2:1 timeline, a 360 export, or to feed **OpenOSV 360 Reframe** yourself.

**Start Frame** slides the clip under the generator: the clip frame shown on
the generator's first frame. It counts the clip's own frames.

### Colour

**Colour Output** defaults to **Rec. 709** (with DJI's look). A generator
can't tag its pixels with a colour space the way Premiere's importer does,
and a new Resolve project's timeline is Rec. 709 Gamma 2.4, so Rec. 709 looks
right straight away. For the other outputs:

- **BT.2100 PQ / HLG**: use these in HDR or colour-managed projects whose
  timeline colour space matches. **Transfer Function (HDR)**, right under
  Colour Output, picks how D-Log M becomes HDR light: ACES 2 Bright (the
  default, good for outdoor), ACES 2 Detailed (good for indoor), BT.2408
  Deep Blacks Natural or Punchy, or BT.2408 Neutral (the rendering of 0.2.0).
  Hover it for the hint; `docs/COLOR.md` has the details.
- **D-Log M (no transform)**: gives you the camera's log to grade yourself,
  for example with a LUT from the zip's `LUTs` folder
  (`LUTs\Rec709\DJI_Osmo_DLogM_to_Rec709_DJI_Look.cube` for a Rec. 709
  timeline, `LUTs\Rec2100_PQ\...` or `LUTs\Rec2100_HLG\...` for HDR; its
  `README.txt` says which) or DJI's own LUT.

The stitching controls (Seam Search, Sky Seam Fix, Lens Shading, Parallax
Grid, Lens Alignment, Scene Light, Lens Focal and the rest) are Premiere's
Source Settings, with the same defaults and meanings. **Scene Light** (Auto,
Day, Night) reads the camera's exposure and the sky; Night calms the seam's
colour matching for dark skies and street lights. **Lens Focal** (Auto,
Camera, Calibration) is there for a recording mode Auto gets wrong: change it
only if the seam doubles straight lines. The one exception is **Sphere Size** (Premiere's
"Output Size"): the size of the sphere the camera looks into in Reframed view.

### Audio

A generator has no audio, so the sound goes on the timeline as a file of its
own:

1. In OpenOSV Source, click **Save Audio...**. It suggests the clip's name and
   folder.
2. Drag the file onto an audio track, starting on the generator's first frame,
   or with **Start Frame** if you moved it.
3. Select both and choose **Clip > Link Clips**, so they move together.

**It saves an `.m4a` by default**, for these reasons:

- **Nothing is lost.** It's the sound the camera recorded, copied rather than
  converted.
- **It's in sync.** Some AAC files start with a few milliseconds of padding,
  which can make a copy play late. The Osmo 360 clips we checked have none, and
  if a clip does declare some, the copy keeps that note for the player.
- **It's small and quick.** It takes about 2.4 MB a minute and about a second to
  save, even from a long clip.

Choose **WAV** in the same window if a program won't open the `.m4a`. It's the
same sound with the same timing, decoded to 32-bit float, so it's about ten times
larger and sounds no better. Resolve waits while it's written, which can take
several seconds for a long clip.

From the command line, the file's ending picks the format:

```powershell
osvtool extract CAM_0001.OSV --audio CAM_0001.m4a
```

### One timeline per clip

A generator has no length or sound of its own, so cutting it up on the main
timeline takes care. It's easier to give each `.OSV` its own timeline and edit
with those: each then behaves like a normal clip, with its sound attached.

1. **Make a template.** Create a timeline at the clip's own frame rate. Resolve
   won't change it once there's something on the timeline, so untick **Use
   Project Settings** and set it on the **Format** tab. `osvtool probe` and the
   generator's **Clip** line both show the rate.
2. **Fill it:** OpenOSV Source on a video track, its audio underneath from the
   same frame, and your colour and stabilisation settings.
3. **Duplicate it for each clip.** In the copy, choose the new `.OSV`, swap the
   audio, and trim the generator to the new length.
4. **Edit with the timelines.** Drag them from the Media Pool into your main
   timeline and cut them there. To reframe a shot, open its own timeline.

* The same clip used twice shares one framing. Duplicate its timeline for a
  second angle.
* Don't move or rename an `.OSV` afterwards: the generator holds its path.
* If you lower **Sphere Size** to cut faster, set it back before exporting.

### Stabilisation

It uses the camera's gyro, which only the `.OSV` holds. **OpenOSV Source** can
change it at any time. A stitched MP4 no longer has the gyro data, so set
`--stab` (or Studio's **Stabilisation**) *when you render* a file for OpenOSV
360 Reframe.

### Speed

In **Reframed view**, OpenOSV Source stitches only the pixels the camera sees,
straight from the two fisheyes. A 1080p view is 2 megapixels, not the 29.5 of an
8K sphere.

| GPU | OpenOSV Source | OpenOSV 360 Reframe |
|---|---|---|
| **NVIDIA** | Decode, stitch and framing in video memory. The view goes straight into Resolve's CUDA image when Resolve gives it one, else it's downloaded once | On Resolve's own CUDA stream |
| **AMD** | HIP, or OpenCL without AMD's runtime, decoding the next frame while this one renders | In Resolve's OpenCL pipeline |
| **None** | All CPU cores | All CPU cores |

For smoother playback, try one of these:

- set **Sphere Size** to 4K or 2K while cutting;
- use Resolve's proxy / render cache;
- turn off **Seam Search** in Stitching;
- close other programs that use video memory. When too little is free, the clip
  is decoded on the CPU, and the log says `VRAM budget of ... is smaller than one
  frame pair`.

Two environment variables, set before Resolve starts, help track down a
problem. `OPENOSV_OFX_DIRECT=0` frames the view out of the whole stitched sphere.
`OPENOSV_OFX_GPU=0` turns off the plug-in's own GPU path for the images Resolve
hands over in system memory.

## Reframing other 360 footage

**OpenOSV 360 Reframe** treats the whole image it is given as the sphere. On the
Edit page Resolve scales every clip to the timeline before any effect sees
it. So a 2:1 equirect on a 16:9 timeline must be **stretched** to fill the
frame, not letterboxed:

- per project: **Project Settings > Image Scaling > Mismatched resolution
  files: Stretch frame to all corners**;
- or per clip: **Inspector > Retime and Scaling > Scaling: Stretch**.

Stretching distorts nothing that matters: the effect maps the sphere by
position across the frame, not by pixel aspect. It does cost resolution,
because the sphere is squeezed to the timeline's size first. For `.OSV`
clips, use **OpenOSV Source** in Reframed view instead: it frames the view
from the clip's native sphere with no squeeze.

The filter follows Resolve's GPU processing mode: CUDA on NVIDIA, OpenCL on
AMD and Intel, both without the picture leaving video memory. Otherwise it
renders on all CPU cores.

## Reporting a problem

Please open an issue, or better, a pull request, at
<https://github.com/Kemerd/OpenOSV/issues>. That goes double for a Mac:
nobody on the project has one to test on. If you use this fork, say so, and
check whether the original does it too: AMD HIP, the viewer controls and
OpenCL in the filter are this fork's.

Everything the plug-ins do is logged to
`%LOCALAPPDATA%\OpenOSV\OpenOSVOfx.log`. Set `OSV_PLUGIN_LOG_LEVEL=debug`
before starting Resolve for more detail. The first frame of every OpenOSV
Source logs the time Resolve asked for, the generator's frame range, both
frame rates and the clip frame it chose. If the generator shows the wrong
part of the clip, that line is what we need.

## What is tested, and what isn't

The following is checked by `tests/ofx` on every build:

- Plug-in list, identifiers, descriptors, contexts, clips and every
  parameter. That covers ranges and display ranges (Resolve clamps a double
  that lacks either), defaults and popup items.
- Every reframe, compared pixel for pixel with the Premiere effect's own CPU
  render of the same picture and controls: default view, moved DJI camera,
  Classic lens, Keyframe Easing, Smooth Keyframes, render windows. Also
  checked with top-down, bottom-up and padded image layouts, and that up is
  up.
- The supervised controls: presets, lens switch, Zoom, keyed controls, and
  that the plug-in's own writes are ignored.
- The CUDA path on a CUDA device, against the CPU path: on the host's
  stream; with no stream; with no context current; after the host recreates
  its context. For OpenOSV Source too: 360 equirect, the direct view and the
  view through the sphere.
- The filter's OpenCL path, with buffers and with images, against the CPU path.
- The viewer controls: pan and tilt, roll, zoom, the read-out, and that they
  step aside in 360 equirect and aren't offered to VEGAS.
- On the sample clip:
  - the generator's sphere is the importer's stitch, with Start Frame
    working;
  - the generator's reframed view is bit for bit Premiere's two-step view of
    the same frame;
  - a render leaves the host's CUDA context current.
- A missing file or a non-OSV file: transparent output and one message, not
  one per frame.

The macOS build of the bundle compiles and runs these tests on GitHub's
Apple Silicon runners (`.github/workflows/macos.yml`), except the [cuda] and
[sample] ones.

Seen in DaVinci Resolve 21 (free) on Windows:

- **The time Resolve gives a generator**, which neither the OpenFX standard
  nor Blackmagic documents: timeline frames counted from the generator's own
  first frame, with an output frame range of [0, length - 1] at the
  timeline's rate. A 5-second generator on a 24 fps timeline logged
  `time 35, output range known [0, 119], host fps 24`. The generator
  converts through seconds, so any timeline rate works with any clip rate.
  It still logs what it saw on its first frame.
- **The output format.** Resolve labels a generator's output image
  `OfxImageComponentNone` unless the generator states a format in its clip
  preferences. OpenOSV Source states 32-bit float RGBA.
- **The Inspector** shows one lens's controls at a time
  (`kOfxParamPropSecret`, with `kOfxParamPropEnabled` as a fallback).

Seen in Resolve 21.2.2 on Windows with an RTX 4070 Ti, in the plug-in's log:
OpenOSV Source on `.OSV` and `.LRF` clips at timeline rates of 50 and 60,
rendered on the plug-in's own CUDA path. Resolve reports OpenFX 1.4 with
overlays and CUDA rendering supported.

Not checked inside Resolve yet:

- **OpenOSV 360 Reframe** in a real edit, on any of its paths.
- **Colour management.** How a colour-managed project interprets a
  generator's output. See [Colour](#colour).
- **Playback speed inside Resolve.**
- **Save Audio on macOS.** The panel hasn't been built or tried. On Windows the
  button works in Resolve.
- **macOS, by the project.** The bundle builds and passes its tests on a Mac,
  and one user has it working in Resolve on an M4. On a Mac the stitch
  runs on the GPU (Metal, through the clip engine). OpenOSV 360 Reframe renders
  on the CPU: Resolve hands a Mac plug-in Metal buffers, and a Metal path for
  the filter isn't written yet.

## Where the code is

| Path | What |
|---|---|
| `plugins/ofx/OfxMain.cpp` | Module exports, load / unload, DllMain |
| `plugins/ofx/OfxHost.*` | Defensive wrappers around the OpenFX suites |
| `plugins/ofx/OfxCamera.*` | The camera controls: describe, read (easing, smoothing), supervise |
| `plugins/ofx/OfxReframe.*`, `OfxRender.*`, `OfxCuda.*`, `OfxOpenCl.*`, `OfxReframeKernel.cu` | The filter, its CPU loop and its CUDA and OpenCL launches |
| `plugins/ofx/OfxInteract.*` | The viewer controls, over `plugins/reframe/ReframeUi.*`, which Premiere's use too |
| `plugins/ofx/OfxGpuView.*`, `OfxGpuPipeline.*` | The generator's own GPU path |
| `plugins/ofx/OfxSource.*`, `OfxSourceParams.*`, `OfxFileDialog.*` | The generator, its stitch controls, the Choose File and Save Audio dialogs |
| `plugins/importer/AudioExport.*` | Saves a clip's sound as `.m4a` or `.wav`, for Save Audio and `osvtool` |
| `plugins/importer/EngineNoDirect.cpp` | The clip engine's answer when there is no direct GPU path, which an OpenFX host never has |
| `plugins/ofx/openfx/` | OpenFX 1.5.1 headers, vendored (BSD-3-Clause) |
| `tests/ofx/` | The mock OpenFX host and the tests |
| `plugins/ofx/OfxFileDialogMac.mm` | The macOS Choose File and Save Audio panels |
| `scripts/install_ofx.ps1`, `scripts/install_ofx.sh` | Install / uninstall (Windows / macOS) |

The module compiles the Premiere plug-ins' host-independent sources, but no
Adobe header: the clip engine is built with
`OSV_CLIP_ENGINE_WITHOUT_PREMIERE`, which leaves out its one Premiere-only
log detail. Premiere's direct GPU path (`Engine.cpp`) is replaced by
`EngineNoDirect.cpp`, which answers that there is none.

## Trademarks

DaVinci Resolve is a trademark of Blackmagic Design Pty. Ltd. OpenOSV is not
affiliated with, endorsed by or sponsored by Blackmagic Design; the name is
used only to say what these plug-ins work with. Report problems with them to
OpenOSV, not to Blackmagic Design. See [`LEGAL.md`](LEGAL.md).
