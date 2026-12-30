// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HipAnalysisLaunch.h - interface between the host-compiled HIP analysis code
// (HipAnalysis.cpp, HipDisFlow.cpp) and the clang++-compiled HIP kernels
// (HipBandKernel.hip, HipDisKernel.hip).

#pragma once

#include "HipLaunch.h"

#include <cstddef>
#include <cstdint>

namespace osv::render::hip {

inline constexpr int kDisMaxPatchSize = 16;
inline constexpr int kDisMaxBlurRadius = 64;
inline constexpr int kDisMaxBatch = 4;
inline constexpr int kDisMaxEpipolarRadius = 64;

struct DisBlurTaps {
    int radius = 0;
    float k[2 * kDisMaxBlurRadius + 1] = {};
};

struct DisPlaneBatch {
    const float* src[kDisMaxBatch] = {};
    float* dst[kDisMaxBatch] = {};
    int count = 0;
};

struct DisPair {
    const float* p[2] = {};
};

struct DisPairW {
    float* p[2] = {};
};

struct DisPatch {
    float x;
    float y;
    float u;
    float v;
    float quality;
    float iHxx;
    float iHxy;
    float iHyy;
    int usable;
    int epipolar;
};

struct DisTensorConsts {
    double minTensorDet = 0.001;
    double tikhonov = 0.1;
    double epipolarMinTrace = 64.0;
};

struct DisPatchPair {
    DisPatch* p[2] = {};
};

struct DisGrid {
    int ps = 8;
    int half = 4;
    int stride = 5;
    int cols = 0;
    int rows = 0;
};

struct DisSolveConsts {
    int iterations = 12;
    float stepScale = 0.4f;
    double minStepPx = 0.01;
    double maxDisplacementPx = 24.0;
    double maxPatchSsd = 1.0e7;
    int epipolarRadius = 0;
    double epipolarRatio = 0.85;
    double epipolarMarginCodes = 0.05;
    int revertOnRunaway = 1;
};

}  // namespace osv::render::hip

extern "C" {

hipError_t osvHipLaunchBandRgba(const OsvRenderParams* params, const osv::render::hip::OsvHipPlanePair* planes,
                                const float* seam, const float* warp, int row0, int rows, float* out,
                                hipStream_t stream);

hipError_t osvHipLaunchBandLumaAlpha(const OsvRenderParams* params, const osv::render::hip::OsvHipPlanePair* planes,
                                     const float* seam, const float* warp, int row0, int rows, float* luma,
                                     float* alpha, hipStream_t stream);

hipError_t osvHipDisLaunchScale(const float* src0, std::size_t srcPitch0, const float* src1, std::size_t srcPitch1,
                                float* dst0, float* dst1, int w, int h, float scale, int applyScale,
                                hipStream_t stream);

hipError_t osvHipDisLaunchBlurRows(const osv::render::hip::DisPlaneBatch* batch, int w, int h,
                                   const osv::render::hip::DisBlurTaps* taps, hipStream_t stream);

hipError_t osvHipDisLaunchBlurCols(const osv::render::hip::DisPlaneBatch* batch, int w, int h,
                                   const osv::render::hip::DisBlurTaps* taps, hipStream_t stream);

hipError_t osvHipDisLaunchDecimate(const osv::render::hip::DisPlaneBatch* batch, int srcW, int srcH, int dstW, int dstH,
                                   hipStream_t stream);

hipError_t osvHipDisLaunchGradients(const osv::render::hip::DisPair* img, const osv::render::hip::DisPairW* gx,
                                    const osv::render::hip::DisPairW* gy, int w, int h, hipStream_t stream);

hipError_t osvHipDisLaunchTensors(const osv::render::hip::DisPair* gx, const osv::render::hip::DisPair* gy, int w,
                                  int h, const osv::render::hip::DisGrid* grid,
                                  const osv::render::hip::DisTensorConsts* consts,
                                  const osv::render::hip::DisPatchPair* patches, hipStream_t stream);

hipError_t osvHipDisLaunchSolve(const osv::render::hip::DisPair* from, const osv::render::hip::DisPair* to,
                                const osv::render::hip::DisPair* gx, const osv::render::hip::DisPair* gy, int w, int h,
                                const osv::render::hip::DisGrid* grid, const osv::render::hip::DisPatchPair* patches,
                                const osv::render::hip::DisPair* coarseU, const osv::render::hip::DisPair* coarseV,
                                int coarseW, int coarseH, int seeded, const osv::render::hip::DisSolveConsts* consts,
                                int multiprocessors, hipStream_t stream);

hipError_t osvHipDisLaunchDensify(const osv::render::hip::DisPatchPair* patches, const osv::render::hip::DisGrid* grid,
                                  int w, int h, const osv::render::hip::DisPairW* u,
                                  const osv::render::hip::DisPairW* v, hipStream_t stream);

hipError_t osvHipDisLaunchConsistency(const float* fu, const float* fv, const float* bu, const float* bv, int w, int h,
                                      double tol2, std::uint8_t* ok, unsigned long long* count, hipStream_t stream);

int osvHipAnalysisKernelsLoadable(hipError_t* why);

}  // extern "C"
