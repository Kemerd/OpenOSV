// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HipAnalysis.h - AMD HIP GPU-side analyses behind the direct / clip pipeline:
//
//   1. Band shading from device-resident lens frames (osvShadePixelW on the
//      GPU, returning only the small overlap band).
//   2. Dense Inverse Search optical flow on the GPU (DisFlow.cpp ported to
//      HIP, exact CPU arithmetic order and double accumulation, targeting
//      RDNA2 Wave32 / Wave64 cleanly).
//
// Mirrors CudaAnalysis.h so callers install HIP analyses into osv_render_cpu's
// DeviceBandShader and FlowBackendKind::ClassicalHip hooks with one call.

#pragma once

#include "osv/core/Result.h"
#include "osv/render/DisFlow.h"
#include "osv/render/RenderJob.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace osv::render {

/// True when a HIP device is reachable and this build's analysis kernels can
/// run on it.  `reason` (may be null) receives a short explanation when false.
[[nodiscard]] bool hipAnalysesAvailable(std::string* reason = nullptr);

/// Install both HIP analyses (device band shader + FlowBackendKind::ClassicalHip)
/// into osv_render_cpu's hooks.  Idempotent.  Returns Unsupported when no
/// usable HIP device or kernel image exists.
[[nodiscard]] Status installHipAnalyses();

/// Remove the hooks installed by installHipAnalyses(), if they are still ours.
void uninstallHipAnalyses() noexcept;

/// True when both HIP analysis hooks are currently installed.
[[nodiscard]] bool hipAnalysesInstalled() noexcept;

/// Bidirectional DIS optical flow on the HIP GPU from two host GrayImages.
[[nodiscard]] Result<BidirFlow> hipDisFlowBidirectional(const GrayImage& a, const GrayImage& b,
                                                        const DisFlowParams& params, void* stream = nullptr);

/// Bidirectional DIS optical flow on the HIP GPU from two device float planes.
[[nodiscard]] Result<BidirFlow> hipDisFlowBidirectionalDevice(const float* a, const float* b, std::uint32_t w,
                                                              std::uint32_t h, std::size_t pitchBytes,
                                                              const DisFlowParams& params, void* stream = nullptr);

/// Shade rows [row0, row1) of a device-resident RenderJob into tightly packed
/// RGBA floats on the HIP GPU.
[[nodiscard]] Result<std::vector<float>> hipShadeBandRgba(const RenderJob& job, std::uint32_t row0,
                                                          std::uint32_t row1, void* stream = nullptr);

/// Shade rows [row0, row1) of a device-resident RenderJob into luma and alpha
/// planes on the HIP GPU.
[[nodiscard]] Status hipShadeBandLumaAlpha(const RenderJob& job, std::uint32_t row0, std::uint32_t row1,
                                           std::vector<float>& luma, std::vector<float>& alpha,
                                           void* stream = nullptr);

}  // namespace osv::render
