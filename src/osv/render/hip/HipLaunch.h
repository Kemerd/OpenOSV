// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Interface between the host-compiled HIP code (MSVC cl.exe / GCC / Clang)
// and the clang++-compiled HIP kernel translation unit (HipKernel.hip).
// Uses extern "C" linkage and POD pointer arguments so host/device object
// linking is ABI-clean across mixed compilers (MSVC + AMD Clang HIP).
#pragma once

#if defined(__HIPCC__)
#include <hip/hip_runtime.h>
#else
#include <hip/hip_runtime_api.h>
#endif

#include "osv/render/osv_kernel.h"

#include <cstdint>

namespace osv::render::hip {

/// Both plane descriptors in one POD block.
struct OsvHipPlanePair {
    OsvPlane p[2];
};

/// Render parameters and plane descriptors uploaded once per frame into device
/// memory so AMDGPU kernels read through a single read-only pointer (scalar/L0
/// cache) instead of copying a ~3.5 KB by-value kernarg into per-thread private
/// scratch memory on every pixel.
struct OsvHipFrameArgs {
    OsvRenderParams params;
    OsvHipPlanePair planes;
};

}  // namespace osv::render::hip

extern "C" {

/// Launch the reframe/stitch kernel asynchronously on `stream`.
/// `devArgs` points to a device-resident `OsvHipFrameArgs` struct.
hipError_t osvHipLaunchReframe(const osv::render::hip::OsvHipFrameArgs* devArgs, int outW, int outH, const float* seam,
                               const float* warp, const float* blendSeam, const float* photo, const float* seamLow,
                               float* out, int outPitchFloats, hipStream_t stream);

/// Launch the reframe/stitch kernel directly into tightly-packed rgb48le
/// (3 x uint16 per pixel, little-endian, matching FfmpegPipeWriter) on `stream`.
/// `devArgs` points to a device-resident `OsvHipFrameArgs` struct.
hipError_t osvHipLaunchReframeRgb48(const osv::render::hip::OsvHipFrameArgs* devArgs, int outW, int outH,
                                    const float* seam, const float* warp, const float* blendSeam, const float* photo,
                                    const float* seamLow, std::uint16_t* outRgb48, hipStream_t stream);

/// Build the seam smoothing's two-lens low band from DEVICE planes on `stream`.
hipError_t osvHipBuildSeamLow(const OsvRenderParams* params, const osv::render::hip::OsvHipPlanePair* planes,
                              float* dst, float* scratch, hipStream_t stream);

/// Launch the equirect reframe kernel (osvReframeEquirectPixel) asynchronously on `stream`.
hipError_t osvHipLaunchReframeEquirect(const OsvReframeParams* params, const OsvRgbaSource* src, const void* pixels,
                                       float* out, int outPitchFloats, hipStream_t stream);

}  // extern "C"
