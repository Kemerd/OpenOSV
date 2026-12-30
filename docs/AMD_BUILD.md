# Building OpenOSV for AMD Radeon GPUs (Windows MSVC x64)

OpenOSV supports two AMD GPU acceleration paths for `osvtool.exe` so both **GPU stitching/reframing** and **GPU DIS optical-flow + band/flare analyses** run on AMD Radeon hardware (e.g. Radeon RX 6700S / `gfx1032` with AMD HIP SDK 6.4.2):

- **Option B (Recommended) — Native AMD HIP (`windows-msvc-hip-release`)**:
  Compiles the native `osv_render_hip` backend directly to AMDGPU ISA (`--offload-arch=gfx1032`) using `C:\Program Files\AMD\ROCm\6.4\bin\clang++.exe`, linking against `amdhip64.lib`. No CUDA Toolkit and no ZLUDA translation layer required.
- **Option A — ZLUDA 3.9.x PTX (`windows-msvc-zluda-release`)**:
  Compiles `osv_render_cuda` with `OSV_CUDA_ZLUDA=ON` and `CMAKE_CUDA_ARCHITECTURES="75-virtual;86-virtual"` so `nvcc` embeds `compute_75`/`compute_86` PTX (without `sm_120` PTX 8.7+, `.param::grid_constant`, or `cuCtxGetId` driver imports) that ZLUDA 3.9.6 JIT-compiles for `gfx1032`. `cudart_static` is linked statically and `nvcuda.dll` is delay-loaded.

---

## Prerequisites (Windows x64)

1. **Visual Studio 2022** with *Desktop development with C++* (MSVC x64 toolset)
2. **CMake ≥ 3.28** and **Ninja**
3. **vcpkg** with `VCPKG_ROOT` set (manifest mode auto-installs FFmpeg, OpenCL, fmt, spdlog, nlohmann-json, CLI11, tinyexr, etc.)
4. **For Option B (Native HIP)**: AMD HIP SDK 6.4.2 installed at `C:\Program Files\AMD\ROCm\6.4`
5. **For Option A (ZLUDA)**: CUDA Toolkit (≥ 11.8) with `CUDA_PATH` set + ZLUDA 3.9.6 (`nvcuda.dll`)

---

## Quick Build (PowerShell)

Build both targets and run `osvtool.exe --version` + `osvtool.exe selfcheck`:

```powershell
$env:VCPKG_ROOT = "C:\vcpkg"
.\scripts\build_amd.ps1 -Target both -HipRoot "C:\Program Files\AMD\ROCm\6.4" -HipArch gfx1032
```

Or build one target at a time:

### Option B — Native HIP (`gfx1032`, ROCm 6.4.2)

```powershell
$env:VCPKG_ROOT = "C:\vcpkg"
cmake --preset windows-msvc-hip-release
cmake --build --preset windows-msvc-hip-release --target osvtool

.\build\windows-msvc-hip-release\bin\osvtool.exe --version
.\build\windows-msvc-hip-release\bin\osvtool.exe selfcheck
```

### Option A — ZLUDA 3.9.6 (PTX `compute_75` / `compute_86`)

```powershell
$env:VCPKG_ROOT = "C:\vcpkg"
cmake --preset windows-msvc-zluda-release
cmake --build --preset windows-msvc-zluda-release --target osvtool

# Copy ZLUDA 3.9.6's nvcuda.dll beside osvtool.exe (or run under zluda.exe):
Copy-Item "C:\zluda\nvcuda.dll" ".\build\windows-msvc-zluda-release\bin\nvcuda.dll"

.\build\windows-msvc-zluda-release\bin\osvtool.exe --version
.\build\windows-msvc-zluda-release\bin\osvtool.exe selfcheck
```

---

## Recommended Runtime Flags on AMD RX 6700S

Use Windows `d3d11va` (AMD VCN hardware HEVC decode) and `hevc_amf` (AMD VCN hardware HEVC encode) alongside native HIP or ZLUDA GPU stitching + optical flow:

```powershell
# Native HIP (Option B):
.\build\windows-msvc-hip-release\bin\osvtool.exe render clip.OSV --all `
  --device hip --hw d3d11va --codec hevc_amf `
  --mode equirect --size 3840x1920 --color 709 --out clip_360.mp4

# ZLUDA (Option A):
.\build\windows-msvc-zluda-release\bin\osvtool.exe render clip.OSV --all `
  --device cuda --hw d3d11va --codec hevc_amf `
  --mode equirect --size 3840x1920 --color 709 --out clip_360.mp4
```

### What `selfcheck` verifies
- **Stitching parity**: Compares GPU (`hip` / `cuda`) against CPU reference (`PSNR >= 60 dB`, typically >100 dB because both backends disable FMA contraction with `-ffp-contract=off` / `-fmad=false`).
- **GPU optical-flow & band analysis loadability**: Probes `hipAnalysesAvailable()` / `cudaAnalysesAvailable()` to verify the compiled `gfx1032` HSACO or ZLUDA-JIT'd DIS optical-flow kernel loads cleanly on the RX 6700S.
