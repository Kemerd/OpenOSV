# AMD Radeon GPUs (HIP)

The OpenOSV Remix fork renders on AMD Radeon cards with AMD's own HIP
runtime: the stitch, the reframe, the optical flow, the seam analysis and the
sun ghost removal. The original OpenOSV uses OpenCL on AMD, which still works
and is what `osvtool` falls back to.

Developed on a Radeon RX 6700S (`gfx1032`) with HIP SDK 6.4.2 on Windows. The
presets also build for the other RDNA 1 to RDNA 4 GPUs, but those haven't been
tried.

## Which build

| Preset | GPU backends | Builds | Use it for |
|---|---|---|---|
| **`openosv-remix`** | CUDA + HIP + OpenCL | `osvtool`, OpenOSV Studio, the Resolve / VEGAS bundle | One build for AMD, NVIDIA and laptops with both |
| `windows-msvc-hip-release` | HIP + OpenCL | `osvtool` | AMD only, with no CUDA toolkit needed |

The `openosv-remix` build starts on a PC with no AMD runtime or no NVIDIA
driver: it only loads `amdhip64_6.dll` and `nvcuda.dll` when they're there.

## What you need to build

1. **Visual Studio 2022** (or its Build Tools) with *Desktop development with
   C++*.
2. **CMake 3.28+** and **Ninja**. Visual Studio installs both.
3. **vcpkg**, with `VCPKG_ROOT` pointing at it.
4. **AMD HIP SDK 6.4** at `C:\Program Files\AMD\ROCm\6.4`.
5. For `openosv-remix`, the **CUDA Toolkit** as well (12.8+), even on an AMD PC.

To *run* a build you need the AMD HIP runtime, `amdhip64_6.dll`, but not the
SDK.

## Build

Everything, from a Visual Studio x64 prompt or through `scripts\vsdev.cmd`:

```powershell
$env:VCPKG_ROOT = "C:\vcpkg"
scripts\vsdev.cmd cmake --preset openosv-remix
scripts\vsdev.cmd cmake --build --preset openosv-remix
```

[`BUILDING.md`](BUILDING.md#openosv-remix-amd-and-nvidia-in-one-build) has the
Resolve install and the tests, and what to set if `vsdev.cmd`
[doesn't find the Build Tools](BUILDING.md#configure-build-test).

AMD only, `osvtool` alone. This script checks the tools are there, builds for
one GPU, then runs `--version` and `selfcheck`, and stops with an error if
either fails:

```powershell
.\scripts\build_amd.ps1 -HipRoot "C:\Program Files\AMD\ROCm\6.4" -HipArch gfx1032
```

| CMake variable | Default | Meaning |
|---|---|---|
| `OSV_ENABLE_HIP` | `OFF` (the two presets above set it `ON`) | Build the HIP backend |
| `OSV_HIP_ROOT` | found through `HIP_PATH`, `ROCM_PATH`, then the usual folders | The HIP SDK |
| `OSV_HIP_ARCHITECTURES` | `gfx1032`; the presets list 17, `gfx1010` to `gfx1201` | The GPUs to compile for. One is much quicker to build |

## Use

HIP is picked by itself when there's no NVIDIA card. To ask for the whole AMD
path, decoder and encoder included:

```powershell
osvtool render clip.OSV --all --device hip --hw d3d11va --codec hevc_amf `
  --mode equirect --size 3840x1920 --color 709 --out clip_360.mp4
```

On a laptop with an integrated and a discrete GPU, rendering, decoding and
encoding all pick the discrete one. `--gpu` and `--encoder-gpu` override that:
see [Choosing the GPU](OSVTOOL.md#choosing-the-gpu).

**In OpenOSV Studio,** pick the card under **Advanced > Render device** and
**Compute GPU**. The **AMD AMF tuning** drawer hides what your card can't do in
10-bit: see [`STUDIO.md`](STUDIO.md#encoder-tuning).

**In DaVinci Resolve,** OpenOSV Source stitches with HIP and OpenOSV 360
Reframe runs in Resolve's OpenCL pipeline: see [`RESOLVE.md`](RESOLVE.md#speed).

## Checking it

```powershell
osvtool --version      # the "hip" line names your card
osvtool selfcheck
```

`selfcheck` renders a synthetic frame on every GPU backend and compares it with
the CPU's:

* **Stitch:** at least 60 dB PSNR. It's normally above 120 dB, because the HIP
  kernels are compiled without fused multiply-add or fast maths.
* **Optical flow:** within 0.0001 px of the CPU, with the same consistency mask.
* **Band and flare analysis:** the kernels load and run.

On a PC without AMD's runtime the HIP check says `[SKIP]`, and `--version` says
`hip: unavailable`. Neither is an error.

## Where the code is

| Path | What |
|---|---|
| `cmake/OsvHip.cmake` | Finds the SDK and compiles `.hip` files with AMD's Clang |
| `src/osv/render/hip/HipRenderer.cpp`, `HipKernel.hip` | The renderer, over the shared `osv_kernel.h` |
| `src/osv/render/hip/HipDis*`, `HipAnalysis*`, `HipBandKernel.hip`, `FlareHip*` | Optical flow, seam bands, sun ghosts |
| `tools/osvtool/HipDelayLoad.cpp` | Lets a HIP build start without AMD's runtime |
