// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// FlareHipKernel.hip - AMD HIP kernel for downsampling a lens frame to the
// flare analysis's native-linear RGB working image.

#include "FlareHipLaunch.h"

#include "osv/render/osv_kernel.h"

namespace {

constexpr unsigned kFlareBlockX = 32;
constexpr unsigned kFlareBlockY = 8;

__global__ void osvHipFlareDownsampleKernel(const OsvPlane plane, const OsvColorParams color, int factor, int outW,
                                            int outH, float* __restrict__ out) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= outW || y >= outH) {
        return;
    }
    float rgb[3];
    osvFlareDownsamplePixel(&plane, &color, factor, x, y, rgb);
    float* dst = out + (static_cast<size_t>(y) * static_cast<size_t>(outW) + static_cast<size_t>(x)) * 3u;
    dst[0] = rgb[0];
    dst[1] = rgb[1];
    dst[2] = rgb[2];
}

}  // namespace

extern "C" {

hipError_t osvHipLaunchFlareDownsample(const OsvPlane* plane, const OsvColorParams* color, int factor, int outW,
                                       int outH, float* out, hipStream_t stream) {
    if (!plane || !color || !out || outW <= 0 || outH <= 0 || factor < 1 || !plane->y || !plane->u || !plane->v) {
        return hipErrorInvalidValue;
    }
    const dim3 block(kFlareBlockX, kFlareBlockY);
    const dim3 grid((static_cast<unsigned>(outW) + kFlareBlockX - 1u) / kFlareBlockX,
                    (static_cast<unsigned>(outH) + kFlareBlockY - 1u) / kFlareBlockY);
    hipLaunchKernelGGL(osvHipFlareDownsampleKernel, grid, block, 0, stream, *plane, *color, factor, outW, outH, out);
    return hipGetLastError();
}

int osvHipFlareKernelLoadable(hipError_t* why) {
    hipFuncAttributes attr{};
    const hipError_t err = hipFuncGetAttributes(&attr, reinterpret_cast<const void*>(osvHipFlareDownsampleKernel));
    if (why != nullptr) {
        *why = err;
    }
    return err == hipSuccess ? 1 : 0;
}

}  // extern "C"
