// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HIP kernel + launcher for stitching, seam low-band building, and equirect
// reframing.  Compiled by AMD Clang HIP (`clang++ -x hip --offload-arch=gfx1032`)
// with -ffp-contract=off -fno-fast-math for CPU reference parity.

#include "HipLaunch.h"

#include "osv/render/osv_kernel.h"

#include <cstdint>

namespace {

using osv::render::hip::OsvHipPlanePair;

__device__ __forceinline__ std::uint16_t packRgb16(float v) {
    if (v > 0.0f) {
        return v >= 1.0f ? static_cast<std::uint16_t>(65535u)
                         : static_cast<std::uint16_t>(static_cast<unsigned int>(v * 65535.0f + 0.5f));
    }
    return 0u;
}

__global__ void osvHipReframeKernel(const OsvRenderParams params, const OsvHipPlanePair planes,
                                    const float* __restrict__ seam, const float* __restrict__ warp,
                                    const float* __restrict__ blendSeam, const float* __restrict__ photo,
                                    const float* __restrict__ seamLow, float* __restrict__ out, int outPitchFloats) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= params.outW || y >= params.outH) {
        return;
    }
    float rgba[4];
    osvShadePixelWSPL(&params, planes.p, seam, warp, blendSeam, photo, seamLow, x, y, rgba);
    float* dst = out + static_cast<size_t>(y) * static_cast<size_t>(outPitchFloats) + static_cast<size_t>(x) * 4u;
    if ((outPitchFloats & 3) == 0) {
        *reinterpret_cast<float4*>(dst) = make_float4(rgba[0], rgba[1], rgba[2], rgba[3]);
    } else {
        dst[0] = rgba[0];
        dst[1] = rgba[1];
        dst[2] = rgba[2];
        dst[3] = rgba[3];
    }
}

__global__ void osvHipReframeRgb48Kernel(const OsvRenderParams params, const OsvHipPlanePair planes,
                                         const float* __restrict__ seam, const float* __restrict__ warp,
                                         const float* __restrict__ blendSeam, const float* __restrict__ photo,
                                         const float* __restrict__ seamLow, std::uint16_t* __restrict__ outRgb48) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= params.outW || y >= params.outH) {
        return;
    }
    float rgba[4];
    osvShadePixelWSPL(&params, planes.p, seam, warp, blendSeam, photo, seamLow, x, y, rgba);
    std::uint16_t* dst =
        outRgb48 + (static_cast<size_t>(y) * static_cast<size_t>(params.outW) + static_cast<size_t>(x)) * 3u;
    dst[0] = packRgb16(rgba[0]);
    dst[1] = packRgb16(rgba[1]);
    dst[2] = packRgb16(rgba[2]);
}

__global__ void osvHipReframeEquirectKernel(const OsvReframeParams params, const OsvRgbaSource src,
                                            const void* __restrict__ pixels, float* __restrict__ out,
                                            int outPitchFloats) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= params.outW || y >= params.outH) {
        return;
    }
    float rgba[4];
    osvReframeEquirectPixel(&params, &src, pixels, x, y, rgba);
    float* dst = out + static_cast<size_t>(y) * static_cast<size_t>(outPitchFloats) + static_cast<size_t>(x) * 4u;
    if ((outPitchFloats & 3) == 0) {
        *reinterpret_cast<float4*>(dst) = make_float4(rgba[0], rgba[1], rgba[2], rgba[3]);
    } else {
        dst[0] = rgba[0];
        dst[1] = rgba[1];
        dst[2] = rgba[2];
        dst[3] = rgba[3];
    }
}

__global__ void osvHipSeamLowDecimateKernel(const OsvRenderParams params, const OsvHipPlanePair planes,
                                            float* __restrict__ dst) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    const int lens = static_cast<int>(blockIdx.z);
    if (x >= params.seamLowW || y >= params.seamLowH || lens > 1) {
        return;
    }
    float* texel = dst + ((static_cast<size_t>(lens) * static_cast<size_t>(params.seamLowH) + static_cast<size_t>(y)) *
                              static_cast<size_t>(params.seamLowW) +
                          static_cast<size_t>(x)) *
                             4u;
    osvSeamLowDecimatePixel(&params, &planes.p[lens], lens, x, y, texel);
}

__global__ void osvHipSeamLowBlurKernel(const OsvRenderParams params, const float* __restrict__ src,
                                        float* __restrict__ dst, int horizontal) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    const int lens = static_cast<int>(blockIdx.z);
    if (x >= params.seamLowW || y >= params.seamLowH || lens > 1) {
        return;
    }
    float* texel = dst + ((static_cast<size_t>(lens) * static_cast<size_t>(params.seamLowH) + static_cast<size_t>(y)) *
                              static_cast<size_t>(params.seamLowW) +
                          static_cast<size_t>(x)) *
                             4u;
    osvSeamLowBlurPixel(&params, src, lens, x, y, horizontal, texel);
}

}  // namespace

extern "C" {

hipError_t osvHipLaunchReframe(const OsvRenderParams* params, const osv::render::hip::OsvHipPlanePair* planes,
                               const float* seam, const float* warp, const float* blendSeam, const float* photo,
                               const float* seamLow, float* out, int outPitchFloats, hipStream_t stream) {
    if (!params || !planes || !out || params->outW <= 0 || params->outH <= 0 || outPitchFloats <= 0) {
        return hipErrorInvalidValue;
    }
    // 16x16 = 256 threads (8 Wave32 wavefronts on RDNA2 gfx1032).
    const dim3 block(16, 16);
    const dim3 grid((static_cast<unsigned>(params->outW) + block.x - 1u) / block.x,
                    (static_cast<unsigned>(params->outH) + block.y - 1u) / block.y);
    hipLaunchKernelGGL(osvHipReframeKernel, grid, block, 0, stream, *params, *planes, seam, warp, blendSeam, photo,
                       seamLow, out, outPitchFloats);
    return hipGetLastError();
}

hipError_t osvHipLaunchReframeRgb48(const OsvRenderParams* params, const osv::render::hip::OsvHipPlanePair* planes,
                                    const float* seam, const float* warp, const float* blendSeam, const float* photo,
                                    const float* seamLow, std::uint16_t* outRgb48, hipStream_t stream) {
    if (!params || !planes || !outRgb48 || params->outW <= 0 || params->outH <= 0) {
        return hipErrorInvalidValue;
    }
    const dim3 block(16, 16);
    const dim3 grid((static_cast<unsigned>(params->outW) + block.x - 1u) / block.x,
                    (static_cast<unsigned>(params->outH) + block.y - 1u) / block.y);
    hipLaunchKernelGGL(osvHipReframeRgb48Kernel, grid, block, 0, stream, *params, *planes, seam, warp, blendSeam, photo,
                       seamLow, outRgb48);
    return hipGetLastError();
}

hipError_t osvHipBuildSeamLow(const OsvRenderParams* params, const osv::render::hip::OsvHipPlanePair* planes,
                              float* dst, float* scratch, hipStream_t stream) {
    if (!params || !planes || !dst || !scratch || !params->seamSmoothEnabled || params->seamLowW <= 0 ||
        params->seamLowH <= 0) {
        return hipErrorInvalidValue;
    }
    const dim3 block(16, 16, 1);
    const dim3 grid((static_cast<unsigned>(params->seamLowW) + block.x - 1u) / block.x,
                    (static_cast<unsigned>(params->seamLowH) + block.y - 1u) / block.y, 2u);
    hipLaunchKernelGGL(osvHipSeamLowDecimateKernel, grid, block, 0, stream, *params, *planes, dst);
    hipError_t err = hipGetLastError();
    if (err != hipSuccess) {
        return err;
    }
    hipLaunchKernelGGL(osvHipSeamLowBlurKernel, grid, block, 0, stream, *params, dst, scratch, 1);
    err = hipGetLastError();
    if (err != hipSuccess) {
        return err;
    }
    hipLaunchKernelGGL(osvHipSeamLowBlurKernel, grid, block, 0, stream, *params, scratch, dst, 0);
    return hipGetLastError();
}

hipError_t osvHipLaunchReframeEquirect(const OsvReframeParams* params, const OsvRgbaSource* src, const void* pixels,
                                       float* out, int outPitchFloats, hipStream_t stream) {
    if (!params || !src || !pixels || !out || params->outW <= 0 || params->outH <= 0 || outPitchFloats <= 0) {
        return hipErrorInvalidValue;
    }
    const dim3 block(16, 16);
    const dim3 grid((static_cast<unsigned>(params->outW) + block.x - 1u) / block.x,
                    (static_cast<unsigned>(params->outH) + block.y - 1u) / block.y);
    hipLaunchKernelGGL(osvHipReframeEquirectKernel, grid, block, 0, stream, *params, *src, pixels, out, outPitchFloats);
    return hipGetLastError();
}

}  // extern "C"
