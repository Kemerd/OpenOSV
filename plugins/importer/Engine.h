// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Engine.h - the importer side of the direct GPU pipeline.
//
// The importer module exports a small C ABI (plugins/common/OsvEngineAbi.h)
// that the reframe effect calls to get a clip's two fisheye frames decoded
// on NVDEC into Premiere's own CUDA context, together with the clip's stitch
// state.  This header is the importer-internal part of it: the registry the
// exports keep, and the two hooks the rest of the importer calls into.
//
// WHY THE ENGINE KEEPS ITS OWN INSTANCES.  The ImporterInstance Premiere
// opened for a clip lives and dies by imOpenFile8 / imQuietFile /
// imCloseFile, on Premiere's schedule, and the effect can render a clip whose
// importer instance is quiet at that moment.  So the engine opens its own
// ImporterInstance per file (metadata parse, rig, analysis caches, NVDEC
// decoder) and keeps it for the session; the only thing it takes from
// Premiere's instances is the Source Settings the user chose for the clip,
// which they publish here whenever they change.  Its GPU decoders it does NOT
// keep: an idle clip gives them back (the section on VRAM below).
#pragma once

#include "PrefsBlob.h"

#include <chrono>
#include <cstdint>
#include <filesystem>

namespace osv::premiere {

class ImporterInstance;

// ---- [WP-SETTINGS] Source Settings publication ------------------------------

/// Who is publishing a clip's Source Settings.
///
/// Premiere keeps several importer instances of one file alive at once - a
/// Source Settings change opens a NEW one with the new blob while the old
/// one lingers - and an older instance can still be handed its old blob
/// afterwards.  Were the last publication simply to win, that stale blob
/// would silently undo the user's change in the direct path.  So every
/// publication carries the publishing instance's age, and an older instance
/// never overrides what a newer one published.
struct SettingsPublisher {
    /// From engineNewPublisherToken(), taken at the instance's first
    /// publication (right after imOpenFile8, at imGetInfo8): larger means
    /// opened later.  0 is "anonymous" and always the oldest.
    std::uint64_t token = 0;
    /// True when the blob came from the host.  False when the host handed
    /// the instance no blob at all and the instance's defaults are in force:
    /// that fills a blank (nothing published for the file yet) but never
    /// overrides settings some instance was actually given.
    bool fromHost = true;
    /// The host's importer id for the instance - log evidence only, to be
    /// matched against the media node's ClipID the effect logs.
    std::uint32_t importerId = 0;
};

/// A fresh publisher token (monotonic, process-wide, never 0).
[[nodiscard]] std::uint64_t engineNewPublisherToken() noexcept;

/// Record the Source Settings a Premiere-opened instance of `path` now has,
/// so the engine's own instance of the same file renders with them.  The
/// file is identified by its volume serial and file index, not by how the
/// path is spelled.  Cheap (a cached identity lookup and a map update under
/// a mutex), never throws.
void enginePublishPrefs(const std::filesystem::path& path, const PrefsBlob& prefs,
                        const SettingsPublisher& publisher) noexcept;

/// [PROXY] The Source Settings a Premiere instance of `path` last published,
/// when any did (false otherwise, and always on a build without the direct
/// path, where nothing is kept).  A new .LRF proxy starts from its .OSV's
/// settings this way, so switching to the proxy does not change the picture.
[[nodiscard]] bool enginePublishedPrefs(const std::filesystem::path& path, PrefsBlob& out) noexcept;

/// Return the Source Settings explicitly translated for `path` by OpenOSV
/// Source Settings (`OsvEngine_PublishSourceSettings`) during this session,
/// or false when only default/host-initialised settings have been published.
/// When Premiere opens a second `ImporterInstance` of the same clip after a
/// Source Settings edit or for export, `imOpenFile8` adopts these settings
/// immediately so a missing or stale `info->prefs` block cannot revert the clip.
[[nodiscard]] bool engineSourceSettingsPrefs(const std::filesystem::path& path, PrefsBlob& out) noexcept;

/// Register a newly constructed ImporterInstance in the live-instance table
/// so OsvEngine_PublishSourceSettings can locate it synchronously when the
/// user changes a control in OpenOSV Source Settings.
void engineRegisterInstance(ImporterInstance* instance) noexcept;

/// Remove an ImporterInstance from the live-instance table on destruction.
void engineUnregisterInstance(ImporterInstance* instance) noexcept;

/// Record the opaque host prefs buffer pointer (`info->prefs`) associated
/// with `instance` in `imGetInfo8` (`syncClipPrefsBlock`), and mark
/// `instance` as the most recently active Source Settings clip instance.
void engineBindPrefsBuffer(ImporterInstance* instance, const void* prefsPC) noexcept;

/// Mark `instance` as the clip instance most recently queried by
/// `imPerformSourceSettingsCommand` (`PF_Cmd_SEQUENCE_SETUP`).
void engineNoteSourceSettingsInstance(ImporterInstance* instance) noexcept;

// ---- [/WP-SETTINGS] ---------------------------------------------------------

/// Stop the idle sweep, then drop every engine clip and its GPU decoder.
/// Called from imShutdown, while the CUDA driver and Premiere's context are
/// still alive - never from DllMain.  Safe to call when the engine was never
/// used.
void engineShutdown() noexcept;

// ---- idle clips give their VRAM back ----------------------------------------
//
// A clip the direct path rendered holds two NVDEC decoders and a cache of
// decoded frames, 1 to 2.8 GB, and nothing tells the engine that the clip has
// left the screen.  So it looks (video/VramSweep.h has the rules): a clip idle
// for a minute closes its decoders; with less than 2 GiB free on its card, one
// idle for two seconds drops its cached frames and, if that is not enough and
// another clip has taken its place, closes them too.  The next frame of such a
// clip opens them again (~100 ms) and decodes from the last key frame.
// It looks at every OsvEngine_AcquireFrame, when Premiere puts a clip down, and
// once a second from a thread of its own while any clip holds a decoder.

/// @brief Premiere has put a clip down (imQuietFile, imCloseFile).
///
/// The engine's own instance of the file follows, unless the direct path
/// served the file within kDirectActiveWindow: then the effect is still
/// rendering it and the quiet was only the importer's.  While Premiere still
/// has the file open - a quieted clip is often the one on screen - only cached
/// frames go; with its last instance closed, the decoders go too.  Call it
/// after the Premiere instance has released its own (on close: is gone), with
/// no lock held.
/// @param path  The clip's file.
void engineClipPutDown(const std::filesystem::path& path) noexcept;

/// @brief See to it that the once-a-second sweep runs.
///
/// Call it when a clip has come to hold a GPU decoder.  Cheap while the sweep
/// runs (one mutex); the thread ends by itself once no clip holds any.
void engineWatchIdleClips() noexcept;

// ---- [WP-IMPORTER] "the direct path is active for this file" ---------------
//
// The effect's direct path renders a clip's view from the fisheyes and
// ignores the importer's equirect for it.  The engine knows when that is
// happening; these two functions let the importer know too.
//
// What the importer does with it is deliberately NOTHING that changes a
// pixel.  Its frame for a clip is keyed in Premiere's PPix cache by importer
// id, stream, frame, format, quality, prefs and colour space - nothing says
// which view asked - and the same master clip is also the Source Monitor's
// picture, any sequence's use of it without the effect, the effect's own
// fallback when the direct path refuses a frame, and a bypassed effect's
// output.  A cheaper, degraded frame served "because the effect ignores it"
// would be cached and then shown in exactly those places (docs/PREMIERE.md,
// "The importer's own frame").  The signal is used for diagnostics only.

/// How long after the last direct frame a file still counts as "direct path
/// active": two seconds covers a paused playhead and the gaps between
/// scrub steps without describing a clip the user has long left.
inline constexpr std::chrono::milliseconds kDirectActiveWindow{2000};

/// Record that the direct path has just served a frame of `path`.  Called by
/// OsvEngine_AcquireFrame on every successful frame; cheap (a map update
/// under a mutex), never throws.
void engineNoteDirectFrame(const std::filesystem::path& path) noexcept;

/// True when the direct path served a frame of `path` within `window`.
/// Path spelling does not matter (the registry's case-insensitive,
/// lexically normalised key).  Never throws; false on any failure.
[[nodiscard]] bool engineDirectPathActive(const std::filesystem::path& path,
                                          std::chrono::milliseconds window = kDirectActiveWindow) noexcept;

/// Number of frames the direct path has served for `path` since the module
/// loaded (0 when never) - for the Properties panel and the tests' evidence.
[[nodiscard]] std::uint64_t engineDirectFrameCount(const std::filesystem::path& path) noexcept;

}  // namespace osv::premiere
