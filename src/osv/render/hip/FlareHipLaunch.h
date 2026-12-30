// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// FlareHipLaunch.h - interface between host-compiled FlareHip.cpp and
// clang++-compiled FlareHipKernel.hip.

#pragma once

#if defined(__HIPCC__)
#include <hip/hip_runtime.h>
#else
#include <hip/hip_runtime_api.h>
#endif

#include "osv/render/osv_kernel.h"

extern "C" {

hipError_t osvHipLaunchFlareDownsample(const OsvPlane* plane, const OsvColorParams* color, int factor, int outW,
                                       int outH, float* out, hipStream_t stream);

int osvHipFlareKernelLoadable(hipError_t* why);

}  // extern "C"
