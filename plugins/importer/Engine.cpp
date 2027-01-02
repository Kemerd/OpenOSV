// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Engine.cpp - the exported direct-GPU entry points (OsvEngineAbi.h).
//
// One call from the effect, per frame it renders:
//
//   OsvEngine_AcquireFrame   find (or open) the engine's instance of the
//                            file, push the effect's CUDA context, decode the
//                            frame on NVDEC into it (ImporterInstance::
//                            directFrame - VRAM cache, GOP-aware), run or
//                            fetch the stitch analyses on the GPU, upload the
//                            seam table / warp grid, hand back device planes
//                            plus the stitch block and a lease.
//   OsvEngine_ReleaseFrame   give the frame slot back once the effect's
//                            stream has finished reading it.
//   OsvEngine_QuerySettings  [WP-SETTINGS] the Source Settings the engine
//                            would render a file with, and their generation -
//                            no decode, no GPU - so the effect can decide
//                            before it decodes anything.
//
// SOURCE SETTINGS [WP-SETTINGS].  The engine renders with its own instance of
// each file; Premiere's instances publish the settings the user chose
// (enginePublishPrefs, from ImporterInstance::applyPrefsLocked) and every
// acquire applies the ones in force.  Files are keyed by their identity on
// disk (volume serial + file index), never by path spelling, and the newest
// Premiere instance of a file wins over older ones still holding an old
// blob.  Each change bumps a per-file generation that is reported with every
// frame, so a field log shows exactly which settings reached the screen.
//
// Every export is noexcept and catches everything: these are called from
// Premiere's render threads through a C function pointer, and an exception
// crossing that boundary would take the host down.
//
// LIFETIME.  The registry is created on first use and deliberately never
// destroyed by a static destructor: at process exit the CUDA driver and
// Premiere's context may already be gone, and tearing NVDEC decoders down
// then is exactly the kind of shutdown-order crash that is impossible to
// debug in the field.  imShutdown calls engineShutdown() instead, while
// everything is still alive.

#include "Engine.h"

#include "ImporterInstance.h"
#include "OsvEngineAbi.h"
#include "PluginLog.h"

#include "osv/render/SeamTools.h"
#include "osv/video/GpuDecoderPool.h"
#include "osv/video/VramSweep.h"
#if defined(OSV_HAVE_CUDA)
#include "osv/render/CudaRenderer.h"
#endif

#include <cuda.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace osv::premiere {

namespace {

// ===========================================================================
//  Small helpers
// ===========================================================================

/// Premiere's tick rate (PrSDKTypes.h), the unit of OsvEngineFrameRequest::
/// mediaTicks.
constexpr std::int64_t kTicksPerSecond = 254016000000LL;

/// Longest path the engine accepts, in UTF-16 units.  Far beyond MAX_PATH
/// (the long-path limit is 32767); anything longer is a garbage pointer
/// walking memory, not a file name.
constexpr std::size_t kMaxPathChars = 32767;

/// Tag that identifies a live lease, so a stale or foreign pointer handed to
/// OsvEngine_ReleaseFrame is refused instead of freed.
constexpr std::uint32_t kLeaseMagic = 0x4F53454Cu;  // 'OSEL'

/// Copy a message into the caller's UTF-8 buffer, truncated and terminated.
void writeError(char* buffer, std::int32_t capacity, const std::string& message) noexcept {
    if (!buffer || capacity <= 0) {
        return;
    }
    const std::size_t n = std::min(message.size(), static_cast<std::size_t>(capacity) - 1u);
    std::memcpy(buffer, message.data(), n);
    buffer[n] = '\0';
}

// ===========================================================================
//  [WP-SETTINGS] File identity
//
//  Two parties name the same file: Premiere's importer instances (the path
//  imOpenFile8 was handed) and the effect (the media node's
//  "MediaNode::MediaInstanceString").  Nothing guarantees they spell it the
//  same way - case, '/' versus '\', a "\\?\" long-path prefix, an 8.3 short
//  name, a drive letter versus a UNC share, a hard link - and a mismatch
//  means the direct path renders with settings nobody published for it,
//  silently.  So a file is keyed by what the file system says it IS: the
//  volume serial number and the file index (GetFileInformationByHandle).
//  Only when that cannot be read (the file vanished, a file system without
//  stable ids) does the key fall back to the normalised spelling.
// ===========================================================================

/// What the file system says a file is.
struct FileIdentity {
    std::uint64_t volume = 0;  ///< dwVolumeSerialNumber.
    std::uint64_t index = 0;   ///< nFileIndexHigh:nFileIndexLow.
    bool valid = false;        ///< False: the identity could not be read.
    std::uint32_t error = 0;   ///< GetLastError() of the failed read, for the log.
};

/// Strip the Win32 namespace prefixes, turn '/' into '\' and make the path
/// absolute with "." and ".." resolved (GetFullPathNameW, no disk access).
/// The case is kept: this is the spelling the file is OPENED with, and a
/// directory can be case-sensitive (the per-directory flag WSL sets).
[[nodiscard]] std::wstring canonicalPath(const std::filesystem::path& path) {
    std::wstring s = path.wstring();
    // "\\?\UNC\server\share\x" -> "\\server\share\x"; "\\?\C:\x" -> "C:\x".
    if (s.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        s = L"\\\\" + s.substr(8);
    } else if (s.rfind(L"\\\\?\\", 0) == 0 || s.rfind(L"\\??\\", 0) == 0) {
        s = s.substr(4);
    }
    std::replace(s.begin(), s.end(), L'/', L'\\');

    // Absolute and canonical.  A failure keeps the spelling as it is: the
    // key is then merely less forgiving, never wrong.
    const DWORD need = GetFullPathNameW(s.c_str(), 0, nullptr, nullptr);
    if (need > 0 && need <= kMaxPathChars + 1) {
        std::wstring full(static_cast<std::size_t>(need), L'\0');
        const DWORD got = GetFullPathNameW(s.c_str(), need, full.data(), nullptr);
        if (got > 0 && got < need) {
            full.resize(got);
            s = std::move(full);
        }
    }
    return s;
}

/// The canonical path lower-cased: the form two spellings are compared in.
/// Windows compares names case-insensitively, and every character a real
/// path uses lower-cases the way NTFS's upcase table does.
[[nodiscard]] std::wstring loweredPath(std::wstring s) {
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
    }
    return s;
}

/// Read a file's identity.  Opens for attributes only, sharing everything,
/// so it never conflicts with the importer's own GENERIC_READ handle or
/// with anything else that has the clip open.
[[nodiscard]] FileIdentity readFileIdentity(const std::wstring& path) noexcept {
    FileIdentity id;
    if (path.empty()) {
        return id;
    }
    // FILE_FLAG_BACKUP_SEMANTICS lets the open succeed on a directory too,
    // which is harmless (a directory is never a clip) and avoids a special
    // error path for it.
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        id.error = static_cast<std::uint32_t>(GetLastError());
        return id;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = GetFileInformationByHandle(h, &info);
    const DWORD infoError = ok ? 0u : GetLastError();
    CloseHandle(h);
    if (!ok) {
        id.error = static_cast<std::uint32_t>(infoError);
        return id;
    }
    id.volume = static_cast<std::uint64_t>(info.dwVolumeSerialNumber);
    id.index = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | static_cast<std::uint64_t>(info.nFileIndexLow);
    // A file system that reports neither (some network redirectors) gives no
    // usable identity; every file would share one key.
    id.valid = (id.volume != 0 || id.index != 0);
    return id;
}

/// A path as UTF-8 for a log line; never throws.
[[nodiscard]] std::string utf8Of(const std::wstring& wide) noexcept {
    try {
        if (wide.empty()) {
            return {};
        }
        const int n = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
                                          nullptr, nullptr);
        if (n <= 0) {
            return "?";
        }
        std::string out(static_cast<std::size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), n, nullptr, nullptr);
        return out;
    } catch (...) {
        return "?";
    }
}

/// A path's file name as UTF-8 for a log line; never throws.
[[nodiscard]] std::string nameOf(const std::filesystem::path& path) noexcept {
    try {
        return utf8Of(path.filename().wstring());
    } catch (...) {
        return "?";
    }
}

/// Identities already read, by canonical spelling (case kept: in a
/// case-sensitive directory "A.OSV" and "a.osv" are two files).  Every
/// acquire (one per rendered frame) and every publication asks, and an open
/// + query costs tens of microseconds - more with an on-access virus scanner
/// - so each spelling is resolved once per process.  Only successful reads
/// are kept: a file that does not exist yet is looked up again next time.
struct IdentityCache {
    std::mutex mutex;
    std::unordered_map<std::wstring, FileIdentity> byPath;
};

/// Created on first use, never destroyed (see the file header).
[[nodiscard]] IdentityCache& identityCache() {
    static IdentityCache* instance = new IdentityCache();
    return *instance;
}

/// Upper bound on cached spellings; the cache is simply emptied when a
/// session somehow names more files than this.
constexpr std::size_t kMaxIdentityCache = 4096;

/// The identity of `path` (cached), and its normalised (canonical,
/// lower-cased) spelling in `normalisedOut` when given.
[[nodiscard]] FileIdentity identityOf(const std::filesystem::path& path, std::wstring* normalisedOut = nullptr) {
    const std::wstring canonical = canonicalPath(path);
    const std::wstring normal = loweredPath(canonical);
    if (normalisedOut) {
        *normalisedOut = normal;
    }
    IdentityCache& cache = identityCache();
    {
        std::lock_guard<std::mutex> lock(cache.mutex);
        const auto it = cache.byPath.find(canonical);
        if (it != cache.byPath.end()) {
            return it->second;
        }
    }
    // The disk is asked OUTSIDE the lock: another thread's lookup of a
    // cached file must not wait behind this one's open.
    const FileIdentity id = readFileIdentity(canonical);
    if (id.valid) {
        std::lock_guard<std::mutex> lock(cache.mutex);
        if (cache.byPath.size() >= kMaxIdentityCache) {
            cache.byPath.clear();
        }
        const bool inserted = cache.byPath.emplace(canonical, id).second;
        // Once per spelling: the line that shows, in a field log, whether
        // Premiere's importer and the effect named the file the same way.
        if (inserted) {
            PluginLog::info("direct: '{}' is file {:08x}:{:016x}", utf8Of(path.wstring()), id.volume, id.index);
        }
    } else {
        PluginLog::oncef("direct/no-identity/" + utf8Of(normal), PluginLog::Level::Warn,
                         "direct: '{}' has no readable file identity (Win32 error {}); it is keyed by its "
                         "normalised path",
                         utf8Of(path.wstring()), id.error);
    }
    return id;
}

/// The registry key for an identity (or, when it could not be read, for the
/// normalised spelling).  The two forms can never collide ("id:" / "path:").
[[nodiscard]] std::wstring keyForIdentity(const FileIdentity& id, const std::wstring& normalised) {
    if (id.valid) {
        wchar_t buffer[64] = {};
        std::swprintf(buffer, std::size(buffer), L"id:%016llx:%016llx", static_cast<unsigned long long>(id.volume),
                      static_cast<unsigned long long>(id.index));
        return buffer;
    }
    return L"path:" + normalised;
}

/// The registry key for a file: its identity when readable, otherwise its
/// normalised spelling.
[[nodiscard]] std::wstring keyFor(const std::filesystem::path& path) {
    std::wstring normal;
    const FileIdentity id = identityOf(path, &normal);
    return keyForIdentity(id, normal);
}

// ===========================================================================
//  [WP-SETTINGS] Published Source Settings
// ===========================================================================

/// The Source Settings in force for one file, and who put them there.
struct PublishedSettings {
    PrefsBlob prefs = PrefsBlob::defaults();
    /// Token of the publishing instance (see SettingsPublisher).
    std::uint64_t publisher = 0;
    /// False while the only publication is an instance's defaults (the host
    /// handed it no blob); any host blob then replaces it.
    bool fromHost = false;
    /// True once OpenOSV Source Settings (`OsvEngine_PublishSourceSettings`)
    /// has explicitly published translated control settings for this file.
    bool fromSourceSettingsEffect = false;
    /// Bumped on every change of `prefs`; the first publication is 1.
    std::uint32_t generation = 0;
    /// Refused publications logged since the last change, bounded so a
    /// lingering instance cannot flood the log.
    std::uint32_t refusalsLogged = 0;
    /// The file the settings belong to, for the effect's log lines.
    FileIdentity identity;
};

/// OSV_TRANSFER_* the clip's colour output encodes the importer's frames in.
/// Mirrors the importer's own mapping (toOutputTransfer in
/// ImporterInstance.cpp); the engine tests pin the two together by comparing
/// this with the transfer of the clip's own colour block.
[[nodiscard]] std::int32_t clipTransferFor(const PrefsBlob& prefs) noexcept {
    switch (prefs.color()) {
    case PrefsColorOutput::HLG:    return OSV_TRANSFER_HLG;
    case PrefsColorOutput::Rec709: return OSV_TRANSFER_REC709;
    case PrefsColorOutput::DLogM:  return OSV_TRANSFER_PASSTHROUGH;
    case PrefsColorOutput::PQ:
    case PrefsColorOutput::Count:
    default:                       return OSV_TRANSFER_PQ;
    }
}

/// Fill the ABI block from a blob.  structSize is set to this build's size.
void fillClipSettings(OsvEngineClipSettings& out, const PrefsBlob& prefs, std::uint32_t generation,
                      const FileIdentity& identity) noexcept {
    std::memset(&out, 0, sizeof(out));
    out.structSize = static_cast<std::uint32_t>(sizeof(OsvEngineClipSettings));
    out.generation = generation;
    out.clipTransfer = clipTransferFor(prefs);
    out.exposureStops = prefs.exposureStops;
    out.colorOutput = prefs.colorOutput;
    out.calibration = prefs.calibration;
    out.dlogmFit = prefs.dlogmFit;
    out.stabilization = prefs.stabilization;
    out.directColour = prefs.directColour;
    out.fileVolume = identity.valid ? identity.volume : 0u;
    out.fileIndex = identity.valid ? identity.index : 0u;
}

/// Next publisher token (0 is reserved for "anonymous").
std::atomic<std::uint64_t> g_nextPublisherToken{1};

/// Frame index for a media time, rounded to nearest and clamped - the same
/// rule the importer's own imGetSourceVideo applies, so the direct path and
/// the equirect path always pick the same frame for the same time.  Like
/// imGetSourceVideo it counts on the clip's TIMELINE (an .LRF proxy's is its
/// original's) and returns the clip's own frame shown there.
[[nodiscard]] std::uint32_t frameIndexForTicks(const ImporterInstance& clip, std::int64_t ticks) noexcept {
    const std::uint32_t num = clip.timelineRateNumerator();
    const std::uint32_t den = clip.timelineRateDenominator();
    const std::uint32_t count = clip.timelineFrameCount();
    if (num == 0 || den == 0 || count == 0 || ticks <= 0) {
        return 0;
    }
    const std::int64_t perFrame = (kTicksPerSecond * static_cast<std::int64_t>(den)) / static_cast<std::int64_t>(num);
    if (perFrame <= 0) {
        return 0;
    }
    const std::int64_t index = (ticks + perFrame / 2) / perFrame;
    return clip.sourceFrameFor(
        static_cast<std::uint32_t>(std::clamp<std::int64_t>(index, 0, static_cast<std::int64_t>(count) - 1)));
}

/// RAII push / pop of a CUDA context on the calling thread.
class ContextScope {
public:
    explicit ContextScope(CUcontext context) noexcept {
        if (context) {
            m_pushed = (cuCtxPushCurrent(context) == CUDA_SUCCESS);
        }
    }
    ~ContextScope() {
        if (m_pushed) {
            CUcontext popped = nullptr;
            (void)cuCtxPopCurrent(&popped);
        }
    }
    ContextScope(const ContextScope&) = delete;
    ContextScope& operator=(const ContextScope&) = delete;
    [[nodiscard]] bool ok() const noexcept { return m_pushed; }

private:
    bool m_pushed = false;
};

/// A CUresult as text.
[[nodiscard]] std::string cudaText(const char* what, CUresult r) {
    const char* name = nullptr;
    (void)cuGetErrorName(r, &name);
    return std::string(what) + ": " + (name ? name : "CUDA_ERROR_UNKNOWN");
}

// ===========================================================================
//  The registry
// ===========================================================================

struct Registry {
    std::mutex mutex;
    /// The engine's own instance of each file it has been asked for, keyed
    /// by keyFor() (the file's identity).
    std::unordered_map<std::wstring, std::shared_ptr<ImporterInstance>> clips;
    /// [WP-SETTINGS] The Source Settings in force per file (keyFor()), as
    /// the newest of Premiere's instances of it published them.
    std::unordered_map<std::wstring, PublishedSettings> prefs;
};

/// Created on first use, never destroyed (see the file header).
[[nodiscard]] Registry& registry() {
    static Registry* instance = new Registry();
    return *instance;
}

/// The engine's instance of `path` (registry key `key`, from keyFor()),
/// opened on first use.  Returns null with `error` filled when the file
/// cannot be opened as a dual-fisheye OSV.
[[nodiscard]] std::shared_ptr<ImporterInstance> clipFor(const std::filesystem::path& path, const std::wstring& key,
                                                        std::string& error) {
    Registry& r = registry();
    {
        std::lock_guard<std::mutex> lock(r.mutex);
        const auto it = r.clips.find(key);
        if (it != r.clips.end() && it->second) {
            // Stamped here, before the caller waits for the clip's lock: a
            // sweep that has just picked the clip sees it is wanted again.
            it->second->markUsed();
            return it->second;
        }
    }
    // Opened OUTSIDE the registry lock: parsing a file takes milliseconds and
    // other clips' renders must not wait behind it.  Two threads racing to
    // open the same file both succeed and the second insert loses; the loser
    // is simply dropped.
    auto clip = std::make_shared<ImporterInstance>(path);
    clip->setEngineOwned(true);
    const Status opened = clip->open();
    if (!opened.ok()) {
        error = "cannot open '" + path.filename().string() + "': " + opened.error().message;
        return nullptr;
    }
    clip->markUsed();
    std::lock_guard<std::mutex> lock(r.mutex);
    auto [it, inserted] = r.clips.emplace(key, clip);
    if (inserted) {
        PluginLog::info("direct: engine opened '{}'", path.filename().string());
    }
    return it->second;
}

/// [WP-SETTINGS] The Source Settings in force for the file with registry key
/// `key`, if any were published.
[[nodiscard]] bool publishedPrefs(const std::wstring& key, PublishedSettings& out) {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    const auto it = r.prefs.find(key);
    if (it == r.prefs.end()) {
        return false;
    }
    out = it->second;
    return true;
}

// ===========================================================================
//  The lease
// ===========================================================================

/// Everything one acquired frame holds, freed by OsvEngine_ReleaseFrame.
struct EngineLease {
    std::uint32_t magic = kLeaseMagic;
    std::shared_ptr<ImporterInstance> clip;  ///< Keeps the decoder's owner alive.
    video::GpuFrameLease frame;              ///< Pins the decoded pair in VRAM.
    CUcontext context = nullptr;
    CUdeviceptr seam = 0;                    ///< Device copy of the seam table.
    CUdeviceptr warp = 0;                    ///< Device copy of the warp grid.
    CUdeviceptr blendSeam = 0;               ///< [WP-SEAM] Device copy of the carved blend-seam table.
    CUdeviceptr photo = 0;                   ///< [WP-PHOTO] Device copy of the photometric seam table.
    CUdeviceptr seamLow = 0;                 ///< [WP-SEAMTOOLS] The seam smoothing's low band.
    CUdeviceptr seamLowScratch = 0;          ///< [WP-SEAMTOOLS] Its blur's middle pass (read by the build only).

    /// Free the device tables.  The caller has pushed `context`.
    void freeTables() noexcept {
        // [WP-SEAMTOOLS]
        if (seamLow) {
            (void)cuMemFree(seamLow);
            seamLow = 0;
        }
        if (seamLowScratch) {
            (void)cuMemFree(seamLowScratch);
            seamLowScratch = 0;
        }
        if (seam) {
            (void)cuMemFree(seam);
            seam = 0;
        }
        if (warp) {
            (void)cuMemFree(warp);
            warp = 0;
        }
        // [WP-SEAM]
        if (blendSeam) {
            (void)cuMemFree(blendSeam);
            blendSeam = 0;
        }
        // [WP-PHOTO]
        if (photo) {
            (void)cuMemFree(photo);
            photo = 0;
        }
    }
};

/// Upload a host float table to a fresh device allocation (the context is
/// current).  An empty table is "none" and yields 0.
[[nodiscard]] Status uploadTable(const std::vector<float>& host, CUdeviceptr& out) {
    out = 0;
    if (host.empty()) {
        return okStatus();
    }
    const std::size_t bytes = host.size() * sizeof(float);
    CUresult r = cuMemAlloc(&out, bytes);
    if (r != CUDA_SUCCESS) {
        out = 0;
        return failStatus(ErrorCode::Gpu, cudaText("cuMemAlloc", r));
    }
    // Synchronous on purpose: a few KB, and it guarantees the table is in
    // place before the effect's kernel - on whatever stream - reads it.
    r = cuMemcpyHtoD(out, host.data(), bytes);
    if (r != CUDA_SUCCESS) {
        (void)cuMemFree(out);
        out = 0;
        return failStatus(ErrorCode::Gpu, cudaText("cuMemcpyHtoD", r));
    }
    return okStatus();
}

/// [WP-SEAMTOOLS] Build the seam smoothing's low band for `job` into fresh
/// device allocations of the lease (the context is current), on `stream` -
/// the stream the caller will render on, so its kernel reads the finished
/// table without any synchronisation here.  The planes are the lease's
/// pinned NVDEC frames, valid until the release has passed that stream.
[[nodiscard]] Status buildSeamLow(const render::RenderJob& job, EngineLease& lease, void* stream) {
#if defined(OSV_HAVE_CUDA)
    const std::size_t bytes = render::seamLowTableFloats(job.params) * sizeof(float);
    if (bytes == 0) {
        return failStatus(ErrorCode::InvalidArgument, "seam low band: malformed smoothing fields");
    }
    CUresult r = cuMemAlloc(&lease.seamLow, bytes);
    if (r != CUDA_SUCCESS) {
        lease.seamLow = 0;
        return failStatus(ErrorCode::Gpu, cudaText("cuMemAlloc (seam low band)", r));
    }
    r = cuMemAlloc(&lease.seamLowScratch, bytes);
    if (r != CUDA_SUCCESS) {
        lease.seamLowScratch = 0;
        return failStatus(ErrorCode::Gpu, cudaText("cuMemAlloc (seam low scratch)", r));
    }
    return render::cudaBuildSeamLowBand(job.params, job.planes.data(),
                                        reinterpret_cast<float*>(static_cast<std::uintptr_t>(lease.seamLow)),
                                        reinterpret_cast<float*>(static_cast<std::uintptr_t>(lease.seamLowScratch)),
                                        stream);
#else
    (void)job;
    (void)lease;
    (void)stream;
    return failStatus(ErrorCode::Unsupported, "seam low band: built without CUDA");
#endif
}

/// The live-lease count, for the log and the tests' leak checks.
std::atomic<long> g_liveLeases{0};

}  // namespace

// ===========================================================================
//  Importer-internal hooks
// ===========================================================================

// ---- [WP-SETTINGS] ------------------------------------------------------------

std::uint64_t engineNewPublisherToken() noexcept {
    return g_nextPublisherToken.fetch_add(1);
}

void enginePublishPrefs(const std::filesystem::path& path, const PrefsBlob& prefs,
                        const SettingsPublisher& publisher) noexcept {
    try {
        // The key (a cached identity lookup) is computed before the registry
        // lock is taken: a first lookup opens the file.
        std::wstring normal;
        const FileIdentity identity = identityOf(path, &normal);
        const std::wstring key = keyForIdentity(identity, normal);

        // What happened, decided under the lock and logged after it.
        enum class Outcome { Unchanged, Adopted, Refused };
        Outcome outcome = Outcome::Unchanged;
        PublishedSettings now;
        {
            Registry& r = registry();
            std::lock_guard<std::mutex> lock(r.mutex);
            auto it = r.prefs.find(key);
            if (it == r.prefs.end()) {
                // Nothing known for the file yet: any publication fills the
                // blank, the defaults of a blob-less instance included.
                PublishedSettings fresh;
                fresh.prefs = prefs;
                fresh.publisher = publisher.token;
                fresh.fromHost = publisher.fromHost;
                fresh.generation = 1;
                fresh.identity = identity;
                it = r.prefs.emplace(key, fresh).first;
                outcome = Outcome::Adopted;
            } else {
                PublishedSettings& slot = it->second;
                // The precedence rule (see SettingsPublisher):
                //  * an instance's defaults never override a host blob, and
                //    replace other defaults only when they are its own age
                //    or newer;
                //  * a host blob replaces defaults always, and another host
                //    blob when its instance is at least as new.
                const bool newerOrSame = publisher.token >= slot.publisher;
                const bool accept = publisher.fromHost ? (!slot.fromHost || newerOrSame)
                                                       : (!slot.fromHost && newerOrSame);
                if (accept) {
                    const bool changed = !(slot.prefs == prefs);
                    slot.prefs = prefs;
                    slot.publisher = publisher.token;
                    slot.fromHost = publisher.fromHost;
                    slot.identity = identity;
                    if (changed) {
                        ++slot.generation;
                        // Each change may show its own few refusals.
                        slot.refusalsLogged = 0;
                        outcome = Outcome::Adopted;
                    }
                } else if (!(slot.prefs == prefs) && slot.refusalsLogged < 5) {
                    // Only a DIFFERENT blob from an older instance is worth a
                    // line; the same blob republished changes nothing.
                    ++slot.refusalsLogged;
                    outcome = Outcome::Refused;
                }
            }
            now = it->second;
        }

        // Only real changes are logged: every Premiere instance of the clip
        // publishes the same blob when it opens, and those repeats say
        // nothing.  This line and the effect's "Source Settings generation"
        // line are the two ends of one change.
        if (outcome == Outcome::Adopted) {
            PluginLog::info("direct: Source Settings generation {} for '{}' (file {:08x}:{:016x}) from importer "
                            "instance #{}{} (importer id {}): colour {}, HDR tone {}, Rec.709 look {}, HDR peak {:.0f} "
                            "nits, fit {}, exposure {:+.2f}, calibration {}, stabilisation {}, seam {}, gain {}, "
                            "parallax {}, Program Monitor Colour {}",
                            now.generation, nameOf(path), identity.volume, identity.index, publisher.token,
                            publisher.fromHost ? "" : " (its defaults: the host gave it no settings)",
                            publisher.importerId, static_cast<int>(prefs.colorOutput),
                            static_cast<int>(prefs.hdrToneChoice()),  // [WP-HDRTONE] PrefsHdrTone value
                            prefs.lookChoice() == PrefsLook::Standard ? "standard" : "dji",
                            static_cast<double>(prefs.hdrPeakNits()),  // [WP-HDRPEAK]
                            static_cast<int>(prefs.dlogmFit), static_cast<double>(prefs.exposureStops),
                            static_cast<int>(prefs.calibration), static_cast<int>(prefs.stabilization),
                            static_cast<int>(prefs.seamSearch), static_cast<int>(prefs.gainMatch),
                            static_cast<int>(prefs.parallax),
                            prefs.directColourMode() == PrefsDirectColour::MatchSource ? "match Source monitor"
                                                                                       : "sequence space");
        } else if (outcome == Outcome::Refused) {
            // Two reasons to refuse, worded apart so a field log says which.
            PluginLog::info("direct: kept Source Settings generation {} for '{}' (colour {}, exposure {:+.2f}) from "
                            "importer instance #{}: instance #{} {} colour {}, exposure {:+.2f} - {}",
                            now.generation, nameOf(path), static_cast<int>(now.prefs.colorOutput),
                            static_cast<double>(now.prefs.exposureStops), now.publisher, publisher.token,
                            publisher.fromHost ? "is older and holds" : "was given no settings; its defaults are",
                            static_cast<int>(prefs.colorOutput), static_cast<double>(prefs.exposureStops),
                            publisher.fromHost ? "the direct path follows the newest instance"
                                               : "defaults never override settings the host handed over");
        }
    } catch (...) {
        // A failed publish only means the engine renders this clip with the
        // settings it had; never worth failing the importer call over.
    }
}

// ---- [/WP-SETTINGS] -----------------------------------------------------------

bool enginePublishedPrefs(const std::filesystem::path& path, PrefsBlob& out) noexcept {
    try {
        PublishedSettings found;
        if (!publishedPrefs(keyFor(path), found)) {
            return false;
        }
        out = found.prefs;
        return true;
    } catch (...) {
        // An identity lookup that fails is simply "nothing published".
        return false;
    }
}

bool engineSourceSettingsPrefs(const std::filesystem::path& path, PrefsBlob& out) noexcept {
    try {
        // Return true only when OpenOSVSourceSettings.aex explicitly pushed a
        // translated PrefsBlob for this file identity during this session.
        PublishedSettings found;
        if (!publishedPrefs(keyFor(path), found) || !found.fromSourceSettingsEffect) {
            return false;
        }
        out = found.prefs;
        return true;
    } catch (...) {
        return false;
    }
}

namespace {

/// Process-wide table of live Premiere-opened ImporterInstance objects.
///
/// WHY THIS EXISTS.  When the user edits a control in Effect Controls,
/// Premiere Pro sends PF_Cmd_TRANSLATE_PARAMS_TO_PREFS on the existing effect
/// instance FIRST and then, ~1 ms later, re-instantiates OpenOSV Source
/// Settings with default params[] and sends PF_Cmd_SEQUENCE_SETUP (which calls
/// imPerformSourceSettingsCommand).  Furthermore, while Open 360 Reframe is on
/// the clip (Direct GPU path), Premiere never calls imGetSourceVideo on the
/// importer at all.  Without a synchronous notification from
/// translateParamsToPrefs, the importer's live instance kept its old settings,
/// answered PerformSourceSettingsCommand with the stale blob 1 ms later, and
/// reverted the user's edit.
///
/// LOCK ORDER.  `dispatchMutex` is acquired ONLY at the outer boundary of
/// OsvEngine_PublishSourceSettings, engineUnregisterInstance and
/// engineClipPutDown (never while ImporterInstance::m_mutex or
/// Registry::mutex is held).  `tableMutex` is a
/// leaf lock protecting `instances` and `lastActive` for a few instructions at
/// a time and is never held across any call.  Therefore:
///   dispatchMutex -> ImporterInstance::m_mutex -> Registry::mutex
/// is strictly acyclic and no instance can finish ~ImporterInstance() while a
/// synchronous Source Settings publication is dispatching to it.
///
/// The idle sweep's thread (trimIdleImporterClips() below) walks the instances
/// too.  It takes the same locks in the same order, and only ever with
/// try_lock, so it can neither close a cycle nor wait.
struct LiveInstanceTable {
    std::recursive_mutex dispatchMutex;
    std::mutex tableMutex;
    std::vector<ImporterInstance*> instances;
    ImporterInstance* lastActive = nullptr;
};

/// Created on first use and intentionally leaked at process exit, matching
/// Registry and IdentityCache.
[[nodiscard]] LiveInstanceTable& liveInstanceTable() {
    static LiveInstanceTable* table = new LiveInstanceTable();
    return *table;
}

}  // namespace

void engineRegisterInstance(ImporterInstance* instance) noexcept {
    if (!instance) {
        return;
    }
    try {
        // Leaf lock only: record the pointer if it is not already present.
        LiveInstanceTable& table = liveInstanceTable();
        std::lock_guard<std::mutex> lock(table.tableMutex);
        if (std::find(table.instances.begin(), table.instances.end(), instance) == table.instances.end()) {
            table.instances.push_back(instance);
        }
    } catch (...) {
    }
}

void engineUnregisterInstance(ImporterInstance* instance) noexcept {
    if (!instance) {
        return;
    }
    try {
        // Acquire dispatchMutex first so any in-flight OsvEngine_PublishSourceSettings
        // call finishes before this instance's destructor tears down its members.
        LiveInstanceTable& table = liveInstanceTable();
        std::lock_guard<std::recursive_mutex> dispatchLock(table.dispatchMutex);
        std::lock_guard<std::mutex> tableLock(table.tableMutex);
        table.instances.erase(std::remove(table.instances.begin(), table.instances.end(), instance),
                              table.instances.end());
        if (table.lastActive == instance) {
            table.lastActive = nullptr;
        }
    } catch (...) {
    }
}

void engineBindPrefsBuffer(ImporterInstance* instance, const void* prefsPC) noexcept {
    if (!instance || instance->engineOwned()) {
        return;
    }
    try {
        // Store the opaque buffer address on the instance (never dereferenced)
        // so PF_Cmd_TRANSLATE_PARAMS_TO_PREFS can match extra->prefsPC back to it.
        if (prefsPC) {
            instance->setHostPrefsBuffer(prefsPC);
        }
        LiveInstanceTable& table = liveInstanceTable();
        std::lock_guard<std::mutex> lock(table.tableMutex);
        table.lastActive = instance;
    } catch (...) {
    }
}

void engineNoteSourceSettingsInstance(ImporterInstance* instance) noexcept {
    if (!instance || instance->engineOwned()) {
        return;
    }
    try {
        // Record the instance most recently queried by imPerformSourceSettingsCommand
        // or imGetInfo8 as the fallback when extra->prefsPC has not been bound yet.
        LiveInstanceTable& table = liveInstanceTable();
        std::lock_guard<std::mutex> lock(table.tableMutex);
        table.lastActive = instance;
    } catch (...) {
    }
}

/// Apply a newly translated Source Settings blob to all live Premiere-opened
/// instances of the target clip and publish it to the direct-GPU engine.
[[nodiscard]] std::int32_t publishSourceSettingsFromEffect(const void* prefsPC, const void* blobBytes,
                                                           std::uint32_t blobSize) noexcept {
    if (!blobBytes || blobSize < PrefsBlob::kSize) {
        return OSV_ENGINE_ERR_ARGUMENT;
    }
    PrefsBlob probe{};
    std::memcpy(&probe, blobBytes, PrefsBlob::kSize);
    if (!probe.isValid()) {
        return OSV_ENGINE_ERR_ARGUMENT;
    }
    const PrefsBlob incoming = PrefsBlob::fromBytes(blobBytes, blobSize);
    const std::uintptr_t prefsToken = reinterpret_cast<std::uintptr_t>(prefsPC);

    // Hold dispatchMutex so no registered ImporterInstance can be destroyed
    // while we inspect the candidates and push the new prefs into them.
    LiveInstanceTable& table = liveInstanceTable();
    std::lock_guard<std::recursive_mutex> dispatchLock(table.dispatchMutex);

    std::vector<ImporterInstance*> candidates;
    ImporterInstance* lastActive = nullptr;
    {
        std::lock_guard<std::mutex> tableLock(table.tableMutex);
        candidates.reserve(table.instances.size());
        for (ImporterInstance* inst : table.instances) {
            if (inst && !inst->engineOwned()) {
                candidates.push_back(inst);
            }
        }
        lastActive = table.lastActive;
    }
    if (candidates.empty()) {
        return OSV_ENGINE_OK;
    }

    // 1. Prefer an instance whose bound host prefs buffer address matches
    //    `prefsPC` (set in imGetInfo8's syncClipPrefsBlock).
    ImporterInstance* primary = nullptr;
    if (prefsToken != 0) {
        for (ImporterInstance* inst : candidates) {
            if (inst->hostPrefsBuffer() == prefsToken) {
                primary = inst;
                break;
            }
        }
    }

    // 2. If Premiere passed a buffer address not yet bound in imGetInfo8,
    //    prefer an unbound instance (starting with `lastActive`, then the
    //    newest unbound clip) so a buffer belonging to a newly opened clip can
    //    never overwrite an older clip that already bound a different buffer.
    //    When `prefsPC` itself is null (`prefsToken == 0`), fall back to
    //    `lastActive` or the newest live clip.
    if (!primary) {
        if (prefsToken != 0) {
            if (lastActive && lastActive->hostPrefsBuffer() == 0 &&
                std::find(candidates.begin(), candidates.end(), lastActive) != candidates.end()) {
                primary = lastActive;
            } else {
                for (auto it = candidates.rbegin(); it != candidates.rend(); ++it) {
                    if ((*it)->hostPrefsBuffer() == 0) {
                        primary = *it;
                        break;
                    }
                }
            }
            if (primary) {
                primary->setHostPrefsBuffer(prefsPC);
            }
        } else {
            if (lastActive && std::find(candidates.begin(), candidates.end(), lastActive) != candidates.end()) {
                primary = lastActive;
            } else {
                primary = candidates.back();
            }
        }
    }
    if (!primary) {
        return OSV_ENGINE_OK;
    }

    // 3. Apply the new settings to `primary` and to every other live
    //    Premiere-opened instance of the same underlying media file on disk,
    //    so imPerformSourceSettingsCommand, imGetIndColorSpace, imGetSourceVideo
    //    and OsvEngine_QuerySettings / OsvEngine_AcquireFrame all agree at once.
    const std::wstring targetKey = keyFor(primary->path());
    for (ImporterInstance* inst : candidates) {
        if (inst == primary ||
            (prefsToken != 0 && inst->hostPrefsBuffer() == prefsToken) ||
            keyFor(inst->path()) == targetKey) {
            inst->applyPrefsFromSourceSettings(incoming);
        }
    }
    try {
        // Mark the file's published entry as originating from the Source
        // Settings effect so any subsequent ImporterInstance Premiere opens
        // for the same file inherits these settings immediately.
        Registry& r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        const auto it = r.prefs.find(targetKey);
        if (it != r.prefs.end()) {
            it->second.fromSourceSettingsEffect = true;
        }
    } catch (...) {
    }
    return OSV_ENGINE_OK;
}

// ===========================================================================
//  Idle clips give their VRAM back (see Engine.h)
// ===========================================================================
//
// Which clips, and in what order, is video::planVramSweep()'s decision.  This
// is the part with the locks in it.
//
// LOCK ORDER.  The order of the whole file is
//   dispatchMutex -> ImporterInstance::m_mutex -> Registry::mutex
// (LiveInstanceTable above), and a sweep keeps to it by holding next to nothing:
//   * it is entered with none of the three held;
//   * Registry::mutex is held only while the list of clips is copied, and is
//     let go of before any clip is touched;
//   * a clip's m_mutex is only ever try_locked, one clip at a time.  A clip
//     that is busy is not idle, and no render waits behind a sweep of others;
//   * the instances Premiere opened are plain pointers, which only
//     dispatchMutex keeps alive.  The timer alone sweeps those, and try_locks
//     that one as well.  (engineClipPutDown() waits for it, to copy their
//     paths, and lets go of it before it touches a clip);
//   * the timer's own mutex is a leaf: nothing is called with it held.
// The references a sweep takes are dropped with no lock held, because the last
// one runs ~ImporterInstance(), which takes dispatchMutex.

namespace {

using SweepClock = std::chrono::steady_clock;

/// How often the timer looks while a clip holds a decoder (the decoder pool's
/// reaper keeps the same pace).
constexpr std::chrono::milliseconds kSweepPoll{1000};

/// How long engineShutdown() waits for the timer's thread to be gone.  It only
/// has to finish the step it is on.
constexpr DWORD kSweepStopWaitMs = 2000;

/// @brief When a sweep acts: the decoder pool's own numbers, because a decoder
/// parked there and one an idle clip still holds are the same thing to the card.
[[nodiscard]] video::VramSweepRules sweepRules() noexcept {
    const video::GpuDecoderPool::Limits limits = video::GpuDecoderPool::instance().limits();
    video::VramSweepRules rules;
    rules.idleRelease = limits.idleTtl;
    rules.floorBytes = static_cast<std::size_t>(limits.minFreeVramMiB) << 20;
    return rules;
}

/// @brief How long ago `clip` was last asked for a frame.  (A clip stamped by
/// another thread after `now` was read has not been idle at all.)
[[nodiscard]] std::chrono::milliseconds idleFor(const ImporterInstance& clip, SweepClock::time_point now) noexcept {
    const SweepClock::time_point last = clip.lastUse();
    return last >= now ? std::chrono::milliseconds{0} : std::chrono::duration_cast<std::chrono::milliseconds>(now - last);
}

/// @brief What the plan needs to know about one clip.
///
/// A clip that is too fresh to be asked, or busy, is reported as holding
/// nothing, so it cannot be chosen.
[[nodiscard]] video::VramClip sweepView(ImporterInstance& clip, bool current, SweepClock::time_point now,
                                        const video::VramSweepRules& rules) {
    video::VramClip view;
    view.current = current;
    view.idle = idleFor(clip, now);
    const ImporterInstance::UsePause pause = clip.lastPause();
    if (pause.resumedAt != SweepClock::time_point{}) {
        view.pausedAt = std::chrono::duration_cast<std::chrono::milliseconds>(now - pause.pausedAt);
        view.resumed = std::chrono::duration_cast<std::chrono::milliseconds>(now - pause.resumedAt);
    }
    if (current || view.idle < std::min(rules.idleUnderPressure, rules.idleRelease)) {
        return view;  // settled without a lock or a driver call
    }
    const std::unique_lock<std::mutex> lock(clip.lock(), std::try_to_lock);
    if (lock.owns_lock() && clip.holdsGpuDecodersLocked()) {
        view.holdsDecoder = true;
        view.freeBytes = clip.decoderDeviceFreeLocked();
    }
    return view;
}

/// @brief Carry out one step of a plan, if it is still called for.
///
/// Everything the plan was made from is looked at again under the clip's lock:
/// it may have been asked for a frame meanwhile, and the steps before this one
/// may have made enough room.
void takeSweepStep(ImporterInstance& clip, const video::VramStep& step, const video::VramSweepRules& rules) {
    const std::unique_lock<std::mutex> lock(clip.lock(), std::try_to_lock);
    if (!lock.owns_lock() ||
        idleFor(clip, SweepClock::now()) < (step.forRoom ? rules.idleUnderPressure : rules.idleRelease)) {
        return;
    }
    if (step.forRoom) {
        const std::optional<std::size_t> freeBytes = clip.decoderDeviceFreeLocked();
        if (!freeBytes || *freeBytes >= rules.floorBytes) {
            return;
        }
    }
    const char* why = step.forRoom ? "the card is short of memory" : "nobody has asked for it in a while";
    if (step.action == video::VramAction::Trim) {
        const std::size_t freed =
            clip.trimGpuDecodersLocked(video::GpuDecoderPool::instance().limits().cachedFramesKept);
        if (freed > 0) {
            PluginLog::info("video: idle '{}' gave {} MiB of cached frames back ({})", nameOf(clip.path()),
                            freed >> 20, why);
        }
    } else if (clip.releaseDecodersLocked()) {
        PluginLog::info("direct: idle '{}' closed its GPU decoder ({}); the next frame opens it again",
                        nameOf(clip.path()), why);
    }
}

/// @brief One sweep over the engine's own clips.
/// @param asking  Registry key of the clip a frame is being made of; it is
///                never chosen.  Empty when there is none.
/// @return True while a clip still holds a decoder (or was too busy to say).
bool sweepEngineClips(const std::wstring& asking) noexcept {
    try {
        // Declared before every lock, so the references are dropped after them.
        std::vector<std::shared_ptr<ImporterInstance>> clips;
        std::vector<video::VramClip> views;
        const video::VramSweepRules rules = sweepRules();
        const SweepClock::time_point now = SweepClock::now();
        std::size_t current = static_cast<std::size_t>(-1);
        {
            Registry& r = registry();
            std::lock_guard<std::mutex> lock(r.mutex);
            clips.reserve(r.clips.size());
            for (const auto& entry : r.clips) {
                if (!entry.second) {
                    continue;
                }
                if (!asking.empty() && entry.first == asking) {
                    current = clips.size();
                }
                clips.push_back(entry.second);
            }
        }
        views.reserve(clips.size());
        for (std::size_t i = 0; i < clips.size(); ++i) {
            views.push_back(sweepView(*clips[i], i == current, now, rules));
        }
        for (const video::VramStep& step : video::planVramSweep(views, rules)) {
            if (step.clip < clips.size()) {
                takeSweepStep(*clips[step.clip], step, rules);
            }
        }
        // ---- is there anything left to come back for? ------------------------
        for (const std::shared_ptr<ImporterInstance>& clip : clips) {
            const std::unique_lock<std::mutex> lock(clip->lock(), std::try_to_lock);
            if (!lock.owns_lock() || clip->holdsGpuDecodersLocked()) {
                return true;
            }
        }
        return false;
    } catch (...) {
        // Out of memory for the lists: no sweep this time.
        return true;
    }
}

/// @brief Trim - never close - idle clips Premiere itself opened, on a short card.
///
/// Their decoders are the host's to close (imQuietFile, imCloseFile); the
/// frames cached beside them are not worth a full card.  The timer's only: a
/// render thread must not hold dispatchMutex.
/// @return True while one of them holds a decoder (or could not be asked).
bool trimIdleImporterClips() noexcept {
    try {
        LiveInstanceTable& table = liveInstanceTable();
        // Somebody is publishing settings or closing a clip: next time.
        const std::unique_lock<std::recursive_mutex> dispatchLock(table.dispatchMutex, std::try_to_lock);
        if (!dispatchLock.owns_lock()) {
            return true;
        }
        std::vector<ImporterInstance*> clips;
        {
            std::lock_guard<std::mutex> tableLock(table.tableMutex);
            for (ImporterInstance* instance : table.instances) {
                if (instance && !instance->engineOwned()) {
                    clips.push_back(instance);
                }
            }
        }
        video::VramSweepRules rules = sweepRules();
        rules.trimOnly = true;
        const SweepClock::time_point now = SweepClock::now();
        std::vector<video::VramClip> views;
        views.reserve(clips.size());
        for (ImporterInstance* instance : clips) {
            views.push_back(sweepView(*instance, false, now, rules));
        }
        for (const video::VramStep& step : video::planVramSweep(views, rules)) {
            if (step.clip < clips.size()) {
                takeSweepStep(*clips[step.clip], step, rules);
            }
        }
        for (ImporterInstance* instance : clips) {
            const std::unique_lock<std::mutex> lock(instance->lock(), std::try_to_lock);
            if (!lock.owns_lock() || instance->holdsGpuDecodersLocked()) {
                return true;
            }
        }
        return false;
    } catch (...) {
        return true;
    }
}

/// The once-a-second sweep: a thread that runs while a clip holds a decoder.
/// Created on first use and never destroyed, like the registry.
struct SweepTimer {
    std::mutex mutex;
    std::condition_variable cv;
    /// Bumped by every stop; a thread started under an older number ends.
    std::uint64_t generation = 0;
    bool running = false;
    /// A clip has come to hold a decoder since the last look.  Without it, a
    /// thread that has just found nothing would end right after a frame
    /// relied on it.
    bool wanted = false;
    /// The latest thread, kept so a stop can wait for it to be gone.
    HANDLE thread = nullptr;
};

[[nodiscard]] SweepTimer& sweepTimer() {
    static SweepTimer* timer = new SweepTimer();
    return *timer;
}

/// @brief The timer's loop; returns when told to stop or nothing is held.
void sweepLoop(std::uint64_t generation) noexcept {
    try {
        SweepTimer& t = sweepTimer();
        std::unique_lock<std::mutex> lock(t.mutex);
        for (;;) {
            if (t.cv.wait_for(lock, kSweepPoll, [&] { return t.generation != generation; })) {
                return;
            }
            t.wanted = false;
            lock.unlock();
            const bool engineHolds = sweepEngineClips({});
            const bool importerHolds = trimIdleImporterClips();
            lock.lock();
            if (t.generation != generation) {
                return;
            }
            if (!engineHolds && !importerHolds && !t.wanted) {
                t.running = false;
                return;
            }
        }
    } catch (...) {
        // A mutex failure.  Say that nobody is looking any more, so the next
        // acquire starts a new thread.
        try {
            SweepTimer& t = sweepTimer();
            std::lock_guard<std::mutex> lock(t.mutex);
            if (t.generation == generation) {
                t.running = false;
            }
        } catch (...) {
        }
    }
}

/// What the timer's thread is started with.
struct SweepStart {
    std::uint64_t generation = 0;
    HMODULE module = nullptr;  ///< Reference on this module, released on exit.
};

/// Thread entry.  The module reference taken at the start keeps this code
/// mapped; FreeLibraryAndExitThread drops it and ends the thread in one call.
DWORD WINAPI sweepEntry(LPVOID param) {
    SweepStart start;
    if (param) {
        start = *static_cast<SweepStart*>(param);
        delete static_cast<SweepStart*>(param);
        sweepLoop(start.generation);
    }
    if (start.module) {
        ::FreeLibraryAndExitThread(start.module, 0);
    }
    return 0;
}

/// @brief Stop the timer and wait, bounded, for its thread to be gone.
void stopSweepTimer() noexcept {
    HANDLE thread = nullptr;
    try {
        SweepTimer& t = sweepTimer();
        {
            std::lock_guard<std::mutex> lock(t.mutex);
            ++t.generation;
            t.running = false;
            t.wanted = false;
            // Ours now, also when the thread has ended by itself: it may
            // still be on its way out of this module.
            std::swap(thread, t.thread);
        }
        t.cv.notify_all();
    } catch (...) {
    }
    if (thread) {
        if (::WaitForSingleObject(thread, kSweepStopWaitMs) != WAIT_OBJECT_0) {
            PluginLog::warn("direct: the idle sweep is still busy after {} ms", kSweepStopWaitMs);
        }
        ::CloseHandle(thread);
    }
}

/// @brief True while Premiere has an instance of its own of the file open,
/// quieted or not.
/// @param key  The file's registry key (keyFor()).
[[nodiscard]] bool openInPremiere(const std::wstring& key) {
    std::vector<std::filesystem::path> paths;
    {
        LiveInstanceTable& table = liveInstanceTable();
        // Keeps every instance alive while its path is copied.
        const std::lock_guard<std::recursive_mutex> dispatchLock(table.dispatchMutex);
        std::vector<ImporterInstance*> instances;
        {
            const std::lock_guard<std::mutex> tableLock(table.tableMutex);
            instances = table.instances;
        }
        for (const ImporterInstance* instance : instances) {
            if (instance && !instance->engineOwned()) {
                paths.push_back(instance->path());
            }
        }
    }
    // Outside the lock: naming a file may have to ask the disk.
    return std::any_of(paths.begin(), paths.end(),
                       [&key](const std::filesystem::path& path) { return keyFor(path) == key; });
}

}  // namespace

void engineWatchIdleClips() noexcept {
    try {
        SweepTimer& t = sweepTimer();
        std::lock_guard<std::mutex> lock(t.mutex);
        t.wanted = true;
        if (t.running) {
            return;
        }
        // The module must stay mapped for as long as the thread runs in it.
        HMODULE module = nullptr;
        if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                  reinterpret_cast<LPCWSTR>(reinterpret_cast<const void*>(&sweepEntry)), &module) ||
            !module) {
            return;
        }
        auto* start = new (std::nothrow) SweepStart{t.generation, module};
        HANDLE thread = start ? ::CreateThread(nullptr, 0, &sweepEntry, start, 0, nullptr) : nullptr;
        if (!thread) {
            delete start;
            ::FreeLibrary(module);
            PluginLog::oncef("direct/no-sweep", PluginLog::Level::Warn,
                             "direct: the idle sweep cannot start; idle clips give their VRAM back only when another "
                             "clip is rendered");
            return;
        }
        // The thread before this one cleared `running` as its last act.
        if (t.thread) {
            ::CloseHandle(t.thread);
        }
        t.thread = thread;
        t.running = true;
    } catch (...) {
        // Only a mutex can throw; the other sweeps go on.
    }
}

void engineClipPutDown(const std::filesystem::path& path) noexcept {
    try {
        const std::wstring key = keyFor(path);
        std::shared_ptr<ImporterInstance> twin;
        {
            Registry& r = registry();
            std::lock_guard<std::mutex> lock(r.mutex);
            const auto it = r.clips.find(key);
            if (it != r.clips.end()) {
                twin = it->second;
            }
        }
        // Premiere also quiets a clip the effect is busy with - its importer
        // instance has nothing to do then.  That one is left alone.
        if (twin && !engineDirectPathActive(path) && idleFor(*twin, SweepClock::now()) >= kDirectActiveWindow) {
            // And it quiets, a few seconds after the last frame, the clip the
            // playhead still stands on, only to wake it at the next touch.  So
            // while the file is open the engine does what the importer does
            // with its own decoder then: the frame cache goes back but for a
            // few frames, the decoder stays warm until its idle minute is up
            // or the card runs short.  Only a file Premiere has let go of
            // altogether loses it here.
            const bool stillOpen = openInPremiere(key);
            const std::unique_lock<std::mutex> lock(twin->lock(), std::try_to_lock);
            if (lock.owns_lock() && idleFor(*twin, SweepClock::now()) >= kDirectActiveWindow) {
                if (stillOpen) {
                    const std::size_t freed =
                        twin->trimGpuDecodersLocked(video::GpuDecoderPool::instance().limits().cachedFramesKept);
                    if (freed > 0) {
                        PluginLog::debug("direct: '{}' was put down; {} MiB of its cached frames went back",
                                         nameOf(path), freed >> 20);
                    }
                } else if (twin->releaseDecodersLocked()) {
                    PluginLog::info("direct: '{}' was closed, and its GPU decoder with it", nameOf(path));
                }
            }
        }
        twin.reset();
    } catch (...) {
    }
    // Whatever that clip left behind, the others are looked at too.
    (void)sweepEngineClips({});
}

void engineShutdown() noexcept {
    // The timer first: it must not be inside a decoder while they are closed.
    stopSweepTimer();
    try {
        Registry& r = registry();
        std::unordered_map<std::wstring, std::shared_ptr<ImporterInstance>> clips;
        {
            std::lock_guard<std::mutex> lock(r.mutex);
            clips.swap(r.clips);
        }
        if (!clips.empty()) {
            PluginLog::info("direct: engine releasing {} clip(s), {} frame lease(s) still out", clips.size(),
                            g_liveLeases.load());
        }
        // Destroyed here, outside the lock, while the driver is alive.  An
        // instance a live lease still references is freed with that lease.
        clips.clear();
    } catch (...) {
    }
}

// ===========================================================================
//  [WP-IMPORTER] direct-path activity per file (see Engine.h)
// ===========================================================================

namespace {

/// When each file last had a direct frame served, and how many so far.
/// Created on first use and never destroyed, like the registry: it holds no
/// CUDA state, but it is reached from render threads that may outlive a
/// static destructor's ordering at process exit.
struct DirectActivity {
    struct Entry {
        std::chrono::steady_clock::time_point last{};
        std::uint64_t frames = 0;
    };
    std::mutex mutex;
    std::unordered_map<std::wstring, Entry> files;
};

[[nodiscard]] DirectActivity& directActivity() {
    static DirectActivity* instance = new DirectActivity();
    return *instance;
}

}  // namespace

void engineNoteDirectFrame(const std::filesystem::path& path) noexcept {
    try {
        const std::wstring key = keyFor(path);
        bool first = false;
        {
            DirectActivity& a = directActivity();
            std::lock_guard<std::mutex> lock(a.mutex);
            DirectActivity::Entry& entry = a.files[key];
            first = entry.frames == 0;
            entry.last = std::chrono::steady_clock::now();
            ++entry.frames;
        }
        if (first) {
            PluginLog::info("direct: the effect renders '{}' from the fisheyes; the importer's equirect of it stays "
                            "full quality (it is the effect's fallback and every other view's picture)",
                            path.filename().string());
        }
    } catch (...) {
        // Diagnostics only: a failed note must never fail a frame.
    }
}

bool engineDirectPathActive(const std::filesystem::path& path, std::chrono::milliseconds window) noexcept {
    try {
        if (window.count() < 0) {
            return false;
        }
        const std::wstring key = keyFor(path);
        DirectActivity& a = directActivity();
        std::lock_guard<std::mutex> lock(a.mutex);
        const auto it = a.files.find(key);
        if (it == a.files.end() || it->second.frames == 0) {
            return false;
        }
        return std::chrono::steady_clock::now() - it->second.last <= window;
    } catch (...) {
        return false;
    }
}

std::uint64_t engineDirectFrameCount(const std::filesystem::path& path) noexcept {
    try {
        const std::wstring key = keyFor(path);
        DirectActivity& a = directActivity();
        std::lock_guard<std::mutex> lock(a.mutex);
        const auto it = a.files.find(key);
        return it == a.files.end() ? 0u : it->second.frames;
    } catch (...) {
        return 0;
    }
}

}  // namespace osv::premiere

// ===========================================================================
//  The exports
// ===========================================================================

using osv::premiere::EngineLease;
using osv::premiere::PluginLog;

extern "C" __declspec(dllexport) std::uint32_t OsvEngine_AbiVersion(void) {
    return OSV_ENGINE_ABI_VERSION;
}

extern "C" __declspec(dllexport) std::int32_t OsvEngine_AcquireFrame(const OsvEngineFrameRequest* request,
                                                                      OsvEngineFrame* out, char* error,
                                                                      std::int32_t errorCapacity) {
    using namespace osv;
    using namespace osv::premiere;
    try {
        // ---- the caller's structures ------------------------------------------
        if (!request || !out) {
            writeError(error, errorCapacity, "null request or frame");
            return OSV_ENGINE_ERR_ARGUMENT;
        }
        if (request->structSize < sizeof(OsvEngineFrameRequest) || out->structSize < sizeof(OsvEngineFrame)) {
            writeError(error, errorCapacity, "structure size mismatch (built from a different ABI)");
            return OSV_ENGINE_ERR_VERSION;
        }
        // Everything past structSize is ours to fill; start from zero so a
        // failure never leaves a stale pointer for the caller to trust.
        const std::uint32_t outSize = out->structSize;
        std::memset(out, 0, sizeof(OsvEngineFrame));
        out->structSize = outSize;
        out->paramsSize = static_cast<std::uint32_t>(sizeof(OsvRenderParams));

        if (!request->path || !request->cuContext) {
            writeError(error, errorCapacity, "null path or CUDA context");
            return OSV_ENGINE_ERR_ARGUMENT;
        }
        const std::size_t pathLen = wcsnlen(request->path, kMaxPathChars + 1);
        if (pathLen == 0 || pathLen > kMaxPathChars) {
            writeError(error, errorCapacity, "empty or unterminated path");
            return OSV_ENGINE_ERR_ARGUMENT;
        }
        if (request->mediaTicks < 0) {
            writeError(error, errorCapacity, "negative media time");
            return OSV_ENGINE_ERR_ARGUMENT;
        }
        if (request->purpose != OSV_ENGINE_PURPOSE_EXACT && request->purpose != OSV_ENGINE_PURPOSE_INTERACTIVE) {
            writeError(error, errorCapacity, "unknown purpose");
            return OSV_ENGINE_ERR_ARGUMENT;
        }
        if (request->outputTransfer != OSV_ENGINE_TRANSFER_FROM_CLIP &&
            (request->outputTransfer < 0 || request->outputTransfer > OSV_TRANSFER_PASSTHROUGH)) {
            writeError(error, errorCapacity, "unknown output transfer");
            return OSV_ENGINE_ERR_ARGUMENT;
        }
        const std::filesystem::path path(std::wstring(request->path, pathLen));
        // [WP-SETTINGS] One identity lookup for both the clip and its settings.
        const std::wstring key = keyFor(path);

        // ---- the clip -------------------------------------------------------------
        std::string openError;
        std::shared_ptr<ImporterInstance> clip = clipFor(path, key, openError);
        if (!clip) {
            writeError(error, errorCapacity, openError);
            return OSV_ENGINE_ERR_SOURCE;
        }

        // ---- the caller's context, for everything below ----------------------------
        const CUcontext context = static_cast<CUcontext>(request->cuContext);
        ContextScope scope(context);
        if (!scope.ok()) {
            writeError(error, errorCapacity, "cannot make the CUDA context current");
            return OSV_ENGINE_ERR_GPU;
        }

        // ---- room on the card -----------------------------------------------------
        // Before the clip's lock, and before its decoder may have to be opened:
        // clips nobody is looking at give their VRAM back first.  Decoders
        // parked by Premiere's own instances are nobody's at all.
        video::GpuDecoderPool::instance().trim();
        (void)sweepEngineClips(key);
        engineWatchIdleClips();

        auto lease = std::make_unique<EngineLease>();
        lease->clip = clip;
        lease->context = context;
        std::uint32_t index = 0;
        bool exact = true;
        render::RenderJob job;
        // [WP-SETTINGS] The settings this frame is rendered with, for the caller.
        OsvEngineClipSettings frameSettings{};
        {
            std::lock_guard<std::mutex> lock(clip->lock());

            // ---- [WP-SETTINGS] the user's Source Settings for this file -----------
            // As the newest of Premiere's instances published them (a no-op
            // when nothing changed).  Read once: the generation reported with
            // the frame is exactly the one applied to it, even if another
            // publication lands while the frame is being built.
            PublishedSettings published;
            const bool known = publishedPrefs(key, published);
            if (known) {
                const PrefsBlob before = clip->prefsLocked();
                clip->applyPrefsLocked(&published.prefs, PrefsBlob::kSize);
                if (!(before == clip->prefsLocked())) {
                    PluginLog::info("direct: engine now renders '{}' with Source Settings generation {}: colour {}, "
                                    "exposure {:+.2f}, fit {}, calibration {}, stabilisation {} (was colour {}, "
                                    "exposure {:+.2f}, fit {}, calibration {}, stabilisation {})",
                                    nameOf(path), published.generation, static_cast<int>(published.prefs.colorOutput),
                                    static_cast<double>(published.prefs.exposureStops),
                                    static_cast<int>(published.prefs.dlogmFit),
                                    static_cast<int>(published.prefs.calibration),
                                    static_cast<int>(published.prefs.stabilization),
                                    static_cast<int>(before.colorOutput), static_cast<double>(before.exposureStops),
                                    static_cast<int>(before.dlogmFit), static_cast<int>(before.calibration),
                                    static_cast<int>(before.stabilization));
                }
            }
            fillClipSettings(frameSettings, clip->prefsLocked(), known ? published.generation : 0u,
                             known ? published.identity : identityOf(path));

            index = frameIndexForTicks(*clip, request->mediaTicks);
            const RenderPurpose purpose =
                request->purpose == OSV_ENGINE_PURPOSE_EXACT ? RenderPurpose::Exact : RenderPurpose::Interactive;
            auto frame = clip->directFrame(index, context, purpose, request->outputTransfer);
            if (!frame.ok()) {
                writeError(error, errorCapacity, frame.error().message);
                // A stream-timing failure is a decode failure to the caller too.
                const bool decode = frame.error().code == ErrorCode::Decoder || frame.error().code == ErrorCode::Timing;
                return decode ? OSV_ENGINE_ERR_DECODE : OSV_ENGINE_ERR_INTERNAL;
            }
            lease->frame = std::move(frame.value().lease);
            job = std::move(frame.value().job);
            exact = frame.value().exact;
        }

        // ---- the two tables, in the caller's context ----------------------------------
        Status uploaded = uploadTable(job.params.seamShiftEnabled ? job.seamShiftDeg : std::vector<float>{},
                                      lease->seam);
        if (uploaded.ok()) {
            uploaded = uploadTable(job.params.warpEnabled ? job.warpGrid : std::vector<float>{}, lease->warp);
        }
        // [WP-SEAM] the carved blend-seam table, a few KB like the others.
        if (uploaded.ok()) {
            uploaded = uploadTable(job.params.blendSeamEnabled ? job.blendSeam : std::vector<float>{},
                                   lease->blendSeam);
        }
        // [WP-PHOTO] the photometric seam table (~50 KB: gain grid plus rim).
        if (uploaded.ok()) {
            uploaded = uploadTable(job.params.photoEnabled ? job.photoField : std::vector<float>{}, lease->photo);
        }
        if (!uploaded.ok()) {
            lease->freeTables();
            writeError(error, errorCapacity, uploaded.error().message);
            return OSV_ENGINE_ERR_GPU;
        }

        // [WP-SEAMTOOLS] The seam smoothing's low band, built from this
        // frame's planes on the caller's stream.  A build that fails costs
        // the frame its smoothing, never the frame: the block is switched
        // back to single-band, which is exactly the render without it.
        if (job.params.seamSmoothEnabled) {
            const Status built = buildSeamLow(job, *lease, request->cuStream);
            if (!built.ok()) {
                if (lease->seamLow) {
                    (void)cuMemFree(lease->seamLow);
                    lease->seamLow = 0;
                }
                if (lease->seamLowScratch) {
                    (void)cuMemFree(lease->seamLowScratch);
                    lease->seamLowScratch = 0;
                }
                job.params.seamSmoothEnabled = 0;
                PluginLog::oncef("direct/seam-low-failed", PluginLog::Level::Warn,
                                 "direct: seam smoothing's low band could not be built ({}); rendering without it",
                                 built.error().message);
            }
        }

        // ---- hand it over -----------------------------------------------------------------
        out->stitch = job.params;
        out->planes[0] = job.planes[0];
        out->planes[1] = job.planes[1];
        out->seamDevice = reinterpret_cast<const float*>(static_cast<std::uintptr_t>(lease->seam));
        out->warpDevice = reinterpret_cast<const float*>(static_cast<std::uintptr_t>(lease->warp));
        // [WP-SEAM]
        out->blendSeamDevice = reinterpret_cast<const float*>(static_cast<std::uintptr_t>(lease->blendSeam));
        // [WP-PHOTO]
        out->photoDevice = reinterpret_cast<const float*>(static_cast<std::uintptr_t>(lease->photo));
        // [WP-SEAMTOOLS]
        out->seamLowDevice = reinterpret_cast<const float*>(static_cast<std::uintptr_t>(lease->seamLow));
        // The stitch block is an equirect block, whose Rout is exactly the
        // frame's body-from-world stabilisation.
        std::memcpy(out->bodyFromWorld, job.params.Rout, sizeof(out->bodyFromWorld));
        out->frameIndex = index;
        out->exact = exact ? 1 : 0;
        out->settings = frameSettings;  // [WP-SETTINGS]
        out->lease = lease.release();
        g_liveLeases.fetch_add(1);

        // [WP-IMPORTER] the importer's side learns that this file is being
        // rendered directly (diagnostics only - see Engine.h for why the
        // importer's own frame must not change because of it).
        engineNoteDirectFrame(path);
        clip->markUsed();  // idle from here on, not from when a long render began

        PluginLog::oncef("direct/first-frame", PluginLog::Level::Info,
                         "direct: first frame served - '{}' frame {} (media {} ticks), transfer {}, seam {}, warp {}, "
                         "blend seam {}, seam smoothing {}, Source Settings generation {}",
                         nameOf(path), index, static_cast<long long>(request->mediaTicks), out->stitch.color.transfer,
                         out->seamDevice ? "yes" : "no", out->warpDevice ? "yes" : "no",
                         out->blendSeamDevice ? "yes" : "no", out->seamLowDevice ? "yes" : "no",
                         out->settings.generation);
        return OSV_ENGINE_OK;
    } catch (const std::exception& e) {
        writeError(error, errorCapacity, std::string("internal error: ") + e.what());
        return OSV_ENGINE_ERR_INTERNAL;
    } catch (...) {
        writeError(error, errorCapacity, "internal error");
        return OSV_ENGINE_ERR_INTERNAL;
    }
}

// ---- [WP-SETTINGS] ------------------------------------------------------------

extern "C" __declspec(dllexport) std::int32_t OsvEngine_QuerySettings(const wchar_t* pathPtr,
                                                                       OsvEngineClipSettings* out, char* error,
                                                                       std::int32_t errorCapacity) {
    using namespace osv::premiere;
    try {
        // ---- the caller's structures ------------------------------------------
        if (!pathPtr || !out) {
            writeError(error, errorCapacity, "null path or settings block");
            return OSV_ENGINE_ERR_ARGUMENT;
        }
        if (out->structSize < sizeof(OsvEngineClipSettings)) {
            writeError(error, errorCapacity, "settings block size mismatch (built from a different ABI)");
            return OSV_ENGINE_ERR_VERSION;
        }
        const std::size_t pathLen = wcsnlen(pathPtr, kMaxPathChars + 1);
        if (pathLen == 0 || pathLen > kMaxPathChars) {
            writeError(error, errorCapacity, "empty or unterminated path");
            return OSV_ENGINE_ERR_ARGUMENT;
        }
        const std::filesystem::path path(std::wstring(pathPtr, pathLen));

        // ---- what is in force -----------------------------------------------------
        // No clip is opened and nothing touches the GPU: this is the cheap
        // question the effect asks before deciding whether to decode at all.
        const std::wstring key = keyFor(path);
        PublishedSettings published;
        if (publishedPrefs(key, published)) {
            fillClipSettings(*out, published.prefs, published.generation, published.identity);
        } else {
            // Generation 0: what the engine WOULD render (its defaults), and
            // the file's identity so the caller's log can still name it.
            fillClipSettings(*out, PrefsBlob::defaults(), 0u, identityOf(path));
        }
        return OSV_ENGINE_OK;
    } catch (const std::exception& e) {
        writeError(error, errorCapacity, std::string("internal error: ") + e.what());
        return OSV_ENGINE_ERR_INTERNAL;
    } catch (...) {
        writeError(error, errorCapacity, "internal error");
        return OSV_ENGINE_ERR_INTERNAL;
    }
}

extern "C" __declspec(dllexport) std::int32_t OsvEngine_PublishSourceSettings(const void* prefsPC,
                                                                               const void* blobBytes,
                                                                               std::uint32_t blobSize) {
    try {
        // Called from OpenOSVSourceSettings.aex inside PF_Cmd_TRANSLATE_PARAMS_TO_PREFS
        // to push a control edit immediately to the live ImporterInstance(s)
        // and the direct-GPU engine registry.
        return osv::premiere::publishSourceSettingsFromEffect(prefsPC, blobBytes, blobSize);
    } catch (...) {
        return OSV_ENGINE_ERR_INTERNAL;
    }
}

// ---- [/WP-SETTINGS] -----------------------------------------------------------

extern "C" __declspec(dllexport) void OsvEngine_ReleaseFrame(void* leasePtr, void* cuStream) {
    try {
        if (!leasePtr) {
            return;
        }
        auto* lease = static_cast<EngineLease*>(leasePtr);
        if (lease->magic != osv::premiere::kLeaseMagic) {
            PluginLog::oncef("direct/bad-lease", PluginLog::Level::Error,
                             "direct: OsvEngine_ReleaseFrame was handed something that is not a live lease");
            return;
        }
        {
            osv::premiere::ContextScope scope(lease->context);
            // The frame slot: recycled only once the caller's stream has
            // passed this point, so the caller never synchronises for us.
            if (cuStream) {
                (void)lease->frame.releaseAfter(cuStream);
                // The tables are freed immediately below; wait for the reads
                // queued on that stream first (instant when the caller has
                // already synchronised, as the effect does).
                (void)cuStreamSynchronize(static_cast<CUstream>(cuStream));
            } else {
                lease->frame.release();
            }
            lease->freeTables();
        }
        lease->magic = 0;
        delete lease;
        osv::premiere::g_liveLeases.fetch_sub(1);
    } catch (...) {
        // Never across the C boundary.
    }
}
