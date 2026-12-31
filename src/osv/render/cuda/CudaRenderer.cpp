// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// CUDA backend host side: device memory, uploads, launch (via CudaKernel.cu)
// and readback.  Compiled by MSVC; only the kernel goes through nvcc.

#include "osv/render/CudaRenderer.h"
#include "CudaLaunch.h"
#include "osv/core/Log.h"
#include "osv/render/SeamTools.h"

#include <cuda_runtime.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

namespace osv::render {

namespace {

/// Format a CUDA error for a Result message.
std::string cudaMessage(const char* what, cudaError_t err) {
    return std::string(what) + ": " + cudaGetErrorString(err) + " (" + std::to_string(static_cast<int>(err)) + ")";
}

/// A pitched device buffer that is re-allocated only when it grows and
/// freed on destruction (so early returns cannot leak device memory).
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
        const cudaError_t err = cudaMallocPitch(&p, &pitchOut, wBytes, h);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage("cudaMallocPitch", err));
        }
        ptr = p;
        pitch = pitchOut;
        widthBytes = wBytes;
        height = h;
        return okStatus();
    }

    void release() noexcept {
        if (ptr) {
            cudaFree(ptr);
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
        const cudaError_t err = cudaMalloc(&p, needed);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage("cudaMalloc", err));
        }
        ptr = p;
        bytes = needed;
        return okStatus();
    }

    void release() noexcept {
        if (ptr) {
            cudaFree(ptr);
            ptr = nullptr;
        }
        bytes = 0;
    }
};

/// Pinned host staging buffer for uploads and readbacks.
struct PinnedBuffer {
    void* ptr = nullptr;
    std::size_t bytes = 0;

    Status ensure(std::size_t needed) {
        if (ptr && needed <= bytes) {
            return okStatus();
        }
        release();
        void* p = nullptr;
        const cudaError_t err = cudaHostAlloc(&p, needed, cudaHostAllocDefault);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage("cudaHostAlloc", err));
        }
        ptr = p;
        bytes = needed;
        return okStatus();
    }

    void release() noexcept {
        if (ptr) {
            cudaFreeHost(ptr);
            ptr = nullptr;
        }
        bytes = 0;
    }
};

void freeCudaPinnedBuffer(std::uint8_t* ptr) noexcept {
    if (ptr) {
        (void)cudaFreeHost(ptr);
    }
}

std::size_t alignUp64(std::size_t v) noexcept { return (v + 63u) & ~static_cast<std::size_t>(63u); }

void copyRowsCompact(std::uint8_t* dst, const osv_u16* src, std::size_t srcStrideElems, std::size_t rowBytes,
                     std::size_t rows) noexcept {
    const std::size_t srcStrideBytes = srcStrideElems * sizeof(osv_u16);
    const auto* srcBytes = reinterpret_cast<const std::uint8_t*>(src);
    if (srcStrideBytes == rowBytes) {
        std::memcpy(dst, srcBytes, rowBytes * rows);
        return;
    }
    for (std::size_t r = 0; r < rows; ++r) {
        std::memcpy(dst + r * rowBytes, srcBytes + r * srcStrideBytes, rowBytes);
    }
}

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

// -----------------------------------------------------------------------------
//  Implementation state
// -----------------------------------------------------------------------------
struct CudaRenderer::Impl {
    int device = 0;
    cudaStream_t stream = nullptr;
    // Per lens: Y plane, chroma plane(s).  Planar sources need two chroma
    // buffers; interleaved sources use only `u`.
    DeviceBuffer y[2];
    DeviceBuffer u[2];
    DeviceBuffer v[2];
    DeviceBuffer seam;
    DeviceBuffer warp;
    DeviceBuffer blendSeam;  // [WP-SEAM] carved blend-seam table
    DeviceBuffer photo;      // [WP-PHOTO] photometric seam table
    DeviceBuffer seamLow;         // [WP-SEAMTOOLS] seam smoothing low band
    DeviceBuffer seamLowScratch;  // [WP-SEAMTOOLS] its blur's middle pass
    DeviceBuffer out;
    FlatDeviceBuffer outPacked;
    PinnedBuffer uploadStaging;
    PinnedBuffer staging;
    std::mutex mutex;  // one render at a time per renderer

    struct PreparedInputs {
        OsvPlanePair pair{};
        const float* seamPtr = nullptr;
        const float* warpPtr = nullptr;
        const float* blendSeamPtr = nullptr;
        const float* photoPtr = nullptr;
        const float* seamLowPtr = nullptr;
    };

    ~Impl() {
        if (stream) {
            cudaStreamSynchronize(stream);
            cudaStreamDestroy(stream);
        }
        for (int i = 0; i < 2; ++i) {
            y[i].release();
            u[i].release();
            v[i].release();
        }
        seam.release();
        warp.release();
        blendSeam.release();
        photo.release();
        seamLow.release();
        seamLowScratch.release();
        out.release();
        outPacked.release();
        uploadStaging.release();
        staging.release();
    }

    /// Upload one plane (planar or interleaved) via pinned staging into device
    /// memory and fill the device-side OsvPlane descriptor.
    Status uploadPlane(int lens, const OsvPlane& host, std::uint8_t* pinnedBase, std::size_t& pinnedOffset,
                       OsvPlane& dev) {
        const std::size_t lumaRowBytes = static_cast<std::size_t>(host.w) * sizeof(osv_u16);
        const std::size_t lumaRows = static_cast<std::size_t>(host.h);
        OSV_TRY(y[lens].ensure(lumaRowBytes, lumaRows));
        std::uint8_t* pinnedY = pinnedBase + pinnedOffset;
        pinnedOffset += alignUp64(lumaRowBytes * lumaRows);
        copyRowsCompact(pinnedY, host.y, static_cast<std::size_t>(host.strideY), lumaRowBytes, lumaRows);
        cudaError_t err = cudaMemcpy2DAsync(y[lens].ptr, y[lens].pitch, pinnedY, lumaRowBytes, lumaRowBytes, lumaRows,
                                            cudaMemcpyHostToDevice, stream);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage("upload luma", err));
        }
        dev = host;
        dev.y = static_cast<const osv_u16*>(y[lens].ptr);
        dev.strideY = static_cast<int>(y[lens].pitch / sizeof(osv_u16));

        if (host.chromaInterleaved) {
            // One interleaved CbCr plane, two samples per chroma pixel.
            const std::size_t chromaRowBytes = static_cast<std::size_t>(host.cw) * 2u * sizeof(osv_u16);
            const std::size_t chromaRows = static_cast<std::size_t>(host.ch);
            OSV_TRY(u[lens].ensure(chromaRowBytes, chromaRows));
            std::uint8_t* pinnedUV = pinnedBase + pinnedOffset;
            pinnedOffset += alignUp64(chromaRowBytes * chromaRows);
            copyRowsCompact(pinnedUV, host.u, static_cast<std::size_t>(host.strideC), chromaRowBytes, chromaRows);
            err = cudaMemcpy2DAsync(u[lens].ptr, u[lens].pitch, pinnedUV, chromaRowBytes, chromaRowBytes, chromaRows,
                                    cudaMemcpyHostToDevice, stream);
            if (err != cudaSuccess) {
                return failStatus(ErrorCode::Gpu, cudaMessage("upload chroma", err));
            }
            dev.u = static_cast<const osv_u16*>(u[lens].ptr);
            dev.v = dev.u + 1;
            dev.strideC = static_cast<int>(u[lens].pitch / sizeof(osv_u16));
        } else {
            const std::size_t chromaRowBytes = static_cast<std::size_t>(host.cw) * sizeof(osv_u16);
            const std::size_t chromaRows = static_cast<std::size_t>(host.ch);
            const std::size_t sharedWidth = std::max({chromaRowBytes, u[lens].widthBytes, v[lens].widthBytes});
            const std::size_t sharedRows = std::max({chromaRows, u[lens].height, v[lens].height});
            OSV_TRY(u[lens].ensure(sharedWidth, sharedRows));
            OSV_TRY(v[lens].ensure(sharedWidth, sharedRows));
            std::uint8_t* pinnedU = pinnedBase + pinnedOffset;
            pinnedOffset += alignUp64(chromaRowBytes * chromaRows);
            copyRowsCompact(pinnedU, host.u, static_cast<std::size_t>(host.strideC), chromaRowBytes, chromaRows);
            err = cudaMemcpy2DAsync(u[lens].ptr, u[lens].pitch, pinnedU, chromaRowBytes, chromaRowBytes, chromaRows,
                                    cudaMemcpyHostToDevice, stream);
            if (err != cudaSuccess) {
                return failStatus(ErrorCode::Gpu, cudaMessage("upload Cb", err));
            }
            std::uint8_t* pinnedV = pinnedBase + pinnedOffset;
            pinnedOffset += alignUp64(chromaRowBytes * chromaRows);
            copyRowsCompact(pinnedV, host.v, static_cast<std::size_t>(host.strideC), chromaRowBytes, chromaRows);
            err = cudaMemcpy2DAsync(v[lens].ptr, v[lens].pitch, pinnedV, chromaRowBytes, chromaRowBytes, chromaRows,
                                    cudaMemcpyHostToDevice, stream);
            if (err != cudaSuccess) {
                return failStatus(ErrorCode::Gpu, cudaMessage("upload Cr", err));
            }
            dev.u = static_cast<const osv_u16*>(u[lens].ptr);
            dev.v = static_cast<const osv_u16*>(v[lens].ptr);
            dev.strideC = static_cast<int>(u[lens].pitch / sizeof(osv_u16));
            if (u[lens].pitch != v[lens].pitch) {
                return failStatus(ErrorCode::Internal, "chroma pitches differ");
            }
        }
        return okStatus();
    }

    /// Describe a decoder-resident device frame without copying.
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
            return failStatus(ErrorCode::InvalidArgument, "CudaRenderer: invalid render job");
        }
        cudaError_t err = cudaSetDevice(device);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage("cudaSetDevice", err));
        }

        // Size pinned upload staging only for host-resident lenses.
        std::size_t totalUploadBytes = 0;
        for (int i = 0; i < 2; ++i) {
            const video::DeviceFrameRef& ref = job.deviceFrames[static_cast<std::size_t>(i)];
            const bool zeroCopy = (ref.valid() && ref.deviceIndex == device);
            if (!zeroCopy && !job.planesOnDevice[static_cast<std::size_t>(i)]) {
                totalUploadBytes += planeUploadBytes(job.planes[static_cast<std::size_t>(i)]);
            }
        }
        std::uint8_t* pinnedBase = nullptr;
        std::size_t pinnedOffset = 0;
        if (totalUploadBytes > 0) {
            OSV_TRY(uploadStaging.ensure(totalUploadBytes));
            pinnedBase = static_cast<std::uint8_t*>(uploadStaging.ptr);
        }

        // Inputs: zero-copy when the decoder left the frame on this device,
        // otherwise upload via pinned memory.
        OsvPlane devPlanes[2];
        for (int i = 0; i < 2; ++i) {
            const video::DeviceFrameRef& ref = job.deviceFrames[static_cast<std::size_t>(i)];
            if (ref.valid() && ref.deviceIndex == device) {
                describeDeviceFrame(ref, job.planes[static_cast<std::size_t>(i)], devPlanes[i]);
            } else if (job.planesOnDevice[static_cast<std::size_t>(i)]) {
                return failStatus(ErrorCode::InvalidArgument,
                                  "CudaRenderer: lens frame " + std::to_string(i) + " lives on CUDA device " +
                                      std::to_string(ref.deviceIndex) + ", not on device " + std::to_string(device));
            } else {
                OSV_TRY(uploadPlane(i, job.planes[static_cast<std::size_t>(i)], pinnedBase, pinnedOffset, devPlanes[i]));
            }
        }

        if (job.params.seamShiftEnabled && !job.seamShiftDeg.empty()) {
            const std::size_t bytes = job.seamShiftDeg.size() * sizeof(float);
            OSV_TRY(seam.ensure(bytes, 1));
            err = cudaMemcpyAsync(seam.ptr, job.seamShiftDeg.data(), bytes, cudaMemcpyHostToDevice, stream);
            if (err != cudaSuccess) {
                return failStatus(ErrorCode::Gpu, cudaMessage("upload seam table", err));
            }
            prep.seamPtr = static_cast<const float*>(seam.ptr);
        }

        if (job.params.warpEnabled && !job.warpGrid.empty()) {
            const std::size_t bytes = job.warpGrid.size() * sizeof(float);
            OSV_TRY(warp.ensure(bytes, 1));
            err = cudaMemcpyAsync(warp.ptr, job.warpGrid.data(), bytes, cudaMemcpyHostToDevice, stream);
            if (err != cudaSuccess) {
                return failStatus(ErrorCode::Gpu, cudaMessage("upload warp grid", err));
            }
            prep.warpPtr = static_cast<const float*>(warp.ptr);
        }

        if (job.params.blendSeamEnabled && !job.blendSeam.empty()) {
            const std::size_t bytes = job.blendSeam.size() * sizeof(float);
            OSV_TRY(blendSeam.ensure(bytes, 1));
            err = cudaMemcpyAsync(blendSeam.ptr, job.blendSeam.data(), bytes, cudaMemcpyHostToDevice, stream);
            if (err != cudaSuccess) {
                return failStatus(ErrorCode::Gpu, cudaMessage("upload blend seam", err));
            }
            prep.blendSeamPtr = static_cast<const float*>(blendSeam.ptr);
        }

        if (job.params.photoEnabled && !job.photoField.empty()) {
            const std::size_t bytes = job.photoField.size() * sizeof(float);
            OSV_TRY(photo.ensure(bytes, 1));
            err = cudaMemcpyAsync(photo.ptr, job.photoField.data(), bytes, cudaMemcpyHostToDevice, stream);
            if (err != cudaSuccess) {
                return failStatus(ErrorCode::Gpu, cudaMessage("upload photo table", err));
            }
            prep.photoPtr = static_cast<const float*>(photo.ptr);
        }

        prep.pair.p[0] = devPlanes[0];
        prep.pair.p[1] = devPlanes[1];

        if (job.params.seamSmoothEnabled && prep.blendSeamPtr) {
            const std::size_t bytes = seamLowTableFloats(job.params) * sizeof(float);
            if (bytes == 0) {
                return failStatus(ErrorCode::InvalidArgument, "CudaRenderer: malformed seam smoothing fields");
            }
            OSV_TRY(seamLow.ensure(bytes, 1));
            OSV_TRY(seamLowScratch.ensure(bytes, 1));
            err = osvCudaBuildSeamLow(job.params, prep.pair, static_cast<float*>(seamLow.ptr),
                                      static_cast<float*>(seamLowScratch.ptr), stream);
            if (err != cudaSuccess) {
                return failStatus(ErrorCode::Gpu, cudaMessage("seam low band", err));
            }
            prep.seamLowPtr = static_cast<const float*>(seamLow.ptr);
        }
        return okStatus();
    }

    /// Launch the float RGBA kernel for `job`; on success `out` holds the frame.
    Status launch(const RenderJob& job) {
        PreparedInputs prep;
        OSV_TRY(prepareInputs(job, prep));

        const std::size_t outWidthBytes = static_cast<std::size_t>(job.params.outW) * 4u * sizeof(float);
        OSV_TRY(out.ensure(outWidthBytes, static_cast<std::size_t>(job.params.outH)));
        const int outPitchFloats = static_cast<int>(out.pitch / sizeof(float));

        const cudaError_t err = osvCudaLaunchReframe(job.params, prep.pair, prep.seamPtr, prep.warpPtr,
                                                     prep.blendSeamPtr, prep.photoPtr, prep.seamLowPtr,
                                                     static_cast<float*>(out.ptr), outPitchFloats, stream);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage("kernel launch", err));
        }
        return okStatus();
    }

    Status launchRgb48(const RenderJob& job) {
        PreparedInputs prep;
        OSV_TRY(prepareInputs(job, prep));

        const std::size_t totalBytes =
            static_cast<std::size_t>(job.params.outW) * static_cast<std::size_t>(job.params.outH) * 6u;
        OSV_TRY(outPacked.ensure(totalBytes));

        const cudaError_t err = osvCudaLaunchReframeRgb48(job.params, prep.pair, prep.seamPtr, prep.warpPtr,
                                                          prep.blendSeamPtr, prep.photoPtr, prep.seamLowPtr,
                                                          static_cast<std::uint16_t*>(outPacked.ptr), stream);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage("rgb48 kernel launch", err));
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
        OSV_TRY(outPacked.ensure(totalBytes));

        const int bt2020 = (job.params.color.transfer == OSV_TRANSFER_REC709) ? 0 : 1;
        auto* outY = static_cast<std::uint16_t*>(outPacked.ptr);
        auto* outUV = outY + static_cast<std::size_t>(job.params.outW) * static_cast<std::size_t>(job.params.outH);
        const cudaError_t err = osvCudaLaunchReframeP010(job.params, prep.pair, bt2020, prep.seamPtr, prep.warpPtr,
                                                         prep.blendSeamPtr, prep.photoPtr, prep.seamLowPtr, outY,
                                                         job.params.outW, outUV, job.params.outW, stream);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage("p010 kernel launch", err));
        }
        return okStatus();
    }

    Status launchDeviceP010(const RenderJob& job, std::uint16_t* dstY, std::size_t yPitchBytes, std::uint16_t* dstUV,
                            std::size_t uvPitchBytes) {
        if (!dstY || !dstUV) {
            return failStatus(ErrorCode::InvalidArgument, "device p010 output planes must be non-null");
        }
        if ((job.params.outW & 1) != 0 || (job.params.outH & 1) != 0) {
            return failStatus(ErrorCode::InvalidArgument, "p010 output requires even width and height");
        }
        if ((yPitchBytes & 1u) != 0u || (uvPitchBytes & 3u) != 0u) {
            return failStatus(ErrorCode::InvalidArgument, "device p010 plane pitch alignment invalid");
        }
        const int yPitchU16 = static_cast<int>(yPitchBytes / sizeof(std::uint16_t));
        const int uvPitchU16 = static_cast<int>(uvPitchBytes / sizeof(std::uint16_t));
        if (yPitchU16 < job.params.outW || uvPitchU16 < job.params.outW) {
            return failStatus(ErrorCode::InvalidArgument, "device p010 plane pitch smaller than frame width");
        }
        PreparedInputs prep;
        OSV_TRY(prepareInputs(job, prep));

        const int bt2020 = (job.params.color.transfer == OSV_TRANSFER_REC709) ? 0 : 1;
        const cudaError_t err = osvCudaLaunchReframeP010(job.params, prep.pair, bt2020, prep.seamPtr, prep.warpPtr,
                                                         prep.blendSeamPtr, prep.photoPtr, prep.seamLowPtr, dstY,
                                                         yPitchU16, dstUV, uvPitchU16, stream);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage("device p010 kernel launch", err));
        }
        return okStatus();
    }

    Status readbackPacked(std::size_t totalBytes, Rgb48Buffer& outBuf, const char* label) {
        if (!outBuf.isPinned() || outBuf.capacity() < totalBytes) {
            void* pinnedPtr = nullptr;
            const cudaError_t allocErr = cudaHostAlloc(&pinnedPtr, totalBytes, cudaHostAllocDefault);
            if (allocErr == cudaSuccess && pinnedPtr != nullptr) {
                outBuf.assignOwned(static_cast<std::uint8_t*>(pinnedPtr), totalBytes, &freeCudaPinnedBuffer, true);
            } else {
                (void)cudaGetLastError();
            }
        }

        if (outBuf.isPinned() && outBuf.capacity() >= totalBytes) {
            outBuf.sizeBytes = totalBytes;
            cudaError_t err = cudaMemcpyAsync(outBuf.data(), outPacked.ptr, totalBytes, cudaMemcpyDeviceToHost, stream);
            if (err != cudaSuccess) {
                return failStatus(ErrorCode::Gpu, cudaMessage((std::string(label) + " readback").c_str(), err));
            }
            err = cudaStreamSynchronize(stream);
            if (err != cudaSuccess) {
                return failStatus(ErrorCode::Gpu,
                                  cudaMessage((std::string(label) + " kernel execution").c_str(), err));
            }
            return okStatus();
        }

        OSV_TRY(staging.ensure(totalBytes));
        cudaError_t err = cudaMemcpyAsync(staging.ptr, outPacked.ptr, totalBytes, cudaMemcpyDeviceToHost, stream);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage((std::string(label) + " readback").c_str(), err));
        }
        err = cudaStreamSynchronize(stream);
        if (err != cudaSuccess) {
            return failStatus(ErrorCode::Gpu, cudaMessage((std::string(label) + " kernel execution").c_str(), err));
        }
        outBuf.resizeHost(totalBytes);
        std::memcpy(outBuf.data(), staging.ptr, totalBytes);
        return okStatus();
    }
};

// -----------------------------------------------------------------------------
//  Public API
// -----------------------------------------------------------------------------
CudaRenderer::CudaRenderer() : m_impl(std::make_unique<Impl>()) {}
CudaRenderer::~CudaRenderer() = default;

int CudaRenderer::deviceCount() {
    int count = 0;
    const cudaError_t err = cudaGetDeviceCount(&count);
    return err == cudaSuccess ? count : 0;
}

namespace {

std::mutex& cudaPreferredDeviceMutex() {
    static std::mutex m;
    return m;
}

std::string& cudaPreferredDeviceStorage() {
    static std::string s;
    return s;
}

std::string cudaLowerAscii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string cudaTrimAscii(std::string_view s) {
    const std::size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const std::size_t last = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(first, last - first + 1));
}

int autoPreferredCudaIndex(int count) {
    if (count <= 1) {
        return 0;
    }
    int best = 0;
    bool bestDiscrete = false;
    std::size_t bestMem = 0;
    for (int i = 0; i < count; ++i) {
        cudaDeviceProp prop{};
        if (cudaGetDeviceProperties(&prop, i) != cudaSuccess || prop.major < 5) {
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

}  // namespace

void CudaRenderer::setPreferredDevice(std::string deviceSelector) {
    std::string trimmed = cudaTrimAscii(deviceSelector);
    if (cudaLowerAscii(trimmed) == "auto") {
        trimmed.clear();
    }
    std::lock_guard<std::mutex> lock(cudaPreferredDeviceMutex());
    cudaPreferredDeviceStorage() = std::move(trimmed);
}

std::string CudaRenderer::preferredDevice() {
    std::lock_guard<std::mutex> lock(cudaPreferredDeviceMutex());
    return cudaPreferredDeviceStorage();
}

Result<int> CudaRenderer::resolveDeviceSelector(std::string_view deviceSelector) {
    std::string reason;
    if (!available(&reason)) {
        return Error{ErrorCode::Gpu, "CUDA unavailable: " + reason};
    }
    const int count = deviceCount();
    const std::string trimmed = cudaTrimAscii(deviceSelector);
    const std::string low = cudaLowerAscii(trimmed);
    if (trimmed.empty() || low == "auto") {
        return autoPreferredCudaIndex(count);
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
        const std::string label = cudaLowerAscii(deviceName(i));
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
                 "CUDA device '" + trimmed + "' not found (available: " + availableList + ")"};
}

int CudaRenderer::preferredDeviceIndex() {
    const int count = deviceCount();
    if (count <= 0) {
        return 0;
    }
    std::string selector = preferredDevice();
    if (selector.empty()) {
        if (const char* env = std::getenv("OSV_CUDA_DEVICE"); env && *env) {
            selector = env;
        }
    }
    if (!selector.empty()) {
        auto resolved = resolveDeviceSelector(selector);
        if (resolved.ok()) {
            return resolved.value();
        }
        log::warn("CudaRenderer: {}; falling back to automatic device selection", resolved.error().message);
    }
    return autoPreferredCudaIndex(count);
}

Result<std::unique_ptr<CudaRenderer>> CudaRenderer::create(std::string_view deviceSelector) {
    OSV_TRY_ASSIGN(const int idx, resolveDeviceSelector(deviceSelector));
    return create(idx);
}

bool CudaRenderer::available(std::string* reason) {
    int count = 0;
    const cudaError_t err = cudaGetDeviceCount(&count);
    if (err != cudaSuccess) {
        if (reason) {
            *reason = cudaMessage("cudaGetDeviceCount", err);
        }
        return false;
    }
    if (count <= 0) {
        if (reason) {
            *reason = "no CUDA devices";
        }
        return false;
    }
    cudaDeviceProp prop{};
    if (cudaGetDeviceProperties(&prop, 0) != cudaSuccess || prop.major < 5) {
        if (reason) {
            *reason = "device compute capability below 5.0";
        }
        return false;
    }
    return true;
}

std::string CudaRenderer::deviceName(int deviceIndex) {
    cudaDeviceProp prop{};
    if (cudaGetDeviceProperties(&prop, deviceIndex) != cudaSuccess) {
        return "unknown";
    }
    return std::string(prop.name) + " (sm_" + std::to_string(prop.major) + std::to_string(prop.minor) + ")";
}

Result<std::unique_ptr<CudaRenderer>> CudaRenderer::create(int deviceIndex) {
    std::string reason;
    if (!available(&reason)) {
        return Error{ErrorCode::Gpu, "CUDA unavailable: " + reason};
    }
    if (deviceIndex < 0 || deviceIndex >= deviceCount()) {
        return Error{ErrorCode::InvalidArgument, "CUDA device index out of range"};
    }
    std::unique_ptr<CudaRenderer> r(new CudaRenderer());
    r->m_impl->device = deviceIndex;
    cudaError_t err = cudaSetDevice(deviceIndex);
    if (err != cudaSuccess) {
        return Error{ErrorCode::Gpu, cudaMessage("cudaSetDevice", err)};
    }
    err = cudaStreamCreateWithFlags(&r->m_impl->stream, cudaStreamNonBlocking);
    if (err != cudaSuccess) {
        return Error{ErrorCode::Gpu, cudaMessage("cudaStreamCreate", err)};
    }
    log::debug("CudaRenderer: using {}", deviceName(deviceIndex));
    return std::move(r);
}

int CudaRenderer::deviceIndex() const noexcept { return m_impl ? m_impl->device : -1; }

Result<void*> CudaRenderer::renderToDevice(const RenderJob& job, std::size_t* pitchBytes) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    OSV_TRY(m_impl->launch(job));
    const cudaError_t err = cudaStreamSynchronize(m_impl->stream);
    if (err != cudaSuccess) {
        return Error{ErrorCode::Gpu, cudaMessage("kernel execution", err)};
    }
    if (pitchBytes) {
        *pitchBytes = m_impl->out.pitch;
    }
    return m_impl->out.ptr;
}

Result<ImageRGBAf> CudaRenderer::render(const RenderJob& job) {
    ImageRGBAf image;
    OSV_TRY(renderInto(job, image));
    return image;
}

Status CudaRenderer::renderInto(const RenderJob& job, ImageRGBAf& image) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    OSV_TRY(m_impl->launch(job));

    // Readback into pinned memory (fast DMA), then into the caller's image,
    // reusing its allocation: the memcpy below overwrites every byte, so the
    // per-frame allocate + zero-fill that create() did was pure waste.
    OSV_TRY(image.reshape(static_cast<std::uint32_t>(job.params.outW), static_cast<std::uint32_t>(job.params.outH)));
    const std::size_t rowBytes = image.pitchBytes();
    const std::size_t totalBytes = rowBytes * image.h;
    OSV_TRY(m_impl->staging.ensure(totalBytes));
    cudaError_t err = cudaMemcpy2DAsync(m_impl->staging.ptr, rowBytes, m_impl->out.ptr, m_impl->out.pitch, rowBytes,
                                        image.h, cudaMemcpyDeviceToHost, m_impl->stream);
    if (err != cudaSuccess) {
        return failStatus(ErrorCode::Gpu, cudaMessage("readback", err));
    }
    err = cudaStreamSynchronize(m_impl->stream);
    if (err != cudaSuccess) {
        return failStatus(ErrorCode::Gpu, cudaMessage("kernel execution", err));
    }
    std::memcpy(image.data.data(), m_impl->staging.ptr, totalBytes);
    return okStatus();
}

Status CudaRenderer::renderIntoRgb48(const RenderJob& job, Rgb48Buffer& outRgb48) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    OSV_TRY(m_impl->launchRgb48(job));
    const std::size_t totalBytes =
        static_cast<std::size_t>(job.params.outW) * static_cast<std::size_t>(job.params.outH) * 6u;
    return m_impl->readbackPacked(totalBytes, outRgb48, "rgb48");
}

Status CudaRenderer::renderIntoP010(const RenderJob& job, Rgb48Buffer& outP010) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    OSV_TRY(m_impl->launchP010(job));
    const std::size_t totalBytes =
        static_cast<std::size_t>(job.params.outW) * static_cast<std::size_t>(job.params.outH) * 3u;
    return m_impl->readbackPacked(totalBytes, outP010, "p010");
}

Status CudaRenderer::renderToDeviceP010(const RenderJob& job, std::uint16_t* dstY, std::size_t yPitchBytes,
                                        std::uint16_t* dstUV, std::size_t uvPitchBytes) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    OSV_TRY(m_impl->launchDeviceP010(job, dstY, yPitchBytes, dstUV, uvPitchBytes));
    const cudaError_t err = cudaStreamSynchronize(m_impl->stream);
    if (err != cudaSuccess) {
        return failStatus(ErrorCode::Gpu, cudaMessage("device p010 kernel execution", err));
    }
    return okStatus();
}

// -----------------------------------------------------------------------------
//  Equirect reframe (verification path for the effect kernel)
// -----------------------------------------------------------------------------
Result<ImageRGBAf> cudaReframeEquirect(int deviceIndex, const OsvReframeParams& params, const OsvRgbaSource& src,
                                       const void* pixels) {
    // Validate everything the kernel would otherwise trip over.
    if (!pixels) {
        return Error{ErrorCode::InvalidArgument, "cudaReframeEquirect: null source pixels"};
    }
    if (src.w <= 0 || src.h <= 0 || src.pitchBytes <= 0) {
        return Error{ErrorCode::InvalidArgument, "cudaReframeEquirect: invalid source description"};
    }
    const std::size_t bytesPerTexel = src.isHalf ? 4u * sizeof(std::uint16_t) : 4u * sizeof(float);
    if (static_cast<std::size_t>(src.pitchBytes) < static_cast<std::size_t>(src.w) * bytesPerTexel) {
        return Error{ErrorCode::InvalidArgument, "cudaReframeEquirect: source pitch smaller than a row"};
    }
    if (params.outW <= 0 || params.outH <= 0) {
        return Error{ErrorCode::InvalidArgument, "cudaReframeEquirect: invalid output size"};
    }
    if (deviceIndex < 0 || deviceIndex >= CudaRenderer::deviceCount()) {
        return Error{ErrorCode::InvalidArgument, "cudaReframeEquirect: CUDA device index out of range"};
    }
    cudaError_t err = cudaSetDevice(deviceIndex);
    if (err != cudaSuccess) {
        return Error{ErrorCode::Gpu, cudaMessage("cudaSetDevice", err)};
    }

    // Device copies of the source (linear, same pitch as the host rows) and
    // a pitched output buffer.  Both are freed on every exit path below.
    DeviceBuffer srcBuf;
    DeviceBuffer outBuf;
    const std::size_t srcBytes = static_cast<std::size_t>(src.pitchBytes) * static_cast<std::size_t>(src.h);
    OSV_TRY(srcBuf.ensure(srcBytes, 1));
    err = cudaMemcpy(srcBuf.ptr, pixels, srcBytes, cudaMemcpyHostToDevice);
    if (err != cudaSuccess) {
        return Error{ErrorCode::Gpu, cudaMessage("upload equirect", err)};
    }
    const std::size_t outWidthBytes = static_cast<std::size_t>(params.outW) * 4u * sizeof(float);
    OSV_TRY(outBuf.ensure(outWidthBytes, static_cast<std::size_t>(params.outH)));
    const int outPitchFloats = static_cast<int>(outBuf.pitch / sizeof(float));

    // Launch on the legacy default stream and wait for the result.
    err = osvCudaLaunchReframeEquirect(params, src, srcBuf.ptr, static_cast<float*>(outBuf.ptr), outPitchFloats,
                                       nullptr);
    if (err != cudaSuccess) {
        return Error{ErrorCode::Gpu, cudaMessage("equirect kernel launch", err)};
    }
    err = cudaDeviceSynchronize();
    if (err != cudaSuccess) {
        return Error{ErrorCode::Gpu, cudaMessage("equirect kernel execution", err)};
    }

    // Read back straight into the host image (pageable copy is fine here:
    // this path is for verification, not the frame loop).
    OSV_TRY_ASSIGN(ImageRGBAf image, ImageRGBAf::create(static_cast<std::uint32_t>(params.outW),
                                                        static_cast<std::uint32_t>(params.outH)));
    err = cudaMemcpy2D(image.data.data(), image.pitchBytes(), outBuf.ptr, outBuf.pitch, image.pitchBytes(), image.h,
                       cudaMemcpyDeviceToHost);
    if (err != cudaSuccess) {
        return Error{ErrorCode::Gpu, cudaMessage("equirect readback", err)};
    }
    return image;
}

// -----------------------------------------------------------------------------
//  [WP-SEAMTOOLS] The seam smoothing's low band for the direct path
// -----------------------------------------------------------------------------
Status cudaBuildSeamLowBand(const OsvRenderParams& params, const OsvPlane planes[2], float* dst, float* scratch,
                            void* stream) {
    // Everything the kernels index with is checked before a launch: a fault
    // in the host's own context would poison every later GPU call there.
    if (!params.seamSmoothEnabled || !seamSmoothParamsValid(params) || seamLowTableFloats(params) == 0) {
        return failStatus(ErrorCode::InvalidArgument, "cudaBuildSeamLowBand: smoothing is off or malformed");
    }
    if (!planes || !dst || !scratch) {
        return failStatus(ErrorCode::InvalidArgument, "cudaBuildSeamLowBand: null planes or buffers");
    }
    OsvPlanePair pair;
    for (int i = 0; i < 2; ++i) {
        const OsvPlane& P = planes[i];
        if (params.lens[i].enabled && (!P.y || !P.u || !P.v || P.w <= 0 || P.h <= 0)) {
            return failStatus(ErrorCode::InvalidArgument, "cudaBuildSeamLowBand: an empty plane");
        }
        pair.p[i] = P;
    }
    // The context is the caller's (the engine pushed it); the runtime runs
    // in whatever context is current, so nothing is selected here.
    const cudaError_t err = osvCudaBuildSeamLow(params, pair, dst, scratch, static_cast<cudaStream_t>(stream));
    if (err != cudaSuccess) {
        return failStatus(ErrorCode::Gpu, cudaMessage("seam low band", err));
    }
    return okStatus();
}

}  // namespace osv::render
