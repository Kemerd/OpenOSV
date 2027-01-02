// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// FlareHip.cpp - AMD HIP FlareDeviceSampler implementation.

#include "osv/render/FlareHip.h"

#include "FlareHipLaunch.h"
#include "HipAnalysisInternal.h"
#include "HipWorkspace.h"

#include "osv/core/Log.h"

#include <hip/hip_runtime_api.h>

#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <string>

namespace osv::render {

namespace {

using hip::hipMessage;

constexpr int kProbeSlots = 64;
std::array<std::atomic<int>, kProbeSlots> g_flareProbe{};

bool flareRunsOn(int device, std::string* reason) {
    const bool cacheable = device >= 0 && device < kProbeSlots;
    if (cacheable) {
        const int known = g_flareProbe[static_cast<std::size_t>(device)].load(std::memory_order_acquire);
        if (known == 1) {
            return true;
        }
        if (known == 2) {
            if (reason != nullptr) {
                *reason = "this build has no HIP flare kernel for HIP device " + std::to_string(device);
            }
            return false;
        }
    }
    hipError_t why = hipSuccess;
    const bool ok = osvHipFlareKernelLoadable(&why) != 0;
    if (!ok) {
        hip::clearStaleHipError();
        if (reason != nullptr) {
            *reason = hipMessage(("HIP flare kernel cannot run on HIP device " + std::to_string(device)).c_str(), why);
        }
    }
    if (cacheable) {
        g_flareProbe[static_cast<std::size_t>(device)].store(ok ? 1 : 2, std::memory_order_release);
    }
    return ok;
}

Status checkDevicePointer(const void* p, int device, const char* what) {
    hipPointerAttribute_t attr{};
    const hipError_t err = hipPointerGetAttributes(&attr, p);
    if (err != hipSuccess) {
        hip::clearStaleHipError();
        return failStatus(ErrorCode::InvalidArgument, hipMessage(what, err));
    }
    if (attr.type != hipMemoryTypeDevice && attr.type != hipMemoryTypeManaged && attr.type != hipMemoryTypeUnified) {
        return failStatus(ErrorCode::InvalidArgument,
                          std::string(what) + ": not device memory (the frame is not in VRAM)");
    }
    if (attr.device != device) {
        return failStatus(ErrorCode::InvalidArgument, std::string(what) + ": lives on HIP device " +
                                                          std::to_string(attr.device) +
                                                          ", active device is " + std::to_string(device));
    }
    return okStatus();
}

class HipFlareSampler final : public FlareDeviceSampler {
public:
    [[nodiscard]] Result<FlareImage> downsample(const OsvPlane& devicePlane, const OsvColorParams& color,
                                                std::uint32_t factor) override {
        return hipFlareDownsample(devicePlane, true, color, factor, nullptr);
    }

    [[nodiscard]] const char* name() const noexcept override { return "hip"; }
};

}  // namespace

bool hipFlareAvailable(std::string* reason) {
    if (!hip::runtimeAvailable(reason)) {
        return false;
    }
    int count = 0;
    const hipError_t err = hipGetDeviceCount(&count);
    if (err != hipSuccess) {
        hip::clearStaleHipError();
        if (reason != nullptr) {
            *reason = hipMessage("hipGetDeviceCount", err);
        }
        return false;
    }
    if (count <= 0) {
        if (reason != nullptr) {
            *reason = "no HIP devices";
        }
        return false;
    }
    const Result<int> device = hip::currentDevice();
    if (!device.ok()) {
        if (reason != nullptr) {
            *reason = device.error().message;
        }
        return false;
    }
    return flareRunsOn(device.value(), reason);
}

Status installHipFlareSampler() {
    std::string reason;
    if (!hipFlareAvailable(&reason)) {
        return failStatus(ErrorCode::Unsupported, "HIP flare sampler unavailable: " + reason);
    }
    try {
        setFlareDeviceSampler(std::make_shared<HipFlareSampler>());
    } catch (const std::bad_alloc&) {
        return failStatus(ErrorCode::Internal, "HIP flare sampler: out of memory");
    }
    log::debug("HIP flare sampler installed");
    return okStatus();
}

void uninstallHipFlareSampler() noexcept {
    const std::shared_ptr<FlareDeviceSampler> sampler = flareDeviceSampler();
    if (sampler && dynamic_cast<HipFlareSampler*>(sampler.get()) != nullptr) {
        setFlareDeviceSampler(nullptr);
    }
}

Result<FlareImage> hipFlareDownsample(const OsvPlane& plane, bool planeOnDevice, const OsvColorParams& color,
                                      std::uint32_t factor, void* stream) {
    if (factor < 1 || factor > 16) {
        return Error{ErrorCode::InvalidArgument, "hipFlareDownsample: factor must be 1..16"};
    }
    if (!plane.y || !plane.u || !plane.v || plane.w <= 0 || plane.h <= 0 || plane.cw <= 0 || plane.ch <= 0 ||
        plane.strideY < plane.w || plane.bitShift < 0 || plane.bitShift > 15) {
        return Error{ErrorCode::InvalidArgument, "hipFlareDownsample: malformed plane"};
    }
    const int chromaStep = plane.chromaInterleaved ? 2 : 1;
    if (plane.strideC < plane.cw * chromaStep) {
        return Error{ErrorCode::InvalidArgument, "hipFlareDownsample: chroma stride shorter than a row"};
    }
    try {
        hip::clearStaleHipError();
        OSV_TRY_ASSIGN(hip::WorkspaceLease lease, hip::acquireWorkspace(stream));
        hip::Workspace& ws = lease.ws();
        const hipStream_t s = lease.stream();

        FlareImage img;
        img.factor = factor;
        img.w = flareAnalysisSize(static_cast<std::uint32_t>(plane.w), factor);
        img.h = flareAnalysisSize(static_cast<std::uint32_t>(plane.h), factor);
        const std::size_t count = static_cast<std::size_t>(img.w) * img.h * 3u;
        const std::size_t bytes = count * sizeof(float);
        OSV_TRY(ws.bandOut0.ensure(bytes, "flare working image"));
        OSV_TRY(ws.down.ensure(bytes, "flare download staging"));

        OsvPlane dev = plane;
        hip::DeviceBlock upY;
        hip::DeviceBlock upU;
        hip::DeviceBlock upV;
        if (planeOnDevice) {
            OSV_TRY(checkDevicePointer(plane.y, ws.device, "hipFlareDownsample: luma plane"));
            OSV_TRY(checkDevicePointer(plane.u, ws.device, "hipFlareDownsample: chroma plane"));
        } else {
            const std::size_t lumaBytes =
                static_cast<std::size_t>(plane.strideY) * static_cast<std::size_t>(plane.h) * sizeof(osv_u16);
            const std::size_t chromaBytes =
                static_cast<std::size_t>(plane.strideC) * static_cast<std::size_t>(plane.ch) * sizeof(osv_u16);
            OSV_TRY(upY.ensure(lumaBytes, "flare luma upload"));
            OSV_TRY(upU.ensure(chromaBytes, "flare chroma upload"));
            hipError_t err = hipMemcpyAsync(upY.get(), plane.y, lumaBytes, hipMemcpyHostToDevice, s);
            if (err == hipSuccess) {
                err = hipMemcpyAsync(upU.get(), plane.u, chromaBytes, hipMemcpyHostToDevice, s);
            }
            dev.y = upY.as<const osv_u16>();
            dev.u = upU.as<const osv_u16>();
            if (plane.chromaInterleaved) {
                dev.v = dev.u + 1;
            } else {
                OSV_TRY(upV.ensure(chromaBytes, "flare chroma upload"));
                if (err == hipSuccess) {
                    err = hipMemcpyAsync(upV.get(), plane.v, chromaBytes, hipMemcpyHostToDevice, s);
                }
                dev.v = upV.as<const osv_u16>();
            }
            if (err != hipSuccess) {
                return Error{ErrorCode::Gpu, hipMessage("hipFlareDownsample: upload", err)};
            }
        }

        hipError_t err = osvHipLaunchFlareDownsample(&dev, &color, static_cast<int>(factor), static_cast<int>(img.w),
                                                     static_cast<int>(img.h), ws.bandOut0.as<float>(), s);
        if (err != hipSuccess) {
            return Error{ErrorCode::Gpu, hipMessage("hipFlareDownsample: launch", err)};
        }
        err = hipMemcpyAsync(ws.down.get(), ws.bandOut0.get(), bytes, hipMemcpyDeviceToHost, s);
        if (err != hipSuccess) {
            return Error{ErrorCode::Gpu, hipMessage("hipFlareDownsample: download", err)};
        }
        err = hipStreamSynchronize(s);
        if (err != hipSuccess) {
            return Error{ErrorCode::Gpu, hipMessage("hipFlareDownsample: execution", err)};
        }
        const float* host = ws.down.as<const float>();
        img.rgb.assign(host, host + count);
        return img;
    } catch (const std::bad_alloc&) {
        return Error{ErrorCode::Internal, "hipFlareDownsample: out of host memory"};
    } catch (const std::exception& e) {
        return Error{ErrorCode::Internal, std::string("hipFlareDownsample: ") + e.what()};
    } catch (...) {
        return Error{ErrorCode::Internal, "hipFlareDownsample: unknown exception"};
    }
}

}  // namespace osv::render
