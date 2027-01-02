// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// FlareHip.h - AMD HIP GPU implementation of FlareDeviceSampler: downsamples a
// lens frame to the flare analysis's native-linear RGB working image on the
// GPU, mirroring FlareCuda.h.

#pragma once

#include "osv/core/Result.h"
#include "osv/render/Flare.h"
#include "osv/render/osv_kernel.h"

#include <cstdint>
#include <string>

namespace osv::render {

/// True when a HIP device is present and the flare kernel can run on it.
[[nodiscard]] bool hipFlareAvailable(std::string* reason = nullptr);

/// Install the HIP FlareDeviceSampler into osv_render_cpu.
[[nodiscard]] Status installHipFlareSampler();

/// Remove the HIP FlareDeviceSampler if it is still the active one.
void uninstallHipFlareSampler() noexcept;

/// Downsample one lens plane (`planeOnDevice` true = device pointers, false =
/// host pointers uploaded for this call) into a FlareImage on the HIP GPU.
[[nodiscard]] Result<FlareImage> hipFlareDownsample(const OsvPlane& plane, bool planeOnDevice,
                                                    const OsvColorParams& color, std::uint32_t factor,
                                                    void* stream = nullptr);

}  // namespace osv::render
