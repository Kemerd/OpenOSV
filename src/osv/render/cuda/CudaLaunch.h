// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Interface between the MSVC-compiled CUDA host code and the nvcc-compiled
// kernel translation unit.
#pragma once

#include "osv/render/osv_kernel.h"

#include <cuda_runtime.h>

#include <cstdint>

namespace osv::render {

/// Both plane descriptors in one by-value kernel argument.
struct OsvPlanePair {
    OsvPlane p[2];
};

/// Launch the reframe kernel asynchronously on `stream`.  `blendSeam` is the
/// device copy of the carved blend-seam table ([WP-SEAM]) or null; `photo`
/// the device copy of the photometric seam table ([WP-PHOTO]) or null;
/// `seamLow` the seam smoothing's low band ([WP-SEAMTOOLS],
/// osvCudaBuildSeamLow) or null.
cudaError_t osvCudaLaunchReframe(const OsvRenderParams& params, const OsvPlanePair& planes, const float* seam,
                                 const float* warp, const float* blendSeam, const float* photo, const float* seamLow,
                                 float* out, int outPitchFloats, cudaStream_t stream);

/// Launch the reframe/stitch kernel directly into tightly-packed rgb48le
/// (3 x uint16 per pixel, little-endian, matching FfmpegPipeWriter) on `stream`.
cudaError_t osvCudaLaunchReframeRgb48(const OsvRenderParams& params, const OsvPlanePair& planes, const float* seam,
                                      const float* warp, const float* blendSeam, const float* photo,
                                      const float* seamLow, std::uint16_t* outRgb48, cudaStream_t stream);

/// Launch the single-pass stitch + 10-bit 4:2:0 P010LE pack kernel on `stream`.
/// `bt2020 != 0` uses ITU-R BT.2020 NCL coefficients (HDR10/HLG); `bt2020 == 0`
/// uses ITU-R BT.709 (Rec.709 SDR).  Writes Y into `outY` (row stride
/// `yPitchU16` uint16s) and interleaved UV into `outUV` (row stride
/// `uvPitchU16` uint16s, must be even).  Requires even outW and outH.
cudaError_t osvCudaLaunchReframeP010(const OsvRenderParams& params, const OsvPlanePair& planes, int bt2020,
                                     const float* seam, const float* warp, const float* blendSeam, const float* photo,
                                     const float* seamLow, std::uint16_t* outY, int yPitchU16, std::uint16_t* outUV,
                                     int uvPitchU16, cudaStream_t stream);

/// [WP-SEAMTOOLS] Build the seam smoothing's two-lens low band from DEVICE
/// planes, asynchronously on `stream`: decimate into `dst`, then the two
/// blur passes through `scratch` back into `dst`.  Both buffers hold
/// seamLowTableFloats(params) floats.  cudaErrorInvalidValue for a null
/// buffer or smoothing that is off.
cudaError_t osvCudaBuildSeamLow(const OsvRenderParams& params, const OsvPlanePair& planes, float* dst,
                                float* scratch, cudaStream_t stream);

/// Launch the equirect reframe kernel (osvReframeEquirectPixel) asynchronously
/// on `stream`.  `pixels` is the device copy of the source equirect described
/// by `src`, `out` a device float RGBA buffer of params.outW x params.outH
/// with a row pitch of `outPitchFloats` floats.
cudaError_t osvCudaLaunchReframeEquirect(const OsvReframeParams& params, const OsvRgbaSource& src, const void* pixels,
                                         float* out, int outPitchFloats, cudaStream_t stream);

}  // namespace osv::render
