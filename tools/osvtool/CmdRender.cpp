// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// osvtool render: decode, stitch/reframe and write stills or an HDR MP4.
//
// Two engines produce the frames:
//
//   plugin   (the default) the clip engine of the Premiere and Resolve
//            plug-ins, ImporterInstance, compiled in without any Adobe or
//            OpenFX header.  A frame is exactly the frame Premiere shows for
//            a new clip with the same Source Settings: parallax grid, carved
//            seam, photometric field, lens shading, sun ghost removal, the
//            steady per-clip analyses and lens alignment, on the GPU where
//            there is one.  Options the command line does not give come from
//            the Source Settings defaults (or, with --use-user-defaults, from
//            the ones saved in Premiere).
//   classic  the research pipeline below: decode pair -> optional seam /
//            gain / parallax analysis -> build parameters -> renderer, every
//            analysis per frame and each one off unless asked for.  It keeps
//            the geometry-convention and blend options the plug-ins take
//            from the clip itself.
//
// Either way, writing runs on its own thread behind a bounded queue so
// encoding overlaps the next frame's decode and render.
//
// Frame numbers (--frame / --range / --all) count the clip's TIMELINE as the
// plug-ins present it (osv::video::ClipTimeline): the recorded frames of a
// constant-rate clip, and for a clip whose camera dropped frames while
// recording, frames at the nominal rate with the previous picture held over
// each gap - the only way an .mp4 at one frame rate keeps the source audio
// in step.  `osvtool extract --frame` addresses the recorded samples.

#include "Commands.h"
#include "DirectNvencWriter.h"
#include "Pipeline.h"

// The plug-ins' clip engine and its (SDK-free) layer, compiled into osvtool
// by tools/osvtool/CMakeLists.txt with OSV_CLIP_ENGINE_WITHOUT_PREMIERE.
#include "HostContext.h"
#include "ImporterInstance.h"
#include "PluginLog.h"
#include "PrefsBlob.h"

#include "osv/core/Log.h"
#include "osv/geom/ConventionProbe.h"
#include "osv/geom/EquirectMap.h"
#include "osv/geom/Presets.h"
#include "osv/geom/VirtualCamera.h"
#include "osv/io/FfmpegPipe.h"
#include "osv/io/ImageWriter.h"
#include "osv/io/SphericalMetadata.h"
#include "osv/render/FlowBackend.h"
#include "osv/render/LensShading.h"
#include "osv/render/MeshWarp.h"  // [WP-M] the one correction field
#include "osv/render/ParallaxWarp.h"
#if defined(OSV_HAVE_CUDA)
#include "osv/render/CudaAnalysis.h"
#include "osv/render/CudaRenderer.h"
#endif
#if defined(OSV_HAVE_HIP)
#include "osv/render/HipAnalysis.h"
#include "osv/render/HipRenderer.h"
#endif
#include "osv/render/PhotoSeam.h"
#include "osv/render/SeamCarve.h"
#include "osv/render/SeamTools.h"
#include "osv/render/RenderParamsBuilder.h"
#include "osv/render/SeamAnalysis.h"
#include "osv/render/SceneLight.h"
#include "osv/render/ClipSteady.h"
#if defined(OSV_HAVE_OPENCL)
#include "osv/render/OpenClRenderer.h"
#endif
#include "osv/video/ClipTimeline.h"

// [WP-DEFAULTS] The Premiere plug-ins' own (SDK-free) reader of the defaults
// file, compiled into osvtool by tools/osvtool/CMakeLists.txt.
#include "UserDefaults.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace osvtool {

using namespace osv;
using osv::tool::DirectNvencOptions;
using osv::tool::DirectNvencSurface;
using osv::tool::DirectNvencWriter;

namespace {

struct RenderOptions {
    PipelineOptions pipeline;
    /// plugin (the plug-ins' clip engine, the default) | classic (the
    /// research pipeline).  See the file comment.
    std::string engine = "plugin";
    // ---- plugin engine only: Source Settings with no classic equivalent ----
    bool flare = true;            ///< Sun ghost removal (--flare / --no-flare).
    std::string parallaxGrid;     ///< follows | steady | auto (empty = the defaults').
    std::string lensAlign;        ///< off | auto (empty = the defaults').
    std::string lensFocal;        ///< auto | camera | calibration (empty = the defaults').
    /// [WP-M] The request kind every frame is rendered with, as the plug-ins
    /// see Premiere's: exact (export, a parked frame - the default) |
    /// interactive (playback: never waits for an analysis, may render a
    /// non-final frame) | playback (the playback == parked check: the first
    /// frame parked, the range played twice, the SECOND pass written - each
    /// frame of it re-asked until final, as Premiere re-asks a frame that
    /// stayed out of its cache) | play (what a viewer sees while Premiere
    /// plays from a parked frame: the first frame parked, then ONE
    /// Interactive pass, every frame written as it came back, final or not).
    std::string purpose = "exact";
    /// Scene Light, both engines: auto | day | night.  Empty = the engine's
    /// default - the Source Settings defaults' (Auto) for the plug-in engine,
    /// day (every analysis exactly as asked) for the classic pipeline.
    std::string sceneLight;
    int frame = -1;               ///< Single frame (-1 = use range/all)
    std::string range;            ///< "a-b"
    bool all = false;
    std::string mode = "reframe"; ///< reframe | equirect | equirect-polar
    std::string proj = "rectilinear";
    std::string preset;
    double fov = 90.0;
    bool fovSet = false;
    double distortion = 0.0;      ///< Eye offset d for --proj eye-offset (0..1)
    bool distortionSet = false;
    double yaw = 0.0, pitch = 0.0, roll = 0.0, correction = 0.0;
    std::string size = "1920x1080";
    bool seamSearch = false;
    bool parallax = false;         ///< 2-D flow-based parallax correction
    bool seamCarve = false;        ///< DP-carved seam with a narrow blend (SeamCarve.h)
    std::string flowBackend = "auto";
    bool gain = false;
    // [WP-PHOTO] The RENDER blend (the analyses keep --lens-fov / --feather).
    // Unset --blend-fov means the default seam edge inset: --lens-fov minus
    // 2 x render::kDefaultSeamInsetDeg (189.98 deg at the default 195.18).
    double blendFov = 0.0;
    bool blendFovSet = false;
    double blendFeather = osv::render::kSeamInsetFeatherDeg;
    // [WP-PHOTO] The photometric seam field, measured per bucket of frames
    // with the importer's own temporal filter (PhotoSeamHistory).
    std::string photo = "off";     ///< off | rim | full
    double photoStrength = 1.0;    ///< 0..1, the gain field only
    double photoDecay = 20.0;      ///< degrees beyond the overlap
    // [WP-VIGNETTE] The per-lens shading correction, measured per bucket of
    // frames with the importer's own temporal filter (LensShadingHistory).
    std::string shading = "off";   ///< off | auto
    double shadingStrength = 1.0;  ///< 0..1
    // [WP-SEAMTOOLS] The carved seam's tweaks (--seam-carve), exactly the
    // Source Settings controls of the same names; defaults = the seam as is.
    osv::render::SeamTools seamTools;
    double seamLowSigma = -1.0;    ///< Research: low-band blur sigma, degrees (< 0 = the default).
    int seamInterval = 1;
    std::string out;
    /// Write the coverage alpha as a fourth channel into still outputs
    /// (--alpha).  Off by default, so every existing render stays
    /// byte-identical; a video carries no alpha and says so.
    bool alpha = false;
    std::string ffmpeg;
    std::string codec = "hevc_nvenc";
    std::string encoderGpu;
    int crf = 18;
    bool noAudio = false;
    // ---- 360 metadata ---------------------------------------------------------
    /// Tag an equirect .mp4 / .mov as 360 video (Spherical Video V1 + V2) once
    /// ffmpeg has finished it.  On by default; --no-spherical-metadata turns
    /// it off.  Flat outputs (--mode reframe, equirect-polar, stills) never
    /// get it.
    bool sphericalMetadata = true;
    /// True when --spherical-metadata or --no-spherical-metadata was given,
    /// so an explicit request on a flat output can be reported, not ignored.
    bool sphericalMetadataGiven = false;
    // ---- [WP-DEFAULTS] render --use-user-defaults ----------------------------
    /// Start from the Source Settings defaults saved in Premiere (see
    /// applyUserDefaults); off unless asked, so a plain render is the same
    /// on every machine whatever anybody saved there.
    bool useUserDefaults = false;
    /// The render blend's seam edge inset in degrees (the importer's
    /// PrefsBlob::seamInsetDeg); --blend-fov, when given, replaces it.
    double seamInsetDeg = osv::render::kDefaultSeamInsetDeg;
    /// Equirect modes only: take the output size from the defaults' Output
    /// Size "Native" (2 x decoded lens height), known once the clip is open.
    bool nativeEquirectSize = false;
};

// ---------------------------------------------------------------------------
//  [WP-DEFAULTS] --use-user-defaults
// ---------------------------------------------------------------------------

/// The osvtool spelling of each Source Settings enum, in enum order (the
/// same order as PrefsBlob.h, so the value indexes the list).
constexpr const char* kCliColor[] = {"pq", "hlg", "709", "dlogm"};
constexpr const char* kCliStab[] = {"off", "horizon", "full", "smooth", "smooth-horizon"};
constexpr const char* kCliCalib[] = {"auto", "native", "lens-guards", "underwater"};  // PrefsCalibrationChoice
constexpr const char* kCliFit[] = {"dji", "pocket3", "osmo360", "avata360"};
constexpr const char* kCliDevice[] = {"auto", "cpu", "cuda", "opencl"};
constexpr const char* kCliLook[] = {"dji", "standard"};
constexpr const char* kCliFlow[] = {"auto", "classical", "neural"};
constexpr const char* kCliHideMount[] = {"on", "off", "auto"};  // PrefsHideMount order
constexpr const char* kCliPhoto[] = {"off", "rim", "full"};
constexpr const char* kCliShading[] = {"off", "auto"};  // [WP-VIGNETTE]
constexpr const char* kCliHdrPeak[] = {"1000", "600", "400", "203"};  // [WP-HDRPEAK] PrefsHdrPeak order
static_assert(std::size(kCliHdrPeak) == static_cast<std::size_t>(osv::premiere::PrefsHdrPeak::Count));
// [WP-HDRTONE] PrefsHdrTone order, spelled as osv::color::hdrToneName does.
constexpr const char* kCliHdrTone[] = {"aces-bright", "aces-detailed", "bt2408-natural", "bt2408-punchy",
                                       "bt2408-neutral"};
static_assert(std::size(kCliHdrTone) == static_cast<std::size_t>(osv::premiere::PrefsHdrTone::Count));
static_assert(std::size(kCliColor) == static_cast<std::size_t>(osv::premiere::PrefsColorOutput::Count));
static_assert(std::size(kCliStab) == static_cast<std::size_t>(osv::premiere::PrefsStabilization::Count));
static_assert(std::size(kCliCalib) == static_cast<std::size_t>(osv::premiere::PrefsCalibrationChoice::Count));
static_assert(std::size(kCliFit) == static_cast<std::size_t>(osv::premiere::PrefsDlogmFit::Count));
static_assert(std::size(kCliDevice) == static_cast<std::size_t>(osv::premiere::PrefsRenderDevice::Count));
static_assert(std::size(kCliLook) == static_cast<std::size_t>(osv::premiere::PrefsLook::Count));
static_assert(std::size(kCliFlow) == static_cast<std::size_t>(osv::premiere::PrefsFlowBackend::Count));
static_assert(std::size(kCliHideMount) == static_cast<std::size_t>(osv::premiere::PrefsHideMount::Count));
static_assert(std::size(kCliPhoto) == static_cast<std::size_t>(osv::premiere::PrefsPhotoSeam::Count));
static_assert(std::size(kCliShading) == static_cast<std::size_t>(osv::premiere::PrefsLensShading::Count));
// Scene Light and Lens Focal, in PrefsSceneLight / PrefsLensFocal order.
constexpr const char* kCliSceneLight[] = {"auto", "day", "night"};
constexpr const char* kCliLensFocal[] = {"auto", "camera", "calibration"};
static_assert(std::size(kCliSceneLight) == static_cast<std::size_t>(osv::premiere::PrefsSceneLight::Count));
static_assert(std::size(kCliLensFocal) == static_cast<std::size_t>(osv::premiere::PrefsLensFocal::Count));

/// The token for an enum byte; the list's first entry for a value past it
/// (the blob is sanitised, so that is a guard, not a path).
template <std::size_t N>
[[nodiscard]] std::string cliToken(const char* const (&tokens)[N], std::uint8_t value) {
    return tokens[value < N ? value : 0u];
}

/// Replace every Source Settings option the user did NOT give on the command
/// line with the value saved as the default for new clips in Premiere
/// (plugins/common/UserDefaults.h: OPENOSV_DEFAULTS_FILE, else
/// %APPDATA%\OpenOSV\defaults.json).  The file is a complete set - a key it
/// lacks is the importer's built-in value - so the result renders the clip
/// the way Premiere renders a NEW clip, except for what the command line
/// says.  Sun ghost removal and Program Monitor Colour have no osvtool
/// equivalent and are reported, not applied.
void applyUserDefaults(RenderOptions& o, const CLI::App& sub) {
    namespace pr = osv::premiere;
    const pr::UserDefaults user = pr::currentUserDefaults();
    const pr::PrefsBlob& p = user.prefs;
    // Given on the command line wins; everything else follows the file.
    const auto given = [&sub](const char* name) { return sub.count(name) > 0; };

    if (user.fromFile) {
        log::info("--use-user-defaults: {} - {}", pr::userDefaultsPathForLog(user.path), pr::userDefaultsSummary(p));
    } else {
        log::info("--use-user-defaults: no usable defaults file ({}); using the built-in Source Settings defaults",
                  user.path.empty() ? std::string("no location") : pr::userDefaultsPathForLog(user.path));
    }

    // ---- the pipeline's options -------------------------------------------------
    if (!given("--color")) {
        o.pipeline.color = cliToken(kCliColor, p.colorOutput);
    }
    if (!given("--look")) {
        o.pipeline.look = cliToken(kCliLook, p.look);
    }
    if (!given("--hdr-peak")) {  // [WP-HDRPEAK]
        o.pipeline.hdrPeak = cliToken(kCliHdrPeak, p.hdrPeak);
    }
    if (!given("--tone")) {  // [WP-HDRTONE]
        o.pipeline.tone = cliToken(kCliHdrTone, p.hdrTone);
    }
    if (!given("--stab")) {
        o.pipeline.stab = cliToken(kCliStab, p.stabilization);
    }
    if (!given("--calib")) {
        o.pipeline.calib = cliToken(kCliCalib, static_cast<std::uint8_t>(p.calibrationChoice()));
    }
    if (!given("--fit")) {
        o.pipeline.fit = cliToken(kCliFit, p.dlogmFit);
    }
    if (!given("--exposure")) {
        o.pipeline.exposureStops = static_cast<double>(p.exposureStops);
    }
    if (!given("--device")) {
        o.pipeline.device = cliToken(kCliDevice, p.renderDevice);
    }

    // ---- the stitch -------------------------------------------------------------
    // The negated spellings (--no-seam-search, ...) count as given, so a
    // default can always be switched off for one render.
    if (!given("--seam-search")) {
        o.seamSearch = p.seamSearch != 0;
    }
    if (!given("--gain")) {
        o.gain = p.gainMatch != 0;
    }
    if (!given("--parallax")) {
        o.parallax = p.parallaxEnabled();
    }
    if (!given("--flow-backend")) {
        o.flowBackend = cliToken(kCliFlow, p.flowBackend);
    }
    if (!given("--photo")) {
        o.photo = cliToken(kCliPhoto, p.photoSeam);
    }
    if (!given("--photo-strength")) {
        o.photoStrength = p.photoStrengthPercent() / 100.0;
    }
    if (!given("--blend-fov")) {
        o.seamInsetDeg = p.seamInsetDeg();
    }
    // [WP-VIGNETTE] the lens shading correction.
    if (!given("--shading")) {
        o.shading = cliToken(kCliShading, p.lensShading);
    }
    if (!given("--shading-strength")) {
        o.shadingStrength = p.shadingStrengthPercent() / 100.0;
    }
    // Scene Light: the saved choice, so a classic render of a night clip gets
    // the profile Premiere would give it.
    if (!given("--scene-light")) {
        o.sceneLight = cliToken(kCliSceneLight, p.sceneLight);
    }
    // [WP-SEAMTOOLS] the carved seam's tweaks (they act with --seam-carve).
    if (!given("--seam-blend")) {
        o.seamTools.seamBlendDeg = p.seamBlendDeg();
    }
    if (!given("--parallax-blend")) {
        o.seamTools.parallaxBlendDeg = p.parallaxBlendDeg();
    }
    if (!given("--seam-smoothing")) {
        o.seamTools.smoothingDeg = p.seamSmoothingDeg();
    }
    if (!given("--near-offset")) {
        o.seamTools.nearOffsetDeg = p.nearOffsetDeg();
    }
    if (!given("--far-offset")) {
        o.seamTools.farOffsetDeg = p.farOffsetDeg();
    }

    // ---- the equirect size -------------------------------------------------------
    // Output Size is the importer's EQUIRECT size; a reframe's --size is the
    // virtual camera's and stays as given.
    if ((o.mode == "equirect" || o.mode == "equirect-polar") && !given("--size")) {
        switch (p.size()) {
        case pr::PrefsOutputSize::UHD4K:   o.size = "3840x1920"; break;
        case pr::PrefsOutputSize::QHD2560: o.size = "2560x1280"; break;
        case pr::PrefsOutputSize::HD2K:    o.size = "1920x960"; break;
        case pr::PrefsOutputSize::Native:
        case pr::PrefsOutputSize::Count:
        default:                           o.nativeEquirectSize = true; break;
        }
    }

    // ---- what osvtool does not do ------------------------------------------------
    if (p.flareRemoval != 0) {
        log::info("--use-user-defaults: sun ghost removal is a stage of the plug-ins' engine; --engine classic "
                  "renders without it");
    }
}

/**
 * @brief Convert a UTF-8 command-line string to `std::filesystem::path`.
 *
 * `wmain()` decodes Windows command-line arguments to UTF-8; passing a plain
 * `std::string` to `std::filesystem::path` on Windows would interpret those
 * bytes in the ANSI code page (`CP_ACP`) and corrupt non-ASCII characters.
 *
 * @param text  UTF-8 path string.
 * @return      Filesystem path preserving all Unicode characters.
 */
std::filesystem::path pathFromUtf8(std::string_view text) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

/// Expand an output pattern for a frame index: printf-style "%05d", or an
/// "_00000" suffix inserted before the extension for multi-frame runs.
std::filesystem::path outputPathFor(const std::string& pattern, std::uint32_t frame, bool multi) {
    if (pattern.find('%') != std::string::npos) {
        char buf[4096];
        std::snprintf(buf, sizeof(buf), pattern.c_str(), static_cast<int>(frame));
        return pathFromUtf8(buf);
    }
    std::filesystem::path p = pathFromUtf8(pattern);
    if (!multi) {
        return p;
    }
    char suffix[32];
    std::snprintf(suffix, sizeof(suffix), "_%05u", frame);
    std::filesystem::path stem = p.stem();
    stem += suffix;
    stem += p.extension();
    return p.parent_path() / stem;
}

/// One frame queued for the writer thread: either a float RGBA image or
/// GPU-packed rgb48le bytes (for video output when the renderer supports it).
enum class FramePacketKind : std::uint8_t {
    FloatRgba = 0,
    Rgb48 = 1,
    P010 = 2,
};

struct FramePacket {
    std::uint32_t index = 0;
    FramePacketKind kind = FramePacketKind::FloatRgba;
    render::ImageRGBAf image;
    render::Rgb48Buffer rgb48;
};

[[nodiscard]] bool p010DisabledByEnv() noexcept {
    const char* env = std::getenv("OPENOSV_P010");
    if (!env || !*env) {
        return false;
    }
    return env[0] == '0' || env[0] == 'f' || env[0] == 'F' || env[0] == 'n' || env[0] == 'N' ||
           ((env[0] == 'o' || env[0] == 'O') && (env[1] == 'f' || env[1] == 'F'));
}

/// Bounded queue of rendered frames feeding the writer thread.
class FrameQueue {
public:
    explicit FrameQueue(std::size_t capacity) : m_capacity(capacity) {}

    void setCapacity(std::size_t capacity) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_capacity = std::max<std::size_t>(1, capacity);
    }

    void push(FramePacket packet) {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_notFull.wait(lock, [&] { return m_items.size() < m_capacity || m_closed; });
        if (m_closed) {
            return;
        }
        m_items.emplace_back(std::move(packet));
        m_notEmpty.notify_one();
    }

    bool pop(FramePacket& packet) {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_notEmpty.wait(lock, [&] { return !m_items.empty() || m_closed; });
        if (m_items.empty()) {
            return false;
        }
        packet = std::move(m_items.front());
        m_items.pop_front();
        m_notFull.notify_one();
        return true;
    }

    void close() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_closed = true;
        m_notEmpty.notify_all();
        m_notFull.notify_all();
    }

    void clear() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_items.clear();
    }

private:
    std::size_t m_capacity;
    std::deque<FramePacket> m_items;
    std::mutex m_mutex;
    std::condition_variable m_notEmpty;
    std::condition_variable m_notFull;
    bool m_closed = false;
};

/// The frames --frame / --range / --all ask for, checked against the clip's
/// `total`.  kExitOk with [first, last] filled, or the exit code after the
/// message was printed.
int selectFrames(const RenderOptions& o, std::uint32_t total, std::uint32_t& first, std::uint32_t& last) {
    if (total == 0) {
        std::fprintf(stderr, "error: clip has no frames\n");
        return kExitInput;
    }
    first = 0;
    last = 0;
    if (o.all) {
        last = total - 1;
    } else if (!o.range.empty()) {
        const std::size_t dash = o.range.find('-');
        try {
            first = static_cast<std::uint32_t>(std::stoul(o.range.substr(0, dash)));
            last = dash == std::string::npos ? first : static_cast<std::uint32_t>(std::stoul(o.range.substr(dash + 1)));
        } catch (...) {
            std::fprintf(stderr, "error: --range must be a-b\n");
            return kExitUsage;
        }
    } else {
        first = last = o.frame < 0 ? 0 : static_cast<std::uint32_t>(o.frame);
    }
    if (first > last || last >= total) {
        std::fprintf(stderr, "error: frame range %u-%u outside 0-%u\n", first, last, total - 1);
        return kExitUsage;
    }
    return kExitOk;
}

/**
 * @brief Where timeline frame `first` sits in the source's sound, in seconds.
 *
 * An .mp4 of frames A..B copies the source audio; it must start with the
 * sound recorded with frame A, not the sound at 0:00.  Frames count the
 * clip's TIMELINE (see the file comment): constant-rate frames at the
 * nominal period, a dropped frame held rather than skipped, so timeline
 * frame k is k nominal periods into the recording on a clip with or without
 * dropped frames - the same clock the audio runs on.
 *
 * The exact rational rate is used (frame x denominator / numerator: 25000 /
 * 1000 ticks, or 30000 / 1001 for 29.97), never a rounded fps, so frame
 * 107892 of a 29.97 clip is 3599.9964 s and not 3600.
 *
 * @param first        The first rendered timeline frame.
 * @param rateNum      The timeline's rate numerator (ticks per second), 0 when unknown.
 * @param rateDen      The timeline's rate denominator (ticks per frame), 0 when unknown.
 * @param fallbackFps  The rate the video is written at, used only when the
 *                     rational is unknown.
 * @return  The moment in seconds (>= 0); 0 for frame 0, and 0 - the audio
 *          copied from the start, as before - when no rate is usable (a
 *          video cannot open without a rate, so that case never plays).
 */
[[nodiscard]] double audioStartSecondsFor(std::uint32_t first, std::uint32_t rateNum, std::uint32_t rateDen,
                                          double fallbackFps) {
    // Frame 0 is the start of the recording: no seek, the old command line.
    if (first == 0) {
        return 0.0;
    }
    // The clip's own rational rate: exact for every rate a camera records.
    if (rateNum > 0 && rateDen > 0) {
        return static_cast<double>(first) * static_cast<double>(rateDen) / static_cast<double>(rateNum);
    }
    // No rational (a table without durations): the rate the video is written
    // at, which is the rate the frames were counted at.  Debug lines only:
    // this runs for stills too, where there is no sound to place.
    if (std::isfinite(fallbackFps) && fallbackFps > 0.0) {
        log::debug("audio: no rational frame rate; frame {} placed at {:.6f} s from {:.3f} fps", first,
                   static_cast<double>(first) / fallbackFps, fallbackFps);
        return static_cast<double>(first) / fallbackFps;
    }
    // Nothing to place the frame with (a video then fails to open on its
    // rate anyway): copy from the start.
    log::debug("audio: no usable frame rate; frame {} cannot be placed, the sound starts at 0", first);
    return 0.0;
}

/// The virtual camera of --mode reframe: --preset, --proj, --fov,
/// --distortion, --yaw / --pitch / --roll and --correction, at `w` x `h`.
/// Both engines frame with it, so a view is the same view whichever one
/// stitched it.  kExitOk with `cam` filled, or the exit code after the
/// message was printed.
int buildCamera(const RenderOptions& o, int w, int h, geom::VirtualCamera& cam) {
    cam = geom::VirtualCamera{};
    cam.w = w;
    cam.h = h;
    if (!o.preset.empty()) {
        const geom::Preset* preset = geom::findPreset(o.preset);
        if (!preset) {
            std::fprintf(stderr, "error: unknown --preset '%s'\n", log::safe(o.preset).c_str());
            return kExitUsage;
        }
        geom::applyPreset(*preset, cam);
    } else {
        const std::string proj = o.proj;
        if (proj == "rectilinear") {
            cam.projection = geom::Projection::Rectilinear;
        } else if (proj == "fisheye") {
            cam.projection = geom::Projection::Fisheye;
        } else if (proj == "stereographic") {
            cam.projection = geom::Projection::Stereographic;
        } else if (proj == "eye-offset") {
            cam.projection = geom::Projection::EyeOffset;
        } else {
            std::fprintf(stderr, "error: unknown --proj '%s'\n", log::safe(proj).c_str());
            return kExitUsage;
        }
    }
    if (o.fovSet || o.preset.empty()) {
        cam.hfovDeg = o.fov;
    }
    // --distortion overrides the preset's eye offset; without a preset it
    // is the offset of --proj eye-offset (and ignored by the other models).
    if (o.distortionSet || o.preset.empty()) {
        if (!std::isfinite(o.distortion) || o.distortion < 0.0 || o.distortion > 1.0) {
            std::fprintf(stderr, "error: --distortion must be within 0..1\n");
            return kExitUsage;
        }
        cam.eyeOffset = o.distortion;
    }
    cam.yawDeg = o.yaw;
    cam.pitchDeg += o.pitch;
    cam.rollDeg = o.roll;
    cam.correctionAngleDeg = o.correction;
    if (!cam.isValid()) {
        std::fprintf(stderr, "error: invalid virtual camera (check --fov)\n");
        return kExitUsage;
    }
    // The eye-offset model silently clamps its FOV; tell the user when
    // the request was reduced so the framing is not a surprise.
    if (cam.projection == geom::Projection::EyeOffset && cam.effectiveHfovDeg() < cam.hfovDeg) {
        log::warn("--fov {:.1f} exceeds the eye-offset limit for distortion {:.2f}; using {:.1f} degrees",
                  cam.hfovDeg, cam.eyeOffset, cam.effectiveHfovDeg());
    }
    return kExitOk;
}

/// Where the frames go: an ffmpeg pipe for .mp4 / .mov, stills otherwise,
/// written on a thread of their own behind a bounded queue so encoding
/// overlaps the next frame's decode and render.  Both engines write
/// through it, so an output means the same thing whichever one rendered it.
class FrameSink {
public:
    FrameSink() = default;
    FrameSink(const FrameSink&) = delete;
    FrameSink& operator=(const FrameSink&) = delete;
    ~FrameSink() { stopWriter(); }

    /// Open the pipe (video) or pick the image format (stills) for frames of
    /// `w` x `h` at `fps` encoded with `transfer`; `pqPeakNits` is what a PQ
    /// still records as its peak.  `audioStartSeconds` is where a video's
    /// copied source audio starts - the moment of the first rendered frame
    /// (audioStartSecondsFor) - so a ranged .mp4 plays its own frames' sound.
    /// Starts the writer thread.  kExitOk, or the exit code after the
    /// message was printed.
    int open(const RenderOptions& o, int w, int h, double fps, color::OutputTransfer transfer, float pqPeakNits,
             bool multi, double audioStartSeconds, bool preferP010 = false, int directCudaDevice = -1,
             int fpsNum = 0, int fpsDen = 0) {
        m_out = o.out;
        m_multi = multi;
        m_p010Pipe = false;
        const std::filesystem::path outPath = pathFromUtf8(o.out);
        const bool toVideo = outPath.extension() == ".mp4" || outPath.extension() == ".mov";
        m_tag.rec2020 = transfer != color::OutputTransfer::Rec709;
        switch (transfer) {
        case color::OutputTransfer::HLG: m_tag.transfer = io::ImageTransfer::HLG; break;
        case color::OutputTransfer::PQ: m_tag.transfer = io::ImageTransfer::PQ; break;
        case color::OutputTransfer::Rec709: m_tag.transfer = io::ImageTransfer::Rec709; break;
        case color::OutputTransfer::Linear: m_tag.transfer = io::ImageTransfer::Linear; break;
        case color::OutputTransfer::Passthrough: m_tag.transfer = io::ImageTransfer::DLogM; break;
        }
        // [WP-HDRPEAK] A PQ still records the peak its highlights were rolled
        // off into (1000, the OOTF display, when --hdr-peak is left alone).
        if (transfer == color::OutputTransfer::PQ) {
            m_tag.peakNits = pqPeakNits;
        }
        // 360 metadata: only a standard equirect is a 360 video a player can
        // map as it is.  The polar layout puts the lens axes at the poles
        // (neither V1 nor V2 'equi' describes that), a reframe is flat, and
        // stills are not MP4s.  An explicit request that cannot apply is
        // reported; --no-spherical-metadata is always accepted quietly.
        // Computed BEFORE opening the encoder so 360 videos skip the encoder's
        // redundant +faststart rewrite and let injectSphericalMetadata() do
        // both faststart ('moov' before 'mdat') and 360 tagging in one pass.
        m_spherical = toVideo && o.sphericalMetadata && o.mode == "equirect";
        if (o.sphericalMetadataGiven && o.sphericalMetadata && !m_spherical) {
            const char* why = "--mode equirect-polar is not a standard 360 layout";
            if (!toVideo) {
                why = "only an .mp4 / .mov output carries it";
            } else if (o.mode == "reframe") {
                why = "--mode reframe writes flat video";
            }
            log::warn("--spherical-metadata ignored: {}", why);
        }
        if (toVideo) {
            if (transfer == color::OutputTransfer::Linear || transfer == color::OutputTransfer::Passthrough) {
                std::fprintf(stderr, "error: video output needs --color pq|hlg|709\n");
                return kExitUsage;
            }
            const io::PipeTransfer pipeTransfer = transfer == color::OutputTransfer::HLG      ? io::PipeTransfer::HLG
                                                  : transfer == color::OutputTransfer::Rec709 ? io::PipeTransfer::Rec709
                                                                                              : io::PipeTransfer::PQ;
            // Try zero-copy CUDA VRAM -> in-process hevc_nvenc when rendering
            // on CUDA with hevc_nvenc, even dimensions, and p010le enabled.
            if (directCudaDevice >= 0 && o.codec == "hevc_nvenc" && preferP010 && (w & 1) == 0 && (h & 1) == 0 &&
                !p010DisabledByEnv() && !DirectNvencWriter::disabledByEnv()) {
                DirectNvencOptions dno;
                dno.width = static_cast<std::uint32_t>(w);
                dno.height = static_cast<std::uint32_t>(h);
                dno.fps = fps;
                dno.fpsNum = fpsNum;
                dno.fpsDen = fpsDen;
                dno.cudaDevice = directCudaDevice;
                dno.encoderGpu = o.encoderGpu;
                dno.crf = o.crf;
                dno.transfer = pipeTransfer;
                dno.faststart = !m_spherical;
                if (!o.noAudio) {
                    dno.audioSource = o.pipeline.input;
                    dno.audioStartSeconds = audioStartSeconds;
                }
                auto dn = DirectNvencWriter::open(dno, outPath);
                if (dn.ok()) {
                    m_directNvenc.emplace(std::move(dn).value());
                    m_p010Pipe = true;
                    if (!o.noAudio && std::isfinite(audioStartSeconds) && audioStartSeconds > 0.0) {
                        log::info("audio: copied from {:.6f} s of the source, the moment of the first rendered frame",
                                  audioStartSeconds);
                    }
                } else {
                    log::info("direct NVENC unavailable ({}); falling back to FFmpeg pipe", dn.error().message);
                }
            }
            if (!m_directNvenc) {
                io::FfmpegPipeOptions fo;
                fo.ffmpegExe = pathFromUtf8(o.ffmpeg);
                fo.width = static_cast<std::uint32_t>(w);
                fo.height = static_cast<std::uint32_t>(h);
                fo.fps = fps;
                fo.codec = o.codec;
                fo.encoderGpu = o.encoderGpu;
                fo.crf = o.crf;
                fo.faststart = !m_spherical;
                if (preferP010 && (w & 1) == 0 && (h & 1) == 0 && !p010DisabledByEnv()) {
                    fo.inputPixFmt = "p010le";
                    m_p010Pipe = true;
                }
                if (directCudaDevice >= 0 && o.codec == "hevc_nvenc") {
                    fo.nvencLookaheadCap = DirectNvencWriter::computeSafeLookahead(
                        directCudaDevice, fo.width, fo.height, /*forPipeFallback=*/true);
                }
                fo.transfer = pipeTransfer;
                if (!o.noAudio) {
                    fo.audioSource = o.pipeline.input;
                    // The sound of the first rendered frame, not of 0:00.  A value
                    // that is not a time is the pipe's to refuse (it logs and
                    // copies from the start); a real one is worth a line here.
                    fo.audioStartSeconds = audioStartSeconds;
                    if (std::isfinite(audioStartSeconds) && audioStartSeconds > 0.0) {
                        log::info("audio: copied from {:.6f} s of the source, the moment of the first rendered frame",
                                  audioStartSeconds);
                    }
                }
                auto pw = io::FfmpegPipeWriter::open(fo, outPath);
                if (!pw.ok()) {
                    std::fprintf(stderr, "error: %s\n", log::safe(pw.error().toString()).c_str());
                    return kExitRuntime;
                }
                m_pipe.emplace(std::move(pw).value());
            }
        }
        m_imageFormat = io::formatFromExtension(o.out);
        if (!toVideo && m_imageFormat == io::ImageFormat::Exr && transfer != color::OutputTransfer::Linear) {
            log::warn("writing non-linear values into an EXR; use --color linear for scene-referred output");
        }
        // --alpha: the coverage alpha as a 4th channel.  Every still format
        // carries it (.exr float A, .tif RGBA 16-bit, .png RGBA 16-bit), and
        // it is what a host composites with - a transparent band shows black
        // over a black background while the RGB looks complete.  The pipe to
        // ffmpeg is RGB only, so a video says so instead of silently dropping it.
        if (o.alpha) {
            if (toVideo) {
                log::warn("--alpha ignored: a .mp4 / .mov output carries no alpha; write .exr, .tif or .png");
            } else {
                m_tag.includeAlpha = true;
            }
        }
        // Give p010le video pipes an 8-frame buffer (one full stitch bucket,
        // ~708 MB at 8K — still < half the RAM of 4 rgb48le or 3 float frames)
        // so the encoder never starves across bucket boundaries.
        // Direct NVENC manages its own async CUDA surface queue and worker.
        if (!m_directNvenc) {
            m_queue.setCapacity(m_p010Pipe ? 8u : (toVideo ? 4u : 3u));
            m_writer = std::thread([this] { writerLoop(); });
        }
        return kExitOk;
    }

    /// True when writing to a video encoder (pipe or direct NVENC).
    [[nodiscard]] bool isVideo() const noexcept { return m_pipe.has_value() || m_directNvenc.has_value(); }

    /// True when writing via zero-copy CUDA VRAM -> in-process hevc_nvenc.
    [[nodiscard]] bool isDirectNvenc() const noexcept { return m_directNvenc.has_value(); }

    /// True when the video pipe was opened expecting GPU-packed 10-bit p010le frames.
    [[nodiscard]] bool isP010() const noexcept { return (m_pipe.has_value() || m_directNvenc.has_value()) && m_p010Pipe; }

    [[nodiscard]] Result<DirectNvencSurface> acquireDirectNvencSurface() {
        if (!m_directNvenc) {
            return Error{ErrorCode::InvalidArgument, "direct NVENC sink not active"};
        }
        return m_directNvenc->acquireSurface();
    }

    [[nodiscard]] Result<DirectNvencSurface> cloneDirectNvencSurface(const DirectNvencSurface& src) {
        if (!m_directNvenc) {
            return Error{ErrorCode::InvalidArgument, "direct NVENC sink not active"};
        }
        return m_directNvenc->cloneSurfaceRef(src);
    }

    [[nodiscard]] Status submitDirectNvencSurface(DirectNvencSurface surf) {
        if (!m_directNvenc) {
            return failStatus(ErrorCode::InvalidArgument, "direct NVENC sink not active");
        }
        return m_directNvenc->submitSurface(std::move(surf));
    }

    /// Take a recycled float RGBA image buffer (zero allocation after warm-up).
    [[nodiscard]] render::ImageRGBAf acquireImage() {
        std::lock_guard<std::mutex> lock(m_poolMutex);
        if (!m_freeImages.empty()) {
            render::ImageRGBAf img = std::move(m_freeImages.back());
            m_freeImages.pop_back();
            return img;
        }
        return {};
    }

    /// Return an unused float RGBA image buffer to the recycle pool.
    void recycleImage(render::ImageRGBAf image) {
        if (image.data.capacity() == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(m_poolMutex);
        if (m_freeImages.size() < 4u) {
            m_freeImages.push_back(std::move(image));
        }
    }

    /// Take a recycled rgb48le byte buffer (zero allocation after warm-up).
    [[nodiscard]] render::Rgb48Buffer acquireRgb48() {
        std::lock_guard<std::mutex> lock(m_poolMutex);
        if (!m_freeRgb48.empty()) {
            render::Rgb48Buffer buf = std::move(m_freeRgb48.back());
            m_freeRgb48.pop_back();
            return buf;
        }
        return {};
    }

    /// Return an unused rgb48le byte buffer to the recycle pool.
    void recycleRgb48(render::Rgb48Buffer buf) {
        if (buf.capacity() == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(m_poolMutex);
        if (m_freeRgb48.size() < (m_p010Pipe ? 9u : 5u)) {
            m_freeRgb48.push_back(std::move(buf));
        }
    }

    /// Queue one float RGBA frame (blocks while the queue is full).
    void push(std::uint32_t index, render::ImageRGBAf image) {
        FramePacket pkt;
        pkt.index = index;
        pkt.kind = FramePacketKind::FloatRgba;
        pkt.image = std::move(image);
        m_queue.push(std::move(pkt));
    }

    /// Queue one pre-packed rgb48le video frame (blocks while the queue is full).
    void pushRgb48(std::uint32_t index, render::Rgb48Buffer rgb48) {
        FramePacket pkt;
        pkt.index = index;
        pkt.kind = FramePacketKind::Rgb48;
        pkt.rgb48 = std::move(rgb48);
        m_queue.push(std::move(pkt));
    }

    /// Queue one pre-packed 10-bit p010le video frame (blocks while the queue is full).
    void pushP010(std::uint32_t index, render::Rgb48Buffer p010) {
        FramePacket pkt;
        pkt.index = index;
        pkt.kind = FramePacketKind::P010;
        pkt.rgb48 = std::move(p010);
        m_queue.push(std::move(pkt));
    }

    /// True once the writer has failed; the render loop stops feeding it.
    [[nodiscard]] bool failed() const noexcept {
        return m_failed.load() || (m_directNvenc && m_directNvenc->failed());
    }

    /// Drain the queue, stop the writer and close the pipe, then tag a
    /// finished equirect video as 360 video.  Returns `exitCode`, or
    /// kExitRuntime (after the message) when writing or tagging failed.
    int finish(int exitCode) {
        stopWriter();
        if (m_failed) {
            std::fprintf(stderr, "error: writer: %s\n", log::safe(m_error).c_str());
            exitCode = kExitRuntime;
        }
        const bool hadVideo = m_pipe.has_value() || m_directNvenc.has_value();
        if (m_directNvenc) {
            Status st = m_directNvenc->close();
            if (!st.ok()) {
                std::fprintf(stderr, "error: %s\n", log::safe(st.error().toString()).c_str());
                exitCode = kExitRuntime;
            }
            m_directNvenc.reset();
        }
        if (m_pipe) {
            Status st = m_pipe->close();
            if (!st.ok()) {
                std::fprintf(stderr, "error: %s\n", log::safe(st.error().toString()).c_str());
                exitCode = kExitRuntime;
            }
            m_pipe.reset();
        }
        // ---- 360 metadata, once ffmpeg has written the whole file ------------
        // Only a render that succeeded is tagged.  The rewrite goes through a
        // temporary file and relocates 'moov' before 'mdat' (faststart) in the
        // same single pass so large MP4s are rewritten once instead of twice.
        if (hadVideo && m_spherical && exitCode == kExitOk) {
            const std::filesystem::path targetPath = pathFromUtf8(m_out);
            std::error_code szEc;
            const std::uint64_t rawBytes = std::filesystem::file_size(targetPath, szEc);
            constexpr std::uint64_t kProgressMinBytes = std::uint64_t{128} << 20;
            if (!szEc && rawBytes >= kProgressMinBytes) {
                log::info("360 metadata: finalizing faststart + Spherical V1/V2 tags ({:.2f} GB)...",
                          static_cast<double>(rawBytes) / (1024.0 * 1024.0 * 1024.0));
            }
            const auto tagStart = std::chrono::steady_clock::now();
            auto lastPrint = tagStart;
            int lastPctBucket = -1;
            bool printedProgress = false;
            io::SphericalInjectOptions injectOpts;
            injectOpts.moveMoovToFront = true;
            injectOpts.onProgress = [&](std::uint64_t done, std::uint64_t total) {
                if (total < kProgressMinBytes || total == 0) {
                    return;
                }
                const auto now = std::chrono::steady_clock::now();
                const double sec = std::chrono::duration<double>(now - tagStart).count();
                if (sec < 0.25 && !printedProgress) {
                    return;
                }
                const int pct = static_cast<int>((done * 100u) / total);
                const int bucket = pct / 10;
                const bool dueByTime = std::chrono::duration<double>(now - lastPrint).count() >= 5.0;
                if ((bucket > lastPctBucket && pct > 0) || dueByTime || (done >= total && printedProgress)) {
                    lastPctBucket = std::max(lastPctBucket, bucket);
                    lastPrint = now;
                    printedProgress = true;
                    const double mbps = sec > 0.01 ? (static_cast<double>(done) / (1024.0 * 1024.0)) / sec : 0.0;
                    std::fprintf(stderr, "  360 metadata: %d%% (%.2f / %.2f GB, %.0f MB/s)\n", pct,
                                 static_cast<double>(done) / (1024.0 * 1024.0 * 1024.0),
                                 static_cast<double>(total) / (1024.0 * 1024.0 * 1024.0), mbps);
                    std::fflush(stderr);
                }
            };
            const Result<io::SphericalInjectReport> tagged = io::injectSphericalMetadata(targetPath, {}, injectOpts);
            if (!tagged.ok()) {
                std::fprintf(stderr,
                             "error: 360 metadata: %s (the video itself is complete; osvtool spherical retries the "
                             "tag)\n",
                             log::safe(tagged.error().toString()).c_str());
                exitCode = kExitRuntime;
            } else {
                log::info("360 metadata: {} tagged as equirectangular 360 video (Spherical Video V1 + V2{})",
                          log::safe(m_out), tagged.value().moovBeforeMdat ? ", faststart" : "");
            }
        }
        return exitCode;
    }

private:
    void writerLoop() {
        FramePacket pkt;
        while (m_queue.pop(pkt)) {
            Status st = okStatus();
            if (m_pipe) {
                if (pkt.kind == FramePacketKind::P010) {
                    st = m_pipe->writeFrameP010(pkt.rgb48.data(), pkt.rgb48.size());
                } else if (pkt.kind == FramePacketKind::Rgb48) {
                    st = m_pipe->writeFrameRgb48(pkt.rgb48.data(), pkt.rgb48.size());
                } else {
                    st = m_pipe->writeFrame(pkt.image);
                }
            } else {
                st = io::writeImage(outputPathFor(m_out, pkt.index, m_multi), pkt.image, m_imageFormat, m_tag);
            }
            if (pkt.kind == FramePacketKind::P010 || pkt.kind == FramePacketKind::Rgb48) {
                recycleRgb48(std::move(pkt.rgb48));
            } else {
                recycleImage(std::move(pkt.image));
            }
            if (!st.ok()) {
                std::lock_guard<std::mutex> lock(m_errorMutex);
                m_error = st.error().toString();
                m_failed = true;
                m_queue.close();
                return;
            }
        }
    }

    void stopWriter() {
        m_queue.close();
        if (m_writer.joinable()) {
            m_writer.join();
        }
        // Release any queued or recycled buffers (including HIP pinned host
        // buffers) before HostContext::shutdown() tears down the GPU runtime.
        m_queue.clear();
        std::lock_guard<std::mutex> lock(m_poolMutex);
        m_freeRgb48.clear();
        m_freeImages.clear();
    }

    std::string m_out;
    bool m_multi = false;
    bool m_spherical = false;  ///< Tag the finished video as 360 video (see open()).
    bool m_p010Pipe = false;   ///< Video pipe opened with `-pix_fmt p010le`.
    io::ImageTag m_tag;
    io::ImageFormat m_imageFormat = io::ImageFormat::Png16;
    std::optional<io::FfmpegPipeWriter> m_pipe;
    std::optional<DirectNvencWriter> m_directNvenc;
    FrameQueue m_queue{3};
    std::mutex m_poolMutex;
    std::vector<render::ImageRGBAf> m_freeImages;
    std::vector<render::Rgb48Buffer> m_freeRgb48;
    std::thread m_writer;
    std::atomic<bool> m_failed{false};
    std::string m_error;
    std::mutex m_errorMutex;
};

/// One log line, before the first frame, naming the flow solver this render
/// will run and whether it is the one the plug-ins ship.
///
/// WHY: osvtool's default (`auto`) prefers the neural solver whenever this
/// build carries it and its model is installed, while the Premiere, Resolve
/// and VEGAS plug-ins carry only the classical solver (CPU or its CUDA
/// twin).  A render meant to show what a plug-in draws therefore has to pass
/// `--flow-backend classical`, and this line is how a log proves that it did.
/// `token` is the `--flow-backend` word as given (already validated by the
/// caller; anything else is reported as the automatic choice).
void logFlowBackendChoice(std::string_view token) {
    if (token == "classical") {
        log::info("flow backend: classical (the solver the Premiere, Resolve and VEGAS plug-ins run)");
    } else if (token == "neural") {
        log::info("flow backend: neural (NOT what the plug-ins run; pass --flow-backend classical to match them)");
    } else if (render::haveNeuralFlowBackend()) {
        log::info("flow backend: auto (the neural solver when its model is installed, else classical; the "
                  "plug-ins run classical, pass --flow-backend classical to match them)");
    } else {
        log::info("flow backend: auto (this build has no neural solver, so the classical one runs: the "
                  "plug-ins' solver)");
    }
}

/// Scene Light for the classic pipeline: `auto` decides it exactly as the
/// plug-ins do - the clip's metered light, and for a dark clip the levelled
/// zenith cap on the lens rotation fit's three sample frames - with the
/// pipeline's own reader and attitude.  Never fails: anything that cannot be
/// measured leaves the day profile, which is what the classic pipeline
/// renders without the flag.
[[nodiscard]] render::SceneLightVerdict classicSceneLight(Pipeline& P, const RenderOptions& o) {
    const render::MeteredLight metered = render::meteredLightOf(P.track, P.frameCount());
    if (!render::meteredLightSaysDark(metered)) {
        return render::classifySceneLight(metered, std::nullopt);
    }
    // ---- gravity-up: the stabilisation's attitude, else one of our own ----------
    std::optional<geom::AttitudeTrack> own;
    const geom::AttitudeTrack* attitude = P.attitude ? &*P.attitude : nullptr;
    // An unverified reading levels nothing, the sky included.
    if (!attitude && geom::attitudeReadingVerified(P.track.schema())) {
        geom::AttitudeTrack::Options options;
        geom::ConventionProbe::autoDetect(P.track).applyTo(options);
        auto built = geom::AttitudeTrack::build(P.track, options);
        if (built.ok() && built.value().sampleCount() > 0) {
            own = std::move(built).value();
            attitude = &*own;
        }
    }
    if (!attitude) {
        log::warn("--scene-light auto: the clip has no attitude to level the sky by; day profile");
        return render::classifySceneLight(metered, std::nullopt);
    }
    // ---- the clip's decode to scene-linear (the --fit curve, no exposure) -------
    color::DlogMFit fit = color::kDefaultDlogMFit;
    if (!color::parseDlogMFit(o.pipeline.fit, fit)) {
        fit = color::kDefaultDlogMFit;
    }
    const OsvColorParams linear = color::makeColorParams(fit, color::OutputTransfer::Linear, 0.0f, P.inputEncoding,
                                                         true, video::kDecodedSampleBits);
    // ---- the three sample frames, each measured where it decodes -------------------
    std::vector<render::SkyCap> caps;
    const std::vector<std::uint32_t> frames =
        render::clipSampleFrames(P.frameCount(), P.syncFrames(), render::kLensRotationSamples, 0.1, 0.9);
    for (const std::uint32_t f : frames) {
        const std::optional<Vec3d> up = render::bodyUpAt(*attitude, P.track, f, P.fps());
        auto pair = P.reader->read(f);
        if (!up || !pair.ok()) {
            log::warn("--scene-light auto: frame {} skipped ({})", f,
                      pair.ok() ? std::string("no gravity direction") : log::safe(pair.error().message));
            continue;
        }
        auto cap = render::measureSkyCap(P.rig, pair.value(), P.blendParams, *up, linear, *P.pool);
        if (cap.ok()) {
            log::info("--scene-light auto: frame {}: sky {:+.2f} stops, B/G {:+.2f}, flat {:.0f} %, around lights "
                      "{:.0f} %",
                      f, cap.value().stopsVsGrey, cap.value().log2BG, 100.0 * cap.value().flatFraction,
                      100.0 * cap.value().sourceFraction);
            caps.push_back(cap.value());
        } else {
            log::warn("--scene-light auto: frame {}: {}", f, log::safe(cap.error().message));
        }
    }
    const render::SkyCap combined = render::combineSkyCaps(caps);
    return render::classifySceneLight(metered, combined.valid ? std::optional<render::SkyCap>(combined)
                                                              : std::nullopt);
}

int runRender(const RenderOptions& o) {
    // ---- open the pipeline ------------------------------------------------------
    // The per-frame analyses shade bands from host planes, so they decide
    // whether a CUDA decode may keep its frames on the GPU.
    PipelineOptions pipelineOptions = o.pipeline;
    pipelineOptions.hostFramesRequired = o.seamSearch || o.gain || o.parallax || o.seamCarve || o.photo != "off" ||
                                         o.shading != "off" || o.sceneLight == "auto";
    auto pipe = Pipeline::open(pipelineOptions, true);
    if (!pipe.ok()) {
        std::fprintf(stderr, "error: %s\n", log::safe(pipe.value() ? "" : pipe.error().toString()).c_str());
        return pipe.error().code == ErrorCode::Io || pipe.error().code == ErrorCode::Malformed ? kExitInput
                                                                                                  : kExitRuntime;
    }
    Pipeline& P = *pipe.value();
    for (const std::string& n : P.notes) {
        log::info("{}", log::safe(n));
    }

    // ---- [VFR] the clip's timeline ---------------------------------------------------
    // Frames are counted on the clip's constant-rate timeline, exactly as the
    // plug-in engine counts them (see runEngineRender): the sample list of a
    // constant-rate clip; for one that dropped frames, its nominal-rate
    // conform with the previous picture held over each gap.
    const std::uint32_t videoTrackId = P.format.videoTrackIds[0] != 0 ? P.format.videoTrackIds[0] : 1u;
    const TrackInfo* videoTrack = P.file ? P.file->track(videoTrackId) : nullptr;
    const video::ClipTimeline timeline =
        videoTrack ? video::clipTimelineFor(*videoTrack, &P.track) : video::ClipTimeline{};
    const std::uint32_t timelineFrames = timeline.identity() ? P.frameCount() : timeline.frameCount();
    if (!timeline.identity()) {
        log::info("timing: the camera dropped frames: {} samples on a {}-frame timeline at {:.3f} fps, {} frames "
                  "hold the previous picture ({} clock)",
                  P.frameCount(), timelineFrames, timeline.fps(), timeline.heldFrames,
                  video::timelineClockName(timeline.clock));
    }

    // ---- frame selection ----------------------------------------------------------
    std::uint32_t first = 0, last = 0;
    if (const int selected = selectFrames(o, timelineFrames, first, last); selected != kExitOk) {
        return selected;
    }
    const bool multi = last > first;

    // ---- output geometry ------------------------------------------------------------
    int w = 0, h = 0;
    // [WP-DEFAULTS] --use-user-defaults with Output Size "Native": the
    // importer's native equirect, 2 x the decoded lens height.
    std::string sizeText = o.size;
    if (o.nativeEquirectSize && P.format.lensH() > 0) {
        sizeText = std::to_string(2u * P.format.lensH()) + "x" + std::to_string(P.format.lensH());
    }
    if (!parseSize(sizeText, w, h)) {
        std::fprintf(stderr, "error: --size must be WxH\n");
        return kExitUsage;
    }
    // [WP-PHOTO] The render-only blend: the kernel's FOV feather ends a few
    // degrees inside the calibrated rim, where the sample's lens 0 is still
    // within a stop of its core, while every analysis below keeps
    // P.blendParams - narrowing those costs parallax quality.
    if (!(o.blendFeather >= 0.0) || o.blendFeather > 30.0) {
        std::fprintf(stderr, "error: --blend-feather must be within 0..30 degrees\n");
        return kExitUsage;
    }
    // The seam edge inset is the default one unless --use-user-defaults set
    // the saved Seam Edge Inset ([WP-DEFAULTS]).
    geom::BlendParams renderBlend = render::insetRenderBlend(P.blendParams, o.seamInsetDeg, o.blendFeather);
    if (o.blendFovSet) {
        if (!(o.blendFov > 90.0) || o.blendFov > P.blendParams.lensFovDeg) {
            std::fprintf(stderr, "error: --blend-fov must be above 90 and at most --lens-fov (%.2f)\n",
                         P.blendParams.lensFovDeg);
            return kExitUsage;
        }
        renderBlend = P.blendParams;
        renderBlend.lensFovDeg = o.blendFov;
        renderBlend.featherDeg = o.blendFeather;
    }
    log::debug("render blend: FOV {:.2f} deg, feather {:.2f} deg (analyses: {:.2f} / {:.2f})", renderBlend.lensFovDeg,
               renderBlend.featherDeg, P.blendParams.lensFovDeg, P.blendParams.featherDeg);
    render::RenderParamsBuilder builder;
    builder.rig(P.rig).color(P.color).blend(renderBlend, o.pipeline.blend);
    geom::VirtualCamera cam;
    geom::EquirectMap map;
    const std::string mode = o.mode;
    if (mode == "equirect" || mode == "equirect-polar") {
        map.layout = mode == "equirect-polar" ? geom::EquirectLayout::PolarAxis : geom::EquirectLayout::Standard;
        map.w = w;
        map.h = h;
        builder.equirect(map);
    } else if (mode == "reframe") {
        if (const int built = buildCamera(o, w, h, cam); built != kExitOk) {
            return built;
        }
        builder.camera(cam);
    } else {
        std::fprintf(stderr, "error: unknown --mode '%s'\n", log::safe(mode).c_str());
        return kExitUsage;
    }

    // ---- output sink and its writer thread --------------------------------------------
    // A dropped-frame clip is written at its nominal rate (its timeline's),
    // never at the average the decoder reports; a constant-rate clip keeps
    // the decoder's rate, which is the same number.
    FrameSink sink;
    const double sinkFps = timeline.identity() ? P.fps() : timeline.fps();
    // The copied audio starts at the first rendered frame's moment, from the
    // timeline's exact rational rate (timescale / nominal ticks; both 0 when
    // the track has no usable table, and then the rate the video is written at).
    const double audioStart = audioStartSecondsFor(first, timeline.timescale, timeline.nominalTicks, sinkFps);
    if (const int opened = sink.open(o, w, h, sinkFps, P.outputTransfer, color::hdrPeakNitsOf(P.color), multi,
                                     audioStart, P.renderer && P.renderer->supportsP010());
        opened != kExitOk) {
        return opened;
    }

    // ---- flow backend selection ------------------------------------------------------------
    render::FlowBackendKind parallaxBackend = render::FlowBackendKind::Auto;
    if (o.flowBackend == "auto") {
        parallaxBackend = render::FlowBackendKind::Auto;
    } else if (o.flowBackend == "classical") {
        parallaxBackend = render::FlowBackendKind::Classical;
    } else if (o.flowBackend == "neural") {
        parallaxBackend = render::FlowBackendKind::Neural;
    } else if (o.flowBackend == "cuda" || o.flowBackend == "classical-cuda") {
        parallaxBackend = render::FlowBackendKind::ClassicalCuda;
    } else if (o.flowBackend == "hip" || o.flowBackend == "classical-hip") {
        parallaxBackend = render::FlowBackendKind::ClassicalHip;
    } else {
        std::fprintf(stderr, "error: unknown --flow-backend '%s'\n", log::safe(o.flowBackend).c_str());
        return kExitUsage;
    }
    // Only a parallax render runs a flow solver, so only then is the choice
    // worth a line; a plain stitch would mislead with it.  Gate Auto strictly
    // by the active render backend so --device cuda never initialises HIP (or
    // vice versa) on hybrid laptops.
    if (o.parallax) {
        if (parallaxBackend != render::FlowBackendKind::Classical) {
#if defined(OSV_HAVE_CUDA)
            if ((parallaxBackend == render::FlowBackendKind::Auto && P.rendererName == "cuda") ||
                parallaxBackend == render::FlowBackendKind::ClassicalCuda) {
                (void)render::installCudaAnalyses();
            }
#endif
#if defined(OSV_HAVE_HIP)
            if ((parallaxBackend == render::FlowBackendKind::Auto && P.rendererName == "hip") ||
                parallaxBackend == render::FlowBackendKind::ClassicalHip) {
                (void)render::installHipAnalyses();
            }
#endif
        }
        logFlowBackendChoice(o.flowBackend);
    }

    // ---- main loop ------------------------------------------------------------------------
    const auto t0 = std::chrono::steady_clock::now();
    int exitCode = kExitOk;
    std::vector<float> seamTable;
    // [WP-M] The one correction field (render/MeshWarp.h), as the plug-ins
    // build a bucket's: the mesh solved on each analysed frame with its seam
    // table lifted in as the prior and the previous analysed frame's field
    // ALONE as its temporal prior - the importer's rule, so this command's
    // A/B shows the picture a user gets there.
    render::ParallaxWarpGrid appliedGrid;  // the field as it renders
    bool haveWarp = false;
    render::ParallaxWarpGrid meshAlone;    // the last analysed frame's field alone (the next one's prior)
    bool haveAlone = false;
    const std::vector<float> noSeamShift;  // the kernel's 1-D shift under the mesh: nothing
    render::BlendSeam blendSeam;  // the carved seam in force (--seam-carve)
    // [WP-PHOTO] --photo: the parameters, the per-clip field history (EMA,
    // cross-fade, the rim median over the run of buckets - exactly the
    // importer's) and the global gain in force, which a full field replaces
    // and a refusal restores.
    render::PhotoSeamParams photoParams;
    if (o.photo == "rim") {
        photoParams.mode = render::PhotoSeamMode::RimOnly;
    } else if (o.photo == "full") {
        photoParams.mode = render::PhotoSeamMode::RimAndGain;
    } else if (o.photo == "off") {
        photoParams.mode = render::PhotoSeamMode::Off;
    } else {
        std::fprintf(stderr, "error: unknown --photo '%s' (off|rim|full)\n", log::safe(o.photo).c_str());
        return kExitUsage;
    }
    if (!(o.photoStrength >= 0.0 && o.photoStrength <= 1.0) || !(o.photoDecay >= 0.0 && o.photoDecay <= 90.0)) {
        std::fprintf(stderr, "error: --photo-strength must be within 0..1 and --photo-decay within 0..90\n");
        return kExitUsage;
    }
    photoParams.strength = o.photoStrength;
    photoParams.decayDeg = o.photoDecay;
    // [WP-VIGNETTE] --shading / --shading-strength.
    render::LensShadingParams shadingParams;
    if (o.shading == "auto") {
        shadingParams.mode = render::LensShadingMode::Auto;
    } else if (o.shading == "off") {
        shadingParams.mode = render::LensShadingMode::Off;
    } else {
        std::fprintf(stderr, "error: unknown --shading '%s' (off|auto)\n", log::safe(o.shading).c_str());
        return kExitUsage;
    }
    if (!(o.shadingStrength >= 0.0 && o.shadingStrength <= 1.0)) {
        std::fprintf(stderr, "error: --shading-strength must be within 0..1\n");
        return kExitUsage;
    }
    shadingParams.strength = o.shadingStrength;
    // ---- Scene Light: the night profile for this pipeline's own analyses ---------------
    // Night shortens the gain field's decay to 6 deg (chroma 3, full inside
    // the overlap) and clamps it at 0.75 stop (overriding --photo-decay),
    // turns the lens shading correction off and leaves --gain's exposure
    // match out on every frame, the field-refused fallback included -
    // exactly the plug-ins' night profile.
    render::SceneLight scene = render::SceneLight::Day;
    if (o.sceneLight == "night") {
        scene = render::SceneLight::Night;
    } else if (o.sceneLight == "auto") {
        const render::SceneLightVerdict verdict = classicSceneLight(P, o);
        scene = verdict.light;
        log::info("--scene-light auto: {} ({}; {})", render::sceneLightName(scene), verdict.reason,
                  render::sceneLightEvidence(verdict));
    } else if (!o.sceneLight.empty() && o.sceneLight != "day") {
        std::fprintf(stderr, "error: unknown --scene-light '%s' (auto|day|night)\n", log::safe(o.sceneLight).c_str());
        return kExitUsage;
    }
    const bool night = scene == render::SceneLight::Night;
    if (night) {
        render::applyNightPhotoProfile(photoParams);
        render::applyNightShadingProfile(shadingParams);
    }
    render::LensShadingHistory shadingHistory;
    // [WP-SEAMTOOLS] The ranges the Source Settings sliders offer.
    const render::SeamTools& tools = o.seamTools;
    const auto inRange = [](double v, double lo, double hi) { return std::isfinite(v) && v >= lo && v <= hi; };
    if (!inRange(tools.seamBlendDeg, render::kMinSeamBlendDeg, render::kMaxSeamBlendDeg) ||
        !inRange(tools.parallaxBlendDeg, 0.0, render::kMaxParallaxBlendDeg) ||
        !inRange(tools.smoothingDeg, 0.0, render::kMaxSeamSmoothingDeg) ||
        !inRange(tools.nearOffsetDeg, -render::kMaxSeamOffsetDeg, render::kMaxSeamOffsetDeg) ||
        !inRange(tools.farOffsetDeg, -render::kMaxSeamOffsetDeg, render::kMaxSeamOffsetDeg)) {
        std::fprintf(stderr, "error: --seam-blend 0.2..8, --parallax-blend 0..4, --seam-smoothing 0..8 and "
                             "--near-offset / --far-offset -3..3 degrees\n");
        return kExitUsage;
    }
    render::SeamCarveParams carveParams;
    render::applySeamBlendWidths(tools, carveParams);
    render::PhotoSeamHistory photoHistory;
    Vec3d globalGain[2] = {Vec3d{1, 1, 1}, Vec3d{1, 1, 1}};
    bool haveBlendSeam = false;
    // [VFR] The picture a held timeline frame repeats: kept only while the
    // NEXT timeline frame shows the same sample, so a constant-rate clip
    // never copies a frame.
    const bool useP010 = sink.isP010() && P.renderer->supportsP010();
    const bool useRgb48 = !useP010 && sink.isVideo() && P.renderer->supportsRgb48();
    const bool usePacked = useP010 || useRgb48;
    std::optional<render::ImageRGBAf> held;
    std::optional<std::vector<std::uint8_t>> heldRgb48;
    std::uint32_t heldSample = 0;
    const auto reportProgress = [&](std::uint32_t tf) {
        if ((tf - first) % 10 == 9 || tf == last) {
            const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            const double done = static_cast<double>(tf - first + 1);
            std::fprintf(stderr, "  %u/%u frames  %.1f fps  (%s)\n", tf - first + 1, last - first + 1,
                         sec > 0 ? done / sec : 0.0, P.rendererName.c_str());
        }
    };
    for (std::uint32_t tf = first; tf <= last && !sink.failed(); ++tf) {
        // `tf` is the timeline frame, `f` the sample it shows (the same index
        // on a constant-rate clip); everything below works on the sample.
        const std::uint32_t f = timeline.identity() ? tf : timeline.sampleFor(tf);
        const bool nextHolds = !timeline.identity() && tf < last && timeline.sampleFor(tf + 1u) == f;
        if (usePacked && heldRgb48 && heldSample == f) {
            render::Rgb48Buffer copy = sink.acquireRgb48();
            copy.resizeHost(heldRgb48->size());
            std::memcpy(copy.data(), heldRgb48->data(), heldRgb48->size());
            if (useP010) {
                sink.pushP010(tf, std::move(copy));
            } else {
                sink.pushRgb48(tf, std::move(copy));
            }
            if (!nextHolds) {
                heldRgb48.reset();
            }
            reportProgress(tf);
            continue;
        }
        if (held && heldSample == f) {
            // A frame the camera dropped: the previous picture again, no
            // decode and no analysis.
            render::ImageRGBAf copy = sink.acquireImage();
            copy = *held;
            sink.push(tf, std::move(copy));
            if (!nextHolds) {
                held.reset();
            }
            reportProgress(tf);
            continue;
        }
        held.reset();
        heldRgb48.reset();
        auto pair = P.reader->read(f);
        if (!pair.ok()) {
            std::fprintf(stderr, "error: frame %u: %s\n", tf, log::safe(pair.error().toString()).c_str());
            exitCode = kExitRuntime;
            break;
        }
        // Optional per-frame analysis (every seamInterval frames).
        const bool analyse = (o.seamSearch || o.gain || o.parallax || o.seamCarve) &&
                             ((tf - first) % static_cast<std::uint32_t>(std::max(1, o.seamInterval)) == 0);
        // The seam table first: with Parallax Grid on it is the mesh's prior
        // (its lift) and the field the refined flow's bands are rendered
        // through; with it off, the correction itself.
        if (analyse && o.seamSearch) {
            render::SeamSearchParams sp;
            auto profile = render::searchSeam(P.rig, pair.value(), P.blendParams, sp, *P.pool);
            if (profile.ok()) {
                render::SeamProfile& p = profile.value();
                log::debug("frame {}: seam meanNcc {:.3f}, accepted {}", f, p.meanNcc, p.acceptedColumns);
                seamTable = std::move(p.shiftDeg);
            } else {
                log::warn("frame {}: seam search failed: {}", f, profile.error().message);
            }
        }
        // [WP-M] The mesh field: ONE correction (alignment to the flow,
        // straight lines kept straight, shape, the table as its prior, the
        // previous analysed frame as its temporal prior) - it replaces the
        // 0.5.1 composition of the flow grid, the table under it and the
        // per-column guard, whose switches between two fields bent every
        // straight line crossing the seam band.  With nothing to measure the
        // field is the table's lift: one field either way.
        if (analyse && o.parallax) {
            render::MeshWarpParams mp;
            mp.parallax.backend = parallaxBackend;
            const std::vector<float>* table = (o.seamSearch && !seamTable.empty()) ? &seamTable : nullptr;
            const auto tWarp0 = std::chrono::steady_clock::now();
            auto mesh = render::buildMeshWarp(P.rig, pair.value(), P.blendParams, mp, table, true,
                                              haveAlone ? &meshAlone : nullptr, *P.pool, nullptr, true);
            const double warpMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tWarp0).count();
            if (mesh.ok()) {
                render::MeshWarpResult& m = mesh.value();
                if (m.alone) {
                    meshAlone = std::move(*m.alone);
                    haveAlone = true;
                }
                appliedGrid = std::move(m.grid);
                haveWarp = true;
                log::info("frame {}: mesh in {:.0f} ms: {}", f, warpMs, m.report.summary());
            } else {
                haveWarp = false;
                log::warn("frame {}: mesh correction failed ({}){}", f, log::safe(mesh.error().message),
                          o.seamSearch ? "; using the seam table" : "; rendering without it");
            }
        }
        const bool useWarp = o.parallax && haveWarp;

        // [WP-VIGNETTE] The lens shading correction for this frame, FIRST:
        // the photometric field and the exposure match below are measured
        // on the corrected lenses, as the importer does.  One measurement
        // per bucket, then the bucket's model cross-faded from the previous.
        std::shared_ptr<const render::LensShadingModel> shadingFrame;
        if (shadingParams.mode != render::LensShadingMode::Off) {
            const std::uint32_t bucket = render::parallaxBucket(f);
            if (!shadingHistory.measured(bucket)) {
                auto model = render::measureLensShading(P.rig, pair.value(), P.blendParams, shadingParams, *P.pool);
                if (model.ok()) {
                    const render::LensShadingModel& m = model.value();
                    log::info("frame {}: lens shading in {:.1f} ms (bands {:.1f}); slave: {} sky columns, {} "
                              "sectors, peak {:+.4f} ({:+.3f} stop at {:.1f} deg); master: {} sky columns, {} "
                              "sectors, peak {:+.4f} ({:+.3f} stop at {:.1f} deg)",
                              f, m.bandMs + m.statsMs, m.bandMs, m.lens[0].skyColumns, m.lens[0].measuredSectors,
                              m.lens[0].peakAmount, m.lens[0].peakStops, m.lens[0].peakThetaDeg,
                              m.lens[1].skyColumns, m.lens[1].measuredSectors, m.lens[1].peakAmount,
                              m.lens[1].peakStops, m.lens[1].peakThetaDeg);
                    shadingHistory.store(bucket, std::make_shared<const render::LensShadingModel>(std::move(model).value()),
                                         shadingParams);
                } else {
                    log::warn("frame {}: lens shading refused ({}); rendering without it", f,
                              log::safe(model.error().message));
                    shadingHistory.store(bucket, nullptr, shadingParams);
                }
            }
            shadingFrame = shadingHistory.modelFor(f, shadingParams);
        }
        const render::LensShadingModel* shadingNow =
            (shadingFrame && shadingFrame->active()) ? shadingFrame.get() : nullptr;

        // [WP-PHOTO] The photometric seam field for this frame, chosen BEFORE
        // the carve like the importer does: its usable rim is the carved
        // seam's Rim cost (SeamPenaltySlot::Rim), in force on this thread
        // for the rest of the frame's analyses.  One measurement per bucket
        // (the analysis blend, never the inset render blend), then the
        // bucket's field cross-faded from the previous one.
        std::shared_ptr<const render::PhotoSeamField> photoFrame;
        if (photoParams.mode != render::PhotoSeamMode::Off) {
            const std::uint32_t bucket = render::parallaxBucket(f);
            if (!photoHistory.measured(bucket)) {
                auto field =
                    render::measurePhotoSeam(P.rig, pair.value(), P.blendParams, photoParams, *P.pool, shadingNow);
                if (field.ok()) {
                    const render::PhotoSeamField& pf = field.value();
                    log::info("frame {}: photometric seam field in {:.1f} ms (bands {:.1f}), trusted {:.1f}%, usable "
                              "rim {:.2f} / {:.2f} deg, median gain {:+.3f} / {:+.3f} / {:+.3f} stops",
                              f, pf.bandMs + pf.statsMs, pf.bandMs,
                              100.0 * static_cast<double>(pf.trustedPixels) / static_cast<double>(pf.bandPixels),
                              pf.rimMedianDeg[0], pf.rimMedianDeg[1], pf.medianLog2Gain[0], pf.medianLog2Gain[1],
                              pf.medianLog2Gain[2]);
                    photoHistory.store(bucket, std::make_shared<const render::PhotoSeamField>(std::move(field).value()),
                                       photoParams);
                } else {
                    log::warn("frame {}: photometric seam field refused ({}); keeping the inset and the global gain",
                              f, log::safe(field.error().message));
                    photoHistory.store(bucket, nullptr, photoParams);
                }
            }
            photoFrame = photoHistory.fieldFor(f, photoParams);
        }
        if (photoFrame) {
            render::installPhotoRimPenaltyHook();
        }
        const render::PhotoRimPenaltyScope photoRimScope(photoFrame ? &P.rig : nullptr, photoFrame);

        // The carved seam, through whichever correction is in force this
        // frame, steered by the previous one (frames render in order here).
        if (analyse && o.seamCarve) {
            render::WarpGridView warpView;
            render::SeamCorrection correction;
            if (useWarp) {
                // The correction on screen: the mesh field, the whole of it.
                warpView = render::warpGridView(appliedGrid);
                correction.warp = &warpView;
            } else if (o.seamSearch && !seamTable.empty()) {
                correction.seamShiftDeg = &seamTable;
            }
            auto carved = render::carveSeam(P.rig, pair.value(), P.blendParams, render::ParallaxWarpParams{}.band,
                                            correction, carveParams, haveBlendSeam ? &blendSeam : nullptr, *P.pool);
            if (carved.ok()) {
                blendSeam = std::move(carved).value();
                haveBlendSeam = true;
                log::info("frame {}: seam carved in {:.1f} ms, latitude mean {:+.2f} / max {:.2f} deg, feather {:.2f} "
                          "deg mean, {} narrow / {} forced columns",
                          f, blendSeam.carveMs, blendSeam.meanLatDeg, blendSeam.maxAbsLatDeg,
                          blendSeam.meanHalfWidthDeg, blendSeam.narrowColumns, blendSeam.forcedColumns);
            } else {
                log::warn("frame {}: seam carve failed ({}); using the feather blend", f,
                          log::safe(carved.error().message));
            }
        }
        // Scene Light: no exposure match at night (globalGain stays identity).
        if (analyse && o.gain && !night) {
            render::BandParams band;
            auto g = render::estimateGain(P.rig, pair.value(), P.blendParams, band, *P.pool, shadingNow);
            if (g.ok()) {
                globalGain[0] = g.value().gain[0];  // [WP-PHOTO] remembered for frames a field overrides
                globalGain[1] = g.value().gain[1];
            }
        }
        builder.gain(globalGain[0], globalGain[1]);
        // [WP-PHOTO] Applied, the field's rim replaces the inset and - in full
        // mode - its gain the global one.
        builder.clearPhoto();
        builder.blend(renderBlend, o.pipeline.blend);
        if (photoFrame) {
            builder.photo(*photoFrame, photoParams);
            builder.blend(P.blendParams, o.pipeline.blend);
            if (photoParams.mode == render::PhotoSeamMode::RimAndGain) {
                builder.gain(Vec3d{1, 1, 1}, Vec3d{1, 1, 1});
            }
        }
        // The builder persists across frames, so both corrections are set
        // explicitly every frame: the mesh field with no 1-D shift under it,
        // or the table alone.
        if (useWarp) {
            builder.warp(appliedGrid.uv, appliedGrid.w, appliedGrid.h, appliedGrid.latMinRad, appliedGrid.latMaxRad);
            builder.seam(noSeamShift);
        } else {
            builder.clearWarp();
            if (o.seamSearch) {
                builder.seam(seamTable);
            }
        }
        if (o.seamCarve && haveBlendSeam) {
            render::applyBlendSeam(builder, blendSeam);
            // [WP-SEAMTOOLS] Near / Far Offset into the warp grid in force,
            // Seam Smoothing on the seam - both no-ops at their defaults.
            if (tools.offsetOn()) {
                auto shifted = render::seamOffsetGrid(useWarp ? &appliedGrid : nullptr, blendSeam, tools.nearOffsetDeg,
                                                      tools.farOffsetDeg);
                if (shifted.ok()) {
                    const render::ParallaxWarpGrid& g = shifted.value();
                    builder.warp(g.uv, g.w, g.h, g.latMinRad, g.latMaxRad);
                } else {
                    log::warn("frame {}: seam offset refused ({})", f, log::safe(shifted.error().message));
                }
            }
            if (tools.smoothingOn()) {
                builder.seamSmooth(tools.smoothingDeg, o.seamLowSigma);
            } else {
                builder.clearSeamSmooth();
            }
        } else {
            builder.clearBlendSeam();
            builder.clearSeamSmooth();  // [WP-SEAMTOOLS]
        }
        // [WP-VIGNETTE] set explicitly every frame (the builder persists).
        if (shadingNow) {
            builder.shading(*shadingNow, shadingParams.strength);
        } else {
            builder.clearShading();
        }
        builder.stabilization(P.stabilizationFor(f));

        auto job = builder.build(pair.value());
        if (!job.ok()) {
            std::fprintf(stderr, "error: %s\n", log::safe(job.error().toString()).c_str());
            exitCode = kExitRuntime;
            break;
        }
        if (usePacked) {
            render::Rgb48Buffer rgb48 = sink.acquireRgb48();
            const Status st = useP010 ? P.renderer->renderIntoP010(job.value(), rgb48)
                                      : P.renderer->renderIntoRgb48(job.value(), rgb48);
            if (!st.ok()) {
                sink.recycleRgb48(std::move(rgb48));
                std::fprintf(stderr, "error: frame %u: %s\n", tf, log::safe(st.error().toString()).c_str());
                exitCode = kExitRuntime;
                break;
            }
            if (nextHolds) {
                heldRgb48.emplace(rgb48.data(), rgb48.data() + rgb48.size());
                heldSample = f;
            }
            if (useP010) {
                sink.pushP010(tf, std::move(rgb48));
            } else {
                sink.pushRgb48(tf, std::move(rgb48));
            }
        } else {
            render::ImageRGBAf img = sink.acquireImage();
            const Status st = P.renderer->renderInto(job.value(), img);
            if (!st.ok()) {
                sink.recycleImage(std::move(img));
                std::fprintf(stderr, "error: frame %u: %s\n", tf, log::safe(st.error().toString()).c_str());
                exitCode = kExitRuntime;
                break;
            }
            // [VFR] The next timeline frame repeats this picture: keep a copy.
            if (nextHolds) {
                held = img;
                heldSample = f;
            }
            sink.push(tf, std::move(img));
        }
        reportProgress(tf);
    }
    return sink.finish(exitCode);
}

// ===========================================================================
//  --engine plugin: the plug-ins' clip engine
// ===========================================================================

/// The engine's log lines on osvtool's console (PluginLog::setMirror): the
/// clip engine logs through the plug-ins' logger, which osvtool never points
/// at a file, so nothing it does lands in the plug-ins' own log files.
///
/// The engine's Debug and Trace lines reach this mirror only when
/// OSV_PLUGIN_LOG_LEVEL asked for them (the plug-ins' logger filters first),
/// and a sub-command runs before osvtool's own -v takes effect - so they are
/// printed at info, marked, rather than dropped: the per-bucket mesh lines
/// (matches, lines, residuals, ms) are what that variable is set for.
void mirrorEngineLog(premiere::PluginLog::Level level, std::string_view text) noexcept {
    try {
        const std::string line = log::safe(text);
        switch (level) {
        case premiere::PluginLog::Level::Trace:
        case premiere::PluginLog::Level::Debug: log::info("engine (debug): {}", line); break;
        case premiere::PluginLog::Level::Info: log::info("engine: {}", line); break;
        case premiere::PluginLog::Level::Warn: log::warn("engine: {}", line); break;
        case premiere::PluginLog::Level::Error: log::error("engine: {}", line); break;
        case premiere::PluginLog::Level::Off:
        default: break;
        }
    } catch (...) {
        // A console line is never worth an exception into the engine.
    }
}

/// Installs the mirror for one render and takes it down again, whatever path
/// the render leaves by.
struct EngineLogScope {
    EngineLogScope() noexcept { premiere::PluginLog::setMirror(&mirrorEngineLog); }
    ~EngineLogScope() { premiere::PluginLog::setMirror(nullptr); }
    EngineLogScope(const EngineLogScope&) = delete;
    EngineLogScope& operator=(const EngineLogScope&) = delete;
};

/// Index of `token` in `tokens`, or -1.
template <std::size_t N>
[[nodiscard]] int tokenIndex(const char* const (&tokens)[N], std::string_view token) noexcept {
    for (std::size_t i = 0; i < N; ++i) {
        if (token == tokens[i]) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// "a | b | c" for an error message.
template <std::size_t N>
[[nodiscard]] std::string tokenList(const char* const (&tokens)[N]) {
    std::string out;
    for (std::size_t i = 0; i < N; ++i) {
        out += (i == 0 ? "" : " | ");
        out += tokens[i];
    }
    return out;
}

/// Options of the classic pipeline that the plug-ins' engine takes from the
/// clip itself (the geometry conventions, the calibrated lens FOV and blend)
/// or has no use for.  Given with --engine plugin they are an error, never
/// silently ignored: a render that looks different from what was asked for
/// is worse than one that does not start.  (--occlusion / --no-occlusion is
/// not among them: on the plug-in engine it is Source Settings Hide Mount.)
constexpr const char* kClassicOnlyOptions[] = {
    "--protector",   "--stitch-distance", "--crop-scale",   "--focal-source",   "--extrinsic-order",
    "--extrinsic-sense", "--lens-fov",    "--feather",      "--blend",
    "--attitude-convention", "--smooth-sigma", "--input-encoding", "--threads",
    "--blend-fov",   "--blend-feather",   "--photo-decay",  "--seam-low-sigma", "--seam-interval",
};

/// The plugin engine's own options, which the classic pipeline has no use for.
constexpr const char* kPluginOnlyOptions[] = {"--flare", "--parallax-grid", "--lens-align", "--lens-focal",
                                             "--purpose"};

/// The Source Settings a plugin-engine render uses: the built-in defaults of
/// a new clip - or, with --use-user-defaults, the ones saved in Premiere -
/// with every option given on the command line on top.  `colorGiven` says
/// whether --color was one of them (otherwise an SDR recording keeps the
/// Rec.709 output the engine starts it with).  kExitOk, or kExitUsage after
/// the message was printed.
int enginePrefs(const RenderOptions& o, const CLI::App& sub, premiere::PrefsBlob& out, bool& colorGiven) {
    namespace pr = osv::premiere;
    const auto given = [&sub](const char* name) { return sub.count(name) > 0; };
    const auto usage = [](const std::string& message) {
        std::fprintf(stderr, "error: %s\n", log::safe(message).c_str());
        return kExitUsage;
    };

    // ---- where the settings start -------------------------------------------------
    if (o.useUserDefaults) {
        const pr::UserDefaults user = pr::currentUserDefaults();
        out = user.prefs;
        if (user.fromFile) {
            log::info("--use-user-defaults: {} - {}", pr::userDefaultsPathForLog(user.path),
                      pr::userDefaultsSummary(user.prefs));
        } else {
            log::info("--use-user-defaults: no usable defaults file ({}); using the built-in Source Settings "
                      "defaults",
                      user.path.empty() ? std::string("no location") : pr::userDefaultsPathForLog(user.path));
        }
    } else {
        out = pr::PrefsBlob::defaults();
    }
    if (!out.isValid()) {
        out = pr::PrefsBlob::defaults();
    }

    // ---- colour ---------------------------------------------------------------------
    colorGiven = given("--color");
    if (colorGiven) {
        color::OutputTransfer transfer = color::OutputTransfer::PQ;
        if (!color::parseOutputTransfer(o.pipeline.color, transfer)) {
            return usage("unknown --color '" + o.pipeline.color + "' (pq | hlg | 709 | dlogm)");
        }
        switch (transfer) {
        case color::OutputTransfer::PQ: out.colorOutput = static_cast<std::uint8_t>(pr::PrefsColorOutput::PQ); break;
        case color::OutputTransfer::HLG: out.colorOutput = static_cast<std::uint8_t>(pr::PrefsColorOutput::HLG); break;
        case color::OutputTransfer::Rec709:
            out.colorOutput = static_cast<std::uint8_t>(pr::PrefsColorOutput::Rec709);
            break;
        case color::OutputTransfer::Passthrough:
            out.colorOutput = static_cast<std::uint8_t>(pr::PrefsColorOutput::DLogM);
            break;
        case color::OutputTransfer::Linear:
        default:
            return usage("--color linear is a research output of the classic pipeline; add --engine classic");
        }
    }
    if (given("--look")) {
        color::Look look = color::kDefaultLook;
        if (!color::parseLook(o.pipeline.look, look)) {
            return usage("unknown --look '" + o.pipeline.look + "' (dji | standard)");
        }
        out.look = static_cast<std::uint8_t>(look == color::Look::Standard ? pr::PrefsLook::Standard
                                                                             : pr::PrefsLook::DjiStudio);
    }
    if (given("--hdr-peak")) {
        float nits = 0.0f;
        const int index = color::parseHdrPeak(o.pipeline.hdrPeak, nits)
                              ? tokenIndex(kCliHdrPeak, std::to_string(std::lround(nits)))
                              : -1;
        if (index < 0) {
            return usage("unknown --hdr-peak '" + o.pipeline.hdrPeak + "' (" + tokenList(kCliHdrPeak) + ")");
        }
        out.hdrPeak = static_cast<std::uint8_t>(index);
    }
    if (given("--tone")) {
        color::HdrTone tone = color::kDefaultHdrTone;
        const int index =
            color::parseHdrTone(o.pipeline.tone, tone) ? tokenIndex(kCliHdrTone, color::hdrToneName(tone)) : -1;
        if (index < 0) {
            return usage("unknown --tone '" + o.pipeline.tone + "' (" + tokenList(kCliHdrTone) + ")");
        }
        out.hdrTone = static_cast<std::uint8_t>(index);
    }
    if (given("--fit")) {
        color::DlogMFit fit = color::kDefaultDlogMFit;
        const int index =
            color::parseDlogMFit(o.pipeline.fit, fit) ? tokenIndex(kCliFit, color::dlogMFitName(fit)) : -1;
        if (index < 0) {
            return usage("--fit '" + o.pipeline.fit + "' is not a Source Settings curve (" + tokenList(kCliFit) +
                         "); add --engine classic to render with it");
        }
        out.dlogmFit = static_cast<std::uint8_t>(index);
    }
    if (given("--exposure")) {
        if (!std::isfinite(o.pipeline.exposureStops) || o.pipeline.exposureStops < pr::PrefsBlob::kMinExposureStops ||
            o.pipeline.exposureStops > pr::PrefsBlob::kMaxExposureStops) {
            return usage("--exposure must be within -6..6 stops");
        }
        out.exposureStops = static_cast<float>(o.pipeline.exposureStops);
    }

    // ---- stabilisation, calibration, device -----------------------------------------------
    if (given("--stab")) {
        const int index = tokenIndex(kCliStab, o.pipeline.stab);
        if (index < 0) {
            return usage("unknown --stab '" + o.pipeline.stab + "' (" + tokenList(kCliStab) + ")");
        }
        out.stabilization = static_cast<std::uint8_t>(index);
    }
    if (given("--calib")) {
        const int index = tokenIndex(kCliCalib, o.pipeline.calib);
        if (index < 0) {
            return usage("unknown --calib '" + o.pipeline.calib + "' (" + tokenList(kCliCalib) + ")");
        }
        out.setCalibrationChoice(static_cast<pr::PrefsCalibrationChoice>(index));
    }
#if defined(OSV_HAVE_CUDA)
    render::CudaRenderer::setPreferredDevice(o.pipeline.gpu);
#endif
#if defined(OSV_HAVE_HIP)
    render::HipRenderer::setPreferredDevice(o.pipeline.gpu);
#endif
#if defined(OSV_HAVE_OPENCL)
    // Apply any explicit OpenCL device selector (`--cl-device` wins over `--gpu`).
    render::OpenClRenderer::setPreferredDevice(!o.pipeline.clDevice.empty() ? o.pipeline.clDevice : o.pipeline.gpu);
#endif
    if (given("--device")) {
        // Also accept `--device cuda:<index|name>`, `hip:<index|name>`, and `opencl:<index|name>`.
        std::string devToken = o.pipeline.device;
        if (devToken.size() > 5 && devToken.rfind("cuda:", 0) == 0) {
#if defined(OSV_HAVE_CUDA)
            if (!given("--gpu")) {
                render::CudaRenderer::setPreferredDevice(devToken.substr(5));
            }
#endif
            devToken = "cuda";
        } else if (devToken.size() > 4 && devToken.rfind("hip:", 0) == 0) {
#if defined(OSV_HAVE_HIP)
            if (!given("--gpu")) {
                render::HipRenderer::setPreferredDevice(devToken.substr(4));
            }
#endif
            devToken = "hip";
        } else if (devToken.size() > 7 && devToken.rfind("opencl:", 0) == 0) {
#if defined(OSV_HAVE_OPENCL)
            if (!given("--cl-device") && !given("--gpu")) {
                render::OpenClRenderer::setPreferredDevice(devToken.substr(7));
            }
#endif
            devToken = "opencl";
        }
        if (devToken == "hip") {
            // Handled via ImporterInstance::setRenderDeviceOverride("hip") in
            // runPluginEngine so PrefsBlob keeps its binary 4-entry enum.
            out.renderDevice = static_cast<std::uint8_t>(pr::PrefsRenderDevice::Auto);
        } else {
            const int index = tokenIndex(kCliDevice, devToken);
            if (index < 0) {
                return usage("unknown --device '" + o.pipeline.device + "' (" + tokenList(kCliDevice) + "|hip)");
            }
            out.renderDevice = static_cast<std::uint8_t>(index);
        }
    } else if (given("--cl-device")) {
        // An explicit `--cl-device` without `--device` selects the OpenCL backend.
        out.renderDevice = static_cast<std::uint8_t>(pr::PrefsRenderDevice::OpenCl);
    }

    // ---- the stitch -------------------------------------------------------------------------
    // "Seam search" is both halves of the seam in the plug-ins: the disparity
    // correction and the carved seam.  --seam-carve therefore turns it on (it
    // is on by default already); --no-seam-search turns both off.
    if (given("--seam-search")) {
        out.seamSearch = o.seamSearch ? 1 : 0;
    }
    if (given("--seam-carve") && o.seamCarve) {
        out.seamSearch = 1;
    }
    if (given("--gain")) {
        out.gainMatch = o.gain ? 1 : 0;
    }
    // Source Settings "Hide Mount": the same switch as the classic pipeline's
    // calibration occlusion polygon, so --no-occlusion renders a clip exactly
    // as Premiere does with Hide Mount Off, and --occlusion with On.  Not
    // given: the starting settings' choice (On for the built-in defaults).
    if (given("--occlusion")) {
        out.hideMount =
            static_cast<std::uint8_t>(o.pipeline.occlusionMask ? pr::PrefsHideMount::On : pr::PrefsHideMount::Off);
    }
    // --hide-mount names the Source Settings choice itself (Auto included)
    // and wins over --occlusion, as it does on the classic pipeline.
    if (given("--hide-mount")) {
        const int index = tokenIndex(kCliHideMount, o.pipeline.hideMount);
        if (index < 0) {
            return usage("unknown --hide-mount '" + o.pipeline.hideMount + "' (" + tokenList(kCliHideMount) + ")");
        }
        out.hideMount = static_cast<std::uint8_t>(index);
    }
    if (given("--parallax")) {
        out.parallax = static_cast<std::uint8_t>(o.parallax ? pr::PrefsParallax::On : pr::PrefsParallax::Off);
    }
    if (given("--flow-backend")) {
        const int index = tokenIndex(kCliFlow, o.flowBackend);
        if (index < 0) {
            return usage("unknown --flow-backend '" + o.flowBackend + "' (" + tokenList(kCliFlow) + ")");
        }
        out.flowBackend = static_cast<std::uint8_t>(index);
    }
    // The engine's own log says which solver each bucket used; this line says
    // up front what was asked for, so a render log proves it matched (or did
    // not match) the plug-ins' classical solver.  Off when the parallax warp
    // is off: no flow runs then.
    if (out.parallax != static_cast<std::uint8_t>(pr::PrefsParallax::Off)) {
        logFlowBackendChoice(given("--flow-backend") ? std::string_view(o.flowBackend) : std::string_view("auto"));
    }
    if (given("--photo")) {
        const int index = tokenIndex(kCliPhoto, o.photo);
        if (index < 0) {
            return usage("unknown --photo '" + o.photo + "' (" + tokenList(kCliPhoto) + ")");
        }
        out.photoSeam = static_cast<std::uint8_t>(index);
    }
    if (given("--photo-strength")) {
        if (!(o.photoStrength >= 0.0 && o.photoStrength <= 1.0)) {
            return usage("--photo-strength must be within 0..1");
        }
        out.setPhotoStrengthPercent(100.0 * o.photoStrength);
    }
    if (given("--shading")) {
        const int index = tokenIndex(kCliShading, o.shading);
        if (index < 0) {
            return usage("unknown --shading '" + o.shading + "' (" + tokenList(kCliShading) + ")");
        }
        out.lensShading = static_cast<std::uint8_t>(index);
    }
    if (given("--shading-strength")) {
        if (!(o.shadingStrength >= 0.0 && o.shadingStrength <= 1.0)) {
            return usage("--shading-strength must be within 0..1");
        }
        out.setShadingStrengthPercent(100.0 * o.shadingStrength);
    }
    // The seam tools, in the ranges the Source Settings sliders offer.
    const auto inRange = [](double v, double lo, double hi) { return std::isfinite(v) && v >= lo && v <= hi; };
    const render::SeamTools& tools = o.seamTools;
    if (given("--seam-blend")) {
        if (!inRange(tools.seamBlendDeg, render::kMinSeamBlendDeg, render::kMaxSeamBlendDeg)) {
            return usage("--seam-blend must be within 0.2..8 degrees");
        }
        out.setSeamBlendDeg(tools.seamBlendDeg);
    }
    if (given("--parallax-blend")) {
        if (!inRange(tools.parallaxBlendDeg, 0.0, render::kMaxParallaxBlendDeg)) {
            return usage("--parallax-blend must be within 0..4 degrees");
        }
        out.setParallaxBlendDeg(tools.parallaxBlendDeg);
    }
    if (given("--seam-smoothing")) {
        if (!inRange(tools.smoothingDeg, 0.0, render::kMaxSeamSmoothingDeg)) {
            return usage("--seam-smoothing must be within 0..8 degrees");
        }
        out.setSeamSmoothingDeg(tools.smoothingDeg);
    }
    if (given("--near-offset")) {
        if (!inRange(tools.nearOffsetDeg, -render::kMaxSeamOffsetDeg, render::kMaxSeamOffsetDeg)) {
            return usage("--near-offset must be within -3..3 degrees");
        }
        out.setNearOffsetDeg(tools.nearOffsetDeg);
    }
    if (given("--far-offset")) {
        if (!inRange(tools.farOffsetDeg, -render::kMaxSeamOffsetDeg, render::kMaxSeamOffsetDeg)) {
            return usage("--far-offset must be within -3..3 degrees");
        }
        out.setFarOffsetDeg(tools.farOffsetDeg);
    }

    // ---- what only the plugin engine has --------------------------------------------------
    if (given("--flare")) {
        out.flareRemoval = o.flare ? 1 : 0;
    }
    if (given("--parallax-grid")) {
        constexpr const char* kGrid[] = {"follows", "steady", "auto"};  // PrefsParallaxGrid order
        static_assert(std::size(kGrid) == static_cast<std::size_t>(pr::PrefsParallaxGrid::Count));
        const int index = tokenIndex(kGrid, o.parallaxGrid);
        if (index < 0) {
            return usage("unknown --parallax-grid '" + o.parallaxGrid + "' (" + tokenList(kGrid) + ")");
        }
        out.parallaxGrid = static_cast<std::uint8_t>(index);
    }
    if (given("--lens-align")) {
        constexpr const char* kAlign[] = {"off", "auto"};  // PrefsLensAlign order
        static_assert(std::size(kAlign) == static_cast<std::size_t>(pr::PrefsLensAlign::Count));
        const int index = tokenIndex(kAlign, o.lensAlign);
        if (index < 0) {
            return usage("unknown --lens-align '" + o.lensAlign + "' (" + tokenList(kAlign) + ")");
        }
        out.lensAlign = static_cast<std::uint8_t>(index);
    }
    if (given("--lens-focal")) {
        const int index = tokenIndex(kCliLensFocal, o.lensFocal);
        if (index < 0) {
            return usage("unknown --lens-focal '" + o.lensFocal + "' (" + tokenList(kCliLensFocal) + ")");
        }
        out.lensFocal = static_cast<std::uint8_t>(index);
    }
    if (given("--scene-light")) {
        const int index = tokenIndex(kCliSceneLight, o.sceneLight);
        if (index < 0) {
            return usage("unknown --scene-light '" + o.sceneLight + "' (" + tokenList(kCliSceneLight) + ")");
        }
        out.sceneLight = static_cast<std::uint8_t>(index);
    }
    out.sanitise();
    return kExitOk;
}

/// OSV output transfer of a Source Settings colour output.
[[nodiscard]] color::OutputTransfer transferOf(premiere::PrefsColorOutput output) noexcept {
    switch (output) {
    case premiere::PrefsColorOutput::HLG: return color::OutputTransfer::HLG;
    case premiere::PrefsColorOutput::Rec709: return color::OutputTransfer::Rec709;
    case premiere::PrefsColorOutput::DLogM: return color::OutputTransfer::Passthrough;
    case premiere::PrefsColorOutput::PQ:
    case premiere::PrefsColorOutput::Count:
    default: return color::OutputTransfer::PQ;
    }
}

/// Render with the plug-ins' clip engine: every frame exactly as Premiere
/// (or Resolve) renders it for a new clip with these Source Settings.
int runEngineRender(const RenderOptions& o, const CLI::App& sub) {
    namespace pr = osv::premiere;
    const EngineLogScope logScope;

    // ---- what the plugin engine takes and what it does not ------------------------------
    for (const char* name : kClassicOnlyOptions) {
        if (sub.count(name) > 0) {
            std::fprintf(stderr,
                         "error: %s belongs to the classic pipeline; add --engine classic to use it (the default "
                         "engine is the plug-ins' own, which takes this from the clip)\n",
                         name);
            return kExitUsage;
        }
    }
    if (o.mode != "equirect" && o.mode != "reframe") {
        std::fprintf(stderr, "error: --mode %s needs --engine classic (the plug-ins render equirect and reframe)\n",
                     log::safe(o.mode).c_str());
        return kExitUsage;
    }

    // ---- the Source Settings ------------------------------------------------------------------
    pr::PrefsBlob prefs = pr::PrefsBlob::defaults();
    bool colorGiven = false;
    if (const int built = enginePrefs(o, sub, prefs, colorGiven); built != kExitOk) {
        return built;
    }

    // ---- the clip -------------------------------------------------------------------------------
    // Opened exactly as the plug-ins open a NEW clip: seeded with its starting
    // settings before open() (which builds the lens rig from the calibration
    // in force), then handed the settings to render with.  Its own starting
    // point decides the one thing the command line may leave to it: an SDR
    // recording keeps the Rec.709 output it starts with unless --color says
    // otherwise.
    // Fail fast on explicit --device cuda / --device hip before opening the
    // clip or touching any other GPU backend (prevents hybrid-laptop fallback
    // onto an AMD iGPU HIP context when --device cuda is requested).
    std::string explicitDevice;
    if (sub.count("--device") > 0) {
        explicitDevice = o.pipeline.device;
        std::transform(explicitDevice.begin(), explicitDevice.end(), explicitDevice.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (explicitDevice.rfind("cuda:", 0) == 0) {
            explicitDevice = "cuda";
        } else if (explicitDevice.rfind("hip:", 0) == 0) {
            explicitDevice = "hip";
        } else if (explicitDevice.rfind("opencl:", 0) == 0) {
            explicitDevice = "opencl";
        }
        if (explicitDevice == "cuda") {
#if defined(OSV_HAVE_CUDA)
            std::string reason;
            if (!render::CudaRenderer::available(&reason)) {
                std::fprintf(stderr,
                             "error: --device cuda requested, but CUDA is unavailable (%s); refusing to fall back to "
                             "another GPU backend\n",
                             log::safe(reason).c_str());
                return kExitRuntime;
            }
            if (const std::string gpuSel = render::CudaRenderer::preferredDevice(); !gpuSel.empty()) {
                auto resolved = render::CudaRenderer::resolveDeviceSelector(gpuSel);
                if (!resolved.ok()) {
                    std::fprintf(stderr, "error: %s\n", log::safe(resolved.error().message).c_str());
                    return kExitUsage;
                }
            }
#else
            std::fprintf(stderr,
                         "error: --device cuda requested, but this build has no CUDA backend (OSV_ENABLE_CUDA=OFF); "
                         "refusing to fall back to HIP/OpenCL\n");
            return kExitRuntime;
#endif
        } else if (explicitDevice == "hip") {
#if defined(OSV_HAVE_HIP)
            std::string reason;
            if (!render::HipRenderer::available(&reason)) {
                std::fprintf(stderr,
                             "error: --device hip requested, but AMD HIP is unavailable (%s); refusing to fall back "
                             "to another GPU backend\n",
                             log::safe(reason).c_str());
                return kExitRuntime;
            }
            if (const std::string gpuSel = render::HipRenderer::preferredDevice(); !gpuSel.empty()) {
                auto resolved = render::HipRenderer::resolveDeviceSelector(gpuSel);
                if (!resolved.ok()) {
                    std::fprintf(stderr, "error: %s\n", log::safe(resolved.error().message).c_str());
                    return kExitUsage;
                }
            }
#else
            std::fprintf(stderr,
                         "error: --device hip requested, but this build has no AMD HIP backend (OSV_ENABLE_HIP=OFF); "
                         "refusing to fall back to CUDA/OpenCL\n");
            return kExitRuntime;
#endif
        }
    }

    std::optional<video::HwAccel> explicitHw;
    if (sub.count("--hw") > 0) {
        explicitHw = video::parseHwAccel(o.pipeline.hw);
        if (!explicitHw.has_value()) {
            std::fprintf(stderr, "error: unknown --hw '%s' (none|d3d11va|cuda|auto)\n",
                         log::safe(o.pipeline.hw).c_str());
            return kExitUsage;
        }
    }

    auto clip = std::make_unique<pr::ImporterInstance>(o.pipeline.input);
    clip->setEngineOwned(true);
    if (explicitDevice == "cuda" || explicitDevice == "hip") {
        clip->setRenderDeviceOverride(explicitDevice);
    }
    if (explicitHw.has_value()) {
        clip->setHwDecodeOverride(explicitHw);
    }
    clip->seedStartingPrefs(prefs, std::string());
    const Status opened = clip->open();
    if (!opened.ok()) {
        std::fprintf(stderr, "error: %s\n", log::safe(opened.error().toString()).c_str());
        return opened.error().code == ErrorCode::Io || opened.error().code == ErrorCode::Malformed ? kExitInput
                                                                                                    : kExitRuntime;
    }
    pr::PrefsBlob settings = clip->prefs();
    if (colorGiven) {
        settings.colorOutput = prefs.colorOutput;
    }
    clip->applyPrefs(&settings, pr::PrefsBlob::kSize);
    // [VFR] Frames are counted on the clip's own TIMELINE, as the plug-ins
    // present it: the sample list of a constant-rate clip, and for one that
    // dropped frames its nominal-rate conform with the previous picture held
    // over each gap - so --all into an .mp4 with the source audio stays in
    // step with the sound.  `osvtool extract --frame` addresses samples.
    const std::uint32_t timelineFrames = clip->ownTimelineFrameCount();
    if (clip->ownTimeline().identity()) {
        log::info("engine: plug-in clip engine, {} frames at {:.3f} fps", clip->frameCount(), clip->fps());
    } else {
        log::info("engine: plug-in clip engine, {} timeline frames at {:.3f} fps ({} samples; the camera dropped "
                  "frames, {} of them hold the previous picture)",
                  timelineFrames, clip->fps(), clip->frameCount(), clip->ownTimeline().heldFrames);
    }

    // ---- frames -----------------------------------------------------------------------------------
    std::uint32_t first = 0, last = 0;
    if (const int selected = selectFrames(o, timelineFrames, first, last); selected != kExitOk) {
        return selected;
    }
    const bool multi = last > first;

    // ---- output geometry ------------------------------------------------------------------------
    // An equirect without --size is the Source Settings Output Size (Native,
    // 3840 x 1920, 2560 x 1280 or 1920 x 960), as Premiere sizes it.
    pr::OutputGeometry geometry;
    if (o.mode == "equirect" && sub.count("--size") == 0) {
        geometry = clip->geometryFor(settings);
    } else {
        int w = 0, h = 0;
        if (!parseSize(o.size, w, h)) {
            std::fprintf(stderr, "error: --size must be WxH\n");
            return kExitUsage;
        }
        geometry.width = w;
        geometry.height = h;
        if (o.mode == "reframe") {
            geom::VirtualCamera cam;
            if (const int built = buildCamera(o, w, h, cam); built != kExitOk) {
                return built;
            }
            geometry.view = cam;
        }
    }
    if (!geometry.valid()) {
        std::fprintf(stderr, "error: no usable output size for this clip\n");
        return kExitUsage;
    }

    // ---- output sink ------------------------------------------------------------------------------
    const OsvColorParams frameColor = clip->colorParams();
    const color::OutputTransfer transfer = transferOf(settings.color());
    FrameSink sink;
    // The copied audio starts at the first rendered frame's moment on the
    // clip's own timeline, from its exact rational rate - the one clip->fps()
    // divides out, which on a clip that dropped frames is its nominal rate.
    const double audioStart =
        audioStartSecondsFor(first, clip->rateNumerator(), clip->rateDenominator(), clip->fps());
    bool preferP010 = false;
    int directCudaDevice = -1;
    {
        std::lock_guard<std::mutex> lock(clip->lock());
        preferP010 = clip->rendererSupportsP010();
    }
#if defined(OSV_HAVE_CUDA)
    if (preferP010 && clip->rendererName() == "cuda") {
        directCudaDevice = render::CudaRenderer::preferredDeviceIndex();
    }
#endif
    if (const int sinkOpened = sink.open(o, geometry.width, geometry.height, clip->fps(), transfer,
                                         color::hdrPeakNitsOf(frameColor), multi, audioStart, preferP010,
                                         directCudaDevice, static_cast<int>(clip->rateNumerator()),
                                         static_cast<int>(clip->rateDenominator()));
        sinkOpened != kExitOk) {
        return sinkOpened;
    }

    // ---- the request kind ---------------------------------------------------------------------------
    // [WP-M] exact: as for a Premiere export or a parked frame, every analysis
    // a frame needs is made before it is drawn.  interactive / playback: as
    // Premiere's playback asks, never waiting for an analysis (see --purpose).
    const bool interactivePass = o.purpose == "interactive";
    const bool playbackCheck = o.purpose == "playback";
    // play: the first frame parked (Exact, as Premiere renders the frame the
    // playhead rests on), every later frame Interactive and written as it
    // came back - the pictures a viewer sees during playback, non-final
    // stand-ins included, which the playback check never writes.
    const bool playOnce = o.purpose == "play";
    if (!interactivePass && !playbackCheck && !playOnce && o.purpose != "exact") {
        std::fprintf(stderr, "error: unknown --purpose '%s' (exact | interactive | playback | play)\n",
                     log::safe(o.purpose).c_str());
        return kExitUsage;
    }

    // One render of timeline frame `f` with `purpose`, copied out of the
    // engine's frame cache under the clip's lock (the next render reuses it);
    // `final` receives whether the engine rendered the frame's final pixels.
    // `fresh` drops the engine's one-frame cache first (a re-ask of a frame
    // that came back non-final must be built again, not served from it).
    const auto renderOne = [&](std::uint32_t f, pr::RenderPurpose purpose, render::ImageRGBAf* out, bool& final,
                               bool fresh = false) -> bool {
        // [VFR] The sample timeline frame `f` shows (the same index on a
        // constant-rate clip).  A held frame asks for the sample it repeats,
        // which the engine's last-frame cache serves without a decode.
        const std::uint32_t sample = clip->ownSourceFrameFor(f);
        std::lock_guard<std::mutex> lock(clip->lock());
        if (fresh) {
            clip->dropRenderedFrame();
        }
        auto rendered = clip->renderFrame(sample, geometry, false, purpose);
        if (!rendered.ok() || rendered.value() == nullptr) {
            if (sample == f) {
                std::fprintf(stderr, "error: frame %u: %s\n", f,
                             rendered.ok() ? "no image" : log::safe(rendered.error().toString()).c_str());
            } else {
                std::fprintf(stderr, "error: frame %u (sample %u): %s\n", f, sample,
                             rendered.ok() ? "no image" : log::safe(rendered.error().toString()).c_str());
            }
            return false;
        }
        final = clip->lastRenderExact();
        if (out != nullptr) {
            *out = *rendered.value();
        }
        return true;
    };

    int exitCode = kExitOk;
    // ---- the playback == parked check: a parked frame, then the range played once ---------------
    // Premiere renders the frame the playhead is parked on (Exact) before
    // playback starts; playback then asks every frame Interactive.  The
    // frames of this first pass are not written.
    std::uint32_t pass1Final = 0;
    if (playbackCheck) {
        bool parkedFinal = false;
        if (!renderOne(first, pr::RenderPurpose::Exact, nullptr, parkedFinal)) {
            exitCode = kExitRuntime;
        }
        for (std::uint32_t f = first; f <= last && exitCode == kExitOk; ++f) {
            bool final = false;
            if (!renderOne(f, pr::RenderPurpose::Interactive, nullptr, final)) {
                exitCode = kExitRuntime;
                break;
            }
            pass1Final += final ? 1u : 0u;
        }
        log::info("playback check: parked frame {} {}; first pass {} of {} frames final", first,
                  parkedFinal ? "final" : "NOT final", pass1Final, last - first + 1);
    }

    // Fast video path: zero-copy CUDA VRAM -> in-process hevc_nvenc when
    // active, else GPU-packed 10-bit p010le or rgb48le through the FFmpeg pipe.
    const bool useDirectNvenc = sink.isDirectNvenc();
    const bool useP010Path = sink.isP010();
    bool usePackedPath = sink.isVideo() && !useDirectNvenc;
    const auto renderOneDirectCuda = [&](std::uint32_t f, pr::RenderPurpose purpose, const DirectNvencSurface& surf,
                                         bool& final, bool& supported,
                                         std::optional<std::uint32_t> prefetchNextSample) -> bool {
        const std::uint32_t sample = clip->ownSourceFrameFor(f);
        std::lock_guard<std::mutex> lock(clip->lock());
        pr::ImporterInstance::CudaP010Target target{surf.y, surf.yPitchBytes, surf.uv, surf.uvPitchBytes};
        auto rendered = clip->renderFrameToCudaP010(sample, geometry, false, purpose, target, -1, prefetchNextSample);
        if (!rendered.ok()) {
            if (sample == f) {
                std::fprintf(stderr, "error: frame %u: %s\n", f, log::safe(rendered.error().toString()).c_str());
            } else {
                std::fprintf(stderr, "error: frame %u (sample %u): %s\n", f, sample,
                             log::safe(rendered.error().toString()).c_str());
            }
            return false;
        }
        supported = rendered.value();
        if (supported) {
            final = clip->lastRenderExact();
        } else {
            // The encoder is already open on CUDA surfaces, so there is no
            // other path to fall back to: the caller stops, and says why.
            std::fprintf(stderr,
                         "error: frame %u: the CUDA renderer can no longer write NVENC surfaces "
                         "(set OPENOSV_DIRECT_NVENC=0 to encode through the ffmpeg pipe)\n",
                         f);
        }
        return true;
    };
    const auto renderOnePacked = [&](std::uint32_t f, pr::RenderPurpose purpose, render::Rgb48Buffer& outPacked,
                                     bool& final, bool& supported,
                                     std::optional<std::uint32_t> prefetchNextSample) -> bool {
        const std::uint32_t sample = clip->ownSourceFrameFor(f);
        std::lock_guard<std::mutex> lock(clip->lock());
        auto rendered =
            useP010Path
                ? clip->renderFrameP010(sample, geometry, false, purpose, outPacked, -1, prefetchNextSample)
                : clip->renderFrameRgb48(sample, geometry, false, purpose, outPacked, -1, prefetchNextSample);
        if (!rendered.ok()) {
            if (sample == f) {
                std::fprintf(stderr, "error: frame %u: %s\n", f, log::safe(rendered.error().toString()).c_str());
            } else {
                std::fprintf(stderr, "error: frame %u (sample %u): %s\n", f, sample,
                             log::safe(rendered.error().toString()).c_str());
            }
            return false;
        }
        supported = rendered.value();
        if (supported) {
            final = clip->lastRenderExact();
        }
        return true;
    };

    // ---- main loop ----------------------------------------------------------------------------------
    // The frames written: Exact renders, the Interactive pass, or the
    // playback check's second pass - each frame of which is asked again
    // until it is final (the background measurements of the first pass may
    // still be landing), for at most kFinalWait.
    constexpr auto kFinalWait = std::chrono::seconds(30);
    const pr::RenderPurpose purpose = o.purpose == "exact" ? pr::RenderPurpose::Exact : pr::RenderPurpose::Interactive;
    std::uint32_t finalAtOnce = 0;
    std::uint32_t finalAfterWait = 0;
    std::uint32_t neverFinal = 0;
    std::uint32_t renderedCount = 0;
    double totalRenderMs = 0.0;
    double totalPushMs = 0.0;
    std::optional<std::vector<std::uint8_t>> heldRgb48;
    std::uint32_t heldRgb48Sample = 0;
    DirectNvencSurface heldDirect;
    std::uint32_t heldDirectSample = 0;
    {
        std::lock_guard<std::mutex> lock(clip->lock());
        clip->setSequentialEndLocked(clip->ownSourceFrameFor(last));
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint32_t f = first; f <= last && !sink.failed() && exitCode == kExitOk; ++f) {
        bool final = false;
        // play: the parked first frame is Exact, the rest as playback asks.
        const pr::RenderPurpose framePurpose = (playOnce && f == first) ? pr::RenderPurpose::Exact : purpose;
        const std::uint32_t sample = clip->ownSourceFrameFor(f);
        const bool nextHolds = !clip->ownTimeline().identity() && f < last && clip->ownSourceFrameFor(f + 1u) == sample;

        const auto tRenderStart = std::chrono::steady_clock::now();
        bool wroteDirect = false;
        bool wroteRgb48 = false;
        DirectNvencSurface directSurf;
        render::Rgb48Buffer rgb48;
        render::ImageRGBAf frame;

        if (useDirectNvenc) {
            if (heldDirect.valid() && heldDirectSample == sample && !playbackCheck) {
                auto cloned = sink.cloneDirectNvencSurface(heldDirect);
                if (!cloned.ok()) {
                    std::fprintf(stderr, "error: frame %u: %s\n", f, log::safe(cloned.error().toString()).c_str());
                    exitCode = kExitRuntime;
                    break;
                }
                directSurf = std::move(cloned).value();
                final = true;
                ++finalAtOnce;
                wroteDirect = true;
                if (!nextHolds) {
                    heldDirect.reset();
                }
            } else {
                heldDirect.reset();
                auto acquired = sink.acquireDirectNvencSurface();
                if (!acquired.ok()) {
                    std::fprintf(stderr, "error: frame %u: %s\n", f, log::safe(acquired.error().toString()).c_str());
                    exitCode = kExitRuntime;
                    break;
                }
                directSurf = std::move(acquired).value();
                std::optional<std::uint32_t> nextPrefetch;
                if (f < last && !playbackCheck) {
                    const std::uint32_t nextSample = clip->ownSourceFrameFor(f + 1u);
                    if (nextSample != sample) {
                        nextPrefetch = nextSample;
                    }
                }
                bool supported = false;
                if (!renderOneDirectCuda(f, framePurpose, directSurf, final, supported, nextPrefetch) || !supported) {
                    directSurf.reset();
                    exitCode = kExitRuntime;
                    break;
                }
                wroteDirect = true;
                if (playbackCheck && !final) {
                    const auto deadline = std::chrono::steady_clock::now() + kFinalWait;
                    while (!final && std::chrono::steady_clock::now() < deadline) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                        if (!renderOneDirectCuda(f, purpose, directSurf, final, supported, std::nullopt) ||
                            !supported) {
                            directSurf.reset();
                            exitCode = kExitRuntime;
                            break;
                        }
                    }
                    if (exitCode != kExitOk) {
                        break;
                    }
                    finalAfterWait += final ? 1u : 0u;
                    neverFinal += final ? 0u : 1u;
                    if (!final) {
                        log::warn("playback check: frame {} never became final within {} s", f, kFinalWait.count());
                    }
                } else {
                    finalAtOnce += final ? 1u : 0u;
                    neverFinal += (!final && (interactivePass || playOnce)) ? 1u : 0u;
                }
                if (nextHolds && final && !playbackCheck) {
                    auto heldClone = sink.cloneDirectNvencSurface(directSurf);
                    if (heldClone.ok()) {
                        heldDirect = std::move(heldClone).value();
                        heldDirectSample = sample;
                    }
                }
            }
        } else if (usePackedPath) {
            if (heldRgb48 && heldRgb48Sample == sample && !playbackCheck) {
                rgb48 = sink.acquireRgb48();
                rgb48.resizeHost(heldRgb48->size());
                std::memcpy(rgb48.data(), heldRgb48->data(), heldRgb48->size());
                final = true;
                ++finalAtOnce;
                wroteRgb48 = true;
                if (!nextHolds) {
                    heldRgb48.reset();
                }
            } else {
                heldRgb48.reset();
                rgb48 = sink.acquireRgb48();
                std::optional<std::uint32_t> nextPrefetch;
                if (f < last && !playbackCheck) {
                    const std::uint32_t nextSample = clip->ownSourceFrameFor(f + 1u);
                    if (nextSample != sample) {
                        nextPrefetch = nextSample;
                    }
                }
                bool supported = false;
                if (!renderOnePacked(f, framePurpose, rgb48, final, supported, nextPrefetch)) {
                    sink.recycleRgb48(std::move(rgb48));
                    exitCode = kExitRuntime;
                    break;
                }
                if (supported) {
                    wroteRgb48 = true;
                    if (playbackCheck && !final) {
                        const auto deadline = std::chrono::steady_clock::now() + kFinalWait;
                        while (!final && std::chrono::steady_clock::now() < deadline) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(20));
                            if (!renderOnePacked(f, purpose, rgb48, final, supported, std::nullopt)) {
                                sink.recycleRgb48(std::move(rgb48));
                                exitCode = kExitRuntime;
                                break;
                            }
                        }
                        if (exitCode != kExitOk) {
                            break;
                        }
                        finalAfterWait += final ? 1u : 0u;
                        neverFinal += final ? 0u : 1u;
                        if (!final) {
                            log::warn("playback check: frame {} never became final within {} s", f, kFinalWait.count());
                        }
                    } else {
                        finalAtOnce += final ? 1u : 0u;
                        neverFinal += (!final && (interactivePass || playOnce)) ? 1u : 0u;
                    }
                    if (nextHolds && final && !playbackCheck) {
                        heldRgb48.emplace(rgb48.data(), rgb48.data() + rgb48.size());
                        heldRgb48Sample = sample;
                    }
                } else {
                    sink.recycleRgb48(std::move(rgb48));
                    usePackedPath = false;
                }
            }
        }

        if (!wroteDirect && !wroteRgb48) {
            frame = sink.acquireImage();
            if (!renderOne(f, framePurpose, &frame, final)) {
                sink.recycleImage(std::move(frame));
                exitCode = kExitRuntime;
                break;
            }
            if (playbackCheck && !final) {
                // Not final yet: ask again until it is, as Premiere does with a
                // frame that stayed out of its cache.
                const auto deadline = std::chrono::steady_clock::now() + kFinalWait;
                while (!final && std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    if (!renderOne(f, purpose, &frame, final, true)) {
                        sink.recycleImage(std::move(frame));
                        exitCode = kExitRuntime;
                        break;
                    }
                }
                if (exitCode != kExitOk) {
                    break;
                }
                finalAfterWait += final ? 1u : 0u;
                neverFinal += final ? 0u : 1u;
                if (!final) {
                    log::warn("playback check: frame {} never became final within {} s", f, kFinalWait.count());
                }
            } else {
                finalAtOnce += final ? 1u : 0u;
                neverFinal += (!final && (interactivePass || playOnce)) ? 1u : 0u;
            }
        }

        const auto tPushStart = std::chrono::steady_clock::now();
        if (wroteDirect) {
            const Status submitted = sink.submitDirectNvencSurface(std::move(directSurf));
            if (!submitted.ok()) {
                std::fprintf(stderr, "error: frame %u: %s\n", f, log::safe(submitted.error().toString()).c_str());
                exitCode = kExitRuntime;
                break;
            }
        } else if (wroteRgb48) {
            if (useP010Path) {
                sink.pushP010(f, std::move(rgb48));
            } else {
                sink.pushRgb48(f, std::move(rgb48));
            }
        } else {
            sink.push(f, std::move(frame));
        }
        const auto tPushEnd = std::chrono::steady_clock::now();
        totalRenderMs += std::chrono::duration<double, std::milli>(tPushStart - tRenderStart).count();
        totalPushMs += std::chrono::duration<double, std::milli>(tPushEnd - tPushStart).count();
        ++renderedCount;

        if ((f - first) % 10 == 9 || f == last) {
            const double sec = std::chrono::duration<double>(tPushEnd - t0).count();
            const double done = static_cast<double>(f - first + 1);
            std::fprintf(stderr, "  %u/%u frames  %.1f fps  (%s)\n", f - first + 1, last - first + 1,
                         sec > 0 ? done / sec : 0.0, clip->rendererName().c_str());
        }
    }
    heldDirect.reset();
    if (renderedCount > 1u && exitCode == kExitOk) {
        const double wallSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        log::info("render timing: {} frames in {:.2f} s ({:.2f} fps) | avg render {:.1f} ms, sink-wait {:.1f} ms ({}{})",
                  renderedCount, wallSec, wallSec > 0.0 ? static_cast<double>(renderedCount) / wallSec : 0.0,
                  totalRenderMs / static_cast<double>(renderedCount), totalPushMs / static_cast<double>(renderedCount),
                  clip->rendererName(),
                  useDirectNvenc ? " direct NVENC p010le GPU path"
                                 : (usePackedPath ? (useP010Path ? " p010le GPU path" : " rgb48le GPU path") : ""));
    }
    if (playbackCheck || interactivePass || playOnce) {
        log::info("{}: {} of {} frames final at once, {} after waiting for the background measurements, {} not "
                  "final",
                  playbackCheck ? "playback check, second pass"
                                : (playOnce ? "play (parked first frame, one Interactive pass)" : "interactive pass"),
                  finalAtOnce, last - first + 1, finalAfterWait, neverFinal);
    }
    exitCode = sink.finish(exitCode);

    // The clip (its decoders, analysis workers) before the renderers it
    // leased, while the GPU runtime is still there.
    clip.reset();
    if (pr::HostContext::exists()) {
        pr::HostContext::shutdown();
    }
    return exitCode;
}

}  // namespace

void registerRenderCommand(CLI::App& app, CommandContext& ctx) {
    auto opt = std::make_shared<RenderOptions>();
    CLI::App* sub = app.add_subcommand("render", "Reframe or stitch frames to stills or an HDR MP4");
    addPipelineOptions(sub, opt->pipeline);

    // Which engine renders (see the file comment).
    auto* engine = sub->add_option_group("Engine");
    engine
        ->add_option("--engine", opt->engine,
                     "plugin (default): the Premiere / Resolve plug-ins' own clip engine - every frame as Premiere "
                     "renders a new clip, with its Source Settings defaults for whatever is not given here | "
                     "classic: the research pipeline, every analysis off unless asked for")
        ->default_str("plugin")
        ->check(CLI::IsMember({"plugin", "classic"}));
    engine->add_flag("--flare,!--no-flare", opt->flare, "plugin engine: sun ghost removal (Source Settings default: on)");
    engine->add_option("--parallax-grid", opt->parallaxGrid,
                       "plugin engine: follows (per moment) | steady (one correction for the clip) | auto (default)");
    engine->add_option("--lens-align", opt->lensAlign,
                       "plugin engine: off | auto (default; fit the small rotation between the lenses per clip)");
    engine->add_option("--lens-focal", opt->lensFocal,
                       "plugin engine: auto (default; the recorded focal where it matches each lens's calibration) "
                       "| camera (the recorded focal whenever it fits the stream) | calibration (each lens's own)");
    engine
        ->add_option("--purpose", opt->purpose,
                     "plugin engine: exact (default; export or a parked frame - every analysis made first) | "
                     "interactive (playback: never waits for an analysis) | playback (the playback == parked check: "
                     "the first frame parked, the range played twice, the second pass written, each frame re-asked "
                     "until final) | play (the first frame parked, then one Interactive pass written as it came "
                     "back: what a viewer sees during playback)")
        ->default_str("exact")
        ->check(CLI::IsMember({"exact", "interactive", "playback", "play"}));
    engine->add_option("--scene-light", opt->sceneLight,
                       "auto | day | night: the photometric profile (night: a short, narrow sky seam field, no "
                       "exposure match, no lens shading).  Default: auto with the plugin engine (the camera's "
                       "metered light, confirmed by the sky); day with --engine classic");

    auto* sel = sub->add_option_group("Frames");
    // [VFR] Frames are TIMELINE frames, as the plug-ins present the clip: on
    // a clip that dropped frames while recording, the nominal-rate timeline
    // with the previous picture held over each gap (so --all with the source
    // audio stays in step); on every other clip, the recorded frames.
    // `osvtool extract --frame` addresses the recorded samples instead.
    sel->add_option("--frame", opt->frame,
                    "Single timeline frame index (a clip that dropped frames while recording is presented at its "
                    "nominal rate with each gap held, as in the plug-ins; extract --frame addresses recorded samples)")
        ->default_val(-1);
    sel->add_option("--range", opt->range, "Timeline frame range a-b (see --frame)");
    sel->add_flag("--all", opt->all, "Every timeline frame (see --frame); an .mp4 then stays in step with the audio");

    auto* outGeom = sub->add_option_group("Output");
    outGeom->add_option("--mode", opt->mode, "reframe|equirect|equirect-polar")->default_str("reframe");
    outGeom->add_option("--proj", opt->proj, "rectilinear|fisheye|stereographic|eye-offset")->default_str("rectilinear");
    outGeom->add_option("--preset", opt->preset, "crystal-ball|asteroid|wide|ultra-wide|dewarping");
    outGeom->add_option("--fov", opt->fov, "Horizontal FOV in degrees")->default_val(90.0)->each([opt](const std::string&) {
        opt->fovSet = true;
    });
    outGeom
        ->add_option("--distortion", opt->distortion,
                     "Eye offset for --proj eye-offset: 0 = rectilinear, 1 = stereographic (overrides the preset)")
        ->default_val(0.0)
        ->each([opt](const std::string&) { opt->distortionSet = true; });
    outGeom->add_option("--yaw", opt->yaw, "Pan angle (deg)")->default_val(0.0);
    outGeom->add_option("--pitch", opt->pitch, "Tilt angle (deg)")->default_val(0.0);
    outGeom->add_option("--roll", opt->roll, "Roll angle (deg)")->default_val(0.0);
    outGeom->add_option("--correction", opt->correction, "Correction (horizon) angle (deg)")->default_val(0.0);
    outGeom->add_option("--size", opt->size, "Output size WxH")->default_str("1920x1080");
    // The --no-* spellings exist for --use-user-defaults: they switch a saved
    // default off for one render.  Without that flag they change nothing.
    outGeom->add_flag("--seam-search,!--no-seam-search", opt->seamSearch, "Per-column seam disparity correction");
    outGeom->add_flag("--parallax,!--no-parallax", opt->parallax,
                      "The seam band's one correction field: a mesh warp solved on the optical flow, the lines "
                      "detected at the seam and (with --seam-search) the seam table as its prior; the table alone "
                      "without it");
    outGeom->add_flag("--seam-carve", opt->seamCarve,
                      "Carve the seam through the overlap by dynamic programming and blend narrowly along it "
                      "(no doubled near objects); composes with --parallax / --seam-search");
    outGeom->add_option("--flow-backend", opt->flowBackend, "auto|classical|neural")->default_str("auto");
    outGeom->add_flag("--gain,!--no-gain", opt->gain, "Exposure matching between lenses");
    outGeom
        ->add_option("--blend-fov", opt->blendFov,
                     "Render-blend lens FOV in degrees; the analyses keep --lens-fov (default: --lens-fov minus "
                     "5.2, the 2.6 deg seam edge inset)")
        ->each([opt](const std::string&) { opt->blendFovSet = true; });
    outGeom->add_option("--blend-feather", opt->blendFeather, "Render-blend feather in degrees (analyses: --feather)")
        ->default_val(osv::render::kSeamInsetFeatherDeg);
    outGeom->add_option("--photo", opt->photo,
                        "Photometric seam field: off | rim (per-longitude usable rim) | full (rim + 2-D gain; "
                        "replaces --gain)")
        ->default_str("off");
    outGeom->add_option("--photo-strength", opt->photoStrength, "Gain-field strength 0..1 (--photo full)")
        ->default_val(1.0);
    outGeom->add_option("--photo-decay", opt->photoDecay, "Gain-field decay beyond the overlap, degrees")
        ->default_val(20.0);
    // [WP-VIGNETTE] The Source Settings "Lens Shading" / "Shading Strength".
    outGeom->add_option("--shading", opt->shading,
                        "Lens shading correction: off | auto (each lens's rim structure measured from its own sky "
                        "and added back before the blend; the photometric field and --gain are then measured on the "
                        "corrected lenses)")
        ->default_str("off");
    outGeom->add_option("--shading-strength", opt->shadingStrength, "Lens shading strength 0..1 (--shading auto)")
        ->default_val(1.0);
    // [WP-SEAMTOOLS] The Source Settings seam tools (with --seam-carve).
    outGeom->add_option("--seam-blend", opt->seamTools.seamBlendDeg,
                        "Seam Blend: carved-seam feather where the lenses agree, degrees 0.2..8")
        ->default_val(osv::render::kDefaultSeamBlendDeg);
    outGeom->add_option("--parallax-blend", opt->seamTools.parallaxBlendDeg,
                        "Parallax Blend: feather where they disagree, degrees 0..4 (0 = hard cut)")
        ->default_val(osv::render::kDefaultParallaxBlendDeg);
    outGeom->add_option("--seam-smoothing", opt->seamTools.smoothingDeg,
                        "Seam Smoothing: two-band blend half width, degrees 0..8 (0 = off)")
        ->default_val(0.0);
    outGeom->add_option("--near-offset", opt->seamTools.nearOffsetDeg,
                        "Near Offset: shift along the seam where the lenses disagree, degrees -3..3")
        ->default_val(0.0);
    outGeom->add_option("--far-offset", opt->seamTools.farOffsetDeg,
                        "Far Offset: shift along the seam where they agree, degrees -3..3")
        ->default_val(0.0);
    outGeom->add_option("--seam-low-sigma", opt->seamLowSigma,
                        "Seam Smoothing low-band blur sigma, degrees (research; default: a third of the width)")
        ->default_val(-1.0);
    outGeom->add_option("--seam-interval", opt->seamInterval, "Re-run the analyses every N frames")->default_val(1);
    outGeom->add_option("--out", opt->out, "Output: image (.png/.tif/.exr, %05d pattern) or .mp4")->required();
    outGeom->add_flag("--alpha", opt->alpha,
                      "Write the coverage alpha as a 4th channel into .exr / .tif / .png stills (default: RGB "
                      "only; videos carry no alpha)");
    outGeom->add_option("--ffmpeg", opt->ffmpeg, "ffmpeg executable for .mp4 output");
    outGeom->add_option("--codec", opt->codec, "Video encoder (hevc_nvenc, hevc_amf, hevc_qsv, libx265, ...)")
        ->default_str("hevc_nvenc");
    outGeom->add_option("--encoder-gpu", opt->encoderGpu,
                        "GPU/adapter index for hardware encoding (AMF/QSV DXGI adapter, NVENC -gpu); "
                        "auto/empty selects the discrete GPU");
    outGeom->add_option("--crf", opt->crf, "Quality (crf / cq)")->default_val(18);
    outGeom->add_flag("--no-audio", opt->noAudio, "Do not copy the source audio into the .mp4");
    // On by default: an equirect video without the tag plays as a flat
    // 2:1 picture on YouTube and in VR players.
    outGeom->add_flag("--spherical-metadata,!--no-spherical-metadata", opt->sphericalMetadata,
                      "Tag an --mode equirect .mp4 / .mov as 360 video (Spherical Video V1 + V2) for YouTube, VR "
                      "players and 360 editors (default: on; no effect on flat outputs)");

    // [WP-DEFAULTS] Opt-in only, so osvtool stays deterministic: a render
    // without this flag never reads the Premiere defaults file.
    sub->add_flag("--use-user-defaults", opt->useUserDefaults,
                  "Start from the Source Settings saved in Premiere as the default for new clips "
                  "(OPENOSV_DEFAULTS_FILE, else %APPDATA%\\OpenOSV\\defaults.json); options given here still win");

    sub->callback([opt, sub, &ctx]() {
        // A lookup or an allocation failing here must end the command with a
        // message, not escape through CLI11's parse().
        try {
            // Either spelling counts, as for the other negatable flags.
            opt->sphericalMetadataGiven = sub->count("--spherical-metadata") > 0;
            if (opt->engine == "plugin") {
                // The plug-ins' engine reads --use-user-defaults itself, as a
                // whole Source Settings blob (enginePrefs).
                ctx.exitCode = runEngineRender(*opt, *sub);
                return;
            }
            for (const char* name : kPluginOnlyOptions) {
                if (sub->count(name) > 0) {
                    std::fprintf(stderr, "error: %s is an option of the plug-ins' engine; drop --engine classic\n",
                                 name);
                    ctx.exitCode = kExitUsage;
                    return;
                }
            }
            if (opt->useUserDefaults) {
                applyUserDefaults(*opt, *sub);
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "error: %s\n", log::safe(e.what()).c_str());
            ctx.exitCode = kExitRuntime;
            return;
        }
        ctx.exitCode = runRender(*opt);
    });
}

}  // namespace osvtool
