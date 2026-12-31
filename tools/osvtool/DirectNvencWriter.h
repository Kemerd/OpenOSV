// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// DirectNvencWriter: zero-copy CUDA VRAM -> in-process FFmpeg hevc_nvenc MP4
// encoder (AV_HWDEVICE_TYPE_CUDA / AV_PIX_FMT_CUDA / P010LE).
//
// Eliminates the 88.5 MB/frame GPU->CPU DMA readback, Windows pipe transfer,
// and CPU->GPU re-upload into child ffmpeg.exe when rendering on CUDA with
// --codec hevc_nvenc on the same GPU.  Cleanly refuses open() (letting the
// caller fall back to FfmpegPipeWriter) whenever unavailable, disabled via
// OPENOSV_DIRECT_NVENC=0, or given an unrecognized encoder flag.
#pragma once

#include "osv/core/Result.h"
#include "osv/io/FfmpegPipe.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

struct AVFrame;

namespace osv::tool {

/// Configuration for DirectNvencWriter (mirrors io::FfmpegPipeOptions).
struct DirectNvencOptions {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    double fps = 30.0;
    int fpsNum = 0;
    int fpsDen = 0;
    int cudaDevice = 0;
    std::string encoderGpu;
    int crf = 18;
    io::PipeTransfer transfer = io::PipeTransfer::PQ;
    std::filesystem::path audioSource;
    double audioStartSeconds = 0.0;
    /// Emit +faststart in movflags.  False when the caller immediately runs
    /// injectSphericalMetadata(moveMoovToFront=true) in a single pass.
    bool faststart = true;
};

/// One CUDA VRAM P010LE surface owned by DirectNvencWriter's AVHWFramesContext.
/// Callers stitch directly into `y` / `uv` device pointers and then hand the
/// surface back to `submitSurface()` (or drop it to recycle it unused).
struct DirectNvencSurface {
    AVFrame* frame = nullptr;
    std::uint16_t* y = nullptr;
    std::size_t yPitchBytes = 0;
    std::uint16_t* uv = nullptr;
    std::size_t uvPitchBytes = 0;

    DirectNvencSurface() = default;
    ~DirectNvencSurface();
    DirectNvencSurface(DirectNvencSurface&& other) noexcept;
    DirectNvencSurface& operator=(DirectNvencSurface&& other) noexcept;
    DirectNvencSurface(const DirectNvencSurface&) = delete;
    DirectNvencSurface& operator=(const DirectNvencSurface&) = delete;

    [[nodiscard]] bool valid() const noexcept { return frame != nullptr && y != nullptr && uv != nullptr; }
    void reset() noexcept;
};

class DirectNvencWriter {
public:
    DirectNvencWriter() noexcept;
    ~DirectNvencWriter();
    DirectNvencWriter(DirectNvencWriter&&) noexcept;
    DirectNvencWriter& operator=(DirectNvencWriter&&) noexcept;
    DirectNvencWriter(const DirectNvencWriter&) = delete;
    DirectNvencWriter& operator=(const DirectNvencWriter&) = delete;

    /// True when OPENOSV_DIRECT_NVENC=0 is set in the environment.
    [[nodiscard]] static bool disabledByEnv() noexcept;

    /// Query free VRAM on `cudaDevice` and compute a safe NVENC `-rc-lookahead`
    /// cap for `width` x `height` (respecting OPENOSV_NVENC_EXTRA and
    /// OPENOSV_NVENC_NO_VRAM_CAP).  Returns std::nullopt when no cap is needed
    /// or CUDA is unavailable.  When `forPipeFallback` is true, reserves extra
    /// VRAM for child ffmpeg.exe's separate CUDA context and larger pipe cache.
    [[nodiscard]] static std::optional<int> computeSafeLookahead(int cudaDevice, std::uint32_t width,
                                                                 std::uint32_t height, bool forPipeFallback);

    /// Open a zero-copy CUDA -> hevc_nvenc MP4/MOV writer on `opt.cudaDevice`.
    /// Returns Error (usually Unsupported) if direct NVENC cannot handle these
    /// options; callers should fall back to io::FfmpegPipeWriter.
    static Result<DirectNvencWriter> open(const DirectNvencOptions& opt, const std::filesystem::path& outputPath);

    /// Allocate a pooled CUDA VRAM P010LE surface to stitch into directly.
    [[nodiscard]] Result<DirectNvencSurface> acquireSurface();

    /// Clone a reference to an existing CUDA VRAM surface (for VFR held frames,
    /// zero GPU copy).
    [[nodiscard]] Result<DirectNvencSurface> cloneSurfaceRef(const DirectNvencSurface& src);

    /// Queue a rendered CUDA surface for asynchronous NVENC encoding (blocks
    /// only when the bounded surface queue is full).
    [[nodiscard]] Status submitSurface(DirectNvencSurface surface);

    /// True once the background encoder/muxer thread has hit a fatal error.
    [[nodiscard]] bool failed() const noexcept;

    /// Last fatal error message (empty when ok).
    [[nodiscard]] std::string lastError() const;

    /// Flush the encoder, finish audio copy, write the +faststart trailer, and
    /// release all CUDA/FFmpeg resources.
    [[nodiscard]] Status close();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    explicit DirectNvencWriter(std::unique_ptr<Impl> impl);
};

}  // namespace osv::tool
