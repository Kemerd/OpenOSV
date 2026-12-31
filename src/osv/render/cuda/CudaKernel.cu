// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// CUDA kernel + launcher.  Deliberately free of any host-side library code:
// nvcc's device code generator has an internal error on the Result/variant
// machinery, so everything except the kernel lives in CudaRenderer.cpp
// (compiled by MSVC) and reaches the kernel through osvCudaLaunchReframe().

#include "CudaLaunch.h"

#include "osv/render/osv_kernel.h"

#include <cstdint>

namespace osv::render {

namespace {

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

/// One thread per output pixel.  The parameter blocks are grid constants so
/// the compiler can address them directly in constant memory.
__global__ void osvReframeKernel(const __grid_constant__ OsvRenderParams params,
                                 const __grid_constant__ OsvPlanePair planes, const float* __restrict__ seam,
                                 const float* __restrict__ warp, const float* __restrict__ blendSeam,
                                 const float* __restrict__ photo, const float* __restrict__ seamLow,
                                 float* __restrict__ out, int outPitchFloats) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= params.outW || y >= params.outH) {
        return;
    }
    float rgba[4];
    // [WP-SEAM] blendSeam is null unless a carved seam was built;
    // [WP-PHOTO] photo is null unless a photometric seam field was built;
    // [WP-SEAMTOOLS] seamLow is null unless the seam smoothing is on.
    osvShadePixelWSPL(&params, planes.p, seam, warp, blendSeam, photo, seamLow, x, y, rgba);
    float* dst = out + static_cast<size_t>(y) * outPitchFloats + static_cast<size_t>(x) * 4;
    if ((outPitchFloats & 3) == 0) {
        *reinterpret_cast<float4*>(dst) = make_float4(rgba[0], rgba[1], rgba[2], rgba[3]);
    } else {
        dst[0] = rgba[0];
        dst[1] = rgba[1];
        dst[2] = rgba[2];
        dst[3] = rgba[3];
    }
}

/// Single-pass stitch + tightly-packed 16-bit little-endian RGB (rgb48le).
__global__ void osvReframeRgb48Kernel(const __grid_constant__ OsvRenderParams params,
                                      const __grid_constant__ OsvPlanePair planes, const float* __restrict__ seam,
                                      const float* __restrict__ warp, const float* __restrict__ blendSeam,
                                      const float* __restrict__ photo, const float* __restrict__ seamLow,
                                      std::uint16_t* __restrict__ outRgb48) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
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

/// Single-pass stitch + 10-bit 4:2:0 P010LE pack kernel (identical math and
/// 2 KB shared-memory 2x2 chroma box average as osvHipReframeP010Kernel).
/// Supports both tightly packed buffers and strided NVENC AV_PIX_FMT_CUDA planes.
__global__ void osvReframeP010Kernel(const __grid_constant__ OsvRenderParams params,
                                     const __grid_constant__ OsvPlanePair planes, int bt2020,
                                     const float* __restrict__ seam, const float* __restrict__ warp,
                                     const float* __restrict__ blendSeam, const float* __restrict__ photo,
                                     const float* __restrict__ seamLow, std::uint16_t* __restrict__ outY, int yPitchU16,
                                     std::uint16_t* __restrict__ outUV, int uvPitchU16) {
    const int tx = static_cast<int>(threadIdx.x);
    const int ty = static_cast<int>(threadIdx.y);
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    const bool inBounds = (x < params.outW && y < params.outH);

    __shared__ float sCb[16][16];
    __shared__ float sCr[16][16];

    float cb = 0.0f;
    float cr = 0.0f;
    if (inBounds) {
        float rgba[4];
        osvShadePixelWSPL(&params, planes.p, seam, warp, blendSeam, photo, seamLow, x, y, rgba);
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
        outY[static_cast<size_t>(y) * static_cast<size_t>(yPitchU16) + static_cast<size_t>(x)] = packP010Y(yVal);
    }
    sCb[ty][tx] = cb;
    sCr[ty][tx] = cr;
    __syncthreads();

    if (inBounds && ((tx | ty) & 1) == 0) {
        const float cbAvg = 0.25f * (sCb[ty][tx] + sCb[ty][tx + 1] + sCb[ty + 1][tx] + sCb[ty + 1][tx + 1]);
        const float crAvg = 0.25f * (sCr[ty][tx] + sCr[ty][tx + 1] + sCr[ty + 1][tx] + sCr[ty + 1][tx + 1]);
        std::uint16_t* uvRow = outUV + static_cast<size_t>(y >> 1) * static_cast<size_t>(uvPitchU16);
        const std::uint32_t packedUv = static_cast<std::uint32_t>(packP010Chroma(cbAvg)) |
                                       (static_cast<std::uint32_t>(packP010Chroma(crAvg)) << 16u);
        reinterpret_cast<std::uint32_t*>(uvRow)[static_cast<size_t>(x >> 1)] = packedUv;
    }
}

/// One thread per output pixel of the equirect reframe path.  The source is
/// an already stitched RGBA panorama; the shared function does the letterbox,
/// projection, rotation and bilinear lookup.
__global__ void osvReframeEquirectKernel(const __grid_constant__ OsvReframeParams params,
                                         const __grid_constant__ OsvRgbaSource src, const void* __restrict__ pixels,
                                         float* __restrict__ out, int outPitchFloats) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= params.outW || y >= params.outH) {
        return;
    }
    float rgba[4];
    osvReframeEquirectPixel(&params, &src, pixels, x, y, rgba);
    float* dst = out + static_cast<size_t>(y) * outPitchFloats + static_cast<size_t>(x) * 4;
    if ((outPitchFloats & 3) == 0) {
        *reinterpret_cast<float4*>(dst) = make_float4(rgba[0], rgba[1], rgba[2], rgba[3]);
    } else {
        dst[0] = rgba[0];
        dst[1] = rgba[1];
        dst[2] = rgba[2];
        dst[3] = rgba[3];
    }
}

/// [WP-SEAMTOOLS] Seam low band, stage 1: one thread per low-band texel,
/// blockIdx.z = the lens.  The shared osvSeamLowDecimatePixel does the work.
__global__ void osvSeamLowDecimateKernel(const __grid_constant__ OsvRenderParams params,
                                         const __grid_constant__ OsvPlanePair planes, float* __restrict__ dst) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    const int lens = static_cast<int>(blockIdx.z);
    if (x >= params.seamLowW || y >= params.seamLowH || lens > 1) {
        return;
    }
    float* texel = dst + ((static_cast<size_t>(lens) * params.seamLowH + y) * params.seamLowW + x) * 4;
    osvSeamLowDecimatePixel(&params, &planes.p[lens], lens, x, y, texel);
}

/// [WP-SEAMTOOLS] Seam low band, stages 2 and 3: one separable blur pass.
__global__ void osvSeamLowBlurKernel(const __grid_constant__ OsvRenderParams params, const float* __restrict__ src,
                                     float* __restrict__ dst, int horizontal) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    const int lens = static_cast<int>(blockIdx.z);
    if (x >= params.seamLowW || y >= params.seamLowH || lens > 1) {
        return;
    }
    float* texel = dst + ((static_cast<size_t>(lens) * params.seamLowH + y) * params.seamLowW + x) * 4;
    osvSeamLowBlurPixel(&params, src, lens, x, y, horizontal, texel);
}

}  // namespace

cudaError_t osvCudaLaunchReframe(const OsvRenderParams& params, const OsvPlanePair& planes, const float* seam,
                                 const float* warp, const float* blendSeam, const float* photo, const float* seamLow,
                                 float* out, int outPitchFloats, cudaStream_t stream) {
    // 16x16 threads per block covers the image with edge guards in the kernel.
    const dim3 block(16, 16);
    const dim3 grid((static_cast<unsigned>(params.outW) + block.x - 1) / block.x,
                    (static_cast<unsigned>(params.outH) + block.y - 1) / block.y);
    osvReframeKernel<<<grid, block, 0, stream>>>(params, planes, seam, warp, blendSeam, photo, seamLow, out,
                                                 outPitchFloats);
    return cudaGetLastError();
}

cudaError_t osvCudaLaunchReframeRgb48(const OsvRenderParams& params, const OsvPlanePair& planes, const float* seam,
                                      const float* warp, const float* blendSeam, const float* photo,
                                      const float* seamLow, std::uint16_t* outRgb48, cudaStream_t stream) {
    if (!outRgb48 || params.outW <= 0 || params.outH <= 0) {
        return cudaErrorInvalidValue;
    }
    const dim3 block(16, 16);
    const dim3 grid((static_cast<unsigned>(params.outW) + block.x - 1) / block.x,
                    (static_cast<unsigned>(params.outH) + block.y - 1) / block.y);
    osvReframeRgb48Kernel<<<grid, block, 0, stream>>>(params, planes, seam, warp, blendSeam, photo, seamLow, outRgb48);
    return cudaGetLastError();
}

cudaError_t osvCudaLaunchReframeP010(const OsvRenderParams& params, const OsvPlanePair& planes, int bt2020,
                                     const float* seam, const float* warp, const float* blendSeam, const float* photo,
                                     const float* seamLow, std::uint16_t* outY, int yPitchU16, std::uint16_t* outUV,
                                     int uvPitchU16, cudaStream_t stream) {
    if (!outY || !outUV || params.outW <= 0 || params.outH <= 0 || (params.outW & 1) != 0 || (params.outH & 1) != 0 ||
        yPitchU16 < params.outW || uvPitchU16 < params.outW || (uvPitchU16 & 1) != 0) {
        return cudaErrorInvalidValue;
    }
    const dim3 block(16, 16);
    const dim3 grid((static_cast<unsigned>(params.outW) + block.x - 1) / block.x,
                    (static_cast<unsigned>(params.outH) + block.y - 1) / block.y);
    osvReframeP010Kernel<<<grid, block, 0, stream>>>(params, planes, bt2020, seam, warp, blendSeam, photo, seamLow,
                                                     outY, yPitchU16, outUV, uvPitchU16);
    return cudaGetLastError();
}

cudaError_t osvCudaBuildSeamLow(const OsvRenderParams& params, const OsvPlanePair& planes, float* dst,
                                float* scratch, cudaStream_t stream) {
    // Refuse degenerate launches up front: a zero-sized grid is a CUDA error
    // and a null buffer would fault inside the kernel.
    if (!dst || !scratch || !params.seamSmoothEnabled || params.seamLowW <= 0 || params.seamLowH <= 0) {
        return cudaErrorInvalidValue;
    }
    const dim3 block(16, 16, 1);
    const dim3 grid((static_cast<unsigned>(params.seamLowW) + block.x - 1) / block.x,
                    (static_cast<unsigned>(params.seamLowH) + block.y - 1) / block.y, 2u);
    // Decimate into dst, blur along x into scratch, along y back into dst:
    // three launches in stream order, no synchronisation in between.
    osvSeamLowDecimateKernel<<<grid, block, 0, stream>>>(params, planes, dst);
    cudaError_t err = cudaGetLastError();
    if (err != cudaSuccess) {
        return err;
    }
    osvSeamLowBlurKernel<<<grid, block, 0, stream>>>(params, dst, scratch, 1);
    err = cudaGetLastError();
    if (err != cudaSuccess) {
        return err;
    }
    osvSeamLowBlurKernel<<<grid, block, 0, stream>>>(params, scratch, dst, 0);
    return cudaGetLastError();
}

cudaError_t osvCudaLaunchReframeEquirect(const OsvReframeParams& params, const OsvRgbaSource& src, const void* pixels,
                                         float* out, int outPitchFloats, cudaStream_t stream) {
    // Refuse degenerate launches up front: a zero-sized grid is a CUDA error
    // and a null buffer would fault inside the kernel.
    if (!pixels || !out || params.outW <= 0 || params.outH <= 0 || outPitchFloats <= 0) {
        return cudaErrorInvalidValue;
    }
    const dim3 block(16, 16);
    const dim3 grid((static_cast<unsigned>(params.outW) + block.x - 1) / block.x,
                    (static_cast<unsigned>(params.outH) + block.y - 1) / block.y);
    osvReframeEquirectKernel<<<grid, block, 0, stream>>>(params, src, pixels, out, outPitchFloats);
    return cudaGetLastError();
}

}  // namespace osv::render
