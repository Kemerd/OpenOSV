// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// OfxOpenCl.h - OpenFX 1.5 OpenCL GPU launch for OpenOSV 360 Reframe.
//
// DaVinci Resolve on Windows AMD GPUs runs its pipeline in OpenCL and hands
// OpenFX plug-ins either OpenCL Buffers (kOfxImageEffectPropOpenCLRenderSupported,
// cl_mem in kOfxImagePropData) or OpenCL Images (kOfxImageEffectPropOpenCLSupported,
// cl_mem in kOfxImageEffectPropOpenCLImage) plus its cl_command_queue.
// Supporting both keeps reframing 100% in VRAM with zero PCIe round-trips.
#pragma once

#include "OfxKernelAbi.h"

#include "osv/render/osv_kernel.h"

#include <string>

namespace osv::ofx::opencl {

/// True when OpenCL.dll (or the macOS OpenCL framework) is available in this
/// process without risking a delay-load crash.
[[nodiscard]] bool runtimePresent() noexcept;

/// Launch the OpenCL Buffer reframe kernel on the host's cl_command_queue.
/// `srcBuf` and `dstBuf` are cl_mem buffer handles (32-bit float RGBA, y-up,
/// positive rowBytes).  Does not call clFinish when `commandQueue` is non-null
/// (OpenFX 1.5 async contract).  Never throws.
[[nodiscard]] bool launchReframeBuffer(const OsvReframeParams& params, const OsvRgbaSource& source, void* srcBuf,
                                       void* dstBuf, const OsvOfxTarget& target, void* commandQueue,
                                       std::string& error) noexcept;

/// Launch the OpenCL Image reframe kernel on the host's cl_command_queue.
/// `srcImg` and `dstImg` are cl_mem 2D image handles (float RGBA, y-up).
/// Does not call clFinish when `commandQueue` is non-null.  Never throws.
[[nodiscard]] bool launchReframeImage(const OsvReframeParams& params, const OsvRgbaSource& source, void* srcImg,
                                      void* dstImg, const OsvOfxTarget& target, void* commandQueue,
                                      std::string& error) noexcept;

/// Release every cached cl_program / cl_kernel (kOfxActionUnload).
void releasePrograms() noexcept;

}  // namespace osv::ofx::opencl
