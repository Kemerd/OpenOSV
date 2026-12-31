// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// test_ofx_opencl.cpp - live GPU parity tests for OpenOSV 360 Reframe's
// OpenFX 1.5 OpenCL Buffer and OpenCL Image paths (DaVinci Resolve on AMD / Intel).

#include "OfxTestSupport.h"

#include "OfxCamera.h"

#include <catch2/catch_test_macros.hpp>

#if defined(__APPLE__)
#include <OpenCL/opencl.h>
#else
#ifndef CL_TARGET_OPENCL_VERSION
#define CL_TARGET_OPENCL_VERSION 120
#endif
#include <CL/cl.h>
#endif

#include <cmath>
#include <cstring>
#include <vector>

using namespace osv::ofxtest;

namespace {

struct ClSession {
    cl_device_id device = nullptr;
    cl_context context = nullptr;
    cl_command_queue queue = nullptr;

    ClSession() {
        cl_uint numPlatforms = 0;
        if (clGetPlatformIDs(0, nullptr, &numPlatforms) != CL_SUCCESS || numPlatforms == 0) {
            return;
        }
        std::vector<cl_platform_id> platforms(numPlatforms);
        if (clGetPlatformIDs(numPlatforms, platforms.data(), nullptr) != CL_SUCCESS) {
            return;
        }
        for (cl_platform_id plat : platforms) {
            cl_uint numDevices = 0;
            if (clGetDeviceIDs(plat, CL_DEVICE_TYPE_GPU, 0, nullptr, &numDevices) == CL_SUCCESS && numDevices > 0) {
                std::vector<cl_device_id> devs(numDevices);
                if (clGetDeviceIDs(plat, CL_DEVICE_TYPE_GPU, numDevices, devs.data(), nullptr) == CL_SUCCESS) {
                    device = devs[0];
                    break;
                }
            }
        }
        if (!device) {
            return;
        }
        cl_int err = CL_SUCCESS;
        context = clCreateContext(nullptr, 1, &device, nullptr, nullptr, &err);
        if (err != CL_SUCCESS || !context) {
            context = nullptr;
            return;
        }
        queue = clCreateCommandQueue(context, device, 0, &err);
        if (err != CL_SUCCESS || !queue) {
            clReleaseContext(context);
            context = nullptr;
            queue = nullptr;
        }
    }

    ~ClSession() {
        if (queue) clReleaseCommandQueue(queue);
        if (context) clReleaseContext(context);
    }

    [[nodiscard]] bool ok() const noexcept { return context && queue; }
};

/// Build a deterministic textured equirectangular float RGBA test panorama.
HostImage makeTestEquirect(int w, int h) {
    HostImage img = makeImage(OfxRectI{0, 0, w, h});
    paintPanorama(img);
    return img;
}

double psnrRgba(const HostImage& a, const HostImage& b) {
    double sse = 0.0;
    const int w = a.width();
    const int h = a.height();
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float* pa = a.pixel(x, y);
            const float* pb = b.pixel(x, y);
            for (int c = 0; c < 4; ++c) {
                const double d = static_cast<double>(pa[c]) - static_cast<double>(pb[c]);
                sse += d * d;
            }
        }
    }
    const double mse = sse / (static_cast<double>(w) * static_cast<double>(h) * 4.0);
    return mse > 0.0 ? 10.0 * std::log10(1.0 / mse) : 200.0;
}

}  // namespace

TEST_CASE("OpenFX 1.5 OpenCL Buffer and Image reframe match CPU render", "[ofx][reframe][opencl]") {
    if (MockHost::instance().isVegas()) {
        SKIP("VEGAS does not use OpenFX 1.5 OpenCL render");
    }
    ClSession cl;
    if (!cl.ok()) {
        SKIP("no OpenCL GPU device available");
    }
    Fixture& f = Fixture::get();
    REQUIRE(f.ready);

    constexpr int kSrcW = 512;
    constexpr int kSrcH = 256;
    constexpr int kOutW = 320;
    constexpr int kOutH = 180;

    HostImage srcHost = makeTestEquirect(kSrcW, kSrcH);
    HostImage cpuOut = makeImage(OfxRectI{0, 0, kOutW, kOutH});

    OfxStatus st = kOfxStatFailed;
    auto effect = f.reframe.createInstance(kOfxImageEffectContextFilter, kOutW, kOutH, 29.97, &st);
    REQUIRE(st == kOfxStatOK);
    // Point the DJI camera off-axis to exercise full 3D rotation + spherical warp.
    effect->params.find(osv::ofx::camera::kPan)->d = 37.5;
    effect->params.find(osv::ofx::camera::kTilt)->d = -14.0;
    effect->params.find(osv::ofx::camera::kRoll)->d = 8.0;

    // 1. CPU reference render.
    effect->clip(kOfxImageEffectSimpleSourceClipName)->provide = [&](double, PropertySet& p) {
        srcHost.describe(p);
        return true;
    };
    effect->clip(kOfxImageEffectOutputClipName)->provide = [&](double, PropertySet& p) {
        cpuOut.describe(p);
        return true;
    };
    PluginHarness::RenderArgs cpuArgs;
    cpuArgs.window = OfxRectI{0, 0, kOutW, kOutH};
    REQUIRE(f.reframe.render(*effect, cpuArgs) == kOfxStatOK);

    // 2. OpenCL Buffer path (kOfxImageEffectPropOpenCLRenderSupported).
    {
        cl_int err = CL_SUCCESS;
        const size_t srcBytes = static_cast<size_t>(kSrcW) * static_cast<size_t>(kSrcH) * 16u;
        const size_t dstBytes = static_cast<size_t>(kOutW) * static_cast<size_t>(kOutH) * 16u;
        cl_mem srcBuf = clCreateBuffer(cl.context, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, srcBytes,
                                       srcHost.data(), &err);
        REQUIRE(err == CL_SUCCESS);
        cl_mem dstBuf = clCreateBuffer(cl.context, CL_MEM_WRITE_ONLY, dstBytes, nullptr, &err);
        REQUIRE(err == CL_SUCCESS);

        effect->clip(kOfxImageEffectSimpleSourceClipName)->provide = [&](double, PropertySet& p) {
            srcHost.describe(p);
            p.setPointer(kOfxImagePropData, srcBuf);
            return true;
        };
        effect->clip(kOfxImageEffectOutputClipName)->provide = [&](double, PropertySet& p) {
            cpuOut.describe(p);
            p.setPointer(kOfxImagePropData, dstBuf);
            return true;
        };

        PluginHarness::RenderArgs clArgs;
        clArgs.window = OfxRectI{0, 0, kOutW, kOutH};
        clArgs.setOpenclProps = true;
        clArgs.opencl = true;
        clArgs.clQueue = cl.queue;
        REQUIRE(f.reframe.render(*effect, clArgs) == kOfxStatOK);

        HostImage gpuOut = makeImage(OfxRectI{0, 0, kOutW, kOutH});
        err = clEnqueueReadBuffer(cl.queue, dstBuf, CL_TRUE, 0, dstBytes, gpuOut.data(), 0, nullptr, nullptr);
        REQUIRE(err == CL_SUCCESS);
        clReleaseMemObject(srcBuf);
        clReleaseMemObject(dstBuf);

        const double psnr = psnrRgba(cpuOut, gpuOut);
        INFO("OpenCL Buffer PSNR vs CPU = " << psnr << " dB");
        CHECK(psnr >= 60.0);
    }

    // 3. OpenCL Image path (kOfxImageEffectPropOpenCLSupported).
    {
        cl_int err = CL_SUCCESS;
        cl_image_format fmt{CL_RGBA, CL_FLOAT};
        cl_image_desc srcDesc{};
        srcDesc.image_type = CL_MEM_OBJECT_IMAGE2D;
        srcDesc.image_width = static_cast<size_t>(kSrcW);
        srcDesc.image_height = static_cast<size_t>(kSrcH);
        cl_mem srcImg = clCreateImage(cl.context, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, &fmt, &srcDesc,
                                      srcHost.data(), &err);
        REQUIRE(err == CL_SUCCESS);

        cl_image_desc dstDesc{};
        dstDesc.image_type = CL_MEM_OBJECT_IMAGE2D;
        dstDesc.image_width = static_cast<size_t>(kOutW);
        dstDesc.image_height = static_cast<size_t>(kOutH);
        cl_mem dstImg = clCreateImage(cl.context, CL_MEM_WRITE_ONLY, &fmt, &dstDesc, nullptr, &err);
        REQUIRE(err == CL_SUCCESS);

        effect->clip(kOfxImageEffectSimpleSourceClipName)->provide = [&](double, PropertySet& p) {
            srcHost.describe(p);
            p.setPointer(kOfxImagePropData, nullptr);
            p.setPointer(kOfxImageEffectPropOpenCLImage, srcImg);
            return true;
        };
        effect->clip(kOfxImageEffectOutputClipName)->provide = [&](double, PropertySet& p) {
            cpuOut.describe(p);
            p.setPointer(kOfxImagePropData, nullptr);
            p.setPointer(kOfxImageEffectPropOpenCLImage, dstImg);
            return true;
        };

        PluginHarness::RenderArgs clArgs;
        clArgs.window = OfxRectI{0, 0, kOutW, kOutH};
        clArgs.setOpenclProps = true;
        clArgs.opencl = true;
        clArgs.clQueue = cl.queue;
        REQUIRE(f.reframe.render(*effect, clArgs) == kOfxStatOK);

        HostImage gpuOut = makeImage(OfxRectI{0, 0, kOutW, kOutH});
        const size_t origin[3] = {0, 0, 0};
        const size_t region[3] = {static_cast<size_t>(kOutW), static_cast<size_t>(kOutH), 1};
        err = clEnqueueReadImage(cl.queue, dstImg, CL_TRUE, origin, region, 0, 0, gpuOut.data(), 0, nullptr, nullptr);
        REQUIRE(err == CL_SUCCESS);
        clReleaseMemObject(srcImg);
        clReleaseMemObject(dstImg);

        const double psnr = psnrRgba(cpuOut, gpuOut);
        INFO("OpenCL Image PSNR vs CPU = " << psnr << " dB");
        CHECK(psnr >= 60.0);
    }

    (void)f.reframe.destroyInstance(*effect);
}
