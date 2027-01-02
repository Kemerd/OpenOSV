# DaVinci Resolve (OpenFX)

**Status: a preview.** What has been seen inside DaVinci Resolve so far:

- **Windows** (Resolve 21, free): both effects load, and OpenOSV Source
  stitches and frames a clip. OpenOSV 360 Reframe hasn't been tried there.
- **macOS on Apple Silicon**, built from source, reported by two users: it
  works on an M4 ([#2](https://github.com/Kemerd/OpenOSV/issues/2)), and both
  effects load and run on an M5 in Resolve Free 21.2.1
  ([#18](https://github.com/Kemerd/OpenOSV/issues/18)). The second report
  found live 8K playback too slow to cut with: see [Speed](#speed) for what
  to try. Nobody on the project has a Mac, so those two reports are the whole
  picture.

Both effects pass their tests against a strict mock OpenFX host that loads
the real `OpenOSV.ofx` and drives it the way a host does (`tests/ofx`). If you
try it, especially on a Mac, please report what you see, or send a fix: see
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
| **OpenOSV 360 Reframe** | Filter | Points the Premiere effect's virtual camera into any equirectangular clip. On Windows it renders on the GPU (CUDA) when Resolve hands over CUDA images; otherwise, and on a Mac, on all CPU cores. |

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

**From source.** The bundle needs **no Adobe SDK**: every build makes it
(`OSV_BUILD_OFX`, on by default), with or without the Premiere plug-ins.

Windows (Visual Studio 2022, CMake, vcpkg; CUDA for the GPU path):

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
   switching lens or typing a Zoom behaves exactly as in Premiere.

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

A generator has no audio. Take the clip's track out with the command-line
tool and put it under the generator. A `.wav` is decoded with the encoder's
priming removed, so it starts exactly on the generator's first frame, as the
audio does in Premiere:

```powershell
osvtool extract CAM_0001.OSV --audio CAM_0001.wav
# Or the camera's AAC track as it is; if your Resolve refuses a raw .aac,
# remux it (no re-encode):
osvtool extract CAM_0001.OSV --audio CAM_0001.aac
ffmpeg -i CAM_0001.aac -c copy CAM_0001.m4a
```

Line the audio up with the generator's first frame, or with **Start Frame**
if you moved it.

### Speed

The generator stitches the whole native sphere (6000 x 3000 for 6K) for every
frame, on the GPU through the importer's own CUDA or OpenCL renderer, then
frames the view from it on the CPU. That is Premiere's default path too. For
smoother playback, try one of these:

- **cut on the camera's proxy.** Pick the `.LRF` instead of the `.OSV` in
  **OSV File**: same shot, a fraction of the pixels. Cuts and keyframes stay
  where you put them. **Start Frame** doesn't: it counts the frames of the file
  you picked, and the `.LRF` often has fewer. A 59.94 fps clip's `.LRF` runs at
  29.97, so Start Frame 600 on the `.OSV` is 300 on the `.LRF`. The **Clip** line
  shows each file's rate. **Switch back to the `.OSV` before you deliver**, and
  put its Start Frame back too. Resolve doesn't tell a plug-in which render is
  the final one, so nothing will stop you exporting the proxy;
- set **Sphere Size** to 4K or 2K while cutting;
- use Resolve's render cache. In one report (Resolve Free on a Mac,
  [#18](https://github.com/Kemerd/OpenOSV/issues/18)) **Smart** never cached the
  generator: it took **Playback > Render Cache > User**, then **Render Cache
  Color Output** on the clip;
- turn off **Seam Search** in Stitching.

Don't count on **Playback > Timeline Proxy Resolution**. In one report
(Resolve Free 21.2.1 on a Mac,
[#18](https://github.com/Kemerd/OpenOSV/issues/18)) it didn't help: at Half,
Resolve still told OpenOSV Source to render at full scale, and the whole
sphere was stitched as before.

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

On an NVIDIA machine with Resolve's GPU processing mode set to CUDA, the
filter renders on the GPU, on Resolve's own CUDA stream. Otherwise it renders
on all CPU cores.

## Reporting a problem

Please open an issue, or better, a pull request, at
<https://github.com/Kemerd/OpenOSV/issues>. That goes double for a Mac:
nobody on the project has one to test on.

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
  its context.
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

Not checked inside Resolve yet:

- **OpenOSV 360 Reframe on Windows**, on the CPU or on Resolve's CUDA images.
- **Colour management.** How a colour-managed project interprets a
  generator's output. See [Colour](#colour).
- **Playback speed inside Resolve**, on Windows.
- **macOS, by us.** Users have it running ([#2](https://github.com/Kemerd/OpenOSV/issues/2),
  [#18](https://github.com/Kemerd/OpenOSV/issues/18)); the project has no Mac
  to repeat it on. On a Mac the stitch runs on the GPU (Metal, through the
  clip engine). OpenOSV 360 Reframe renders on the CPU: Resolve hands a Mac
  plug-in Metal buffers, and a Metal path for the filter isn't written yet.

## Where the code is

| Path | What |
|---|---|
| `plugins/ofx/OfxMain.cpp` | Module exports, load / unload, DllMain |
| `plugins/ofx/OfxHost.*` | Defensive wrappers around the OpenFX suites |
| `plugins/ofx/OfxCamera.*` | The camera controls: describe, read (easing, smoothing), supervise |
| `plugins/ofx/OfxReframe.*`, `OfxRender.*`, `OfxCuda.*`, `OfxReframeKernel.cu` | The filter, its CPU loop and its CUDA launch |
| `plugins/ofx/OfxSource.*`, `OfxSourceParams.*`, `OfxFileDialog.*` | The generator, its stitch controls, the Choose File dialog |
| `plugins/importer/EngineNoDirect.cpp` | The clip engine's answer when there is no direct GPU path, which an OpenFX host never has |
| `plugins/ofx/openfx/` | OpenFX 1.5.1 headers, vendored (BSD-3-Clause) |
| `tests/ofx/` | The mock OpenFX host and the tests |
| `plugins/ofx/OfxFileDialogMac.mm` | The macOS Choose File panel |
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
