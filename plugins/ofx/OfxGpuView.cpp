// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// OfxGpuView.cpp - the effects' own GPU path (OfxGpuView.h).
//
// This translation unit decides WHETHER the own-GPU path takes a frame - the
// host profile and OPENOSV_OFX_GPU, the NVIDIA driver, the clip's renderer -
// and gets the pixels onto the GPU: the clip engine's stitched sphere, left
// in VRAM by ImporterInstance::renderFrameToDevice(), or the filter's CPU
// source.  Framing, levels, the pack into the host's format and the readback
// of the finished rectangle are OfxGpuPipeline's.
//
// ===========================================================================
//  The generator's frame, end to end
// ===========================================================================
//
// Reframed view - DIRECT, the default:
//
//   NVDEC -> VRAM (both lenses; host decode + upload when NVDEC cannot)
//     -> CudaRenderer, reframe mode: the camera's view traced straight from
//        the fisheyes, float RGBA at the camera frame's size [renderer lock]
//     -> pack kernel: levels + pack -> the view in VRAM    [renderer lock]
//     -> pinned bands -> the host's CPU image              [no lock]
//
// Reframed view through the sphere (OPENOSV_OFX_DIRECT=0, or a stitch block
// buildDirectParams() refuses), and the 360 equirect output:
//
//   NVDEC -> VRAM
//     -> CudaRenderer stitch -> the sphere, float RGBA in VRAM   [renderer lock]
//     -> view kernel: camera + levels + pack -> the view in VRAM [renderer lock]
//     -> pinned bands -> the host's CPU image                   [no lock]
//
// Only the finished view crosses the bus: at 1920 x 1080 8-bit that is 8 MB
// a frame instead of the 288 MB 6K sphere the CPU framing reads back.  And
// the direct view stitches only the pixels it shows: 2 MP for 1080p, where
// the native 8K sphere is 29.5 MP (472 MB of VRAM) - the stitch, its
// buffer and the second resampling all go (docs/DIRECT_GPU.md, WP-C).
//
// ===========================================================================
//  Why the direct view frames exactly like the sphere path
// ===========================================================================
// It is Premiere's direct path, reused: reframe::buildDirectParams() takes
// the camera from buildView() - the very function the sphere path frames
// with - and every stitch field from the engine's own equirect block for the
// frame (analyses, stabilisation, colour), composing Rout = R_stab * Rout_view
// (plugins/reframe/DirectRender.h has the derivation; test_direct.cpp
// measured the framing within 0.0016 px).  What differs is that the fisheyes
// are resampled once instead of twice, so the direct view is the sharper.

#include "OfxGpuView.h"

#include "OfxCuda.h"

#include "DirectRender.h"
#include "HostContext.h"
#include "PluginLog.h"

#include "osv/render/RenderJob.h"

#if defined(OSV_HAVE_CUDA)
#include "osv/render/CudaRenderer.h"
#endif

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <utility>

namespace osv::ofx::gpu {

using osv::premiere::HostContext;
using osv::premiere::ImporterInstance;
using osv::premiere::PluginLog;

namespace {

// ===========================================================================
//  Policy
// ===========================================================================

/// What OPENOSV_OFX_GPU says.
enum class Switch : std::uint8_t {
    Auto,  ///< Unset or unrecognised: the host profile decides.
    Off,   ///< Every own-GPU path off.
    On,    ///< Every own-GPU path on, whatever the host.
};

/// An on / off switch variable (OPENOSV_OFX_GPU, OPENOSV_OFX_DIRECT), read
/// on every call (a test flips it between renders).
[[nodiscard]] Switch readSwitch(const char* name) noexcept {
    char value[16] = {};
    if (!name) {
        return Switch::Auto;
    }
#if defined(_WIN32)
    // getenv_s: the module is /MD and shares the CRT's environment with the
    // host process (and with a test's _putenv_s).
    std::size_t length = 0;
    if (getenv_s(&length, value, sizeof(value), name) != 0 || length == 0) {
        return Switch::Auto;
    }
#else
    const char* env = std::getenv(name);
    if (!env || env[0] == '\0') {
        return Switch::Auto;
    }
    std::strncpy(value, env, sizeof(value) - 1);
#endif
    // Case-insensitive first letters: 1 / 0, on / off, true / false, yes / no.
    const char c = value[0];
    const char d = value[1];
    const bool on = c == '1' || c == 't' || c == 'T' || c == 'y' || c == 'Y' ||
                    ((c == 'o' || c == 'O') && (d == 'n' || d == 'N'));
    const bool off = c == '0' || c == 'f' || c == 'F' || c == 'n' || c == 'N' ||
                     ((c == 'o' || c == 'O') && (d == 'f' || d == 'F'));
    return on ? Switch::On : (off ? Switch::Off : Switch::Auto);
}

/// True unless OPENOSV_OFX_DIRECT switches the direct view off ("0", "off",
/// "false", "no"): then the reframed view is framed out of the stitched
/// sphere, as before the direct view existed.  For the parity tests, which
/// hold the GPU sphere path to the CPU framing pixel for pixel, and for a
/// user comparing the two.
[[nodiscard]] bool directViewWanted() noexcept {
    return readSwitch("OPENOSV_OFX_DIRECT") != Switch::Off;
}

/// Everything below the policy that must hold before a frame is tried: a
/// build with the kernels and a working NVIDIA driver.
[[nodiscard]] bool gpuReady(std::string& why) noexcept {
    if (!pipelineBuilt()) {
        why = "this build has no CUDA kernels";
        return false;
    }
    return cuda::driverInitialised(&why);
}

/// Why the most recent hook on this thread answered "not mine" (notePath()
/// reads it; one per thread, so concurrent renders never mix reasons).
thread_local std::string t_declined;

/// Answer "not mine": nothing written, empty error, the reason kept for the
/// log.
[[nodiscard]] bool decline(std::string why, std::string& error) noexcept {
    error.clear();
    try {
        t_declined = std::move(why);
    } catch (...) {
        // The reason is only for the log.
    }
    return false;
}

/// The CUDA device the clip engine renders on: its CudaRenderer's, when one
/// exists already, else device 0 - the device the renderer factory creates
/// it on (src/osv/render/factory/RendererFactory.cpp).  The filter's own
/// work goes there too, so its primary context and kernels are the ones the
/// generator already warmed up.
[[nodiscard]] int engineDevice() noexcept {
#if defined(OSV_HAVE_CUDA)
    try {
        if (HostContext::exists()) {
            HostContext& host = HostContext::instance();
            bool probed = false;
            // Only an EXISTING renderer is asked: creating one here would
            // initialise the CUDA runtime for a filter that never needs it.
            if (host.backendAvailable("cuda", &probed) && probed) {
                auto lease = host.acquireRenderer(std::string_view("cuda"));
                if (lease.ok() && lease.value().renderer) {
                    if (const auto* cuda = dynamic_cast<const render::CudaRenderer*>(lease.value().renderer.get())) {
                        const int device = cuda->deviceIndex();
                        if (device >= 0) {
                            return device;
                        }
                    }
                }
            }
        }
    } catch (...) {
        // Fall through to the factory's device.
    }
#endif
    return 0;
}

/// The shared pool for band copies (the CPU paths' pool), or null.
[[nodiscard]] std::shared_ptr<ThreadPool> copyPool() noexcept {
    try {
        return HostContext::instance().threadPoolShared();
    } catch (...) {
        return nullptr;
    }
}

/// Width and height of a camera frame, 0 for an empty one.
[[nodiscard]] int frameWidth(const OfxRectI& r) noexcept { return r.x2 > r.x1 ? r.x2 - r.x1 : 0; }
[[nodiscard]] int frameHeight(const OfxRectI& r) noexcept { return r.y2 > r.y1 ? r.y2 - r.y1 : 0; }

/// The generator hooks' shared body: render `geometry` on the clip's CUDA
/// renderer into VRAM - or, with `retarget`, the output it turns the stitch
/// job into (the direct view) - let `phaseOne` frame or pack it there (under
/// the renderer lock), then read the result back into the target (outside
/// it).
template <class PhaseOne>
[[nodiscard]] bool renderClipOnDevice(ImporterInstance& clip, std::uint32_t index,
                                      const premiere::OutputGeometry& geometry, bool draft,
                                      premiere::RenderPurpose purpose, FrameJob& job, const PhaseOne& phaseOne,
                                      std::string& error, const ImporterInstance::JobRetarget& retarget = {}) {
    // For the per-frame debug line: the engine's share and the readback's.
    using Clock = std::chrono::steady_clock;
    const Clock::time_point tStart = Clock::now();
    // Check a slot out on the engine's device BEFORE the renderer lock is
    // taken: a wait for a slot must not hold every other clip's stitch up.
    // Best effort - phase 1 reserves on the frame's real device anyway.
    {
        std::string ignored;
        (void)job.reserve(engineDevice(), ignored);
    }
    std::string phaseError;
    std::string whyNot;
    const auto consume = [&](const ImporterInstance::DeviceFrame& frame) -> Status {
        DeviceRgba sphere;
        sphere.data = frame.data;
        sphere.pitchBytes = frame.pitchBytes;
        sphere.width = frame.width;
        sphere.height = frame.height;
        sphere.device = frame.deviceIndex;
        if (!phaseOne(sphere, phaseError)) {
            return failStatus(ErrorCode::Gpu, phaseError.empty() ? std::string("the GPU framing failed") : phaseError);
        }
        return okStatus();
    };
    // The clip's own output transfer (-1), as renderFrame() uses it here.
    auto served = clip.renderFrameToDevice(index, geometry, draft, purpose, -1, consume, &whyNot, retarget);
    if (!served.ok()) {
        error = served.error().message.empty() ? std::string("the GPU stitch failed") : served.error().message;
        return false;
    }
    if (!served.value()) {
        return decline(whyNot.empty() ? std::string("the clip has no GPU frame path") : whyNot, error);
    }
    // Phase 2, outside every lock but the caller's clip lock.
    const Clock::time_point tReadBack = Clock::now();
    std::shared_ptr<ThreadPool> pool = copyPool();
    if (!job.readBack(pool.get(), error)) {
        if (error.empty()) {
            error = "the GPU readback failed";
        }
        return false;
    }
    // The engine logs its own stages ("frame-cost path=device"); this line
    // adds what VEGAS's frame cost on top: the trip back into its CPU image.
    const Clock::time_point tEnd = Clock::now();
    PluginLog::logf(PluginLog::Level::Debug, "ofx gpu: frame {} of '{}': engine {:.2f} ms, readback {:.2f} ms ({})",
                    index, clip.path().filename().string(),
                    std::chrono::duration<double, std::milli>(tReadBack - tStart).count(),
                    std::chrono::duration<double, std::milli>(tEnd - tReadBack).count(),
                    retarget ? "direct view" : "from the sphere");
    return true;
}

// ===========================================================================
//  The per-instance path log
// ===========================================================================

std::mutex g_notedMutex;
std::set<std::pair<const void*, int>> g_noted;

/// Instances remembered before the set is cleared: a long session with
/// thousands of razor cuts must not grow it without bound (an instance that
/// is forgotten logs its path once more, which is harmless).
constexpr std::size_t kMaxNoted = 4096;

[[nodiscard]] const char* hookName(Hook hook) noexcept {
    switch (hook) {
    case Hook::SourceView:     return "OpenOSV Source (reframed view)";
    case Hook::SourceEquirect: return "OpenOSV Source (360 equirect)";
    case Hook::ReframeFilter:  return "OpenOSV 360 Reframe";
    }
    return "?";
}

}  // namespace

// ===========================================================================
//  Policy (public)
// ===========================================================================

bool ownGpuWanted(std::string* why) noexcept {
    try {
        switch (readSwitch("OPENOSV_OFX_GPU")) {
        case Switch::Off:
            if (why) {
                *why = "OPENOSV_OFX_GPU switches the own-GPU path off";
            }
            return false;
        case Switch::On:
            return true;
        case Switch::Auto:
        default:
            break;
        }
        const HostProfile profile = hostProfile();
        // Both VEGAS Pro and DaVinci Resolve benefit from the own-GPU path
        // whenever the host supplies CPU images: OpenOSV Source always receives
        // CPU images in Resolve, so enabling the own-GPU path here keeps 8K
        // HEVC decoding on NVDEC (with its 12-frame VRAM cache for bucket
        // anchors) and avoids reading back 288-460 MB equirect spheres to the
        // host per frame.  OpenOSV 360 Reframe in Resolve still runs its native
        // OpenFX 1.5 CUDA path first when Resolve hands device buffers.
        if (profile == HostProfile::Vegas || profile == HostProfile::Resolve) {
            return true;
        }
        if (why) {
            *why = std::string("the host profile is '") + hostProfileName(profile) +
                   "' (the own-GPU path serves VEGAS and Resolve; OPENOSV_OFX_GPU=1 forces it)";
        }
        return false;
    } catch (...) {
        return false;
    }
}

// ===========================================================================
//  The three hooks
// ===========================================================================

bool renderSourceViewGpu(ImporterInstance& clip, std::uint32_t index, const premiere::OutputGeometry& sphere,
                         bool draft, premiere::RenderPurpose purpose, const reframe::Settings& settings,
                         reframe::SizePx projectSize, double pixelAspect, const HostTarget& target,
                         std::string& error) noexcept {
    error.clear();
    try {
        // ---- does this path take the frame at all? ------------------------------
        std::string why;
        if (!ownGpuWanted(&why) || !gpuReady(why)) {
            return decline(why, error);
        }
        if (!sphere.valid() || sphere.view) {
            return decline("no equirect sphere geometry for the clip", error);
        }
        // ---- the camera: buildParams()'s own, for the camera frame ---------------
        const int frameW = frameWidth(target.frame);
        const int frameH = frameHeight(target.frame);
        if (frameW <= 0 || frameH <= 0) {
            error = "the camera frame is empty";
            return false;
        }
        // [WP-PAR] For the project's pixel aspect, as the CPU path builds it.
        const reframe::ViewSetup view = reframe::buildView(settings, frameW, frameH, projectSize, pixelAspect);
        if (!view.valid) {
            error = std::string("no camera for a ") + std::to_string(frameW) + "x" + std::to_string(frameH) +
                    " frame (" + reframe::setupRejectName(view.reject) + ")";
            return false;
        }
        // After cuInit (gpuReady), so the guard records the real current
        // context even on the process's first GPU frame.
        cuda::CurrentContextGuard guard;

        // ---- the direct view: the camera straight from the fisheyes ------------
        // The engine builds the frame's stitch job for `sphere` exactly as
        // always (every analysis, the stabilisation, the colour), and the
        // retarget below turns its output into the camera frame: the renderer
        // then shades only the view's pixels, at the frame's size, and the
        // pack kernel levels and packs that image as it is.
        if (directViewWanted()) {
            bool refused = false;
            std::string refusal;
            const ImporterInstance::JobRetarget retarget = [&](render::RenderJob& stitchJob) -> Status {
                reframe::StitchState stitch;
                stitch.equirect = stitchJob.params;
                // The tables travel in the job itself and the renderer uploads
                // them from there; the builder only needs to see that each
                // enabled feature has one.  It never dereferences them.
                stitch.seamTable = stitchJob.seamShiftDeg.empty() ? nullptr : stitchJob.seamShiftDeg.data();
                stitch.warpGrid = stitchJob.warpGrid.empty() ? nullptr : stitchJob.warpGrid.data();
                stitch.blendSeam = stitchJob.blendSeam.empty() ? nullptr : stitchJob.blendSeam.data();
                stitch.photoField = stitchJob.photoField.empty() ? nullptr : stitchJob.photoField.data();
                // The seam smoothing's low band is the one table no job
                // carries: the CUDA renderer builds it on the device from the
                // planes for whatever block it renders (CudaRenderer.cpp).  So
                // "it will exist" is true by construction; any non-null
                // address says so, and none is ever read through it.
                static const float kRendererBuildsSeamLow = 0.0f;
                stitch.seamLow = stitchJob.params.seamSmoothEnabled ? &kRendererBuildsSeamLow : nullptr;

                // [WP-PAR] The same camera as the sphere path's `view` above.
                const reframe::DirectSetup setup =
                    reframe::buildDirectParams(settings, stitch, frameW, frameH, projectSize, pixelAspect);
                if (!setup.valid) {
                    refused = true;
                    refusal = reframe::directRejectName(setup.reject);
                    if (setup.reject == reframe::DirectReject::View) {
                        refusal += std::string(" (") + reframe::setupRejectName(setup.viewReject) + ")";
                    }
                    return failStatus(ErrorCode::InvalidArgument, "the direct view refused the frame: " + refusal);
                }
                // Only the output fields change; the tables still describe
                // the job's own vectors, which the renderer uploads.
                stitchJob.params = setup.params;
                return okStatus();
            };
            {
                FrameJob job;
                if (renderClipOnDevice(
                        clip, index, sphere, draft, purpose, job,
                        [&](const DeviceRgba& image, std::string& phaseError) {
                            return job.packDevice(image, target, phaseError);
                        },
                        error, retarget)) {
                    return true;
                }
            }
            // "Not mine" and real failures mean what they always meant: the
            // caller frames on the CPU.  Only a refusal of the stitch block -
            // something buildDirectParams() will not trace, not expected from
            // a real clip - takes the sphere path below instead, said once.
            if (!refused) {
                return false;
            }
            PluginLog::oncef("ofx/gpu/direct-refused", PluginLog::Level::Warn,
                             "ofx gpu: the direct view refused frame {} of '{}' ({}); framing it out of the sphere",
                             index, clip.path().filename().string(), refusal);
            error.clear();
        }

        // ---- the view framed out of the stitched sphere ---------------------------
        FrameJob job;
        return renderClipOnDevice(
            clip, index, sphere, draft, purpose, job,
            [&](const DeviceRgba& image, std::string& phaseError) {
                return job.frameDevice(view.params, image, target, phaseError);
            },
            error);
    } catch (const std::exception& e) {
        error = std::string("exception in the GPU view path: ") + e.what();
        return false;
    } catch (...) {
        error = "exception in the GPU view path";
        return false;
    }
}

bool renderSourceEquirectGpu(ImporterInstance& clip, std::uint32_t index, bool draft,
                             premiere::RenderPurpose purpose, const HostTarget& target, std::string& error) noexcept {
    error.clear();
    try {
        std::string why;
        if (!ownGpuWanted(&why) || !gpuReady(why)) {
            return decline(why, error);
        }
        // ---- the sphere, stitched straight at the camera frame's size ----------
        const int frameW = frameWidth(target.frame);
        const int frameH = frameHeight(target.frame);
        if (frameW <= 0 || frameH <= 0) {
            error = "the camera frame is empty";
            return false;
        }
        const premiere::OutputGeometry geometry{frameW, frameH};
        cuda::CurrentContextGuard guard;
        FrameJob job;
        return renderClipOnDevice(
            clip, index, geometry, draft, purpose, job,
            [&](const DeviceRgba& image, std::string& phaseError) {
                return job.packDevice(image, target, phaseError);
            },
            error);
    } catch (const std::exception& e) {
        error = std::string("exception in the GPU sphere path: ") + e.what();
        return false;
    } catch (...) {
        error = "exception in the GPU sphere path";
        return false;
    }
}

bool renderSourceToHostCuda(ImporterInstance& clip, std::uint32_t index, bool reframed,
                            const premiere::OutputGeometry& sphere, bool draft, premiere::RenderPurpose purpose,
                            const reframe::Settings& settings, reframe::SizePx projectSize, double pixelAspect,
                            int frameW, int frameH, void* dstData, const OsvOfxTarget& target, void* hostStream,
                            std::string& error) noexcept {
    error.clear();
    try {
        std::string why;
        if (!gpuReady(why)) {
            return decline(why, error);
        }
        if (frameW <= 0 || frameH <= 0 || !dstData) {
            error = "invalid host CUDA output target";
            return false;
        }
        if (target.windowW <= 0 || target.windowH <= 0) {
            return true;
        }
        cuda::CurrentContextGuard guard;

        if (!reframed) {
            const premiere::OutputGeometry geometry{frameW, frameH};
            std::string whyNot;
            const auto consume = [&](const ImporterInstance::DeviceFrame& frame) -> Status {
                std::string copyErr;
                if (!cuda::copyDeviceFrameToHostCuda(frame.data, frame.pitchBytes, static_cast<int>(frame.width),
                                                     static_cast<int>(frame.height), frame.cuContext, dstData, target,
                                                     hostStream, copyErr)) {
                    return failStatus(ErrorCode::Gpu,
                                      copyErr.empty() ? std::string("CUDA source output copy failed") : copyErr);
                }
                return okStatus();
            };
            auto served = clip.renderFrameToDevice(index, geometry, draft, purpose, -1, consume, &whyNot);
            if (!served.ok()) {
                error = served.error().message;
                return false;
            }
            if (!served.value()) {
                return decline(whyNot, error);
            }
            return true;
        }

        // ---- Reframed view -> host CUDA image --------------------------------
        if (!sphere.valid() || sphere.view) {
            return decline("no equirect sphere geometry for the clip", error);
        }
        const reframe::ViewSetup view = reframe::buildView(settings, frameW, frameH, projectSize, pixelAspect);
        if (!view.valid) {
            error = std::string("no camera for a ") + std::to_string(frameW) + "x" + std::to_string(frameH) +
                    " frame (" + reframe::setupRejectName(view.reject) + ")";
            return false;
        }

        // Direct view from the fisheyes straight into Resolve's CUDA buffer.
        if (directViewWanted()) {
            bool refused = false;
            std::string refusal;
            const ImporterInstance::JobRetarget retarget = [&](render::RenderJob& stitchJob) -> Status {
                reframe::StitchState stitch;
                stitch.equirect = stitchJob.params;
                stitch.seamTable = stitchJob.seamShiftDeg.empty() ? nullptr : stitchJob.seamShiftDeg.data();
                stitch.warpGrid = stitchJob.warpGrid.empty() ? nullptr : stitchJob.warpGrid.data();
                stitch.blendSeam = stitchJob.blendSeam.empty() ? nullptr : stitchJob.blendSeam.data();
                stitch.photoField = stitchJob.photoField.empty() ? nullptr : stitchJob.photoField.data();
                static const float kRendererBuildsSeamLow = 0.0f;
                stitch.seamLow = stitchJob.params.seamSmoothEnabled ? &kRendererBuildsSeamLow : nullptr;

                const reframe::DirectSetup setup =
                    reframe::buildDirectParams(settings, stitch, frameW, frameH, projectSize, pixelAspect);
                if (!setup.valid) {
                    refused = true;
                    refusal = reframe::directRejectName(setup.reject);
                    return failStatus(ErrorCode::InvalidArgument, "the direct view refused the frame: " + refusal);
                }
                stitchJob.params = setup.params;
                return okStatus();
            };
            std::string whyNot;
            const auto consume = [&](const ImporterInstance::DeviceFrame& frame) -> Status {
                std::string copyErr;
                if (!cuda::copyDeviceFrameToHostCuda(frame.data, frame.pitchBytes, static_cast<int>(frame.width),
                                                     static_cast<int>(frame.height), frame.cuContext, dstData, target,
                                                     hostStream, copyErr)) {
                    return failStatus(ErrorCode::Gpu,
                                      copyErr.empty() ? std::string("CUDA direct view copy failed") : copyErr);
                }
                return okStatus();
            };
            auto served = clip.renderFrameToDevice(index, sphere, draft, purpose, -1, consume, &whyNot, retarget);
            if (served.ok() && served.value()) {
                return true;
            }
            if (!refused) {
                if (!served.ok()) {
                    error = served.error().message;
                    return false;
                }
                return decline(whyNot, error);
            }
            PluginLog::oncef("ofx/gpu/direct-cuda-refused", PluginLog::Level::Warn,
                             "ofx gpu: direct CUDA view refused frame {} of '{}' ({}); reframing from sphere in VRAM",
                             index, clip.path().filename().string(), refusal);
        }

        // Fallback: stitch the sphere into VRAM, then run the OpenFX CUDA
        // reframe kernel directly into Resolve's CUDA output buffer.
        std::string whyNot;
        const auto consume = [&](const ImporterInstance::DeviceFrame& frame) -> Status {
            OsvRgbaSource src{};
            src.w = static_cast<int>(frame.width);
            src.h = static_cast<int>(frame.height);
            src.pitchBytes = static_cast<int>(frame.pitchBytes);
            src.isHalf = 0;
            src.isBgra = 0;
            src.flipY = 0;
            std::string launchErr;
            // Synchronize before releasing cudaRendererOutputMutex(), handling
            // both same-context and cross-context host CUDA buffers.
            if (!cuda::launchReframeDeviceToHostCuda(view.params, src, frame.data, frame.cuContext, dstData, target,
                                                     hostStream, launchErr)) {
                return failStatus(ErrorCode::Gpu,
                                  launchErr.empty() ? std::string("CUDA sphere reframe failed") : launchErr);
            }
            return okStatus();
        };
        auto served = clip.renderFrameToDevice(index, sphere, draft, purpose, -1, consume, &whyNot);
        if (!served.ok()) {
            error = served.error().message;
            return false;
        }
        if (!served.value()) {
            return decline(whyNot, error);
        }
        return true;
    } catch (const std::exception& e) {
        error = std::string("exception in host CUDA source path: ") + e.what();
        return false;
    } catch (...) {
        error = "exception in host CUDA source path";
        return false;
    }
}

bool renderReframeFromHostGpu(const reframe::KernelSetup& setup, const HostImageView& source,
                              const HostTarget& target, std::string& error) noexcept {
    error.clear();
    try {
        std::string why;
        if (!ownGpuWanted(&why) || !gpuReady(why)) {
            return decline(why, error);
        }
        if (!setup.valid) {
            error = std::string("the camera setup is invalid (") + reframe::setupRejectName(setup.reject) + ")";
            return false;
        }
        // Only the camera half of the setup is used: the source is uploaded
        // from `source` itself, whose depth and order describe its bytes.  A
        // setup built for another picture size is a caller mistake.
        if (setup.source.w != 0 && (setup.source.w != source.width() || setup.source.h != source.height())) {
            error = "the camera setup describes another source size";
            return false;
        }
        cuda::CurrentContextGuard guard;
        std::shared_ptr<ThreadPool> pool = copyPool();
        if (!frameHostImage(setup.params, source, target, engineDevice(), pool.get(), error)) {
            if (error.empty()) {
                error = "the GPU filter path failed";
            }
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        error = std::string("exception in the GPU filter path: ") + e.what();
        return false;
    } catch (...) {
        error = "exception in the GPU filter path";
        return false;
    }
}

// ===========================================================================
//  The per-instance path log
// ===========================================================================

void notePath(const void* instance, Hook hook, bool servedByGpu, const std::string& gpuError) noexcept {
    try {
        {
            std::lock_guard<std::mutex> lock(g_notedMutex);
            const std::pair<const void*, int> key{instance, static_cast<int>(hook)};
            if (!g_noted.insert(key).second) {
                return;  // this instance's first frame was noted already
            }
            if (g_noted.size() > kMaxNoted) {
                g_noted.clear();
                g_noted.insert(key);
            }
        }
        const char* name = hookName(hook);
        if (servedByGpu) {
            PluginLog::info("ofx gpu: {} instance {}: first frame on the own GPU path (host profile '{}')", name,
                            instance, hostProfileName(hostProfile()));
        } else if (!gpuError.empty()) {
            PluginLog::info("ofx gpu: {} instance {}: first frame on the CPU path - the GPU path failed: {}", name,
                            instance, gpuError);
        } else {
            PluginLog::info("ofx gpu: {} instance {}: first frame on the CPU path - {}", name, instance,
                            t_declined.empty() ? std::string("no GPU path serves it") : t_declined);
        }
    } catch (...) {
        // Logging only.
    }
}

}  // namespace osv::ofx::gpu
