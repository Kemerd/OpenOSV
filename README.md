# OpenOSV Remix

A fork of [OpenOSV](https://github.com/Kemerd/OpenOSV) 0.6.5, the free, open-source
stitcher and reframer for DJI Osmo 360 footage. The remix makes it run natively
on AMD graphics cards, export faster, and aim the camera by dragging the picture
in DaVinci Resolve.

This page covers only what's different. For what OpenOSV is, tutorials and every
control, read the
[original's README](https://github.com/Kemerd/OpenOSV/blob/v0.6.5/README.md).

## Original and remix compared

| | OpenOSV 0.6.5 | OpenOSV Remix |
|---|---|---|
| **AMD cards** | OpenCL | AMD's own HIP runtime for stitching, optical flow, seam analysis and sun ghost removal, with OpenCL as the fallback |
| **AMD and NVIDIA** | CUDA and OpenCL | CUDA, HIP and OpenCL in one build, which also suits laptops with both |
| **Frames sent to the encoder** | 16-bit RGB, through `ffmpeg.exe` | NVIDIA: straight from video memory to NVENC. AMD: packed to 10-bit on the GPU, then `ffmpeg.exe` |
| **Seam measurement** | Every 8th frame waits for it | Measured ahead while the current frames render, on NVIDIA and AMD with hardware decoding |
| **Aiming in Resolve** | Inspector sliders | Drag the picture in the viewer to pan, tilt, roll and zoom, or use the sliders |
| **OpenOSV Source in Resolve on AMD** | Stitches the whole sphere, then frames the view on the CPU | Stitches only the view you see, on the GPU |
| **OpenOSV 360 Reframe in Resolve on AMD** | CPU | GPU, through OpenCL |
| **More than one GPU** | You can pick the OpenCL card | The discrete card by default, or pick the rendering and encoding GPUs yourself |
| **OpenOSV Studio** | One quality slider | Tuning for NVENC, AMF, Quick Sync and x265, showing only what your card supports |

The [changelog](CHANGELOG.md) has the full list, fixes included.

## Speed

### NVIDIA: original against remix

GeForce RTX 4070 Ti, Osmo 360 clips exported to 8K (7680 x 3840) 10-bit HDR with
`hevc_nvenc`. This is the speed once an export is under way, without start-up:

| Export | Clip 1 (50 fps) | Clip 2 (30 fps) |
|---|---|---|
| OpenOSV 0.6.5 | 3.5 fps | 3.2 fps |
| **Remix, default settings** | **11.5 fps** (3.3x) | **10.4 fps** (3.2x) |
| Remix, encoder set like the original's | 30.9 fps (8.8x) | 12.8 fps (4.0x) |
| Remix, fast encoder settings | 47.4 fps (13.6x) | 12.5 fps (3.9x) |

* **Like for like is the third row.** The remix's defaults use a slower NVENC
  preset than the original's.
* **Start-up** adds a few seconds to every export. A 300-frame one, start to
  finish, is 2.8x and 2.7x as fast as the original at default settings.
* **It depends on the footage.** Some shots, like clip 2's, take longer to
  stitch, and there a faster encoder doesn't help.

[Settings, method and whole-export times](docs/OSVTOOL.md#speed).

### AMD: original against remix

Radeon RX 6700S laptop, 300 frames of a 50 fps clip exported to 8K 10-bit HDR
with `hevc_amf`, timed from start to finish:

| Export | Speed |
|---|---|
| OpenOSV 0.6.5 (OpenCL) | 0.74 fps |
| Remix with OpenCL | 0.88 fps (1.2x) |
| **Remix with HIP, the default** | **9.1 fps** (12x) |

That's one run on one clip. The laptop also has an integrated GPU: the original
encoded on that one, while the remix used the Radeon for everything. It explains
little of the gap, as the OpenCL row shows.

The latest step was measuring seams ahead, which left the picture bit-identical.
Remix before and after it, once under way:

| Clip | Before | After | Gain |
|---|---|---|---|
| 1 | 10.8 fps | 13.4 fps | 24% |
| 2 | 10.3 fps | 12.3 fps | 20% |

[Every step, with its settings](docs/OSVTOOL.md#rx-6700s-against-the-original).
Playback and export speed inside DaVinci Resolve haven't been measured.

## Get it

There's no download yet, so build it from source. The original's release zips
don't include any of these changes. On Windows you need Visual Studio 2022,
CMake 3.28+, vcpkg, CUDA 12.8+ **and** the AMD HIP SDK 6.4, whichever card you
have:

```powershell
$env:VCPKG_ROOT = "C:\vcpkg"
scripts\vsdev.cmd cmake --preset openosv-remix
scripts\vsdev.cmd cmake --build --preset openosv-remix
```

`osvtool.exe` and OpenOSV Studio (`osvgui.exe`) end up in
`build\openosv-remix\bin`. To install the Resolve plug-ins, close Resolve and run:

```powershell
scripts\vsdev.cmd cmake --build build\openosv-remix --target OpenOSVBundleTool
scripts\install_ofx.ps1 -StageDir build\openosv-remix\plugins\ofx\OpenOSV.ofx.bundle
```

Missing one of the SDKs, or `vsdev.cmd` can't find Visual Studio? See
[`docs/BUILDING.md`](docs/BUILDING.md#openosv-remix-amd-and-nvidia-in-one-build).

## Guides to the new parts

* [AMD cards](docs/AMD_BUILD.md)
* [Choosing GPUs, encoder tuning and speed](docs/OSVTOOL.md)
* [DaVinci Resolve](docs/RESOLVE.md), including [aiming in the viewer](docs/RESOLVE.md#aiming-in-the-viewer)
* [OpenOSV Studio](docs/STUDIO.md)

## What's been tested

The remix was developed on a Radeon RX 6700S and a GeForce RTX 4070 Ti, on
Windows. Other AMD cards from RDNA 1 to RDNA 4 are built for but untested.
OpenOSV 360 Reframe hasn't been tried in a real Resolve edit yet.

## Licence and credits

OpenOSV is by [Kemerd](https://github.com/Kemerd/OpenOSV) and its contributors.
The remix keeps its Apache-2.0 licence: see [`LICENSE`](LICENSE) and
[`NOTICE`](NOTICE).

This is an independent project, not affiliated with or endorsed by DJI, Adobe,
Blackmagic Design, AMD, NVIDIA or the owners of VEGAS Pro. Trademarks belong to
their owners, as listed in [`docs/LEGAL.md`](docs/LEGAL.md).
