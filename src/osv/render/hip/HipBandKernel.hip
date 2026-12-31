// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HipBandKernel.hip - shade the rows of a polar-axis band on the AMD GPU.

#include "HipAnalysisLaunch.h"

#include "osv/render/osv_kernel.h"

namespace {

using osv::render::hip::OsvHipFrameArgs;

constexpr unsigned kBandBlockX = 64;
constexpr unsigned kBandBlockY = 4;

// Pass OsvRenderParams + OsvHipPlanePair via a device-resident pointer rather
// than by value.  Passing the ~3.3 KB struct by value and taking `&params`
// forces AMDGPU LLVM to copy the whole struct into private scratch memory per
// thread (3,332 B/lane, 91 VGPRs on gfx1032), whereas reading through a global
// pointer keeps it in constant/L1 cache with ~20 B scratch.
__global__ void osvHipBandRgbaKernel(const OsvHipFrameArgs* __restrict__ args, int outW,
                                     const float* __restrict__ seam, const float* __restrict__ warp, int row0, int rows,
                                     float* __restrict__ out) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int r = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= outW || r >= rows) {
        return;
    }
    float rgba[4];
    osvShadePixelW(&args->params, args->planes.p, seam, warp, x, row0 + r, rgba);
    float* dst = out + (static_cast<size_t>(r) * static_cast<size_t>(outW) + static_cast<size_t>(x)) * 4u;
    dst[0] = rgba[0];
    dst[1] = rgba[1];
    dst[2] = rgba[2];
    dst[3] = rgba[3];
}

__global__ void osvHipBandLumaAlphaKernel(const OsvHipFrameArgs* __restrict__ args, int outW,
                                          const float* __restrict__ seam, const float* __restrict__ warp, int row0,
                                          int rows, float* __restrict__ luma, float* __restrict__ alpha) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int r = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= outW || r >= rows) {
        return;
    }
    float rgba[4];
    osvShadePixelW(&args->params, args->planes.p, seam, warp, x, row0 + r, rgba);
    const size_t i = static_cast<size_t>(r) * static_cast<size_t>(outW) + static_cast<size_t>(x);
    luma[i] = 0.2627f * rgba[0] + 0.6780f * rgba[1] + 0.0593f * rgba[2];
    alpha[i] = rgba[3];
}

dim3 bandGrid(int outW, int rows) {
    return dim3((static_cast<unsigned>(outW) + kBandBlockX - 1u) / kBandBlockX,
                (static_cast<unsigned>(rows) + kBandBlockY - 1u) / kBandBlockY);
}

}  // namespace

extern "C" {

hipError_t osvHipLaunchBandRgba(const osv::render::hip::OsvHipFrameArgs* devArgs, int outW, int outH,
                                const float* seam, const float* warp, int row0, int rows, float* out,
                                hipStream_t stream) {
    if (!devArgs || !out || outW <= 0 || rows <= 0 || row0 < 0 || row0 + rows > outH) {
        return hipErrorInvalidValue;
    }
    hipLaunchKernelGGL(osvHipBandRgbaKernel, bandGrid(outW, rows), dim3(kBandBlockX, kBandBlockY), 0, stream, devArgs,
                       outW, seam, warp, row0, rows, out);
    return hipGetLastError();
}

hipError_t osvHipLaunchBandLumaAlpha(const osv::render::hip::OsvHipFrameArgs* devArgs, int outW, int outH,
                                     const float* seam, const float* warp, int row0, int rows, float* luma,
                                     float* alpha, hipStream_t stream) {
    if (!devArgs || !luma || !alpha || outW <= 0 || rows <= 0 || row0 < 0 || row0 + rows > outH) {
        return hipErrorInvalidValue;
    }
    hipLaunchKernelGGL(osvHipBandLumaAlphaKernel, bandGrid(outW, rows), dim3(kBandBlockX, kBandBlockY), 0, stream,
                       devArgs, outW, seam, warp, row0, rows, luma, alpha);
    return hipGetLastError();
}

}  // extern "C"
