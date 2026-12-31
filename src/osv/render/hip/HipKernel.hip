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

using osv::render::hip::OsvHipFrameArgs;
using osv::render::hip::OsvHipPlanePair;

__device__ __forceinline__ float clamp01(float v) {
    return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
}

__device__ __forceinline__ std::uint16_t packRgb16(float v) {
    if (v > 0.0f) {
        return v >= 1.0f ? static_cast<std::uint16_t>(65535u)
                         : static_cast<std::uint16_t>(static_cast<unsigned int>(v * 65535.0f + 0.5f));
    }
    return 0u;
}

__device__ __forceinline__ std::uint16_t packP010Y(float yVal) {
    // ITU-R BT.2020 / BT.709 10-bit narrow (TV) range: 64..940, stored in bits [15:6].
    int q = static_cast<int>(64.0f + 876.0f * yVal + 0.5f);
    if (q < 64) {
        q = 64;
    } else if (q > 940) {
        q = 940;
    }
    return static_cast<std::uint16_t>(static_cast<unsigned int>(q) << 6u);
}

__device__ __forceinline__ std::uint16_t packP010Chroma(float cVal) {
    // ITU-R BT.2020 / BT.709 10-bit narrow (TV) range: 64..960 (neutral = 512), stored in bits [15:6].
    int q = static_cast<int>(512.0f + 896.0f * cVal + 0.5f);
    if (q < 64) {
        q = 64;
    } else if (q > 960) {
        q = 960;
    }
    return static_cast<std::uint16_t>(static_cast<unsigned int>(q) << 6u);
}

__global__ void osvHipReframeKernel(const OsvHipFrameArgs* __restrict__ args, int outW, int outH,
                                    const float* __restrict__ seam, const float* __restrict__ warp,
                                    const float* __restrict__ blendSeam, const float* __restrict__ photo,
                                    const float* __restrict__ seamLow, float* __restrict__ out, int outPitchFloats) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= outW || y >= outH) {
        return;
    }
    float rgba[4];
    osvShadePixelWSPL(&args->params, args->planes.p, seam, warp, blendSeam, photo, seamLow, x, y, rgba);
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

__global__ void osvHipReframeRgb48Kernel(const OsvHipFrameArgs* __restrict__ args, int outW, int outH,
                                         const float* __restrict__ seam, const float* __restrict__ warp,
                                         const float* __restrict__ blendSeam, const float* __restrict__ photo,
                                         const float* __restrict__ seamLow, std::uint16_t* __restrict__ outRgb48) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= outW || y >= outH) {
        return;
    }
    float rgba[4];
    osvShadePixelWSPL(&args->params, args->planes.p, seam, warp, blendSeam, photo, seamLow, x, y, rgba);
    std::uint16_t* dst =
        outRgb48 + (static_cast<size_t>(y) * static_cast<size_t>(outW) + static_cast<size_t>(x)) * 3u;
    dst[0] = packRgb16(rgba[0]);
    dst[1] = packRgb16(rgba[1]);
    dst[2] = packRgb16(rgba[2]);
}

// Single-pass stitch + 10-bit 4:2:0 P010LE pack kernel.
// Uses 2 KB of LDS per 16x16 block to box-average 2x2 Cb/Cr quads without a
// second pass or intermediate full-frame RGB buffer in VRAM, halving PCIe DMA
// and ffmpeg pipe traffic (177 MB -> 88.5 MB/frame at 8K) while eliminating
// CPU swscale RGB->YUV conversion in ffmpeg.
__global__ void osvHipReframeP010Kernel(const OsvHipFrameArgs* __restrict__ args, int outW, int outH, int bt2020,
                                        const float* __restrict__ seam, const float* __restrict__ warp,
                                        const float* __restrict__ blendSeam, const float* __restrict__ photo,
                                        const float* __restrict__ seamLow, std::uint16_t* __restrict__ outP010) {
    const int tx = static_cast<int>(threadIdx.x);
    const int ty = static_cast<int>(threadIdx.y);
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    const bool inBounds = (x < outW && y < outH);

    __shared__ float sCb[16][16];
    __shared__ float sCr[16][16];

    float cb = 0.0f;
    float cr = 0.0f;
    if (inBounds) {
        float rgba[4];
        osvShadePixelWSPL(&args->params, args->planes.p, seam, warp, blendSeam, photo, seamLow, x, y, rgba);
        const float r = clamp01(rgba[0]);
        const float g = clamp01(rgba[1]);
        const float b = clamp01(rgba[2]);
        const float kr = bt2020 ? 0.2627f : 0.2126f;
        const float kg = bt2020 ? 0.6780f : 0.7152f;
        const float kb = bt2020 ? 0.0593f : 0.0722f;
        const float invCbDen = bt2020 ? (1.0f / 1.8814f) : (1.0f / 1.8556f);
        const float invCrDen = bt2020 ? (1.0f / 1.4746f) : (1.0f / 1.5748f);
        const float yVal = kr * r + kg * g + kb * b;
        cb = (b - yVal) * invCbDen;
        cr = (r - yVal) * invCrDen;
        outP010[static_cast<size_t>(y) * static_cast<size_t>(outW) + static_cast<size_t>(x)] = packP010Y(yVal);
    }
    sCb[ty][tx] = cb;
    sCr[ty][tx] = cr;
    __syncthreads();

    if (inBounds && ((tx | ty) & 1) == 0) {
        const float cbAvg = 0.25f * (sCb[ty][tx] + sCb[ty][tx + 1] + sCb[ty + 1][tx] + sCb[ty + 1][tx + 1]);
        const float crAvg = 0.25f * (sCr[ty][tx] + sCr[ty][tx + 1] + sCr[ty + 1][tx] + sCr[ty + 1][tx + 1]);
        std::uint16_t* outUV = outP010 + static_cast<size_t>(outW) * static_cast<size_t>(outH);
        const size_t uvPairIdx =
            static_cast<size_t>(y >> 1) * static_cast<size_t>(outW >> 1) + static_cast<size_t>(x >> 1);
        const std::uint32_t packedUv = static_cast<std::uint32_t>(packP010Chroma(cbAvg)) |
                                       (static_cast<std::uint32_t>(packP010Chroma(crAvg)) << 16u);
        reinterpret_cast<std::uint32_t*>(outUV)[uvPairIdx] = packedUv;
    }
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

hipError_t osvHipLaunchReframe(const osv::render::hip::OsvHipFrameArgs* devArgs, int outW, int outH, const float* seam,
                               const float* warp, const float* blendSeam, const float* photo, const float* seamLow,
                               float* out, int outPitchFloats, hipStream_t stream) {
    if (!devArgs || !out || outW <= 0 || outH <= 0 || outPitchFloats <= 0) {
        return hipErrorInvalidValue;
    }
    // 16x16 = 256 threads (8 Wave32 wavefronts on RDNA2 gfx1032).
    const dim3 block(16, 16);
    const dim3 grid((static_cast<unsigned>(outW) + block.x - 1u) / block.x,
                    (static_cast<unsigned>(outH) + block.y - 1u) / block.y);
    hipLaunchKernelGGL(osvHipReframeKernel, grid, block, 0, stream, devArgs, outW, outH, seam, warp, blendSeam, photo,
                       seamLow, out, outPitchFloats);
    return hipGetLastError();
}

hipError_t osvHipLaunchReframeRgb48(const osv::render::hip::OsvHipFrameArgs* devArgs, int outW, int outH,
                                    const float* seam, const float* warp, const float* blendSeam, const float* photo,
                                    const float* seamLow, std::uint16_t* outRgb48, hipStream_t stream) {
    if (!devArgs || !outRgb48 || outW <= 0 || outH <= 0) {
        return hipErrorInvalidValue;
    }
    const dim3 block(16, 16);
    const dim3 grid((static_cast<unsigned>(outW) + block.x - 1u) / block.x,
                    (static_cast<unsigned>(outH) + block.y - 1u) / block.y);
    hipLaunchKernelGGL(osvHipReframeRgb48Kernel, grid, block, 0, stream, devArgs, outW, outH, seam, warp, blendSeam,
                       photo, seamLow, outRgb48);
    return hipGetLastError();
}

hipError_t osvHipLaunchReframeP010(const osv::render::hip::OsvHipFrameArgs* devArgs, int outW, int outH, int bt2020,
                                   const float* seam, const float* warp, const float* blendSeam, const float* photo,
                                   const float* seamLow, std::uint16_t* outP010, hipStream_t stream) {
    if (!devArgs || !outP010 || outW <= 0 || outH <= 0 || (outW & 1) != 0 || (outH & 1) != 0) {
        return hipErrorInvalidValue;
    }
    const dim3 block(16, 16);
    const dim3 grid((static_cast<unsigned>(outW) + block.x - 1u) / block.x,
                    (static_cast<unsigned>(outH) + block.y - 1u) / block.y);
    hipLaunchKernelGGL(osvHipReframeP010Kernel, grid, block, 0, stream, devArgs, outW, outH, bt2020, seam, warp,
                       blendSeam, photo, seamLow, outP010);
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
