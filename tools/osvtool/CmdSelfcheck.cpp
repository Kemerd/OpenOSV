// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// osvtool selfcheck: a quick health check a user can run on any machine.
// Without a clip it verifies the maths; with a clip it also decodes, checks
// the seam alignment and compares the GPU backends with the CPU reference.

#include "Commands.h"
#include "Pipeline.h"

#include "osv/color/ColorMath.h"
#include "osv/color/ColorParams.h"
#include "osv/color/Cube.h"
#include "osv/color/DlogM.h"
#include "osv/core/Log.h"
#include "osv/core/ThreadPool.h"
#include "osv/geom/Blend.h"
#include "osv/geom/KannalaBrandt5.h"
#include "osv/geom/LensRig.h"
#include "osv/geom/StreamScaling.h"
#include "osv/geom/VirtualCamera.h"
#include "osv/meta/CalibrationSelector.h"
#include "osv/render/CpuRenderer.h"
#include "osv/render/DisFlow.h"
#include "osv/render/RenderParamsBuilder.h"
#include "osv/render/SeamAnalysis.h"
#include "osv/video/PlanarFrame.h"
#if defined(OSV_HAVE_CUDA)
#include "osv/render/CudaAnalysis.h"
#include "osv/render/CudaRenderer.h"
#endif
#if defined(OSV_HAVE_HIP)
#include "osv/render/FlareHip.h"
#include "osv/render/HipAnalysis.h"
#include "osv/render/HipRenderer.h"
#endif
#if defined(OSV_HAVE_OPENCL)
#include "osv/render/OpenClRenderer.h"
#endif
#if defined(OSV_HAVE_METAL)
#include "osv/render/MetalRenderer.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <random>
#include <vector>

namespace osvtool {

using namespace osv;

namespace {

struct SelfcheckOptions {
    PipelineOptions pipeline;
    bool haveFile = false;
};

int g_failures = 0;

void report(const char* name, bool pass, const std::string& detail) {
    std::printf("[%s] %-32s %s\n", pass ? "PASS" : "FAIL", name, log::safe(detail).c_str());
    if (!pass) {
        ++g_failures;
    }
}

void checkMath() {
    // Colour anchors.
    const float hlgHalf = osvHlgOetf(1.0f / 12.0f);
    report("HLG OETF(1/12) == 0.5", std::fabs(hlgHalf - 0.5f) < 1e-5f, std::to_string(hlgHalf));
    const float pq203 = osvPqInverseEotf(203.0f);
    report("PQ(203 nit) == 0.5807", std::fabs(pq203 - 0.5807f) < 5e-4f, std::to_string(pq203));
    const float grey = color::dlogmToLinear(color::kDlogMPocket3, 0.40f);
    report("Pocket3 code 0.40 -> 0.18", std::fabs(grey - 0.18f) < 2e-3f, std::to_string(grey));
    const OsvColorParams hlg = color::makeColorParams(color::kDefaultDlogMFit, color::OutputTransfer::HLG, 0.0f);
    float codes[3] = {0.40f, 0.40f, 0.40f}, lin[3], out[3];
    osvCodeToLinear(&hlg, codes, lin);
    osvLinearToOutput(&hlg, lin, out);
    report("DJI refit code 0.40 -> HLG 0.38", std::fabs(out[1] - 0.380f) < 0.012f, std::to_string(out[1]));

    // Lens round trip with the sample calibration values.
    geom::KannalaBrandt5 kb;
    kb.fx = 1043.8802;
    kb.fy = 1043.6731;
    kb.cx = 1917.0421;
    kb.cy = 1919.1294;
    kb.k = {0.0667397, -0.0128859, 0.0103815, -0.00677581, 0.00098791};
    std::mt19937 rng(12345);
    std::uniform_real_distribution<double> ang(0.0, 6.283185307), rad(0.0, 1800.0);
    double worst = 0.0;
    for (int i = 0; i < 2000; ++i) {
        const double a = ang(rng), r = rad(rng);
        const Vec2d px{kb.cx + r * std::cos(a), kb.cy + r * std::sin(a)};
        auto dir = kb.unproject(px);
        if (!dir.ok()) {
            worst = 1e9;
            break;
        }
        Vec2d back;
        double theta = 0.0;
        if (!kb.project(dir.value(), back, theta)) {
            worst = 1e9;
            break;
        }
        worst = std::max(worst, (back - px).norm());
    }
    report("lens project/unproject < 1e-4 px", worst < 1e-4, std::to_string(worst));

    // LUT round trip.
    const std::filesystem::path lut = std::filesystem::temp_directory_path() / "osv_selfcheck.cube";
    color::CubeOptions co;
    co.size = 33;
    const bool wrote = color::writeCube(lut, hlg, co).ok();
    auto read = color::readCube(lut);
    double maxErr = 0.0;
    if (wrote && read.ok()) {
        // Mildly saturated inputs only: strongly out-of-gamut corners sit on
        // the OETF singularity where trilinear interpolation cannot be exact.
        std::uniform_real_distribution<float> u(0.0f, 1.0f);
        std::uniform_real_distribution<float> sat(0.6f, 1.0f);
        for (int i = 0; i < 500; ++i) {
            const float base = u(rng);
            float in[3] = {base * sat(rng), base * sat(rng), base * sat(rng)}, direct[3], sampled[3];
            float l[3];
            osvCodeToLinear(&hlg, in, l);
            osvLinearToOutput(&hlg, l, direct);
            read.value().sample(in, sampled);
            for (int c = 0; c < 3; ++c) {
                maxErr = std::max(maxErr, static_cast<double>(std::fabs(direct[c] - sampled[c])));
            }
        }
    }
    report("cube write/read (33^3) < 0.03", wrote && read.ok() && maxErr < 0.03, std::to_string(maxErr));
    std::error_code ec;
    std::filesystem::remove(lut, ec);
}

struct SyntheticFrame {
    std::shared_ptr<std::vector<std::uint16_t>> storage;
    video::PlanarFrame16 frame;
};

SyntheticFrame makeSyntheticLensFrame(std::uint32_t w, std::uint32_t h, int lensIndex) {
    SyntheticFrame s;
    const std::uint32_t cw = (w + 1) / 2;
    const std::uint32_t ch = (h + 1) / 2;
    const std::size_t lumaN = static_cast<std::size_t>(w) * h;
    const std::size_t chromaN = static_cast<std::size_t>(cw) * ch;
    s.storage = std::make_shared<std::vector<std::uint16_t>>(lumaN + 2 * chromaN);
    std::uint16_t* yPlane = s.storage->data();
    std::uint16_t* cbPlane = yPlane + lumaN;
    std::uint16_t* crPlane = cbPlane + chromaN;

    const float phase = lensIndex == 0 ? 0.0f : 1.1f;
    for (std::uint32_t y = 0; y < h; ++y) {
        const float fy = static_cast<float>(y) / static_cast<float>(h);
        for (std::uint32_t x = 0; x < w; ++x) {
            const float fx = static_cast<float>(x) / static_cast<float>(w);
            const float v = 0.5f + 0.35f * std::sin(fx * 18.0f + phase) * std::cos(fy * 14.0f - phase);
            const int code = std::clamp(static_cast<int>(std::lround(64.0f + v * 876.0f)), 64, 940);
            yPlane[static_cast<std::size_t>(y) * w + x] = static_cast<std::uint16_t>(code);
        }
    }
    for (std::uint32_t y = 0; y < ch; ++y) {
        const float fy = static_cast<float>(y) / static_cast<float>(ch);
        for (std::uint32_t x = 0; x < cw; ++x) {
            const float fx = static_cast<float>(x) / static_cast<float>(cw);
            const int cb = std::clamp(static_cast<int>(std::lround(512.0f + 160.0f * std::sin(fx * 10.0f + phase))),
                                      64, 960);
            const int cr = std::clamp(static_cast<int>(std::lround(512.0f + 160.0f * std::cos(fy * 10.0f - phase))),
                                      64, 960);
            cbPlane[static_cast<std::size_t>(y) * cw + x] = static_cast<std::uint16_t>(cb);
            crPlane[static_cast<std::size_t>(y) * cw + x] = static_cast<std::uint16_t>(cr);
        }
    }

    s.frame.width = w;
    s.frame.height = h;
    s.frame.chromaW = cw;
    s.frame.chromaH = ch;
    s.frame.plane = {yPlane, cbPlane, crPlane};
    s.frame.strideElems = {w, cw, cw};
    s.frame.bitDepth = 10;
    s.frame.bitShift = 0;
    s.frame.chromaInterleaved = false;
    s.frame.narrowRange = true;
    s.frame.owner = s.storage;
    return s;
}

Result<geom::LensRig> makeSyntheticRig(int streamW) {
    meta::CalibrationSet cal;
    auto fill = [](meta::DewarpParams& d, float fx, float fy, float cx, float cy, const float k[5], float qw, float qx,
                   float qy, float qz) {
        d.fx = fx;
        d.fy = fy;
        d.cx = cx;
        d.cy = cy;
        for (int i = 0; i < 5; ++i) {
            d.k[static_cast<std::size_t>(i)] = k[i];
        }
        d.width = 3840;
        d.height = 3840;
        d.camExtriQ.w = qw;
        d.camExtriQ.x = qx;
        d.camExtriQ.y = qy;
        d.camExtriQ.z = qz;
        d.camExtriQ.present = true;
        for (int b = 1; b <= 11; ++b) {
            d.present.set(static_cast<std::size_t>(b));
        }
        d.present.set(28);
    };
    const float ks[5] = {0.0667397f, -0.0128859f, 0.0103815f, -0.00677581f, 0.00098791f};
    const float km[5] = {0.0613421f, -0.00480161f, 0.00444291f, -0.00452633f, 0.00066212f};
    fill(cal.slave, 1043.8802f, 1043.6731f, 1917.0421f, 1919.1294f, ks, 0.0026615f, 0.0019091f, -0.7056412f, 0.7085618f);
    fill(cal.master, 1043.0103f, 1042.9268f, 1908.8036f, 1918.7257f, km, 0.7036960f, 0.7103991f, -0.0046943f, -0.0110939f);
    cal.sourceSlave = "synthetic";
    cal.sourceMaster = "synthetic";
    const double dfl = 829.3612 * (streamW / 3000.0);
    OSV_TRY_ASSIGN(geom::StreamScaling scaling,
                   geom::StreamScaling::derive(streamW, streamW, 3840, 3840, dfl, 1043.445, streamW / 3776.0, nullptr));
    return geom::LensRig::build(cal, scaling, geom::FocalSource::DigitalFocalLength, dfl, geom::ExtrinsicConvention{});
}

void makeSyntheticDisBandPair(render::GrayImage& a, render::GrayImage& b) {
    constexpr std::uint32_t kW = 256;
    constexpr std::uint32_t kH = 64;
    a.w = b.w = kW;
    a.h = b.h = kH;
    a.data.resize(static_cast<std::size_t>(kW) * kH);
    b.data.resize(static_cast<std::size_t>(kW) * kH);
    auto pattern = [](float x, float y) {
        const float v = 0.5f + 0.22f * std::sin(x * 0.23f) * std::cos(y * 0.31f) +
                        0.15f * std::cos((x + y) * 0.41f) + 0.10f * std::sin((x * 0.71f - y * 0.53f));
        return std::clamp(v, 0.0f, 1.0f);
    };
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * kW + x;
            a.data[idx] = pattern(static_cast<float>(x), static_cast<float>(y));
            // Known 2-D shift (+2.0 px in x, +1.5 px in y).
            b.data[idx] = pattern(static_cast<float>(x) - 2.0f, static_cast<float>(y) - 1.5f);
        }
    }
}

void compareDisFlowResult(const char* label, const render::BidirFlow& ref, const render::BidirFlow& gpu) {
    if (!gpu.valid() || gpu.forward.w != ref.forward.w || gpu.forward.h != ref.forward.h) {
        report(label, false, "invalid or mismatched flow dimensions");
        return;
    }
    double maxDiff = 0.0;
    std::size_t maskMismatches = 0;
    const std::size_t n = ref.forward.u.size();
    for (std::size_t i = 0; i < n; ++i) {
        maxDiff = std::max(maxDiff, static_cast<double>(std::fabs(ref.forward.u[i] - gpu.forward.u[i])));
        maxDiff = std::max(maxDiff, static_cast<double>(std::fabs(ref.forward.v[i] - gpu.forward.v[i])));
        maxDiff = std::max(maxDiff, static_cast<double>(std::fabs(ref.backward.u[i] - gpu.backward.u[i])));
        maxDiff = std::max(maxDiff, static_cast<double>(std::fabs(ref.backward.v[i] - gpu.backward.v[i])));
        if (ref.ok[i] != gpu.ok[i]) {
            ++maskMismatches;
        }
    }
    const bool pass = maxDiff < 1e-4 && maskMismatches == 0 && gpu.consistent > 0;
    report(label, pass,
           "maxDiff=" + std::to_string(maxDiff) + " px, consistent=" + std::to_string(gpu.consistent) + "/" +
               std::to_string(n) + ", maskMismatches=" + std::to_string(maskMismatches));
}

void checkGpuBackends(const PipelineOptions& po, const render::RenderJob& job, const render::ImageRGBAf& ref,
                      ThreadPool& pool) {
    render::GrayImage bandA, bandB;
    makeSyntheticDisBandPair(bandA, bandB);
    render::DisFlowParams disParams;
    auto cpuFlow = render::disFlowBidirectional(bandA, bandB, disParams, &pool);

#if defined(OSV_HAVE_CUDA)
    {
        std::string reason;
        if (render::CudaRenderer::available(&reason)) {
            auto r = render::CudaRenderer::create(0);
            if (r.ok()) {
                auto img = r.value()->render(job);
                if (img.ok()) {
                    const auto stats = render::compareImages16(ref, img.value());
                    report("cuda parity PSNR >= 60 dB", stats.psnrDb >= 60.0, std::to_string(stats.psnrDb) + " dB");
                } else {
                    report("cuda render", false, img.error().toString());
                }
            } else {
                report("cuda create", false, r.error().toString());
            }
            std::string analysisReason;
            const bool analysisOk = render::cudaAnalysesAvailable(&analysisReason);
            report("cuda analysis kernels loadable", analysisOk,
                   analysisOk ? "ok (DIS flow + band shading)" : analysisReason);
            if (analysisOk && cpuFlow.ok()) {
                auto gpuFlow = render::cudaDisFlowBidirectional(bandA, bandB, disParams);
                if (gpuFlow.ok()) {
                    compareDisFlowResult("cuda DIS flow parity vs CPU", cpuFlow.value(), gpuFlow.value());
                } else {
                    report("cuda DIS flow parity vs CPU", false, gpuFlow.error().toString());
                }
            }
        } else {
            std::printf("[SKIP] cuda: %s\n", log::safe(reason).c_str());
        }
    }
#endif
#if defined(OSV_HAVE_HIP)
    {
        std::string reason;
        if (render::HipRenderer::available(&reason)) {
            auto r = render::HipRenderer::create(0);
            if (r.ok()) {
                auto img = r.value()->render(job);
                if (img.ok()) {
                    const auto stats = render::compareImages16(ref, img.value());
                    report("hip parity PSNR >= 60 dB", stats.psnrDb >= 60.0,
                           std::to_string(stats.psnrDb) + " dB (" + render::HipRenderer::deviceName(0) + ")");
                } else {
                    report("hip render", false, img.error().toString());
                }
            } else {
                report("hip create", false, r.error().toString());
            }
            std::string analysisReason;
            const bool analysisOk = render::hipAnalysesAvailable(&analysisReason);
            report("hip analysis kernels loadable", analysisOk,
                   analysisOk ? "ok (DIS flow + band shading)" : analysisReason);
            std::string flareReason;
            const bool flareOk = render::hipFlareAvailable(&flareReason);
            report("hip flare kernel loadable", flareOk, flareOk ? "ok" : flareReason);
            if (analysisOk && cpuFlow.ok()) {
                auto gpuFlow = render::hipDisFlowBidirectional(bandA, bandB, disParams);
                if (gpuFlow.ok()) {
                    compareDisFlowResult("hip DIS flow parity vs CPU", cpuFlow.value(), gpuFlow.value());
                } else {
                    report("hip DIS flow parity vs CPU", false, gpuFlow.error().toString());
                }
            }
        } else {
            std::printf("[SKIP] hip: %s\n", log::safe(reason).c_str());
        }
    }
#endif
#if defined(OSV_HAVE_OPENCL)
    {
        // Honour any `--cl-device` override before creating the OpenCL renderer.
        render::OpenClRenderer::setPreferredDevice(po.clDevice);
        std::string reason;
        if (render::OpenClRenderer::available(&reason)) {
            auto r = render::OpenClRenderer::create(0);
            if (r.ok()) {
                auto img = r.value()->render(job);
                if (img.ok()) {
                    const auto stats = render::compareImages16(ref, img.value());
                    report("opencl parity PSNR >= 60 dB", stats.psnrDb >= 60.0,
                           std::to_string(stats.psnrDb) + " dB (" + r.value()->activeDeviceName() + ")");
                } else {
                    report("opencl render", false, img.error().toString());
                }
            } else {
                report("opencl create", false, r.error().toString());
            }
        } else {
            std::printf("[SKIP] opencl: %s\n", log::safe(reason).c_str());
        }
    }
#endif
#if defined(OSV_HAVE_METAL)
    {
        std::string reason;
        if (render::MetalRenderer::available(&reason)) {
            auto r = render::MetalRenderer::create(0);
            if (r.ok()) {
                auto img = r.value()->render(job);
                if (img.ok()) {
                    const auto stats = render::compareImages16(ref, img.value());
                    report("metal parity PSNR >= 60 dB", stats.psnrDb >= 60.0, std::to_string(stats.psnrDb) + " dB");
                } else {
                    report("metal render", false, img.error().toString());
                }
            } else {
                report("metal create", false, r.error().toString());
            }
        } else {
            std::printf("[SKIP] metal: %s\n", log::safe(reason).c_str());
        }
    }
#endif
}

void checkSyntheticGpu(const PipelineOptions& po) {
    constexpr int kStreamW = 512;
    auto rig = makeSyntheticRig(kStreamW);
    if (!rig.ok()) {
        report("build synthetic rig", false, rig.error().toString());
        return;
    }
    SyntheticFrame s0 = makeSyntheticLensFrame(kStreamW, kStreamW, 0);
    SyntheticFrame s1 = makeSyntheticLensFrame(kStreamW, kStreamW, 1);
    video::FramePair pair;
    pair.lens[0] = s0.frame;
    pair.lens[1] = s1.frame;

    geom::VirtualCamera cam;
    cam.projection = geom::Projection::Equirect;
    cam.w = 640;
    cam.h = 320;
    const OsvColorParams color = color::makeColorParams(color::kDefaultDlogMFit, color::OutputTransfer::HLG, 0.0f);
    geom::BlendParams blend;

    auto job = render::RenderParamsBuilder().rig(rig.value()).camera(cam).color(color).blend(blend).build(pair);
    if (!job.ok()) {
        report("build synthetic render job", false, job.error().toString());
        return;
    }
    ThreadPool pool(0);
    render::CpuRenderer cpu(pool);
    auto ref = cpu.render(job.value());
    report("cpu synthetic render", ref.ok(), ref.ok() ? "640x320 equirect" : ref.error().toString());
    if (!ref.ok()) {
        return;
    }
    checkGpuBackends(po, job.value(), ref.value(), pool);
}

void checkClip(const PipelineOptions& po) {
    PipelineOptions opt = po;
    opt.device = "cpu";
    opt.hostFramesRequired = true;  // the seam NCC check reads host planes
    auto pipe = Pipeline::open(opt, true);
    report("open clip", pipe.ok(), pipe.ok() ? pipe.value()->format.cameraModel : pipe.error().toString());
    if (!pipe.ok()) {
        return;
    }
    Pipeline& P = *pipe.value();
    report("metadata: color mode", P.format.colorModeFromMetadata, std::string(meta::colorModeName(P.format.colorMode)));
    report("metadata: calibration", true, P.calibration.sourceSlave + " / " + P.calibration.sourceMaster);

    auto pair = P.reader->read(0);
    report("decode frame 0", pair.ok(),
           pair.ok() ? std::to_string(pair.value().lens[0].width) + "x" + std::to_string(pair.value().lens[0].height)
                     : pair.error().toString());
    if (!pair.ok()) {
        return;
    }

    render::BandParams band;
    band.bandHalfDeg = 4.0;
    auto ncc = render::overlapNcc(P.rig, pair.value(), P.blendParams, band, *P.pool);
    report("seam overlap NCC >= 0.8", ncc.ok() && ncc.value() >= 0.8, ncc.ok() ? std::to_string(ncc.value()) : ncc.error().toString());

    // GPU parity.
    geom::VirtualCamera cam;
    cam.w = 1280;
    cam.h = 720;
    cam.hfovDeg = 100;
    auto job = render::RenderParamsBuilder().rig(P.rig).camera(cam).color(P.color).blend(P.blendParams).build(pair.value());
    if (!job.ok()) {
        report("build render job", false, job.error().toString());
        return;
    }
    render::CpuRenderer cpu(*P.pool);
    auto ref = cpu.render(job.value());
    report("cpu render", ref.ok(), ref.ok() ? "ok" : ref.error().toString());
    if (!ref.ok()) {
        return;
    }
    checkGpuBackends(po, job.value(), ref.value(), *P.pool);
}

int runSelfcheck(const SelfcheckOptions& o) {
    g_failures = 0;
    checkMath();
    if (o.haveFile) {
        checkClip(o.pipeline);
    } else {
        checkSyntheticGpu(o.pipeline);
    }
    std::printf("%s (%d failure%s)\n", g_failures == 0 ? "ALL CHECKS PASSED" : "CHECKS FAILED", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? kExitOk : kExitRuntime;
}

}  // namespace

void registerSelfcheckCommand(CLI::App& app, CommandContext& ctx) {
    auto opt = std::make_shared<SelfcheckOptions>();
    CLI::App* sub = app.add_subcommand("selfcheck", "Verify maths, decoding, seam alignment and GPU parity");
    sub->add_option("file", opt->pipeline.input, "Optional .OSV clip to test with")->each([opt](const std::string&) {
        opt->haveFile = true;
    });
    sub->add_option("--cl-device", opt->pipeline.clDevice,
                    "OpenCL device index (0, 1, ...) or name/vendor substring (overrides OSV_CL_DEVICE)");
    sub->callback([opt, &ctx]() { ctx.exitCode = runSelfcheck(*opt); });
}

}  // namespace osvtool
