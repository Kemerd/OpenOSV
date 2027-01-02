// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// makeRenderer(): picks a backend by name.  This translation unit lives in the
// umbrella target osv_render, which links whichever backends were built, so
// the OSV_HAVE_* macros decide what "auto" can choose.

#include "osv/render/Renderer.h"
#include "osv/render/CpuRenderer.h"
#if defined(OSV_HAVE_CUDA)
#include "osv/render/CudaRenderer.h"
#endif
#if defined(OSV_HAVE_HIP)
#include "osv/render/HipRenderer.h"
#endif
#if defined(OSV_HAVE_OPENCL)
#include "osv/render/OpenClRenderer.h"
#endif
#if defined(OSV_HAVE_METAL)
#include "osv/render/MetalRenderer.h"
#endif

#include "osv/core/Log.h"

#include <algorithm>
#include <cctype>

namespace osv::render {

namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

}  // namespace

Result<std::unique_ptr<IRenderer>> makeRenderer(const std::string& deviceIn, ThreadPool& pool, std::string* chosen) {
    const std::string device = lower(deviceIn.empty() ? "auto" : deviceIn);

    if (device == "cpu") {
        if (chosen) {
            *chosen = "cpu";
        }
        return std::unique_ptr<IRenderer>(std::make_unique<CpuRenderer>(pool));
    }

    const bool isCudaWithSelector = device.rfind("cuda:", 0) == 0;
    if (device == "cuda" || isCudaWithSelector || device == "auto") {
#if defined(OSV_HAVE_CUDA)
        auto r = isCudaWithSelector ? CudaRenderer::create(std::string_view(deviceIn).substr(5))
                                    : CudaRenderer::create(CudaRenderer::preferredDeviceIndex());
        if (r.ok()) {
            if (chosen) {
                *chosen = "cuda";
            }
            return std::unique_ptr<IRenderer>(std::move(r).value());
        }
        if (device == "cuda" || isCudaWithSelector) {
            return Error(r.error());
        }
        log::debug("auto renderer: CUDA unavailable ({})", r.error().message);
#else
        if (device == "cuda" || isCudaWithSelector) {
            return Error{ErrorCode::Unsupported, "CUDA backend not compiled in (OSV_ENABLE_CUDA=OFF)"};
        }
#endif
    }

    // Native AMD HIP before OpenCL when compiled in: runs the direct HIP
    // stitcher alongside the GPU DIS optical-flow analyses.
    const bool isHipWithSelector = device.rfind("hip:", 0) == 0;
    if (device == "hip" || isHipWithSelector || device == "auto") {
#if defined(OSV_HAVE_HIP)
        auto r = isHipWithSelector ? HipRenderer::create(std::string_view(deviceIn).substr(4))
                                   : HipRenderer::create(HipRenderer::preferredDeviceIndex());
        if (r.ok()) {
            if (chosen) {
                *chosen = "hip";
            }
            return std::unique_ptr<IRenderer>(std::move(r).value());
        }
        if (device == "hip" || isHipWithSelector) {
            return Error(r.error());
        }
        log::debug("auto renderer: HIP unavailable ({})", r.error().message);
#else
        if (device == "hip" || isHipWithSelector) {
            return Error{ErrorCode::Unsupported, "HIP backend not compiled in (OSV_ENABLE_HIP=OFF)"};
        }
#endif
    }

    // Metal before OpenCL: on a Mac it is the native GPU API (OpenCL there is
    // deprecated and itself implemented on top of Metal).
    if (device == "metal" || device == "auto") {
#if defined(OSV_HAVE_METAL)
        auto r = MetalRenderer::create(0);
        if (r.ok()) {
            if (chosen) {
                *chosen = "metal";
            }
            return std::unique_ptr<IRenderer>(std::move(r).value());
        }
        if (device == "metal") {
            return Error(r.error());
        }
        log::debug("auto renderer: Metal unavailable ({})", r.error().message);
#else
        if (device == "metal") {
            return Error{ErrorCode::Unsupported, "Metal backend not compiled in (macOS only, OSV_ENABLE_METAL)"};
        }
#endif
    }

    const bool isOpenClWithSelector = device.rfind("opencl:", 0) == 0;
    if (device == "opencl" || isOpenClWithSelector || device == "auto") {
#if defined(OSV_HAVE_OPENCL)
        // Allow `--device opencl:<index|name>` as a shorthand in addition to `--cl-device`.
        auto r = isOpenClWithSelector ? OpenClRenderer::create(std::string_view(deviceIn).substr(7))
                                      : OpenClRenderer::create(0);
        if (r.ok()) {
            if (chosen) {
                *chosen = "opencl";
            }
            return std::unique_ptr<IRenderer>(std::move(r).value());
        }
        if (device == "opencl" || isOpenClWithSelector) {
            return Error(r.error());
        }
        log::debug("auto renderer: OpenCL unavailable ({})", r.error().message);
#else
        if (device == "opencl" || isOpenClWithSelector) {
            return Error{ErrorCode::Unsupported, "OpenCL backend not compiled in (OSV_ENABLE_OPENCL=OFF)"};
        }
#endif
    }

    if (device == "auto") {
        if (chosen) {
            *chosen = "cpu";
        }
        return std::unique_ptr<IRenderer>(std::make_unique<CpuRenderer>(pool));
    }

#if defined(__APPLE__)
    return Error{ErrorCode::InvalidArgument, "unknown renderer device '" + deviceIn + "' (cpu|metal|opencl|auto)"};
#else
    return Error{ErrorCode::InvalidArgument, "unknown renderer device '" + deviceIn + "' (cpu|cuda|hip|opencl|auto)"};
#endif
}

}  // namespace osv::render
