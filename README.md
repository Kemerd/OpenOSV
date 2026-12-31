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

## Speed on AMD

Radeon RX 6700S, 8K clips, HIP with hardware decoding and `hevc_amf`:

| Clip | Before | After | Gain |
|---|---|---|---|
| 1 | 10.8 fps (93 ms per frame) | 13.3 fps (75 ms) | 24% |
| 2 | 10.3 fps (97 ms per frame) | 12.3 fps (81 ms) | 20% |

Both columns are the remix, before and after it began measuring seams ahead. The
picture is bit-identical. The fps figures are worked out from the time per frame.
NVIDIA figures are in [`docs/OSVTOOL.md`](docs/OSVTOOL.md#speed).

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
