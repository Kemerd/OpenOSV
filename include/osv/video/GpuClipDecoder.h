// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// GpuClipDecoder: both lenses of a dual-fisheye .OSV clip decoded by NVDEC
// straight into the VRAM of a caller-supplied CUDA context, with a GOP-aware
// VRAM frame cache and a decode-ahead worker.  Work package WP-A of the
// direct GPU pipeline (docs/DIRECT_GPU.md).
//
// Why it exists
//   Parking on a frame in Premiere used to cost 50-60 ms with NVDEC (decode,
//   then a host copy) or ~950 ms in software, because every request decoded
//   from the previous sync sample and threw away everything it decoded on the
//   way.  The hardware floor is ~2.1 ms per frame pair when the frames stay on
//   the GPU.  This decoder keeps them there, keeps every frame it decodes, and
//   decodes ahead while the host plays forward, so a park inside a GOP that
//   was already walked is a cache hit (well under a millisecond) and playback
//   runs at NVDEC speed.
//
// Design notes
//   * One CUDA context, supplied by the caller (Premiere's own), or the
//     device's primary context when none is given.  A private context is
//     never created: each would cost hundreds of MB, and memory allocated in
//     one context is not usable by kernels running in another.
//   * CUDA driver API only (cuda.h / nvcuda.dll); no cudart dependency in
//     anything a plug-in loads.  The context is pushed and popped around every
//     driver call, on every thread, and nothing ever rebinds a thread to the
//     primary context behind the host's back.
//   * Frames live in pooled VRAM slots this class owns (one pitched allocation
//     per frame pair, P010 per lens: luma plane plus interleaved CbCr plane,
//     one pitch).  Each decoded NVDEC surface is copied device-to-device into
//     a slot and handed straight back to FFmpeg, so the decoder's small
//     surface pool is never pinned by the cache.
//   * Frame index == container sample index, by construction (the lens
//     decoders are fed by the OpenOSV container parser).
//   * No exceptions escape; every fallible call returns Result / Status.
#pragma once

#include "osv/core/Result.h"
#include "osv/meta/FormatInfo.h"
#include "osv/video/PlanarFrame.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace osv::video {

namespace detail {
/// Internal: keeps one cache slot pinned (and the VRAM store alive) for as
/// long as any lease or FramePair copy refers to it.  Defined in
/// GpuClipDecoder.cpp.
struct GpuSlotPin;
}  // namespace detail

/// Everything that influences how a GpuClipDecoder is opened.
struct GpuDecoderOptions {
    /// The CUcontext to decode into, passed as void* so this header never
    /// needs cuda.h.  Every NVDEC surface, every cache slot and every event
    /// the decoder creates belongs to this context, so kernels running in it
    /// can read the frames directly.  nullptr = the primary context of
    /// `cudaDevice`, retained (cuDevicePrimaryCtxRetain) for the decoder's
    /// lifetime; its flags are left exactly as the process set them.  The
    /// caller keeps a supplied context alive until the decoder AND every
    /// lease it handed out are gone.
    void* cuContext = nullptr;

    /// The CUstream NVDEC post-processing, FFmpeg's surface copies and the
    /// copies into the cache are ordered on (it must belong to `cuContext`).
    /// nullptr = two non-blocking streams owned by the decoder, one per lens,
    /// so decoding never serialises against the host's own work.  A supplied
    /// stream is shared by both lenses and must stay valid for the decoder's
    /// lifetime; the decode-ahead worker enqueues onto it from its own thread.
    void* cuStream = nullptr;

    /// CUDA device ordinal whose primary context is used when `cuContext` is
    /// nullptr.  Ignored when a context is supplied (its device is queried).
    int cudaDevice = 0;

    /// VRAM the frame cache may occupy, in bytes.  0 = automatic:
    /// min(1.5 GiB, 20 % of the device's free VRAM measured after the NVDEC
    /// decoders were created), with a lower cap than 1.5 GiB on a card
    /// smaller than 11 GB (GpuClipDecoder::automaticCapBytes).  The cache
    /// holds floor(budget / slotBytes)
    /// frame pairs (52.7 MiB each for the 3000 x 3000 streams; never more
    /// than the clip has frames) and never allocates past that; a budget
    /// smaller than one frame pair fails open() with InvalidArgument - or with
    /// Gpu when it was the automatic one, i.e. the device is full right now.
    /// NVDEC's own decode surfaces are not part of this budget: ~790 MiB for
    /// both 3000 x 3000 lenses at 3 decoder threads (see decoderThreads).
    std::size_t vramBudgetBytes = 0;

    /// Frames decoded ahead of the most recent request once the host is seen
    /// playing forward (a request for k followed by one for k + 1 .. k + 4).
    /// 0 disables the worker thread entirely.  Clamped so the window always
    /// leaves the cache room for the frames the host is holding; values above
    /// 256 are rejected as nonsensical.
    std::uint32_t decodeAhead = 8;

    /// libavcodec frame threads per lens decoder.  With NVDEC the threads
    /// parse and submit pictures while the hardware is still decoding the
    /// previous ones, which is what keeps both decode engines busy.  Every
    /// thread also adds one NVDEC decode surface (~26 MB at 3000 x 3000), so
    /// more is not free.  Measured on the RTX 5090 with the sample clip
    /// (sequential pairs/s with decode-ahead, cold park median, NVDEC VRAM
    /// of both lenses after open): 1 thread 457/s 66 ms 634 MiB;
    /// 2 470/s 59 ms 738 MiB; 3 524/s 46 ms 790 MiB; 4 520/s 49 ms 842 MiB;
    /// 6 519/s 47 ms 946 MiB.  3 is where the curve flattens.  0 =
    /// libavcodec's automatic choice (one per core, capped at 16 - far too
    /// many surfaces).  Values outside 0..16 are rejected.
    int decoderThreads = 3;
};

/// How acquire() obtained a frame.
enum class LeaseSource : std::uint8_t {
    CacheHit = 0,         ///< The frame was already in the VRAM cache when acquire() was called.
    WaitedForDecode = 1,  ///< Another thread (a concurrent acquire or the decode-ahead worker) was producing it; this call waited.
    Decoded = 2           ///< This call ran the decoder, from the previous sync sample or the decoder's current position.
};

/// Stable lower-case name of a LeaseSource ("hit", "waited", "decoded").
[[nodiscard]] const char* leaseSourceName(LeaseSource source) noexcept;

/// Counters and sizes of one GpuClipDecoder, as a consistent snapshot.
struct GpuDecoderStats {
    std::uint64_t acquires = 0;            ///< acquire() calls with a valid index, successful or not.
    std::uint64_t cacheHits = 0;           ///< Served from the cache without waiting.
    std::uint64_t waitedHits = 0;          ///< Served after waiting for another thread's decode.
    std::uint64_t foregroundDecodes = 0;   ///< acquire() calls that had to run the decoder.
    std::uint64_t framesDecoded = 0;       ///< Frame pairs decoded in total (foreground + ahead).
    std::uint64_t framesDecodedAhead = 0;  ///< Frame pairs decoded speculatively by the worker.
    std::uint64_t restarts = 0;            ///< Decodes that had to (re)start at a sync sample.
    std::uint64_t evictions = 0;           ///< Cached frames dropped to make room (LRU).
    std::uint32_t cachedFrames = 0;        ///< Frame pairs currently in the cache.
    std::uint32_t leasedSlots = 0;         ///< Slots pinned by live leases / FramePair copies.
    std::uint32_t allocatedSlots = 0;      ///< Slots with VRAM behind them.
    std::uint32_t capacitySlots = 0;       ///< Maximum number of slots (budget / slotBytes).
    std::uint32_t decodeAheadWindow = 0;   ///< Effective decode-ahead window after clamping.
    std::size_t slotBytes = 0;             ///< VRAM of one frame pair (both lenses, pitched).
    std::size_t vramBytes = 0;             ///< allocatedSlots * slotBytes: what the cache occupies now.
    std::size_t budgetBytes = 0;           ///< The budget the capacity was derived from.
};

/// A pinned, fully decoded frame pair in the VRAM cache.
///
/// Lifetime rule (read this before using the pointers):
///   The device pointers in pair() stay valid, and the slot is never
///   overwritten, while the lease OR any copy of pair() (its owner fields
///   share the pin) is alive.  The decoder cannot see GPU work, so releasing
///   is a statement about the GPU:
///     * release() / destruction: the caller asserts that NO GPU work that
///       reads this frame is still pending (it completed, or was never
///       enqueued).  The slot may be refilled immediately.
///     * releaseAfter(stream): the caller has ENQUEUED its reads on `stream`
///       and releases right away.  An event is recorded on `stream` and the
///       decoder makes the slot's next overwrite wait for it on the GPU
///       (cuStreamWaitEvent), so the host never synchronises.  This is the
///       call a render thread wants: acquire, launch the kernel, releaseAfter.
///   Releasing before the reads are ordered in some stream is a data race
///   the decoder cannot detect: the next decode may overwrite the pixels
///   while a kernel reads them.
///
/// Data completeness: acquire() only returns once the copies into the slot
/// have completed, so pair() may be read from any stream of the decoder's
/// context without further synchronisation.
///
/// A lease is move-only.  Moving from it leaves an empty (invalid) lease.
class GpuFrameLease {
public:
    /// An empty lease: valid() is false and pair() is an empty FramePair.
    GpuFrameLease() noexcept;

    /// Releases the pin as release() does (no stream: see the class notes).
    ~GpuFrameLease();

    GpuFrameLease(GpuFrameLease&& other) noexcept;

    /// Releases the pin currently held (as release()) and takes `other`'s.
    GpuFrameLease& operator=(GpuFrameLease&& other) noexcept;

    GpuFrameLease(const GpuFrameLease&) = delete;
    GpuFrameLease& operator=(const GpuFrameLease&) = delete;

    /// True while the lease pins a frame.
    [[nodiscard]] bool valid() const noexcept;

    /// Frame (container sample) index of the pinned pair; 0 when empty.
    [[nodiscard]] std::uint32_t frameIndex() const noexcept;

    /// The pinned pair.  device[0] / device[1] are valid DeviceFrameRefs
    /// (P010: bitDepth 10, bitShift 6, luma plane plus interleaved CbCr at
    /// the same pitch, deviceIndex = the context's device).  lens[0] / lens[1]
    /// carry width, height, chroma size, bitDepth/bitShift, range, pts and
    /// frame index but NO host planes, which is exactly what
    /// render::RenderParamsBuilder accepts as a zero-copy device frame.
    /// lens[0] is the slave lens (track videoTrackIds[0]), lens[1] the master.
    /// Every owner field shares this lease's pin.  Empty when !valid().
    [[nodiscard]] const FramePair& pair() const noexcept;

    /// How acquire() obtained the frame.
    [[nodiscard]] LeaseSource source() const noexcept;

    /// Release after the GPU work already enqueued on `cuStream` (a CUstream
    /// of the decoder's context; nullptr = that context's NULL stream).  An
    /// event is recorded on the stream now and the slot's next overwrite waits
    /// for it on the GPU.  The lease is empty afterwards, even on failure.
    /// Errors: Gpu (the event could not be recorded, e.g. the stream belongs
    /// to another context: the host then waits for all work queued in the
    /// decoder's context before letting go, which is safe but blocks),
    /// InvalidArgument (empty lease).
    Status releaseAfter(void* cuStream) noexcept;

    /// Release now.  The caller asserts no pending GPU work reads the frame
    /// (see the class notes).  No-op on an empty lease.
    void release() noexcept;

private:
    friend class GpuClipDecoder;

    std::shared_ptr<detail::GpuSlotPin> m_pin;  ///< The pin (shared with m_pair's owner fields).
    FramePair m_pair{};                         ///< Device refs + frame geometry.
    LeaseSource m_source = LeaseSource::CacheHit;
};

/// NVDEC decoder for both lenses of a dual-track .OSV with a VRAM frame cache.
///
/// Thread safety: acquire(), isCached(), stats(), dropCachedFrames(),
/// trimForIdle() and the accessors may be called concurrently from any number
/// of threads.  Leases
/// may be released on any thread, also after the decoder is destroyed (the
/// VRAM store stays alive until the last pin is gone).  The destructor must
/// not run concurrently with a call on the same object.
class GpuClipDecoder {
public:
    /// The automatic budget's absolute cap (1.5 GiB).
    static constexpr std::size_t kDefaultBudgetCapBytes = std::size_t{1536} << 20;

    /// A card with this much memory in all gets the absolute cap.  10.5 GiB:
    /// cards sold with 11 GB report a little less than 11 GiB to the driver's
    /// callers, and 10 GB cards never more than 10.
    static constexpr std::size_t kFullCapDeviceBytes = std::size_t{10752} << 20;

    /// Cache slots that decode-ahead at its default window needs: eight frames
    /// ahead plus the two the host holds while playing (open()'s rule).
    static constexpr std::size_t kDecodeAheadSlots = 10;

    /// The automatic budget's share of the free VRAM (20 %).
    static constexpr double kDefaultBudgetFreeShare = 0.20;

    /// The cache an Exact render is comfortable with: it holds the current
    /// frame's lease while the analyses decode up to two bucket anchors in
    /// the same call, so four slots keep an anchor from being evicted and
    /// decoded again between the mesh, carve, gain and photometric passes.
    static constexpr std::size_t kComfortSlots = 4;

    /// @brief The automatic budget's cap on a card with `totalBytes` in all.
    ///
    /// kDefaultBudgetCapBytes on a card of kFullCapDeviceBytes or more.  On a
    /// smaller one an eighth of the card: the host's own frames, its effects
    /// and an encoder share it, and what is free when a clip is opened says
    /// little about what they will ask for a minute later.  Never less than
    /// kDecodeAheadSlots slots, so playback keeps its full window (8 GB: 12
    /// pairs at 8K, 19 at 6K, against 18 and 29 on a large card).
    ///
    /// @param totalBytes  The device's memory in bytes; 0 = not known, which
    ///                    is treated as a large card.
    /// @param slotBytes   Size of one cache slot, a frame pair (bytes).
    /// @return The cap in bytes.
    [[nodiscard]] static std::size_t automaticCapBytes(std::size_t totalBytes, std::size_t slotBytes) noexcept;

    /// @brief The automatic frame-cache budget for a device with `freeBytes` free.
    ///
    /// kDefaultBudgetFreeShare of the free memory, at most
    /// automaticCapBytes(), and raised to kComfortSlots slots whenever those
    /// fit in half of what is free.
    ///
    /// The rule is asked twice.  open() asks it for the capacity, with the
    /// free memory left after the NVDEC decoders exist.  The cache then grows
    /// one slot at a time as frames arrive, possibly minutes later, and each
    /// step asks it again with the memory free AT THAT MOMENT plus what the
    /// cache already holds: a card that has filled up since - a second clip,
    /// the host's own frames, an encoder - stops the growth at the slots it
    /// has instead of pushing the device into shared system memory, where
    /// every kernel on it slows to a crawl.  A card with room never notices.
    /// (The first three slots - one Exact render's working set - are still
    /// taken while the device has twice a slot free: see growthAffordable.)
    ///
    /// @param freeBytes   Free device memory the cache may count on (bytes).
    /// @param slotBytes   Size of one cache slot, a frame pair (bytes).
    /// @param totalBytes  The device's memory in all (bytes); 0 = not known.
    /// @return The budget in bytes; 0 for a zero slot size.
    [[nodiscard]] static std::size_t automaticBudgetBytes(std::size_t freeBytes, std::size_t slotBytes,
                                                          std::size_t totalBytes = 0) noexcept;

    /// NVDEC's own surfaces for both lenses at 3000 x 3000 and the default
    /// decoder threads (measured, see GpuDecoderOptions::decoderThreads).
    static constexpr std::size_t kDecodeSurfaceBytes6k = std::size_t{790} << 20;

    /// @brief Free memory open() needs with the automatic budget, about.
    ///
    /// NVDEC's surfaces, scaled from the measured 3000 x 3000 figure by the
    /// lens area, and five cache slots: with less than that left after the
    /// decoders exist, a fifth of it does not hold a single frame pair and
    /// open() has always failed.  About 1.0 GiB at 6K and 1.7 GiB at 8K.
    ///
    /// @param lensWidth   Width of one lens stream, pixels.
    /// @param lensHeight  Height of one lens stream, pixels.
    /// @return Bytes; 0 when a dimension is 0 (not known).
    [[nodiscard]] static std::size_t openBytes(std::uint32_t lensWidth, std::uint32_t lensHeight) noexcept;

    /// @brief Does the device of the CURRENT context have room for a decoder
    ///        of `format` right now?
    ///
    /// One driver query, a few microseconds, where a decoder that does not
    /// fit costs tens of milliseconds to find out - and may then be reported
    /// as one the card does not have (libavcodec falls back to software when
    /// it cannot allocate its surfaces).  open() asks before it creates
    /// anything; a caller that wants to wait for room can ask every frame.
    ///
    /// @param format  The clip (its lens size is all that is read).
    /// @return Ok when there is room or the answer is not known (no driver, no
    ///         context, no size: then the open itself decides); else Gpu, a
    ///         reason that passes, with the numbers.
    [[nodiscard]] static Status roomToOpen(const meta::FormatInfo& format) noexcept;

    /// Largest forward step between two requests that still counts as
    /// playing forward (a 59.94 clip in a 29.97 sequence steps by 2).
    static constexpr std::uint32_t kMaxSequentialStep = 4;

    /// Open the two lens tracks named by `format.videoTrackIds` and set up the
    /// cache.  Both lens decoders are primed (frame 0 is decoded, which
    /// creates the NVDEC decoders), so a broken stream or a GPU without
    /// HEVC Main10 NVDEC fails here instead of on the first render.  Frame 0
    /// is left in the cache and the decoder positioned on frame 1, so the
    /// first landing inside the first GOP continues instead of restarting.
    /// Errors: InvalidArgument (empty path, missing track ids, the LRF
    /// side-by-side proxy, options out of range, a given budget smaller than
    /// one frame pair, a context that is not valid), Unsupported (no CUDA driver
    /// or device, NVDEC cannot decode the streams, a build without CUDA, a
    /// stream that is not 10-bit 4:2:0), Io / NotFound / Malformed /
    /// Decoder (from the container parser and libavcodec), Gpu (a driver
    /// call failed, or too little free VRAM for the automatic budget).
    [[nodiscard]] static Result<std::unique_ptr<GpuClipDecoder>> open(const std::filesystem::path& path,
                                                                      const meta::FormatInfo& format,
                                                                      const GpuDecoderOptions& options = {});

    /// Cheap check whether the CUDA driver loads and reports at least one
    /// device (it does not probe NVDEC).  `reason` receives a human readable
    /// explanation when the answer is no.  Safe on a PC without an NVIDIA
    /// driver, as is open(): both look for nvcuda.dll before calling into it.
    [[nodiscard]] static bool available(std::string* reason = nullptr) noexcept;

    /// Stops the decode-ahead worker (it finishes at most the one frame pair
    /// it is decoding), waits for this decoder's copies to complete and
    /// closes the NVDEC decoders.  Outstanding leases stay valid.
    ~GpuClipDecoder();

    GpuClipDecoder(const GpuClipDecoder&) = delete;
    GpuClipDecoder& operator=(const GpuClipDecoder&) = delete;
    GpuClipDecoder(GpuClipDecoder&&) = delete;
    GpuClipDecoder& operator=(GpuClipDecoder&&) = delete;

    /// Pin frame pair `frameIndex` (thread-safe).
    ///
    /// A cached frame is pinned and returned at once.  Otherwise the call
    /// waits while another thread's decode is running (and returns as soon as
    /// that decode produced the frame), or runs the decoder itself: from the
    /// decoder's current position when that is inside the frame's GOP and not
    /// past it, else from the previous sync sample (the later of the two
    /// lenses' own, when one lens of a dropped-frame recording starts its
    /// GOPs a sample after the listed entry).  EVERY frame decoded on the way
    /// is kept in the cache, so stepping around inside that GOP afterwards is
    /// a cache hit.  A foreground request preempts the decode-ahead worker
    /// within one frame pair.
    ///
    /// A frame one lens cannot decode because its picture predicts from one
    /// the file does not contain (UndecodableRun) is served as the last frame
    /// before that run, both lenses (heldFrameFor): the lease's frameIndex()
    /// names the frame served.  The first request inside the run finds it,
    /// later ones go straight to the held frame, decode-ahead skips the run,
    /// and each run is logged once.
    ///
    /// Errors: InvalidArgument (index out of range), Decoder (libavcodec
    /// failure), Timing (the stream's own timing: a picture that is not the
    /// sample asked for, or the two lenses disagree on the presentation
    /// time), Gpu (a driver call failed), Unsupported (every cache slot is
    /// pinned by a live lease so the frame has nowhere to go - release
    /// leases and retry), Internal (the decoder is shutting down).
    [[nodiscard]] Result<GpuFrameLease> acquire(std::uint32_t frameIndex);

    /// True when `frameIndex` is in the cache right now.  Pure query: it does
    /// not count as an access (no LRU touch, no sequential detection).
    [[nodiscard]] bool isCached(std::uint32_t frameIndex) const noexcept;

    /// Drop every cached frame that is not pinned (the VRAM stays allocated
    /// for reuse).  For memory-pressure handling and cold-cache measurements.
    /// Returns the number of frames dropped.
    std::uint32_t dropCachedFrames() noexcept;

    /// A consistent snapshot of the counters and sizes.
    [[nodiscard]] GpuDecoderStats stats() const noexcept;

    /// Number of frame pairs (the smaller track's count, which on
    /// camera-written files is both).
    [[nodiscard]] std::uint32_t frameCount() const noexcept;

    /// Frames per second of the lens streams (59.94 for the sample clip).
    [[nodiscard]] double fps() const noexcept;

    /// Per-lens luma width / height in pixels (3000 x 3000 in 6K mode).
    [[nodiscard]] std::uint32_t lensWidth() const noexcept;
    [[nodiscard]] std::uint32_t lensHeight() const noexcept;

    /// The CUcontext everything lives in (the caller's, or the retained
    /// primary context), as void*.
    [[nodiscard]] void* cuContext() const noexcept;

    /// CUDA device ordinal of that context.
    [[nodiscard]] int deviceIndex() const noexcept;

    // ---- what the decoder was opened on (GpuDecoderPool matches these) -----

    /// The path open() was given (empty when not open).
    [[nodiscard]] const std::filesystem::path& path() const noexcept;

    /// The options open() was given, exactly as passed.
    [[nodiscard]] GpuDecoderOptions options() const noexcept;

    /// The two lens tracks open() decodes ({0, 0} when not open).
    [[nodiscard]] std::array<std::uint32_t, 2> trackIds() const noexcept;

    /// Identity of the file VERSION the decoder reads: absolute path, size
    /// and modification time as they were at open().  Empty when they could
    /// not be read, which keeps the decoder out of any pool.
    [[nodiscard]] const std::wstring& fileIdentity() const noexcept;

    /// True when the decoder runs in the device's primary context and holds
    /// its own retain on it (GpuDecoderOptions::cuContext was nullptr).  Such
    /// a context cannot be destroyed while the decoder lives, which is what
    /// makes the decoder safe to keep after its user is gone.  A decoder in a
    /// caller's context depends on the caller keeping that context alive.
    [[nodiscard]] bool usesRetainedPrimaryContext() const noexcept;

    /// True while the decoder's context is usable: for the retained primary
    /// context, that it is still active (nothing reset the device); for a
    /// caller's context, that it can be made current.
    [[nodiscard]] bool contextAlive() const noexcept;

    /// Free and total memory of the decoder's device (cuMemGetInfo in its
    /// context).  Errors: InvalidArgument (not open), Gpu (the driver call
    /// failed - the context is probably gone).
    Status deviceMemory(std::size_t& freeBytes, std::size_t& totalBytes) const noexcept;

    /// Prepare the decoder to sit unused: stop decoding ahead (waiting, at
    /// most two seconds, for the frame pair in flight), then give back the
    /// VRAM of every frame-cache slot except `keepFrames` frames - the frame
    /// requested last and its nearest cached neighbours, forward first (the
    /// most recently used frames when nothing was requested yet) - and any
    /// slot a lease still pins.  The NVDEC decoders, the decode position and
    /// the kept frames stay, so the next acquire() of a kept frame is a cache
    /// hit and one just past the decode position continues instead of
    /// restarting its GOP.  The cache grows back on demand, up to its
    /// original capacity.  Returns the bytes of VRAM released.
    std::size_t trimForIdle(std::uint32_t keepFrames) noexcept;

private:
    GpuClipDecoder();

    /// @brief acquire() of exactly `frameIndex`, with no undecodable-run
    ///        handling around it.
    /// @param frameIndex  The frame to pin (decoded when not cached).
    /// @param requested   The frame the host asked for (it differs while a
    ///                    held frame is served), for the sequential detection.
    [[nodiscard]] Result<GpuFrameLease> acquireExact(std::uint32_t frameIndex, std::uint32_t requested);

    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace osv::video
