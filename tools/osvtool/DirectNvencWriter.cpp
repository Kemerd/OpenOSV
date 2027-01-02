// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// DirectNvencWriter: zero-copy CUDA VRAM -> in-process FFmpeg hevc_nvenc MP4
// encoder (AV_HWDEVICE_TYPE_CUDA / AV_PIX_FMT_CUDA / P010LE).

#include "DirectNvencWriter.h"

#include "osv/core/Log.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <vector>

#if defined(OSV_HAVE_CUDA) && defined(OSV_HAVE_FFMPEG)
#include <cuda.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
}
#endif

namespace osv::tool {

namespace {

[[nodiscard]] std::string trimAscii(std::string_view s) {
    const std::size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const std::size_t last = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(first, last - first + 1u));
}

[[nodiscard]] std::string pathToUtf8(const std::filesystem::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

#if defined(OSV_HAVE_CUDA) && defined(OSV_HAVE_FFMPEG)

[[nodiscard]] std::string avErrStr(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

/// Split an extra-options string into argv tokens (matches FfmpegPipe.cpp).
void splitExtraTokens(std::string_view text, std::vector<std::string>& out) {
    std::string cur;
    bool inQuote = false;
    char quoteChar = '\0';
    bool have = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (!inQuote && (c == ' ' || c == '\t' || c == '\r' || c == '\n')) {
            if (have) {
                out.push_back(std::move(cur));
                cur.clear();
                have = false;
            }
            continue;
        }
        if (inQuote) {
            if (c == quoteChar) {
                inQuote = false;
            } else {
                cur.push_back(c);
            }
        } else if (c == '"' || c == '\'') {
            inQuote = true;
            quoteChar = c;
            have = true;
        } else {
            cur.push_back(c);
            have = true;
        }
    }
    if (have) {
        out.push_back(std::move(cur));
    }
}

/// Parse an FFmpeg bitrate string like "0", "150M", "20000k", "50000000".
[[nodiscard]] std::optional<std::int64_t> parseBitrate(std::string_view raw) {
    const std::string s = trimAscii(raw);
    if (s.empty()) {
        return std::nullopt;
    }
    double mult = 1.0;
    std::string num = s;
    const char last = num.back();
    if (last == 'k' || last == 'K') {
        mult = 1000.0;
        num.pop_back();
    } else if (last == 'm' || last == 'M') {
        mult = 1000000.0;
        num.pop_back();
    } else if (last == 'g' || last == 'G') {
        mult = 1000000000.0;
        num.pop_back();
    }
    if (num.empty()) {
        return std::nullopt;
    }
    try {
        std::size_t idx = 0;
        const double v = std::stod(num, &idx);
        if (idx != num.size() || !std::isfinite(v) || v < 0.0) {
            return std::nullopt;
        }
        return static_cast<std::int64_t>(std::llround(v * mult));
    } catch (...) {
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<int> parseIntExact(std::string_view raw) {
    const std::string s = trimAscii(raw);
    if (s.empty()) {
        return std::nullopt;
    }
    try {
        std::size_t idx = 0;
        const int v = std::stoi(s, &idx);
        if (idx != s.size()) {
            return std::nullopt;
        }
        return v;
    } catch (...) {
        return std::nullopt;
    }
}

void setColorMetadata(AVCodecContext* ctx, io::PipeTransfer transfer) noexcept {
    ctx->color_range = AVCOL_RANGE_MPEG;  // narrow/TV range (64..940 / 64..960)
    if (transfer == io::PipeTransfer::HLG) {
        ctx->color_primaries = AVCOL_PRI_BT2020;
        ctx->color_trc = AVCOL_TRC_ARIB_STD_B67;
        ctx->colorspace = AVCOL_SPC_BT2020_NCL;
    } else if (transfer == io::PipeTransfer::Rec709) {
        ctx->color_primaries = AVCOL_PRI_BT709;
        ctx->color_trc = AVCOL_TRC_BT709;
        ctx->colorspace = AVCOL_SPC_BT709;
    } else {
        ctx->color_primaries = AVCOL_PRI_BT2020;
        ctx->color_trc = AVCOL_TRC_SMPTE2084;
        ctx->colorspace = AVCOL_SPC_BT2020_NCL;
    }
}

void applyFrameColor(AVFrame* frame, io::PipeTransfer transfer) noexcept {
    frame->color_range = AVCOL_RANGE_MPEG;
    if (transfer == io::PipeTransfer::HLG) {
        frame->color_primaries = AVCOL_PRI_BT2020;
        frame->color_trc = AVCOL_TRC_ARIB_STD_B67;
        frame->colorspace = AVCOL_SPC_BT2020_NCL;
    } else if (transfer == io::PipeTransfer::Rec709) {
        frame->color_primaries = AVCOL_PRI_BT709;
        frame->color_trc = AVCOL_TRC_BT709;
        frame->colorspace = AVCOL_SPC_BT709;
    } else {
        frame->color_primaries = AVCOL_PRI_BT2020;
        frame->color_trc = AVCOL_TRC_SMPTE2084;
        frame->colorspace = AVCOL_SPC_BT2020_NCL;
    }
}

/// Compute a VRAM-safe `-rc-lookahead` override for `hevc_nvenc` on `cuCtx`.
/// Returns std::nullopt when `requestedLookahead` fits safely (or VRAM cap is
/// disabled), or the clamped value (never 1, which NVENC rejects with invalid
/// param (8)).
///
/// Calibrated against empirical RTX 4060 Laptop 8 GB & RTX 4070 Ti 12 GB 8K
/// P010LE measurements:
///   - Tune HQ marginal lookahead cost is ~86 MiB/frame (~1.02x frameBytes);
///     1.15x frameBytes gives ~13% margin while keeping ~1.7-1.9 GiB VRAM free
///     (rc-lookahead ~16-18 on idle 8 GB, ~8-10 under 1 GiB desktop load, full
///     32 on 12+ GB).
///   - Multipass qres/disabled saves ~0.3 GiB vs fullres at 8K.
///   - Tune UHQ at 8K allocates heavy internal temporal/reference surfaces
///     (~3.6 GiB base + 2.6x frameBytes per lookahead): auto-caps ~18-19 on
///     12 GB and disables lookahead (0) on 8 GB to prevent severe WDDM spill.
[[nodiscard]] std::optional<int> computeSafeLookaheadForContext(CUcontext cuCtx, std::uint32_t width,
                                                                std::uint32_t height, bool tuneUhq,
                                                                bool multipassFullres, int requestedLookahead,
                                                                bool forPipeFallback, const char* logPrefix) {
    // Guard against explicit -rc-lookahead 1 (rejected by NVENC with invalid param (8)).
    if (requestedLookahead == 1) {
        return 0;
    }
    if (requestedLookahead <= 0 || !cuCtx || width == 0 || height == 0) {
        return std::nullopt;
    }
    const char* noCap = std::getenv("OPENOSV_NVENC_NO_VRAM_CAP");
    const bool capEnabled = !(noCap && (std::string_view(noCap) == "1" || std::string_view(noCap) == "true"));
    if (!capEnabled) {
        return std::nullopt;
    }

    std::size_t freeVram = 0;
    std::size_t totalVram = 0;
    if (cuCtxPushCurrent(cuCtx) != CUDA_SUCCESS) {
        return std::nullopt;
    }
    const CUresult memRes = cuMemGetInfo(&freeVram, &totalVram);
    CUcontext popped = nullptr;
    (void)cuCtxPopCurrent(&popped);
    if (memRes != CUDA_SUCCESS || freeVram == 0) {
        return std::nullopt;
    }

    const double frameBytes = static_cast<double>(width) * static_cast<double>(height) * 3.0;
    const double gib = 1024.0 * 1024.0 * 1024.0;
    const double resScale = std::min(1.0, frameBytes / (7680.0 * 3840.0 * 3.0));
    // Reserve for NVDEC dual-lens decoders + VRAM frame cache + WDDM headroom.
    // Pipe fallback adds a second CUDA context in child ffmpeg.exe + larger cache.
    const double pipeExtraBytes = forPipeFallback ? (0.4 * gib + 4.0 * frameBytes) : 0.0;
    const double reserveBytes = 1.5 * gib + 20.0 * frameBytes + pipeExtraBytes;
    // Fixed NVENC encoder footprint at this resolution before lookahead.
    const double baseGib = tuneUhq ? (multipassFullres ? 3.6 : 3.3) : (multipassFullres ? 2.0 : 1.7);
    const double encBaseBytes = baseGib * gib * resScale;
    const double perLookaheadBytes = (tuneUhq ? 2.6 : 1.15) * frameBytes;
    const double availForLookahead = static_cast<double>(freeVram) - reserveBytes - encBaseBytes;
    int maxSafeLa = 0;
    if (availForLookahead > 0.0 && perLookaheadBytes > 0.0) {
        maxSafeLa = static_cast<int>(availForLookahead / perLookaheadBytes);
    }
    // Clamp below requested; NVENC rejects rc-lookahead=1 with invalid param (8),
    // and values 1..3 offer minimal benefit vs turning lookahead off (0).
    maxSafeLa = std::clamp(maxSafeLa, 0, requestedLookahead);
    if (maxSafeLa < 4) {
        maxSafeLa = 0;
    }
    if (maxSafeLa < requestedLookahead) {
        log::info("{}: capped rc-lookahead {} -> {} ({}x{}, {}, {:.1f}/{:.1f} GiB VRAM free) to prevent VRAM "
                  "paging (set OPENOSV_NVENC_NO_VRAM_CAP=1 to override)",
                  logPrefix, requestedLookahead, maxSafeLa, width, height, tuneUhq ? "tune uhq" : "tune hq",
                  static_cast<double>(freeVram) / gib, static_cast<double>(totalVram) / gib);
        return maxSafeLa;
    }
    return std::nullopt;
}

#endif

}  // namespace

// ===========================================================================
//  DirectNvencSurface
// ===========================================================================

DirectNvencSurface::~DirectNvencSurface() { reset(); }

DirectNvencSurface::DirectNvencSurface(DirectNvencSurface&& other) noexcept
    : frame(other.frame),
      y(other.y),
      yPitchBytes(other.yPitchBytes),
      uv(other.uv),
      uvPitchBytes(other.uvPitchBytes) {
    other.frame = nullptr;
    other.y = nullptr;
    other.yPitchBytes = 0;
    other.uv = nullptr;
    other.uvPitchBytes = 0;
}

DirectNvencSurface& DirectNvencSurface::operator=(DirectNvencSurface&& other) noexcept {
    if (this != &other) {
        reset();
        frame = other.frame;
        y = other.y;
        yPitchBytes = other.yPitchBytes;
        uv = other.uv;
        uvPitchBytes = other.uvPitchBytes;
        other.frame = nullptr;
        other.y = nullptr;
        other.yPitchBytes = 0;
        other.uv = nullptr;
        other.uvPitchBytes = 0;
    }
    return *this;
}

void DirectNvencSurface::reset() noexcept {
#if defined(OSV_HAVE_CUDA) && defined(OSV_HAVE_FFMPEG)
    if (frame != nullptr) {
        av_frame_free(&frame);
    }
#endif
    frame = nullptr;
    y = nullptr;
    yPitchBytes = 0;
    uv = nullptr;
    uvPitchBytes = 0;
}

// ===========================================================================
//  DirectNvencWriter::Impl
// ===========================================================================

bool DirectNvencWriter::disabledByEnv() noexcept {
    const char* v = std::getenv("OPENOSV_DIRECT_NVENC");
    if (!v || !*v) {
        return false;
    }
    return std::string_view(v) == "0" || std::string_view(v) == "false" || std::string_view(v) == "off";
}

#if defined(OSV_HAVE_CUDA) && defined(OSV_HAVE_FFMPEG)

struct DirectNvencWriter::Impl {
    // Keep our staging queue compact (2 surfaces = ~177 MB at 8K): NVENC's own
    // lookahead buffer already absorbs jitter, and extra queued 8K CUDA surfaces
    // eat VRAM needed by NVDEC + NVENC UHQ on 8-12 GB GPUs.
    static constexpr std::size_t kQueueCapacity = 2u;

    io::PipeTransfer transfer = io::PipeTransfer::PQ;
    CUdevice cuDev = 0;
    CUcontext cuCtx = nullptr;
    bool cuCtxRetained = false;
    AVBufferRef* hwDeviceCtx = nullptr;
    AVBufferRef* hwFramesCtx = nullptr;
    AVCodecContext* encCtx = nullptr;
    AVFormatContext* fmtCtx = nullptr;
    AVStream* videoStream = nullptr;

    // Optional copied audio input.
    AVFormatContext* audioFmtCtx = nullptr;
    AVStream* audioOutStream = nullptr;
    int audioInIndex = -1;
    std::int64_t audioOffsetPts = AV_NOPTS_VALUE;
    std::int64_t audioStartTargetPts = 0;
    std::int64_t lastAudioDts = AV_NOPTS_VALUE;
    bool audioEof = false;

    AVPacket* encPkt = nullptr;
    AVPacket* audioPkt = nullptr;
    bool hasPendingAudio = false;
    bool headerWritten = false;
    bool closed = false;
    std::int64_t nextFramePts = 0;

    // Async encoder thread queue of CUDA AVFrame* handles.
    std::mutex queueMutex;
    std::condition_variable queueNotEmpty;
    std::condition_variable queueNotFull;
    std::deque<AVFrame*> queue;
    bool stopQueue = false;
    std::thread worker;

    std::atomic<bool> failed{false};
    mutable std::mutex errMutex;
    std::string errorMsg;

    ~Impl() { (void)closeAll(); }

    void recordFailure(std::string msg) {
        {
            std::lock_guard<std::mutex> lock(errMutex);
            if (errorMsg.empty()) {
                errorMsg = std::move(msg);
            }
        }
        failed.store(true, std::memory_order_release);
    }

    Status drainEncoderPackets() {
        for (;;) {
            const int ret = avcodec_receive_packet(encCtx, encPkt);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                return okStatus();
            }
            if (ret < 0) {
                return failStatus(ErrorCode::Io, "direct NVENC receive_packet failed: " + avErrStr(ret));
            }
            encPkt->stream_index = videoStream->index;
            av_packet_rescale_ts(encPkt, encCtx->time_base, videoStream->time_base);
            const int wret = av_interleaved_write_frame(fmtCtx, encPkt);
            av_packet_unref(encPkt);
            if (wret < 0) {
                return failStatus(ErrorCode::Io, "direct NVENC mux video packet failed: " + avErrStr(wret));
            }
        }
    }

    void pumpAudioUpTo(double videoLimitSec, bool finalFlush = false) {
        if (!audioFmtCtx || !audioOutStream || audioInIndex < 0 || audioEof) {
            return;
        }
        const AVStream* inSt = audioFmtCtx->streams[audioInIndex];
        while (!audioEof) {
            if (!hasPendingAudio) {
                const int ret = av_read_frame(audioFmtCtx, audioPkt);
                if (ret < 0) {
                    audioEof = true;
                    return;
                }
                if (audioPkt->stream_index != audioInIndex) {
                    av_packet_unref(audioPkt);
                    continue;
                }
            } else {
                hasPendingAudio = false;
            }
            const std::int64_t rawTs = (audioPkt->pts != AV_NOPTS_VALUE) ? audioPkt->pts : audioPkt->dts;
            if (rawTs == AV_NOPTS_VALUE) {
                av_packet_unref(audioPkt);
                continue;
            }
            if (audioStartTargetPts > 0 && rawTs < audioStartTargetPts) {
                av_packet_unref(audioPkt);
                continue;
            }
            if (audioOffsetPts == AV_NOPTS_VALUE) {
                audioOffsetPts = (audioStartTargetPts > 0) ? audioStartTargetPts : rawTs;
            }
            const std::int64_t relPts = std::max<std::int64_t>(0, rawTs - audioOffsetPts);
            const double pktSec = static_cast<double>(relPts) * av_q2d(inSt->time_base);
            if (pktSec > videoLimitSec) {
                if (finalFlush) {
                    // End of video: clamp audio to the rendered video duration (-shortest).
                    av_packet_unref(audioPkt);
                    audioEof = true;
                } else {
                    // Keep this packet stashed until more video frames arrive.
                    hasPendingAudio = true;
                }
                return;
            }
            audioPkt->pts = relPts;
            if (audioPkt->dts != AV_NOPTS_VALUE) {
                audioPkt->dts = std::max<std::int64_t>(0, audioPkt->dts - audioOffsetPts);
                if (audioPkt->dts > audioPkt->pts) {
                    audioPkt->dts = audioPkt->pts;
                }
            } else {
                audioPkt->dts = audioPkt->pts;
            }
            av_packet_rescale_ts(audioPkt, inSt->time_base, audioOutStream->time_base);
            if (lastAudioDts != AV_NOPTS_VALUE && audioPkt->dts <= lastAudioDts) {
                audioPkt->dts = lastAudioDts + 1;
                if (audioPkt->pts < audioPkt->dts) {
                    audioPkt->pts = audioPkt->dts;
                }
            }
            lastAudioDts = audioPkt->dts;
            audioPkt->stream_index = audioOutStream->index;
            audioPkt->pos = -1;
            const int wret = av_interleaved_write_frame(fmtCtx, audioPkt);
            av_packet_unref(audioPkt);
            if (wret < 0) {
                recordFailure("direct NVENC mux audio packet failed: " + avErrStr(wret));
                audioEof = true;
                return;
            }
        }
    }

    void workerLoop() {
        for (;;) {
            AVFrame* frame = nullptr;
            {
                std::unique_lock<std::mutex> lock(queueMutex);
                queueNotEmpty.wait(lock, [&] { return !queue.empty() || stopQueue; });
                if (queue.empty() && stopQueue) {
                    break;
                }
                frame = queue.front();
                queue.pop_front();
                queueNotFull.notify_one();
            }
            if (failed.load(std::memory_order_acquire)) {
                av_frame_free(&frame);
                continue;
            }
            frame->pts = nextFramePts++;
            const int sret = avcodec_send_frame(encCtx, frame);
            av_frame_free(&frame);
            if (sret < 0) {
                recordFailure("direct NVENC send_frame failed: " + avErrStr(sret));
                continue;
            }
            Status st = drainEncoderPackets();
            if (!st.ok()) {
                recordFailure(st.error().message);
                continue;
            }
            const double curVideoSec = static_cast<double>(nextFramePts) * av_q2d(encCtx->time_base);
            pumpAudioUpTo(curVideoSec);
        }
    }

    Status closeAll() {
        if (closed) {
            return okStatus();
        }
        closed = true;

        {
            std::lock_guard<std::mutex> lock(queueMutex);
            stopQueue = true;
        }
        queueNotEmpty.notify_all();
        queueNotFull.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
        // Drain any leftover queued frames if worker bailed early.
        while (!queue.empty()) {
            AVFrame* f = queue.front();
            queue.pop_front();
            av_frame_free(&f);
        }

        Status finalStatus = okStatus();
        if (failed.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(errMutex);
            finalStatus = failStatus(ErrorCode::Io, errorMsg.empty() ? "direct NVENC failed" : errorMsg);
        } else if (encCtx && fmtCtx && headerWritten) {
            const int fret = avcodec_send_frame(encCtx, nullptr);
            if (fret < 0 && fret != AVERROR_EOF) {
                finalStatus = failStatus(ErrorCode::Io, "direct NVENC flush failed: " + avErrStr(fret));
            } else {
                finalStatus = drainEncoderPackets();
            }
            if (finalStatus.ok() && nextFramePts > 0) {
                const double totalVideoSec = static_cast<double>(nextFramePts) * av_q2d(encCtx->time_base);
                pumpAudioUpTo(totalVideoSec, /*finalFlush=*/true);
                if (failed.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lock(errMutex);
                    finalStatus = failStatus(ErrorCode::Io, errorMsg);
                }
            }
            if (finalStatus.ok()) {
                const int tret = av_write_trailer(fmtCtx);
                if (tret < 0) {
                    finalStatus = failStatus(ErrorCode::Io, "direct NVENC write_trailer failed: " + avErrStr(tret));
                }
            }
        }

        if (audioPkt) {
            if (hasPendingAudio) {
                av_packet_unref(audioPkt);
                hasPendingAudio = false;
            }
            av_packet_free(&audioPkt);
        }
        if (encPkt) {
            av_packet_free(&encPkt);
        }
        if (audioFmtCtx) {
            avformat_close_input(&audioFmtCtx);
        }
        if (fmtCtx) {
            if (fmtCtx->pb && !(fmtCtx->oformat->flags & AVFMT_NOFILE)) {
                avio_closep(&fmtCtx->pb);
            }
            avformat_free_context(fmtCtx);
            fmtCtx = nullptr;
        }
        if (encCtx) {
            avcodec_free_context(&encCtx);
        }
        if (hwFramesCtx) {
            av_buffer_unref(&hwFramesCtx);
        }
        if (hwDeviceCtx) {
            av_buffer_unref(&hwDeviceCtx);
        }
        if (cuCtxRetained) {
            (void)cuDevicePrimaryCtxRelease(cuDev);
            cuCtx = nullptr;
            cuCtxRetained = false;
        }
        return finalStatus;
    }
};

DirectNvencWriter::DirectNvencWriter() noexcept = default;
DirectNvencWriter::DirectNvencWriter(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
DirectNvencWriter::~DirectNvencWriter() = default;
DirectNvencWriter::DirectNvencWriter(DirectNvencWriter&&) noexcept = default;
DirectNvencWriter& DirectNvencWriter::operator=(DirectNvencWriter&&) noexcept = default;

Result<DirectNvencWriter> DirectNvencWriter::open(const DirectNvencOptions& opt,
                                                  const std::filesystem::path& outputPath) {
    if (disabledByEnv()) {
        return Error{ErrorCode::Unsupported, "direct NVENC disabled by OPENOSV_DIRECT_NVENC=0"};
    }
    if (opt.width == 0 || opt.height == 0 || (opt.width & 1u) != 0u || (opt.height & 1u) != 0u) {
        return Error{ErrorCode::InvalidArgument, "direct NVENC requires non-zero even dimensions"};
    }
    if (!opt.encoderGpu.empty()) {
        const std::string trimmed = trimAscii(opt.encoderGpu);
        std::string lower = trimmed;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower != "auto") {
            const auto parsedGpu = parseIntExact(trimmed);
            if (!parsedGpu.has_value() || *parsedGpu != opt.cudaDevice) {
                return Error{ErrorCode::Unsupported,
                             "direct NVENC requires --encoder-gpu to match the CUDA render GPU"};
            }
        }
    }

    const AVCodec* codec = avcodec_find_encoder_by_name("hevc_nvenc");
    if (!codec) {
        return Error{ErrorCode::Unsupported, "linked libavcodec does not include hevc_nvenc"};
    }

    auto impl = std::make_unique<Impl>();
    impl->transfer = opt.transfer;

    // 1. Adopt the exact same CUDA primary context that CudaRenderer &
    //    GpuClipDecoder use (mirrors src/osv/video/Decoder.cpp setupExternalCuda).
    CUresult cuErr = cuInit(0);
    if (cuErr != CUDA_SUCCESS) {
        return Error{ErrorCode::Gpu, "direct NVENC cuInit failed (" + std::to_string(static_cast<int>(cuErr)) + ")"};
    }
    cuErr = cuDeviceGet(&impl->cuDev, opt.cudaDevice);
    if (cuErr != CUDA_SUCCESS) {
        return Error{ErrorCode::Gpu,
                     "direct NVENC cuDeviceGet(" + std::to_string(opt.cudaDevice) + ") failed (" +
                         std::to_string(static_cast<int>(cuErr)) + ")"};
    }
    cuErr = cuDevicePrimaryCtxRetain(&impl->cuCtx, impl->cuDev);
    if (cuErr != CUDA_SUCCESS || !impl->cuCtx) {
        return Error{ErrorCode::Gpu,
                     "direct NVENC cuDevicePrimaryCtxRetain failed (" + std::to_string(static_cast<int>(cuErr)) + ")"};
    }
    impl->cuCtxRetained = true;

    impl->hwDeviceCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_CUDA);
    if (!impl->hwDeviceCtx || !impl->hwDeviceCtx->data) {
        return Error{ErrorCode::Gpu, "direct NVENC av_hwdevice_ctx_alloc(CUDA) failed"};
    }
    {
        auto* deviceCtx = reinterpret_cast<AVHWDeviceContext*>(impl->hwDeviceCtx->data);
        auto* cudaHwCtx = static_cast<AVCUDADeviceContext*>(deviceCtx->hwctx);
        if (!cudaHwCtx) {
            return Error{ErrorCode::Internal, "direct NVENC CUDA device context has no hwctx"};
        }
        cudaHwCtx->cuda_ctx = impl->cuCtx;
        cudaHwCtx->stream = nullptr;
    }
    int ret = av_hwdevice_ctx_init(impl->hwDeviceCtx);
    if (ret < 0) {
        return Error{ErrorCode::Gpu, "direct NVENC av_hwdevice_ctx_init(CUDA) failed: " + avErrStr(ret)};
    }

    // 2. Dynamic CUDA P010LE frame pool.
    impl->hwFramesCtx = av_hwframe_ctx_alloc(impl->hwDeviceCtx);
    if (!impl->hwFramesCtx) {
        return Error{ErrorCode::Gpu, "direct NVENC av_hwframe_ctx_alloc failed"};
    }
    auto* framesCtx = reinterpret_cast<AVHWFramesContext*>(impl->hwFramesCtx->data);
    framesCtx->format = AV_PIX_FMT_CUDA;
    framesCtx->sw_format = AV_PIX_FMT_P010LE;
    framesCtx->width = static_cast<int>(opt.width);
    framesCtx->height = static_cast<int>(opt.height);
    framesCtx->initial_pool_size = 0;  // dynamic pool
    ret = av_hwframe_ctx_init(impl->hwFramesCtx);
    if (ret < 0) {
        return Error{ErrorCode::Gpu, "direct NVENC av_hwframe_ctx_init failed: " + avErrStr(ret)};
    }

    // 3. Allocate output container context first so we know AVFMT_GLOBALHEADER.
    const std::string outUtf8 = pathToUtf8(outputPath);
    ret = avformat_alloc_output_context2(&impl->fmtCtx, nullptr, nullptr, outUtf8.c_str());
    if (ret < 0 || !impl->fmtCtx) {
        return Error{ErrorCode::Io, "direct NVENC avformat_alloc_output_context2 failed: " + avErrStr(ret)};
    }

    // 4. Configure hevc_nvenc matching FfmpegPipe.cpp defaults + OPENOSV_NVENC_EXTRA.
    impl->encCtx = avcodec_alloc_context3(codec);
    if (!impl->encCtx) {
        return Error{ErrorCode::Internal, "direct NVENC avcodec_alloc_context3 failed"};
    }
    AVCodecContext* ec = impl->encCtx;
    ec->width = static_cast<int>(opt.width);
    ec->height = static_cast<int>(opt.height);
    ec->pix_fmt = AV_PIX_FMT_CUDA;
    ec->sw_pix_fmt = AV_PIX_FMT_P010LE;
    ec->hw_frames_ctx = av_buffer_ref(impl->hwFramesCtx);
    if (opt.fpsNum > 0 && opt.fpsDen > 0) {
        ec->framerate = AVRational{opt.fpsNum, opt.fpsDen};
        ec->time_base = AVRational{opt.fpsDen, opt.fpsNum};
    } else {
        const AVRational fr = av_d2q(opt.fps > 0.0 ? opt.fps : 30.0, 100000);
        ec->framerate = fr;
        ec->time_base = av_inv_q(fr);
    }
    ec->bit_rate = 0;
    ec->gop_size = 100;
    ec->max_b_frames = 2;
    setColorMetadata(ec, opt.transfer);
    if (impl->fmtCtx->oformat->flags & AVFMT_GLOBALHEADER) {
        ec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    AVDictionary* encOpts = nullptr;
    const auto freeOpts = [&]() {
        if (encOpts) {
            av_dict_free(&encOpts);
        }
    };
    av_dict_set(&encOpts, "preset", "p7", 0);
    av_dict_set(&encOpts, "rc", "vbr", 0);
    av_dict_set(&encOpts, "cq", std::to_string(std::clamp(opt.crf, 0, 51)).c_str(), 0);
    av_dict_set(&encOpts, "profile", "main10", 0);
    av_dict_set(&encOpts, "tune", "hq", 0);
    av_dict_set(&encOpts, "multipass", "fullres", 0);
    av_dict_set(&encOpts, "rc-lookahead", "32", 0);
    av_dict_set(&encOpts, "spatial-aq", "1", 0);
    av_dict_set(&encOpts, "aq-strength", "8", 0);

    std::string extraSummary;
    bool explicitBf = false;
    bool tuneUhq = false;
    bool multipassFullres = true;
    int requestedLookahead = 32;
    if (const char* envExtra = std::getenv("OPENOSV_NVENC_EXTRA"); envExtra && *envExtra) {
        extraSummary = envExtra;
        std::vector<std::string> tokens;
        splitExtraTokens(envExtra, tokens);
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            const std::string& tok = tokens[i];
            if (tok.empty() || tok[0] != '-' || i + 1u >= tokens.size()) {
                freeOpts();
                return Error{ErrorCode::Unsupported, "direct NVENC cannot parse OPENOSV_NVENC_EXTRA token '" + tok + "'"};
            }
            const std::string& val = tokens[++i];
            std::string key = tok.substr(1);
            if (key == "g") {
                if (const auto g = parseIntExact(val); g.has_value() && *g >= 0) {
                    ec->gop_size = *g;
                } else {
                    freeOpts();
                    return Error{ErrorCode::Unsupported, "direct NVENC invalid -g '" + val + "'"};
                }
            } else if (key == "bf") {
                if (const auto bf = parseIntExact(val); bf.has_value() && *bf >= 0) {
                    ec->max_b_frames = *bf;
                    explicitBf = true;
                } else {
                    freeOpts();
                    return Error{ErrorCode::Unsupported, "direct NVENC invalid -bf '" + val + "'"};
                }
            } else if (key == "b:v" || key == "b") {
                if (const auto br = parseBitrate(val); br.has_value()) {
                    ec->bit_rate = *br;
                } else {
                    freeOpts();
                    return Error{ErrorCode::Unsupported, "direct NVENC invalid -b:v '" + val + "'"};
                }
            } else if (key == "maxrate") {
                if (const auto br = parseBitrate(val); br.has_value()) {
                    ec->rc_max_rate = *br;
                } else {
                    freeOpts();
                    return Error{ErrorCode::Unsupported, "direct NVENC invalid -maxrate '" + val + "'"};
                }
            } else if (key == "bufsize") {
                if (const auto br = parseBitrate(val); br.has_value()) {
                    ec->rc_buffer_size = static_cast<int>(std::min<std::int64_t>(*br, 2147483647LL));
                } else {
                    freeOpts();
                    return Error{ErrorCode::Unsupported, "direct NVENC invalid -bufsize '" + val + "'"};
                }
            } else if (key == "profile:v" || key == "profile") {
                av_dict_set(&encOpts, "profile", val.c_str(), 0);
            } else if (key == "gpu") {
                const auto parsedGpu = parseIntExact(val);
                if (!parsedGpu.has_value() || *parsedGpu != opt.cudaDevice) {
                    freeOpts();
                    return Error{ErrorCode::Unsupported,
                                 "direct NVENC -gpu differs from CUDA render device; falling back to pipe"};
                }
            } else if (key == "pix_fmt") {
                // Always P010LE on the CUDA surface; ignore redundant -pix_fmt p010le / yuv420p10le.
                if (val != "p010le" && val != "yuv420p10le") {
                    freeOpts();
                    return Error{ErrorCode::Unsupported, "direct NVENC unsupported -pix_fmt '" + val + "'"};
                }
            } else {
                if (key == "tune") {
                    tuneUhq = (val == "uhq");
                } else if (key == "multipass") {
                    multipassFullres = (val == "fullres");
                } else if (key == "rc-lookahead") {
                    if (const auto la = parseIntExact(val); la.has_value() && *la >= 0) {
                        requestedLookahead = *la;
                    }
                }
                av_dict_set(&encOpts, key.c_str(), val.c_str(), 0);
            }
        }
    }
    // NVIDIA NVENC HEVC UHQ requires 4 B-frames (InitializeEncoder fails with
    // invalid param (8) for -bf 0..3 when -tune uhq is active).
    if (tuneUhq && (!explicitBf || ec->max_b_frames != 4)) {
        ec->max_b_frames = 4;
    }

    // Prevent Windows WDDM VRAM-to-RAM paging cliffs on 8-12 GB GPUs and
    // guard against rc-lookahead=1 (rejected by NVENC with invalid param (8)).
    if (const auto cappedLa = computeSafeLookaheadForContext(impl->cuCtx, opt.width, opt.height, tuneUhq,
                                                             multipassFullres, requestedLookahead,
                                                             /*forPipeFallback=*/false, "direct NVENC");
        cappedLa.has_value()) {
        av_dict_set(&encOpts, "rc-lookahead", std::to_string(*cappedLa).c_str(), 0);
    }

    ret = avcodec_open2(ec, codec, &encOpts);
    if (ret < 0) {
        freeOpts();
        return Error{ErrorCode::Gpu, "direct NVENC avcodec_open2(hevc_nvenc) failed: " + avErrStr(ret)};
    }
    if (av_dict_count(encOpts) > 0) {
        std::string unused;
        const AVDictionaryEntry* e = nullptr;
        while ((e = av_dict_get(encOpts, "", e, AV_DICT_IGNORE_SUFFIX)) != nullptr) {
            if (!unused.empty()) {
                unused += ", ";
            }
            unused += e->key;
        }
        freeOpts();
        return Error{ErrorCode::Unsupported, "direct NVENC unrecognized option(s): " + unused};
    }
    freeOpts();

    // 5. Add output video stream.
    impl->videoStream = avformat_new_stream(impl->fmtCtx, nullptr);
    if (!impl->videoStream) {
        return Error{ErrorCode::Io, "direct NVENC avformat_new_stream(video) failed"};
    }
    ret = avcodec_parameters_from_context(impl->videoStream->codecpar, ec);
    if (ret < 0) {
        return Error{ErrorCode::Io, "direct NVENC avcodec_parameters_from_context failed: " + avErrStr(ret)};
    }
    impl->videoStream->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
    impl->videoStream->time_base = ec->time_base;
    impl->videoStream->avg_frame_rate = ec->framerate;
    impl->videoStream->r_frame_rate = ec->framerate;

    // 6. Optional source audio copy.
    if (!opt.audioSource.empty()) {
        const std::string audioUtf8 = pathToUtf8(opt.audioSource);
        if (avformat_open_input(&impl->audioFmtCtx, audioUtf8.c_str(), nullptr, nullptr) == 0 &&
            avformat_find_stream_info(impl->audioFmtCtx, nullptr) >= 0) {
            for (unsigned i = 0; i < impl->audioFmtCtx->nb_streams; ++i) {
                if (impl->audioFmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                    impl->audioInIndex = static_cast<int>(i);
                    break;
                }
            }
            if (impl->audioInIndex >= 0) {
                // Skip demuxing multi-GB 8K video / djmd / dbgi tracks when reading audio.
                for (unsigned i = 0; i < impl->audioFmtCtx->nb_streams; ++i) {
                    if (static_cast<int>(i) != impl->audioInIndex) {
                        impl->audioFmtCtx->streams[i]->discard = AVDISCARD_ALL;
                    }
                }
                AVStream* inSt = impl->audioFmtCtx->streams[impl->audioInIndex];
                impl->audioOutStream = avformat_new_stream(impl->fmtCtx, nullptr);
                if (impl->audioOutStream &&
                    avcodec_parameters_copy(impl->audioOutStream->codecpar, inSt->codecpar) >= 0) {
                    impl->audioOutStream->codecpar->codec_tag = 0;
                    impl->audioOutStream->time_base = inSt->time_base;
                    if (std::isfinite(opt.audioStartSeconds) && opt.audioStartSeconds > 0.0) {
                        const double tb = av_q2d(inSt->time_base);
                        if (tb > 0.0) {
                            impl->audioStartTargetPts =
                                static_cast<std::int64_t>(std::llround(opt.audioStartSeconds / tb));
                            (void)av_seek_frame(impl->audioFmtCtx, impl->audioInIndex, impl->audioStartTargetPts,
                                                AVSEEK_FLAG_BACKWARD);
                        }
                    }
                } else {
                    impl->audioOutStream = nullptr;
                    impl->audioInIndex = -1;
                }
            }
        }
        if (impl->audioInIndex < 0 && impl->audioFmtCtx) {
            avformat_close_input(&impl->audioFmtCtx);
        }
    }

    // 7. Open output file and write header (+write_colr+faststart).
    if (!(impl->fmtCtx->oformat->flags & AVFMT_NOFILE)) {
        ret = avio_open(&impl->fmtCtx->pb, outUtf8.c_str(), AVIO_FLAG_WRITE);
        if (ret < 0) {
            return Error{ErrorCode::Io, "direct NVENC cannot open output '" + outUtf8 + "': " + avErrStr(ret)};
        }
    }
    AVDictionary* muxOpts = nullptr;
    av_dict_set(&muxOpts, "movflags", opt.faststart ? "+write_colr+faststart" : "+write_colr", 0);
    ret = avformat_write_header(impl->fmtCtx, &muxOpts);
    av_dict_free(&muxOpts);
    if (ret < 0) {
        return Error{ErrorCode::Io, "direct NVENC avformat_write_header failed: " + avErrStr(ret)};
    }
    impl->headerWritten = true;

    impl->encPkt = av_packet_alloc();
    impl->audioPkt = av_packet_alloc();
    if (!impl->encPkt || !impl->audioPkt) {
        return Error{ErrorCode::Internal, "direct NVENC av_packet_alloc failed"};
    }

    impl->worker = std::thread([p = impl.get()] { p->workerLoop(); });
    log::info("direct NVENC: zero-copy CUDA GPU {} -> hevc_nvenc p010le ({}x{} @ {:.3f} fps, cq {}{}) -> {}",
              opt.cudaDevice, opt.width, opt.height, av_q2d(ec->framerate), opt.crf,
              extraSummary.empty() ? std::string() : (", extra: " + extraSummary), outUtf8);
    return DirectNvencWriter(std::move(impl));
}

Result<DirectNvencSurface> DirectNvencWriter::acquireSurface() {
    if (!m_impl || !m_impl->hwFramesCtx) {
        return Error{ErrorCode::InvalidArgument, "direct NVENC writer is not open"};
    }
    AVFrame* frame = av_frame_alloc();
    if (!frame) {
        return Error{ErrorCode::Internal, "direct NVENC av_frame_alloc failed"};
    }
    const int ret = av_hwframe_get_buffer(m_impl->hwFramesCtx, frame, 0);
    if (ret < 0 || !frame->data[0] || !frame->data[1]) {
        av_frame_free(&frame);
        return Error{ErrorCode::Gpu, "direct NVENC av_hwframe_get_buffer failed: " + avErrStr(ret)};
    }
    applyFrameColor(frame, m_impl->transfer);
    DirectNvencSurface surf;
    surf.frame = frame;
    surf.y = reinterpret_cast<std::uint16_t*>(frame->data[0]);
    surf.yPitchBytes = static_cast<std::size_t>(frame->linesize[0]);
    surf.uv = reinterpret_cast<std::uint16_t*>(frame->data[1]);
    surf.uvPitchBytes = static_cast<std::size_t>(frame->linesize[1]);
    return surf;
}

Result<DirectNvencSurface> DirectNvencWriter::cloneSurfaceRef(const DirectNvencSurface& src) {
    if (!src.valid()) {
        return Error{ErrorCode::InvalidArgument, "direct NVENC cloneSurfaceRef on empty surface"};
    }
    AVFrame* cloned = av_frame_clone(src.frame);
    if (!cloned) {
        return Error{ErrorCode::Internal, "direct NVENC av_frame_clone failed"};
    }
    DirectNvencSurface out;
    out.frame = cloned;
    out.y = reinterpret_cast<std::uint16_t*>(cloned->data[0]);
    out.yPitchBytes = static_cast<std::size_t>(cloned->linesize[0]);
    out.uv = reinterpret_cast<std::uint16_t*>(cloned->data[1]);
    out.uvPitchBytes = static_cast<std::size_t>(cloned->linesize[1]);
    return out;
}

Status DirectNvencWriter::submitSurface(DirectNvencSurface surface) {
    if (!m_impl || m_impl->closed) {
        return failStatus(ErrorCode::InvalidArgument, "direct NVENC submitSurface on closed writer");
    }
    if (!surface.valid()) {
        return failStatus(ErrorCode::InvalidArgument, "direct NVENC submitSurface with empty surface");
    }
    if (m_impl->failed.load(std::memory_order_acquire)) {
        return failStatus(ErrorCode::Io, lastError());
    }
    std::unique_lock<std::mutex> lock(m_impl->queueMutex);
    m_impl->queueNotFull.wait(lock, [&] {
        return m_impl->queue.size() < Impl::kQueueCapacity || m_impl->stopQueue ||
               m_impl->failed.load(std::memory_order_acquire);
    });
    if (m_impl->failed.load(std::memory_order_acquire)) {
        return failStatus(ErrorCode::Io, lastError());
    }
    AVFrame* raw = surface.frame;
    surface.frame = nullptr;
    surface.y = nullptr;
    surface.uv = nullptr;
    m_impl->queue.push_back(raw);
    lock.unlock();
    m_impl->queueNotEmpty.notify_one();
    return okStatus();
}

bool DirectNvencWriter::failed() const noexcept {
    return m_impl && m_impl->failed.load(std::memory_order_acquire);
}

std::string DirectNvencWriter::lastError() const {
    if (!m_impl) {
        return {};
    }
    std::lock_guard<std::mutex> lock(m_impl->errMutex);
    return m_impl->errorMsg;
}

Status DirectNvencWriter::close() {
    if (!m_impl) {
        return okStatus();
    }
    return m_impl->closeAll();
}

std::optional<int> DirectNvencWriter::computeSafeLookahead(int cudaDevice, std::uint32_t width,
                                                           std::uint32_t height, bool forPipeFallback) {
    if (cudaDevice < 0 || width == 0 || height == 0) {
        return std::nullopt;
    }
    bool tuneUhq = false;
    bool multipassFullres = true;
    int requestedLookahead = 32;
    if (const char* envExtra = std::getenv("OPENOSV_NVENC_EXTRA"); envExtra && *envExtra) {
        std::vector<std::string> tokens;
        splitExtraTokens(envExtra, tokens);
        for (std::size_t i = 0; i + 1u < tokens.size(); ++i) {
            const std::string& tok = tokens[i];
            if (tok == "-tune") {
                tuneUhq = (tokens[++i] == "uhq");
            } else if (tok == "-multipass") {
                multipassFullres = (tokens[++i] == "fullres");
            } else if (tok == "-rc-lookahead") {
                if (const auto la = parseIntExact(tokens[++i]); la.has_value() && *la >= 0) {
                    requestedLookahead = *la;
                }
            }
        }
    }
    if (requestedLookahead == 1) {
        return 0;
    }
    if (cuInit(0) != CUDA_SUCCESS) {
        return std::nullopt;
    }
    CUdevice cuDev = 0;
    if (cuDeviceGet(&cuDev, cudaDevice) != CUDA_SUCCESS) {
        return std::nullopt;
    }
    CUcontext cuCtx = nullptr;
    if (cuDevicePrimaryCtxRetain(&cuCtx, cuDev) != CUDA_SUCCESS || !cuCtx) {
        return std::nullopt;
    }
    const std::optional<int> capped = computeSafeLookaheadForContext(
        cuCtx, width, height, tuneUhq, multipassFullres, requestedLookahead, forPipeFallback,
        forPipeFallback ? "ffmpeg NVENC pipe" : "direct NVENC");
    (void)cuDevicePrimaryCtxRelease(cuDev);
    return capped;
}

#else

struct DirectNvencWriter::Impl {};
DirectNvencWriter::DirectNvencWriter() noexcept = default;
DirectNvencWriter::DirectNvencWriter(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
DirectNvencWriter::~DirectNvencWriter() = default;
DirectNvencWriter::DirectNvencWriter(DirectNvencWriter&&) noexcept = default;
DirectNvencWriter& DirectNvencWriter::operator=(DirectNvencWriter&&) noexcept = default;

std::optional<int> DirectNvencWriter::computeSafeLookahead(int, std::uint32_t, std::uint32_t, bool) {
    return std::nullopt;
}

Result<DirectNvencWriter> DirectNvencWriter::open(const DirectNvencOptions&, const std::filesystem::path&) {
    return Error{ErrorCode::Unsupported, "direct NVENC requires CUDA + linked FFmpeg"};
}
Result<DirectNvencSurface> DirectNvencWriter::acquireSurface() {
    return Error{ErrorCode::Unsupported, "direct NVENC unavailable"};
}
Result<DirectNvencSurface> DirectNvencWriter::cloneSurfaceRef(const DirectNvencSurface&) {
    return Error{ErrorCode::Unsupported, "direct NVENC unavailable"};
}
Status DirectNvencWriter::submitSurface(DirectNvencSurface) {
    return failStatus(ErrorCode::Unsupported, "direct NVENC unavailable");
}
bool DirectNvencWriter::failed() const noexcept { return false; }
std::string DirectNvencWriter::lastError() const { return {}; }
Status DirectNvencWriter::close() { return okStatus(); }

#endif

}  // namespace osv::tool
