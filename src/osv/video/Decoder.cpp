// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HevcStreamDecoder implementation on top of libavcodec / libavformat.
//
// Two ways of getting packets into the decoder (see Decoder.h):
//   * avformat mode  - libavformat demuxes the MP4 through an AVIOContext
//                      whose callbacks read from our MappedFile, so files and
//                      in-memory buffers behave identically.  Seeking uses
//                      av_seek_frame(AVSEEK_FLAG_BACKWARD); the OpenOSV
//                      SampleTable, when the container parsed, only tells us
//                      whether a forward request is still inside the current
//                      GOP (so we can skip the seek).
//   * samples mode   - DecoderOptions::useContainerSamples.  The OpenOSV
//                      container parser supplies every sample; each one is
//                      rewritten from 4-byte NAL length prefixes to Annex-B
//                      start codes and pushed with avcodec_send_packet.  The
//                      extradata is the hvcC parameter sets in Annex-B form.
// Both modes share the same receive loop, the same pts -> frame index mapping
// and the same AVFrame -> PlanarFrame16 wrapping.  The mapping is the OpenOSV
// sample table whenever the container parsed (frame i == sample i, also on a
// variable-frame-rate clip); the average frame rate is only the fallback for
// files the parser declines.

#include "osv/video/Decoder.h"

#include "ContainerSource.h"
#include "FfmpegCommon.h"
#include "HwDeviceCache.h"
#include "osv/core/Crc64.h"
#include "osv/core/Log.h"
#include "osv/core/MappedFile.h"

#if defined(OSV_VIDEO_HAVE_CUDA)
#include <cuda_runtime.h>
// AVCUDADeviceContext, for decoding into a caller-supplied CUcontext.  The
// header declares types only (it pulls in cuda.h for CUcontext / CUstream),
// so nothing in this file links against the driver API because of it.
extern "C" {
#include <libavutil/hwcontext_cuda.h>
}
#endif

#include <algorithm>
#include <chrono>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <dxgi.h>
#include <windows.h>
#endif
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace osv::video {

namespace {

/// Milliseconds elapsed since `start` on the steady clock (never negative).
[[nodiscard]] double msSince(std::chrono::steady_clock::time_point start) noexcept {
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const double ms = std::chrono::duration<double, std::milli>(elapsed).count();
    return ms > 0.0 ? ms : 0.0;
}

}  // namespace

// =============================================================================
//  FFmpeg log routing (process wide, installed once)
// =============================================================================
namespace {

/// "OSVTAG01": marks an AVCodecContext::opaque that points at a CodecLogTag.
/// The trailing digits are the layout version; a change to CodecLogTag must
/// change them, so a module of another build never misreads one.
constexpr std::uint64_t kCodecLogTagMagic = 0x4F53565441473031ull;

/// @brief What every one of our AVCodecContexts carries in `opaque`.
///
/// av_log_set_callback() is PROCESS-wide: the importer (.prm) and the effect
/// (.aex) each link this file and share one avutil DLL, so whichever module
/// installed its callback last receives the FFmpeg messages of BOTH modules'
/// decoders, and of the frame-thread copies FFmpeg makes of each context
/// (those copy `opaque` too).  A line is only useful if it says which clip it
/// is about, so the context names its clip in a plain, standard-layout record
/// any module's callback can read without knowing Impl's layout: the magic
/// first, then the owning decoder (for get_format), then the clip's file name.
struct CodecLogTag {
    std::uint64_t magic = 0;  ///< kCodecLogTagMagic once filled in.
    void* owner = nullptr;    ///< The HevcStreamDecoder::Impl the context belongs to.
    char clip[96] = {};       ///< The clip's file name, 7-bit safe, NUL-terminated (truncated if longer).
};

/// @brief "[h264 'CAM_..._D.LRF'] " - who an FFmpeg message is about.
///
/// The AVClass item name (the codec for a codec context, the demuxer for a
/// format context) and the clip: from our tag for our own codec contexts,
/// from the name it was opened with for a format context.  Every AVClass
/// pointer is the first member of the struct FFmpeg logs with, so `avcl` can
/// be read that far for any message.  Never throws: a tag that cannot be
/// built is left out, the message itself still goes through.
///
/// @param avcl  The context FFmpeg passed to its log callback (may be null).
/// @return The tag with a trailing space, or an empty string.
std::string ffmpegLogTag(void* avcl) noexcept {
    try {
        if (avcl == nullptr) {
            return {};
        }
        const AVClass* cls = *static_cast<const AVClass* const*>(avcl);
        if (cls == nullptr) {
            return {};
        }
        // ---- the item: "h264", "hevc", "mov,mp4,m4a,3gp,3g2,mj2", ... ----------
        const char* item = cls->item_name ? cls->item_name(avcl) : cls->class_name;
        std::string out = "[";
        out += log::safe(item ? item : "?");
        // ---- the clip, for a codec context that carries our tag --------------------
        if (cls == avcodec_get_class()) {
            const auto* ctx = static_cast<const AVCodecContext*>(avcl);
            const auto* tag = static_cast<const CodecLogTag*>(ctx->opaque);
            if (tag != nullptr && tag->magic == kCodecLogTagMagic && tag->clip[0] != '\0') {
                // Bounded read: the array is NUL-terminated by construction,
                // but a foreign record must not make this run past it.
                const std::size_t n = ::strnlen(tag->clip, sizeof(tag->clip));
                out += " '";
                out.append(tag->clip, n);
                out += "'";
            }
        } else if (cls == avformat_get_class()) {
            // ---- the clip, for a demuxer: the name it was opened with ------------------
            // AVFormatContext::url is what avformat_open_input() was given (a
            // file name here, a full path for the importer's audio): its last
            // component names the clip, so a demuxer's line - "timescale not
            // set" - is attributable, and throttled per clip, like a codec's.
            const auto* fmt = static_cast<const AVFormatContext*>(avcl);
            if (fmt->url != nullptr && fmt->url[0] != '\0') {
                const std::string_view url(fmt->url, ::strnlen(fmt->url, 4096u));
                const std::size_t slash = url.find_last_of("/\\");
                const std::string_view name = slash == std::string_view::npos ? url : url.substr(slash + 1u);
                if (!name.empty()) {
                    out += " '";
                    out += log::safe(name.substr(0, 95u));
                    out += "'";
                }
            }
        }
        out += "] ";
        return out;
    } catch (...) {
        return {};
    }
}

/// Forward libav* log lines into osv::log so host applications see them in
/// their own sink.  Messages are truncated to a sane length and scrubbed to
/// 7-bit ASCII, and tagged with the codec and clip they are about
/// (ffmpegLogTag) because the callback serves every decoder in the process.
void ffmpegLogCallback(void* avcl, int level, const char* fmt, va_list args) {
    if (!fmt) {
        return;
    }
    // Map FFmpeg's levels onto ours before formatting so we do not pay for
    // strings nobody wants to see (AV_LOG_DEBUG and below are dropped).
    log::Level target = log::Level::Trace;
    if (level <= AV_LOG_ERROR) {
        target = log::Level::Error;
    } else if (level <= AV_LOG_WARNING) {
        target = log::Level::Warn;
    } else if (level <= AV_LOG_INFO) {
        target = log::Level::Debug;
    } else if (level <= AV_LOG_VERBOSE) {
        target = log::Level::Trace;
    } else {
        return;
    }
    if (!log::enabled(target)) {
        return;
    }
    char buffer[1024] = {};
    va_list copy;
    va_copy(copy, args);
    const int written = std::vsnprintf(buffer, sizeof(buffer), fmt, copy);
    va_end(copy);
    if (written <= 0) {
        return;
    }
    std::string text(buffer, static_cast<std::size_t>(std::min<int>(written, static_cast<int>(sizeof(buffer) - 1))));
    // FFmpeg terminates lines itself; our logger adds its own newline.
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    if (text.empty()) {
        return;
    }
    log::message(target, "ffmpeg: " + ffmpegLogTag(avcl) + log::safe(text));
}

/// Install the callback exactly once per process.
void ensureFfmpegLogging() {
    static std::once_flag once;
    std::call_once(once, [] {
        av_log_set_level(AV_LOG_WARNING);
        av_log_set_callback(&ffmpegLogCallback);
    });
}

/// Bits per luma sample of a software pixel format (0 when unknown).
std::uint8_t formatBitDepth(AVPixelFormat format) noexcept {
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(format);
    if (!desc || desc->nb_components < 1) {
        return 0;
    }
    return static_cast<std::uint8_t>(desc->comp[0].depth);
}

/// True for formats that live in GPU memory (AV_PIX_FMT_CUDA, D3D11, ...).
bool isHwFormat(AVPixelFormat format) noexcept {
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(format);
    return desc != nullptr && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0;
}

/// Printable pixel format name (never null).
const char* formatName(AVPixelFormat format) noexcept {
    const char* name = av_get_pix_fmt_name(format);
    return name ? name : "unknown";
}

/// AVHWDeviceType for one of our back-ends (NONE for None / Auto).
AVHWDeviceType hwDeviceType(HwAccel hw) noexcept {
    switch (hw) {
    case HwAccel::D3D11VA: return AV_HWDEVICE_TYPE_D3D11VA;
    case HwAccel::Cuda: return AV_HWDEVICE_TYPE_CUDA;
    case HwAccel::VideoToolbox: return AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
    case HwAccel::None:
    case HwAccel::Auto:
    default: return AV_HWDEVICE_TYPE_NONE;
    }
}

}  // namespace

// =============================================================================
//  HwAccel helpers (declared in HwAccel.h)
// =============================================================================
const char* hwAccelName(HwAccel hw) noexcept {
    switch (hw) {
    case HwAccel::None: return "none";
    case HwAccel::D3D11VA: return "d3d11va";
    case HwAccel::Cuda: return "cuda";
    case HwAccel::Auto: return "auto";
    case HwAccel::VideoToolbox: return "videotoolbox";
    }
    return "none";
}

std::optional<HwAccel> parseHwAccel(std::string_view text) noexcept {
    // Lower-case copy so "D3D11VA" and "d3d11va" both work on the CLI.
    std::string lower;
    lower.reserve(text.size());
    for (const char c : text) {
        lower.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    if (lower == "none" || lower == "sw" || lower == "software") {
        return HwAccel::None;
    }
    if (lower == "d3d11va" || lower == "d3d11") {
        return HwAccel::D3D11VA;
    }
    if (lower == "cuda" || lower == "nvdec") {
        return HwAccel::Cuda;
    }
    if (lower == "auto") {
        return HwAccel::Auto;
    }
    if (lower == "videotoolbox" || lower == "vt") {
        return HwAccel::VideoToolbox;
    }
    return std::nullopt;
}

// =============================================================================
//  Impl
// =============================================================================
struct HevcStreamDecoder::Impl {
    // ---- source -------------------------------------------------------------
    std::filesystem::path path;                          ///< File being decoded (for messages).
    MappedFile mapping;                                  ///< Backing bytes for the AVIO callbacks.
    std::uint64_t avioPos = 0;                           ///< Read cursor of the AVIO callbacks.
    AVIOContext* avio = nullptr;                         ///< Custom IO (freed manually, see close()).
    std::unique_ptr<detail::ContainerSource> container;  ///< Our parser (sync info / sample feed).
    bool samplesMode = false;                            ///< True when packets come from `container`.

    // ---- libavformat (avformat mode only) ----------------------------------
    ff::FormatContextPtr fmt;
    int streamIndex = -1;
    AVStream* stream = nullptr;                          ///< Owned by `fmt`.
    std::int64_t startPts = 0;                           ///< pts of frame 0 (edit-list offset).

    // ---- libavcodec ---------------------------------------------------------
    const AVCodec* codec = nullptr;
    ff::CodecContextPtr codecCtx;
    ff::BufferRefPtr hwDevice;
    /// The process-wide device `hwDevice` references (see HwDeviceCache.h);
    /// holding it is what keeps the device alive for the next decoder.
    std::shared_ptr<detail::SharedHwDevice> sharedDevice;
    bool shareHwDevice = true;                           ///< DecoderOptions::shareHwDevice.
    int hwDeviceSlot = 0;                                ///< DecoderOptions::hwDeviceSlot.
    bool deferFirstFrame = false;                        ///< DecoderOptions::deferFirstFrame.
    ff::PacketPtr packet;                                ///< Reused for every send.
    AVPixelFormat hwPixFmt = AV_PIX_FMT_NONE;            ///< Format get_format() must pick.
    HwAccel requestedHw = HwAccel::None;
    HwAccel activeHw = HwAccel::None;
    bool keepOnDevice = false;
    int cudaDeviceIndex = 0;
    void* cudaContext = nullptr;                         ///< Caller's CUcontext (nullptr = FFmpeg creates one).
    void* cudaStream = nullptr;                          ///< Caller's CUstream for FFmpeg's copies (with cudaContext).

    // ---- stream properties --------------------------------------------------
    std::uint32_t trackId = 0;
    std::uint32_t frameCount = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t sourceBitDepth = 0;
    double fps = 0.0;
    TimeBase timeBase{1, 60000};

    // ---- decode state -------------------------------------------------------
    std::uint32_t nextIndex = 0;          ///< What next() returns.
    bool positionValid = false;           ///< True once a decode succeeded and nothing failed since.
    std::int64_t lastDecodedIndex = -1;   ///< Index of the last frame libavcodec produced (-1 = none).
    bool eofSent = false;                 ///< avcodec_send_packet(nullptr) already issued.
    std::uint32_t sampleCursor = 0;       ///< Samples mode: next sample to push.
    std::optional<std::int64_t> lastPts;  ///< pts of the last frame handed out.
    std::optional<DeviceFrameRef> lastDevice;

    // ---- diagnostics --------------------------------------------------------
    DecoderOpenTimings timings;           ///< Filled phase by phase while open() runs.
    /// What codecCtx->opaque points at: the clip name for FFmpeg's log lines
    /// and the way back to this Impl for get_format (see CodecLogTag).  A
    /// member of the heap-allocated Impl, so its address is stable for the
    /// codec context's whole life, moves of the decoder included.
    CodecLogTag logTag;
    std::optional<DecodedFrameInfo> lastInfo;  ///< lastFrameInfo(): the last picture returned or refused.
    /// The first picture since the last key frame that libavcodec flagged as
    /// damaged, catch-up pictures included (DecodedFrameInfo::gopDamagedAt);
    /// -1 when none.  Reset by every key frame and every seek.
    std::int64_t gopDamagedAt = -1;
    /// Damaged SOFTWARE pictures warned about so far; after
    /// kFlaggedSoftwareWarnings the rest are logged at Debug, so one broken
    /// recording cannot flood a log with a line per frame.
    std::uint32_t flaggedSoftwareWarnings = 0;
    static constexpr std::uint32_t kFlaggedSoftwareWarnings = 3;

    // ---- runs no decoder can produce (UndecodableRun) -----------------------
    /// The undecodable runs this decoder has met, in the order found.  They
    /// are a property of the file, so they are never forgotten.  Guarded by
    /// runsMutex because undecodableRun() may be asked from another thread
    /// while this decoder decodes (GpuClipDecoder's decode-ahead predicate
    /// does); a leaf lock - nothing else is ever taken while it is held.
    std::vector<UndecodableRun> runs;
    mutable std::mutex runsMutex;
    /// The sample the feed was put on by the last seek (its decode start),
    /// so a skip right after a seek still has a known first sample.
    std::uint32_t decodeStartSample = 0;

    // ---- lifetime -----------------------------------------------------------
    ~Impl() { close(); }

    /// Release everything in the right order.  libavformat does not touch a
    /// custom AVIOContext, so its buffer and the context are ours to free.
    void close() noexcept {
        lastDevice.reset();
        packet.reset();
        codecCtx.reset();
        hwDevice.reset();
        // Last reference to the device record goes after the codec context
        // and our own ref, so a shared device outlives every user it had.
        sharedDevice.reset();
        fmt.reset();
        stream = nullptr;
        if (avio) {
            av_freep(&avio->buffer);
            avio_context_free(&avio);
            avio = nullptr;
        }
        container.reset();
        // The codec context (and every frame-thread copy of it) is gone, so
        // nothing reads the tag any more; clearing the magic makes a stale
        // pointer to it fail the check instead of naming a closed clip.
        logTag.magic = 0;
        logTag.owner = nullptr;
    }

    /// The clip's file name as it appears in this decoder's log lines.
    [[nodiscard]] const char* clipForLog() const noexcept { return logTag.clip[0] != '\0' ? logTag.clip : "?"; }

    // -------------------------------------------------------------------------
    //  AVIO callbacks over the mapping
    // -------------------------------------------------------------------------
    static int avioRead(void* opaque, std::uint8_t* buf, int bufSize) noexcept {
        Impl* self = static_cast<Impl*>(opaque);
        if (!self || !buf || bufSize <= 0) {
            return AVERROR(EINVAL);
        }
        const ByteSpan bytes = self->mapping.span();
        if (self->avioPos >= bytes.size()) {
            return AVERROR_EOF;
        }
        const std::uint64_t remaining = bytes.size() - self->avioPos;
        const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, static_cast<std::uint64_t>(bufSize)));
        std::memcpy(buf, bytes.data() + self->avioPos, take);
        self->avioPos += take;
        return static_cast<int>(take);
    }

    static std::int64_t avioSeek(void* opaque, std::int64_t offset, int whence) noexcept {
        Impl* self = static_cast<Impl*>(opaque);
        if (!self) {
            return AVERROR(EINVAL);
        }
        const std::int64_t size = static_cast<std::int64_t>(self->mapping.size());
        // AVSEEK_SIZE asks for the stream length without moving the cursor.
        if (whence & AVSEEK_SIZE) {
            return size;
        }
        std::int64_t base = 0;
        switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = static_cast<std::int64_t>(self->avioPos); break;
        case SEEK_END: base = size; break;
        default: return AVERROR(EINVAL);
        }
        const std::int64_t target = base + offset;
        if (target < 0 || target > size) {
            return AVERROR(EINVAL);
        }
        self->avioPos = static_cast<std::uint64_t>(target);
        return target;
    }

    // -------------------------------------------------------------------------
    //  get_format: pick the hardware surface format when one was set up
    // -------------------------------------------------------------------------
    static AVPixelFormat getFormat(AVCodecContext* ctx, const AVPixelFormat* formats) noexcept {
        // opaque is the CodecLogTag (see openCodec); its owner is this Impl.
        const auto* tag = ctx ? static_cast<const CodecLogTag*>(ctx->opaque) : nullptr;
        Impl* self = (tag != nullptr && tag->magic == kCodecLogTagMagic) ? static_cast<Impl*>(tag->owner) : nullptr;
        if (!formats) {
            return AV_PIX_FMT_NONE;
        }
        if (self && self->hwPixFmt != AV_PIX_FMT_NONE) {
            for (const AVPixelFormat* p = formats; *p != AV_PIX_FMT_NONE; ++p) {
                if (*p == self->hwPixFmt) {
                    return *p;
                }
            }
            // The decoder did not offer our surface type (e.g. the GPU lacks
            // Main10 support): drop to software and say so once.
            log::warn("video: {} hardware decoding unavailable for this stream, falling back to software",
                      hwAccelName(self->activeHw));
            self->activeHw = HwAccel::None;
            self->hwPixFmt = AV_PIX_FMT_NONE;
        }
        // First software format offered.
        for (const AVPixelFormat* p = formats; *p != AV_PIX_FMT_NONE; ++p) {
            if (!isHwFormat(*p)) {
                return *p;
            }
        }
        return formats[0];
    }

    // -------------------------------------------------------------------------
    //  Hardware device creation
    // -------------------------------------------------------------------------
    Status setupHardware(HwAccel want) {
        const AVHWDeviceType type = hwDeviceType(want);
        if (type == AV_HWDEVICE_TYPE_NONE || !codec) {
            return failStatus(ErrorCode::InvalidArgument, "no hardware type requested");
        }
        // The decoder must advertise a hw config that works through a
        // device context for this type (hevc/h264 do for both back-ends).
        AVPixelFormat surface = AV_PIX_FMT_NONE;
        for (int i = 0;; ++i) {
            const AVCodecHWConfig* cfg = avcodec_get_hw_config(codec, i);
            if (!cfg) {
                break;
            }
            if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0 && cfg->device_type == type) {
                surface = cfg->pix_fmt;
                break;
            }
        }
        if (surface == AV_PIX_FMT_NONE) {
            return failStatus(ErrorCode::Unsupported, std::string("decoder ") + codec->name +
                                                          " has no " + hwAccelName(want) + " hardware path");
        }
        // A caller-supplied CUDA context takes its own route: FFmpeg must
        // wrap that context rather than create one, and the runtime-API
        // device check below would bind this thread to the primary context,
        // which is exactly what a host with its own context must not see.
        if (want == HwAccel::Cuda && cudaContext != nullptr) {
            return setupExternalCuda(surface);
        }
#if defined(OSV_VIDEO_HAVE_CUDA)
        // With the CUDA runtime linked we can validate the device ordinal up
        // front and give a clearer message than FFmpeg's generic failure.
        if (want == HwAccel::Cuda) {
            int count = 0;
            const cudaError_t err = cudaGetDeviceCount(&count);
            if (err != cudaSuccess || count <= 0) {
                return failStatus(ErrorCode::Unsupported, std::string("no CUDA device available (") +
                                                              cudaGetErrorString(err) + ")");
            }
            if (cudaDeviceIndex < 0 || cudaDeviceIndex >= count) {
                return failStatus(ErrorCode::InvalidArgument, "CUDA device index " + std::to_string(cudaDeviceIndex) +
                                                                  " out of range (" + std::to_string(count) + " devices)");
            }
        }
#endif
        // Device string: CUDA takes the ordinal, D3D11VA the adapter index
        // (empty = default adapter).  On Windows hybrid laptops (e.g. AMD iGPU
        // adapter 0 + discrete RX 6700S adapter 1), prefer the discrete GPU
        // with the largest DedicatedVideoMemory unless overridden via
        // OPENOSV_D3D11_ADAPTER or OPENOSV_AMF_ADAPTER.
        std::string deviceName;
        if (want == HwAccel::Cuda) {
            deviceName = std::to_string(cudaDeviceIndex);
        }
#if defined(_WIN32)
        else if (want == HwAccel::D3D11VA) {
            auto readIndexEnv = [](const wchar_t* name) -> std::string {
                wchar_t buf[32] = {};
                const DWORD n = ::GetEnvironmentVariableW(name, buf, 32);
                if (n == 0 || n >= 32) {
                    return {};
                }
                std::string s;
                for (DWORD i = 0; i < n; ++i) {
                    if (buf[i] >= L'0' && buf[i] <= L'9') {
                        s.push_back(static_cast<char>(buf[i]));
                    } else if (buf[i] != L' ' && buf[i] != L'\t') {
                        return {};
                    }
                }
                return s;
            };
            deviceName = readIndexEnv(L"OPENOSV_D3D11_ADAPTER");
            if (deviceName.empty()) {
                deviceName = readIndexEnv(L"OPENOSV_AMF_ADAPTER");
            }
            if (deviceName.empty()) {
                static const std::string bestDxgi = []() -> std::string {
                    using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
                    HMODULE dxgi = ::LoadLibraryW(L"dxgi.dll");
                    if (!dxgi) {
                        return {};
                    }
                    auto createFactory =
                        reinterpret_cast<CreateFactoryFn>(::GetProcAddress(dxgi, "CreateDXGIFactory1"));
                    if (!createFactory) {
                        ::FreeLibrary(dxgi);
                        return {};
                    }
                    IDXGIFactory1* factory = nullptr;
                    if (FAILED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) ||
                        !factory) {
                        ::FreeLibrary(dxgi);
                        return {};
                    }
                    int bestIdx = -1;
                    SIZE_T bestVram = 0;
                    int hwCount = 0;
                    for (UINT i = 0;; ++i) {
                        IDXGIAdapter1* adapter = nullptr;
                        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) {
                            break;
                        }
                        if (!adapter) {
                            continue;
                        }
                        DXGI_ADAPTER_DESC1 desc{};
                        if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                            ++hwCount;
                            if (bestIdx < 0 || desc.DedicatedVideoMemory > bestVram) {
                                bestIdx = static_cast<int>(i);
                                bestVram = desc.DedicatedVideoMemory;
                            }
                        }
                        adapter->Release();
                    }
                    factory->Release();
                    ::FreeLibrary(dxgi);
                    return (bestIdx > 0 && hwCount > 1) ? std::to_string(bestIdx) : std::string{};
                }();
                deviceName = bestDxgi;
            }
        }
#endif
        // The device itself comes from the process-wide cache (or is created
        // privately when the caller opted out of sharing).
        auto acquired = detail::acquireHwDevice(type, deviceName, hwDeviceSlot, shareHwDevice);
        if (!acquired.ok()) {
            return failStatus(acquired.error().code, acquired.error().message);
        }
        if (!acquired.value().device || !acquired.value().device->ref()) {
            return failStatus(ErrorCode::Internal, "hardware device cache returned no device");
        }
        // Our own reference for the codec context to share; the record keeps
        // the device registered for the next decoder.
        AVBufferRef* own = av_buffer_ref(acquired.value().device->ref());
        if (!own) {
            return failStatus(ErrorCode::Decoder, "cannot reference the hardware device");
        }
        hwDevice.reset(own);
        sharedDevice = std::move(acquired.value().device);
        timings.hwDeviceReused = acquired.value().reused;
        hwPixFmt = surface;
        return okStatus();
    }

    /// Build the CUDA device context around the caller's CUcontext (and
    /// stream).  av_hwdevice_ctx_alloc leaves AVCUDADeviceContext zeroed;
    /// filling cuda_ctx before av_hwdevice_ctx_init makes FFmpeg adopt the
    /// context without creating, retaining or destroying anything (its
    /// uninit only tears down contexts it allocated itself).
    Status setupExternalCuda(AVPixelFormat surface) {
#if defined(OSV_VIDEO_HAVE_CUDA)
        if (cudaContext == nullptr) {
            return failStatus(ErrorCode::InvalidArgument, "no external CUDA context supplied");
        }
        AVBufferRef* device = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_CUDA);
        if (!device || !device->data) {
            av_buffer_unref(&device);
            return failStatus(ErrorCode::Unsupported, "cannot allocate a CUDA device context");
        }
        // The two fields FFmpeg reads from a user-built CUDA device context.
        auto* deviceCtx = reinterpret_cast<AVHWDeviceContext*>(device->data);
        auto* cudaCtx = static_cast<AVCUDADeviceContext*>(deviceCtx->hwctx);
        if (!cudaCtx) {
            av_buffer_unref(&device);
            return failStatus(ErrorCode::Internal, "CUDA device context has no hwctx");
        }
        cudaCtx->cuda_ctx = static_cast<CUcontext>(cudaContext);
        cudaCtx->stream = static_cast<CUstream>(cudaStream);
        // init loads the driver entry points; it fails cleanly (and we free
        // the half-built context) on a machine without nvcuda.dll.
        const int ret = av_hwdevice_ctx_init(device);
        if (ret < 0) {
            av_buffer_unref(&device);
            return failStatus(ErrorCode::Unsupported, "cannot adopt the external CUDA context: " + ff::errorString(ret));
        }
        hwDevice.reset(device);
        hwPixFmt = surface;
        log::debug("video: track {} decodes into an external CUDA context{}", trackId,
                   cudaStream ? " on a caller stream" : "");
        return okStatus();
#else
        (void)surface;
        return failStatus(ErrorCode::Unsupported, "an external CUDA context needs a build with the CUDA toolkit");
#endif
    }

    // -------------------------------------------------------------------------
    //  Packet feeding
    // -------------------------------------------------------------------------

    /// Rewrite one length-prefixed sample into an Annex-B AVPacket.
    Status buildAnnexBPacket(const detail::SampleView& view, std::uint32_t lengthSize) {
        if (!packet) {
            return failStatus(ErrorCode::Internal, "packet not allocated");
        }
        if (lengthSize < 1 || lengthSize > 4) {
            return failStatus(ErrorCode::Malformed, "hvcC NAL length size " + std::to_string(lengthSize));
        }
        const ByteSpan in = view.bytes;
        // Pass 1: validate the NAL lengths and compute the output size.  The
        // output grows by (4 - lengthSize) bytes per NAL, zero on the Osmo.
        std::uint64_t pos = 0;
        std::uint64_t outSize = 0;
        std::uint32_t nalCount = 0;
        while (pos + lengthSize <= in.size()) {
            std::uint32_t len = 0;
            for (std::uint32_t i = 0; i < lengthSize; ++i) {
                len = (len << 8) | in[static_cast<std::size_t>(pos + i)];
            }
            pos += lengthSize;
            if (len == 0 || len > in.size() - pos) {
                return failStatus(ErrorCode::Malformed, "NAL length " + std::to_string(len) + " runs past sample of " +
                                                            std::to_string(in.size()) + " bytes");
            }
            pos += len;
            outSize += 4u + len;
            ++nalCount;
        }
        if (nalCount == 0) {
            return failStatus(ErrorCode::Malformed, "sample contains no NAL units");
        }
        if (outSize > static_cast<std::uint64_t>(INT32_MAX)) {
            return failStatus(ErrorCode::Malformed, "sample too large");
        }
        // Pass 2: copy with start codes.
        av_packet_unref(packet.get());
        const int ret = av_new_packet(packet.get(), static_cast<int>(outSize));
        if (ret < 0) {
            return failStatus(ErrorCode::Decoder, "av_new_packet: " + ff::errorString(ret));
        }
        std::uint8_t* out = packet->data;
        pos = 0;
        while (pos + lengthSize <= in.size()) {
            std::uint32_t len = 0;
            for (std::uint32_t i = 0; i < lengthSize; ++i) {
                len = (len << 8) | in[static_cast<std::size_t>(pos + i)];
            }
            pos += lengthSize;
            out[0] = 0;
            out[1] = 0;
            out[2] = 0;
            out[3] = 1;
            std::memcpy(out + 4, in.data() + pos, len);
            out += 4u + len;
            pos += len;
        }
        return okStatus();
    }

    /// Push exactly one packet (or the end-of-stream marker) into libavcodec.
    Status feedOnePacket() {
        if (!codecCtx || !packet) {
            return failStatus(ErrorCode::InvalidArgument, "decoder not open");
        }
        if (samplesMode) {
            // ---- samples mode: next container sample -------------------------
            if (!container || sampleCursor >= container->sampleCount()) {
                const int ret = avcodec_send_packet(codecCtx.get(), nullptr);
                eofSent = true;
                if (ret < 0 && ret != AVERROR_EOF) {
                    return failStatus(ErrorCode::Decoder, "flush: " + ff::errorString(ret));
                }
                return okStatus();
            }
            OSV_TRY_ASSIGN(const detail::SampleView view, container->sample(sampleCursor));
            OSV_TRY(buildAnnexBPacket(view, container->nalLengthSize()));
            packet->pts = view.dts + view.ctsOffset;
            packet->dts = view.dts;
            packet->flags = view.sync ? AV_PKT_FLAG_KEY : 0;
            packet->stream_index = 0;
            packet->time_base = AVRational{timeBase.num, timeBase.den};
            ++sampleCursor;
            const int ret = avcodec_send_packet(codecCtx.get(), packet.get());
            av_packet_unref(packet.get());
            if (ret < 0) {
                return failStatus(ErrorCode::Decoder, "avcodec_send_packet (sample " +
                                                          std::to_string(sampleCursor - 1) + "): " + ff::errorString(ret));
            }
            return okStatus();
        }
        // ---- avformat mode: next packet of our stream -----------------------
        if (!fmt) {
            return failStatus(ErrorCode::InvalidArgument, "decoder not open");
        }
        for (;;) {
            const int rr = av_read_frame(fmt.get(), packet.get());
            if (rr == AVERROR_EOF) {
                const int ret = avcodec_send_packet(codecCtx.get(), nullptr);
                eofSent = true;
                if (ret < 0 && ret != AVERROR_EOF) {
                    return failStatus(ErrorCode::Decoder, "flush: " + ff::errorString(ret));
                }
                return okStatus();
            }
            if (rr < 0) {
                return failStatus(ErrorCode::Decoder, "av_read_frame: " + ff::errorString(rr));
            }
            // Other streams are AVDISCARD_ALL, but be defensive anyway.
            if (packet->stream_index != streamIndex) {
                av_packet_unref(packet.get());
                continue;
            }
            const int ret = avcodec_send_packet(codecCtx.get(), packet.get());
            av_packet_unref(packet.get());
            if (ret < 0) {
                return failStatus(ErrorCode::Decoder, "avcodec_send_packet: " + ff::errorString(ret));
            }
            return okStatus();
        }
    }

    /// Next decoded frame in output order.  NotFound at the end of stream.
    Result<ff::FramePtr> receiveNext() {
        if (!codecCtx) {
            return Error{ErrorCode::InvalidArgument, "decoder not open"};
        }
        // Bound the loop: every iteration either yields a frame, pushes one
        // packet, or ends the stream, so frameCount + a margin is plenty.
        const std::uint64_t maxIterations = static_cast<std::uint64_t>(frameCount) * 2u + 64u;
        for (std::uint64_t iteration = 0; iteration < maxIterations; ++iteration) {
            ff::FramePtr out(av_frame_alloc());
            if (!out) {
                return Error{ErrorCode::Decoder, "av_frame_alloc failed"};
            }
            const int ret = avcodec_receive_frame(codecCtx.get(), out.get());
            if (ret == 0) {
                return out;
            }
            if (ret == AVERROR_EOF) {
                return Error{ErrorCode::NotFound, "end of stream"};
            }
            if (ret != AVERROR(EAGAIN)) {
                return Error{ErrorCode::Decoder, "avcodec_receive_frame: " + ff::errorString(ret)};
            }
            if (eofSent) {
                // EAGAIN after the flush marker cannot happen per the API
                // contract; treat it as the end rather than spinning.
                return Error{ErrorCode::NotFound, "end of stream"};
            }
            OSV_TRY(feedOnePacket());
        }
        return Error{ErrorCode::Decoder, "decoder produced no frame after feeding the whole stream"};
    }

    // -------------------------------------------------------------------------
    //  Timing helpers
    // -------------------------------------------------------------------------

    /// Presentation timestamp of a frame in stream ticks (falls back to the
    /// best-effort estimate, then to the last pts + one frame).
    std::int64_t framePts(const AVFrame& f) const noexcept {
        if (f.pts != AV_NOPTS_VALUE) {
            return f.pts;
        }
        if (f.best_effort_timestamp != AV_NOPTS_VALUE) {
            return f.best_effort_timestamp;
        }
        const double ticksPerFrame = ticksPerSecond() / (fps > 0.0 ? fps : 1.0);
        return lastPts.value_or(startPts - static_cast<std::int64_t>(std::llround(ticksPerFrame))) +
               static_cast<std::int64_t>(std::llround(ticksPerFrame));
    }

    [[nodiscard]] double ticksPerSecond() const noexcept {
        if (timeBase.num <= 0 || timeBase.den <= 0) {
            return 60000.0;
        }
        return static_cast<double>(timeBase.den) / static_cast<double>(timeBase.num);
    }

    /// True when frame indices come from our sample table rather than from
    /// the average frame rate: the container parser accepted the file, its
    /// table can index frames (no composition offsets, strictly increasing
    /// times - every camera file) and the stream's time base is the track's
    /// media timescale, so a decoded pts and the table's ticks are the same
    /// unit (libavformat's mov demuxer and the samples mode both use it).
    [[nodiscard]] bool tableTiming() const noexcept {
        return container != nullptr && container->indexedByTable() && timeBase.num == 1 &&
               static_cast<std::int64_t>(timeBase.den) == static_cast<std::int64_t>(container->timescale());
    }

    /// Frame index of a decoded picture's presentation time.
    ///
    /// With the sample table: the sample presented nearest to it, so frame
    /// i is sample i (== djmd frame i) even on a variable-frame-rate clip,
    /// where the camera wrote a dropped frame into the table as one longer
    /// sample.  Without it (a plain MP4 our parser declined): the old
    /// time-based index at the average rate, round((pts - startPts) * fps /
    /// ticksPerSecond).  On a constant-rate track both give the same number.
    [[nodiscard]] std::int64_t indexFromPts(std::int64_t pts) const noexcept {
        if (tableTiming()) {
            return container->sampleAt(pts - startPts);
        }
        const double seconds = static_cast<double>(pts - startPts) / ticksPerSecond();
        return static_cast<std::int64_t>(std::llround(seconds * fps));
    }

    /// Stream ticks for a libavformat seek to frame `index`: the sample's own
    /// presentation time plus 0.4 of its duration (so rounding in the demuxer
    /// can never land just before the keyframe), or with the average-rate
    /// fallback (index + 0.4) / fps.  Identical on a constant-rate track.
    [[nodiscard]] std::int64_t ptsForSeek(std::uint32_t index) const noexcept {
        if (tableTiming()) {
            const double margin = 0.4 * static_cast<double>(container->sampleDuration(index));
            return startPts + container->presentationTicks(index) + static_cast<std::int64_t>(std::llround(margin));
        }
        const double seconds = (static_cast<double>(index) + 0.4) / (fps > 0.0 ? fps : 1.0);
        return startPts + static_cast<std::int64_t>(std::llround(seconds * ticksPerSecond()));
    }

    [[nodiscard]] std::int64_t ptsToMicroseconds(std::int64_t pts) const noexcept {
        return static_cast<std::int64_t>(std::llround(static_cast<double>(pts) * 1e6 / ticksPerSecond()));
    }

    // -------------------------------------------------------------------------
    //  Seeking
    // -------------------------------------------------------------------------
    Status seekTo(std::uint32_t index) {
        if (!codecCtx) {
            return failStatus(ErrorCode::InvalidArgument, "decoder not open");
        }
        avcodec_flush_buffers(codecCtx.get());
        eofSent = false;
        lastDecodedIndex = -1;
        gopDamagedAt = -1;  // a decode from a sync sample inherits nothing
        if (samplesMode) {
            sampleCursor = container ? container->previousSync(index) : 0;
            decodeStartSample = sampleCursor;  // where the first picture after the seek comes from
            return okStatus();
        }
        if (!fmt) {
            return failStatus(ErrorCode::InvalidArgument, "decoder not open");
        }
        // libavformat seeks to the LISTED keyframe at or before the time.
        // When that one cannot start a decode (ContainerSource::previousSync:
        // one lens of a dropped-frame recording), aim at the real start
        // instead, so the decode passes a random access point before the
        // target; whatever precedes it is discarded like any catch-up frame.
        std::uint32_t seekIndex = index;
        decodeStartSample = 0;
        if (container) {
            const std::uint32_t start = container->previousSync(index);
            if (start != container->listedSync(index)) {
                seekIndex = start;
            }
            decodeStartSample = start;  // the random access point the decode passes first
        }
        const int ret = av_seek_frame(fmt.get(), streamIndex, ptsForSeek(seekIndex), AVSEEK_FLAG_BACKWARD);
        if (ret < 0) {
            return failStatus(ErrorCode::Decoder, "av_seek_frame(" + std::to_string(index) + "): " + ff::errorString(ret));
        }
        return okStatus();
    }

    /// True when `index` can be reached by decoding forward from the current
    /// position without a seek.
    [[nodiscard]] bool canDecodeForwardTo(std::uint32_t index) const noexcept {
        // After open(), a failed decode or a moved-from state the decoder's
        // position is unknown: always seek.
        if (!positionValid) {
            return false;
        }
        if (index < nextIndex) {
            return false;
        }
        if (index == nextIndex) {
            return true;
        }
        // Jumping ahead inside the current GOP is cheaper than a seek plus a
        // full GOP re-decode, but only our sample table knows the GOP layout.
        if (container && lastDecodedIndex >= 0) {
            return static_cast<std::int64_t>(container->previousSync(index)) <= lastDecodedIndex;
        }
        return false;
    }

    // -------------------------------------------------------------------------
    //  AVFrame -> PlanarFrame16
    // -------------------------------------------------------------------------

    /// Fill the dimension fields shared by every layout.
    static void fillGeometry(PlanarFrame16& out, const AVFrame& f) noexcept {
        out.width = static_cast<std::uint32_t>(std::max(0, f.width));
        out.height = static_cast<std::uint32_t>(std::max(0, f.height));
        out.chromaW = (out.width + 1) / 2;
        out.chromaH = (out.height + 1) / 2;
        out.narrowRange = f.color_range != AVCOL_RANGE_JPEG;
    }

    /// Widen 8-bit planes into an owned uint16 buffer (value << 2 so the
    /// samples sit on the 10-bit scale the rest of the pipeline expects).
    static Result<PlanarFrame16> widen8(const AVFrame& f, bool interleavedChroma) {
        PlanarFrame16 out;
        fillGeometry(out, f);
        if (out.width == 0 || out.height == 0 || !f.data[0] || !f.data[1] || (!interleavedChroma && !f.data[2])) {
            return Error{ErrorCode::Decoder, "8-bit frame has no plane data"};
        }
        const std::size_t lumaElems = static_cast<std::size_t>(out.width) * out.height;
        const std::size_t chromaRow = interleavedChroma ? static_cast<std::size_t>(out.chromaW) * 2 : out.chromaW;
        const std::size_t chromaElems = chromaRow * out.chromaH;
        auto buffer = std::make_shared<std::vector<std::uint16_t>>();
        buffer->resize(lumaElems + (interleavedChroma ? chromaElems : 2 * chromaElems));
        std::uint16_t* y = buffer->data();
        std::uint16_t* c1 = y + lumaElems;
        std::uint16_t* c2 = interleavedChroma ? c1 + 1 : c1 + chromaElems;
        // Luma rows.
        for (std::uint32_t row = 0; row < out.height; ++row) {
            const std::uint8_t* src = f.data[0] + static_cast<std::ptrdiff_t>(row) * f.linesize[0];
            std::uint16_t* dst = y + static_cast<std::size_t>(row) * out.width;
            for (std::uint32_t x = 0; x < out.width; ++x) {
                dst[x] = static_cast<std::uint16_t>(static_cast<std::uint16_t>(src[x]) << 2);
            }
        }
        // Chroma rows: NV12 has one interleaved plane, yuv420p two.
        const int planes = interleavedChroma ? 1 : 2;
        for (int p = 0; p < planes; ++p) {
            std::uint16_t* base = (p == 0) ? c1 : c1 + chromaElems;
            for (std::uint32_t row = 0; row < out.chromaH; ++row) {
                const std::uint8_t* src = f.data[1 + p] + static_cast<std::ptrdiff_t>(row) * f.linesize[1 + p];
                std::uint16_t* dst = base + static_cast<std::size_t>(row) * chromaRow;
                for (std::size_t x = 0; x < chromaRow; ++x) {
                    dst[x] = static_cast<std::uint16_t>(static_cast<std::uint16_t>(src[x]) << 2);
                }
            }
        }
        out.plane = {y, c1, c2};
        out.strideElems = {out.width, chromaRow, chromaRow};
        // Widened by two bits above, so the samples are on the one scale the
        // kernels read (and the colour block is built for).
        out.bitDepth = kDecodedSampleBits;
        out.bitShift = 0;
        out.chromaInterleaved = interleavedChroma;
        out.owner = std::static_pointer_cast<void>(buffer);
        return out;
    }

    /// Wrap a decoded frame (transferring it from the GPU when necessary).
    Result<PlanarFrame16> wrapFrame(ff::FramePtr decoded, std::int64_t pts, std::uint32_t index) {
        if (!decoded) {
            return Error{ErrorCode::Internal, "null frame"};
        }
        lastDevice.reset();
        AVFrame* f = decoded.get();
        const AVPixelFormat format = static_cast<AVPixelFormat>(f->format);

        // ---- hardware surface --------------------------------------------------
        if (isHwFormat(format)) {
            // Software format the surface would map to (P010 / NV12).
            AVPixelFormat swFormat = AV_PIX_FMT_NONE;
            if (f->hw_frames_ctx && f->hw_frames_ctx->data) {
                swFormat = reinterpret_cast<const AVHWFramesContext*>(f->hw_frames_ctx->data)->sw_format;
            }
            // The kernels read 16-bit words, so only a P010 surface can stay
            // on the device.  An 8-bit (NV12) surface - the .LRF proxy on
            // NVDEC - is copied back and widened like any other 8-bit frame;
            // read in place, every word would pair two neighbouring bytes.
            const bool tenBit = (swFormat == AV_PIX_FMT_P010LE || swFormat == AV_PIX_FMT_P010BE);
            if (format == AV_PIX_FMT_CUDA && keepOnDevice && tenBit) {
                // Expose the CUDA device pointers; the AVFrame keeps the
                // surface alive for as long as the caller holds `owner`.
                std::shared_ptr<AVFrame> shared = ff::shareFrame(std::move(decoded));
                DeviceFrameRef ref;
                ref.yDevice = shared->data[0];
                ref.uvDevice = shared->data[1];
                ref.pitchBytes = static_cast<std::size_t>(std::max(0, shared->linesize[0]));
                ref.width = static_cast<std::uint32_t>(std::max(0, shared->width));
                ref.height = static_cast<std::uint32_t>(std::max(0, shared->height));
                ref.bitDepth = 10;
                ref.bitShift = 6;
                ref.deviceIndex = cudaDeviceIndex;
                ref.owner = std::static_pointer_cast<void>(shared);
                if (!ref.valid()) {
                    return Error{ErrorCode::Decoder, "CUDA frame has no device planes"};
                }
                lastDevice = ref;
                PlanarFrame16 out;
                fillGeometry(out, *shared);
                out.bitDepth = ref.bitDepth;
                out.bitShift = ref.bitShift;
                out.chromaInterleaved = true;
                out.ptsUs = ptsToMicroseconds(pts);
                out.frameIndex = index;
                out.owner = ref.owner;
                return out;
            }
            // Copy to host memory in whatever format the device offers.
            ff::FramePtr host(av_frame_alloc());
            if (!host) {
                return Error{ErrorCode::Decoder, "av_frame_alloc failed"};
            }
            const int ret = av_hwframe_transfer_data(host.get(), f, 0);
            if (ret < 0) {
                return Error{ErrorCode::Decoder, "av_hwframe_transfer_data: " + ff::errorString(ret)};
            }
            // Copy the metadata (pts, colour tags) the transfer does not.
            av_frame_copy_props(host.get(), f);
            decoded = std::move(host);
            f = decoded.get();
        }

        // ---- host formats --------------------------------------------------
        const AVPixelFormat hostFormat = static_cast<AVPixelFormat>(f->format);
        if (f->width <= 0 || f->height <= 0) {
            return Error{ErrorCode::Decoder, "decoded frame has no dimensions"};
        }
        PlanarFrame16 out;
        switch (hostFormat) {
        case AV_PIX_FMT_YUV420P10LE: {
            // Planar 10-bit: alias the three planes.
            if (!f->data[0] || !f->data[1] || !f->data[2]) {
                return Error{ErrorCode::Decoder, "yuv420p10 frame has no plane data"};
            }
            fillGeometry(out, *f);
            std::shared_ptr<AVFrame> shared = ff::shareFrame(std::move(decoded));
            for (std::size_t p = 0; p < 3; ++p) {
                out.plane[p] = reinterpret_cast<const std::uint16_t*>(shared->data[p]);
                out.strideElems[p] = static_cast<std::size_t>(std::max(0, shared->linesize[static_cast<int>(p)])) / 2;
            }
            out.bitDepth = 10;
            out.bitShift = 0;
            out.chromaInterleaved = false;
            out.owner = std::static_pointer_cast<void>(shared);
            break;
        }
        case AV_PIX_FMT_P010LE: {
            // Biplanar 10-bit in the top bits: alias with bitShift 6.
            if (!f->data[0] || !f->data[1]) {
                return Error{ErrorCode::Decoder, "P010 frame has no plane data"};
            }
            fillGeometry(out, *f);
            std::shared_ptr<AVFrame> shared = ff::shareFrame(std::move(decoded));
            const std::uint16_t* uv = reinterpret_cast<const std::uint16_t*>(shared->data[1]);
            const std::size_t uvStride = static_cast<std::size_t>(std::max(0, shared->linesize[1])) / 2;
            out.plane = {reinterpret_cast<const std::uint16_t*>(shared->data[0]), uv, uv + 1};
            out.strideElems = {static_cast<std::size_t>(std::max(0, shared->linesize[0])) / 2, uvStride, uvStride};
            out.bitDepth = 10;
            out.bitShift = 6;
            out.chromaInterleaved = true;
            out.owner = std::static_pointer_cast<void>(shared);
            break;
        }
        case AV_PIX_FMT_YUV420P:
        case AV_PIX_FMT_YUVJ420P: {
            OSV_TRY_ASSIGN(out, widen8(*f, false));
            break;
        }
        case AV_PIX_FMT_NV12: {
            OSV_TRY_ASSIGN(out, widen8(*f, true));
            break;
        }
        default:
            return Error{ErrorCode::Unsupported, std::string("pixel format ") + formatName(hostFormat) +
                                                     " is not supported (expected yuv420p10le, p010le, yuv420p or nv12)"};
        }
        out.ptsUs = ptsToMicroseconds(pts);
        out.frameIndex = index;
        if (!out.valid()) {
            return Error{ErrorCode::Decoder, "decoded frame failed validation"};
        }
        return out;
    }

    // -------------------------------------------------------------------------
    //  The frame-accurate decode
    // -------------------------------------------------------------------------
    Result<PlanarFrame16> decode(std::uint32_t index) {
        if (!codecCtx) {
            return Error{ErrorCode::InvalidArgument, "decoder not open"};
        }
        if (index >= frameCount) {
            return Error{ErrorCode::InvalidArgument, "frame " + std::to_string(index) + " out of range (" +
                                                         std::to_string(frameCount) + " frames)"};
        }
        // ---- a frame inside a run this decoder already met ----------------------
        // Decoding toward it again would only replay the same refusal - a GOP
        // of work per request, which is what made every request inside such a
        // run cost ~170 ms in the host before failing anyway - so it fails at
        // once, and the decoder's position is left exactly where it is.
        if (const std::optional<UndecodableRun> known = knownRun(index)) {
            return Error{ErrorCode::Timing, runMessage(index, *known)};
        }
        if (!canDecodeForwardTo(index)) {
            const Status seeked = seekTo(index);
            if (!seeked.ok()) {
                invalidatePosition();
                return Error(seeked.error());
            }
        }
        // Decode forward, discarding everything before the target.  Every
        // failure path invalidates the position so the next request seeks
        // afresh instead of trusting a decoder that is somewhere unknown.
        for (;;) {
            auto got = receiveNext();
            if (!got.ok()) {
                invalidatePosition();
                if (got.error().code == ErrorCode::NotFound) {
                    return Error{ErrorCode::Decoder, "stream ended before frame " + std::to_string(index) +
                                                         " (last decoded " + std::to_string(lastDecodedIndex) + ")"};
                }
                return Error(got.error());
            }
            ff::FramePtr frame = std::move(got).value();
            const std::int64_t pts = framePts(*frame);
            const std::int64_t fi = indexFromPts(pts);
            // The picture before this one (or -1 right after a seek): a skip
            // from it to `fi` is what an undecodable run looks like.
            const std::int64_t previousOutput = lastDecodedIndex;
            lastDecodedIndex = fi;
            // Damage is tracked over EVERY picture, catch-up ones included:
            // the picture asked for may be clean by its own flags and still
            // predicted from a damaged one earlier in the GOP.
            noteGopDamage(*frame, fi);
            if (fi < static_cast<std::int64_t>(index)) {
                continue;  // still catching up from the sync sample
            }
            if (fi > static_cast<std::int64_t>(index)) {
                // The stream skipped the wanted frame: a property of the file,
                // not of this decoder - Timing, so no caller drops a working
                // hardware decoder over it.
                invalidatePosition();
                // ---- pictures whose reference the file lost ---------------------------
                // When the decoder went from a picture straight to the next
                // random access picture, everything in between predicts from
                // a picture the file does not contain: libavcodec refuses each
                // of them on every path, software included.  The run is kept,
                // so the next request inside it fails at once.
                const bool resumedAtKey = (frame->flags & AV_FRAME_FLAG_KEY) != 0;
                if (const std::optional<UndecodableRun> run = classifySkip(previousOutput, index, fi, resumedAtKey)) {
                    noteRun(*run);
                    return Error{ErrorCode::Timing, runMessage(index, *run)};
                }
                return Error{ErrorCode::Timing, "presentation time mismatch: wanted frame " + std::to_string(index) +
                                                     " but decoder produced frame " + std::to_string(fi) + " (pts " +
                                                     std::to_string(pts) + ")"};
            }
            // ---- what libavcodec said about this picture ---------------------------
            // Read BEFORE wrapFrame, which hands the AVFrame on (and replaces
            // a hardware surface with its host copy, losing the surface).
            const DecodedFrameInfo info = describeFrame(*frame, index);
            lastInfo = info;
            const bool flagged = info.corrupt || info.decodeErrorFlags != 0;
            if ((flagged || info.gopDamagedAt >= 0) && info.hw != HwAccel::None) {
                // A hardware picture libavcodec itself flagged as damaged -
                // or one predicted from such a picture earlier in its GOP -
                // is refused: a Decoder error is what the importer's
                // readPair() answers with a software decode of the same
                // frame, and a damaged picture must never be the one
                // delivered.  The position is forgotten so the next request
                // starts afresh from its sync sample instead of predicting
                // from it.
                invalidatePosition();
                const std::string which = flagged ? std::string()
                                                  : " (predicted from frame " + std::to_string(info.gopDamagedAt) +
                                                        ", which was)";
                return Error{ErrorCode::Decoder, "the " + std::string(hwAccelName(info.hw)) +
                                                     " decoder flagged frame " + std::to_string(index) + " of '" +
                                                     clipForLog() + "' as damaged" + which + " (" + flagsText(info) +
                                                     ")"};
            }
            if (flagged) {
                // Software has no better decoder to fall back to: the picture
                // (with libavcodec's concealment) is still the best there is,
                // so it is served, and the log says it is damaged.
                noteFlaggedSoftwarePicture(info);
            }

            auto wrapped = wrapFrame(std::move(frame), pts, index);
            if (!wrapped.ok()) {
                invalidatePosition();
                return Error(wrapped.error());
            }
            lastPts = pts;
            nextIndex = index + 1;
            positionValid = true;

            // ---- the fingerprint line (Debug) --------------------------------------
            // One line per picture handed out, so a host session's log can be
            // diffed frame by frame with an offline software decode
            // (frameFingerprint brings both layouts to one).  A picture left
            // on the device (CUDA keepOnDevice) cannot be read from here.
            if (log::enabled(log::Level::Debug)) {
                const PlanarFrame16& out = wrapped.value();
                const std::string crc = lastDevice.has_value() ? std::string("device")
                                                               : std::format("{:016x}", frameFingerprint(out));
                // Its own damage flags, or the damaged picture it inherits from.
                std::string damage;
                if (flagged) {
                    damage = " (" + flagsText(info) + ")";
                } else if (info.gopDamagedAt >= 0) {
                    damage = std::format(" (predicted from frame {}, which was damaged)", info.gopDamagedAt);
                }
                log::debug("decode: track {} frame {} crc {} hw {} key {}{} '{}'", trackId, index, crc,
                           hwAccelName(info.hw), info.keyFrame ? 1 : 0, damage, clipForLog());
            }
            return std::move(wrapped).value();
        }
    }

    /// @brief Read libavcodec's own verdict on a decoded picture.
    /// @param f      The picture, straight from avcodec_receive_frame.
    /// @param index  The frame index it was decoded for.
    /// @return The flags, the key-frame bit, the path and (D3D11VA) surface.
    [[nodiscard]] DecodedFrameInfo describeFrame(const AVFrame& f, std::uint32_t index) const noexcept {
        DecodedFrameInfo info;
        info.index = index;
        // A software picture after a get_format fallback reports None, even
        // though the decoder opened on hardware: the surface format decides.
        const auto format = static_cast<AVPixelFormat>(f.format);
        info.hw = isHwFormat(format) ? activeHw : HwAccel::None;
        info.keyFrame = (f.flags & AV_FRAME_FLAG_KEY) != 0;
        info.corrupt = (f.flags & AV_FRAME_FLAG_CORRUPT) != 0;
        info.decodeErrorFlags = f.decode_error_flags;
        // D3D11VA frames: data[0] is the texture array, data[1] the slice.
        if (format == AV_PIX_FMT_D3D11) {
            info.surface = static_cast<std::int64_t>(reinterpret_cast<std::intptr_t>(f.data[1]));
        }
        info.gopDamagedAt = gopDamagedAt;  // noteGopDamage() already saw this picture
        return info;
    }

    /// @brief Keep gopDamagedAt up to date with one received picture.
    ///
    /// A key frame starts a clean slate (nothing before it is referenced);
    /// the first flagged picture after it is remembered until the next one.
    /// @param f   The picture, straight from avcodec_receive_frame.
    /// @param fi  Its frame index.
    void noteGopDamage(const AVFrame& f, std::int64_t fi) noexcept {
        if ((f.flags & AV_FRAME_FLAG_KEY) != 0) {
            gopDamagedAt = -1;
        }
        const bool flagged = (f.flags & AV_FRAME_FLAG_CORRUPT) != 0 || f.decode_error_flags != 0;
        if (flagged && gopDamagedAt < 0) {
            gopDamagedAt = fi;
        }
    }

    /// "decode_error_flags 0x4, corrupt no" - the two damage signals of a picture.
    [[nodiscard]] static std::string flagsText(const DecodedFrameInfo& info) {
        return std::format("decode_error_flags 0x{:x}, corrupt {}", static_cast<unsigned>(info.decodeErrorFlags),
                           info.corrupt ? "yes" : "no");
    }

    /// Warn about a damaged software picture (the first few per decoder; the
    /// rest at Debug, see kFlaggedSoftwareWarnings).
    void noteFlaggedSoftwarePicture(const DecodedFrameInfo& info) noexcept {
        try {
            if (flaggedSoftwareWarnings < kFlaggedSoftwareWarnings) {
                ++flaggedSoftwareWarnings;
                log::warn("video: frame {} of track {} of '{}' decoded with damage ({}); serving libavcodec's "
                          "concealed picture{}",
                          info.index, trackId, clipForLog(), flagsText(info),
                          flaggedSoftwareWarnings == kFlaggedSoftwareWarnings
                              ? " (further damaged frames of this track are logged at debug level)"
                              : "");
            } else {
                log::debug("video: frame {} of track {} of '{}' decoded with damage ({})", info.index, trackId,
                           clipForLog(), flagsText(info));
            }
        } catch (...) {
            // A log line is never worth a frame.
        }
    }

    /// Forget where the decoder is.  With positionValid cleared,
    /// canDecodeForwardTo() can never answer "yes" until a decode succeeded
    /// again (which always starts with a seek); nextIndex is left alone so
    /// next() retries the same frame instead of reporting end of stream.
    void invalidatePosition() noexcept {
        positionValid = false;
        lastDecodedIndex = -1;
    }

    // -------------------------------------------------------------------------
    //  Undecodable runs (UndecodableRun)
    // -------------------------------------------------------------------------

    /// @brief The known run containing `index`, if any (thread-safe).
    /// @param index  A frame (sample) index.
    /// @return The run, or std::nullopt.
    [[nodiscard]] std::optional<UndecodableRun> knownRun(std::uint32_t index) const {
        std::lock_guard<std::mutex> lock(runsMutex);
        for (const UndecodableRun& run : runs) {
            if (run.contains(index)) {
                return run;
            }
        }
        return std::nullopt;
    }

    /// @brief Whether a decode that went from `previousOutput` straight to
    ///        `fi` crossed an undecodable run, and which one.
    ///
    /// Only a skip that every decoder reproduces counts, so a run is never
    /// declared on a guess:
    ///   * frame indices are exact sample indices (the sample table indexes
    ///     the track - tableTiming());
    ///   * the decoder resumed at a key picture, and the container agrees that
    ///     the picture at `fi` starts a decode - libavcodec drops pictures
    ///     with a missing reference until exactly such a picture;
    ///   * the first picture skipped is NOT one that starts a decode - it
    ///     predicts from an earlier picture, which the file does not hold.
    ///
    /// @param previousOutput  The picture before `fi` in this decode (-1 right after a seek).
    /// @param index           The frame asked for (inside the skip).
    /// @param fi              The picture the decoder produced instead.
    /// @param resumedAtKey    AV_FRAME_FLAG_KEY of that picture.
    /// @return The run [first skipped, fi), or std::nullopt for any other skip.
    [[nodiscard]] std::optional<UndecodableRun> classifySkip(std::int64_t previousOutput, std::uint32_t index,
                                                             std::int64_t fi, bool resumedAtKey) const noexcept {
        if (!tableTiming() || !resumedAtKey || fi <= 0 || fi >= static_cast<std::int64_t>(frameCount)) {
            return std::nullopt;
        }
        // The first sample the decoder did not produce: right after the last
        // picture it did, or the decode start when the skip came first.
        const std::int64_t first =
            previousOutput >= 0 ? previousOutput + 1 : static_cast<std::int64_t>(decodeStartSample);
        if (first < 0 || first > static_cast<std::int64_t>(index) || first >= fi) {
            return std::nullopt;
        }
        // The pictures themselves must say "predicts" at the start of the run
        // and "random access" where decoding resumed.
        const std::optional<bool> firstStarts = container->startsDecode(static_cast<std::uint32_t>(first));
        const std::optional<bool> resumeStarts = container->startsDecode(static_cast<std::uint32_t>(fi));
        if (!firstStarts.has_value() || *firstStarts || !resumeStarts.value_or(false)) {
            return std::nullopt;
        }
        return UndecodableRun{static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(fi)};
    }

    /// @brief Remember a run (once) and say so in the log (once per run).
    /// @param run  The run classifySkip() found.
    void noteRun(const UndecodableRun& run) noexcept {
        try {
            {
                std::lock_guard<std::mutex> lock(runsMutex);
                for (const UndecodableRun& known : runs) {
                    if (known.first == run.first && known.end == run.end) {
                        return;  // met again by a request that started before it
                    }
                }
                runs.push_back(run);
            }
            log::warn("video: '{}' track {}: samples {}-{} cannot be decoded - they predict from a picture the file "
                      "does not contain (a recording that dropped frames can lose one lens's key picture); no "
                      "decoder can produce them, decoding resumes at sample {}",
                      clipForLog(), trackId, run.first, run.end - 1u, run.end);
        } catch (...) {
            // Out of memory while remembering it: the next request inside
            // the run simply finds it again.
        }
    }

    /// The Timing error text for a request inside `run`.
    [[nodiscard]] std::string runMessage(std::uint32_t index, const UndecodableRun& run) const {
        return "frame " + std::to_string(index) + " of track " + std::to_string(trackId) +
               " cannot be decoded: samples " + std::to_string(run.first) + "-" + std::to_string(run.end - 1u) +
               " predict from a picture the file does not contain, so no decoder can produce them (the next "
               "decodable picture is sample " +
               std::to_string(run.end) + ")";
    }

    // -------------------------------------------------------------------------
    //  Open helpers
    // -------------------------------------------------------------------------

    /// @brief Fill the CodecLogTag the codec context's `opaque` will point at.
    ///
    /// The clip's file name, scrubbed to 7-bit ASCII (log::safe) and cut to
    /// the tag's fixed size so any module can read it without an allocation.
    void fillLogTag() noexcept {
        logTag = CodecLogTag{};
        logTag.owner = this;
        try {
            const std::string name = log::safe(path.filename().string());
            const std::size_t n = std::min(name.size(), sizeof(logTag.clip) - 1);
            std::memcpy(logTag.clip, name.data(), n);
            logTag.clip[n] = '\0';
        } catch (...) {
            // A name that cannot be built (allocation failure) leaves the
            // tag nameless; the lines then carry the codec only.
            logTag.clip[0] = '\0';
        }
        // The magic last: a reader that sees it sees a complete record.
        logTag.magic = kCodecLogTagMagic;
    }

    /// Create the codec context for `codecId` with `extradata` (may be
    /// empty) and the requested threading / hardware configuration.
    Status openCodec(AVCodecID codecId, const AVCodecParameters* params, const std::vector<std::uint8_t>& extradata,
                     int threads) {
        // The whole function counts as codec open, minus the time spent
        // creating the hardware device (booked separately below).
        const auto codecStart = std::chrono::steady_clock::now();
        double deviceMs = 0.0;
        codec = avcodec_find_decoder(codecId);
        if (!codec) {
            return failStatus(ErrorCode::Unsupported, std::string("no decoder for codec ") +
                                                          (avcodec_get_name(codecId) ? avcodec_get_name(codecId) : "?"));
        }
        codecCtx.reset(avcodec_alloc_context3(codec));
        if (!codecCtx) {
            return failStatus(ErrorCode::Decoder, "avcodec_alloc_context3 failed");
        }
        if (params) {
            const int ret = avcodec_parameters_to_context(codecCtx.get(), params);
            if (ret < 0) {
                return failStatus(ErrorCode::Decoder, "avcodec_parameters_to_context: " + ff::errorString(ret));
            }
        }
        if (!extradata.empty()) {
            // Replace whatever the parameters carried with our Annex-B header.
            av_freep(&codecCtx->extradata);
            codecCtx->extradata = static_cast<std::uint8_t*>(av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (!codecCtx->extradata) {
                return failStatus(ErrorCode::Decoder, "cannot allocate extradata");
            }
            std::memcpy(codecCtx->extradata, extradata.data(), extradata.size());
            codecCtx->extradata_size = static_cast<int>(extradata.size());
        }
        codecCtx->thread_count = std::max(0, threads);
        codecCtx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        codecCtx->pkt_timebase = AVRational{timeBase.num, timeBase.den};
        // opaque names the clip for FFmpeg's log lines (any module's
        // callback reads it, see CodecLogTag) and leads get_format back to
        // this Impl.  Filled in BEFORE avcodec_open2, which may already log.
        fillLogTag();
        codecCtx->opaque = &logTag;
        codecCtx->get_format = &Impl::getFormat;

        // Hardware: honour the request, or walk the Auto preference list.
        std::vector<HwAccel> attempts;
        if (requestedHw == HwAccel::Auto) {
#if defined(__APPLE__)
            // macOS has neither NVDEC nor Direct3D; VideoToolbox is the
            // hardware HEVC decoder on every Apple Silicon and T2 Mac.
            attempts = {HwAccel::VideoToolbox};
#else
            attempts = {HwAccel::Cuda, HwAccel::D3D11VA};
#endif
        } else if (requestedHw != HwAccel::None) {
            attempts = {requestedHw};
        }
        activeHw = HwAccel::None;
        for (const HwAccel attempt : attempts) {
            const auto deviceStart = std::chrono::steady_clock::now();
            Status st = setupHardware(attempt);
            deviceMs += msSince(deviceStart);
            if (st.ok()) {
                activeHw = attempt;
                codecCtx->hw_device_ctx = av_buffer_ref(hwDevice.get());
                if (!codecCtx->hw_device_ctx) {
                    return failStatus(ErrorCode::Decoder, "cannot reference hardware device");
                }
                log::debug("video: using {} hardware decoding for track {}", hwAccelName(attempt), trackId);
                break;
            }
            if (requestedHw != HwAccel::Auto) {
                return st;  // an explicit request that cannot be met is an error
            }
            log::debug("video: {} unavailable ({}), trying next", hwAccelName(attempt), st.error().message);
            hwDevice.reset();
            sharedDevice.reset();
            timings.hwDeviceReused = false;
            hwPixFmt = AV_PIX_FMT_NONE;
        }
        if (keepOnDevice && activeHw != HwAccel::Cuda) {
            log::warn("video: keepOnDevice requested but the active path is {}; frames will be host copies",
                      hwAccelName(activeHw));
            keepOnDevice = false;
        }
        const int ret = avcodec_open2(codecCtx.get(), codec, nullptr);
        if (ret < 0) {
            return failStatus(ErrorCode::Decoder, std::string("avcodec_open2(") + codec->name + "): " + ff::errorString(ret));
        }
        packet.reset(av_packet_alloc());
        if (!packet) {
            return failStatus(ErrorCode::Decoder, "av_packet_alloc failed");
        }
        // Book the phases: device creation on its own, the rest as codec open.
        timings.hwDeviceMs = deviceMs;
        timings.codecOpenMs = std::max(0.0, msSince(codecStart) - deviceMs);
        return okStatus();
    }

    /// avformat mode: demux through the AVIO callbacks and pick the stream.
    Status openWithAvformat(std::uint32_t wantedTrack) {
        constexpr int kAvioBufferSize = 1 << 16;
        std::uint8_t* buffer = static_cast<std::uint8_t*>(av_malloc(kAvioBufferSize));
        if (!buffer) {
            return failStatus(ErrorCode::Decoder, "cannot allocate AVIO buffer");
        }
        avio = avio_alloc_context(buffer, kAvioBufferSize, 0, this, &Impl::avioRead, nullptr, &Impl::avioSeek);
        if (!avio) {
            av_free(buffer);
            return failStatus(ErrorCode::Decoder, "avio_alloc_context failed");
        }
        avioPos = 0;

        AVFormatContext* raw = avformat_alloc_context();
        if (!raw) {
            return failStatus(ErrorCode::Decoder, "avformat_alloc_context failed");
        }
        raw->pb = avio;
        raw->flags |= AVFMT_FLAG_CUSTOM_IO;
        // avformat_open_input frees `raw` on failure, so it is only adopted
        // by the unique_ptr once it succeeded.
        const std::string name = path.filename().string();
        const auto demuxStart = std::chrono::steady_clock::now();
        int ret = avformat_open_input(&raw, name.c_str(), nullptr, nullptr);
        timings.demuxOpenMs = msSince(demuxStart);
        if (ret < 0) {
            return failStatus(ErrorCode::Malformed, "avformat_open_input: " + ff::errorString(ret));
        }
        fmt.reset(raw);
        // The probe: libavformat reads packets of every stream (all seven on
        // an OSV) until it can describe each one.  It is what prints "not
        // enough frames to estimate rate" for the metadata streams, but it
        // measured only ~3 ms on the sample clip - the hardware device and
        // the first-frame decode were the expensive parts of an open.
        const auto infoStart = std::chrono::steady_clock::now();
        ret = avformat_find_stream_info(fmt.get(), nullptr);
        timings.streamInfoMs = msSince(infoStart);
        if (ret < 0) {
            return failStatus(ErrorCode::Malformed, "avformat_find_stream_info: " + ff::errorString(ret));
        }

        // Select by container track id first, then by ordinal among the
        // video streams; cover art (attached pictures) never counts.
        int byId = -1;
        int byOrdinal = -1;
        unsigned videoOrdinal = 0;
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            AVStream* st = fmt->streams[i];
            if (!st || !st->codecpar || st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) {
                continue;
            }
            if (st->disposition & AV_DISPOSITION_ATTACHED_PIC) {
                continue;
            }
            ++videoOrdinal;
            if (st->id == static_cast<int>(wantedTrack) && byId < 0) {
                byId = static_cast<int>(i);
            }
            if (videoOrdinal == wantedTrack && byOrdinal < 0) {
                byOrdinal = static_cast<int>(i);
            }
        }
        streamIndex = byId >= 0 ? byId : byOrdinal;
        if (streamIndex < 0) {
            return failStatus(ErrorCode::NotFound, "no video stream with track id " + std::to_string(wantedTrack) +
                                                       " (" + std::to_string(videoOrdinal) + " video streams)");
        }
        if (byId < 0) {
            log::debug("video: no stream carries track id {}, using video stream #{}", wantedTrack, wantedTrack);
        }
        stream = fmt->streams[streamIndex];
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            if (static_cast<int>(i) != streamIndex && fmt->streams[i]) {
                fmt->streams[i]->discard = AVDISCARD_ALL;
            }
        }
        timeBase = TimeBase{stream->time_base.num, stream->time_base.den};
        if (timeBase.num <= 0 || timeBase.den <= 0) {
            return failStatus(ErrorCode::Malformed, "stream has an invalid time base");
        }
        startPts = (stream->start_time != AV_NOPTS_VALUE) ? stream->start_time : 0;

        // Frame rate: our sample table when it parsed, else libavformat's.
        if (container && container->fps() > 0.0) {
            fps = container->fps();
        } else if (stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0) {
            fps = av_q2d(stream->avg_frame_rate);
        } else if (stream->r_frame_rate.num > 0 && stream->r_frame_rate.den > 0) {
            fps = av_q2d(stream->r_frame_rate);
        }
        if (fps <= 0.0) {
            return failStatus(ErrorCode::Malformed, "cannot determine the frame rate");
        }
        // Frame count: sample table, then nb_frames, then duration * fps.
        if (container && container->sampleCount() > 0) {
            frameCount = container->sampleCount();
        } else if (stream->nb_frames > 0) {
            frameCount = static_cast<std::uint32_t>(stream->nb_frames);
        } else if (stream->duration > 0) {
            frameCount = static_cast<std::uint32_t>(std::llround(static_cast<double>(stream->duration) / ticksPerSecond() * fps));
        }
        if (frameCount == 0) {
            return failStatus(ErrorCode::Malformed, "cannot determine the frame count");
        }
        width = static_cast<std::uint32_t>(std::max(0, stream->codecpar->width));
        height = static_cast<std::uint32_t>(std::max(0, stream->codecpar->height));
        sourceBitDepth = formatBitDepth(static_cast<AVPixelFormat>(stream->codecpar->format));
        return openCodec(stream->codecpar->codec_id, stream->codecpar, {}, /*threads*/ threadsRequested);
    }

    /// samples mode: everything comes from the OpenOSV container parser.
    Status openWithSamples() {
        if (!container) {
            return failStatus(ErrorCode::Internal, "container source missing");
        }
        // The codec comes from the sample entry's configuration record: hvcC
        // for the native streams, avcC for the LRF proxy.  Without either we
        // have no parameter sets to prime the decoder with.
        AVCodecID codecId = AV_CODEC_ID_NONE;
        switch (container->codec()) {
        case detail::TrackCodec::Hevc: codecId = AV_CODEC_ID_HEVC; break;
        case detail::TrackCodec::Avc: codecId = AV_CODEC_ID_H264; break;
        case detail::TrackCodec::Unknown:
        default:
            return failStatus(ErrorCode::Unsupported, "useContainerSamples needs an hvcC or avcC track; track " +
                                                          std::to_string(trackId) + " has neither");
        }
        const std::vector<std::uint8_t> header = container->annexBHeader();
        if (header.empty() || container->nalLengthSize() == 0) {
            return failStatus(ErrorCode::Malformed, "track " + std::to_string(trackId) +
                                                        " carries no parameter sets in its sample entry");
        }
        if (container->timescale() == 0 || container->fps() <= 0.0) {
            return failStatus(ErrorCode::Malformed, "track " + std::to_string(trackId) + " has no usable timing");
        }
        if (container->timescale() > static_cast<std::uint32_t>(INT32_MAX)) {
            return failStatus(ErrorCode::Malformed, "track " + std::to_string(trackId) + " timescale is out of range");
        }
        timeBase = TimeBase{1, static_cast<std::int32_t>(container->timescale())};
        fps = container->fps();
        frameCount = container->sampleCount();
        // Coded size / depth from the sample entry; probeFirstFrame() replaces
        // them with the cropped values the decoder actually produces.
        width = container->codedWidth();
        height = container->codedHeight();
        sourceBitDepth = container->bitDepth();
        // Presentation times start at the first sample's pts.
        OSV_TRY_ASSIGN(const detail::SampleView first, container->sample(0));
        startPts = first.dts + first.ctsOffset;
        sampleCursor = 0;
        return openCodec(codecId, nullptr, header, threadsRequested);
    }

    /// DecoderOptions::deferFirstFrame: take the geometry and bit depth from
    /// the codec context instead of decoding frame 0.  libavcodec's HEVC
    /// decoder parses the parameter sets in the extradata during
    /// avcodec_open2 and exports the CROPPED size and the software pixel
    /// format from the first SPS - exactly what the probe would have read
    /// off the decoded picture.  Returns false (and changes nothing) when
    /// any of it is missing, so the caller falls back to the real probe.
    [[nodiscard]] bool adoptCodecParameters() noexcept {
        if (!codecCtx) {
            return false;
        }
        const int w = codecCtx->width;
        const int h = codecCtx->height;
        // The software format is what the frames carry before any hardware
        // mapping; with a hardware decoder it is still the stream's own
        // format at this point (get_format has not run yet).
        const AVPixelFormat sw = (codecCtx->sw_pix_fmt != AV_PIX_FMT_NONE) ? codecCtx->sw_pix_fmt : codecCtx->pix_fmt;
        if (w <= 0 || h <= 0 || sw == AV_PIX_FMT_NONE || isHwFormat(sw)) {
            return false;
        }
        const std::uint8_t depth = formatBitDepth(sw);
        if (depth == 0) {
            return false;
        }
        width = static_cast<std::uint32_t>(w);
        height = static_cast<std::uint32_t>(h);
        sourceBitDepth = depth;
        // Nothing was decoded: the first request seeks to its sync sample
        // exactly as it would after a probe.
        nextIndex = 0;
        positionValid = false;
        lastDecodedIndex = -1;
        return true;
    }

    /// Decode frame 0 once so dimensions / bit depth / the real hardware
    /// path are known before open() returns (and a broken stream fails
    /// early instead of on the first render).
    Status probeFirstFrame() {
        auto probe = decode(0);
        if (!probe.ok()) {
            return Error(probe.error());
        }
        const PlanarFrame16& f = probe.value();
        if (f.width == 0 || f.height == 0) {
            return failStatus(ErrorCode::Decoder, "first frame has no dimensions");
        }
        width = f.width;
        height = f.height;
        // Source depth: what the codec produces before we widen it.
        if (codecCtx) {
            const AVPixelFormat sw = (codecCtx->sw_pix_fmt != AV_PIX_FMT_NONE) ? codecCtx->sw_pix_fmt : codecCtx->pix_fmt;
            const std::uint8_t depth = formatBitDepth(sw);
            if (depth > 0) {
                sourceBitDepth = depth;
            }
        }
        if (sourceBitDepth == 0) {
            sourceBitDepth = f.bitDepth;
        }
        // Do not keep a device frame from the probe alive.
        lastDevice.reset();
        // The probe consumed frame 0; make next() start from the beginning
        // again (the position stays valid so no seek is needed if the caller
        // asks for frame 1 first).
        nextIndex = 0;
        positionValid = false;
        return okStatus();
    }

    int threadsRequested = 0;
};

// =============================================================================
//  HevcStreamDecoder
// =============================================================================
HevcStreamDecoder::HevcStreamDecoder() = default;
HevcStreamDecoder::~HevcStreamDecoder() = default;
HevcStreamDecoder::HevcStreamDecoder(HevcStreamDecoder&& other) noexcept = default;
HevcStreamDecoder& HevcStreamDecoder::operator=(HevcStreamDecoder&& other) noexcept = default;

Result<HevcStreamDecoder> HevcStreamDecoder::open(const std::filesystem::path& path, std::uint32_t trackId,
                                                  const DecoderOptions& options) {
    ensureFfmpegLogging();
    if (path.empty()) {
        return Error{ErrorCode::InvalidArgument, "empty path"};
    }
    if (trackId == 0) {
        return Error{ErrorCode::InvalidArgument, "track ids are 1-based"};
    }
    HevcStreamDecoder decoder;
    decoder.m_impl = std::make_unique<Impl>();
    Impl& impl = *decoder.m_impl;
    impl.path = path;
    impl.trackId = trackId;
    impl.requestedHw = options.hw;
    impl.keepOnDevice = options.keepOnDevice;
    impl.cudaDeviceIndex = options.cudaDeviceIndex;
    impl.cudaContext = options.cudaContext;
    impl.cudaStream = options.cudaStream;
    impl.threadsRequested = options.threads;
    impl.samplesMode = options.useContainerSamples;
    impl.shareHwDevice = options.shareHwDevice;
    impl.hwDeviceSlot = std::max(0, options.hwDeviceSlot);
    impl.deferFirstFrame = options.deferFirstFrame;
    const auto openStart = std::chrono::steady_clock::now();

    // The mapping is what libavformat reads from; a missing file fails here
    // with Io before FFmpeg is involved at all.  Container-sample mode reads
    // every byte through the container parser's own mapping, so a second one
    // would only cost a handle - but the missing-file check must still give
    // Io, which the parser alone would not guarantee.
    const auto mapStart = std::chrono::steady_clock::now();
    if (impl.samplesMode) {
        std::error_code ec;
        if (!std::filesystem::exists(path, ec) || ec) {
            return Error{ErrorCode::Io, "file not found: " + path.string()};
        }
    } else {
        OSV_TRY_ASSIGN(impl.mapping, MappedFile::open(path));
    }
    impl.timings.mapMs = msSince(mapStart);

    // Our container parser: mandatory in samples mode, best effort otherwise
    // (it provides the sync-sample table and the exact stts frame rate).
    const auto containerStart = std::chrono::steady_clock::now();
    auto source = detail::ContainerSource::open(path, trackId);
    impl.timings.containerMs = msSince(containerStart);
    if (source.ok()) {
        impl.container = std::move(source).value();
        impl.timings.containerReused = impl.container && impl.container->reusedParse();
    } else if (options.useContainerSamples) {
        return Error(source.error());
    } else {
        log::debug("video: container parser declined {} ({}); relying on libavformat only",
                   log::safe(path.filename().string()), source.error().message);
    }

    if (impl.samplesMode) {
        OSV_TRY(impl.openWithSamples());
    } else {
        OSV_TRY(impl.openWithAvformat(trackId));
    }
    // Frame 0 is decoded here only when the parameter sets did not already
    // tell us what it will look like (or the caller wants the early check).
    const auto probeStart = std::chrono::steady_clock::now();
    if (impl.deferFirstFrame && impl.adoptCodecParameters()) {
        impl.timings.firstFrameDeferred = true;
    } else {
        OSV_TRY(impl.probeFirstFrame());
    }
    impl.timings.firstFrameMs = msSince(probeStart);
    impl.timings.totalMs = msSince(openStart);
    const DecoderOpenTimings& t = impl.timings;
    log::debug("video: opened track {} of {}: {}x{} {} fps, {} frames, {}-bit source, codec {}, hw {}", trackId,
               log::safe(path.filename().string()), impl.width, impl.height, impl.fps, impl.frameCount,
               impl.sourceBitDepth, impl.codec ? impl.codec->name : "?", hwAccelName(impl.activeHw));
    log::debug("video: track {} open took {:.1f} ms (map {:.1f}, container {:.1f}{}, demux {:.1f}, probe {:.1f}, "
               "device {:.1f}{}, codec {:.1f}, first frame {})",
               trackId, t.totalMs, t.mapMs, t.containerMs, t.containerReused ? " reused" : "", t.demuxOpenMs,
               t.streamInfoMs, t.hwDeviceMs, t.hwDeviceReused ? " shared" : "", t.codecOpenMs,
               t.firstFrameDeferred ? std::string("deferred") : std::to_string(t.firstFrameMs));
    return decoder;
}

bool HevcStreamDecoder::isOpen() const noexcept { return m_impl != nullptr && m_impl->codecCtx != nullptr; }

std::uint32_t HevcStreamDecoder::frameCount() const noexcept { return m_impl ? m_impl->frameCount : 0; }

double HevcStreamDecoder::fps() const noexcept { return m_impl ? m_impl->fps : 0.0; }

std::uint32_t HevcStreamDecoder::width() const noexcept { return m_impl ? m_impl->width : 0; }

std::uint32_t HevcStreamDecoder::height() const noexcept { return m_impl ? m_impl->height : 0; }

std::uint8_t HevcStreamDecoder::sourceBitDepth() const noexcept { return m_impl ? m_impl->sourceBitDepth : 0; }

HwAccel HevcStreamDecoder::activeHw() const noexcept { return m_impl ? m_impl->activeHw : HwAccel::None; }

std::string HevcStreamDecoder::codecName() const {
    if (!m_impl || !m_impl->codec || !m_impl->codec->name) {
        return {};
    }
    return m_impl->codec->name;
}

std::uint32_t HevcStreamDecoder::trackId() const noexcept { return m_impl ? m_impl->trackId : 0; }

bool HevcStreamDecoder::usesContainerSamples() const noexcept { return m_impl != nullptr && m_impl->samplesMode; }

TimeBase HevcStreamDecoder::timeBase() const noexcept { return m_impl ? m_impl->timeBase : TimeBase{}; }

DecoderOpenTimings HevcStreamDecoder::openTimings() const noexcept {
    return m_impl ? m_impl->timings : DecoderOpenTimings{};
}

std::uint32_t HevcStreamDecoder::nextIndex() const noexcept { return m_impl ? m_impl->nextIndex : 0; }

Result<PlanarFrame16> HevcStreamDecoder::decodeFrame(std::uint32_t index) {
    if (!isOpen()) {
        return Error{ErrorCode::InvalidArgument, "decoder not open"};
    }
    return m_impl->decode(index);
}

Result<PlanarFrame16> HevcStreamDecoder::next() {
    if (!isOpen()) {
        return Error{ErrorCode::InvalidArgument, "decoder not open"};
    }
    if (m_impl->nextIndex >= m_impl->frameCount) {
        return Error{ErrorCode::NotFound, "end of stream"};
    }
    return m_impl->decode(m_impl->nextIndex);
}

Status HevcStreamDecoder::seek(std::uint32_t index) {
    if (!isOpen()) {
        return failStatus(ErrorCode::InvalidArgument, "decoder not open");
    }
    if (index >= m_impl->frameCount) {
        return failStatus(ErrorCode::InvalidArgument, "frame " + std::to_string(index) + " out of range (" +
                                                          std::to_string(m_impl->frameCount) + " frames)");
    }
    // Lazy: decode() decides whether a forward skip suffices or a real seek
    // to the previous sync sample is needed.  A step BACK can never be served
    // by decoding forward from where the decoder is, but once nextIndex names
    // the target, decode() would believe it is there and read on to the end
    // of the stream - so a backward seek forgets the position.
    if (index < m_impl->nextIndex) {
        m_impl->invalidatePosition();
    }
    m_impl->nextIndex = index;
    return okStatus();
}

std::optional<std::int64_t> HevcStreamDecoder::lastPts() const noexcept {
    return m_impl ? m_impl->lastPts : std::nullopt;
}

std::optional<DeviceFrameRef> HevcStreamDecoder::lastDeviceFrame() const {
    return m_impl ? m_impl->lastDevice : std::nullopt;
}

std::optional<DecodedFrameInfo> HevcStreamDecoder::lastFrameInfo() const noexcept {
    return m_impl ? m_impl->lastInfo : std::nullopt;
}

std::optional<UndecodableRun> HevcStreamDecoder::undecodableRun(std::uint32_t index) const noexcept {
    if (!m_impl) {
        return std::nullopt;
    }
    try {
        return m_impl->knownRun(index);
    } catch (...) {
        // std::mutex::lock only throws on a broken mutex: nothing is known.
        return std::nullopt;
    }
}

// -----------------------------------------------------------------------------
//  Content fingerprint (declared in Decoder.h)
// -----------------------------------------------------------------------------
std::uint64_t frameFingerprint(const PlanarFrame16& frame) noexcept {
    // Every 4th row: a quarter of the bytes, and still every 16-row block.
    constexpr std::uint32_t kRowStep = 4;
    if (!frame.valid() || frame.bitShift > 15) {
        return 0;
    }
    try {
        // One row of normalised samples at a time: the same values whatever
        // the layout (planar / interleaved chroma, 10-bit low / P010 high).
        // A row whose samples are already contiguous and unshifted is hashed
        // in place - the same bytes, without the copy, which is about half
        // the cost on a software or widened 8-bit picture.
        std::vector<std::uint16_t> row(std::max(frame.width, frame.chromaW));
        std::uint64_t crc = 0;
        const auto hashRow = [&](const std::uint16_t* src, std::uint32_t count, std::size_t step) {
            const std::size_t bytes = static_cast<std::size_t>(count) * sizeof(std::uint16_t);
            if (step == 1u && frame.bitShift == 0u) {
                crc = crc64(src, bytes, crc);
                return;
            }
            for (std::uint32_t x = 0; x < count; ++x) {
                row[x] = static_cast<std::uint16_t>(src[static_cast<std::size_t>(x) * step] >> frame.bitShift);
            }
            crc = crc64(row.data(), bytes, crc);
        };

        // ---- luma ---------------------------------------------------------------
        for (std::uint32_t y = 0; y < frame.height; y += kRowStep) {
            hashRow(frame.plane[0] + static_cast<std::size_t>(y) * frame.strideElems[0], frame.width, 1u);
        }

        // ---- Cb, then Cr ---------------------------------------------------------
        // Interleaved chroma (NV12 / P010) steps two samples per column; the
        // Cr pointer of such a frame already starts one sample in.
        const std::size_t step = frame.chromaInterleaved ? 2u : 1u;
        for (std::size_t c = 1; c <= 2; ++c) {
            for (std::uint32_t y = 0; y < frame.chromaH; y += kRowStep) {
                hashRow(frame.plane[c] + static_cast<std::size_t>(y) * frame.strideElems[c], frame.chromaW, step);
            }
        }
        return crc;
    } catch (...) {
        // Only the row buffer can fail (allocation); a fingerprint is never
        // worth an exception into a decode.
        return 0;
    }
}

std::optional<std::uint32_t> HevcStreamDecoder::previousSyncIndex(std::uint32_t index) const noexcept {
    // Only our own sample table knows the GOP layout; libavformat's index
    // is not consulted here because it is not guaranteed to be complete.
    if (!m_impl || !m_impl->container) {
        return std::nullopt;
    }
    return m_impl->container->previousSync(index);
}

// -----------------------------------------------------------------------------
//  Static diagnostics
// -----------------------------------------------------------------------------
std::string HevcStreamDecoder::ffmpegVersion() {
    const unsigned c = avcodec_version();
    const unsigned f = avformat_version();
    const unsigned u = avutil_version();
    auto fmtVersion = [](unsigned v) {
        return std::to_string(AV_VERSION_MAJOR(v)) + "." + std::to_string(AV_VERSION_MINOR(v)) + "." +
               std::to_string(AV_VERSION_MICRO(v));
    };
    return "avcodec " + fmtVersion(c) + " / avformat " + fmtVersion(f) + " / avutil " + fmtVersion(u);
}

std::string HevcStreamDecoder::ffmpegConfiguration() {
    const char* cfg = avcodec_configuration();
    return cfg ? log::safe(cfg) : std::string();
}

bool HevcStreamDecoder::ffmpegIsGpl() {
    const std::string cfg = ffmpegConfiguration();
    return cfg.find("--enable-gpl") != std::string::npos || cfg.find("--enable-nonfree") != std::string::npos;
}

std::vector<std::string> HevcStreamDecoder::availableHwAccels() {
    std::vector<std::string> names{"none"};
    for (AVHWDeviceType t = av_hwdevice_iterate_types(AV_HWDEVICE_TYPE_NONE); t != AV_HWDEVICE_TYPE_NONE;
         t = av_hwdevice_iterate_types(t)) {
        if (t == AV_HWDEVICE_TYPE_D3D11VA) {
            names.emplace_back(hwAccelName(HwAccel::D3D11VA));
        } else if (t == AV_HWDEVICE_TYPE_CUDA) {
            names.emplace_back(hwAccelName(HwAccel::Cuda));
        } else if (t == AV_HWDEVICE_TYPE_VIDEOTOOLBOX) {
            names.emplace_back(hwAccelName(HwAccel::VideoToolbox));
        }
    }
    return names;
}

}  // namespace osv::video
