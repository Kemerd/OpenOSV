// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// OfxSource.cpp - the OpenOSV Source generator (OfxSource.h).
//
// One generator, two hosts:
//
//   * DaVinci Resolve (and any host but VEGAS): a 32-bit float RGBA output,
//     stated in the clip preferences, at full levels; instance-safe renders;
//     the "Choose .OSV File..." button, because Resolve's file field has no
//     Browse button - exactly as before VEGAS support existed;
//   * VEGAS Pro: an 8-bit or float output in R G B A or B G R A, in the depth
//     VEGAS picks for the project (the clip preferences leave it alone), at
//     the levels the VEGAS-only Output Levels control names; unsafe renders,
//     because VEGAS clones any safer plug-in once per render thread and every
//     clone would open its own decoder; and no Choose button, because VEGAS
//     gives the file field a Browse button of its own.
//
// Every difference keys on hostProfile() (OfxHost.h) and on nothing else.
//
// VEGAS playback.  VEGAS names a quality for every render (renderModeFor(),
// OfxHost.h): Draft and Preview - what its Preview window plays at - render
// as playback frames (no waiting for analyses, no seam search, parallax or
// ghost fit), and with Playback Proxy on they are stitched from the .LRF
// the camera recorded beside the .OSV.  Good and Best, the qualities a file
// render uses, stitch the .OSV in full.  Under Resolve nothing of this
// applies: it never names a quality, and has no Playback Proxy control.

#include "OfxSource.h"

#include "OfxCamera.h"
#include "OfxCuda.h"
#include "OfxFileDialog.h"
#include "OfxGpuView.h"
#include "OfxHostImage.h"
#include "OfxInteract.h"
#include "OfxRender.h"
#include "OfxSourceParams.h"

#include "AudioExport.h"
#include "DirectRender.h"
#include "HostContext.h"
#include "ImporterInstance.h"
#include "PluginLog.h"
#include "PrefsBlob.h"
#include "ReframeCpu.h"
#include "SourceSettingsMapping.h"

#include "osv/meta/FormatInfo.h"
#include "osv/meta/Types.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace osv::ofx::source {

using osv::premiere::HostContext;
using osv::premiere::ImporterInstance;
using osv::premiere::OutputGeometry;
using osv::premiere::PluginLog;
using osv::premiere::PrefsBlob;
using osv::premiere::RenderPurpose;

namespace {

// ===========================================================================
//  The clip cache
//
//  An ImporterInstance is heavy - a mapped container, a decoder, per-clip
//  analyses that take seconds to measure - and a Resolve timeline easily
//  holds the same .OSV many times over: every razor cut of a generator is a
//  new effect instance.  So instances are shared by (file, settings): cuts
//  with the same Source settings share one engine and its analyses, while a
//  cut with different settings gets its own, and never makes the other one
//  re-measure.
//
//  The cache holds weak references; the generator instances hold the strong
//  ones.  A clip no instance uses any more is destroyed with the last
//  instance that did, and its entry is swept on the next lookup.
// ===========================================================================

/// The identity of one engine instance: the file and the settings blob.
struct ClipKey {
    std::wstring path;                         ///< Normalised, lower-cased.
    std::array<unsigned char, PrefsBlob::kSize> prefs{};  ///< The blob's bytes.

    [[nodiscard]] bool operator<(const ClipKey& o) const noexcept {
        if (path != o.path) {
            return path < o.path;
        }
        return prefs < o.prefs;
    }
};

std::mutex g_cacheMutex;
std::map<ClipKey, std::weak_ptr<ImporterInstance>> g_cache;

/// A path spelled the way two spellings of the same file agree on: absolute
/// and lexically normalised - and lower-case on Windows, where NTFS ignores
/// case.  Not on macOS: an APFS volume may be case-SENSITIVE, and folding
/// case there would give two different clips one engine.
[[nodiscard]] std::wstring normalisedPath(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::absolute(path, ec);
    if (ec) {
        abs = path;
    }
    std::wstring s = abs.lexically_normal().wstring();
#if defined(_WIN32)
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(std::towlower(c));
    }
#endif
    return s;
}

/// A clip not asked for a frame this long is not on screen: a transition or a
/// picture-in-picture asks for both of its clips every frame.
constexpr std::chrono::milliseconds kIdleClip{2000};

/// Free the decoders of clips nobody is looking at, longest idle first, until
/// `enough()`.  Every generator of every timeline the host has open keeps its
/// engine alive, so without this each clip visited holds 1 GB or more of VRAM
/// until the card is full.  An idle clip only pays a decoder open (~100 ms)
/// when it is shown again.
///
/// Called from inside another clip's render, with that clip's lock held:
/// other clips are only ever try_locked, and one that is busy is not idle.
void releaseIdleDecoders(const std::function<bool()>& enough) {
    std::vector<std::shared_ptr<ImporterInstance>> idle;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        for (const auto& entry : g_cache) {
            if (std::shared_ptr<ImporterInstance> clip = entry.second.lock();
                clip && now - clip->lastUse() >= kIdleClip) {
                idle.push_back(std::move(clip));
            }
        }
    }
    std::sort(idle.begin(), idle.end(), [](const auto& a, const auto& b) { return a->lastUse() < b->lastUse(); });
    for (const std::shared_ptr<ImporterInstance>& clip : idle) {
        if (enough()) {
            return;
        }
        std::unique_lock<std::mutex> clipLock(clip->lock(), std::try_to_lock);
        if (clipLock.owns_lock() && clip->releaseDecodersLocked()) {
            PluginLog::info("ofx source: '{}' is idle; its GPU decoder made room for another clip",
                            clip->path().filename().string());
        }
    }
}

/// The engine for `path` with `prefs`, opened and ready to render; null with
/// `error` set when the file cannot be opened as an Osmo 360 clip.
[[nodiscard]] std::shared_ptr<ImporterInstance> acquireClip(const std::filesystem::path& path, const PrefsBlob& prefs,
                                                           std::string& error) {
    ClipKey key;
    key.path = normalisedPath(path);
    std::memcpy(key.prefs.data(), &prefs, PrefsBlob::kSize);

    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        // Sweep the entries nobody holds any more.
        for (auto it = g_cache.begin(); it != g_cache.end();) {
            it = it->second.expired() ? g_cache.erase(it) : std::next(it);
        }
        auto found = g_cache.find(key);
        if (found != g_cache.end()) {
            if (std::shared_ptr<ImporterInstance> alive = found->second.lock()) {
                return alive;
            }
        }
    }

    // Open OUTSIDE the lock: parsing the container and building the rig takes
    // a moment, and another instance's lookup must not wait for it.
    auto clip = std::make_shared<ImporterInstance>(path);
    // Not one of Premiere's instances: its settings are not published to the
    // (Premiere-only) direct path registry.
    clip->setEngineOwned(true);
    clip->setDecoderRoomHook(releaseIdleDecoders);
    clip->markUsed();
    // Seeded BEFORE open(), because open() builds the lens rig from the
    // calibration in force - exactly how the importer seeds a new clip.
    clip->seedStartingPrefs(prefs, std::string());
    const Status opened = clip->open();
    if (!opened.ok()) {
        error = opened.error().message;
        return nullptr;
    }
    clip->applyPrefs(&prefs, PrefsBlob::kSize);

    std::lock_guard<std::mutex> lock(g_cacheMutex);
    // Another instance may have opened the same clip meanwhile; the first one
    // in wins, so both share it.
    auto found = g_cache.find(key);
    if (found != g_cache.end()) {
        if (std::shared_ptr<ImporterInstance> alive = found->second.lock()) {
            return alive;
        }
    }
    g_cache[key] = clip;
    PluginLog::info("ofx source: opened '{}' ({} frames at {:.3f} fps, {})", path.filename().string(),
                    clip->ownTimelineFrameCount(), clip->fps(), meta::modeName(clip->format().mode));
    return clip;
}

// ===========================================================================
//  Per-instance state (kOfxPropInstanceData)
// ===========================================================================

/// What one generator instance keeps between actions.
struct Instance {
    std::mutex mutex;                           ///< Guards everything below.
    std::shared_ptr<ImporterInstance> clip;     ///< The engine it renders from.
    std::filesystem::path clipPath;             ///< The file `clip` was opened for.
    PrefsBlob clipPrefs = PrefsBlob::defaults();///< The settings `clip` was opened with.
    std::string lastProblem;                    ///< The last message shown, so it is shown once.
    bool loggedTiming = false;                  ///< The first render's timing has been logged.
    /// [WP-PAR] The first FIELD render (upper or lower) has been logged with
    /// its image bounds against the RoD.  An interlaced project's fields are
    /// rendered as whole frames today; the line is what tells, from a user's
    /// log, whether a host ever hands a half-height field image instead.
    bool loggedField = false;

    // ---- [VEGAS playback] the .LRF proxy that serves Draft / Preview frames ----
    /// The proxy engine, or null when the .OSV has none worth using.  Held
    /// here (strongly) for the same reason `clip` is: every cut of the clip
    /// shares it through the clip cache, and it lives while any cut does.
    std::shared_ptr<ImporterInstance> proxy;
    /// The .OSV and settings `proxy` was looked up for.  The answer - a
    /// proxy or none - is kept until either changes, so playback never asks
    /// the disk again per frame.
    std::filesystem::path proxyCheckedFor;
    PrefsBlob proxyPrefs = PrefsBlob::defaults();
    bool proxyChecked = false;
    /// The first playback frame served from the proxy has been logged.
    bool loggedProxy = false;
    /// Previous rendered engine sample index, to detect sequential playback /
    /// Deliver export and kick 1-frame async host decode prefetch on AMD HIP / OpenCL.
    std::int64_t lastEngineSample = -2;
};

[[nodiscard]] Instance* instanceOf(OfxImageEffectHandle effect) noexcept {
    return static_cast<Instance*>(getPointer(effectProps(effect), kOfxPropInstanceData));
}

/// UTF-8 path text -> a filesystem path.
[[nodiscard]] std::filesystem::path pathFromUtf8(const std::string& text) {
    std::u8string u8;
    u8.reserve(text.size());
    for (char c : text) {
        u8.push_back(static_cast<char8_t>(c));
    }
    return std::filesystem::path(u8);
}

/// The engine for this instance's file and settings, re-acquired when either
/// changed.  Null with `problem` set when there is nothing to render.
[[nodiscard]] std::shared_ptr<ImporterInstance> clipFor(Instance& inst, const std::string& pathText,
                                                       const PrefsBlob& prefs, std::string& problem) {
    if (pathText.empty()) {
        problem = "Choose an .OSV file for OpenOSV Source.";
        return nullptr;
    }
    const std::filesystem::path path = pathFromUtf8(pathText);
    std::lock_guard<std::mutex> lock(inst.mutex);
    if (inst.clip && inst.clipPath == path && std::memcmp(&inst.clipPrefs, &prefs, PrefsBlob::kSize) == 0) {
        return inst.clip;
    }
    std::string error;
    std::shared_ptr<ImporterInstance> clip = acquireClip(path, prefs, error);
    if (!clip) {
        problem = std::format("OpenOSV Source cannot open '{}': {}", path.filename().string(), error);
        return nullptr;
    }
    inst.clip = clip;
    inst.clipPath = path;
    inst.clipPrefs = prefs;
    return clip;
}

/// The .LRF proxy of the .OSV `osvPath` for `prefs`: the camera's own
/// low-resolution recording beside it, opened as an engine of its own (and
/// shared through the clip cache like any other).  Null when there is none
/// worth using: no .LRF beside the .OSV, one that cannot be opened, or one
/// that does not cover the .OSV's moments - the engine presents an .LRF on
/// its .OSV's timeline only when it does (isProxy()).
///
/// The answer is cached per instance until the file or the settings change,
/// so a playing timeline asks the disk once, not once per frame.
[[nodiscard]] std::shared_ptr<ImporterInstance> proxyFor(Instance& inst, const std::filesystem::path& osvPath,
                                                        const PrefsBlob& prefs) {
    std::lock_guard<std::mutex> lock(inst.mutex);
    if (inst.proxyChecked && inst.proxyCheckedFor == osvPath &&
        std::memcmp(&inst.proxyPrefs, &prefs, PrefsBlob::kSize) == 0) {
        return inst.proxy;  // possibly null: "no proxy" is an answer too
    }

    // ---- find and open it --------------------------------------------------------
    // Under the instance lock, exactly as clipFor() opens the clip: the
    // generator renders one frame at a time in VEGAS (render-unsafe), so the
    // lock only keeps a concurrent InstanceChanged off half-written fields.
    std::shared_ptr<ImporterInstance> proxy;
    const std::filesystem::path lrf = ImporterInstance::proxyFileFor(osvPath);
    if (!lrf.empty()) {
        std::string error;
        proxy = acquireClip(lrf, prefs, error);
        if (!proxy) {
            PluginLog::warn("ofx source: the proxy '{}' of '{}' cannot be opened ({}); playback stitches the .OSV",
                            lrf.filename().string(), osvPath.filename().string(), error);
        } else if (!proxy->isProxy()) {
            // An .LRF that does not overlap its .OSV's moments would show the
            // wrong part of the shot: never a stand-in for it.
            PluginLog::info("ofx source: '{}' does not cover the moments of '{}'; playback stitches the .OSV",
                            lrf.filename().string(), osvPath.filename().string());
            proxy.reset();
        }
    }
    inst.proxy = proxy;
    inst.proxyCheckedFor = osvPath;
    inst.proxyPrefs = prefs;
    inst.proxyChecked = true;
    return proxy;
}

/// The Clip read-out: what the user needs to trim the generator to.
[[nodiscard]] std::string describeClip(const ImporterInstance& clip) {
    const double fps = clip.fps();
    // The clip's own timeline: a recording that dropped frames runs as long
    // as its sound, with the gaps held (ImporterInstance::ownTimelineFrameCount).
    const std::uint32_t frames = clip.ownTimelineFrameCount();
    const double seconds = (fps > 0.0) ? static_cast<double>(frames) / fps : 0.0;
    const auto& format = clip.format();
    const char* mode = meta::modeName(format.mode);
    return std::format("{} - {} frames at {:.3f} fps ({:.2f} s) - {} - {}", mode, frames, fps, seconds,
                       meta::colorModeName(format.colorMode), clip.path().filename().string());
}

/// Show a problem once per distinct message (Resolve would otherwise pop the
/// same dialog on every frame of playback).
void reportOnce(OfxImageEffectHandle effect, Instance& inst, const std::string& problem) {
    {
        std::lock_guard<std::mutex> lock(inst.mutex);
        if (inst.lastProblem == problem) {
            return;
        }
        inst.lastProblem = problem;
    }
    PluginLog::warn("ofx source: {}", problem);
    postMessage(effect, kOfxMessageError, problem);
}

/// The settings blob the controls describe at `time`.
[[nodiscard]] PrefsBlob prefsAt(OfxParamSetHandle params, OfxTime time) noexcept {
    return premiere::sourcesettings::prefsFromControls(source_params::read(params, time));
}

/// Refresh the Clip read-out for the file the controls name.
void refreshClipInfo(OfxImageEffectHandle effect, OfxTime time) {
    OfxParamSetHandle params = effectParams(effect);
    Instance* inst = instanceOf(effect);
    if (!params || !inst) {
        return;
    }
    const std::string pathText = cleanPath(stringAt(params, kFile, time));
    if (pathText.empty()) {
        writeString(params, kClipInfo, "No clip chosen.");
        return;
    }
    std::string problem;
    std::shared_ptr<ImporterInstance> clip = clipFor(*inst, pathText, prefsAt(params, time), problem);
    writeString(params, kClipInfo, clip ? describeClip(*clip).c_str() : problem.c_str());
}

/// The Save Audio button: ask for a name, then write the clip's sound there.
/// A generator can't hand the host any, so the file goes on the timeline
/// beside it.
void saveAudio(OfxImageEffectHandle effect, OfxTime time) {
    const std::string clipText = cleanPath(stringAt(effectParams(effect), kFile, time));
    if (clipText.empty()) {
        postMessage(effect, kOfxMessageError, "Choose an .OSV file first.");
        return;
    }
    const std::optional<std::string> chosen =
        chooseAudioFile(clipText, getPointer(hostProperties(), kPropVegasHostHWnd));
    if (!chosen) {
        return;  // cancelled
    }
    const std::filesystem::path out = pathFromUtf8(*chosen);
    const Result<premiere::AudioExportInfo> saved = premiere::saveClipAudio(pathFromUtf8(clipText), out);
    if (!saved.ok()) {
        const std::string problem = std::format("The audio was not saved: {}.", saved.error().message);
        PluginLog::warn("ofx source: {}", problem);
        postMessage(effect, kOfxMessageError, problem);
        return;
    }
    PluginLog::info("ofx source: saved {:.2f} s of audio as {}", saved.value().seconds,
                    saved.value().wav ? "WAV" : "M4A");
    postMessage(effect, kOfxMessageMessage,
                std::format("Saved {}. Put it on an audio track, starting on the clip's first frame.",
                            chosen->substr(chosen->find_last_of("/\\") + 1)));
}

// ===========================================================================
//  Describe
// ===========================================================================

OfxStatus describe(OfxImageEffectHandle effect) noexcept {
    OfxPropertySetHandle props = effectProps(effect);
    if (!props) {
        return kOfxStatErrBadHandle;
    }
    setString(props, kOfxPropLabel, "OpenOSV Source");
    setString(props, kOfxImageEffectPluginPropGrouping, "OpenOSV");
    setString(props, kOfxPropPluginDescription,
              "A DJI Osmo 360 .OSV clip, stitched by OpenOSV: the full sphere, or a keyframable reframed view "
              "straight from the camera's own sphere.");
    const HostProfile profile = hostProfile();
    setString(props, kOfxImageEffectPropSupportedContexts, kOfxImageEffectContextGenerator, 0);
    // Float only outside VEGAS; 8-bit and float, R G B A and B G R A in
    // VEGAS (declarePixelDepths() in OfxHost.cpp has the reasons).
    declarePixelDepths(props, profile);
    setInt(props, kOfxImageEffectPluginPropSingleInstance, 0);
    // One render at a time per instance: the engine behind an instance is
    // serialised anyway (one lock per clip), and its frame cache is too.
    //
    // VEGAS clones an instance- or fully-safe plug-in once per render
    // thread, and a clone of this one would open its own decoder and engine
    // for the same clip - several copies of the heaviest object in the
    // module, each re-measuring the clip's analyses.  Unsafe keeps VEGAS on
    // the one instance, whose engine already renders one frame at a time.
    setString(props, kOfxImageEffectPluginRenderThreadSafety,
              profile == HostProfile::Vegas ? kOfxImageEffectRenderUnsafe : kOfxImageEffectRenderInstanceSafe);
    setInt(props, kOfxImageEffectPluginPropHostFrameThreading, 0);
    setInt(props, kOfxImageEffectPropSupportsMultiResolution, 1);
    setInt(props, kOfxImageEffectPropSupportsTiles, 0);
    setInt(props, kOfxImageEffectPropTemporalClipAccess, 0);
    setInt(props, kOfxImageEffectPluginPropFieldRenderTwiceAlways, 0);

    // Interactive viewer overlay (active when Output == Reframed view) for
    // DaVinci Resolve and other OpenFX hosts.  VEGAS stays untouched.
    if (profile != HostProfile::Vegas) {
        setPointer(props, kOfxImageEffectPluginPropOverlayInteractV2,
                   reinterpret_cast<void*>(&interact::mainEntryV2));
        setPointer(props, kOfxImageEffectPluginPropOverlayInteractV1,
                   reinterpret_cast<void*>(&interact::mainEntryV1));
    }
#if defined(OSV_OFX_HAVE_CUDA)
    // OpenFX 1.5 CUDA render on Resolve / Generic hosts: stitch/direct-view
    // directly into the host's CUDA VRAM buffer on the host's stream (zero
    // PCIe D2H readback and zero host H2D re-upload).  VEGAS always uses CPU
    // host images and stays unchanged.
    if (profile != HostProfile::Vegas) {
        setString(props, kOfxImageEffectPropCudaRenderSupported, "true");
        setString(props, kOfxImageEffectPropCudaStreamSupported, "true");
    }
#endif
    return kOfxStatOK;
}

OfxStatus describeInContext(OfxImageEffectHandle effect) noexcept {
    const OfxImageEffectSuiteV1* es = suites().effect;
    if (!es || !es->clipDefine) {
        return kOfxStatErrMissingHostFeature;
    }
    OfxPropertySetHandle output = nullptr;
    if (es->clipDefine(effect, kOfxImageEffectOutputClipName, &output) != kOfxStatOK || !output) {
        return kOfxStatErrMissingHostFeature;
    }
    setString(output, kOfxImageEffectPropSupportedComponents, kOfxImageComponentRGBA);
    setInt(output, kOfxImageEffectPropSupportsTiles, 0);

    OfxParamSetHandle params = effectParams(effect);
    if (!params) {
        return kOfxStatErrBadHandle;
    }
    const HostProfile profile = hostProfile();

    // ---- the clip ------------------------------------------------------------
    // The hint names the file picker the host really shows: our Choose
    // button, or - under VEGAS, where ours is hidden - VEGAS's own Browse
    // button on the file field.
    const char* fileHint = profile == HostProfile::Vegas
                               ? "The .OSV (or its .LRF proxy) to stitch. Paste a path, or use Browse."
                               : "The .OSV (or its .LRF proxy) to stitch. Paste a path, or use Choose .OSV File.";
    defineString(params, kFile, {"OSV File", fileHint, nullptr, false}, kOfxParamStringIsFilePath, "");
    OfxPropertySetHandle button = nullptr;
    const OfxParameterSuiteV1* ps = suites().param;
    if (ps && ps->paramDefine &&
        ps->paramDefine(params, kOfxParamTypePushButton, kChooseFile, &button) == kOfxStatOK && button) {
        setString(button, kOfxPropLabel, "Choose .OSV File...");
        setString(button, kOfxParamPropHint, "Opens the Windows file browser.");
        setString(button, kOfxParamPropScriptName, kChooseFile);
        // VEGAS gives the file field a Browse button of its own, so ours
        // would be a second button doing the same thing: defined (projects
        // and scripts may name it) but hidden.
        if (profile == HostProfile::Vegas) {
            setInt(button, kOfxParamPropSecret, 1);
        }
    }
    defineString(params, kClipInfo,
                 {"Clip", "The chosen clip's length and format. Trim the generator to this length.", nullptr, false},
                 kOfxParamStringIsLabel, "No clip chosen.");
    // VEGAS's Import OSV brings the sound in with the clip.
    if (profile != HostProfile::Vegas && ps && ps->paramDefine &&
        ps->paramDefine(params, kOfxParamTypePushButton, kSaveAudio, &button) == kOfxStatOK && button) {
        setString(button, kOfxPropLabel, "Save Audio...");
        setString(button, kOfxParamPropHint,
                  "Saves the clip's sound as a file to put under the generator: the camera's own audio as .m4a, or "
                  "a .wav.");
        setString(button, kOfxParamPropScriptName, kSaveAudio);
    }
    defineChoice(params, kOutput,
                 {"Output",
                  "Reframed view points the camera below into the sphere. 360 equirect outputs the whole sphere "
                  "at the timeline's size, for a 2:1 timeline or a 360 export.",
                  nullptr, false},
                 kOutputItems, kOutputReframed);
    defineInt(params, kStartFrame,
              {"Start Frame", "The clip frame shown on the generator's first frame. Slides the clip under the cut.",
               nullptr, false},
              0, 0, 10000000);

    // ---- the camera, then the stitch (and, in VEGAS, the output levels) ------
    camera::describe(params);
    source_params::describe(params, profile);
    return kOfxStatOK;
}

// ===========================================================================
//  Instance lifetime and changes
// ===========================================================================

OfxStatus createInstance(OfxImageEffectHandle effect) noexcept {
    OfxPropertySetHandle props = effectProps(effect);
    if (!props) {
        return kOfxStatErrBadHandle;
    }
    auto* inst = new (std::nothrow) Instance();
    if (!inst) {
        return kOfxStatErrMemory;
    }
    if (!setPointer(props, kOfxPropInstanceData, inst)) {
        delete inst;
        return kOfxStatFailed;
    }
    camera::applyVisibilityOnCreate(effectParams(effect));
    // The Clip read-out is NOT refreshed here: OpenFX allows parameter writes
    // only from kOfxActionInstanceChanged (and interacts), and a reopened
    // project restores the read-out's saved text with everything else.
    return kOfxStatOK;
}

OfxStatus destroyInstance(OfxImageEffectHandle effect) noexcept {
    OfxPropertySetHandle props = effectProps(effect);
    Instance* inst = instanceOf(effect);
    if (props) {
        setPointer(props, kOfxPropInstanceData, nullptr);
    }
    // Dropping the instance drops its reference to the engine; the engine
    // itself goes when the last cut using it does.
    delete inst;
    return kOfxStatOK;
}

OfxStatus instanceChanged(OfxImageEffectHandle effect, OfxPropertySetHandle inArgs) {
    // Counted first, whatever the change: VEGAS's roll-call of every
    // parameter is not an edit (OfxHost.h, "Change brackets").
    const bool rollCall = isHostRollCall(effect);
    // Only parameters: VEGAS also reports its clip "Output" changing, which
    // is nothing this generator supervises.
    if (getString(inArgs, kOfxPropType) != kOfxTypeParameter) {
        return kOfxStatReplyDefault;
    }
    const std::string reason = getString(inArgs, kOfxPropChangeReason);
    const std::string name = getString(inArgs, kOfxPropName);
    const OfxTime time = getDouble(inArgs, kOfxPropTime);
    OfxParamSetHandle params = effectParams(effect);

    // The file changed - typed, pasted, restored or chosen - so the read-out
    // follows whatever the reason.
    if (name == kFile) {
        refreshClipInfo(effect, time);
        return kOfxStatOK;
    }
    // The file's read-out above follows even a roll-call (it only reads);
    // nothing below may act on one.
    if (rollCall || reason != kOfxChangeUserEdited) {
        return kOfxStatReplyDefault;
    }
    if (name == kChooseFile) {
        const std::string current = stringAt(params, kFile, time);
        // VEGAS names its main window; the dialog then belongs to it.  Other
        // hosts leave the property unset and the active window owns it.
        void* owner = getPointer(hostProperties(), kPropVegasHostHWnd);
        if (const std::optional<std::string> chosen = chooseOsvFile(current, owner)) {
            EditGroup group(params, "Choose .OSV File");
            writeString(params, kFile, chosen->c_str());
            // Some hosts do not report our own write back as a change, so
            // the read-out is refreshed here as well.
            refreshClipInfo(effect, time);
        }
        return kOfxStatOK;
    }
    if (name == kSaveAudio) {
        saveAudio(effect, time);
        return kOfxStatOK;
    }
    if (camera::instanceChanged(params, name.c_str(), time, camera::projectSize(effect),
                                camera::projectPixelAspect(effect))) {
        return kOfxStatOK;
    }
    return kOfxStatReplyDefault;
}

// ===========================================================================
//  Render
// ===========================================================================

/// A double pair property of `set` as "[a, b]", or "absent".
[[nodiscard]] std::string rangeText(OfxPropertySetHandle set, const char* name) {
    double values[2] = {0.0, 0.0};
    if (!getDoubles(set, name, values, 2)) {
        return "absent";
    }
    return std::format("[{}, {}]", values[0], values[1]);
}

/// A double property of `set` as text, or "absent".
[[nodiscard]] std::string doubleText(OfxPropertySetHandle set, const char* name) {
    double value = 0.0;
    if (!getDoubles(set, name, &value, 1)) {
        return "absent";
    }
    return std::format("{}", value);
}

/// A string property of `set`, quoted, or "absent".
[[nodiscard]] std::string stringText(OfxPropertySetHandle set, const char* name) {
    if (dimension(set, name) < 1) {
        return "absent";
    }
    return "'" + getString(set, name) + "'";
}

/// [WP-PAR] A clip's region of definition at `time` in canonical
/// coordinates as "[x1, y1, x2, y2]", or "unknown" when the host cannot say.
/// Only for the log lines: what the camera frame is derived from, next to
/// the image bounds the host hands out (cameraFrame(), OfxRender.h).
[[nodiscard]] std::string rodText(OfxImageClipHandle clip, OfxTime time) {
    const OfxImageEffectSuiteV1* es = suites().effect;
    if (!es || !clip || !es->clipGetRegionOfDefinition || !std::isfinite(time)) {
        return "unknown";
    }
    OfxRectD rod{0, 0, 0, 0};
    if (es->clipGetRegionOfDefinition(clip, time, &rod) != kOfxStatOK) {
        return "unknown";
    }
    return std::format("[{}, {}, {}, {}]", rod.x1, rod.y1, rod.x2, rod.y2);
}

/// [WP-PAR] An integer rectangle as "[x1, y1, x2, y2]", for the log lines.
[[nodiscard]] std::string rectText(const OfxRectI& r) {
    return std::format("[{}, {}, {}, {}]", r.x1, r.y1, r.x2, r.y2);
}

/// [WP-PAR] True for a render of ONE field of an interlaced frame (upper or
/// lower), as kOfxImageEffectPropFieldToRender names it.  "none" (a
/// progressive project) and "both" (a whole interlaced frame) are not.
[[nodiscard]] bool isSingleField(const std::string& field) noexcept {
    return field == kOfxImageFieldUpper || field == kOfxImageFieldLower;
}

OfxStatus render(OfxImageEffectHandle effect, OfxPropertySetHandle inArgs) {
    Instance* inst = instanceOf(effect);
    OfxParamSetHandle params = effectParams(effect);
    if (!inst || !params) {
        return kOfxStatErrBadHandle;
    }
    const OfxTime time = getDouble(inArgs, kOfxPropTime);
    int w[4] = {0, 0, 0, 0};
    if (!getInts(inArgs, kOfxImageEffectPropRenderWindow, w, 4)) {
        return kOfxStatFailed;
    }
    const OfxRectI window{w[0], w[1], w[2], w[3]};
    double sx = 1.0;
    double sy = 1.0;
    renderScale(inArgs, sx, sy);
    const bool cudaEnabled = getInt(inArgs, kOfxImageEffectPropCudaEnabled, 0, 0) != 0;
    void* cudaStream = getPointer(inArgs, kOfxImageEffectPropCudaStream);

    // ---- the output image -------------------------------------------------------
    const HostProfile profile = hostProfile();
    OfxImageClipHandle outputClip = clipHandle(effect, kOfxImageEffectOutputClipName);
    ClipImage output(outputClip, time);
    if (!output.valid()) {
        return kOfxStatFailed;
    }
    // Lenient: a generator's output may arrive unlabelled (Resolve), and the
    // host's own pitch then proves the format.
    const std::optional<HostImageView> outputView = output.view(profile, true);
    if (!outputView) {
        // The pitch and bounds too: they tell a mislabelled image apart from
        // a genuinely different format.
        PluginLog::oncef("ofx/source/format", PluginLog::Level::Error,
                         "ofx source: output image is '{}' '{}'{} ({}x{}, {} bytes per row{}) - only {} is supported",
                         output.depth, output.components, output.order.empty() ? "" : " '" + output.order + "'",
                         output.width(), output.height(), output.rowBytes,
                         output.rowBytesFromHost ? "" : ", pitch not reported", acceptedFormats(profile));
        return kOfxStatErrImageFormat;
    }
    // The levels every pixel of this render is packed in: always full range
    // outside VEGAS; the Output Levels control in VEGAS.
    const OutputLevels levels = source_params::outputLevelsAt(params, time, profile);
    OfxPropertySetHandle effectPropSet = effectProps(effect);
    // [WP-PAR] The project's pixel aspect: it turns the canonical RoD into
    // pixels here, and the camera below is built for it, so a non-square
    // project (HDV, DV) is framed as the host displays it, not stretched.
    const double par = camera::projectPixelAspect(effect);
    const OfxRectI frame = cameraFrame(outputClip, time, sx, sy, par, output.bounds);
    const int frameW = frame.x2 - frame.x1;
    const int frameH = frame.y2 - frame.y1;

    // Where the GPU path (OfxGpuView.h) writes when it takes the frame: the
    // host's output image as it really is - its depth and channel order -
    // the render window, the camera frame and the levels the output is
    // packed in.
    gpu::HostTarget gpuTarget;
    gpuTarget.image = *outputView;
    gpuTarget.window = window;
    gpuTarget.frame = frame;
    gpuTarget.levels = levels;

    // ---- the clip ---------------------------------------------------------------
    const std::string pathText = cleanPath(stringAt(params, kFile, time));
    const PrefsBlob prefs = prefsAt(params, time);
    std::string problem;
    std::shared_ptr<ImporterInstance> clip = clipFor(*inst, pathText, prefs, problem);
    if (!clip) {
        if (cudaEnabled) {
            return kOfxStatGPURenderFailed;
        }
        clearCpu(*outputView, window, levels);
        if (!pathText.empty()) {
            reportOnce(effect, *inst, problem);
        }
        return kOfxStatOK;
    }

    // ---- which frame ------------------------------------------------------------
    OfxPropertySetHandle outputProps = nullptr;
    const OfxImageEffectSuiteV1* es = suites().effect;
    if (es && es->clipGetPropertySet) {
        (void)es->clipGetPropertySet(outputClip, &outputProps);
    }
    double range[2] = {0.0, 0.0};
    const bool haveRange = getDoubles(outputProps, kOfxImageEffectPropFrameRange, range, 2);
    double hostFps = getDouble(outputProps, kOfxImageEffectPropFrameRate, 0, 0.0);
    if (!(hostFps > 0.0)) {
        hostFps = getDouble(effectPropSet, kOfxImageEffectPropFrameRate, 0, 0.0);
    }
    const long long startFrame = intAt(params, kStartFrame, time, 0);
    const long long index = frameForTime(time, haveRange ? range[0] : 0.0, hostFps, clip->fps(), startFrame);

    // ---- how carefully ----------------------------------------------------------
    // Playback may not wait for a per-bucket analysis; a paused frame and a
    // Deliver render must (the importer's RenderPurpose).  Draft quality skips
    // the seam search and the parallax correction, as it does in Premiere.
    // Resolve says so with the OpenFX 1.4 flags; VEGAS names its quality
    // instead, and Draft / Preview - what its Preview window plays at - are
    // playback (renderModeFor(), OfxHost.h).
    const RenderMode renderMode = renderModeFor(inArgs, profile);

    // Every frame's mapping, at debug level: the first-render line below
    // only shows one, and a host's timebase shows in the sequence.
    PluginLog::logf(PluginLog::Level::Debug,
                    "ofx source: time {} (range {} [{}, {}], host fps {}) -> clip frame {} ({} quality{}{})", time,
                    haveRange ? "known" : "unknown", range[0], range[1], hostFps, index,
                    hostQualityName(renderMode.quality), renderMode.interactive ? ", interactive" : "",
                    renderMode.draft ? ", draft" : "");
    // [WP-PAR] The field the host asks for: "none" in a progressive project,
    // "upper" / "lower" for one field of an interlaced one.  Read for the log
    // lines below only - every field is rendered as the whole frame, as
    // before, until a host is seen handing out a half-height field image.
    const std::string fieldToRender = getString(inArgs, kOfxImageEffectPropFieldToRender);
    // [WP-PAR] The geometry lines below need the output clip's RoD, which is
    // a call into the host's image effect suite.  They are CLAIMED under the
    // instance lock (each prints once per instance) but written after it is
    // released: no host suite is ever called while the plug-in holds its own
    // lock, so a host that re-enters the plug-in from inside the call (VEGAS
    // has a deadlock history) cannot meet a lock this thread already holds.
    bool logGeometry = false;
    bool logField = false;
    {
        std::lock_guard<std::mutex> lock(inst->mutex);
        if (!inst->loggedTiming) {
            // What the host really passes a generator is not documented; the
            // first render of every instance records it, so a wrong mapping
            // can be diagnosed from the log alone.
            inst->loggedTiming = true;
            // Besides the timing: the output's format and levels, and what
            // the host says about the generator's extent - the unmapped
            // range, the effect's duration and, in VEGAS, where the instance
            // lives.  VEGAS documents its generator timing no better than
            // Resolve does.
            PluginLog::info("ofx source: first render of '{}': host '{}', time {}, output range {} [{}, {}], "
                            "unmapped range {}, effect duration {}, host fps {}, clip fps {:.3f}, start frame {} -> "
                            "clip frame {} of {}; frame {}x{}, render scale {}x{}; output {} {} at {} levels; "
                            "VEGAS context {}; {} quality ({}, {})",
                            clip->path().filename().string(), hostName(), time, haveRange ? "known" : "unknown",
                            range[0], range[1], rangeText(outputProps, kOfxImageEffectPropUnmappedFrameRange),
                            doubleText(effectPropSet, kOfxImageEffectInstancePropEffectDuration), hostFps,
                            clip->fps(), startFrame, index, clip->ownTimelineFrameCount(), frameW, frameH, sx, sy,
                            hostDepthName(outputView->depth), hostOrderName(outputView->order),
                            outputLevelsName(levels), stringText(effectPropSet, kPropVegasContext),
                            hostQualityName(renderMode.quality), renderMode.interactive ? "interactive" : "exact",
                            renderMode.draft ? "draft" : "full stitch");
            // [WP-PAR] The geometry line goes with the first render too;
            // written below, once the lock is released.
            logGeometry = true;
        }
        if (isSingleField(fieldToRender) && !inst->loggedField) {
            // [WP-PAR] The first single-field render: claimed here, written
            // below with the RoD it is compared against.
            inst->loggedField = true;
            logField = true;
        }
    }
    if (logGeometry || logField) {
        // One host call for both lines, outside the instance lock.
        const std::string rod = rodText(outputClip, time);
        if (logGeometry) {
            // [WP-PAR] The geometry the camera frame is derived from: the
            // output image's bounds (pixels) against the output clip's RoD
            // (canonical), the project's pixel aspect and its fielding.  A
            // non-square or interlaced project is told apart here at once.
            PluginLog::info("ofx source: first render of '{}': output bounds {} vs RoD {} -> camera frame {}; "
                            "pixel aspect {}; field to render '{}', output field order {}",
                            clip->path().filename().string(), rectText(output.bounds), rod, rectText(frame), par,
                            fieldToRender.empty() ? std::string("absent") : fieldToRender,
                            stringText(outputProps, kOfxImageClipPropFieldOrder));
        }
        if (logField) {
            // [WP-PAR] The first single-field render (an interlaced project,
            // e.g. a VEGAS 1080-60i template): its image bounds against the
            // RoD say whether the host hands a full-height frame (rendered
            // whole, as now) or a half-height field (which would squash the
            // picture vertically).  Nothing is changed until that is seen.
            PluginLog::info("ofx source: first field render of '{}': field '{}' at time {}, output bounds {} ({}x{}) "
                            "vs RoD {} -> camera frame {} ({}x{}); the whole frame is rendered into the bounds",
                            clip->path().filename().string(), fieldToRender, time, rectText(output.bounds),
                            output.width(), output.height(), rod, rectText(frame), frameW, frameH);
        }
    }
    // `index` counts the clip's own TIMELINE (clip->fps() is its nominal
    // rate): a recording that dropped frames has more timeline frames than
    // samples, each gap holding the previous picture, so its picture stays
    // with its sound.  On a constant-rate clip the two are the same.
    if (index < 0 || index >= static_cast<long long>(clip->ownTimelineFrameCount())) {
        if (cudaEnabled) {
            return kOfxStatGPURenderFailed;
        }
        clearCpu(*outputView, window, levels);  // before or past the clip: nothing to show
        return kOfxStatOK;
    }

    const RenderPurpose purpose = renderMode.interactive ? RenderPurpose::Interactive : RenderPurpose::Exact;
    const bool draft = renderMode.draft;
    const int mode = intAt(params, kOutput, time, kOutputReframed);
    std::shared_ptr<ThreadPool> pool = HostContext::instance().threadPoolShared();

    // ---- which engine: the .OSV, or its .LRF proxy for a playback frame -------
    // A VEGAS playback frame (Draft / Preview) is stitched from the .LRF the
    // camera recorded beside the .OSV when Playback Proxy is on: 2048 x 1024
    // of H.264 instead of two 10-bit HEVC fisheyes of up to 3840 x 3840, a
    // decode any machine keeps up with.  The proxy engine presents
    // the .LRF on the .OSV's timeline (ImporterInstance::sourceFrameFor), so
    // the frame shown is the one recorded at the same moment and every cut
    // stays where it is.  Good and Best - every file render - stitch the
    // .OSV.  `engine` / `engineIndex` are what renders from here on.
    ImporterInstance* engine = clip.get();
    const std::uint32_t timelineIndex = static_cast<std::uint32_t>(index);
    std::uint32_t engineIndex = clip->ownSourceFrameFor(timelineIndex);  // the .OSV sample shown there
    std::shared_ptr<ImporterInstance> proxy;  // keeps the proxy alive for this render
    if (renderMode.playback && source_params::playbackProxyAt(params, time, profile)) {
        proxy = proxyFor(*inst, clip->path(), prefs);
        // The proxy's timeline IS the .OSV's; a mismatch means the two files
        // disagree about the clip, and the .OSV is the one the user chose.
        if (proxy && proxy->timelineFrameCount() == clip->ownTimelineFrameCount()) {
            engine = proxy.get();
            engineIndex = proxy->sourceFrameFor(timelineIndex);
            std::lock_guard<std::mutex> lock(inst->mutex);
            if (!inst->loggedProxy) {
                inst->loggedProxy = true;
                PluginLog::info("ofx source: '{}' plays from its proxy '{}' at {} quality (clip frame {} -> proxy "
                                "frame {}); Good and Best stitch the .OSV",
                                clip->path().filename().string(), proxy->path().filename().string(),
                                hostQualityName(renderMode.quality), index, engineIndex);
            }
        } else if (proxy) {
            PluginLog::oncef("ofx/source/proxy-timeline", PluginLog::Level::Warn,
                             "ofx source: the proxy of '{}' presents {} frames, the .OSV has {}; playback stitches "
                             "the .OSV",
                             clip->path().filename().string(), proxy->timelineFrameCount(),
                             clip->ownTimelineFrameCount());
        }
    }

    // One debug line per frame with its wall time, whichever return the
    // render takes - with the engine's "frame-cost" line and the GPU path's
    // readback line, a user's log says where every millisecond went.
    struct FrameTimer {
        long long frame;
        HostQuality quality;
        bool draft;
        bool fromProxy;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~FrameTimer() {
            PluginLog::logf(PluginLog::Level::Debug, "ofx source: frame {} rendered in {:.2f} ms ({} quality, {}{})",
                            frame,
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
                            hostQualityName(quality), draft ? "draft" : "full stitch",
                            fromProxy ? ", from the .LRF proxy" : "");
        }
    } frameTimer{index, renderMode.quality, renderMode.draft, engine != clip.get()};

    // Detect sequential forward playback / Deliver export so non-NVDEC paths
    // (AMD HIP / OpenCL / CPU) overlap next-frame decode with rendering.
    bool sequentialForward = false;
    {
        std::lock_guard<std::mutex> lock(inst->mutex);
        sequentialForward = (inst->lastEngineSample >= 0 &&
                             static_cast<std::int64_t>(engineIndex) == inst->lastEngineSample + 1);
        inst->lastEngineSample = static_cast<std::int64_t>(engineIndex);
    }

    // Leave the host's CUDA context current on this thread whatever the
    // engine's own GPU renderer does to it.
    cuda::CurrentContextGuard cudaGuard;
    std::lock_guard<std::mutex> clipLock(engine->lock());
    engine->markUsed();

    // ---- OpenFX 1.5 zero-copy CUDA output (NVIDIA DaVinci Resolve) ----------
    if (cudaEnabled) {
        const OutputGeometry sphere = engine->geometryForLocked(prefs);
        const OfxRectI area = intersect(window, output.bounds);
        OsvOfxTarget cudaTarget{};
        cudaTarget.boundsX1 = output.bounds.x1;
        cudaTarget.boundsY1 = output.bounds.y1;
        cudaTarget.windowX1 = area.x1;
        cudaTarget.windowY1 = area.y1;
        cudaTarget.windowW = area.x2 - area.x1;
        cudaTarget.windowH = area.y2 - area.y1;
        cudaTarget.frameX1 = frame.x1;
        cudaTarget.frameY2 = frame.y2;
        cudaTarget.rowBytes = output.rowBytes;
        std::string gpuError;
        if (gpu::renderSourceToHostCuda(*engine, engineIndex, mode != kOutputEquirect, sphere, draft, purpose,
                                        camera::read(params, time), camera::projectSize(effect), par, frameW, frameH,
                                        output.data, cudaTarget, cudaStream, gpuError)) {
            return kOfxStatOK;
        }
        if (!gpuError.empty()) {
            PluginLog::oncef("ofx/source/cuda-direct", PluginLog::Level::Warn,
                             "ofx source: zero-copy CUDA output failed (host will retry on CPU): {}", gpuError);
        }
        return kOfxStatGPURenderFailed;
    }

    if (mode == kOutputEquirect) {
        // ---- the whole sphere, straight at the frame's size -----------------
        // [WP-V-GPU] begin - stitched and packed on the GPU; only the finished
        // pixels cross the bus.  "Not mine" (no GPU path) falls through to
        // the CPU copy below, as does a GPU failure, logged once.
        {
            std::string gpuError;
            if (gpu::renderSourceEquirectGpu(*engine, engineIndex, draft, purpose, gpuTarget, gpuError)) {
                gpu::notePath(effect, gpu::Hook::SourceEquirect, true, gpuError);
                return kOfxStatOK;
            }
            // Once per instance: which path took its first frame, and why.
            gpu::notePath(effect, gpu::Hook::SourceEquirect, false, gpuError);
            if (!gpuError.empty()) {
                PluginLog::oncef("ofx/source/gpu-equirect", PluginLog::Level::Warn,
                                 "ofx source: GPU sphere path failed, using the CPU copy: {}", gpuError);
            }
        }
        // [WP-V-GPU] end
        const OutputGeometry geometry{frameW, frameH};
        auto rendered = engine->renderFrame(engineIndex, geometry, draft, purpose);
        if (!rendered.ok() || !rendered.value()) {
            reportOnce(effect, *inst, "OpenOSV Source could not stitch frame " + std::to_string(index) + ": " +
                                          (rendered.ok() ? std::string("no image") : rendered.error().message));
            clearCpu(*outputView, window, levels);
            return kOfxStatFailed;
        }
        if (sequentialForward && engineIndex + 1u < engine->frameCount()) {
            engine->hintSequentialPrefetchLocked(engineIndex + 1u);
        }
        // The stitch is already at the frame's size: one copy into the
        // host's format and levels.
        if (!copyStitchedFrame(*rendered.value(), *outputView, window, frame, levels, pool.get())) {
            PluginLog::oncef("ofx/source/copy", PluginLog::Level::Error,
                             "ofx source: the stitched {}x{} frame does not fit a {}x{} frame", rendered.value()->w,
                             rendered.value()->h, frameW, frameH);
            clearCpu(*outputView, window, levels);
            return kOfxStatFailed;
        }
        return kOfxStatOK;
    }

    // ---- a camera into the native sphere ------------------------------------
    // The GPU path traces the camera straight from the fisheyes and only
    // plans the stitch for this sphere; the CPU path below stitches it.
    const OutputGeometry sphere = engine->geometryForLocked(prefs);
    if (!sphere.valid()) {
        clearCpu(*outputView, window, levels);
        return kOfxStatFailed;
    }
    // [WP-V-GPU] begin - the view is rendered on the GPU (straight from the
    // fisheyes, or framed out of the sphere in VRAM) and only the view is
    // read back.  "Not mine" (no GPU path) falls through to the CPU framing
    // below, as does a GPU failure, logged once.
    {
        std::string gpuError;
        if (gpu::renderSourceViewGpu(*engine, engineIndex, sphere, draft, purpose, camera::read(params, time),
                                     camera::projectSize(effect), par, gpuTarget, gpuError)) {
            gpu::notePath(effect, gpu::Hook::SourceView, true, gpuError);
            return kOfxStatOK;
        }
        // Once per instance: which path took its first frame, and why.
        gpu::notePath(effect, gpu::Hook::SourceView, false, gpuError);
        if (!gpuError.empty()) {
            PluginLog::oncef("ofx/source/gpu-view", PluginLog::Level::Warn,
                             "ofx source: GPU view path failed, framing on the CPU: {}", gpuError);
        }
    }
    // [WP-V-GPU] end
    // ---- Direct-view path for non-CUDA GPUs (AMD HIP / OpenCL / CPU) --------
    // Instead of stitching an entire 8K sphere (472 MB float RGBA) and
    // reframing on the CPU, retarget the stitch job directly to the virtual
    // camera at timeline resolution (e.g. 2 MP for 1080p, 8.3 MP for 4K) so
    // HipRenderer / OpenClRenderer shades and reads back ONLY the visible view.
    const reframe::Settings settings = camera::read(params, time);
    const reframe::SizePx projSize = camera::projectSize(effect);
    const bool directWanted = []() noexcept {
        char value[16] = {};
#if defined(_WIN32)
        std::size_t len = 0;
        if (getenv_s(&len, value, sizeof(value), "OPENOSV_OFX_DIRECT") != 0 || len == 0) {
            return true;
        }
#else
        const char* env = std::getenv("OPENOSV_OFX_DIRECT");
        if (!env || !*env) {
            return true;
        }
        std::strncpy(value, env, sizeof(value) - 1);
#endif
        const char c = value[0];
        const char d = value[1];
        return !(c == '0' || c == 'f' || c == 'F' || c == 'n' || c == 'N' ||
                 ((c == 'o' || c == 'O') && (d == 'f' || d == 'F')));
    }();
    if (gpu::ownGpuWanted() && directWanted && frameW > 0 && frameH > 0) {
        bool directRefused = false;
        std::string refusal;
        const ImporterInstance::JobRetarget directRetarget = [&](render::RenderJob& stitchJob) -> Status {
            reframe::StitchState stitch;
            stitch.equirect = stitchJob.params;
            stitch.seamTable = stitchJob.seamShiftDeg.empty() ? nullptr : stitchJob.seamShiftDeg.data();
            stitch.warpGrid = stitchJob.warpGrid.empty() ? nullptr : stitchJob.warpGrid.data();
            stitch.blendSeam = stitchJob.blendSeam.empty() ? nullptr : stitchJob.blendSeam.data();
            stitch.photoField = stitchJob.photoField.empty() ? nullptr : stitchJob.photoField.data();
            static const float kRendererBuildsSeamLow = 0.0f;
            stitch.seamLow = stitchJob.params.seamSmoothEnabled ? &kRendererBuildsSeamLow : nullptr;

            const reframe::DirectSetup setup =
                reframe::buildDirectParams(settings, stitch, frameW, frameH, projSize, par);
            if (!setup.valid) {
                directRefused = true;
                refusal = reframe::directRejectName(setup.reject);
                return failStatus(ErrorCode::InvalidArgument, "direct view refused: " + refusal);
            }
            stitchJob.params = setup.params;
            return okStatus();
        };
        auto directRendered = engine->renderFrame(engineIndex, sphere, draft, purpose, -1, directRetarget);
        if (directRendered.ok() && directRendered.value()) {
            if (sequentialForward && engineIndex + 1u < engine->frameCount()) {
                engine->hintSequentialPrefetchLocked(engineIndex + 1u);
            }
            PluginLog::oncef("ofx/source/direct-noncuda", PluginLog::Level::Info,
                             "ofx source: rendering reframed view directly from fisheyes on '{}' ({}x{} instead of "
                             "{}x{} sphere)",
                             engine->rendererNameLocked(), frameW, frameH, sphere.width, sphere.height);
            if (copyStitchedFrame(*directRendered.value(), *outputView, window, frame, levels, pool.get())) {
                return kOfxStatOK;
            }
        } else if (directRefused) {
            PluginLog::oncef("ofx/source/direct-noncuda-refused", PluginLog::Level::Warn,
                             "ofx source: direct view refused frame {} ({}); falling back to sphere + CPU reframe",
                             index, refusal);
        }
    }

    auto rendered = engine->renderFrame(engineIndex, sphere, draft, purpose);
    if (!rendered.ok() || !rendered.value()) {
        reportOnce(effect, *inst, "OpenOSV Source could not stitch frame " + std::to_string(index) + ": " +
                                      (rendered.ok() ? std::string("no image") : rendered.error().message));
        clearCpu(*outputView, window, levels);
        return kOfxStatFailed;
    }
    if (sequentialForward && engineIndex + 1u < engine->frameCount()) {
        engine->hintSequentialPrefetchLocked(engineIndex + 1u);
    }
    const render::ImageRGBAf& image = *rendered.value();

    // The sphere as a reframe source: top-down rows, positive pitch, R G B A.
    reframe::ConstFrameView view;
    view.base = image.data.data();
    view.rowBytes = static_cast<std::int32_t>(image.w * 16u);
    view.width = static_cast<int>(image.w);
    view.height = static_cast<int>(image.h);
    view.layout = reframe::PixelLayout::Bgra32f;
    view.topDown = true;
    // [WP-PAR] Framed for the project's pixel aspect (1.0: square pixels).
    reframe::KernelSetup setup = reframe::buildParams(settings, view, frameW, frameH, projSize, par);
    if (!setup.valid) {
        PluginLog::oncef("ofx/source/setup", PluginLog::Level::Warn, "ofx source: no camera for a {}x{} frame ({})",
                         frameW, frameH, reframe::setupRejectName(setup.reject));
        clearCpu(*outputView, window, levels);
        return kOfxStatFailed;
    }
    setup.source.isBgra = 0;  // the engine's image is R, G, B, A
    // Framed straight into the host's format, packed in the output levels.
    if (!renderReframeCpu(setup, *outputView, window, frame, levels, pool.get())) {
        return kOfxStatFailed;
    }
    return kOfxStatOK;
}

/// True when two action names are the same string.
[[nodiscard]] bool isAction(const char* action, const char* name) noexcept {
    return action && name && std::strcmp(action, name) == 0;
}

}  // namespace

// ===========================================================================
//  The entry point
// ===========================================================================

OfxStatus mainEntry(const char* action, const void* handle, OfxPropertySetHandle inArgs,
                    OfxPropertySetHandle outArgs) noexcept {
    (void)outArgs;
    try {
        OfxImageEffectHandle effect = static_cast<OfxImageEffectHandle>(const_cast<void*>(handle));
        if (isAction(action, kOfxImageEffectActionRender)) {
            return render(effect, inArgs);
        }
        if (isAction(action, kOfxActionInstanceChanged)) {
            return instanceChanged(effect, inArgs);
        }
        if (isAction(action, kOfxActionCreateInstance)) {
            return createInstance(effect);
        }
        if (isAction(action, kOfxActionDestroyInstance)) {
            changeBracketEnd(effect);
            return destroyInstance(effect);
        }
        // The brackets around a host's batch of changes (OfxHost.h): counted
        // for VEGAS's sake, answered with the default as before.
        if (isAction(action, kOfxActionBeginInstanceChanged)) {
            changeBracketBegin(effect);
            return kOfxStatReplyDefault;
        }
        if (isAction(action, kOfxActionEndInstanceChanged)) {
            changeBracketEnd(effect);
            return kOfxStatReplyDefault;
        }
        if (isAction(action, kOfxActionDescribe)) {
            return describe(effect);
        }
        if (isAction(action, kOfxImageEffectActionDescribeInContext)) {
            return describeInContext(effect);
        }
        if (isAction(action, kOfxImageEffectActionGetClipPreferences)) {
            // A generator has no input for the host to copy a format from,
            // so the output's components and depth are stated here.  Left
            // unstated, DaVinci Resolve hands the generator an image
            // labelled OfxImageComponentNone.  The property names are the
            // specification's "<property>_<clip name>" form.
            setString(outArgs, "OfxImageClipPropComponents_" kOfxImageEffectOutputClipName, kOfxImageComponentRGBA);
            // The depth, though, is VEGAS's to choose: it follows the
            // project (8-bit or 32-bit float), the generator writes either,
            // and a forced float would make an 8-bit project convert every
            // frame.  Only other hosts are told float.
            if (hostProfile() != HostProfile::Vegas) {
                setString(outArgs, "OfxImageClipPropDepth_" kOfxImageEffectOutputClipName, kOfxBitDepthFloat);
            }
            // Every frame differs (it is a movie), and the picture carries
            // straight coverage alpha - the importer's own declaration.
            setInt(outArgs, kOfxImageEffectFrameVarying, 1);
            setString(outArgs, kOfxImageEffectPropPreMultiplication, kOfxImageUnPreMultiplied);
            return kOfxStatOK;
        }
        return kOfxStatReplyDefault;
    } catch (const std::bad_alloc&) {
        PluginLog::error("ofx source: out of memory in action '{}'", action ? action : "?");
        return kOfxStatErrMemory;
    } catch (const std::exception& e) {
        PluginLog::error("ofx source: exception in action '{}': {}", action ? action : "?", e.what());
        return kOfxStatFailed;
    } catch (...) {
        PluginLog::error("ofx source: exception in action '{}'", action ? action : "?");
        return kOfxStatFailed;
    }
}

void shutdown() noexcept {
    std::lock_guard<std::mutex> lock(g_cacheMutex);
    g_cache.clear();
}

}  // namespace osv::ofx::source
