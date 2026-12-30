// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HipDisFlow.cpp - host side of the AMD HIP Dense Inverse Search solver, and
// the FlowBackendKind::ClassicalHip backend built on it.

#include "osv/render/HipAnalysis.h"

#include "HipAnalysisInternal.h"
#include "HipAnalysisLaunch.h"
#include "HipWorkspace.h"

#include "osv/core/Log.h"
#include "osv/render/FlowBackend.h"

#include <hip/hip_runtime_api.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace osv::render {

namespace {

using hip::DisBlurTaps;
using hip::DisGrid;
using hip::DisPair;
using hip::DisPairW;
using hip::DisPatch;
using hip::DisPatchPair;
using hip::DisPlaneBatch;
using hip::DisSolveConsts;
using hip::DisTensorConsts;
using hip::Workspace;
using hip::WorkspaceLease;
using hip::hipMessage;

constexpr std::uint32_t kMaxEdge = 1u << 16;

static_assert(hip::kDisMaxEpipolarRadius == kMaxEpipolarRadius,
              "HipAnalysisLaunch.h kDisMaxEpipolarRadius must equal DisFlow.h kMaxEpipolarRadius");

constexpr int kMaxLevels = 8;
constexpr double kPyramidSigma = 0.8;

struct Level {
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    std::size_t offset = 0;

    [[nodiscard]] std::size_t pixels() const noexcept { return static_cast<std::size_t>(w) * h; }
};

enum class TapsOutcome {
    Ok,
    Skip,
    TooWide,
};

TapsOutcome buildTaps(double sigma, std::uint32_t w, std::uint32_t h, DisBlurTaps& taps) {
    taps = DisBlurTaps{};
    if (sigma <= 0.0 || w == 0 || h == 0) {
        return TapsOutcome::Skip;
    }
    const int radius = std::max(1, static_cast<int>(std::ceil(3.0 * sigma)));
    if (static_cast<std::uint32_t>(radius) >= w && static_cast<std::uint32_t>(radius) >= h) {
        return TapsOutcome::Skip;
    }
    if (radius > hip::kDisMaxBlurRadius) {
        return TapsOutcome::TooWide;
    }
    const double inv2s2 = 1.0 / (2.0 * sigma * sigma);
    double sum = 0.0;
    for (int i = -radius; i <= radius; ++i) {
        const double weight = std::exp(-static_cast<double>(i) * static_cast<double>(i) * inv2s2);
        taps.k[i + radius] = static_cast<float>(weight);
        sum += weight;
    }
    if (!(sum > 0.0)) {
        return TapsOutcome::Skip;
    }
    const float invSum = static_cast<float>(1.0 / sum);
    for (int i = 0; i < 2 * radius + 1; ++i) {
        taps.k[i] *= invSum;
    }
    taps.radius = radius;
    return TapsOutcome::Ok;
}

std::vector<Level> planPyramid(std::uint32_t w, std::uint32_t h, int levels) {
    std::vector<Level> out;
    out.push_back(Level{w, h, 0});
    const int wanted = std::min(std::max(1, levels), kMaxLevels);
    for (int level = 1; level < wanted; ++level) {
        const Level& prev = out.back();
        if (prev.w / 2 < kMinPyramidEdge || prev.h / 2 < kMinPyramidEdge) {
            break;
        }
        out.push_back(Level{prev.w / 2, prev.h / 2, prev.offset + prev.pixels()});
    }
    return out;
}

DisGrid planGrid(std::uint32_t w, std::uint32_t h, const DisFlowParams& params) {
    DisGrid grid;
    grid.ps = std::max(2, params.patchSize);
    grid.half = grid.ps / 2;
    grid.stride = std::max(1, params.patchStridePx);
    grid.cols = 0;
    grid.rows = 0;
    if (w < static_cast<std::uint32_t>(grid.ps) || h < static_cast<std::uint32_t>(grid.ps)) {
        return grid;
    }
    const int lastX = static_cast<int>(w) - grid.half - 1;
    const int lastY = static_cast<int>(h) - grid.half - 1;
    if (lastX < grid.half || lastY < grid.half) {
        return grid;
    }
    grid.cols = (lastX - grid.half) / grid.stride + 1;
    grid.rows = (lastY - grid.half) / grid.stride + 1;
    return grid;
}

Status launched(hipError_t err, const char* stage) {
    if (err != hipSuccess) {
        return failStatus(ErrorCode::Gpu, hipMessage((std::string("hip dis: ") + stage).c_str(), err));
    }
    return okStatus();
}

struct DisInputs {
    const GrayImage* hostA = nullptr;
    const GrayImage* hostB = nullptr;
    const float* devA = nullptr;
    const float* devB = nullptr;
    std::size_t devPitchFloats = 0;
};

Status validate(std::uint32_t w, std::uint32_t h, const DisFlowParams& params) {
    if (w > kMaxEdge || h > kMaxEdge) {
        return failStatus(ErrorCode::InvalidArgument, "hip dis: image edge beyond the supported maximum");
    }
    if (params.patchSize < 2 || params.iterations < 1) {
        return failStatus(ErrorCode::InvalidArgument, "hip dis: patchSize must be >= 2 and iterations >= 1");
    }
    if (params.patchSize > hip::kDisMaxPatchSize) {
        return failStatus(ErrorCode::Unsupported, "hip dis: patch side " + std::to_string(params.patchSize) +
                                                      " exceeds the GPU limit of " +
                                                      std::to_string(hip::kDisMaxPatchSize));
    }
    return okStatus();
}

Result<BidirFlow> runDis(const WorkspaceLease& lease, const DisInputs& in, std::uint32_t w, std::uint32_t h,
                         const DisFlowParams& params) {
    Workspace& ws = lease.ws();
    const hipStream_t s = lease.stream();
    const std::size_t n0 = static_cast<std::size_t>(w) * h;

    const std::vector<Level> levels = planPyramid(w, h, params.levels);
    const std::size_t pyramidFloats = levels.back().offset + levels.back().pixels();

    std::vector<DisBlurTaps> smoothTaps(levels.size());
    std::vector<TapsOutcome> smoothOutcome(levels.size(), TapsOutcome::Skip);
    for (std::size_t l = 0; l < levels.size(); ++l) {
        smoothOutcome[l] = buildTaps(params.smoothSigmaPx, levels[l].w, levels[l].h, smoothTaps[l]);
        if (smoothOutcome[l] == TapsOutcome::TooWide && planGrid(levels[l].w, levels[l].h, params).cols > 0) {
            return Error{ErrorCode::Unsupported, "hip dis: the flow smoothing sigma needs more than " +
                                                     std::to_string(hip::kDisMaxBlurRadius) + " taps"};
        }
    }
    const DisGrid finest = planGrid(w, h, params);
    const std::size_t maxPatches =
        std::max<std::size_t>(1, static_cast<std::size_t>(finest.cols) * static_cast<std::size_t>(finest.rows));

    for (int i = 0; i < 2; ++i) {
        OSV_TRY(ws.pyramid[i].ensure(pyramidFloats * sizeof(float), "pyramid"));
        OSV_TRY(ws.blurTmp[i].ensure(n0 * sizeof(float), "blur scratch"));
        OSV_TRY(ws.blurred[i].ensure(n0 * sizeof(float), "blurred level"));
        OSV_TRY(ws.gradX[i].ensure(n0 * sizeof(float), "x gradient"));
        OSV_TRY(ws.gradY[i].ensure(n0 * sizeof(float), "y gradient"));
        OSV_TRY(ws.patches[i].ensure(maxPatches * sizeof(DisPatch), "patch grid"));
        OSV_TRY(ws.flowU[i].ensure(n0 * sizeof(float), "flow u"));
        OSV_TRY(ws.flowV[i].ensure(n0 * sizeof(float), "flow v"));
    }
    for (int i = 0; i < 4; ++i) {
        OSV_TRY(ws.flowTmp[i].ensure(n0 * sizeof(float), "flow smoothing scratch"));
    }
    OSV_TRY(ws.okMask.ensure(n0, "consistency mask"));
    OSV_TRY(ws.okCount.ensure(sizeof(unsigned long long), "consistency count"));
    const std::size_t maskOffset = 4u * n0 * sizeof(float);
    const std::size_t countOffset = (maskOffset + n0 + 7u) & ~static_cast<std::size_t>(7u);
    OSV_TRY(ws.down.ensure(countOffset + sizeof(unsigned long long), "download staging"));

    float* pyr[2] = {ws.pyramid[0].as<float>(), ws.pyramid[1].as<float>()};

    const bool applyScale = params.intensityScale != 1.0 && std::isfinite(params.intensityScale) &&
                            params.intensityScale > 0.0;
    const float scale = static_cast<float>(params.intensityScale);
    if (in.hostA != nullptr) {
        OSV_TRY(ws.up.ensure(2u * n0 * sizeof(float), "upload staging"));
        float* up = ws.up.as<float>();
        std::memcpy(up, in.hostA->data.data(), n0 * sizeof(float));
        std::memcpy(up + n0, in.hostB->data.data(), n0 * sizeof(float));
        for (int i = 0; i < 2; ++i) {
            const hipError_t err = hipMemcpyAsync(pyr[i], up + static_cast<std::size_t>(i) * n0, n0 * sizeof(float),
                                                  hipMemcpyHostToDevice, s);
            if (err != hipSuccess) {
                return Error{ErrorCode::Gpu, hipMessage("hip dis: upload", err)};
            }
        }
        OSV_TRY(launched(osvHipDisLaunchScale(pyr[0], w, pyr[1], w, pyr[0], pyr[1], static_cast<int>(w),
                                              static_cast<int>(h), scale, applyScale ? 1 : 0, s),
                         "intensity scale"));
    } else {
        OSV_TRY(launched(osvHipDisLaunchScale(in.devA, in.devPitchFloats, in.devB, in.devPitchFloats, pyr[0], pyr[1],
                                              static_cast<int>(w), static_cast<int>(h), scale, applyScale ? 1 : 0, s),
                         "intensity scale"));
    }

    for (std::size_t l = 1; l < levels.size(); ++l) {
        const Level& src = levels[l - 1];
        const Level& dst = levels[l];
        DisBlurTaps taps;
        const TapsOutcome outcome = buildTaps(kPyramidSigma, src.w, src.h, taps);
        DisPlaneBatch decimate;
        decimate.count = 2;
        if (outcome == TapsOutcome::Ok) {
            DisPlaneBatch rows;
            rows.count = 2;
            DisPlaneBatch cols;
            cols.count = 2;
            for (int i = 0; i < 2; ++i) {
                rows.src[i] = pyr[i] + src.offset;
                rows.dst[i] = ws.blurTmp[i].as<float>();
                cols.src[i] = ws.blurTmp[i].as<float>();
                cols.dst[i] = ws.blurred[i].as<float>();
                decimate.src[i] = ws.blurred[i].as<float>();
                decimate.dst[i] = pyr[i] + dst.offset;
            }
            OSV_TRY(launched(osvHipDisLaunchBlurRows(&rows, static_cast<int>(src.w), static_cast<int>(src.h), &taps, s),
                             "pyramid blur (rows)"));
            OSV_TRY(launched(osvHipDisLaunchBlurCols(&cols, static_cast<int>(src.w), static_cast<int>(src.h), &taps, s),
                             "pyramid blur (columns)"));
        } else {
            for (int i = 0; i < 2; ++i) {
                decimate.src[i] = pyr[i] + src.offset;
                decimate.dst[i] = pyr[i] + dst.offset;
            }
        }
        OSV_TRY(launched(osvHipDisLaunchDecimate(&decimate, static_cast<int>(src.w), static_cast<int>(src.h),
                                                 static_cast<int>(dst.w), static_cast<int>(dst.h), s),
                         "pyramid decimation"));
    }

    DisSolveConsts consts{};
    consts.iterations = std::max(1, params.iterations);
    consts.stepScale = static_cast<float>(params.stepScale);
    consts.minStepPx = params.minStepPx;
    consts.maxDisplacementPx = params.maxDisplacementPx;
    consts.maxPatchSsd = params.maxPatchSsd;
    consts.epipolarRadius = 0;
    consts.epipolarRatio = params.epipolarRatio;
    consts.epipolarMarginCodes = params.epipolarMarginCodes;
    consts.revertOnRunaway = params.revertOnRunaway ? 1 : 0;

    DisTensorConsts tensorConsts{};
    tensorConsts.minTensorDet = params.minTensorDet;
    tensorConsts.tikhonov =
        (params.tensorTikhonov > 0.0 && std::isfinite(params.tensorTikhonov)) ? params.tensorTikhonov : 0.0;
    tensorConsts.epipolarMinTrace = params.epipolarMinTracePerPx * static_cast<double>(finest.ps) * finest.ps;

    DisPairW gx{{ws.gradX[0].as<float>(), ws.gradX[1].as<float>()}};
    DisPairW gy{{ws.gradY[0].as<float>(), ws.gradY[1].as<float>()}};
    DisPatchPair patches{{ws.patches[0].as<DisPatch>(), ws.patches[1].as<DisPatch>()}};
    DisPairW flowU{{ws.flowU[0].as<float>(), ws.flowU[1].as<float>()}};
    DisPairW flowV{{ws.flowV[0].as<float>(), ws.flowV[1].as<float>()}};
    bool haveField = false;
    int fieldW = 0;
    int fieldH = 0;

    for (std::size_t level = levels.size(); level-- > 0;) {
        const Level& lv = levels[level];
        const int lw = static_cast<int>(lv.w);
        const int lh = static_cast<int>(lv.h);
        const DisPair img{{pyr[0] + lv.offset, pyr[1] + lv.offset}};

        OSV_TRY(launched(osvHipDisLaunchGradients(&img, &gx, &gy, lw, lh, s), "gradients"));

        const DisGrid grid = planGrid(lv.w, lv.h, params);
        if (grid.cols <= 0 || grid.rows <= 0) {
            continue;
        }
        const DisPair gxr{{gx.p[0], gx.p[1]}};
        const DisPair gyr{{gy.p[0], gy.p[1]}};
        OSV_TRY(launched(osvHipDisLaunchTensors(&gxr, &gyr, lw, lh, &grid, &tensorConsts, &patches, s),
                         "structure tensors"));
        consts.epipolarRadius = disEpipolarRadius(params, static_cast<int>(level));

        const DisPair from{{img.p[0], img.p[1]}};
        const DisPair to{{img.p[1], img.p[0]}};
        const DisPair coarseU{{flowU.p[0], flowU.p[1]}};
        const DisPair coarseV{{flowV.p[0], flowV.p[1]}};
        OSV_TRY(launched(osvHipDisLaunchSolve(&from, &to, &gxr, &gyr, lw, lh, &grid, &patches, &coarseU, &coarseV,
                                              fieldW, fieldH, haveField ? 1 : 0, &consts, ws.multiprocessors, s),
                         "patch solve"));
        OSV_TRY(launched(osvHipDisLaunchDensify(&patches, &grid, lw, lh, &flowU, &flowV, s), "densify"));

        if (smoothOutcome[level] == TapsOutcome::Ok) {
            DisPlaneBatch rows;
            DisPlaneBatch cols;
            rows.count = 4;
            cols.count = 4;
            float* planes[4] = {flowU.p[0], flowV.p[0], flowU.p[1], flowV.p[1]};
            for (int i = 0; i < 4; ++i) {
                rows.src[i] = planes[i];
                rows.dst[i] = ws.flowTmp[i].as<float>();
                cols.src[i] = ws.flowTmp[i].as<float>();
                cols.dst[i] = planes[i];
            }
            OSV_TRY(launched(osvHipDisLaunchBlurRows(&rows, lw, lh, &smoothTaps[level], s), "flow smoothing (rows)"));
            OSV_TRY(
                launched(osvHipDisLaunchBlurCols(&cols, lw, lh, &smoothTaps[level], s), "flow smoothing (columns)"));
        }
        haveField = true;
        fieldW = lw;
        fieldH = lh;
    }
    if (!haveField) {
        return Error{ErrorCode::Internal, "hip dis: no pyramid level produced a field"};
    }

    const double tol = std::max(0.0, params.consistencyTolPx);
    const double tol2 = tol * tol;
    hipError_t err = hipMemsetAsync(ws.okCount.get(), 0, sizeof(unsigned long long), s);
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipMessage("hip dis: clear count", err)};
    }
    OSV_TRY(launched(osvHipDisLaunchConsistency(flowU.p[0], flowV.p[0], flowU.p[1], flowV.p[1], static_cast<int>(w),
                                                static_cast<int>(h), tol2, ws.okMask.as<std::uint8_t>(),
                                                ws.okCount.as<unsigned long long>(), s),
                     "consistency"));

    auto* down = ws.down.as<unsigned char>();
    const float* sources[4] = {flowU.p[0], flowV.p[0], flowU.p[1], flowV.p[1]};
    for (int i = 0; i < 4; ++i) {
        err = hipMemcpyAsync(down + static_cast<std::size_t>(i) * n0 * sizeof(float), sources[i], n0 * sizeof(float),
                             hipMemcpyDeviceToHost, s);
        if (err != hipSuccess) {
            return Error{ErrorCode::Gpu, hipMessage("hip dis: download field", err)};
        }
    }
    err = hipMemcpyAsync(down + maskOffset, ws.okMask.get(), n0, hipMemcpyDeviceToHost, s);
    if (err == hipSuccess) {
        err = hipMemcpyAsync(down + countOffset, ws.okCount.get(), sizeof(unsigned long long), hipMemcpyDeviceToHost,
                             s);
    }
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipMessage("hip dis: download mask", err)};
    }
    err = hipStreamSynchronize(s);
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipMessage("hip dis: execution", err)};
    }

    BidirFlow out;
    const auto* planesOut = reinterpret_cast<const float*>(down);
    out.forward.w = w;
    out.forward.h = h;
    out.forward.u.assign(planesOut, planesOut + n0);
    out.forward.v.assign(planesOut + n0, planesOut + 2u * n0);
    out.backward.w = w;
    out.backward.h = h;
    out.backward.u.assign(planesOut + 2u * n0, planesOut + 3u * n0);
    out.backward.v.assign(planesOut + 3u * n0, planesOut + 4u * n0);
    out.ok.assign(down + maskOffset, down + maskOffset + n0);
    unsigned long long consistent = 0;
    std::memcpy(&consistent, down + countOffset, sizeof(consistent));
    out.consistent = consistent;
    return out;
}

std::string deviceLabel() {
    const Result<int> dev = hip::currentDevice();
    if (!dev.ok()) {
        return "unknown device";
    }
    hipDeviceProp_t prop{};
    if (hipGetDeviceProperties(&prop, dev.value()) != hipSuccess) {
        return "device " + std::to_string(dev.value());
    }
    std::string label(prop.name);
    if (prop.gcnArchName[0] != '\0') {
        label += " (";
        label += prop.gcnArchName;
        label += ")";
    }
    return label;
}

class HipDisFlowBackend final : public FlowBackend {
public:
    HipDisFlowBackend() = default;

    [[nodiscard]] FlowBackendInfo info() const override {
        FlowBackendInfo out;
        out.kind = FlowBackendKind::ClassicalHip;
        std::string reason;
        out.available = hipAnalysesAvailable(&reason);
        out.detail = out.available ? "Dense Inverse Search (HIP, " + deviceLabel() + ")" : reason;
        out.deterministic = true;
        return out;
    }

    [[nodiscard]] bool isAvailable() const override { return hipAnalysesAvailable(nullptr); }

    [[nodiscard]] Result<BidirFlow> compute(const GrayImage& a, const GrayImage& b, const FlowBackendParams& params,
                                            ThreadPool* pool) override {
        (void)pool;
        DisFlowParams dis = params.dis;
        dis.consistencyTolPx = params.consistencyTolPx;
        return hipDisFlowBidirectional(a, b, dis, nullptr);
    }
};

}  // namespace

namespace hip {

std::unique_ptr<FlowBackend> makeHipDisFlowBackend(const FlowBackendParams& params) {
    (void)params;
    return std::make_unique<HipDisFlowBackend>();
}

void clearStaleHipError() noexcept { (void)hipGetLastError(); }

}  // namespace hip

Result<BidirFlow> hipDisFlowBidirectional(const GrayImage& a, const GrayImage& b, const DisFlowParams& params,
                                          void* stream) {
    try {
        if (!a.valid() || !b.valid()) {
            return Error{ErrorCode::InvalidArgument, "hip dis: an input image is empty or malformed"};
        }
        if (a.w != b.w || a.h != b.h) {
            return Error{ErrorCode::InvalidArgument,
                         "hip dis: size mismatch, " + std::to_string(a.w) + "x" + std::to_string(a.h) + " vs " +
                             std::to_string(b.w) + "x" + std::to_string(b.h)};
        }
        OSV_TRY(validate(a.w, a.h, params));
        hip::clearStaleHipError();
        OSV_TRY_ASSIGN(WorkspaceLease lease, hip::acquireWorkspace(stream));
        DisInputs in;
        in.hostA = &a;
        in.hostB = &b;
        return runDis(lease, in, a.w, a.h, params);
    } catch (const std::bad_alloc&) {
        return Error{ErrorCode::Internal, "hip dis: out of host memory"};
    } catch (const std::exception& e) {
        return Error{ErrorCode::Internal, std::string("hip dis: ") + e.what()};
    } catch (...) {
        return Error{ErrorCode::Internal, "hip dis: unknown exception"};
    }
}

Result<BidirFlow> hipDisFlowBidirectionalDevice(const float* a, const float* b, std::uint32_t w, std::uint32_t h,
                                                std::size_t pitchBytes, const DisFlowParams& params, void* stream) {
    try {
        if (a == nullptr || b == nullptr) {
            return Error{ErrorCode::InvalidArgument, "hip dis: null device image"};
        }
        if (w == 0 || h == 0) {
            return Error{ErrorCode::InvalidArgument, "hip dis: an input image is empty"};
        }
        if (pitchBytes % sizeof(float) != 0 || pitchBytes < static_cast<std::size_t>(w) * sizeof(float)) {
            return Error{ErrorCode::InvalidArgument, "hip dis: row pitch is not a whole row of floats"};
        }
        OSV_TRY(validate(w, h, params));
        hip::clearStaleHipError();
        OSV_TRY_ASSIGN(WorkspaceLease lease, hip::acquireWorkspace(stream));
        DisInputs in;
        in.devA = a;
        in.devB = b;
        in.devPitchFloats = pitchBytes / sizeof(float);
        return runDis(lease, in, w, h, params);
    } catch (const std::bad_alloc&) {
        return Error{ErrorCode::Internal, "hip dis: out of host memory"};
    } catch (const std::exception& e) {
        return Error{ErrorCode::Internal, std::string("hip dis: ") + e.what()};
    } catch (...) {
        return Error{ErrorCode::Internal, "hip dis: unknown exception"};
    }
}

}  // namespace osv::render
