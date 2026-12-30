// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HipAnalysis.cpp - AMD HIP GPU band shading, availability, and installation
// of both HIP GPU analyses into osv_render_cpu's hooks.

#include "osv/render/HipAnalysis.h"

#include "HipAnalysisInternal.h"
#include "HipAnalysisLaunch.h"
#include "HipWorkspace.h"

#include "osv/core/Log.h"
#include "osv/render/DeviceBandShader.h"
#include "osv/render/FlowBackend.h"

#include <hip/hip_runtime_api.h>

#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace osv::render {

namespace {

using hip::OsvHipPlanePair;
using hip::Workspace;
using hip::WorkspaceLease;
using hip::hipMessage;

constexpr int kProbeSlots = 64;
std::array<std::atomic<int>, kProbeSlots> g_kernelProbe{};

bool kernelsRunOn(int device, std::string* reason) {
    const bool cacheable = device >= 0 && device < kProbeSlots;
    if (cacheable) {
        const int known = g_kernelProbe[static_cast<std::size_t>(device)].load(std::memory_order_acquire);
        if (known == 1) {
            return true;
        }
        if (known == 2) {
            if (reason != nullptr) {
                *reason = "this build has no HIP analysis kernels for HIP device " + std::to_string(device);
            }
            return false;
        }
    }
    hipError_t why = hipSuccess;
    const bool ok = osvHipAnalysisKernelsLoadable(&why) != 0;
    if (!ok) {
        hip::clearStaleHipError();
        if (reason != nullptr) {
            *reason = hipMessage(("HIP analysis kernels cannot run on HIP device " + std::to_string(device)).c_str(),
                                 why);
        }
    }
    if (cacheable) {
        g_kernelProbe[static_cast<std::size_t>(device)].store(ok ? 1 : 2, std::memory_order_release);
    }
    return ok;
}

Status checkBandJob(const RenderJob& job, std::uint32_t row0, std::uint32_t row1) {
    if (!job.valid()) {
        return failStatus(ErrorCode::InvalidArgument, "hip band shading: invalid render job");
    }
    if (!job.planesOnDevice[0] || !job.planesOnDevice[1]) {
        return failStatus(ErrorCode::InvalidArgument,
                          "hip band shading: both lens frames must be device-resident (planesOnDevice)");
    }
    if (row1 <= row0 || row1 > static_cast<std::uint32_t>(job.params.outH)) {
        return failStatus(ErrorCode::InvalidArgument, "hip band shading: row range outside the map");
    }
    return okStatus();
}

Status checkFramesOnDevice(const RenderJob& job, int device) {
    for (std::size_t i = 0; i < 2; ++i) {
        const video::DeviceFrameRef& ref = job.deviceFrames[i];
        if (ref.valid() && ref.deviceIndex != device) {
            return failStatus(ErrorCode::InvalidArgument,
                              "hip band shading: lens frame " + std::to_string(i) + " lives on device " +
                                  std::to_string(ref.deviceIndex) + ", active HIP device is " +
                                  std::to_string(device));
        }
    }
    return okStatus();
}

struct BandTables {
    const float* seam = nullptr;
    const float* warp = nullptr;
};

Result<BandTables> uploadTables(const WorkspaceLease& lease, const RenderJob& job) {
    Workspace& ws = lease.ws();
    const hipStream_t s = lease.stream();
    const std::size_t seamCount =
        (job.params.seamShiftEnabled && !job.seamShiftDeg.empty()) ? job.seamShiftDeg.size() : 0u;
    const std::size_t warpCount = (job.params.warpEnabled && !job.warpGrid.empty()) ? job.warpGrid.size() : 0u;
    BandTables out;
    if (seamCount + warpCount == 0) {
        return out;
    }
    OSV_TRY(ws.up.ensure((seamCount + warpCount) * sizeof(float), "table staging"));
    float* up = ws.up.as<float>();
    if (seamCount > 0) {
        std::memcpy(up, job.seamShiftDeg.data(), seamCount * sizeof(float));
        OSV_TRY(ws.seamTable.ensure(seamCount * sizeof(float), "seam table"));
        const hipError_t err =
            hipMemcpyAsync(ws.seamTable.get(), up, seamCount * sizeof(float), hipMemcpyHostToDevice, s);
        if (err != hipSuccess) {
            return Error{ErrorCode::Gpu, hipMessage("hip band shading: upload seam table", err)};
        }
        out.seam = ws.seamTable.as<float>();
    }
    if (warpCount > 0) {
        std::memcpy(up + seamCount, job.warpGrid.data(), warpCount * sizeof(float));
        OSV_TRY(ws.warpGrid.ensure(warpCount * sizeof(float), "warp grid"));
        const hipError_t err =
            hipMemcpyAsync(ws.warpGrid.get(), up + seamCount, warpCount * sizeof(float), hipMemcpyHostToDevice, s);
        if (err != hipSuccess) {
            return Error{ErrorCode::Gpu, hipMessage("hip band shading: upload warp grid", err)};
        }
        out.warp = ws.warpGrid.as<float>();
    }
    return out;
}

struct BandCall {
    WorkspaceLease lease;
    BandTables tables;
    OsvHipPlanePair planes{};
    int rows = 0;
    std::size_t pixels = 0;
};

Result<BandCall> beginBandCall(const RenderJob& job, std::uint32_t row0, std::uint32_t row1, void* stream) {
    OSV_TRY(checkBandJob(job, row0, row1));
    hip::clearStaleHipError();
    BandCall call;
    OSV_TRY_ASSIGN(call.lease, hip::acquireWorkspace(stream));
    OSV_TRY(checkFramesOnDevice(job, call.lease.ws().device));
    OSV_TRY_ASSIGN(call.tables, uploadTables(call.lease, job));
    call.planes.p[0] = job.planes[0];
    call.planes.p[1] = job.planes[1];
    call.rows = static_cast<int>(row1 - row0);
    call.pixels = static_cast<std::size_t>(call.rows) * static_cast<std::size_t>(job.params.outW);
    return call;
}

class HipBandShader final : public DeviceBandShader {
public:
    HipBandShader() = default;

    [[nodiscard]] const char* name() const noexcept override { return "hip"; }

    [[nodiscard]] Result<std::vector<float>> shadeRowsRgba(const RenderJob& job, std::uint32_t row0,
                                                           std::uint32_t row1) override {
        return hipShadeBandRgba(job, row0, row1, nullptr);
    }

    [[nodiscard]] Status shadeRowsLumaAlpha(const RenderJob& job, std::uint32_t row0, std::uint32_t row1,
                                            std::vector<float>& luma, std::vector<float>& alpha) override {
        return hipShadeBandLumaAlpha(job, row0, row1, luma, alpha, nullptr);
    }
};

}  // namespace

bool hipAnalysesAvailable(std::string* reason) {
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
    return kernelsRunOn(device.value(), reason);
}

Status installHipAnalyses() {
    std::string reason;
    if (!hipAnalysesAvailable(&reason)) {
        return failStatus(ErrorCode::Unsupported, "HIP GPU analyses unavailable: " + reason);
    }
    try {
        setDeviceBandShader(std::make_shared<HipBandShader>());
    } catch (const std::bad_alloc&) {
        return failStatus(ErrorCode::Internal, "HIP GPU analyses: out of memory installing the band shader");
    }
    setHipFlowBackendFactory(&hip::makeHipDisFlowBackend);
    log::debug("HIP GPU analyses installed (band shading + classical-hip flow)");
    return okStatus();
}

void uninstallHipAnalyses() noexcept {
    const std::shared_ptr<DeviceBandShader> shader = deviceBandShader();
    if (shader && dynamic_cast<HipBandShader*>(shader.get()) != nullptr) {
        setDeviceBandShader(nullptr);
    }
    if (hipFlowBackendFactory() == &hip::makeHipDisFlowBackend) {
        setHipFlowBackendFactory(nullptr);
    }
}

bool hipAnalysesInstalled() noexcept {
    const std::shared_ptr<DeviceBandShader> shader = deviceBandShader();
    return shader && dynamic_cast<HipBandShader*>(shader.get()) != nullptr &&
           hipFlowBackendFactory() == &hip::makeHipDisFlowBackend;
}

Result<std::vector<float>> hipShadeBandRgba(const RenderJob& job, std::uint32_t row0, std::uint32_t row1,
                                            void* stream) {
    try {
        OSV_TRY_ASSIGN(BandCall call, beginBandCall(job, row0, row1, stream));
        Workspace& ws = call.lease.ws();
        const hipStream_t s = call.lease.stream();
        const std::size_t bytes = call.pixels * 4u * sizeof(float);
        OSV_TRY(ws.bandOut0.ensure(bytes, "band rgba"));
        OSV_TRY(ws.down.ensure(bytes, "band download staging"));

        hipError_t err = osvHipLaunchBandRgba(&job.params, &call.planes, call.tables.seam, call.tables.warp,
                                              static_cast<int>(row0), call.rows, ws.bandOut0.as<float>(), s);
        if (err != hipSuccess) {
            return Error{ErrorCode::Gpu, hipMessage("hip band shading: launch", err)};
        }
        err = hipMemcpyAsync(ws.down.get(), ws.bandOut0.get(), bytes, hipMemcpyDeviceToHost, s);
        if (err != hipSuccess) {
            return Error{ErrorCode::Gpu, hipMessage("hip band shading: download", err)};
        }
        err = hipStreamSynchronize(s);
        if (err != hipSuccess) {
            return Error{ErrorCode::Gpu, hipMessage("hip band shading: execution", err)};
        }
        const float* src = ws.down.as<float>();
        return std::vector<float>(src, src + call.pixels * 4u);
    } catch (const std::bad_alloc&) {
        return Error{ErrorCode::Internal, "hip band shading: out of host memory"};
    } catch (const std::exception& e) {
        return Error{ErrorCode::Internal, std::string("hip band shading: ") + e.what()};
    } catch (...) {
        return Error{ErrorCode::Internal, "hip band shading: unknown exception"};
    }
}

Status hipShadeBandLumaAlpha(const RenderJob& job, std::uint32_t row0, std::uint32_t row1, std::vector<float>& luma,
                             std::vector<float>& alpha, void* stream) {
    try {
        OSV_TRY_ASSIGN(BandCall call, beginBandCall(job, row0, row1, stream));
        Workspace& ws = call.lease.ws();
        const hipStream_t s = call.lease.stream();
        const std::size_t planeBytes = call.pixels * sizeof(float);
        OSV_TRY(ws.bandOut0.ensure(planeBytes, "band luma"));
        OSV_TRY(ws.bandOut1.ensure(planeBytes, "band alpha"));
        OSV_TRY(ws.down.ensure(2u * planeBytes, "band download staging"));

        hipError_t err = osvHipLaunchBandLumaAlpha(&job.params, &call.planes, call.tables.seam, call.tables.warp,
                                                   static_cast<int>(row0), call.rows, ws.bandOut0.as<float>(),
                                                   ws.bandOut1.as<float>(), s);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipMessage("hip band shading: launch", err));
        }
        auto* down = ws.down.as<unsigned char>();
        err = hipMemcpyAsync(down, ws.bandOut0.get(), planeBytes, hipMemcpyDeviceToHost, s);
        if (err == hipSuccess) {
            err = hipMemcpyAsync(down + planeBytes, ws.bandOut1.get(), planeBytes, hipMemcpyDeviceToHost, s);
        }
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipMessage("hip band shading: download", err));
        }
        err = hipStreamSynchronize(s);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipMessage("hip band shading: execution", err));
        }
        const auto* planes = reinterpret_cast<const float*>(down);
        luma.assign(planes, planes + call.pixels);
        alpha.assign(planes + call.pixels, planes + 2u * call.pixels);
        return okStatus();
    } catch (const std::bad_alloc&) {
        return failStatus(ErrorCode::Internal, "hip band shading: out of host memory");
    } catch (const std::exception& e) {
        return failStatus(ErrorCode::Internal, std::string("hip band shading: ") + e.what());
    } catch (...) {
        return failStatus(ErrorCode::Internal, "hip band shading: unknown exception");
    }
}

}  // namespace osv::render
