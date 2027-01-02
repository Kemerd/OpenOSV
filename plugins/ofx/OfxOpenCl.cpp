// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// OfxOpenCl.cpp - OpenFX 1.5 OpenCL buffer & image reframe kernels.
//
// Reuses the exact embedded osv_cl_preamble_text / osv_cl_colormath_text /
// osv_cl_kernel_h_text compiled by osv_render_opencl so every projection
// (Rectilinear, Fisheye, Stereographic, Eye-Offset, DJI Crystal Ball, PAR)
// stays bit-for-bit aligned with CPU, CUDA, and HIP.

#include "OfxOpenCl.h"

#include "PluginLog.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#if defined(OSV_OFX_HAVE_OPENCL)
#if defined(__APPLE__)
#include <OpenCL/opencl.h>
#else
#include <CL/cl.h>
#endif
#endif

#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#if defined(OSV_OFX_HAVE_OPENCL)
extern const char* const osv_cl_preamble_text;
extern const size_t osv_cl_preamble_size;
extern const char* const osv_cl_colormath_text;
extern const size_t osv_cl_colormath_size;
extern const char* const osv_cl_kernel_h_text;
extern const size_t osv_cl_kernel_h_size;
#endif

namespace osv::ofx::opencl {

using osv::premiere::PluginLog;

bool runtimePresent() noexcept {
#if !defined(OSV_OFX_HAVE_OPENCL)
    return false;
#elif defined(_WIN32)
    if (::GetModuleHandleW(L"OpenCL.dll")) {
        return true;
    }
    HMODULE probe = ::LoadLibraryExW(L"OpenCL.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!probe) {
        probe = ::LoadLibraryW(L"OpenCL.dll");
    }
    return probe != nullptr;
#else
    return true;
#endif
}

#if defined(OSV_OFX_HAVE_OPENCL)

namespace {

/// OpenCL C kernels appended right after osv_kernel.h.
/// OsvOfxTarget is passed via plain scalar ints so the struct layout never
/// diverges between host and device compilers.
const char kOfxOpenClKernels[] = R"CL(

__kernel void osvOfxReframeClBuffer(const OsvReframeParams params,
                                    const OsvRgbaSource source,
                                    __global const uchar* srcData,
                                    __global uchar* dstData,
                                    int boundsX1, int boundsY1,
                                    int windowX1, int windowY1,
                                    int windowW, int windowH,
                                    int frameX1, int frameY2,
                                    int rowBytes) {
    const int wx = (int)get_global_id(0);
    const int wy = (int)get_global_id(1);
    if (wx >= windowW || wy >= windowH) {
        return;
    }
    const int x = windowX1 + wx;
    const int y = windowY1 + wy;
    const int camX = x - frameX1;
    const int camY = frameY2 - 1 - y;

    float rgba[4];
    osvReframeEquirectPixel(&params, &source, (const __global void*)srcData, camX, camY, rgba);

    const long rowOffset = (long)(y - boundsY1) * (long)rowBytes;
    __global float* texel = (__global float*)(dstData + rowOffset) + (long)(x - boundsX1) * 4L;
    texel[0] = rgba[0];
    texel[1] = rgba[1];
    texel[2] = rgba[2];
    texel[3] = rgba[3];
}

__kernel void osvOfxReframeClImage(const OsvReframeParams params,
                                   int srcW, int srcH, int srcFlipY, int srcIsBgra,
                                   __read_only image2d_t srcImg,
                                   __write_only image2d_t dstImg,
                                   int boundsX1, int boundsY1,
                                   int windowX1, int windowY1,
                                   int windowW, int windowH,
                                   int frameX1, int frameY2) {
    const int wx = (int)get_global_id(0);
    const int wy = (int)get_global_id(1);
    if (wx >= windowW || wy >= windowH) {
        return;
    }
    const int x = windowX1 + wx;
    const int y = windowY1 + wy;
    const int px = x - frameX1;
    const int py = frameY2 - 1 - y;

    float4 outVal = (float4)(0.0f, 0.0f, 0.0f, 0.0f);
    if (srcW > 0 && srcH > 0 && params.outW > 0 && params.outH > 0 &&
        params.viewW > 0 && params.viewH > 0 &&
        px >= 0 && py >= 0 && px < params.outW && py < params.outH) {
        const int lx = px - params.viewX;
        const int ly = py - params.viewY;
        if (lx >= 0 && ly >= 0 && lx < params.viewW && ly < params.viewH) {
            float W = (float)params.viewW;
            const float H = (float)params.viewH;
            float nx = ((float)lx + 0.5f) - 0.5f * W;
            const float ny = 0.5f * H - ((float)ly + 0.5f);
            osvApplyPixelAspect(params.pixelAspect, &nx, &W);
            float dView[3];
            if (osvViewRay(params.projection, params.focalPx, params.eyeOffset,
                           params.tanHalfH, params.tanHalfV, W, H, nx, ny, dView)) {
                float dBody[3];
                osvMat3MulVec(params.Rout, dView, dBody);

                const float sW = (float)srcW;
                const float sH = (float)srcH;
                const float lon = atan2f(dBody[0], dBody[1]);
                const float lat = asinf(osvClampf(dBody[2], -1.0f, 1.0f));
                const float fx = (lon / OSV_KERNEL_TWO_PI + 0.5f) * sW - 0.5f;
                const float fy = (0.5f - lat / OSV_KERNEL_PI) * sH - 0.5f;
                const float flx = floorf(fx);
                const float fly = floorf(fy);
                const float tx = fx - flx;
                const float ty = fy - fly;
                const int x0 = (int)flx;
                const int y0 = (int)fly;
                const int xa = osvWrapIndex(x0, srcW);
                const int xb = osvWrapIndex(x0 + 1, srcW);
                const int ya = y0 < 0 ? 0 : (y0 >= srcH ? srcH - 1 : y0);
                const int yb = (y0 + 1) < 0 ? 0 : ((y0 + 1) >= srcH ? srcH - 1 : y0 + 1);
                const int mya = srcFlipY ? (srcH - 1 - ya) : ya;
                const int myb = srcFlipY ? (srcH - 1 - yb) : yb;

                const sampler_t smp = CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_CLAMP_TO_EDGE | CLK_FILTER_NEAREST;
                float4 a = read_imagef(srcImg, smp, (int2)(xa, mya));
                float4 b = read_imagef(srcImg, smp, (int2)(xb, mya));
                float4 c = read_imagef(srcImg, smp, (int2)(xa, myb));
                float4 d = read_imagef(srcImg, smp, (int2)(xb, myb));
                float4 top = a + (b - a) * tx;
                float4 bot = c + (d - c) * tx;
                float4 res = top + (bot - top) * ty;
                if (srcIsBgra) {
                    outVal = (float4)(res.z, res.y, res.x, res.w);
                } else {
                    outVal = res;
                }
                if (params.fillAlphaOne) {
                    outVal.w = 1.0f;
                }
            }
        }
    }

    write_imagef(dstImg, (int2)(x - boundsX1, y - boundsY1), outVal);
}
)CL";

struct CachedProgram {
    cl_context context = nullptr;
    cl_device_id device = nullptr;
    cl_program program = nullptr;
    cl_kernel bufKernel = nullptr;
    cl_kernel imgKernel = nullptr;
};

std::mutex g_progMutex;
std::vector<CachedProgram> g_programs;
constexpr std::size_t kMaxPrograms = 16;

std::string clErr(const char* what, cl_int err) {
    return std::string(what ? what : "OpenCL") + ": error " + std::to_string(static_cast<int>(err));
}

void destroyCached(CachedProgram& entry) noexcept {
    if (entry.bufKernel) {
        (void)clReleaseKernel(entry.bufKernel);
        entry.bufKernel = nullptr;
    }
    if (entry.imgKernel) {
        (void)clReleaseKernel(entry.imgKernel);
        entry.imgKernel = nullptr;
    }
    if (entry.program) {
        (void)clReleaseProgram(entry.program);
        entry.program = nullptr;
    }
    if (entry.context) {
        (void)clReleaseContext(entry.context);
        entry.context = nullptr;
    }
    entry.device = nullptr;
}

bool programFor(cl_command_queue queue, CachedProgram& out, std::string& error) {
    if (!queue) {
        error = "null OpenCL command queue";
        return false;
    }
    cl_context context = nullptr;
    cl_device_id device = nullptr;
    cl_int err = clGetCommandQueueInfo(queue, CL_QUEUE_CONTEXT, sizeof(context), &context, nullptr);
    if (err != CL_SUCCESS || !context) {
        error = clErr("clGetCommandQueueInfo(CL_QUEUE_CONTEXT)", err);
        return false;
    }
    err = clGetCommandQueueInfo(queue, CL_QUEUE_DEVICE, sizeof(device), &device, nullptr);
    if (err != CL_SUCCESS || !device) {
        error = clErr("clGetCommandQueueInfo(CL_QUEUE_DEVICE)", err);
        return false;
    }

    std::lock_guard<std::mutex> lock(g_progMutex);
    for (const auto& entry : g_programs) {
        if (entry.context == context && entry.device == device && entry.bufKernel && entry.imgKernel) {
            out = entry;
            return true;
        }
    }

    const char* sources[4] = {
        osv_cl_preamble_text,
        osv_cl_colormath_text,
        osv_cl_kernel_h_text,
        kOfxOpenClKernels,
    };
    const size_t lengths[4] = {
        osv_cl_preamble_size,
        osv_cl_colormath_size,
        osv_cl_kernel_h_size,
        std::strlen(kOfxOpenClKernels),
    };

    cl_program program = clCreateProgramWithSource(context, 4, sources, lengths, &err);
    if (err != CL_SUCCESS || !program) {
        error = clErr("clCreateProgramWithSource", err);
        return false;
    }

    err = clBuildProgram(program, 1, &device,
                         "-cl-std=CL1.2 -cl-fp32-correctly-rounded-divide-sqrt -cl-single-precision-constant",
                         nullptr, nullptr);
    if (err != CL_SUCCESS) {
        // Retry without optional FP32 flags if the driver does not support them,
        // keeping -cl-std=CL1.2 so OpenCL 3.0 compilers (NVIDIA/Intel) do not
        // default to generic address spaces that reject OSV_PRIVATE pointers.
        err = clBuildProgram(program, 1, &device, "-cl-std=CL1.2", nullptr, nullptr);
    }
    if (err != CL_SUCCESS) {
        size_t logLen = 0;
        (void)clGetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG, 0, nullptr, &logLen);
        std::string buildLog;
        if (logLen > 1 && logLen < 16384) {
            buildLog.resize(logLen);
            (void)clGetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG, logLen, buildLog.data(), nullptr);
        }
        (void)clReleaseProgram(program);
        error = clErr("clBuildProgram", err) + (buildLog.empty() ? "" : (": " + buildLog));
        return false;
    }

    cl_kernel bufKernel = clCreateKernel(program, "osvOfxReframeClBuffer", &err);
    if (err != CL_SUCCESS || !bufKernel) {
        (void)clReleaseProgram(program);
        error = clErr("clCreateKernel(osvOfxReframeClBuffer)", err);
        return false;
    }
    cl_kernel imgKernel = clCreateKernel(program, "osvOfxReframeClImage", &err);
    if (err != CL_SUCCESS || !imgKernel) {
        (void)clReleaseKernel(bufKernel);
        (void)clReleaseProgram(program);
        error = clErr("clCreateKernel(osvOfxReframeClImage)", err);
        return false;
    }

    (void)clRetainContext(context);
    if (g_programs.size() >= kMaxPrograms) {
        destroyCached(g_programs.front());
        g_programs.erase(g_programs.begin());
    }
    CachedProgram entry{context, device, program, bufKernel, imgKernel};
    g_programs.push_back(entry);
    PluginLog::info("ofx/opencl: compiled OpenOSV 360 Reframe OpenCL kernels for context {} device {}",
                    static_cast<const void*>(context), static_cast<const void*>(device));
    out = entry;
    return true;
}

}  // namespace

bool launchReframeBuffer(const OsvReframeParams& params, const OsvRgbaSource& source, void* srcBuf, void* dstBuf,
                         const OsvOfxTarget& target, void* commandQueue, std::string& error) noexcept {
    try {
        if (!srcBuf || !dstBuf) {
            error = "null OpenCL buffer";
            return false;
        }
        if (target.windowW <= 0 || target.windowH <= 0) {
            return true;
        }
        if (source.pitchBytes <= 0 || target.rowBytes <= 0) {
            error = "negative pitch is not supported on OpenCL buffers";
            return false;
        }
        if (!runtimePresent()) {
            error = "OpenCL.dll is not available";
            return false;
        }
        cl_command_queue queue = static_cast<cl_command_queue>(commandQueue);
        CachedProgram prog;
        if (!programFor(queue, prog, error)) {
            return false;
        }

        // OpenCL kernel argument binding is stateful per cl_kernel object;
        // clone or serialize via g_progMutex across concurrent render threads.
        std::lock_guard<std::mutex> lock(g_progMutex);
        cl_kernel k = prog.bufKernel;
        cl_mem srcMem = static_cast<cl_mem>(srcBuf);
        cl_mem dstMem = static_cast<cl_mem>(dstBuf);
        cl_int err = CL_SUCCESS;
        err |= clSetKernelArg(k, 0, sizeof(OsvReframeParams), &params);
        err |= clSetKernelArg(k, 1, sizeof(OsvRgbaSource), &source);
        err |= clSetKernelArg(k, 2, sizeof(cl_mem), &srcMem);
        err |= clSetKernelArg(k, 3, sizeof(cl_mem), &dstMem);
        err |= clSetKernelArg(k, 4, sizeof(cl_int), &target.boundsX1);
        err |= clSetKernelArg(k, 5, sizeof(cl_int), &target.boundsY1);
        err |= clSetKernelArg(k, 6, sizeof(cl_int), &target.windowX1);
        err |= clSetKernelArg(k, 7, sizeof(cl_int), &target.windowY1);
        err |= clSetKernelArg(k, 8, sizeof(cl_int), &target.windowW);
        err |= clSetKernelArg(k, 9, sizeof(cl_int), &target.windowH);
        err |= clSetKernelArg(k, 10, sizeof(cl_int), &target.frameX1);
        err |= clSetKernelArg(k, 11, sizeof(cl_int), &target.frameY2);
        err |= clSetKernelArg(k, 12, sizeof(cl_int), &target.rowBytes);
        if (err != CL_SUCCESS) {
            error = clErr("clSetKernelArg(buffer)", err);
            return false;
        }

        const size_t local[2] = {OSV_OFX_BLOCK_X, OSV_OFX_BLOCK_Y};
        const size_t global[2] = {
            ((static_cast<size_t>(target.windowW) + local[0] - 1u) / local[0]) * local[0],
            ((static_cast<size_t>(target.windowH) + local[1] - 1u) / local[1]) * local[1],
        };
        err = clEnqueueNDRangeKernel(queue, k, 2, nullptr, global, local, 0, nullptr, nullptr);
        if (err != CL_SUCCESS) {
            error = clErr("clEnqueueNDRangeKernel(buffer)", err);
            return false;
        }
        return true;
    } catch (...) {
        error = "exception while launching OpenCL buffer reframe kernel";
        return false;
    }
}

bool launchReframeImage(const OsvReframeParams& params, const OsvRgbaSource& source, void* srcImg, void* dstImg,
                        const OsvOfxTarget& target, void* commandQueue, std::string& error) noexcept {
    try {
        if (!srcImg || !dstImg) {
            error = "null OpenCL image";
            return false;
        }
        if (target.windowW <= 0 || target.windowH <= 0) {
            return true;
        }
        if (!runtimePresent()) {
            error = "OpenCL.dll is not available";
            return false;
        }
        cl_command_queue queue = static_cast<cl_command_queue>(commandQueue);
        CachedProgram prog;
        if (!programFor(queue, prog, error)) {
            return false;
        }

        std::lock_guard<std::mutex> lock(g_progMutex);
        cl_kernel k = prog.imgKernel;
        cl_mem srcMem = static_cast<cl_mem>(srcImg);
        cl_mem dstMem = static_cast<cl_mem>(dstImg);
        const cl_int srcW = source.w;
        const cl_int srcH = source.h;
        const cl_int srcFlipY = source.flipY;
        const cl_int srcIsBgra = source.isBgra;
        cl_int err = CL_SUCCESS;
        err |= clSetKernelArg(k, 0, sizeof(OsvReframeParams), &params);
        err |= clSetKernelArg(k, 1, sizeof(cl_int), &srcW);
        err |= clSetKernelArg(k, 2, sizeof(cl_int), &srcH);
        err |= clSetKernelArg(k, 3, sizeof(cl_int), &srcFlipY);
        err |= clSetKernelArg(k, 4, sizeof(cl_int), &srcIsBgra);
        err |= clSetKernelArg(k, 5, sizeof(cl_mem), &srcMem);
        err |= clSetKernelArg(k, 6, sizeof(cl_mem), &dstMem);
        err |= clSetKernelArg(k, 7, sizeof(cl_int), &target.boundsX1);
        err |= clSetKernelArg(k, 8, sizeof(cl_int), &target.boundsY1);
        err |= clSetKernelArg(k, 9, sizeof(cl_int), &target.windowX1);
        err |= clSetKernelArg(k, 10, sizeof(cl_int), &target.windowY1);
        err |= clSetKernelArg(k, 11, sizeof(cl_int), &target.windowW);
        err |= clSetKernelArg(k, 12, sizeof(cl_int), &target.windowH);
        err |= clSetKernelArg(k, 13, sizeof(cl_int), &target.frameX1);
        err |= clSetKernelArg(k, 14, sizeof(cl_int), &target.frameY2);
        if (err != CL_SUCCESS) {
            error = clErr("clSetKernelArg(image)", err);
            return false;
        }

        const size_t local[2] = {OSV_OFX_BLOCK_X, OSV_OFX_BLOCK_Y};
        const size_t global[2] = {
            ((static_cast<size_t>(target.windowW) + local[0] - 1u) / local[0]) * local[0],
            ((static_cast<size_t>(target.windowH) + local[1] - 1u) / local[1]) * local[1],
        };
        err = clEnqueueNDRangeKernel(queue, k, 2, nullptr, global, local, 0, nullptr, nullptr);
        if (err != CL_SUCCESS) {
            error = clErr("clEnqueueNDRangeKernel(image)", err);
            return false;
        }
        return true;
    } catch (...) {
        error = "exception while launching OpenCL image reframe kernel";
        return false;
    }
}

void releasePrograms() noexcept {
    std::lock_guard<std::mutex> lock(g_progMutex);
    for (auto& entry : g_programs) {
        destroyCached(entry);
    }
    g_programs.clear();
}

#else  // !OSV_OFX_HAVE_OPENCL

bool launchReframeBuffer(const OsvReframeParams&, const OsvRgbaSource&, void*, void*, const OsvOfxTarget&, void*,
                         std::string& error) noexcept {
    error = "this build of OpenOSV.ofx has no OpenCL support";
    return false;
}

bool launchReframeImage(const OsvReframeParams&, const OsvRgbaSource&, void*, void*, const OsvOfxTarget&, void*,
                        std::string& error) noexcept {
    error = "this build of OpenOSV.ofx has no OpenCL support";
    return false;
}

void releasePrograms() noexcept {}

#endif  // OSV_OFX_HAVE_OPENCL

}  // namespace osv::ofx::opencl
