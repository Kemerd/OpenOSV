# Building OpenOSV for AMD Radeon GPUs (Windows MSVC x64)

OpenOSV supports native AMD HIP acceleration (`windows-msvc-hip-release`) for `osvtool.exe` so both **GPU stitching/reframing** and **GPU DIS optical-flow + band/flare analyses** run natively on AMD Radeon hardware (e.g. Radeon RX 6700S / `gfx1032` with AMD HIP SDK 6.4.2).

The `osv_render_hip` backend compiles directly to AMDGPU ISA (`--offload-arch=gfx1032`) using `C:\Program Files\AMD\ROCm\6.4\bin\clang++.exe` and links against `amdhip64.lib`.

---

## Prerequisites (Windows x64)

1. **Visual Studio 2022** (or Build Tools 2022) with *Desktop development with C++* (MSVC x64 toolset)
2. **CMake >= 3.28** and **Ninja** (bundled with Visual Studio 2022 C++ CMake tools)
3. **vcpkg** with `VCPKG_ROOT` set (bundled with Visual Studio 2022 `VC\vcpkg`, or a standalone checkout; manifest mode auto-installs FFmpeg, OpenCL, fmt, spdlog, nlohmann-json, CLI11, tinyexr, etc.)
4. **AMD HIP SDK 6.4.2** installed at `C:\Program Files\AMD\ROCm\6.4`

---

## Quick Build (PowerShell)

Build `osvtool.exe` and run `--version` + `selfcheck`:

```powershell
.\scripts\build_amd.ps1 -HipRoot "C:\Program Files\AMD\ROCm\6.4" -HipArch gfx1032
```

Or invoke CMake directly from a Visual Studio x64 developer shell:

```powershell
cmake --preset windows-msvc-hip-release
cmake --build --preset windows-msvc-hip-release --target osvtool

.\build\windows-msvc-hip-release\bin\osvtool.exe --version
.\build\windows-msvc-hip-release\bin\osvtool.exe selfcheck
```

---

## Recommended Runtime Flags on AMD RX 6700S

Use Windows `d3d11va` (AMD VCN hardware HEVC decode) and `hevc_amf` (AMD VCN hardware HEVC encode) alongside native HIP GPU stitching + optical flow:

```powershell
.\build\windows-msvc-hip-release\bin\osvtool.exe render clip.OSV --all `
  --device hip --hw d3d11va --codec hevc_amf `
  --mode equirect --size 3840x1920 --color 709 --out clip_360.mp4
```

### What `selfcheck` verifies
- **Stitching parity**: Compares Native HIP (`hip`) and OpenCL (`opencl`) against the CPU reference (`PSNR >= 60 dB`, typically >120 dB because the HIP backend disables FMA contraction with `-ffp-contract=off -fno-fast-math`).
- **GPU optical-flow, band, & flare analysis**: Probes `hipAnalysesAvailable()` and `hipFlareAvailable()` and runs bidirectional DIS optical flow on the GPU against the CPU reference (`maxDiff == 0.0 px`, `0` consistency mask mismatches) to verify the compiled `gfx1032` HSACO kernels load and execute cleanly on the RX 6700S.
