// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// IRenderer: the backend interface.  Every backend executes osvShadePixel from
// osv_kernel.h for each output pixel; only the execution strategy differs.
#pragma once

#include "osv/core/Result.h"
#include "osv/core/ThreadPool.h"
#include "osv/render/ImageRGBAf.h"
#include "osv/render/RenderJob.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace osv::render {

/// Move-only host byte buffer for tightly-packed 16-bit rgb48le video frames.
/// A GPU backend may back this with page-locked (pinned) memory so device-to-host
/// DMA writes straight into the buffer handed to the video pipe writer, avoiding
/// an intermediate 177 MB host memcpy per 8K frame.
struct Rgb48Buffer {
    using Deleter = void (*)(std::uint8_t*) noexcept;

    std::uint8_t* ptr = nullptr;
    std::size_t sizeBytes = 0;
    std::size_t capacityBytes = 0;
    Deleter deleter = nullptr;
    bool pinned = false;

    Rgb48Buffer() = default;
    ~Rgb48Buffer() { reset(); }
    Rgb48Buffer(const Rgb48Buffer&) = delete;
    Rgb48Buffer& operator=(const Rgb48Buffer&) = delete;
    Rgb48Buffer(Rgb48Buffer&& other) noexcept
        : ptr(std::exchange(other.ptr, nullptr)),
          sizeBytes(std::exchange(other.sizeBytes, 0)),
          capacityBytes(std::exchange(other.capacityBytes, 0)),
          deleter(std::exchange(other.deleter, nullptr)),
          pinned(std::exchange(other.pinned, false)) {}
    Rgb48Buffer& operator=(Rgb48Buffer&& other) noexcept {
        if (this != &other) {
            reset();
            ptr = std::exchange(other.ptr, nullptr);
            sizeBytes = std::exchange(other.sizeBytes, 0);
            capacityBytes = std::exchange(other.capacityBytes, 0);
            deleter = std::exchange(other.deleter, nullptr);
            pinned = std::exchange(other.pinned, false);
        }
        return *this;
    }

    void reset() noexcept {
        if (ptr && deleter) {
            deleter(ptr);
        }
        ptr = nullptr;
        sizeBytes = 0;
        capacityBytes = 0;
        deleter = nullptr;
        pinned = false;
    }

    void assignOwned(std::uint8_t* p, std::size_t capacity, Deleter del, bool isPinned) noexcept {
        reset();
        ptr = p;
        sizeBytes = 0;
        capacityBytes = capacity;
        deleter = del;
        pinned = isPinned;
    }

    /// Ensure at least `bytes` of writable host storage (reusing existing
    /// capacity, pinned or heap, when large enough) and set `sizeBytes = bytes`.
    void resizeHost(std::size_t bytes) {
        if (capacityBytes < bytes) {
            reset();
            ptr = new std::uint8_t[bytes];
            capacityBytes = bytes;
            deleter = [](std::uint8_t* p) noexcept { delete[] p; };
            pinned = false;
        }
        sizeBytes = bytes;
    }

    [[nodiscard]] std::uint8_t* data() noexcept { return ptr; }
    [[nodiscard]] const std::uint8_t* data() const noexcept { return ptr; }
    [[nodiscard]] std::size_t size() const noexcept { return sizeBytes; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacityBytes; }
    [[nodiscard]] bool empty() const noexcept { return sizeBytes == 0 || ptr == nullptr; }
    [[nodiscard]] bool isPinned() const noexcept { return pinned && ptr != nullptr; }
};

class IRenderer {
public:
    virtual ~IRenderer() = default;

    /// Render one frame into a new host image.
    virtual Result<ImageRGBAf> render(const RenderJob& job) = 0;

    /// Render one frame into `out`, reusing its allocation when it is already
    /// the right size (see ImageRGBAf::reshape).
    ///
    /// For a caller that renders frame after frame at one size - the importer
    /// during playback - this removes a full-frame allocate and zero-fill per
    /// frame (~50 ms at native 6000 x 3000).
    ///
    /// On failure `out` may hold a partially written frame: callers must treat
    /// it as invalid until a later call succeeds.  The default implementation
    /// renders a new image and moves it in, so a backend that does not
    /// override this still works - it simply does not save the allocation.
    virtual Status renderInto(const RenderJob& job, ImageRGBAf& out) {
        OSV_TRY_ASSIGN(ImageRGBAf image, render(job));
        out = std::move(image);
        return okStatus();
    }

    /// True when this backend can pack tightly-interleaved rgb48le directly on
    /// the device (renderIntoRgb48), avoiding float32 RGBA readback and CPU
    /// conversion when piping video frames to ffmpeg.
    [[nodiscard]] virtual bool supportsRgb48() const noexcept { return false; }

    /// Render one frame directly into tightly-packed 16-bit little-endian RGB
    /// (`outW * outH * 6` bytes, matching FfmpegPipeWriter's rgb48le layout),
    /// reusing `outRgb48`'s existing pinned/host capacity across frames.
    virtual Status renderIntoRgb48(const RenderJob& job, Rgb48Buffer& outRgb48) {
        (void)job;
        (void)outRgb48;
        return failStatus(ErrorCode::Unsupported, "renderIntoRgb48 is not supported by this renderer");
    }

    /// True when this backend can pack tightly-interleaved 10-bit 4:2:0 P010LE
    /// directly on the device (renderIntoP010), halving DMA/pipe traffic vs
    /// rgb48le and bypassing CPU swscale RGB->YUV conversion in ffmpeg.
    [[nodiscard]] virtual bool supportsP010() const noexcept { return false; }

    /// Render one frame directly into tightly-packed 10-bit 4:2:0 P010LE
    /// (`outW * outH * 3` bytes, even `outW` and `outH`, TV range), reusing
    /// `outP010`'s existing pinned/host capacity across frames.
    virtual Status renderIntoP010(const RenderJob& job, Rgb48Buffer& outP010) {
        (void)job;
        (void)outP010;
        return failStatus(ErrorCode::Unsupported, "renderIntoP010 is not supported by this renderer");
    }

    /// Backend name for logs and --version ("cpu", "cuda", "opencl").
    [[nodiscard]] virtual const char* name() const noexcept = 0;
};

/// Create a renderer by name: "cpu", "cuda", "metal", "opencl" or "auto"
/// (best available: cuda > metal > opencl > cpu; Metal exists on macOS
/// only).  `chosen` receives the backend name.  Backends compiled out return
/// Unsupported.
Result<std::unique_ptr<IRenderer>> makeRenderer(const std::string& device, ThreadPool& pool, std::string* chosen);

}  // namespace osv::render
