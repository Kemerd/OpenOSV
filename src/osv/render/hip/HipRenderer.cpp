// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HIP backend host side: device memory, uploads, launch (via HipKernel.hip)
// and pinned readback.  Compiled by the standard host C++20 compiler (MSVC
// cl.exe on Windows, GCC/Clang on Linux) using <hip/hip_runtime_api.h>.

#include "osv/render/HipRenderer.h"
#include "HipLaunch.h"
#include "HipWorkspace.h"
#include "osv/core/Log.h"
#include "osv/render/SeamTools.h"

#include <hip/hip_runtime_api.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace osv::render {

namespace {

using hip::OsvHipFrameArgs;
using hip::OsvHipPlanePair;

std::mutex& preferredDeviceMutex() {
    static std::mutex m;
    return m;
}

std::string& preferredDeviceStorage() {
    static std::string s;
    return s;
}

std::string toLowerAscii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string trimAscii(std::string_view s) {
    const std::size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const std::size_t last = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(first, last - first + 1));
}

int autoPreferredHipIndex(int count) {
    if (count <= 1) {
        return 0;
    }
    int best = 0;
    bool bestDiscrete = false;
    std::size_t bestMem = 0;
    for (int i = 0; i < count; ++i) {
        hipDeviceProp_t prop{};
        if (hipGetDeviceProperties(&prop, i) != hipSuccess) {
            continue;
        }
        const bool discrete = (prop.integrated == 0);
        if (i == 0 || (discrete && !bestDiscrete) || (discrete == bestDiscrete && prop.totalGlobalMem > bestMem)) {
            best = i;
            bestDiscrete = discrete;
            bestMem = prop.totalGlobalMem;
        }
    }
    return best;
}

std::string hipErrMessage(const char* what, hipError_t err) {
    const char* text = hipGetErrorString(err);
    return std::string(what ? what : "hip") + ": " + (text ? text : "unknown") + " (" +
           std::to_string(static_cast<int>(err)) + ")";
}

struct DeviceBuffer {
    void* ptr = nullptr;
    std::size_t pitch = 0;
    std::size_t widthBytes = 0;
    std::size_t height = 0;

    DeviceBuffer() = default;
    DeviceBuffer(const DeviceBuffer&) = delete;
    DeviceBuffer& operator=(const DeviceBuffer&) = delete;
    ~DeviceBuffer() { release(); }

    Status ensure(std::size_t wBytes, std::size_t h) {
        if (ptr && wBytes <= widthBytes && h <= height) {
            return okStatus();
        }
        release();
        void* p = nullptr;
        std::size_t pitchOut = 0;
        const hipError_t err = hipMallocPitch(&p, &pitchOut, wBytes, h);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage("hipMallocPitch", err));
        }
        ptr = p;
        pitch = pitchOut;
        widthBytes = wBytes;
        height = h;
        return okStatus();
    }

    void release() noexcept {
        if (ptr) {
            (void)hipFree(ptr);
            ptr = nullptr;
        }
        pitch = widthBytes = height = 0;
    }
};

struct FlatDeviceBuffer {
    void* ptr = nullptr;
    std::size_t bytes = 0;

    FlatDeviceBuffer() = default;
    FlatDeviceBuffer(const FlatDeviceBuffer&) = delete;
    FlatDeviceBuffer& operator=(const FlatDeviceBuffer&) = delete;
    ~FlatDeviceBuffer() { release(); }

    Status ensure(std::size_t needed) {
        if (ptr && needed <= bytes) {
            return okStatus();
        }
        release();
        void* p = nullptr;
        const hipError_t err = hipMalloc(&p, needed);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage("hipMalloc", err));
        }
        ptr = p;
        bytes = needed;
        return okStatus();
    }

    void release() noexcept {
        if (ptr) {
            (void)hipFree(ptr);
            ptr = nullptr;
        }
        bytes = 0;
    }
};

struct PinnedBuffer {
    void* ptr = nullptr;
    std::size_t bytes = 0;

    Status ensure(std::size_t needed) {
        if (ptr && needed <= bytes) {
            return okStatus();
        }
        release();
        void* p = nullptr;
        const hipError_t err = hipHostMalloc(&p, needed, hipHostMallocDefault);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage("hipHostMalloc", err));
        }
        ptr = p;
        bytes = needed;
        return okStatus();
    }

    void release() noexcept {
        if (ptr) {
            (void)hipHostFree(ptr);
            ptr = nullptr;
        }
        bytes = 0;
    }
};

void freeHipPinnedBuffer(std::uint8_t* ptr) noexcept {
    if (ptr && hip::runtimeAvailable()) {
        (void)hipHostFree(ptr);
    }
}

bool hipProfileEnabled() noexcept {
    static const bool enabled = [] {
        const char* v = std::getenv("OSV_HIP_PROFILE");
        return v && (*v == '1' || *v == 't' || *v == 'T' || *v == 'y' || *v == 'Y');
    }();
    return enabled;
}

std::size_t alignUp64(std::size_t v) noexcept { return (v + 63u) & ~static_cast<std::size_t>(63u); }

void copyRowsCompactRange(std::uint8_t* dst, const osv_u16* src, std::size_t srcStrideElems, std::size_t rowBytes,
                          std::size_t rowBegin, std::size_t rowEnd) noexcept {
    if (rowEnd <= rowBegin) {
        return;
    }
    const std::size_t srcStrideBytes = srcStrideElems * sizeof(osv_u16);
    const auto* srcBytes = reinterpret_cast<const std::uint8_t*>(src) + rowBegin * srcStrideBytes;
    std::uint8_t* dstBytes = dst + rowBegin * rowBytes;
    const std::size_t rows = rowEnd - rowBegin;
    if (srcStrideBytes == rowBytes) {
        std::memcpy(dstBytes, srcBytes, rowBytes * rows);
        return;
    }
    for (std::size_t r = 0; r < rows; ++r) {
        std::memcpy(dstBytes + r * rowBytes, srcBytes + r * srcStrideBytes, rowBytes);
    }
}

/// Lightweight 1-helper-thread runner used to split ~44 MB per-lens staging
/// copies across 2 threads so Lens 1 staging overlaps Lens 0 PCIe H2D DMA.
class CopyHelper {
public:
    ~CopyHelper() { stop(); }

    void runHalf(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_thread.joinable()) {
                m_stop = false;
                m_thread = std::thread([this] { loop(); });
            }
            m_task = std::move(task);
            m_busy = true;
        }
        m_cv.notify_one();
    }

    void wait() noexcept {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait(lock, [&] { return !m_busy; });
    }

    void stop() noexcept {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_cv.notify_all();
        if (m_thread.joinable()) {
            try {
                m_thread.join();
            } catch (...) {
            }
        }
    }

private:
    void loop() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [&] { return m_stop || m_busy; });
                if (m_stop && !m_busy) {
                    return;
                }
                task = std::move(m_task);
            }
            if (task) {
                task();
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_busy = false;
            }
            m_cv.notify_all();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::thread m_thread;
    std::function<void()> m_task;
    bool m_busy = false;
    bool m_stop = false;
};

std::size_t planeUploadBytes(const OsvPlane& host) noexcept {
    const std::size_t lumaRow = static_cast<std::size_t>(host.w) * sizeof(osv_u16);
    const std::size_t lumaTotal = alignUp64(lumaRow * static_cast<std::size_t>(host.h));
    if (host.chromaInterleaved) {
        const std::size_t chromaRow = static_cast<std::size_t>(host.cw) * 2u * sizeof(osv_u16);
        return lumaTotal + alignUp64(chromaRow * static_cast<std::size_t>(host.ch));
    }
    const std::size_t chromaRow = static_cast<std::size_t>(host.cw) * sizeof(osv_u16);
    const std::size_t chromaTotal = alignUp64(chromaRow * static_cast<std::size_t>(host.ch));
    return lumaTotal + 2u * chromaTotal;
}

}  // namespace

struct HipRenderer::Impl {
    int device = 0;
    hipStream_t stream = nullptr;
    FlatDeviceBuffer inputBlob;
    DeviceBuffer seamLow;
    DeviceBuffer seamLowScratch;
    DeviceBuffer out;
    FlatDeviceBuffer outRgb48;
    PinnedBuffer uploadStaging;
    PinnedBuffer staging;
    CopyHelper copyHelper;
    hipEvent_t evStart = nullptr;
    hipEvent_t evAfterUpload = nullptr;
    hipEvent_t evAfterKernel = nullptr;
    hipEvent_t evAfterReadback = nullptr;
    double lastCpuStageMs = 0.0;
    std::mutex mutex;

    struct PreparedInputs {
        OsvHipPlanePair pair{};
        const OsvHipFrameArgs* devArgs = nullptr;
        const float* seamPtr = nullptr;
        const float* warpPtr = nullptr;
        const float* blendSeamPtr = nullptr;
        const float* photoPtr = nullptr;
        const float* seamLowPtr = nullptr;
    };

    ~Impl() {
        copyHelper.stop();
        if (stream) {
            (void)hipStreamSynchronize(stream);
            (void)hipStreamDestroy(stream);
        }
        if (evStart) (void)hipEventDestroy(evStart);
        if (evAfterUpload) (void)hipEventDestroy(evAfterUpload);
        if (evAfterKernel) (void)hipEventDestroy(evAfterKernel);
        if (evAfterReadback) (void)hipEventDestroy(evAfterReadback);
        inputBlob.release();
        seamLow.release();
        seamLowScratch.release();
        out.release();
        outRgb48.release();
        uploadStaging.release();
        staging.release();
    }

    // Stage one lens's Y + chroma planes into a single contiguous slice of
    // `uploadStaging` using 2 CPU threads, then fire ONE flat hipMemcpyAsync
    // into the matching offset of `inputBlob`.  Eliminates pitched 2D blit
    // overhead and overlaps Lens 1 staging with Lens 0 PCIe DMA.
    Status uploadPlaneFlat(const OsvPlane& host, std::uint8_t* pinnedBase, std::uint8_t* devBase,
                           std::size_t& offset, OsvPlane& dev) {
        const std::size_t startOff = offset;
        const std::size_t lumaRowBytes = static_cast<std::size_t>(host.w) * sizeof(osv_u16);
        const std::size_t lumaRows = static_cast<std::size_t>(host.h);
        const std::size_t lumaOff = offset;
        offset += alignUp64(lumaRowBytes * lumaRows);

        dev = host;
        dev.y = reinterpret_cast<const osv_u16*>(devBase + lumaOff);
        dev.strideY = host.w;

        if (host.chromaInterleaved) {
            const std::size_t chromaRowBytes = static_cast<std::size_t>(host.cw) * 2u * sizeof(osv_u16);
            const std::size_t chromaRows = static_cast<std::size_t>(host.ch);
            const std::size_t uvOff = offset;
            offset += alignUp64(chromaRowBytes * chromaRows);

            dev.u = reinterpret_cast<const osv_u16*>(devBase + uvOff);
            dev.v = dev.u + 1;
            dev.strideC = host.cw * 2;

            const std::size_t lumaMid = lumaRows / 2u;
            const std::size_t chromaMid = chromaRows / 2u;
            copyHelper.runHalf([&] {
                copyRowsCompactRange(pinnedBase + lumaOff, host.y, static_cast<std::size_t>(host.strideY),
                                     lumaRowBytes, lumaMid, lumaRows);
                copyRowsCompactRange(pinnedBase + uvOff, host.u, static_cast<std::size_t>(host.strideC),
                                     chromaRowBytes, chromaMid, chromaRows);
            });
            copyRowsCompactRange(pinnedBase + lumaOff, host.y, static_cast<std::size_t>(host.strideY), lumaRowBytes,
                                 0u, lumaMid);
            copyRowsCompactRange(pinnedBase + uvOff, host.u, static_cast<std::size_t>(host.strideC), chromaRowBytes,
                                 0u, chromaMid);
            copyHelper.wait();
        } else {
            const std::size_t chromaRowBytes = static_cast<std::size_t>(host.cw) * sizeof(osv_u16);
            const std::size_t chromaRows = static_cast<std::size_t>(host.ch);
            const std::size_t uOff = offset;
            offset += alignUp64(chromaRowBytes * chromaRows);
            const std::size_t vOff = offset;
            offset += alignUp64(chromaRowBytes * chromaRows);

            dev.u = reinterpret_cast<const osv_u16*>(devBase + uOff);
            dev.v = reinterpret_cast<const osv_u16*>(devBase + vOff);
            dev.strideC = host.cw;

            const std::size_t lumaMid = lumaRows / 2u;
            const std::size_t chromaMid = chromaRows / 2u;
            copyHelper.runHalf([&] {
                copyRowsCompactRange(pinnedBase + lumaOff, host.y, static_cast<std::size_t>(host.strideY),
                                     lumaRowBytes, lumaMid, lumaRows);
                copyRowsCompactRange(pinnedBase + uOff, host.u, static_cast<std::size_t>(host.strideC), chromaRowBytes,
                                     chromaMid, chromaRows);
                copyRowsCompactRange(pinnedBase + vOff, host.v, static_cast<std::size_t>(host.strideC), chromaRowBytes,
                                     chromaMid, chromaRows);
            });
            copyRowsCompactRange(pinnedBase + lumaOff, host.y, static_cast<std::size_t>(host.strideY), lumaRowBytes,
                                 0u, lumaMid);
            copyRowsCompactRange(pinnedBase + uOff, host.u, static_cast<std::size_t>(host.strideC), chromaRowBytes, 0u,
                                 chromaMid);
            copyRowsCompactRange(pinnedBase + vOff, host.v, static_cast<std::size_t>(host.strideC), chromaRowBytes, 0u,
                                 chromaMid);
            copyHelper.wait();
        }

        const std::size_t lensBytes = offset - startOff;
        const hipError_t err =
            hipMemcpyAsync(devBase + startOff, pinnedBase + startOff, lensBytes, hipMemcpyHostToDevice, stream);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage("upload lens planes", err));
        }
        return okStatus();
    }

    static bool describeDeviceFrame(const video::DeviceFrameRef& ref, const OsvPlane& host, OsvPlane& dev) {
        if (!ref.valid()) {
            return false;
        }
        dev = host;
        dev.y = static_cast<const osv_u16*>(ref.yDevice);
        dev.u = static_cast<const osv_u16*>(ref.uvDevice);
        dev.v = dev.u + 1;
        dev.w = static_cast<int>(ref.width);
        dev.h = static_cast<int>(ref.height);
        dev.cw = static_cast<int>((ref.width + 1) / 2);
        dev.ch = static_cast<int>((ref.height + 1) / 2);
        dev.strideY = static_cast<int>(ref.pitchBytes / sizeof(osv_u16));
        dev.strideC = dev.strideY;
        dev.bitShift = ref.bitShift;
        dev.chromaInterleaved = 1;
        return true;
    }

    Status prepareInputs(const RenderJob& job, PreparedInputs& prep) {
        if (!job.valid()) {
            return failStatus(ErrorCode::InvalidArgument, "HipRenderer: invalid render job");
        }
        hipError_t err = hipSetDevice(device);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage("hipSetDevice", err));
        }

        const bool profile = hipProfileEnabled();
        if (profile && !evStart) {
            (void)hipEventCreate(&evStart);
            (void)hipEventCreate(&evAfterUpload);
            (void)hipEventCreate(&evAfterKernel);
            (void)hipEventCreate(&evAfterReadback);
        }
        const auto tCpu0 = profile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (profile && evStart) {
            (void)hipEventRecord(evStart, stream);
        }

        const std::size_t seamBytes =
            (job.params.seamShiftEnabled && !job.seamShiftDeg.empty()) ? job.seamShiftDeg.size() * sizeof(float) : 0u;
        const std::size_t warpBytes =
            (job.params.warpEnabled && !job.warpGrid.empty()) ? job.warpGrid.size() * sizeof(float) : 0u;
        const std::size_t blendSeamBytes =
            (job.params.blendSeamEnabled && !job.blendSeam.empty()) ? job.blendSeam.size() * sizeof(float) : 0u;
        const std::size_t photoBytes =
            (job.params.photoEnabled && !job.photoField.empty()) ? job.photoField.size() * sizeof(float) : 0u;

        std::size_t totalUploadBytes = alignUp64(sizeof(OsvHipFrameArgs)) + alignUp64(seamBytes) +
                                       alignUp64(warpBytes) + alignUp64(blendSeamBytes) + alignUp64(photoBytes);
        for (int i = 0; i < 2; ++i) {
            if (!job.planesOnDevice[static_cast<std::size_t>(i)]) {
                totalUploadBytes += planeUploadBytes(job.planes[static_cast<std::size_t>(i)]);
            }
        }
        std::uint8_t* pinnedBase = nullptr;
        std::uint8_t* devBase = nullptr;
        std::size_t offset = 0;
        if (totalUploadBytes > 0) {
            OSV_TRY(uploadStaging.ensure(totalUploadBytes));
            OSV_TRY(inputBlob.ensure(totalUploadBytes));
            pinnedBase = static_cast<std::uint8_t*>(uploadStaging.ptr);
            devBase = static_cast<std::uint8_t*>(inputBlob.ptr);
        }

        OsvPlane devPlanes[2];
        for (int i = 0; i < 2; ++i) {
            const video::DeviceFrameRef& ref = job.deviceFrames[static_cast<std::size_t>(i)];
            if (ref.valid() && ref.deviceIndex == device && job.planesOnDevice[static_cast<std::size_t>(i)]) {
                describeDeviceFrame(ref, job.planes[static_cast<std::size_t>(i)], devPlanes[i]);
            } else if (job.planesOnDevice[static_cast<std::size_t>(i)]) {
                return failStatus(ErrorCode::InvalidArgument,
                                  "HipRenderer: lens frame " + std::to_string(i) + " lives on device " +
                                      std::to_string(ref.deviceIndex) + ", not HIP device " + std::to_string(device));
            } else {
                OSV_TRY(uploadPlaneFlat(job.planes[static_cast<std::size_t>(i)], pinnedBase, devBase, offset,
                                        devPlanes[i]));
            }
        }

        // Pack all per-frame analysis tables + OsvHipFrameArgs into the tail
        // of pinned uploadStaging and upload them in ONE flat hipMemcpyAsync.
        const std::size_t tailStart = offset;
        if (seamBytes > 0) {
            std::memcpy(pinnedBase + offset, job.seamShiftDeg.data(), seamBytes);
            prep.seamPtr = reinterpret_cast<const float*>(devBase + offset);
            offset += alignUp64(seamBytes);
        }

        if (warpBytes > 0) {
            std::memcpy(pinnedBase + offset, job.warpGrid.data(), warpBytes);
            prep.warpPtr = reinterpret_cast<const float*>(devBase + offset);
            offset += alignUp64(warpBytes);
        }

        if (blendSeamBytes > 0) {
            std::memcpy(pinnedBase + offset, job.blendSeam.data(), blendSeamBytes);
            prep.blendSeamPtr = reinterpret_cast<const float*>(devBase + offset);
            offset += alignUp64(blendSeamBytes);
        }

        if (photoBytes > 0) {
            std::memcpy(pinnedBase + offset, job.photoField.data(), photoBytes);
            prep.photoPtr = reinterpret_cast<const float*>(devBase + offset);
            offset += alignUp64(photoBytes);
        }

        prep.pair.p[0] = devPlanes[0];
        prep.pair.p[1] = devPlanes[1];

        auto* pinnedArgs = reinterpret_cast<OsvHipFrameArgs*>(pinnedBase + offset);
        pinnedArgs->params = job.params;
        pinnedArgs->planes = prep.pair;
        prep.devArgs = reinterpret_cast<const OsvHipFrameArgs*>(devBase + offset);
        offset += alignUp64(sizeof(OsvHipFrameArgs));

        err = hipMemcpyAsync(devBase + tailStart, pinnedBase + tailStart, offset - tailStart, hipMemcpyHostToDevice,
                             stream);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage("upload frame tables and args", err));
        }

        if (job.params.seamSmoothEnabled && prep.blendSeamPtr) {
            const std::size_t bytes = seamLowTableFloats(job.params) * sizeof(float);
            if (bytes == 0) {
                return failStatus(ErrorCode::InvalidArgument, "HipRenderer: malformed seam smoothing fields");
            }
            OSV_TRY(seamLow.ensure(bytes, 1));
            OSV_TRY(seamLowScratch.ensure(bytes, 1));
            err = osvHipBuildSeamLow(&job.params, &prep.pair, static_cast<float*>(seamLow.ptr),
                                     static_cast<float*>(seamLowScratch.ptr), stream);
            if (err != hipSuccess) {
                return failStatus(ErrorCode::Gpu, hipErrMessage("seam low band", err));
            }
            prep.seamLowPtr = static_cast<const float*>(seamLow.ptr);
        }
        if (profile) {
            lastCpuStageMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tCpu0).count();
            if (evAfterUpload) {
                (void)hipEventRecord(evAfterUpload, stream);
            }
        }
        return okStatus();
    }

    Status launch(const RenderJob& job) {
        PreparedInputs prep;
        OSV_TRY(prepareInputs(job, prep));

        const std::size_t outWidthBytes = static_cast<std::size_t>(job.params.outW) * 4u * sizeof(float);
        OSV_TRY(out.ensure(outWidthBytes, static_cast<std::size_t>(job.params.outH)));
        const int outPitchFloats = static_cast<int>(out.pitch / sizeof(float));

        const hipError_t err = osvHipLaunchReframe(prep.devArgs, job.params.outW, job.params.outH, prep.seamPtr,
                                                   prep.warpPtr, prep.blendSeamPtr, prep.photoPtr, prep.seamLowPtr,
                                                   static_cast<float*>(out.ptr), outPitchFloats, stream);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage("kernel launch", err));
        }
        return okStatus();
    }

    Status launchRgb48(const RenderJob& job) {
        PreparedInputs prep;
        OSV_TRY(prepareInputs(job, prep));

        const std::size_t totalBytes =
            static_cast<std::size_t>(job.params.outW) * static_cast<std::size_t>(job.params.outH) * 6u;
        OSV_TRY(outRgb48.ensure(totalBytes));

        const hipError_t err = osvHipLaunchReframeRgb48(prep.devArgs, job.params.outW, job.params.outH, prep.seamPtr,
                                                        prep.warpPtr, prep.blendSeamPtr, prep.photoPtr, prep.seamLowPtr,
                                                        static_cast<std::uint16_t*>(outRgb48.ptr), stream);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage("rgb48 kernel launch", err));
        }
        return okStatus();
    }

    Status launchP010(const RenderJob& job) {
        if ((job.params.outW & 1) != 0 || (job.params.outH & 1) != 0) {
            return failStatus(ErrorCode::InvalidArgument, "p010 output requires even width and height");
        }
        PreparedInputs prep;
        OSV_TRY(prepareInputs(job, prep));

        const std::size_t totalBytes =
            static_cast<std::size_t>(job.params.outW) * static_cast<std::size_t>(job.params.outH) * 3u;
        OSV_TRY(outRgb48.ensure(totalBytes));

        const int bt2020 = (job.params.color.transfer == OSV_TRANSFER_REC709) ? 0 : 1;
        const hipError_t err = osvHipLaunchReframeP010(prep.devArgs, job.params.outW, job.params.outH, bt2020,
                                                       prep.seamPtr, prep.warpPtr, prep.blendSeamPtr, prep.photoPtr,
                                                       prep.seamLowPtr, static_cast<std::uint16_t*>(outRgb48.ptr),
                                                       stream);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage("p010 kernel launch", err));
        }
        return okStatus();
    }

    Status readbackPacked(std::size_t totalBytes, Rgb48Buffer& outBuf, const char* label) {
        const bool profile = hipProfileEnabled();
        if (profile && evAfterKernel) {
            (void)hipEventRecord(evAfterKernel, stream);
        }
        if (!outBuf.isPinned() || outBuf.capacity() < totalBytes) {
            void* pinnedPtr = nullptr;
            const hipError_t allocErr = hipHostMalloc(&pinnedPtr, totalBytes, hipHostMallocDefault);
            if (allocErr == hipSuccess && pinnedPtr != nullptr) {
                outBuf.assignOwned(static_cast<std::uint8_t*>(pinnedPtr), totalBytes, &freeHipPinnedBuffer, true);
            } else {
                (void)hipGetLastError();
            }
        }

        if (outBuf.isPinned() && outBuf.capacity() >= totalBytes) {
            outBuf.sizeBytes = totalBytes;
            hipError_t err = hipMemcpyAsync(outBuf.data(), outRgb48.ptr, totalBytes, hipMemcpyDeviceToHost, stream);
            if (err != hipSuccess) {
                return failStatus(ErrorCode::Gpu, hipErrMessage((std::string(label) + " readback").c_str(), err));
            }
            if (profile && evAfterReadback) {
                (void)hipEventRecord(evAfterReadback, stream);
            }
            err = hipStreamSynchronize(stream);
            if (err != hipSuccess) {
                return failStatus(ErrorCode::Gpu,
                                  hipErrMessage((std::string(label) + " kernel execution").c_str(), err));
            }
            if (profile && evStart && evAfterUpload && evAfterKernel && evAfterReadback) {
                float h2dMs = 0.0f, kernMs = 0.0f, d2hMs = 0.0f;
                (void)hipEventElapsedTime(&h2dMs, evStart, evAfterUpload);
                (void)hipEventElapsedTime(&kernMs, evAfterUpload, evAfterKernel);
                (void)hipEventElapsedTime(&d2hMs, evAfterKernel, evAfterReadback);
                log::info("hip-profile ({}): cpu_stage={:.2f}ms h2d={:.2f}ms kernel={:.2f}ms d2h={:.2f}ms", label,
                          lastCpuStageMs, h2dMs, kernMs, d2hMs);
            }
            return okStatus();
        }

        OSV_TRY(staging.ensure(totalBytes));
        hipError_t err = hipMemcpyAsync(staging.ptr, outRgb48.ptr, totalBytes, hipMemcpyDeviceToHost, stream);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage((std::string(label) + " readback").c_str(), err));
        }
        err = hipStreamSynchronize(stream);
        if (err != hipSuccess) {
            return failStatus(ErrorCode::Gpu, hipErrMessage((std::string(label) + " kernel execution").c_str(), err));
        }
        outBuf.resizeHost(totalBytes);
        std::memcpy(outBuf.data(), staging.ptr, totalBytes);
        return okStatus();
    }
};

HipRenderer::HipRenderer() : m_impl(std::make_unique<Impl>()) {}
HipRenderer::~HipRenderer() = default;

int HipRenderer::deviceCount() {
    if (!hip::runtimeAvailable()) {
        return 0;
    }
    int count = 0;
    const hipError_t err = hipGetDeviceCount(&count);
    return err == hipSuccess ? count : 0;
}

void HipRenderer::setPreferredDevice(std::string deviceSelector) {
    std::string trimmed = trimAscii(deviceSelector);
    if (toLowerAscii(trimmed) == "auto") {
        trimmed.clear();
    }
    std::lock_guard<std::mutex> lock(preferredDeviceMutex());
    preferredDeviceStorage() = std::move(trimmed);
}

std::string HipRenderer::preferredDevice() {
    std::lock_guard<std::mutex> lock(preferredDeviceMutex());
    return preferredDeviceStorage();
}

Result<int> HipRenderer::resolveDeviceSelector(std::string_view deviceSelector) {
    std::string reason;
    if (!available(&reason)) {
        return Error{ErrorCode::Gpu, "HIP unavailable: " + reason};
    }
    const int count = deviceCount();
    const std::string trimmed = trimAscii(deviceSelector);
    const std::string low = toLowerAscii(trimmed);
    if (trimmed.empty() || low == "auto") {
        return autoPreferredHipIndex(count);
    }
    const bool allDigits =
        !trimmed.empty() && std::all_of(trimmed.begin(), trimmed.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
    if (allDigits) {
        try {
            const int idx = std::stoi(trimmed);
            if (idx >= 0 && idx < count) {
                return idx;
            }
        } catch (...) {
        }
    }
    for (int i = 0; i < count; ++i) {
        const std::string label = toLowerAscii(deviceName(i));
        if (label.find(low) != std::string::npos) {
            return i;
        }
    }
    std::string availableList;
    for (int i = 0; i < count; ++i) {
        if (i > 0) {
            availableList += ", ";
        }
        availableList += "[" + std::to_string(i) + "] " + deviceName(i);
    }
    return Error{ErrorCode::InvalidArgument,
                 "HIP device '" + trimmed + "' not found (available: " + availableList + ")"};
}

int HipRenderer::preferredDeviceIndex() {
    const int count = deviceCount();
    if (count <= 0) {
        return 0;
    }
    std::string selector = preferredDevice();
    if (selector.empty()) {
        if (const char* env = std::getenv("OSV_HIP_DEVICE"); env && *env) {
            selector = env;
        }
    }
    if (!selector.empty()) {
        auto resolved = resolveDeviceSelector(selector);
        if (resolved.ok()) {
            return resolved.value();
        }
        log::warn("HipRenderer: {}; falling back to automatic device selection", resolved.error().message);
    }
    return autoPreferredHipIndex(count);
}

Result<std::unique_ptr<HipRenderer>> HipRenderer::create(std::string_view deviceSelector) {
    OSV_TRY_ASSIGN(const int idx, resolveDeviceSelector(deviceSelector));
    return create(idx);
}

bool HipRenderer::available(std::string* reason) {
    if (!hip::runtimeAvailable(reason)) {
        return false;
    }
    int count = 0;
    const hipError_t err = hipGetDeviceCount(&count);
    if (err != hipSuccess) {
        if (reason) {
            *reason = hipErrMessage("hipGetDeviceCount", err);
        }
        return false;
    }
    if (count <= 0) {
        if (reason) {
            *reason = "no AMD HIP devices found";
        }
        return false;
    }
    return true;
}

std::string HipRenderer::deviceName(int deviceIndex) {
    hipDeviceProp_t prop{};
    if (hipGetDeviceProperties(&prop, deviceIndex) != hipSuccess) {
        return "unknown";
    }
    std::string label(prop.name);
    if (prop.gcnArchName[0] != '\0') {
        label += " (";
        label += prop.gcnArchName;
        label += ")";
    }
    return label;
}

Result<std::unique_ptr<HipRenderer>> HipRenderer::create(int deviceIndex) {
    std::string reason;
    if (!available(&reason)) {
        return Error{ErrorCode::Gpu, "HIP unavailable: " + reason};
    }
    if (deviceIndex < 0 || deviceIndex >= deviceCount()) {
        return Error{ErrorCode::InvalidArgument, "HIP device index out of range"};
    }
    std::unique_ptr<HipRenderer> r(new HipRenderer());
    r->m_impl->device = deviceIndex;
    hipError_t err = hipSetDevice(deviceIndex);
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipErrMessage("hipSetDevice", err)};
    }
    err = hipStreamCreateWithFlags(&r->m_impl->stream, hipStreamNonBlocking);
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipErrMessage("hipStreamCreateWithFlags", err)};
    }
    log::info("HipRenderer: using {}", deviceName(deviceIndex));
    return std::move(r);
}

int HipRenderer::deviceIndex() const noexcept { return m_impl ? m_impl->device : -1; }

Result<void*> HipRenderer::renderToDevice(const RenderJob& job, std::size_t* pitchBytes) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    OSV_TRY(m_impl->launch(job));
    const hipError_t err = hipStreamSynchronize(m_impl->stream);
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipErrMessage("kernel execution", err)};
    }
    if (pitchBytes) {
        *pitchBytes = m_impl->out.pitch;
    }
    return m_impl->out.ptr;
}

Result<ImageRGBAf> HipRenderer::render(const RenderJob& job) {
    ImageRGBAf image;
    OSV_TRY(renderInto(job, image));
    return image;
}

Status HipRenderer::renderInto(const RenderJob& job, ImageRGBAf& image) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    OSV_TRY(m_impl->launch(job));

    OSV_TRY(image.reshape(static_cast<std::uint32_t>(job.params.outW), static_cast<std::uint32_t>(job.params.outH)));
    const std::size_t rowBytes = image.pitchBytes();
    const std::size_t totalBytes = rowBytes * image.h;
    OSV_TRY(m_impl->staging.ensure(totalBytes));
    hipError_t err = hipMemcpy2DAsync(m_impl->staging.ptr, rowBytes, m_impl->out.ptr, m_impl->out.pitch, rowBytes,
                                      image.h, hipMemcpyDeviceToHost, m_impl->stream);
    if (err != hipSuccess) {
        return failStatus(ErrorCode::Gpu, hipErrMessage("readback", err));
    }
    err = hipStreamSynchronize(m_impl->stream);
    if (err != hipSuccess) {
        return failStatus(ErrorCode::Gpu, hipErrMessage("kernel execution", err));
    }
    std::memcpy(image.data.data(), m_impl->staging.ptr, totalBytes);
    return okStatus();
}

Status HipRenderer::renderIntoRgb48(const RenderJob& job, Rgb48Buffer& outRgb48) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    OSV_TRY(m_impl->launchRgb48(job));
    const std::size_t totalBytes =
        static_cast<std::size_t>(job.params.outW) * static_cast<std::size_t>(job.params.outH) * 6u;
    return m_impl->readbackPacked(totalBytes, outRgb48, "rgb48");
}

Status HipRenderer::renderIntoP010(const RenderJob& job, Rgb48Buffer& outP010) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    OSV_TRY(m_impl->launchP010(job));
    const std::size_t totalBytes =
        static_cast<std::size_t>(job.params.outW) * static_cast<std::size_t>(job.params.outH) * 3u;
    return m_impl->readbackPacked(totalBytes, outP010, "p010");
}

Result<ImageRGBAf> hipReframeEquirect(int deviceIndex, const OsvReframeParams& params, const OsvRgbaSource& src,
                                      const void* pixels) {
    if (!pixels) {
        return Error{ErrorCode::InvalidArgument, "hipReframeEquirect: null source pixels"};
    }
    if (src.w <= 0 || src.h <= 0 || src.pitchBytes <= 0) {
        return Error{ErrorCode::InvalidArgument, "hipReframeEquirect: invalid source description"};
    }
    const std::size_t bytesPerTexel = src.isHalf ? 4u * sizeof(std::uint16_t) : 4u * sizeof(float);
    if (static_cast<std::size_t>(src.pitchBytes) < static_cast<std::size_t>(src.w) * bytesPerTexel) {
        return Error{ErrorCode::InvalidArgument, "hipReframeEquirect: source pitch smaller than a row"};
    }
    if (params.outW <= 0 || params.outH <= 0) {
        return Error{ErrorCode::InvalidArgument, "hipReframeEquirect: invalid output size"};
    }
    if (deviceIndex < 0 || deviceIndex >= HipRenderer::deviceCount()) {
        return Error{ErrorCode::InvalidArgument, "hipReframeEquirect: HIP device index out of range"};
    }
    hipError_t err = hipSetDevice(deviceIndex);
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipErrMessage("hipSetDevice", err)};
    }

    DeviceBuffer srcBuf;
    DeviceBuffer outBuf;
    const std::size_t srcBytes = static_cast<std::size_t>(src.pitchBytes) * static_cast<std::size_t>(src.h);
    OSV_TRY(srcBuf.ensure(srcBytes, 1));
    err = hipMemcpy(srcBuf.ptr, pixels, srcBytes, hipMemcpyHostToDevice);
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipErrMessage("upload equirect", err)};
    }
    const std::size_t outWidthBytes = static_cast<std::size_t>(params.outW) * 4u * sizeof(float);
    OSV_TRY(outBuf.ensure(outWidthBytes, static_cast<std::size_t>(params.outH)));
    const int outPitchFloats = static_cast<int>(outBuf.pitch / sizeof(float));

    err = osvHipLaunchReframeEquirect(&params, &src, srcBuf.ptr, static_cast<float*>(outBuf.ptr), outPitchFloats,
                                      nullptr);
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipErrMessage("equirect kernel launch", err)};
    }
    err = hipDeviceSynchronize();
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipErrMessage("equirect kernel execution", err)};
    }

    OSV_TRY_ASSIGN(ImageRGBAf image, ImageRGBAf::create(static_cast<std::uint32_t>(params.outW),
                                                        static_cast<std::uint32_t>(params.outH)));
    err = hipMemcpy2D(image.data.data(), image.pitchBytes(), outBuf.ptr, outBuf.pitch, image.pitchBytes(), image.h,
                      hipMemcpyDeviceToHost);
    if (err != hipSuccess) {
        return Error{ErrorCode::Gpu, hipErrMessage("equirect readback", err)};
    }
    return image;
}

Status hipBuildSeamLowBand(const OsvRenderParams& params, const OsvPlane planes[2], float* dst, float* scratch,
                           void* stream) {
    if (!params.seamSmoothEnabled || !seamSmoothParamsValid(params) || seamLowTableFloats(params) == 0) {
        return failStatus(ErrorCode::InvalidArgument, "hipBuildSeamLowBand: smoothing is off or malformed");
    }
    if (!planes || !dst || !scratch) {
        return failStatus(ErrorCode::InvalidArgument, "hipBuildSeamLowBand: null planes or buffers");
    }
    OsvHipPlanePair pair;
    for (int i = 0; i < 2; ++i) {
        const OsvPlane& P = planes[i];
        if (params.lens[i].enabled && (!P.y || !P.u || !P.v || P.w <= 0 || P.h <= 0)) {
            return failStatus(ErrorCode::InvalidArgument, "hipBuildSeamLowBand: an empty plane");
        }
        pair.p[i] = P;
    }
    const hipError_t err = osvHipBuildSeamLow(&params, &pair, dst, scratch, static_cast<hipStream_t>(stream));
    if (err != hipSuccess) {
        return failStatus(ErrorCode::Gpu, hipErrMessage("seam low band", err));
    }
    return okStatus();
}

}  // namespace osv::render
