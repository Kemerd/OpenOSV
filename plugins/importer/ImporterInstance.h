// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// ImporterInstance: everything one opened .OSV / .LRF clip owns inside the
// host process (docs/PREMIERE.md, "Importer design" > "Registration and
// lifetime").
//
// Premiere hands the importer a `void* privatedata` on every selector.  That
// pointer is a host handle (piSuites->memFuncs->newHandle) whose payload is a
// single ImporterInstance* - the C++ object lives on our own heap because the
// host handle may be relocated and because an ImporterInstance holds
// non-trivially-destructible members (decoders, renderer leases, vectors).
//
// Lifetime, exactly as the design doc requires:
//
//   imOpenFile8  -> create (or reuse) the instance, open the OS handle and
//                   parse the container header.  A file that is not a
//                   dual-fisheye OSV fails here so a lower-priority importer
//                   can still claim it.
//   imGetInfo8   -> fill the host's info record from the parsed metadata.
//   imGetSourceVideo -> ensureReader() + ensureRenderer() on first use, then
//                   decode + stitch under m_mutex.
//   imQuietFile  -> releaseHeavy(): drop the decoders, the renderer lease and
//                   the OS handle; keep the parsed metadata so the next
//                   unquiet is cheap.
//   imCloseFile  -> destroy.
//
// Concurrency: one std::mutex per instance serialises decode + render, so
// frames for two different clips still run in parallel (the renderers
// themselves come from the process-wide HostContext and are internally
// serialised).  Nothing here is global.
//
// The prefs blob is a *snapshot*: the host owns the bytes and may hand back a
// different blob on any call, so every entry point that receives prefs calls
// applyPrefs() first and the instance rebuilds whatever the change
// invalidated (colour parameters, output size, seam cache).
#pragma once

#include "FlareStage.h"  // [WP-FLARE]
#include "FrameRowCheck.h"
#include "PixelCopy.h"
#include "PrefsBlob.h"
#include "SceneLightStage.h"  // Scene Light
#include "SteadyStage.h"  // [WP-STEADY]

#include "osv/color/ColorParams.h"
#include "osv/container/OsvFile.h"
#include "osv/core/Result.h"
#include "osv/core/ThreadPool.h"
#include "osv/geom/AttitudeTrack.h"
#include "osv/geom/Blend.h"
#include "osv/geom/LensRig.h"
#include "osv/geom/Stabilization.h"
#include "osv/geom/VirtualCamera.h"
#include "osv/meta/FormatInfo.h"
#include "osv/meta/MetadataTrack.h"
#include "osv/meta/Types.h"
#include "osv/render/ImageRGBAf.h"
#include "osv/render/Renderer.h"
#include "osv/render/LensShading.h"  // [WP-VIGNETTE]
#include "osv/render/MeshWarp.h"     // [WP-M] the one correction field
#include "osv/render/ParallaxWarp.h"
#include "osv/render/PhotoSeam.h"
#include "osv/render/SeamCarve.h"
#include "osv/render/SeamTools.h"  // [WP-SEAMTOOLS]
#include "osv/render/RenderParamsBuilder.h"
#include "osv/render/SceneLight.h"
#include "osv/video/ClipTimeline.h"
#include "osv/video/DualStreamReader.h"
#include "osv/video/DecodeRetry.h"
#include "osv/video/GpuClipDecoder.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cstdint>
#endif

namespace osv::premiere {

/// The OS handle a clip holds open while it is not quiet, and hands the host
/// as its imFileRef: a HANDLE on Windows; on macOS, where imFileRef is a
/// void*, a POSIX file descriptor carried in that pointer (Adobe's own Mac
/// importer sample carries its file reference number the same way).
#if defined(_WIN32)
using ClipFileHandle = HANDLE;
[[nodiscard]] inline ClipFileHandle invalidClipFileHandle() noexcept { return INVALID_HANDLE_VALUE; }
#else
using ClipFileHandle = void*;
/// (void*)-1, the SDK's imInvalidHandleValue on this platform.
[[nodiscard]] inline ClipFileHandle invalidClipFileHandle() noexcept {
    return reinterpret_cast<void*>(static_cast<std::intptr_t>(-1));
}
#endif

// Forward declaration: the audio side lives in its own translation unit and
// owns a second AVFormatContext on the same file.
class AudioDecoder;

// Forward declaration: the pinned banded readback of the importer's GPU
// frame path (ImporterGpuFrame.h), shared by every clip on one device.
class GpuReadback;

/// Output geometry derived from the prefs and the clip's native size.
struct OutputGeometry {
    std::int32_t width = 0;   ///< Equirect width (2 x height), or the view's width.
    std::int32_t height = 0;  ///< Equirect height, or the view's height.

    /// When set, the frame is this virtual camera's VIEW instead of the
    /// equirect: rendered straight from the fisheyes (the kernel's reframe
    /// mode) with exactly the analyses, stabilisation and colour the equirect
    /// gets, so no sphere is rendered and resampled on the way.  Its w / h
    /// must equal width / height.  Nothing in Premiere sets it - the effect
    /// reframes the importer's equirect, and the direct path traces its own
    /// view - so every Premiere frame is the equirect, as before; osvtool's
    /// reframe is the caller.
    std::optional<geom::VirtualCamera> view;

    [[nodiscard]] bool valid() const noexcept {
        if (width <= 0 || height <= 0) {
            return false;
        }
        return !view || (view->w == width && view->h == height && view->isValid());
    }
    [[nodiscard]] bool operator==(const OutputGeometry& o) const noexcept {
        if (width != o.width || height != o.height || view.has_value() != o.view.has_value()) {
            return false;
        }
        if (!view) {
            return true;
        }
        // Every field that moves a pixel; a cached frame of another view is
        // never served for this one.
        const geom::VirtualCamera& a = *view;
        const geom::VirtualCamera& b = *o.view;
        return a.projection == b.projection && a.w == b.w && a.h == b.h && a.hfovDeg == b.hfovDeg &&
               a.yawDeg == b.yawDeg && a.pitchDeg == b.pitchDeg && a.rollDeg == b.rollDeg &&
               a.correctionAngleDeg == b.correctionAngleDeg && a.eyeOffset == b.eyeOffset;
    }
};

/// Why a frame is being rendered, which decides whether it may wait for the
/// parallax analysis.
///
/// The analysis costs ~220 ms of CPU per measurement.  A frame that will be
/// looked at closely or written to a file waits for it; a frame the user is
/// sweeping past must not.
enum class RenderPurpose {
    /// Export, a paused frame, anything whose pixels must be final: the
    /// analysis for this frame's bucket runs synchronously if it has not
    /// been measured yet, so the result does not depend on timing.
    Exact,
    /// Playback and scrubbing: never block on the analysis.  A missing
    /// measurement is queued for a background worker and the frame renders
    /// with the nearest one already available - or without, if none is.
    Interactive,
};

/// One rendered frame plus what it was rendered with, kept so a repeat
/// request for the same frame at the same settings does not decode again.
/// (The host's PPix cache is the primary cache; this one only survives a
/// host cache miss caused by a different pixel format request for the same
/// frame, which happens constantly while scrubbing.)
struct RenderedFrame {
    /// frameIndex of a cache holding no usable frame.  Never a real index -
    /// clips are far shorter than 2^32 frames - so it can never match.
    static constexpr std::uint32_t kNoFrame = 0xFFFFFFFFu;
    std::uint32_t frameIndex = kNoFrame;
    OutputGeometry geometry;
    PrefsBlob prefs = PrefsBlob::defaults();
    bool seamApplied = false;   ///< Whether the seam correction was wanted (Seam Search on).
    /// Whether the parallax correction was WANTED for this frame (Parallax
    /// Grid on) - part of the cache key with seamApplied and flareWanted so
    /// a prefs change that touches nothing else still misses.
    bool parallaxWanted = false;
    /// [WP-FLARE] Whether sun ghost removal was WANTED (prefs on) - keyed for
    /// the same reason as parallaxWanted.
    bool flareWanted = false;
    /// Whether this was a DRAFT render (renderFrame's `draft`): one that
    /// applied what the caches already held but measured nothing.  Part of
    /// the key because the prefs blob alone does not distinguish a draft from
    /// a full render of the same frame, and the two differ in what they DO
    /// (a full Interactive render queues its bucket's measurement, a draft
    /// never does) even when their pixels agree.
    bool draft = false;
    /// False when an Interactive render made do with a stand-in analysis -
    /// a neighbouring bucket's grid, or none while its own was still being
    /// measured.  An Exact request must never be served such a frame, or a
    /// paused frame or an export would inherit whatever happened to be ready
    /// while the user was scrubbing.
    bool exact = true;
    /// The OSV_TRANSFER_* the frame was rendered with when a single request
    /// overrode the clip's own (the host's "BT.709 RGB Full" connection
    /// space), -1 for the clip's own.  Part of the key: the override never
    /// touches `prefs`, so without this a Rec.709 fallback frame would be
    /// served to the next ordinary request of the same frame.
    int outputTransfer = -1;
    render::ImageRGBAf image;

    [[nodiscard]] bool matches(std::uint32_t index, const OutputGeometry& geom, const PrefsBlob& blob, bool wantSeam,
                               bool wantParallax, bool wantFlare, bool isDraft, bool needExact,
                               int transfer) const noexcept {
        return image.valid() && frameIndex == index && geometry == geom && prefs == blob && seamApplied == wantSeam &&
               parallaxWanted == wantParallax && flareWanted == wantFlare && draft == isDraft &&
               (exact || !needExact) && outputTransfer == transfer;
    }
};

class ImporterInstance {
public:
    /// Construct around an already-validated path.  open() does the work.
    explicit ImporterInstance(std::filesystem::path path);
    ~ImporterInstance();

    ImporterInstance(const ImporterInstance&) = delete;
    ImporterInstance& operator=(const ImporterInstance&) = delete;

    /// Open the OS handle, map the container, parse the metadata track, pick
    /// the calibration set and build the lens rig.  Fails with Io for an
    /// unreadable file and Malformed for anything that is not a dual-fisheye
    /// OSV (the caller then returns imBadFile after closing the handle).
    /// Safe to call again after releaseHeavy(); the parsed state is reused.
    [[nodiscard]] Status open();

    /// Drop the decoders, the renderer lease, the audio decoder and the OS
    /// handle but keep the parsed metadata (imQuietFile).  The host path's
    /// video reader is parked in video::ReaderPool and the GPU frame path's
    /// NVDEC decoder in video::GpuDecoderPool rather than destroyed, so the
    /// next open of the same file - this instance's unquiet or a new instance
    /// - takes them back warm; the pools release them after an idle minute
    /// or under memory / VRAM pressure.  Decoders in a caller's CUDA context
    /// (the direct path) are released as before.  Idempotent.
    void releaseHeavy() noexcept;

    /// True between a successful open() and releaseHeavy().
    [[nodiscard]] bool isOpen() const noexcept { return m_fileHandle != invalidClipFileHandle(); }

    /// The OS handle Premiere stores in imFileAccessRec8::fileref.  The
    /// instance keeps ownership; releaseHeavy() closes it.
    [[nodiscard]] ClipFileHandle fileHandle() const noexcept { return m_fileHandle; }

    // There is deliberately NO detachFileHandle(): this importer never hands
    // its OS handle to the host.  imQuietFile and imCloseFile both go through
    // releaseHeavy(), which closes it, and a detach method would be a trap -
    // it clears m_fileHandle, so releaseHeavy()'s CloseHandle becomes a no-op
    // and any caller that dropped the returned handle would leak one kernel
    // object per clip open.  If a file-manager path ever needs it, add it
    // together with the code that takes ownership, not before.

    // ---- parsed clip facts -------------------------------------------------
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return m_path; }
    [[nodiscard]] const meta::FormatInfo& format() const noexcept { return m_format; }
    [[nodiscard]] const meta::MetadataTrack& metadata() const noexcept { return m_track; }
    [[nodiscard]] const geom::LensRig& rig() const noexcept { return m_rig; }
    [[nodiscard]] bool parsed() const noexcept { return m_parsed; }

    /// Number of video frames - the clip's SAMPLES, the index space of
    /// renderFrame(), the decoders and the metadata (0 before open()).  The
    /// host sees timelineFrameCount() instead.
    [[nodiscard]] std::uint32_t frameCount() const noexcept { return m_frameCount; }

    /// Frame rate as the exact container rational: numerator / denominator
    /// (60000 / 1001 for the sample clip).  Both are > 0 after open().  The
    /// denominator is the NOMINAL period, the most common sample duration,
    /// which on a variable-frame-rate clip is the rate it was recorded at
    /// (see video::ClipTimeline).
    [[nodiscard]] std::uint32_t rateNumerator() const noexcept { return m_rateNum; }
    [[nodiscard]] std::uint32_t rateDenominator() const noexcept { return m_rateDen; }

    // ---- [VFR] the clip's own constant-rate timeline -----------------------
    //
    // A recording that dropped frames (variable frame rate: the container
    // records each gap as one longer sample) is presented at its nominal
    // rate with the last captured picture held over each gap, timed by the
    // camera's capture timestamps, so the picture stays with the sound.  A
    // constant-rate clip's own timeline is its sample list: frame k is
    // sample k, exactly as before.  An .LRF presented as a proxy shows its
    // original's timeline instead (timelineFrameCount() / sourceFrameFor());
    // these two always describe the clip on its own.

    /// Frames on the clip's own timeline: frameCount() for a constant-rate
    /// clip, more on one that dropped frames (each gap holds a picture).
    [[nodiscard]] std::uint32_t ownTimelineFrameCount() const noexcept {
        return m_timeline.identity() ? m_frameCount : m_timeline.frameCount();
    }

    /// The sample shown at frame `timelineIndex` of the clip's own timeline:
    /// the same index on a constant-rate clip; always inside
    /// [0, frameCount()) for a parsed clip.
    [[nodiscard]] std::uint32_t ownSourceFrameFor(std::uint32_t timelineIndex) const noexcept;

    /// The clip's own timeline as built at open (identity for constant rate).
    [[nodiscard]] const video::ClipTimeline& ownTimeline() const noexcept { return m_timeline; }

    /// Frames per second as a double (rateNumerator / rateDenominator).
    [[nodiscard]] double fps() const noexcept;

    // ---- [PROXY] an .LRF presented as the proxy of its .OSV ----------------
    //
    // Premiere attaches a proxy reliably only when it matches its original:
    // "the frame rate of the original clip and the proxy clip must match, as
    // well as fielding, duration, and audio channels", and the frame size
    // should divide the original's (Adobe, "Attach proxies to
    // full-resolution media").  Anything else is accepted without a warning
    // and plays back wrong.  The camera writes each .LRF beside its .OSV with
    // the same name, at 29.97 fps for a 59.94 fps recording and 2048 x 1024
    // against 6000 x 3000 - neither rule holds as recorded.
    //
    // So an .LRF with its .OSV beside it is PRESENTED on the .OSV's timeline:
    // the .OSV's frame rate and frame count, each timeline frame showing the
    // .LRF frame recorded at the same moment on the camera's clock, at a size
    // that divides the .OSV's (geometryForLocked).  Everything inside the
    // instance - decoding, analyses, stabilisation, renderFrame() - stays in
    // the .LRF's own frames; only the host-facing layer uses the timeline and
    // sourceFrameFor().  An .LRF on its own, and every .OSV, is presented on
    // its own timeline exactly as before.

    /// True when this clip is an .LRF presented as its .OSV's proxy.
    [[nodiscard]] bool isProxy() const noexcept { return m_proxy.active; }

    /// The .OSV this .LRF is presented as the proxy of (empty otherwise).
    [[nodiscard]] const std::filesystem::path& proxyOriginal() const noexcept { return m_proxy.original; }

    /// The timeline the host sees: the clip's own frame rate and timeline
    /// frame count (ownTimelineFrameCount()), or for a proxy the original's.
    [[nodiscard]] std::uint32_t timelineRateNumerator() const noexcept {
        return m_proxy.active ? m_proxy.rateNum : m_rateNum;
    }
    [[nodiscard]] std::uint32_t timelineRateDenominator() const noexcept {
        return m_proxy.active ? m_proxy.rateDen : m_rateDen;
    }
    [[nodiscard]] std::uint32_t timelineFrameCount() const noexcept {
        return m_proxy.active ? m_proxy.frameCount : ownTimelineFrameCount();
    }

    /// The clip's own frame (sample) shown at timeline frame
    /// `timelineIndex`: ownSourceFrameFor() for a clip on its own timeline;
    /// for a proxy, the .LRF frame recorded nearest the moment the
    /// original's frame `timelineIndex` shows.  Always inside
    /// [0, frameCount()) for a parsed clip.
    [[nodiscard]] std::uint32_t sourceFrameFor(std::uint32_t timelineIndex) const noexcept;

    /// The .OSV an .LRF was recorded beside: the same folder and name with
    /// the .OSV extension, when that file exists.  Failing that, the ONE
    /// .OSV in the folder named like the .LRF plus a "-<digits>" copy
    /// suffix (CAM_..._D.LRF beside CAM_..._D-001.OSV: the camera's .LRF
    /// next to an .OSV a download or a copy renamed); two such .OSVs are
    /// ambiguous and give none.  Empty for anything else.
    [[nodiscard]] static std::filesystem::path proxyOriginalFor(const std::filesystem::path& path);

    /// The other direction: the .LRF the camera recorded beside an .OSV -
    /// the same folder and name with the .LRF extension, or, for an .OSV
    /// whose name ends in a "-<digits>" copy suffix, the name without it -
    /// when that file exists.  Empty for anything else (an .LRF, a missing
    /// proxy, a path the filesystem cannot handle).  Whether the .LRF really
    /// covers the .OSV's moments is for the opened proxy to say (isProxy()).
    [[nodiscard]] static std::filesystem::path proxyFileFor(const std::filesystem::path& path);

    /// Native equirect output size: 2 x decoded lens height by lens height.
    ///
    /// Takes m_mutex.  It has to: the answer depends on m_reader, which
    /// imQuietFile resets under that same lock, and a reader that takes no
    /// lock gets no mutual exclusion from a writer that does.  The unlocked
    /// version used to be reachable from imGetInfo8 and imGetPreferredFrameSize
    /// while imQuietFile ran on the media-cache thread, which is a read of a
    /// unique_ptr being destroyed.
    [[nodiscard]] OutputGeometry nativeGeometry() const noexcept;

    /// Output size for a prefs blob (Native / 4K / 2K).  Takes m_mutex.
    [[nodiscard]] OutputGeometry geometryFor(const PrefsBlob& prefs) const noexcept;

    /// Same two, for callers that ALREADY hold m_mutex.  The mutex is a plain
    /// std::mutex (see the class comment for why it is not recursive), so a
    /// locked caller must use these or it self-deadlocks.
    [[nodiscard]] OutputGeometry nativeGeometryLocked() const noexcept;
    [[nodiscard]] OutputGeometry geometryForLocked(const PrefsBlob& prefs) const noexcept;

    // ---- audio -------------------------------------------------------------
    [[nodiscard]] bool hasAudio() const noexcept { return m_audioChannels > 0; }
    [[nodiscard]] std::int32_t audioChannels() const noexcept { return m_audioChannels; }
    [[nodiscard]] double audioSampleRate() const noexcept { return m_audioSampleRate; }
    /// Duration in audio sample frames (0 without audio).
    [[nodiscard]] std::int64_t audioDurationSamples() const noexcept { return m_audioDuration; }

    /// The audio decoder, created on first use.  Null when the clip has no
    /// audio track or the decoder could not be opened (the caller then
    /// zero-fills, which is what the host expects for a silent clip).
    /// Takes lock() itself.
    [[nodiscard]] AudioDecoder* audio();

    /// Same, for a caller that already holds lock().  Calling audio() under
    /// the lock would deadlock on the non-recursive mutex.
    [[nodiscard]] AudioDecoder* audioLocked();

    // ---- container timing --------------------------------------------------
    /// Creation time of the movie in seconds since 1904-01-01 UTC (0 when
    /// the container carries none).
    [[nodiscard]] std::uint64_t creationTime1904() const noexcept { return m_creationTime1904; }

    // ---- prefs -------------------------------------------------------------
    /// Adopt a prefs blob received from the host.  Rebuilds the colour
    /// parameters, the stabilisation setup and the calibration selection when
    /// the relevant fields changed, and drops the frame cache when the output
    /// would differ.  Passing null keeps the current blob (some selectors do
    /// not carry prefs).  Takes lock() itself.
    void applyPrefs(const void* bytes, std::size_t length);

    /// Adopt a newly translated prefs blob directly from OpenOSV Source
    /// Settings (`PF_Cmd_TRANSLATE_PARAMS_TO_PREFS` or `PF_Cmd_SEQUENCE_SETUP`
    /// via `OsvEngine_PublishSourceSettings`), minting a fresh publisher token
    /// so this edit immediately supersedes any older lingering instance in the
    /// direct-GPU engine registry and is returned by the next
    /// `imPerformSourceSettingsCommand`.  Takes lock() itself.
    void applyPrefsFromSourceSettings(const PrefsBlob& incoming);

    /// True once `applyPrefsFromSourceSettings` has applied live settings from
    /// the OpenOSV Source Settings effect to this instance.  While true, host
    /// selectors that pass a stale `rec->prefs` / `info->prefs` buffer (when
    /// Premiere invoked `PF_Cmd_TRANSLATE_PARAMS_TO_PREFS` with a null or
    /// temporary `extra->prefsPC`) read `prefs()` instead of reverting the
    /// instance back to the pre-edit host buffer.
    [[nodiscard]] bool hasSourceSettingsPrefs() const noexcept {
        return m_hasSourceSettingsPrefs.load(std::memory_order_acquire);
    }

    /// The blob currently in force (defaults before the first applyPrefs()).
    /// Takes lock() itself.
    [[nodiscard]] PrefsBlob prefs() const;

    // ---- the same two, for a caller that already holds lock() -------------
    //
    // m_mutex is a plain std::mutex, so a locking method called from inside
    // the lock throws system_error("resource deadlock would occur") on MSVC
    // rather than blocking.  Every entry point therefore uses exactly one of
    // the two forms: the plain one when it holds no lock, the *Locked one
    // when it does.  (A recursive_mutex would hide the mistake instead of
    // making it impossible, and would let a half-updated instance be observed
    // from a nested call.)
    void applyPrefsLocked(const void* bytes, std::size_t length);
    [[nodiscard]] PrefsBlob prefsLocked() const noexcept;

    /// The colour block the clip's frames are encoded with, as applyPrefs()
    /// built it from the prefs in force.  osvtool tags its stills and video
    /// from it (a PQ still records the peak its highlights were rolled into).
    /// Takes lock() itself.
    [[nodiscard]] OsvColorParams colorParams() const;

    // ---- rendering ---------------------------------------------------------
    /// Decode + stitch frame `index` at `geometry`.  `draft` (a thumbnail, a
    /// prefetch, low quality, playback that is already falling behind) means
    /// the frame MEASURES nothing - no anchor is decoded, no analysis solved
    /// or queued - but renders with every correction the caches already hold
    /// for its bucket and its glide partner, so it looks like a parked frame
    /// of the same bucket once that bucket is measured, and is never final
    /// while anything it needs is missing.  `purpose` decides whether a
    /// missing measurement is made now (Exact) or queued for the background
    /// worker (Interactive) - see RenderPurpose.
    ///
    /// The returned image is owned by the instance's frame cache and stays
    /// valid until the next renderFrame() call on this instance, so the
    /// caller must copy it out before releasing the lock.  The cache reuses
    /// one allocation across frames, so a stale pointer would read the NEXT
    /// frame's pixels, not freed memory - still wrong, hence the rule.
    ///
    /// `outputTransfer` is an OSV_TRANSFER_* id that overrides the clip's own
    /// output transfer for THIS frame only (the host's Rec.709 connection
    /// space), or a negative value for the clip's Source Settings choice.
    /// It never touches the prefs: an override that went through
    /// applyPrefsLocked() would be published to the direct-path engine as
    /// if the user had changed the clip, and would reset every analysis.
    ///
    /// Turns the frame's stitch job into another OUTPUT before it is rendered.
    using JobRetarget = std::function<Status(render::RenderJob&)>;

    /// The caller MUST hold lock() for the whole call and for its use of the
    /// returned reference.  When `retarget` is non-empty, it rewrites the
    /// built RenderJob's output fields (e.g. a direct-view virtual camera for
    /// AMD HIP / OpenCL OpenFX Source) and bypasses the equirect frame cache.
    [[nodiscard]] Result<const render::ImageRGBAf*> renderFrame(std::uint32_t index, const OutputGeometry& geometry,
                                                                bool draft,
                                                                RenderPurpose purpose = RenderPurpose::Exact,
                                                                int outputTransfer = -1,
                                                                const JobRetarget& retarget = {});

    /// Render one frame directly into tightly-packed 16-bit little-endian RGB
    /// (`width * height * 6` bytes, matching FfmpegPipeWriter's rgb48le layout)
    /// when the active renderer supports GPU-side rgb48le packing (e.g. AMD HIP).
    /// Returns `true` when `outRgb48` was written, or `false` when the active
    /// renderer does not support rgb48le output (caller should use renderFrame()).
    /// When `prefetchNextSample` is set, the next sequential frame's decode is
    /// overlapped asynchronously with this frame's GPU stitch/readback.
    ///
    /// The caller MUST hold lock() for the whole call.
    [[nodiscard]] Result<bool> renderFrameRgb48(std::uint32_t index, const OutputGeometry& geometry, bool draft,
                                                RenderPurpose purpose, render::Rgb48Buffer& outRgb48,
                                                int outputTransfer = -1,
                                                std::optional<std::uint32_t> prefetchNextSample = std::nullopt);

    /// True when the active renderer for this clip supports GPU-side 10-bit
    /// 4:2:0 P010LE packing (renderFrameP010).  Caller MUST hold lock().
    [[nodiscard]] bool rendererSupportsP010();

    /// Render one frame directly into tightly-packed 10-bit 4:2:0 P010LE
    /// (`width * height * 3` bytes, even width and height, limited/TV range)
    /// when the active renderer supports GPU-side P010 packing (e.g. AMD HIP).
    /// Returns `true` when `outP010` was written, or `false` when unsupported.
    ///
    /// The caller MUST hold lock() for the whole call.
    [[nodiscard]] Result<bool> renderFrameP010(std::uint32_t index, const OutputGeometry& geometry, bool draft,
                                               RenderPurpose purpose, render::Rgb48Buffer& outP010,
                                               int outputTransfer = -1,
                                               std::optional<std::uint32_t> prefetchNextSample = std::nullopt);

    /// Caller-owned CUDA device p010le planes (e.g. an FFmpeg AV_PIX_FMT_CUDA
    /// NVENC surface) for zero-copy VRAM-to-NVENC export.
    struct CudaP010Target {
        std::uint16_t* y = nullptr;
        std::size_t yPitchBytes = 0;
        std::uint16_t* uv = nullptr;
        std::size_t uvPitchBytes = 0;
    };

    /// Zero-copy NVDEC -> CUDA VRAM stitch directly into caller-owned CUDA
    /// device p010le planes (no D2H readback).  Returns true when rendered on
    /// CUDA, false if the active renderer is not CUDA or dimensions are odd.
    /// Caller holds lock().
    [[nodiscard]] Result<bool> renderFrameToCudaP010(std::uint32_t index, const OutputGeometry& geometry, bool draft,
                                                     RenderPurpose purpose, const CudaP010Target& target,
                                                     int outputTransfer = -1,
                                                     std::optional<std::uint32_t> prefetchNextSample = std::nullopt);

    /// Backend that served the last renderFrame() ("cpu", "cuda", "opencl";
    /// empty before the first frame).
    [[nodiscard]] std::string rendererName() const;

    /// Same as rendererName(), for callers that already hold lock().
    [[nodiscard]] const std::string& rendererNameLocked() const noexcept { return m_rendererName; }

    // ---- [WP-IMPORTER] the importer's own frame, straight into the PPix ----
    /// How the importer's own frames reach the host (see renderFrameToHost).
    enum class FramePath : int {
        None = 0,  ///< No frame rendered yet.
        Gpu = 1,   ///< NVDEC -> VRAM -> CUDA stitch in place -> pinned banded readback into the PPix.
        Host = 2,  ///< Decoded to host memory (D3D11VA / NVDEC copy-back / software), uploaded, rendered, copied.
    };

    /// Decode + stitch frame `index` at `geometry` and write it into the host
    /// frame `dst` (a PPix's pixels: bottom-left, `format`).
    ///
    /// Prefers the GPU path: both lenses decoded on NVDEC into VRAM
    /// (video::GpuClipDecoder, in the primary context of the shared CUDA
    /// renderer's device), stitched by that renderer from the device planes
    /// with no upload, and streamed back through GpuReadback's pinned bands,
    /// each band converted into `dst` while the next is in flight.  The
    /// parameter block is built exactly as renderFrame() builds it, from the
    /// same analysis caches, so both paths stitch identically.
    ///
    /// Falls back to renderFrame() + PixelCopy (the host path) whenever the
    /// GPU path cannot serve the clip: no CUDA renderer (prefs choose CPU /
    /// OpenCL, or no NVIDIA GPU), a stream NVDEC does not take (the LRF
    /// proxy, 8-bit), OPENOSV_IMPORTER_NO_GPU_DECODE=1, or a GPU failure on
    /// this frame (three in a row switch the clip to the host path for good).
    ///
    /// The caller MUST hold lock() for the whole call.  `draft`, `purpose`
    /// and `outputTransfer` mean exactly what they mean for renderFrame().
    [[nodiscard]] Status renderFrameToHost(std::uint32_t index, const OutputGeometry& geometry, bool draft,
                                           RenderPurpose purpose, const pixelcopy::HostFrame& dst,
                                           pixelcopy::HostPixelFormat format, int outputTransfer = -1);

    /// The path that served the most recent renderFrameToHost() - readable
    /// without the lock (imAnalysis reports it).
    [[nodiscard]] FramePath lastFramePath() const noexcept {
        return static_cast<FramePath>(m_lastFramePath.load(std::memory_order_relaxed));
    }

    /// [WP-STEADY] Whether the most recent renderFrameToHost() rendered the
    /// frame's final pixels (false: an Interactive request made do with a
    /// stand-in analysis).  The caller holds lock() - the same lock the
    /// render ran under - so this describes exactly that frame.  A stand-in
    /// must not go into the host's frame cache, or replaying the section would
    /// keep showing it after the real analysis landed.
    [[nodiscard]] bool lastRenderExact() const noexcept { return m_lastRenderExact; }

    /// [WP-M] Forget the one-frame render cache (m_lastFrame), so the next
    /// renderFrame() of the same frame builds it again from the analysis
    /// caches - what a tool re-asking a non-final frame needs, since the
    /// cache would otherwise hand back the same non-final pixels until a
    /// mesh field lands.  The analysis caches are untouched.  The caller
    /// MUST hold lock().
    void dropRenderedFrame() noexcept { m_lastFrame.frameIndex = RenderedFrame::kNoFrame; }

    /// Start an asynchronous 1-frame host decode prefetch for `nextSample`
    /// when a plug-in detects sequential playback or export (e.g. DaVinci
    /// Resolve Deliver on AMD HIP / OpenCL).  No-op when `nextSample` is out
    /// of range or the host reader is not open.  Caller MUST hold lock().
    void hintSequentialPrefetchLocked(std::uint32_t nextSample);

    /// The last sample a sequential render will ask for, so its look-ahead
    /// (startSequentialLookaheadLocked) decodes and measures nothing past it.
    /// Default: the end of the clip.  Caller MUST hold lock().
    void setSequentialEndLocked(std::uint32_t lastSample) noexcept { m_sequentialEnd = lastSample; }

    /// @brief The float frame the most recent renderFrameToHost() converted
    /// into the host's buffer, for the importer's delivery check.
    ///
    /// Non-null only when that render took the HOST path (the GPU path
    /// streams its bands straight into the buffer, with no float frame on
    /// the host) and the frame cache still holds exactly frame `index` at
    /// `geometry` - which it does for the whole of the lock() hold the render
    /// ran under, since nothing else writes the cache without the lock.
    /// Read-only; never renders.  The caller MUST hold lock().
    ///
    /// @param index     The clip's own (source) frame the render was asked
    ///                  for - the index passed to renderFrameToHost(), i.e.
    ///                  sourceFrameFor() of the host's frame, NOT the host's
    ///                  timeline index (the two differ for an .LRF presented
    ///                  as its .OSV's proxy and for a clip that dropped frames).
    /// @param geometry  The size it was delivered at.
    /// @return The frame, or nullptr.
    [[nodiscard]] const render::ImageRGBAf* lastHostFrameLocked(std::uint32_t index,
                                                                const OutputGeometry& geometry) const noexcept {
        if (lastFramePath() != FramePath::Host || m_lastFrame.frameIndex != index ||
            !(m_lastFrame.geometry == geometry) || !m_lastFrame.image.valid()) {
            return nullptr;
        }
        return &m_lastFrame.image;
    }

    // ---- [WP-V-GPU] the stitched frame, left on the GPU for a caller -------
    //
    // An OpenFX host that hands only CPU images (VEGAS Pro) would otherwise
    // get the sphere through renderFrame(): stitched on the GPU, all of it
    // read back (288 MB at 6K), then framed on the CPU.  renderFrameToDevice
    // stitches exactly what renderFrame() stitches and hands the result to
    // the caller WHILE IT IS STILL IN VRAM, so the caller frames, levels and
    // packs it there and reads back only the finished view
    // (plugins/ofx/OfxGpuView.h).

    /// The shared CUDA renderer's output for one frame, valid only during the
    /// DeviceFrameConsumer call it is handed to.
    struct DeviceFrame {
        const void* data = nullptr;   ///< Device address of the TOP-left pixel: float R,G,B,A rows, top-down.
        std::size_t pitchBytes = 0;   ///< Byte distance between two rows.
        std::uint32_t width = 0;      ///< geometry.width.
        std::uint32_t height = 0;     ///< geometry.height.
        int deviceIndex = -1;         ///< CUDA ordinal of the renderer; the memory is in its PRIMARY context.
        void* cuContext = nullptr;    ///< That primary context (CUcontext), current during the call.
        bool exact = true;            ///< False when an Interactive request was served a stand-in analysis.
        bool decodedOnGpu = false;    ///< True: NVDEC into VRAM; false: decoded on the host and uploaded.
    };

    /// Receives the stitched frame.  It runs with the renderer's output lock
    /// held (cudaRendererOutputMutex()), so it should only queue its GPU work
    /// and wait until that work has READ the frame - no readback, no host
    /// work it could do afterwards.  Its Status is returned as the render's.
    using DeviceFrameConsumer = std::function<Status(const DeviceFrame&)>;

    /// Decode + stitch frame `index` at `geometry` (an equirect: `view` must
    /// be unset) on the shared CUDA renderer and hand the device result to
    /// `consume`, without reading a pixel back.
    ///
    /// The job is built by the same function renderFrame() uses
    /// (buildEquirectJob), from the same analysis caches, so the frame is the
    /// one renderFrame() returns for the same arguments.  The lenses decode
    /// on NVDEC into VRAM (the importer frame path's decoder and state, see
    /// renderFrameToHost) or, when NVDEC cannot serve the clip (the LRF
    /// proxy, a clip whose NVDEC path was disabled), on the host and are
    /// uploaded by the renderer - either way the stitch and everything after
    /// it stay on the GPU.
    ///
    /// Returns true when `consume` ran and succeeded; false - with the reason
    /// in `whyNot` when given - when this path does not apply (the clip's
    /// renderer is not CUDA, a build without CUDA); an Error when it was
    /// tried and failed (three NVDEC failures in a row move the clip to host
    /// decoding, as renderFrameToHost does).  The caller MUST hold lock() for
    /// the whole call.  `draft`, `purpose` and `outputTransfer` mean exactly
    /// what they mean for renderFrame().
    ///
    /// `retarget`, when given, rewrites the job's output before the render
    /// (see JobRetarget): `geometry` is then only the equirect the stitch is
    /// planned for (its size is what the analyses' tables are built against),
    /// and the consumer receives the retargeted output instead.
    ///
    /// A frame the host decoder already decoded for the previous call is
    /// reused rather than decoded again: an .LRF proxy at half the .OSV's
    /// rate is asked for each of its frames twice in a row, and the host
    /// decoder can only answer a repeat with a seek and a GOP re-decode.
    [[nodiscard]] Result<bool> renderFrameToDevice(std::uint32_t index, const OutputGeometry& geometry, bool draft,
                                                   RenderPurpose purpose, int outputTransfer,
                                                   const DeviceFrameConsumer& consume, std::string* whyNot = nullptr,
                                                   const JobRetarget& retarget = {});
    // ---- [/WP-V-GPU] ----------------------------------------------------------

    // ---- the direct GPU path (docs/DIRECT_GPU.md) --------------------------
    /// One frame for the direct renderer: both lenses decoded on NVDEC into a
    /// caller's CUDA context and the stitch state that goes with them.
    struct DirectFrame {
        /// Pins the decoded pair in the decoder's VRAM cache.  The planes in
        /// `job` point into it; they stay valid until the lease is released.
        video::GpuFrameLease lease;
        /// The stitch block exactly as the equirect path builds it for this
        /// frame (rig, colour, blend, gains, seam table or warp grid,
        /// stabilisation folded into Rout, equirect mode), the lens planes as
        /// DEVICE pointers (planesOnDevice), and the seam table / warp grid
        /// as host vectors for the caller to upload.
        render::RenderJob job;
        /// False when an Interactive request was served a stand-in analysis.
        bool exact = true;
    };

    /// Decode frame `index` into `cuContext` and build its stitch state.
    ///
    /// `cuContext` must be current on the calling thread (the engine pushes
    /// it): the analyses shade their bands from the device frames in that
    /// context.  `outputTransfer` is an OSV_TRANSFER_* id for the colour
    /// block, or a negative value for the clip's own Source Settings choice.
    /// Shares every analysis cache with renderFrame().  The caller MUST hold
    /// lock().
    [[nodiscard]] Result<DirectFrame> directFrame(std::uint32_t index, void* cuContext, RenderPurpose purpose,
                                                  int outputTransfer);

    /// Mark this instance as the engine's own (not one Premiere opened), so
    /// its prefs changes are not published back to the engine registry.
    void setEngineOwned(bool owned) noexcept { m_engineOwned = owned; }

    // ---- sharing the card between a host's many clips ----------------------
    // Premiere quiets the clips it is not reading; an OpenFX host never says
    // so, and every generator keeps its engine - and its NVDEC decoders and
    // frame cache, 1 GB or more - for as long as its timeline exists.

    /// Called by renderFrameToDevice() when it needs a GPU decoder and the
    /// card is short of memory: free what other clips hold, until `enough()`.
    /// Runs with THIS clip's lock() held, so it may only try_lock others.
    using DecoderRoomHook = std::function<void(const std::function<bool()>& enough)>;
    void setDecoderRoomHook(DecoderRoomHook hook) { m_decoderRoomHook = std::move(hook); }

    /// Note that the host just asked this clip for a frame.
    void markUsed() noexcept { m_lastUse.store(std::chrono::steady_clock::now(), std::memory_order_relaxed); }
    /// When it last did (the epoch for a clip never asked).
    [[nodiscard]] std::chrono::steady_clock::time_point lastUse() const noexcept {
        return m_lastUse.load(std::memory_order_relaxed);
    }

    /// Give back the video decoders and their frame caches; the next frame
    /// reopens them.  The file, the analyses and the settings stay.  True when
    /// there was a GPU decoder to release.  Caller holds lock().
    bool releaseDecodersLocked() noexcept;
    void setRenderDeviceOverride(std::string device) { m_renderDeviceOverride = std::move(device); }

    /// Optional CLI hardware-decode override (`--hw none|d3d11va|cuda|auto`).
    /// Unset keeps the plug-in engine's default preference order (D3D11VA -> CUDA -> CPU).
    void setHwDecodeOverride(std::optional<video::HwAccel> hw) noexcept { m_hwDecodeOverride = hw; }
    [[nodiscard]] bool engineOwned() const noexcept { return m_engineOwned; }

    /// Record or query the opaque host prefs buffer address (`info->prefs` in
    /// `imGetInfo8`) associated with this clip instance.  Stored as an integer
    /// token only (never dereferenced) so `OsvEngine_PublishSourceSettings`
    /// can match `extra->prefsPC` to the owning clip instance.
    void setHostPrefsBuffer(const void* prefsPC) noexcept {
        m_hostPrefsBuffer.store(reinterpret_cast<std::uintptr_t>(prefsPC), std::memory_order_relaxed);
    }
    [[nodiscard]] std::uintptr_t hostPrefsBuffer() const noexcept {
        return m_hostPrefsBuffer.load(std::memory_order_relaxed);
    }

    // ---- [WP-DEFAULTS] the per-user defaults a new clip starts from --------
    /// Start this instance from `prefs` - the user's saved Source Settings
    /// defaults (plugins/common/UserDefaults.h) - instead of
    /// PrefsBlob::defaults().
    ///
    /// For a clip that already has stored settings this is only a starting
    /// point: the host hands the stored blob to the next prefs-carrying
    /// selector (imGetInfo8 follows imOpenFile8) and it replaces the seed
    /// before anything is rendered.  For a NEW clip the host has no blob, so
    /// the seed is what the clip is decoded with until the Source Settings
    /// effect or the dialog stores one.
    ///
    /// Only a fresh instance can be seeded: once it has parsed the clip,
    /// built anything from its prefs or adopted a host blob, the call
    /// changes nothing and returns false (re-seeding then would silently
    /// re-stitch a clip under the user).  `source` names the file the
    /// defaults came from, for the one log line a new clip gets; empty means
    /// the built-in defaults, which need no announcement.  Takes lock().
    bool seedStartingPrefs(const PrefsBlob& prefs, std::string source);

    /// True exactly once per instance: when it is still running on seeded
    /// user defaults because the host has given it no stored settings, i.e.
    /// the clip is new.  `source` then receives the file the defaults came
    /// from.  False for a clip with stored settings, for an instance seeded
    /// with the built-in defaults, and on every call after the first true.
    /// Takes lock().
    [[nodiscard]] bool takeUserDefaultsNotice(std::string& source);
    // ---- [/WP-DEFAULTS] -----------------------------------------------------

    /// The per-instance lock.  Every entry point that decodes, renders or
    /// touches the reader takes it.
    [[nodiscard]] std::mutex& lock() noexcept { return m_mutex; }

    /// Human-readable summary for imAnalysis (camera, mode, colour, lens,
    /// frame rate, calibration slot).  CR/LF line endings as the host wants.
    [[nodiscard]] std::string analysisText() const;

    /// The "Camera settings (as recorded)" block of analysisText(): ISO,
    /// shutter (with its shutter angle at the clip's frame rate), aperture,
    /// white balance, metered light value and sensor temperature, read from
    /// the djmd metadata of the first, middle and last frame.  Caller holds
    /// m_mutex.  `line` appends one line.
    void appendCameraSettingsLocked(const std::function<void(const std::string&)>& line) const;

    /// Diagnostics gathered while opening (calibration warnings, scaling
    /// notes); written to the log once after open().
    [[nodiscard]] const std::vector<std::string>& notes() const noexcept { return m_notes; }

    /// Number of imGetSourceVideo calls served so far (drives the "log the
    /// first few requests" rule).
    ///
    /// Atomic rather than lock-guarded: Premiere issues imGetSourceVideo for
    /// one clip from several decode threads at once and the handler bumps
    /// this BEFORE it takes the instance lock, so a plain ++ is a genuine
    /// read-modify-write race.  The counter takes part in no invariant with
    /// the rest of the instance, so an atomic is both sufficient and free -
    /// relaxed ordering, because nothing is published through it.
    [[nodiscard]] std::uint64_t videoRequestCount() const noexcept {
        return m_videoRequests.load(std::memory_order_relaxed);
    }
    void noteVideoRequest() noexcept { m_videoRequests.fetch_add(1, std::memory_order_relaxed); }

    /// Which rendered frames imGetSourceVideo's delivered-row self-check
    /// looks at: the first few of every delivered size, format and quality
    /// (rowcheck::FrameBudget).  NOT thread-safe; caller holds m_mutex.
    [[nodiscard]] rowcheck::FrameBudget& rowCheckBudgetLocked() noexcept { return m_rowCheckBudget; }

    /// The request sizes imGetSourceVideo has already offered its "delivering
    /// the nearest size" line for (rowcheck::SeenSizes).  Lock-free, because
    /// the handler asks it before it takes the instance lock - and before the
    /// cache lookup, so a repeat request costs a few loads and no string.
    [[nodiscard]] rowcheck::SeenSizes& loggedRequestSizes() noexcept { return m_loggedRequestSizes; }

    /// The importer id Premiere assigns this instance (imFileOpenRec8 ::
    /// inImporterID, mirrored into imImageInfoRec::importerID).  It keys
    /// every PPix cache entry, so a zero id means "do not use the cache".
    ///
    /// Atomic for the same reason: it is written from imGetInfo8 and
    /// imOpenFile8 and read from imGetSourceVideo, none of which hold the
    /// instance lock at that point.  A torn read here would silently produce
    /// a wrong cache key.
    [[nodiscard]] std::uint32_t importerId() const noexcept { return m_importerId.load(std::memory_order_relaxed); }
    void setImporterId(std::uint32_t id) noexcept {
        if (id != 0) {
            m_importerId.store(id, std::memory_order_relaxed);
        }
    }

    /// Extra memory the instance holds while open, reported through
    /// imFileOpenRec8::outExtraMemoryUsage so the host's cache accounting is
    /// not blind to our decoders and frame cache.
    [[nodiscard]] std::size_t extraMemoryUsage() const noexcept;

private:
    /// Parse the container, metadata, calibration and rig (once).
    [[nodiscard]] Status parseOnce();

    /// Create the DualStreamReader if it does not exist yet, on the fastest
    /// decode back-end this machine offers (see the implementation for the
    /// order and why random access is what decides it).
    [[nodiscard]] Status ensureReader();

    /// Decode frame `index` from both lenses.  If a hardware decoder fails,
    /// the clip is switched to software decoding for good and the frame is
    /// retried once, so a driver hiccup costs one slow frame instead of a
    /// "media offline" in the Program Monitor.
    [[nodiscard]] Result<video::FramePair> readPair(std::uint32_t index);

    /// [WP-REOPEN] The importer frame path's NVDEC decoder for `options`: a
    /// warm one parked in video::GpuDecoderPool by an earlier quiet / close
    /// of this exact file version when there is one whose context is
    /// `expectedContext` (`warm` = true), else a newly opened one.  The
    /// GpuDecoderOptions must name no caller context (only primary-context
    /// decoders are ever parked).  Caller holds m_mutex.
    [[nodiscard]] Result<std::unique_ptr<video::GpuClipDecoder>> takeOrOpenGpuDecoder(
        const video::GpuDecoderOptions& options, void* expectedContext, bool& warm);

    /// The body of audio() / audioLocked(); assumes the lock is held.
    [[nodiscard]] AudioDecoder* audioImpl();

    /// Recompute m_color from the current prefs.
    void rebuildColor();

    /// Re-select the calibration set and rebuild the rig for the current
    /// prefs (calibration slot).  Cheap; only runs when the slot changed.
    [[nodiscard]] Status rebuildRig();

    /// Build (or rebuild) the attitude track for the current stabilisation
    /// mode.  A clip without IMU samples silently degrades to no
    /// stabilisation and records a note.
    void rebuildStabilization();

    /// Body-from-world correction for a frame index (identity when off).
    [[nodiscard]] Mat3d stabilizationFor(std::uint32_t frameIndex) const;

    /// [WP-PHOTO] Recompute m_renderBlend from m_blend and the prefs' seam
    /// edge inset.  Cheap (a few assignments); called by the render builders
    /// so the render blend can never lag a prefs or calibration change.
    void refreshRenderBlend() noexcept;

    /// What applyAnalyses() put into the builder.
    struct AnalysisOutcome {
        bool parallaxApplied = false;  ///< A 2-D warp grid (own, blended or borrowed) was applied.
        /// False when an Interactive request was served a stand-in (a
        /// neighbouring bucket's grid) because its own measurement is still
        /// running in the background; an Exact request must never reuse it.
        bool exact = true;
    };

    /// Run - or fetch from the per-bucket caches - the per-frame stitch
    /// analyses for frame `index` and apply them to `builder`: the one
    /// correction field of the seam band (the mesh warp, bucketed, measured
    /// synchronously for an Exact request and in the background for an
    /// Interactive one; with Parallax Grid off, the 1-D seam table instead),
    /// and the exposure gains.  `draft` measures nothing and applies what
    /// the caches hold, exactly as renderFrame documents.
    ///
    /// `pair` may hold host frames (the equirect path) or device-resident
    /// frames (the direct GPU path); the analyses shade their bands from
    /// whichever the frames are, and the two paths share every cache.
    ///
    /// The caller MUST hold lock().  Failures of an individual analysis are
    /// logged and leave that correction out - they never fail the frame.
    [[nodiscard]] AnalysisOutcome applyAnalyses(std::uint32_t index, const video::FramePair& pair, bool draft,
                                                RenderPurpose purpose, ThreadPool& pool,
                                                render::RenderParamsBuilder& builder);

    // ---- [WP-TEMPORAL] anchored, order-independent per-bucket analyses --------
    //
    // Every per-bucket analysis (the mesh field, seam table, carved seam,
    // gains, photometric field, lens shading) is measured on its bucket's
    // ANCHOR, the bucket's first frame, whatever frame of the bucket was asked
    // for first.  An Exact request decodes the anchor when it is another
    // frame, and also measures the previous bucket (the glide partner) when
    // that is missing, so an exact frame is the same whether it was rendered
    // alone, after a jump, or in the middle of an export.  An Interactive
    // request measures on the anchor only when it costs nothing (it is the
    // frame itself, or already in the NVDEC cache).
    //
    // [WP-M] PLAYBACK == PARKED.  Once a bucket's field is measured on its
    // anchor, every frame of it renders the same in an Interactive request as
    // in an Exact one: the field, its glide partner and the carved seam all
    // come from the anchored caches (the carve from the anchor's own bands,
    // kept for a few buckets, so a frame after the anchor can carve it too).
    // A frame whose bucket is not measured yet renders the previous bucket's
    // field (the temporal prior) and is non-final, then final once measured.
    // The mesh field's temporal prior is the previous bucket's field solved
    // ALONE (MeshWarpResult::alone): every field depends on two anchors and
    // never on the order frames were asked for, so a cold Exact landing
    // measures at most three anchors (its bucket, the glide partner, and the
    // partner's prior).
    //
    // THE STAND-IN LANE (a twin of the caches that only Interactive requests
    // read, always non-final) measures on the FRAME ITSELF only where nothing
    // anchored exists yet for the frame's bucket or the one before it: the
    // first frames of playback that began without a parked frame, and
    // playback that never meets an anchor (a 59.94 clip on a 29.97 timeline
    // asks for odd frames only, on the host decode path where an anchor is
    // never free).  Without it such playback would render no correction at
    // all; with anything anchored in reach the anchored data wins.  An Exact
    // frame never sees a measurement taken on another frame of its bucket.

    /// One decoded anchor frame, and the lease that pins it in VRAM when it
    /// came from the NVDEC decoder.
    struct AnalysisFrame {
        video::FramePair pair;
        video::GpuFrameLease lease;
    };

    /// The decoded frames of bucket `bucket`'s anchor for this applyAnalyses
    /// call: `pair` itself when `index` IS the anchor, else the anchor decoded
    /// the way `pair` was (the analysis GPU decoder for device frames, the
    /// host reader otherwise) and kept in m_analysisFrames until the call
    /// ends.  With `decode` false only a free anchor is returned (the frame
    /// itself, or one already in the NVDEC cache).  nullptr when the anchor
    /// is not available that cheaply or cannot be decoded (logged once per
    /// bucket).  Caller holds m_mutex.
    [[nodiscard]] const video::FramePair* anchorPairLocked(std::uint32_t bucket, std::uint32_t index,
                                                           const video::FramePair& pair, bool decode);

    /// One bucket's seam correction: its mesh field with Parallax Grid on
    /// (the WHOLE correction - the kernel's 1-D seam shift carries nothing
    /// under it), its seam table with Parallax Grid off (or nothing).
    /// `known` is false while it has not been measured.
    struct BucketCorrection {
        bool known = false;
        /// Not the bucket's final correction: its field solved without the
        /// temporal prior (the prior is not settled yet) or one from the
        /// stand-in lane.  An Interactive frame that renders it is not final.
        bool standIn = false;
        /// The mesh field (render::MeshWarp.h); null with Parallax Grid off,
        /// or when the bucket's measurement failed (it then renders
        /// uncorrected, which the glide fades in and out of).
        std::shared_ptr<const render::ParallaxWarpGrid> grid;
        /// Parallax Grid off: the bucket's seam table (empty when none).  A
        /// copy (~8 KB), so a cache trim can never pull it from under the
        /// render.
        std::vector<float> table;
        /// Per-column confidence of `table` (SeamProfile::confidence, same
        /// length; empty with the table).  The glide steps a column to the
        /// newer table only where both buckets' measurements are confident
        /// (render::blendSeamTables).
        std::vector<float> tableConfidence;
    };

    /// One bucket's cached seam table and the per-column confidence of the
    /// measurement it came from (render::SeamProfile).
    struct SeamTableEntry {
        std::vector<float> shiftDeg;    ///< The table (degrees per band column).
        std::vector<float> confidence;  ///< 0..1 per column, same length.
    };

    /// How far a per-bucket lookup may go to fill a missing measurement.
    enum class AnchorMeasure {
        /// Exact: decode the anchor if needed and measure synchronously - the
        /// mesh after settling its temporal prior (the previous bucket's
        /// field solved alone, measured on ITS anchor when missing).
        Now,
        /// Interactive, own bucket: measure from a free anchor (the mesh in
        /// the background).  Without one, and with nothing anchored for this
        /// bucket or the one before it, measure on the frame itself into the
        /// stand-in lane (see the [WP-M] note above).
        IfFree,
        /// Interactive glide partner, and EVERY bucket of a draft: what is
        /// cached, the stand-in lane included - never a measurement.
        LookUp,
        Cached,  ///< Exact, already measured: what the anchored caches hold, nothing more.
    };

    /// Measure (as `how` allows) and return bucket `bucket`'s correction for
    /// frame `index`'s render: the mesh field on the anchor (Parallax Grid
    /// on), its seam table measured too as the mesh's prior when Seam Search
    /// is on; the seam table alone with Parallax Grid off.  An Interactive
    /// request may get a non-final correction (marked standIn): the field
    /// solved without its temporal prior, or the stand-in lane's.  With Now
    /// and an anchor that cannot be decoded, the bucket of the frame itself
    /// (`bucket` holding `index`) is measured on `pair` instead, so it never
    /// loses its correction.  Caller holds m_mutex.
    [[nodiscard]] BucketCorrection bucketCorrectionLocked(std::uint32_t bucket, std::uint32_t index,
                                                          const video::FramePair& pair, bool wantParallax,
                                                          bool wantSeam, AnchorMeasure how, ThreadPool& pool);

    // ---- [WP-M] the mesh measurement, split like the old grid's ----------------
    /// One bucket's mesh measurement as it is stored (m_meshes).
    struct BucketMesh {
        /// The anchor was measured: `alone` is settled (null after a failed
        /// measurement), so the next bucket's temporal prior is too.
        bool measured = false;
        /// `field` is the bucket's final field: solved with the previous
        /// bucket's `alone` as its temporal prior (none at bucket 0, or after
        /// a failed one).  Null with `final` set: the measurement failed and
        /// the bucket renders uncorrected.
        bool final = false;
        std::shared_ptr<const render::ParallaxWarpGrid> field;
        /// The bucket's field solved alone (no temporal prior): the NEXT
        /// bucket's temporal prior.
        std::shared_ptr<const render::ParallaxWarpGrid> alone;
    };

    /// What one mesh measurement produced (solveMeshJob).
    struct MeshJobResult {
        /// The field; when the measurement failed, the seam table's lift if
        /// the bucket's table was measured (the field "nothing measured"
        /// gives), else null.
        std::shared_ptr<const render::ParallaxWarpGrid> field;
        std::shared_ptr<const render::ParallaxWarpGrid> alone;  ///< The field alone; as `field` on failure.
        std::string summary;  ///< MeshWarpReport::summary(), or why it failed.
        std::string failure;  ///< Non-empty when it failed.
        double ms = 0.0;      ///< Lines + flows + solve.
        double solveMs = 0.0; ///< The solve alone (MeshWarpReport::totalMs).
    };

    /// Exact: measure bucket `bucket`'s mesh on its anchor now - after
    /// measuring the previous bucket's anchor (alone) when its temporal prior
    /// is not settled.  `ownFallback`: measure on `pair` when the anchor
    /// cannot be decoded (the frame's own bucket).  Caller holds m_mutex.
    void measureMeshNowLocked(std::uint32_t bucket, std::uint32_t index, const video::FramePair& pair,
                              bool wantSeam, ThreadPool& pool);

    /// Measure bucket `bucket` on its anchor now (decoding it), with the
    /// temporal prior m_meshes holds; `ownFallback` as above.  Caller holds
    /// m_mutex.
    void measureMeshOnAnchorLocked(std::uint32_t bucket, std::uint32_t index, const video::FramePair& pair,
                                   bool wantSeam, bool ownFallback, ThreadPool& pool);

    /// The anchored seam table of bucket `bucket`, searched on `source` when
    /// not cached (nullptr when the search failed).  Caller holds m_mutex.
    const SeamTableEntry* anchoredSeamTableLocked(std::uint32_t bucket, const video::FramePair& source,
                                                  ThreadPool& pool);

    /// The mesh parameters for the current prefs and rig (the measurement
    /// block is parallaxParamsLocked()).  Caller holds m_mutex.
    [[nodiscard]] render::MeshWarpParams meshParamsLocked() const noexcept;

    /// The NVDEC decoder the frame being analysed came from (directFrame and
    /// the GPU frame path set it around their applyAnalyses call), so an
    /// anchor of a device frame is decoded the same way.  Null on the host
    /// path.  Guarded by m_mutex.
    video::GpuClipDecoder* m_analysisGpuDecoder = nullptr;
    /// Anchors decoded during the current applyAnalyses call, by frame index;
    /// cleared when it returns (an 8K pair is ~180 MB on the host).
    std::map<std::uint32_t, AnalysisFrame> m_analysisFrames;
    /// Buckets whose anchor could not be decoded (logged once each).
    std::set<std::uint32_t> m_anchorFailures;
    /// The glided seam table of the frame being built (its capacity is reused
    /// from frame to frame).
    std::vector<float> m_seamTableFrame;

    // ---- [WP-TEMPORAL] the stand-in lane ------------------------------------
    // What an Interactive frame without a free anchor measured on itself, per
    // bucket, beside the anchored caches (m_meshes, m_seamTables,
    // m_blendSeams, m_gains, m_photo, m_shading).  Read only by Interactive
    // requests, after the anchored entry; never by an Exact one.  Small:
    // playback needs the bucket on screen and the one before it.  Cleared with
    // the anchored caches (resetParallaxLocked, and the rig / shading keys).
    // [WP-M] The mesh field, the seam table and the carve measure into it
    // only where nothing anchored exists for the bucket or the one before it
    // (see "PLAYBACK == PARKED" above).
    /// Mesh fields measured on a frame's own bands (nullptr: the measurement
    /// failed).  Written by the worker, so guarded by m_parallaxMutex.
    std::map<std::uint32_t, std::shared_ptr<const render::ParallaxWarpGrid>> m_standInGrids;
    /// Seams carved on a frame, or through a stand-in correction.  m_mutex.
    std::map<std::uint32_t, std::shared_ptr<const render::BlendSeam>> m_standInSeams;
    /// Seam tables (with their confidence) searched on a frame.  m_mutex.
    std::map<std::uint32_t, SeamTableEntry> m_standInTables;
    /// [WP-M] The anchors' raw analysis bands (renderLensBands at the
    /// parallax band, uncorrected), kept from the mesh measurement for the
    /// carve: carveSeam is exactly renderLensBands + carveSeamFromBands, so a
    /// frame after the anchor carves the anchored seam from these, bit for
    /// bit what an Exact request carves from the decoded anchor.  ~2 MB each,
    /// the last kMaxAnchorBands buckets.  m_mutex.
    std::map<std::uint32_t, std::shared_ptr<const render::LensBands>> m_anchorBands;
    static constexpr std::size_t kMaxAnchorBands = 4;
    /// The band the last anchored seam search rendered, for the mesh prepared
    /// right after it from the same frame: its raw bands are rows of this one
    /// (render::cropLensBands), so they are not rendered twice.  Taken, and
    /// emptied, by prepareMeshJobLocked().  m_mutex.
    render::LensBands m_searchedBands;
    std::uint32_t m_searchedBandsBucket = 0;
    std::uint32_t m_searchedBandsFrame = 0;
    /// Exposure gains measured on a frame (Interactive, or a draft).  m_mutex.
    std::map<std::uint32_t, std::array<Vec3d, 2>> m_standInGains;
    static constexpr std::size_t kMaxStandInCache = 16;

    std::filesystem::path m_path;
    ClipFileHandle m_fileHandle = invalidClipFileHandle();

    mutable std::mutex m_mutex;

    // ---- parsed once, kept across quiet/unquiet ---------------------------
    bool m_parsed = false;
    std::unique_ptr<OsvFile> m_file;
    meta::MetadataTrack m_track;
    meta::FormatInfo m_format;
    meta::CalibrationSet m_calibration;
    geom::LensRig m_rig;
    /// The ANALYSIS blend: the calibrated FOV (195.18 deg) and its 4 deg
    /// feather.  Every measurement (parallax bands, seam search, gain, the
    /// photometric field) uses this one; narrowing it costs parallax quality.
    geom::BlendParams m_blend;
    /// [WP-PHOTO] The RENDER blend: m_blend with the Source Settings seam
    /// edge inset applied (render::insetRenderBlend), used ONLY by the two
    /// render builders (renderFrame, directFrame).  Refreshed from m_blend and
    /// the prefs by refreshRenderBlend() right before each use.
    geom::BlendParams m_renderBlend;
    std::vector<std::string> m_notes;
    std::uint32_t m_frameCount = 0;
    std::uint32_t m_rateNum = 0;
    std::uint32_t m_rateDen = 0;
    std::uint64_t m_creationTime1904 = 0;
    /// [VFR] The clip's own constant-rate timeline (identity - no table - for
    /// a constant-rate clip).  Written once in parseOnce() under the lock and
    /// read-only afterwards, like the timing fields above.
    video::ClipTimeline m_timeline;

    /// [PROXY] The original's timeline this .LRF is presented on (see
    /// isProxy()).  Written once in parseOnce() under the lock and read-only
    /// afterwards, like the timing fields above.
    struct ProxyTimeline {
        bool active = false;
        std::filesystem::path original;    ///< The .OSV beside the .LRF.
        std::uint32_t rateNum = 0;         ///< The original's frame rate rational.
        std::uint32_t rateDen = 0;
        std::uint32_t frameCount = 0;      ///< The original's timeline frame count.
        std::uint32_t originalLensH = 0;   ///< Its lens height: its native equirect is 2x this by this.
        /// The original's first frame on the .LRF's own clock, in seconds
        /// after the .LRF's first frame (the camera's timestamps of the two;
        /// 0 when either file carries none).
        double offsetSeconds = 0.0;
        /// [VFR] Timeline frame -> .LRF sample, built when either file is
        /// variable frame rate (each frame shows the .LRF sample captured
        /// nearest the moment the original shows there).  EMPTY when both
        /// are constant rate: sourceFrameFor() then keeps its rate formula.
        std::vector<std::uint32_t> toSample;
    };
    ProxyTimeline m_proxy;

    /// [PROXY] Present this .LRF on its .OSV's timeline when the .OSV is
    /// beside it and the two cover the same moments.  Caller holds m_mutex,
    /// from parseOnce(), after the clip's own timing is known.
    void adoptProxyTimelineLocked();
    std::int32_t m_audioChannels = 0;
    double m_audioSampleRate = 0.0;
    std::int64_t m_audioDuration = 0;
    std::uint32_t m_audioTrackId = 0;

    /// The calibration choice the current rig was built for, so rebuildRig()
    /// can skip the work when the prefs did not touch it.  The choice rather
    /// than the stored byte: Auto and a forced Native share calibration 0.
    PrefsCalibrationChoice m_rigCalibration = PrefsCalibrationChoice::Auto;
    bool m_rigBuilt = false;

    /// Set once a hardware decoder has failed on this clip: every reader
    /// opened afterwards is software.  Deliberately NOT reset by
    /// releaseHeavy() - a quiet / unquiet does not make a GPU that could not
    /// decode this stream able to, and retrying would pay the failure again.
    /// Cleared only when renderFrameToDevice() gets the clip back on NVDEC,
    /// which proves the hardware can (m_gpuDecodeRetry).
    bool m_hwDecodeFailed = false;

    // ---- heavy, dropped by releaseHeavy() ---------------------------------
    std::unique_ptr<video::DualStreamReader> m_reader;
    /// NVDEC decoders for the direct path, one per CUDA context that asked
    /// (Premiere uses one).  Frames decoded in one context are unusable in
    /// another, which is why this is keyed rather than shared.
    std::map<void*, std::unique_ptr<video::GpuClipDecoder>> m_gpuDecoders;
    /// True for the engine registry's own instance (see setEngineOwned).
    bool m_engineOwned = false;
    /// Opaque address token of the host's settings block (`info->prefs`) for
    /// this clip, used only for pointer-identity matching in
    /// `OsvEngine_PublishSourceSettings`.
    std::atomic<std::uintptr_t> m_hostPrefsBuffer{0};
    /// True once `applyPrefsFromSourceSettings` has delivered authoritative
    /// settings from OpenOSVSourceSettings.aex to this instance.
    std::atomic<bool> m_hasSourceSettingsPrefs{false};

    /// Shared body of `applyPrefsLocked` (`fromSourceSettingsEffect == false`)
    /// and `applyPrefsFromSourceSettings` (`fromSourceSettingsEffect == true`).
    /// Caller holds `m_mutex`.
    void applyPrefsImplLocked(const void* bytes, std::size_t length, bool fromSourceSettingsEffect);

    // ---- [WP-SETTINGS] Source Settings publication (Engine.h) -------------
    /// This instance's publisher token, taken at its first publication
    /// (right after imOpenFile8); 0 until then.  Larger means opened later,
    /// which is how the engine lets the newest instance of a file win.
    std::uint64_t m_settingsPublisher = 0;
    /// True once a blob the HOST handed over has been published from here.
    /// Until then the instance may have run on its defaults (a selector
    /// without prefs) and must publish the host's blob even when it happens
    /// to equal them, or an older instance's settings would stay in force.
    bool m_settingsPublishedFromHost = false;
    /// Publish m_prefs to the engine registry.  `fromHost`: the blob came
    /// from the host (false: the host gave none and the defaults are in
    /// force).  Never publishes from the engine's own instance.  The caller
    /// holds m_mutex.
    void publishSettingsLocked(bool fromHost) noexcept;
    // ---- [/WP-SETTINGS] ----------------------------------------------------

    // ---- [WP-DEFAULTS] seedStartingPrefs() / takeUserDefaultsNotice() ------
    /// The defaults file the starting prefs came from (UTF-8, for the log);
    /// empty when the instance started from the built-in defaults.
    std::string m_defaultsSource;
    /// takeUserDefaultsNotice() has already answered true once.
    bool m_defaultsNoticeTaken = false;
    // ---- [/WP-DEFAULTS] -----------------------------------------------------
    std::unique_ptr<AudioDecoder> m_audio;
    bool m_audioProbed = false;

    // ---- prefs derived ----------------------------------------------------
    PrefsBlob m_prefs = PrefsBlob::defaults();
    OsvColorParams m_color{};
    bool m_colorBuilt = false;
    geom::StabilizationParams m_stabParams;
    std::optional<geom::AttitudeTrack> m_attitude;
    std::vector<Quatd> m_smoothedAttitude;
    Quatd m_referenceAttitude;
    PrefsStabilization m_stabBuiltFor = PrefsStabilization::Off;
    bool m_stabBuilt = false;

    // ---- analysis caches, keyed by BUCKET (render::parallaxBucket) --------
    /// Seam shift table per bucket (only populated when seamSearch is on).
    /// Keyed by bucket rather than frame: the seam search costs ~28 ms and a
    /// shift that changes from one frame to the next is noise, not signal,
    /// so one measurement per kParallaxBucketFrames frames loses nothing and
    /// removes ~7/8 of the cost.  Bounded: entries beyond kMaxAnalysisCache
    /// are dropped (never the one being inserted) so a long timeline cannot
    /// grow the instance without limit.  Each entry carries the per-column
    /// confidence of its measurement for the glide (render::blendSeamTables).
    std::map<std::uint32_t, SeamTableEntry> m_seamTables;
    /// Per-lens linear gains per bucket (gainMatch).  Exposure drifts even
    /// more slowly than the seam, so the same bucketing applies.
    std::map<std::uint32_t, std::array<Vec3d, 2>> m_gains;
    static constexpr std::size_t kMaxAnalysisCache = 256;

    // ---- parallax analysis, shared with the background worker -------------
    //
    // LOCK ORDER: m_mutex, then m_parallaxMutex - never the reverse, and the
    // worker NEVER takes m_mutex.  That last rule is load-bearing:
    // releaseHeavy() holds m_mutex while it joins the worker, so a worker
    // that wanted m_mutex would deadlock the quiet.  Everything below is
    // guarded by m_parallaxMutex alone.

    /// [WP-M] One mesh measurement's inputs, OWNED, so the decoded frame they
    /// were cut from can be released as soon as they exist: everything the
    /// expensive half (lines, flows, solve - solveMeshJob) needs, and nothing
    /// that needs a decoded frame or m_mutex.
    struct ParallaxJob {
        std::uint32_t bucket = 0;
        std::uint32_t sourceFrame = 0;  ///< The frame the bands were cut from (for the log).
        std::uint64_t generation = 0;   ///< m_parallaxGeneration when prepared.
        /// The raw (uncorrected) bands: the lines, the primary flow and every
        /// photometric judgement.  Shared with m_anchorBands for the carve.
        std::shared_ptr<const render::LensBands> bands;
        /// The bands rendered through `prior` - the refined flow's - when
        /// the bucket has a seam table; empty otherwise.
        std::optional<render::LensBands> warped;
        /// The seam table lifted into the mesh (render::liftSeamTable), or
        /// null without a table (the zero prior).
        std::shared_ptr<const render::ParallaxWarpGrid> prior;
        /// The temporal prior: the previous bucket's field solved alone (null
        /// at bucket 0, after a failed measurement, or for an unsettled one).
        std::shared_ptr<const render::ParallaxWarpGrid> previous;
        /// The temporal prior is settled (bucket 0, or the previous bucket's
        /// anchor measured): the result is the bucket's FINAL field.  False:
        /// only the bucket's own field (alone) is stored, and the bucket is
        /// measured again once its prior is known.
        bool finalizes = false;
        render::MeshWarpParams params;
        double bandMs = 0.0;
        /// [WP-TEMPORAL] Cut from a frame other than the bucket's anchor: the
        /// result goes to the stand-in lane (m_standInGrids), not m_meshes.
        bool standIn = false;
        /// Auto following the scene: the clip field the moment's field must
        /// beat, cell by cell, to be rendered (render::preferClipCorrection);
        /// null when the moment's own field renders as solved (Follows scene
        /// chosen, or the clip correction not measured).
        std::shared_ptr<const render::ParallaxWarpGrid> clipField;

        /// Look-ahead: the bands are not cut yet - the worker does that too
        /// (measureAheadBands), from this copy of what the render thread would
        /// have read under m_mutex.  Null for a job whose bands are ready.
        struct Ahead {
            video::FramePair source;  ///< The bucket's anchor, host planes.
            geom::LensRig rig;
            geom::BlendParams blend;
            bool wantSeam = false;
        };
        std::shared_ptr<const Ahead> ahead;
    };

    /// What a look-ahead measurement leaves for the caches m_mutex guards.  The
    /// worker may not take m_mutex, so it parks them here and the render thread
    /// collects them (collectAheadLocked).
    struct AheadResult {
        std::uint32_t bucket = 0;
        std::uint64_t generation = 0;
        std::optional<SeamTableEntry> table;
        std::shared_ptr<const render::LensBands> bands;
    };

    /// The render-thread half of a mesh measurement of bucket `bucket` on
    /// `source` (its anchor, or the frame itself for a stand-in): the raw
    /// bands, the seam table (`table`, may be null) lifted into the prior,
    /// and the bands rendered again through that prior.  The temporal prior
    /// is taken from m_meshes as it stands (`finalizes` says whether it is
    /// settled; a stand-in takes the stand-in lane's previous field and never
    /// finalizes).  For an anchor the raw bands are also kept in
    /// m_anchorBands for the carve.  Caller holds m_mutex.
    [[nodiscard]] Result<ParallaxJob> prepareMeshJobLocked(std::uint32_t bucket, const video::FramePair& source,
                                                           const std::vector<float>* table, bool standIn,
                                                           ThreadPool& pool);
    /// The band half of prepareMeshJobLocked(), touching no member: `raw` when
    /// the caller has the raw bands already (w == 0: rendered here), then the
    /// table's lift and the bands through it.
    [[nodiscard]] static Status cutMeshBands(ParallaxJob& job, const geom::LensRig& rig,
                                             const geom::BlendParams& blend, const video::FramePair& source,
                                             const std::vector<float>* table, render::LensBands raw,
                                             const std::string& clipName, ThreadPool& pool);
    /// Worker side of a look-ahead job: the seam search and the bands, exactly
    /// as measureMeshOnAnchorLocked() does them.  False: nothing is stored and
    /// the frame that needs the bucket measures it itself.
    [[nodiscard]] bool measureAheadBands(ParallaxJob& job, AheadResult& result, ThreadPool& pool) const;
    /// Move a finished look-ahead of `bucket` into m_seamTables and
    /// m_anchorBands.  Caller holds m_mutex; takes m_parallaxMutex.
    void collectAheadLocked(std::uint32_t bucket);
    /// A sequential Exact host-decoded render, after frame `index`'s job is
    /// built: decode the next frames ahead and, once the next bucket's anchor
    /// is among them, measure that bucket's mesh on the worker while this
    /// bucket's frames render.  HIP renders of hardware-decoded frames only;
    /// any other decodes one frame ahead.  Caller holds m_mutex.
    void startSequentialLookaheadLocked(std::uint32_t index, std::uint32_t nextSample, bool draft,
                                        RenderPurpose purpose, bool onDevice);

    /// The expensive half: the lines, the flows and the solve of `job`, with
    /// `pool` (Exact) or none (the background worker).  Touches no member
    /// state, so the worker runs it without any lock; the result is the same
    /// with or without a pool.  Never throws: a failure is in the result.
    [[nodiscard]] static MeshJobResult solveMeshJob(const ParallaxJob& job, ThreadPool* pool) noexcept;

    /// Hand `job` to the background worker (a single slot, latest wins),
    /// starting the worker on first use.  Caller holds m_mutex (start and
    /// stop of the worker thread are serialised by it).
    void queueParallaxJobLocked(ParallaxJob job);

    /// Fill `job`'s temporal prior from m_meshes (or, for a stand-in, the
    /// stand-in lane) and its generation, as they stand now.  Takes
    /// m_parallaxMutex.
    void fillTemporalPrior(ParallaxJob& job) const;

    /// Store a measurement of bucket `job.bucket` (its lane, its final /
    /// alone fields), bump the analysis serial and log it once.  Takes
    /// m_parallaxMutex and never m_mutex, so the worker calls it too.  False
    /// when the result was discarded (the settings changed while it was
    /// being measured).  `frame` / `anchor` are for the log line.
    bool storeMeshResult(const ParallaxJob& job, const MeshJobResult& result, std::uint32_t frame,
                         std::uint32_t anchor, bool background) noexcept;

    /// [WP-M] The mesh measurement per bucket (BucketMesh: the final field,
    /// the field alone, whether the anchor was measured).  An ABSENT entry
    /// means not yet measured.  shared_ptr so a render can keep using a
    /// field while the worker trims the cache under it.  A field is ~13 KB
    /// (128 x 13 cells), so 64 buckets cost under 2 MB and cover ~8.5 s at
    /// 60 fps.  Guarded by m_parallaxMutex.
    std::map<std::uint32_t, BucketMesh> m_meshes;
    static constexpr std::size_t kMaxParallaxCache = 64;
    /// Bumped (by the worker, or an Exact measurement) whenever a mesh field
    /// is stored: a non-final frame rendered before it is stale, even for
    /// another Interactive request of the same frame (renderFrame).
    std::atomic<std::uint64_t> m_parallaxSerial{0};
    /// m_parallaxSerial when m_lastFrame was rendered.
    std::uint64_t m_lastFrameParallaxSerial = 0;
    /// An Interactive frame whose own bucket is not measured yet may borrow
    /// the correction of the bucket right before it - exactly what the frames
    /// before it ended on, so playback does not jump - and nothing further:
    /// a correction 4 buckets (32 frames, 1.3 s at 25 fps) away was applied at
    /// full weight to content that had long moved on (a user's night driving
    /// clip).  Without it the frame renders uncorrected (the cheap fallback).
    static constexpr std::uint32_t kParallaxBorrowBuckets = 1;

    mutable std::mutex m_parallaxMutex;
    std::condition_variable m_parallaxCv;
    std::condition_variable m_parallaxDoneCv;
    std::thread m_parallaxWorker;  ///< Started lazily; joined by stopParallaxWorker().
    /// The next job.  A single slot, LATEST WINS: while scrubbing only the
    /// frame the user stopped on matters, so a newer request replaces an
    /// older one that has not started rather than queueing behind it.
    std::optional<ParallaxJob> m_parallaxPending;
    std::optional<std::uint32_t> m_parallaxBusyBucket;  ///< Bucket being measured right now.
    std::optional<AheadResult> m_aheadResult;           ///< The last look-ahead, until collected.
    bool m_parallaxStop = false;
    /// Bumped whenever the measurements become invalid (prefs change, quiet),
    /// so a job that was already running for the old settings has its result
    /// discarded instead of polluting the fresh cache.
    std::uint64_t m_parallaxGeneration = 0;

    /// The worker's body.  Takes only m_parallaxMutex (see LOCK ORDER).
    void parallaxWorkerLoop() noexcept;
    /// Stop and join the worker, dropping any job not yet started.  Safe to
    /// call when no worker is running.  May block for one in-flight
    /// measurement (~220 ms).  The caller may hold m_mutex; it must NOT hold
    /// m_parallaxMutex.
    void stopParallaxWorker() noexcept;
    /// Invalidate every measurement: clear the cache, drop the pending job
    /// and bump the generation.  Takes m_parallaxMutex.
    void resetParallaxLocked() noexcept;

    // ---- [WP-SEAM] carved blend seam, keyed by bucket ------------------------
    /// Carved seams per bucket (SeamCarve.h), each measured through its own
    /// bucket's correction (its mesh field, else its seam table).  Guarded
    /// by m_parallaxMutex and cleared with the parallax state in
    /// resetParallaxLocked(), because a seam is only as current as the
    /// correction it was carved through.  ~8 KB each.
    std::map<std::uint32_t, std::shared_ptr<const render::BlendSeam>> m_blendSeams;

    /// Carve (or fetch) the blend seam for frame `index` and hand it to
    /// `builder`: glided from the previous bucket's seam like the parallax
    /// grid.  [WP-TEMPORAL] Each bucket is carved on its anchor with no prior -
    /// [WP-M] from the anchor's kept bands when the anchor itself is not free,
    /// so an Interactive frame carves the anchored seam too; one whose bucket
    /// cannot be carved yet (its mesh field is still being measured) borrows
    /// the previous bucket's seam, and only with nothing anchored for this
    /// bucket or the one before it does it carve on itself into the stand-in
    /// lane; both clear `frameExact`.  A `draft` carves nothing at all: it
    /// applies the seams the caches hold (glided when both are there) and
    /// is non-final otherwise.  Called by applyAnalyses with m_mutex held;
    /// takes m_parallaxMutex itself.  Failures are logged and leave the frame
    /// on the ordinary feather.  [WP-SEAMTOOLS] Carves with the Source
    /// Settings Seam Blend / Parallax Blend, and returns the seam it applied
    /// (null when none) for the seam tools that follow it.
    std::shared_ptr<const render::BlendSeam> applyCarvedSeam(std::uint32_t index, const video::FramePair& pair,
                                                             bool wantParallax, RenderPurpose purpose, bool draft,
                                                             ThreadPool& pool, render::RenderParamsBuilder& builder,
                                                             bool& frameExact);
    // ---- [/WP-SEAM] ----------------------------------------------------------

    // ---- [WP-SEAMTOOLS] the carved seam's tweaks (SeamTools.h) ----------------
    /// The five seam tools the current prefs ask for.
    [[nodiscard]] render::SeamTools seamToolsLocked() const noexcept;

    /// After the carve: add the Near / Far Offset to the frame's warp grid
    /// (`grid`, the parallax grid applied, or null) along `seam`, and switch
    /// on the Seam Smoothing - both only with a carved seam in force (`seam`
    /// non-null), both no-ops at their defaults, so a frame with default
    /// prefs is built exactly as before.  Failures are logged and leave the
    /// frame without that tool.
    void applySeamTools(std::uint32_t index, const render::BlendSeam* seam, const render::ParallaxWarpGrid* grid,
                        render::RenderParamsBuilder& builder);
    // ---- [/WP-SEAMTOOLS] --------------------------------------------------------

    // ---- [WP-FLARE] sun ghost removal (FlareStage.h) --------------------------
    /// Per-bucket ghost models, their background worker and the seam penalty.
    /// applyAnalyses feeds it every frame; resetParallaxLocked() resets it
    /// with the other analyses and releaseHeavy() stops its worker.
    FlareStage m_flare;
    // ---- [/WP-FLARE] ---------------------------------------------------------

    // ---- [WP-PHOTO] photometric seam field, keyed by bucket ------------------
    // (docs/research/NEURAL_STITCHING.md section 8, render/PhotoSeam.h.)  All
    // guarded by m_mutex: the field is measured synchronously on the render
    // thread (a band shade plus a few ms of statistics per bucket), so no
    // worker ever touches it.

    /// Per-bucket fields, each frozen when stored (EMA, accumulated usable
    /// rim and glide partner), so a frame renders the same whatever else was
    /// rendered first.
    render::PhotoSeamHistory m_photo;
    /// The rig the fields were measured with (intrinsics and extrinsics,
    /// flattened); a different rig - another calibration set, a protector
    /// correction - clears m_photo, because every rim and gain is a property
    /// of the lenses as calibrated.
    std::vector<double> m_photoRigKey;
    /// The field chosen for the frame being built (preparePhotoSeam ->
    /// applyPhotoSeam), and whether it is the frame's own (false: a draft
    /// borrowed the last accepted one).
    std::shared_ptr<const render::PhotoSeamField> m_photoFrame;
    bool m_photoFrameExact = true;
    /// The last field a non-draft frame used: what a draft renders with.
    std::shared_ptr<const render::PhotoSeamField> m_photoLast;
    /// [WP-TEMPORAL] The stand-in lane's fields: measured on an Interactive
    /// frame without a free anchor, with their own EMA and glide.  Never read
    /// by an Exact request; cleared with m_photo.
    render::PhotoSeamHistory m_photoStandIns;

    /// The analysis parameters for the current prefs (mode, strength).
    [[nodiscard]] render::PhotoSeamParams photoParamsLocked() const noexcept;

    /// First half of the per-frame hook, called at the top of applyAnalyses:
    /// measure this frame's bucket if it has not been (never for a draft),
    /// choose the field the frame renders with, and return the scope that
    /// makes its usable rim the carved seam's Rim cost on this thread for
    /// the rest of applyAnalyses.  Failures are logged and leave the frame
    /// on the stage-1 inset and the global gain.
    /// [WP-TEMPORAL] The bucket is measured on its anchor (anchorPairLocked):
    /// an `exact` frame decodes it when needed, and first measures the
    /// previous bucket when that is missing (its EMA and glide partner); an
    /// Interactive frame measures from a free anchor, and otherwise on itself
    /// into m_photoStandIns, rendering that (or, when that is refused, the
    /// last field) as a non-exact stand-in.
    [[nodiscard]] render::PhotoRimPenaltyScope preparePhotoSeam(std::uint32_t index, const video::FramePair& pair,
                                                                bool draft, bool exact, ThreadPool& pool);

    /// Second half, the last line of applyAnalyses: hand the chosen field to
    /// `builder` - its rim replaces the stage-1 inset (the analysis blend is
    /// restored) and, in RimAndGain, its gain replaces the global one.
    /// Returns false when the frame used a stand-in field.
    [[nodiscard]] bool applyPhotoSeam(render::RenderParamsBuilder& builder);
    // ---- [/WP-PHOTO] ----------------------------------------------------------

    // ---- [WP-VIGNETTE] lens shading correction, keyed by bucket --------------
    // (docs/research/NEURAL_STITCHING.md section 9, render/LensShading.h.)  All
    // guarded by m_mutex, measured synchronously on the render thread like
    // the photometric field (a band shade plus a few ms of statistics per
    // bucket of eight frames).

    /// Per-bucket models, each frozen when stored (EMA and glide partner).
    render::LensShadingHistory m_shading;
    /// The rig the models were measured with (photoRigKey); a different rig
    /// clears m_shading.
    std::vector<double> m_shadingRigKey;
    /// The mode and strength the stored photometric fields were measured
    /// under: the field is measured on the CORRECTED lenses, so a change of
    /// either clears m_photo too.  Empty until the first frame.
    std::vector<double> m_shadingPhotoKey;
    /// The model the frame being built renders with, already scaled by the
    /// strength (prepareLensShading -> the analyses -> applyLensShading), and
    /// whether it is the frame's own (false: a draft borrowed the last one).
    std::shared_ptr<const render::LensShadingModel> m_shadingFrame;
    bool m_shadingFrameExact = true;
    /// The last model a non-draft frame used: what a draft renders with.
    std::shared_ptr<const render::LensShadingModel> m_shadingLast;
    /// [WP-TEMPORAL] The stand-in lane's models (see m_photoStandIns).
    render::LensShadingHistory m_shadingStandIns;

    /// The analysis parameters for the current prefs (mode, strength).
    [[nodiscard]] render::LensShadingParams shadingParamsLocked() const noexcept;

    /// First half, the first line of applyAnalyses: measure this frame's
    /// bucket if it has not been (never for a draft) and choose the model the
    /// frame renders with.  The photometric field and the exposure match
    /// are then measured on lenses corrected by it (m_shadingFrame).
    /// Failures are logged and leave the frame uncorrected.
    /// [WP-TEMPORAL] Anchored and partnered exactly like preparePhotoSeam.
    void prepareLensShading(std::uint32_t index, const video::FramePair& pair, bool draft, bool exact,
                            ThreadPool& pool);

    /// [WP-TEMPORAL] The shading model frame `frame` renders with, scaled by
    /// the strength (null when there is none, or it is inactive): what the
    /// analyses of that frame's bucket are measured through, whichever frame
    /// asked for them.
    [[nodiscard]] std::shared_ptr<const render::LensShadingModel> shadingModelForLocked(std::uint32_t frame) const;

    /// Second half, the last line of applyAnalyses: hand the chosen model to
    /// `builder`.  Returns false when the frame used a stand-in model.
    [[nodiscard]] bool applyLensShading(render::RenderParamsBuilder& builder);
    // ---- [/WP-VIGNETTE] -------------------------------------------------------

    RenderedFrame m_lastFrame;
    std::string m_rendererName;
    std::string m_renderDeviceOverride;
    std::optional<video::HwAccel> m_hwDecodeOverride;
    // Atomic because both are touched by selectors that do NOT hold m_mutex
    // (imGetSourceVideo bumps the counter and reads the id before it takes
    // the lock), and Premiere runs those on several threads for one clip.
    // Neither participates in an invariant with the rest of the instance, so
    // an atomic is sufficient - see the accessors above.
    std::atomic<std::uint64_t> m_videoRequests{0};
    std::atomic<std::uint32_t> m_importerId{0};
    // imGetSourceVideo's diagnostics (FrameRowCheck.h): the size memo is
    // lock-free like the two above, the frame budget is guarded by m_mutex.
    rowcheck::SeenSizes m_loggedRequestSizes;  ///< Mismatched request sizes already logged (loggedRequestSizes()).
    rowcheck::FrameBudget m_rowCheckBudget;    ///< Frames to row-check per delivered geometry (rowCheckBudgetLocked()).

    // ---- [WP-IMPORTER] the importer's own frame on the GPU -----------------
    /// Build the equirect stitch job for frame `index` at `geometry` from
    /// `pair` (host or device frames): rig, colour, blend, coverage alpha,
    /// the per-bucket analyses, stabilisation and the equirect map, in
    /// exactly the order renderFrame() has always used.  Shared by both
    /// paths so they can never assemble different parameter blocks.
    /// `outputTransfer` as for renderFrame().  `outcome` receives what
    /// applyAnalyses() did.  Caller holds m_mutex.
    [[nodiscard]] Result<render::RenderJob> buildEquirectJob(std::uint32_t index, const video::FramePair& pair,
                                                             const OutputGeometry& geometry, bool draft,
                                                             RenderPurpose purpose, ThreadPool& pool,
                                                             AnalysisOutcome& outcome, int outputTransfer);

    /// The colour block for one frame: the clip's own (m_color) for a
    /// negative `outputTransfer`, otherwise the same block rebuilt with that
    /// OSV_TRANSFER_* id - built exactly as rebuildColor() builds m_color,
    /// so the two can only ever differ by the transfer.  Caller holds m_mutex.
    [[nodiscard]] OsvColorParams colorForTransfer(int outputTransfer) const;

    /// The GPU path of renderFrameToHost().  Returns true when it served the
    /// frame, false when it does not apply to this clip or request (the caller
    /// then takes the host path).  A failure after the path was chosen is an
    /// Error the caller logs before falling back.  Caller holds m_mutex.
    [[nodiscard]] Result<bool> renderFrameOnGpu(std::uint32_t index, const OutputGeometry& geometry, bool draft,
                                                RenderPurpose purpose, const pixelcopy::HostFrame& dst,
                                                pixelcopy::HostPixelFormat format, int outputTransfer);

    /// Zero-copy NVDEC -> CUDA VRAM decode + packed GPU output (p010le or rgb48le)
    /// for renderFrameP010() / renderFrameRgb48() when running on CUDA.  Returns
    /// true when served directly from VRAM, false when falling back to host decode.
    /// Caller holds m_mutex.
    [[nodiscard]] Result<bool> renderPackedOnCudaNvdec(std::uint32_t index, const OutputGeometry& geometry, bool draft,
                                                       RenderPurpose purpose, render::Rgb48Buffer& outBuf,
                                                       int transfer, bool p010, render::IRenderer* renderer,
                                                       ThreadPool& pool, std::string_view backend,
                                                       std::optional<std::uint32_t> prefetchNextSample);

    /// Kick off the next bucket's mesh solve asynchronously on m_parallaxWorker
    /// once the current bucket's temporal prior has settled, hiding ~65-75 ms
    /// of bucket-boundary latency behind the remaining 7 frames of this bucket.
    /// Caller holds m_mutex.
    void prefetchNextBucketMeshLocked(std::uint32_t currentIndex, video::GpuClipDecoder* decoder, ThreadPool& pool);

    /// [WP-V-GPU] Count one failure of renderFrameToDevice()'s NVDEC path -
    /// three in a row move the clip to host decoding (renderFrameToHost()'s
    /// rule, on the same state) - and hand `error` back.  Caller holds m_mutex.
    [[nodiscard]] Result<bool> countDeviceFrameFailure(const Error& error);

    /// Where the GPU path stands for this clip.
    enum class GpuFrameState : std::uint8_t {
        Untried,   ///< Not attempted yet.
        Active,    ///< Serving frames.
        Disabled,  ///< Refused (reason logged once): the host path serves every frame.  For good,
                   ///< unless renderFrameToDevice() has a retry pending (m_gpuDecodeRetry).
    };
    GpuFrameState m_gpuFrameState = GpuFrameState::Untried;
    /// When renderFrameToDevice() may try NVDEC again after a passing failure.
    video::DecodeRetry m_gpuDecodeRetry;
    /// See setDecoderRoomHook().
    DecoderRoomHook m_decoderRoomHook;
    /// See markUsed().
    std::atomic<std::chrono::steady_clock::time_point> m_lastUse{};
    /// Consecutive GPU-path failures; three switch the clip to the host path.
    std::uint32_t m_gpuFrameFailures = 0;
    /// Key of this path's decoder in m_gpuDecoders (the retained primary
    /// context of the renderer's device).  Kept in that map on purpose:
    /// releaseHeavy() already frees every decoder there on imQuietFile, which
    /// is exactly when this one's VRAM should go back too.
    void* m_gpuFrameContext = nullptr;
    /// The shared pinned readback; held so it lives exactly as long as some
    /// clip may still use it (released with the instance).
    std::shared_ptr<GpuReadback> m_gpuReadback;
    /// renderFrameToDevice()'s last HOST-decoded pair and its index, so a
    /// repeat request for the same frame skips the decoder - which could
    /// only answer it with a seek back to the sync frame and a GOP
    /// re-decode.  Decoding depends on nothing but the file and the index,
    /// so the pair stays valid until the reader is replaced: releaseHeavy()
    /// drops it with the reader.  kNoHostPair when empty.  Guarded by m_mutex.
    static constexpr std::uint32_t kNoHostPair = 0xFFFFFFFFu;
    std::uint32_t m_deviceHostPairIndex = kNoHostPair;
    video::FramePair m_deviceHostPair;
    /// FramePath of the last renderFrameToHost(), atomic for lastFramePath().
    std::atomic<int> m_lastFramePath{0};

    // ---- Async decode-ahead (sequential video renders) ---------------------
    // Overlaps the decode of the next frames with frame N's GPU stitch and
    // readback: one frame ahead, or kLookaheadFrames when the next bucket is
    // measured ahead too.  The worker never takes m_mutex and never replaces
    // m_reader, and it owns m_reader while it runs: readPair() either takes a
    // frame it decoded or stops it (takePrefetchedPairLocked) before reading.
    /// Frames decoded ahead of the one being rendered.  Enough for a bucket's
    /// measurement to finish before its first frame is due; each is one 8K
    /// pair of host memory (~90 MB).
    static constexpr std::uint32_t kLookaheadFrames = 6;
    void decodePrefetchLoop();
    /// Record whether m_reader decodes on hardware, after a read and on the
    /// thread that made it: the decoder can drop to software inside a read, so
    /// nobody else may ask it while the decode-ahead runs.
    void noteReaderHardware() noexcept;
    std::atomic<bool> m_readerHardware{false};
    void startDecodePrefetchLocked(std::uint32_t nextIndex, std::uint32_t depth = 1);
    /// The frame `index` if it is decoded and waiting; never waits.
    [[nodiscard]] std::optional<video::FramePair> peekPrefetchedPair(std::uint32_t index);
    [[nodiscard]] std::optional<video::FramePair> takePrefetchedPairLocked(std::uint32_t index);
    void stopDecodePrefetch() noexcept;

    std::mutex m_prefetchMutex;
    std::condition_variable m_prefetchCv;
    std::thread m_prefetchThread;
    bool m_prefetchStop = false;
    bool m_prefetchBusy = false;        ///< A read is running, with no lock held.
    std::uint64_t m_prefetchEpoch = 0;  ///< Bumped when the run restarts: a read of the old run is dropped.
    /// The run: frames [front of m_prefetched, m_prefetchNext) are decoded or
    /// (the last one) being decoded; [m_prefetchNext, m_prefetchEnd) are asked for.
    std::uint32_t m_prefetchNext = 0;
    std::uint32_t m_prefetchEnd = 0;
    std::map<std::uint32_t, video::FramePair> m_prefetched;
    std::uint32_t m_sequentialEnd = kNoHostPair;  ///< setSequentialEndLocked().  m_mutex.

    // ---- [WP-STEADY] per-clip lens alignment and steady seam corrections -----
    // (SteadyStage.h, render/LensAlign.h, render/ClipSteady.h).  Guarded by
    // m_mutex; the stage has its own lock for what its worker publishes.

    /// Where the lens rotation stands for the current rig.
    enum class LensAlignState : std::uint8_t {
        Off,      ///< Lens Alignment Off: the calibration alone.
        Pending,  ///< Auto, not measured yet: the calibration until it lands.
        Applied,  ///< Auto, folded into m_rig.
        Refused,  ///< Auto, but no rotation the flow agrees on (or it could not be measured).
    };

    /// Which schedule serves a frame's seam corrections.
    enum class SteadyUse : std::uint8_t {
        PerBucket,  ///< Measured per 8-frame bucket and glided (Follows scene, or Auto's verdict).
        Clip,       ///< The clip correction, for every frame alike.
        StandIn,    ///< Interactive while the clip correction is being measured: the nearest sample grid.
    };

    /// The per-clip analyses' stage (worker, request, published state).
    SteadyStage m_steady;
    /// The rig as the calibration (and any protector fold) define it, before
    /// the lens rotation: what the rotation is measured through, and what
    /// m_rig becomes again whenever the rotation is dropped.
    geom::LensRig m_baseRig;
    LensAlignState m_lensAlignState = LensAlignState::Off;
    /// The Lens Alignment choice the rig was built for (rebuildRig trigger).
    PrefsLensAlign m_rigLensAlign = PrefsLensAlign::Off;
    /// The stage's state for the frame being built (prepareSteadyLocked ->
    /// applyAnalyses), so the whole frame uses one consistent snapshot.
    SteadyStage::Snapshot m_steadyFrame;
    /// The stage serial m_lastFrame was rendered against: a stand-in frame is
    /// stale once the serial moved on.
    std::uint64_t m_lastFrameSteadySerial = 0;
    /// Exactness of the last renderFrameToHost() (lastRenderExact()).
    bool m_lastRenderExact = true;
    /// An Exact wait that timed out has been logged for this clip.
    bool m_steadyWaitWarned = false;
    /// The clip field every per-moment field is judged against
    /// (preferredClipFieldLocked()) as of the last frame; when it changes -
    /// the clip correction lands, or Auto's verdict flips - every bucket
    /// measured against the old one is measured again.  Guarded by m_mutex.
    std::shared_ptr<const render::ParallaxWarpGrid> m_preferClip;

    /// Auto following the scene with a measured clip field: that field, which
    /// a moment's own field must beat cell by cell to render
    /// (render::preferClipCorrection, ClipSteady.h); null otherwise - Follows
    /// scene chosen, Steady, Auto holding the clip still, the clip correction
    /// not settled or without a field.  Reads m_steadyFrame; caller holds
    /// m_mutex.
    [[nodiscard]] std::shared_ptr<const render::ParallaxWarpGrid> preferredClipFieldLocked() const;

    /// Keep m_preferClip equal to preferredClipFieldLocked(), resetting every
    /// per-bucket analysis when it changes (see the definition).  Called by
    /// prepareSteadyLocked() once the frame's snapshot is in; caller holds
    /// m_mutex.
    void syncPreferredClipLocked();

    /// Longest an Exact frame waits for the per-clip analyses before it
    /// renders with the per-moment corrections instead (and says so).
    static constexpr std::chrono::milliseconds kSteadyExactWait{60000};

    /// The stage request for the current prefs and rig.  Caller holds m_mutex.
    [[nodiscard]] SteadyRequest steadyRequestLocked(bool wantRotation, bool wantClip) const;

    /// At the top of every frame build, before anything reads m_rig: hand the
    /// stage its request (never for a draft), wait for it when the frame is
    /// Exact, fold a rotation that has just landed into the rig (dropping the
    /// analyses measured through the old one), and take the snapshot the
    /// frame renders with.  Caller holds m_mutex.
    void prepareSteadyLocked(RenderPurpose purpose, bool draft);

    /// Adopt a settled rotation answer: fold it into m_rig (Applied) or keep
    /// the calibration (Refused).  Caller holds m_mutex.
    void settleLensAlignLocked(const std::optional<LensAlignVerdict>& rotation, const std::string& failure);

    // ---- Hide Mount Auto (render/MountMask.h) ------------------------------------
    /// Where the Hide Mount Auto verdict stands for the current rig.
    enum class MountState : std::uint8_t {
        Off,      ///< Hide Mount On or Off: the calibration's polygons, or none.
        Pending,  ///< Auto, not measured yet: the full polygons until it lands.
        Settled,  ///< Auto, answered: m_mountMask folded into m_rig (null: the full polygons stay).
    };
    MountState m_mountState = MountState::Off;
    /// The verdict folded into m_rig's occlusion polygons; null for the
    /// calibration's own (Hide Mount On, Auto still pending, or a failed
    /// measurement).  Re-applied whenever m_rig is rebuilt from m_baseRig.
    std::shared_ptr<const render::MountMask> m_mountMask;

    /// Fold m_mountMask into `rig`, which must carry the calibration's
    /// polygons (m_baseRig, with or without the rotation).  No-op without a
    /// verdict; false (and `rig` untouched) when it cannot be applied.
    /// Caller holds m_mutex.
    bool applyMountMaskLocked(geom::LensRig& rig) const;

    /// Adopt a settled Hide Mount Auto answer: rebuild m_rig's polygons from
    /// it and drop every analysis measured through the old ones.  Caller
    /// holds m_mutex.
    void settleMountLocked(const std::shared_ptr<const render::MountMask>& mount, const std::string& failure);

    /// Which schedule serves this frame (see SteadyUse).  Caller holds m_mutex.
    [[nodiscard]] SteadyUse steadyUseLocked(RenderPurpose purpose) const noexcept;

    /// The parallax measurement's parameters for the current prefs and rig:
    /// the flow backend, and the benefit gate - render::kAlignedRequiredImprovement
    /// on a rig with a folded rotation, the default otherwise.
    [[nodiscard]] render::ParallaxWarpParams parallaxParamsLocked() const noexcept;
    // ---- [/WP-STEADY] ----------------------------------------------------------

    // ---- Scene Light (render/SceneLight.h, SceneLightStage.h) -----------------
    // Which photometric profile the seam corrections run with.  Guarded by
    // m_mutex; the stage has its own lock for what its worker publishes.

    /// The Lens Focal choice the rig was built for (rebuildRig trigger).
    PrefsLensFocal m_rigLensFocal = PrefsLensFocal::Auto;
    /// The Hide Mount choice m_blend's occlusion switch was built for
    /// (rebuildRig trigger): a change re-commits the analysis blend, and every
    /// analysis measured through the other mask is dropped with it.  Auto
    /// also rebuilds the polygons themselves (m_mountMask).
    PrefsHideMount m_rigHideMount = PrefsHideMount::On;
    /// The sky cap measurement for Scene Light Auto on a dark clip.
    SceneLightStage m_sceneStage;
    /// The clip's metered light (camera metadata), computed once on first use.
    std::optional<render::MeteredLight> m_metered;
    /// Auto's verdict once it is known (immediately for a clip whose metered
    /// light is not dark, when the sky cap lands for one that is).  Depends
    /// only on the clip, so it survives every settings change.
    std::optional<render::SceneLightVerdict> m_sceneVerdict;
    /// An attitude track built for the cap alone when the stabilisation built
    /// none (Stabilisation Off): gravity-up is a property of the clip.
    std::optional<geom::AttitudeTrack> m_sceneAttitude;
    /// The profile in force (the frame being built, and every analysis
    /// parameter derived from the prefs): Day is today's behaviour.
    render::SceneLight m_sceneLight = render::SceneLight::Day;
    /// False when the frame being built used the provisional day profile
    /// while Auto's sky measurement was still running.
    bool m_sceneFrameExact = true;
    /// An Exact wait that timed out has been logged for this clip.
    bool m_sceneWaitWarned = false;

    /// Longest an Exact frame waits for the sky measurement before it renders
    /// with the day profile (and says so).  The measurement is a few hundred
    /// milliseconds; the bound only guards a decoder that hangs.
    static constexpr std::chrono::milliseconds kSceneExactWait{30000};

    /// At the top of every frame build, before the steady stage and the
    /// analyses: settle the profile the frame renders with.  Day / Night
    /// choices are taken as they are; Auto reads the metered light and, for a
    /// dark clip, hands the stage its request (never for a draft), waits for
    /// it when the frame is Exact, and adopts the verdict once it lands.
    /// Caller holds m_mutex.
    void prepareSceneLightLocked(RenderPurpose purpose, bool draft);

    /// The sky cap request for this clip: the lens rotation fit's three
    /// sample frames, each with its gravity-up.  nullopt when the clip has no
    /// attitude or no frame to measure.  Caller holds m_mutex.
    [[nodiscard]] std::optional<SceneLightRequest> sceneRequestLocked();

    /// True when the night profile is in force.
    [[nodiscard]] bool nightProfileLocked() const noexcept { return m_sceneLight == render::SceneLight::Night; }

    /// "Night (auto: LV 3.7, sky -3.2 stops)" and the like, for the
    /// Properties panel.  Caller holds m_mutex.
    [[nodiscard]] std::string sceneLightTextLocked() const;
    // ---- [/Scene Light] --------------------------------------------------------
};

}  // namespace osv::premiere
