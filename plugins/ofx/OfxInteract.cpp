// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// OfxInteract.cpp - interactive viewer overlay for OpenOSV 360 Reframe and
// OpenOSV Source (Reframed view).

#include "OfxInteract.h"

#include "OfxCamera.h"
#include "OfxSource.h"

#include "PluginLog.h"
#include "ReframeCpu.h"
#include "ReframeUi.h"

#include "ofxKeySyms.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <OpenGL/gl.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

namespace osv::ofx::interact {

using osv::premiere::PluginLog;
namespace cam = osv::ofx::camera;
namespace rf = osv::reframe;
namespace ui = osv::reframe::ui;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;
constexpr double kRadToDeg = 180.0 / kPi;

// Visual palette matching Premiere's ReframeUiEvent.cpp (subtle white ink,
// soft dark shadow, warm amber highlight when hovered or actively dragging).
constexpr OfxRGBAColourF kInkLight = {1.0f, 1.0f, 1.0f, 0.85f};
constexpr OfxRGBAColourF kInkShadow = {0.0f, 0.0f, 0.0f, 0.65f};
constexpr OfxRGBAColourF kInkHot = {1.0f, 0.78f, 0.25f, 0.98f};

[[nodiscard]] bool isAction(const char* action, const char* name) noexcept {
    return action && name && std::strcmp(action, name) == 0;
}

/// Per-interact-instance state stored in kOfxPropInstanceData.
struct InteractState {
    ui::DragState drag;
    ui::Handle hot = ui::Handle::None;
    std::uint32_t keyMods = ui::kModNone;
    bool editOpen = false;
    OfxParamSetHandle editParams = nullptr;

    // Live readout committed during an in-flight drag so the HUD stays
    // responsive even if the host render lags behind mouse moves.
    bool hasLive = false;
    ui::CameraValues liveValues;
    std::uint32_t liveTouched = ui::kChangedNone;
};

[[nodiscard]] InteractState* stateOf(OfxInteractHandle handle) noexcept {
    return static_cast<InteractState*>(getPointer(interactProps(handle), kOfxPropInstanceData));
}

[[nodiscard]] OfxImageEffectHandle effectOf(OfxInteractHandle handle, OfxPropertySetHandle inArgs) noexcept {
    if (void* p = getPointer(inArgs, kOfxPropEffectInstance)) {
        return static_cast<OfxImageEffectHandle>(p);
    }
    if (void* p = getPointer(interactProps(handle), kOfxPropEffectInstance)) {
        return static_cast<OfxImageEffectHandle>(p);
    }
    return nullptr;
}

/// OpenFX canonical frame rectangle (origin bottom-left, +y UP).
struct CanonicalFrame {
    double originX = 0.0;
    double originY = 0.0;
    double width = 0.0;
    double height = 0.0;
    bool valid = false;

    /// Canonical (y UP) -> ReframeUi frame coordinates (top-left origin, +y DOWN).
    [[nodiscard]] ui::PointF toFrame(double cx, double cy) const noexcept {
        return ui::PointF{cx - originX, (originY + height) - cy};
    }
    /// ReframeUi frame coordinates (top-left origin, +y DOWN) -> canonical (y UP).
    [[nodiscard]] OfxPointD toCanon(double fx, double fy) const noexcept {
        return OfxPointD{originX + fx, (originY + height) - fy};
    }
};

/// Resolve the effect's canonical frame rectangle from its Output clip RoD or
/// project size/offset.
[[nodiscard]] CanonicalFrame canonicalFrameFor(OfxImageEffectHandle effect, OfxTime time) noexcept {
    CanonicalFrame f;
    if (!effect) {
        return f;
    }
    // Prefer the Output clip's region of definition (exact viewer canvas in
    // canonical coordinates, matching kOfxInteractPropPenPosition).
    const OfxImageEffectSuiteV1* es = suites().effect;
    OfxImageClipHandle outClip = clipHandle(effect, kOfxImageEffectOutputClipName);
    if (es && outClip && es->clipGetRegionOfDefinition && std::isfinite(time)) {
        OfxRectD rod{0.0, 0.0, 0.0, 0.0};
        if (es->clipGetRegionOfDefinition(outClip, time, &rod) == kOfxStatOK) {
            const double w = rod.x2 - rod.x1;
            const double h = rod.y2 - rod.y1;
            if (std::isfinite(rod.x1) && std::isfinite(rod.y1) && std::isfinite(w) && std::isfinite(h) &&
                w > 0.0 && h > 0.0 && w <= 65536.0 && h <= 65536.0) {
                f.originX = rod.x1;
                f.originY = rod.y1;
                f.width = w;
                f.height = h;
                f.valid = true;
                return f;
            }
        }
    }
    OfxPropertySetHandle props = effectProps(effect);
    double size[2] = {0.0, 0.0};
    if (getDoubles(props, kOfxImageEffectPropProjectSize, size, 2) && size[0] > 0.0 && size[1] > 0.0 &&
        size[0] <= 65536.0 && size[1] <= 65536.0) {
        double offset[2] = {0.0, 0.0};
        (void)getDoubles(props, kOfxImageEffectPropProjectOffset, offset, 2);
        f.originX = offset[0];
        f.originY = offset[1];
        f.width = size[0];
        f.height = size[1];
        f.valid = true;
    }
    return f;
}

/// True when the overlay should be active for `effect` at `time`:
///   - Always true for OpenOSV 360 Reframe.
///   - True for OpenOSV Source only when Output == Reframed view.
[[nodiscard]] bool overlayActive(OfxParamSetHandle params, OfxTime time) noexcept {
    if (!params) {
        return false;
    }
    if (paramHandle(params, source::kOutput) != nullptr) {
        const int mode = intAt(params, source::kOutput, time, source::kOutputReframed);
        return mode == source::kOutputReframed;
    }
    return true;
}

/// Snapshot the camera controls as ui::CameraValues at `time`.
[[nodiscard]] ui::CameraValues readCameraValues(OfxParamSetHandle params, OfxTime time) noexcept {
    const rf::Settings s = cam::read(params, time);
    ui::CameraValues v;
    v.panDeg = s.panDeg;
    v.tiltDeg = s.tiltDeg;
    v.rollDeg = s.rollDeg;
    v.fovDeg = s.fovDeg;
    v.dji = (s.cameraModel == rf::CameraModel::Dji);
    v.djiFovDeg = s.djiFovDeg;
    v.correction = s.correction;
    return ui::sanitise(v);
}

/// Compute the ui::Layout (in top-down canonical frame coordinates) and
/// optionally return the matching buildView() setup for sphere-grabbing.
[[nodiscard]] ui::Layout layoutFor(OfxImageEffectHandle effect, OfxParamSetHandle params, OfxTime time,
                                   const CanonicalFrame& frame, rf::ViewSetup* viewOut = nullptr) noexcept {
    if (!frame.valid) {
        return ui::Layout{};
    }
    const double par = cam::projectPixelAspect(effect);
    const rf::Settings s = cam::read(params, time);
    const int pixelW = std::max(1, static_cast<int>(std::lround(frame.width / par)));
    const int pixelH = std::max(1, static_cast<int>(std::lround(frame.height)));
    const rf::ViewSetup view = rf::buildView(s, pixelW, pixelH, cam::projectSize(effect), par);
    if (viewOut) {
        *viewOut = view;
    }
    if (view.valid && view.params.viewW > 0 && view.params.viewH > 0) {
        // Convert pixel viewport rect back to canonical width (* par) so
        // overlay handles align with canonical pen coordinates even on non-1.0 PAR.
        const ui::RectF vp{
            static_cast<double>(view.params.viewX) * par,
            static_cast<double>(view.params.viewY),
            static_cast<double>(view.params.viewW) * par,
            static_cast<double>(view.params.viewH),
        };
        return ui::computeLayout(vp);
    }
    return ui::computeLayout(ui::RectF{0.0, 0.0, frame.width, frame.height});
}

/// Live OS modifier state (Windows) OR'd with tracked OFX key events, because
/// DaVinci Resolve does not always send standalone modifier keyDown events
/// before a viewer click.
[[nodiscard]] std::uint32_t currentModifiers(const InteractState& state) noexcept {
    std::uint32_t mods = state.keyMods;
#if defined(_WIN32)
    if ((::GetKeyState(VK_SHIFT) & 0x8000) != 0) {
        mods |= ui::kModShift;
    }
    if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0) {
        mods |= ui::kModCmdCtrl;
    }
    if ((::GetKeyState(VK_MENU) & 0x8000) != 0) {
        mods |= ui::kModOptAlt;
    }
#endif
    return mods;
}

[[nodiscard]] std::uint32_t modifierBitForKeySym(int keySym) noexcept {
    switch (keySym) {
    case kOfxKey_Shift_L:
    case kOfxKey_Shift_R:
        return ui::kModShift;
    case kOfxKey_Control_L:
    case kOfxKey_Control_R:
    case kOfxKey_Meta_L:
    case kOfxKey_Meta_R:
    case kOfxKey_Super_L:
    case kOfxKey_Super_R:
        return ui::kModCmdCtrl;
    case kOfxKey_Alt_L:
    case kOfxKey_Alt_R:
        return ui::kModOptAlt;
    default:
        return ui::kModNone;
    }
}

void closeEditGroup(InteractState& state) noexcept {
    if (!state.editOpen) {
        return;
    }
    const OfxParameterSuiteV1* ps = suites().param;
    if (ps && ps->paramEditEnd && state.editParams) {
        (void)ps->paramEditEnd(state.editParams);
    }
    state.editOpen = false;
    state.editParams = nullptr;
}

void openEditGroup(InteractState& state, OfxParamSetHandle params) noexcept {
    closeEditGroup(state);
    if (!params || hostProfile() == HostProfile::Vegas) {
        return;
    }
    const OfxParameterSuiteV1* ps = suites().param;
    if (ps && ps->paramEditBegin && ps->paramEditEnd) {
        if (ps->paramEditBegin(params, "OpenOSV Reframe Drag") == kOfxStatOK) {
            state.editOpen = true;
            state.editParams = params;
        }
    }
}

/// Write ONLY the camera parameters moved by the current drag step back to the
/// host at `time` (preserving existing keyframing behaviour and avoiding
/// spurious keyframes on untouched controls).
void commitDragValues(OfxParamSetHandle params, const ui::CameraValues& values, std::uint32_t changed,
                      double frameAspect, OfxTime time) noexcept {
    if (!params || changed == ui::kChangedNone) {
        return;
    }
    const OfxTime t = std::isfinite(time) ? time : 0.0;
    if ((changed & ui::kChangedPan) != 0u) {
        writeDouble(params, cam::kPan, values.panDeg, t);
    }
    if ((changed & ui::kChangedTilt) != 0u) {
        writeDouble(params, cam::kTilt, values.tiltDeg, t);
    }
    if ((changed & ui::kChangedRoll) != 0u) {
        writeDouble(params, cam::kRoll, values.rollDeg, t);
    }
    if ((changed & ui::kChangedFov) != 0u) {
        writeDouble(params, cam::kFov, values.fovDeg, t);
    }
    if ((changed & ui::kChangedDjiFov) != 0u) {
        writeDouble(params, cam::kDjiFov, values.djiFovDeg, t);
    }
    if ((changed & ui::kChangedCorrection) != 0u) {
        writeDouble(params, cam::kCorrection, values.correction, t);
    }
    if ((changed & (ui::kChangedDjiFov | ui::kChangedCorrection)) != 0u && frameAspect > 0.0) {
        const double zoom = rf::djiZoomDeg(rf::DjiLens{values.djiFovDeg, values.correction}, frameAspect);
        writeDouble(params, cam::kZoom, zoom, t);
    }
    // Match OfxCamera::instanceChanged: moving Tilt, FOV or Correction breaks
    // any named preset, so flip Preset to Custom.
    if ((changed & (ui::kChangedTilt | ui::kChangedFov | ui::kChangedDjiFov | ui::kChangedCorrection)) != 0u) {
        const rf::Preset cur = rf::sanitisePreset(intAt(params, cam::kPreset, t, OSV_REFRAME_PRESET_DEFAULT - 1) + 1);
        if (cur != rf::Preset::Custom) {
            writeInt(params, cam::kPreset, static_cast<int>(rf::Preset::Custom) - 1, t);
        }
    }
}

/// Format the subtle top-left HUD readout matching Premiere's ReframeUiEvent.
int formatHudLine(char* buf, std::size_t bufSize, const ui::CameraValues& values, const ui::Layout& layout) noexcept {
    if (!buf || bufSize == 0) {
        return 0;
    }
    if (values.dji) {
        const double aspect = (layout.viewport.h > 0.0) ? (layout.viewport.w / layout.viewport.h) : 0.0;
        const double zoom = rf::djiZoomDeg(rf::DjiLens{values.djiFovDeg, values.correction}, aspect);
        return std::snprintf(buf, bufSize, "Pan %.1f  Tilt %.1f  Roll %.1f  Zoom %.1f  FOV %.1f  Correction %.2f",
                             values.panDeg, values.tiltDeg, values.rollDeg, zoom, values.djiFovDeg, values.correction);
    }
    return std::snprintf(buf, bufSize, "Pan %.1f  Tilt %.1f  Roll %.1f  FOV %.1f", values.panDeg, values.tiltDeg,
                         values.rollDeg, values.fovDeg);
}

// ===========================================================================
//  Drawing: OfxDrawSuiteV1 (OverlayInteractV2)
// ===========================================================================

void drawLinesSuite(const OfxDrawSuiteV1* ds, OfxDrawContextHandle ctx, const OfxPointD* pts, int count,
                    const OfxRGBAColourF& ink, float width, double shadowDx, double shadowDy) noexcept {
    if (!ds || !ds->draw || !ds->setColour || !ds->setLineWidth || !pts || count < 2) {
        return;
    }
    // Shadow pass offset slightly down-right for legibility on bright snow/sky.
    OfxPointD shifted[64];
    const int n = std::min(count, 64);
    for (int i = 0; i < n; ++i) {
        shifted[i] = OfxPointD{pts[i].x + shadowDx, pts[i].y + shadowDy};
    }
    ds->setColour(ctx, &kInkShadow);
    ds->setLineWidth(ctx, width + 1.0f);
    ds->draw(ctx, kOfxDrawPrimitiveLines, shifted, n);

    ds->setColour(ctx, &ink);
    ds->setLineWidth(ctx, width);
    ds->draw(ctx, kOfxDrawPrimitiveLines, pts, n);
}

void drawStripSuite(const OfxDrawSuiteV1* ds, OfxDrawContextHandle ctx, const OfxPointD* pts, int count,
                    const OfxRGBAColourF& ink, float width, double shadowDx, double shadowDy) noexcept {
    if (!ds || !ds->draw || !ds->setColour || !ds->setLineWidth || !pts || count < 2) {
        return;
    }
    OfxPointD shifted[64];
    const int n = std::min(count, 64);
    for (int i = 0; i < n; ++i) {
        shifted[i] = OfxPointD{pts[i].x + shadowDx, pts[i].y + shadowDy};
    }
    ds->setColour(ctx, &kInkShadow);
    ds->setLineWidth(ctx, width + 1.0f);
    ds->draw(ctx, kOfxDrawPrimitiveLineStrip, shifted, n);

    ds->setColour(ctx, &ink);
    ds->setLineWidth(ctx, width);
    ds->draw(ctx, kOfxDrawPrimitiveLineStrip, pts, n);
}

void drawWithDrawSuite(const OfxDrawSuiteV1* ds, OfxDrawContextHandle ctx, const CanonicalFrame& frame,
                       const ui::Layout& layout, const ui::CameraValues& values, ui::Handle hot, double pixelScaleX,
                       double pixelScaleY) noexcept {
    if (!ds || !ctx || !layout.valid) {
        return;
    }
    if (ds->setLineStipple) {
        (void)ds->setLineStipple(ctx, kOfxDrawLineStipplePatternSolid);
    }
    const double sdx = 1.0 * pixelScaleX;
    const double sdy = -1.0 * pixelScaleY;  // down-right in canonical (y UP)

    // 1. Center crosshair with open center gap.
    {
        const double arm = std::max(6.0 * std::max(pixelScaleX, pixelScaleY),
                                    0.02 * std::min(layout.viewport.w, layout.viewport.h));
        const double gap = arm * 0.35;
        const ui::PointF c = layout.centre;
        const OfxPointD lines[8] = {
            frame.toCanon(c.x - arm, c.y), frame.toCanon(c.x - gap, c.y),
            frame.toCanon(c.x + gap, c.y), frame.toCanon(c.x + arm, c.y),
            frame.toCanon(c.x, c.y - arm), frame.toCanon(c.x, c.y - gap),
            frame.toCanon(c.x, c.y + gap), frame.toCanon(c.x, c.y + arm),
        };
        const bool activePan = (hot == ui::Handle::PanTilt);
        drawLinesSuite(ds, ctx, lines, 8, activePan ? kInkHot : kInkLight, activePan ? 1.6f : 1.1f, sdx, sdy);
    }

    // 2. Two symmetric Roll arcs straddling the horizontal (±kRollArcHalfSweepDeg).
    {
        constexpr int kSteps = 24;
        OfxPointD arc[kSteps + 1];
        const bool rollHot = (hot == ui::Handle::Roll);
        const OfxRGBAColourF ink = rollHot ? kInkHot : kInkLight;
        const float lw = rollHot ? 2.0f : 1.2f;
        for (const double baseDeg : {0.0, 180.0}) {
            for (int i = 0; i <= kSteps; ++i) {
                const double t = static_cast<double>(i) / static_cast<double>(kSteps);
                const double deg = baseDeg - ui::kRollArcHalfSweepDeg + t * (2.0 * ui::kRollArcHalfSweepDeg);
                const double rad = deg * kDegToRad;
                const double fx = layout.centre.x + layout.rollRingRadius * std::cos(rad);
                const double fy = layout.centre.y + layout.rollRingRadius * std::sin(rad);
                arc[i] = frame.toCanon(fx, fy);
            }
            drawStripSuite(ds, ctx, arc, kSteps + 1, ink, lw, sdx, sdy);
        }
    }

    // 3. Four L-shaped corner FOV grips.
    ui::RectF grips[4];
    if (ui::fovGripRects(layout, grips) == 4) {
        const double len = layout.fovGripSize * 0.55;
        const double trx = grips[1].x + grips[1].w;
        const double bly = grips[2].y + grips[2].h;
        const double brx = grips[3].x + grips[3].w;
        const double bry = grips[3].y + grips[3].h;
        const OfxPointD segs[16] = {
            // Top-left
            frame.toCanon(grips[0].x, grips[0].y), frame.toCanon(grips[0].x + len, grips[0].y),
            frame.toCanon(grips[0].x, grips[0].y), frame.toCanon(grips[0].x, grips[0].y + len),
            // Top-right
            frame.toCanon(trx, grips[1].y), frame.toCanon(trx - len, grips[1].y),
            frame.toCanon(trx, grips[1].y), frame.toCanon(trx, grips[1].y + len),
            // Bottom-left
            frame.toCanon(grips[2].x, bly), frame.toCanon(grips[2].x + len, bly),
            frame.toCanon(grips[2].x, bly), frame.toCanon(grips[2].x, bly - len),
            // Bottom-right
            frame.toCanon(brx, bry), frame.toCanon(brx - len, bry),
            frame.toCanon(brx, bry), frame.toCanon(brx, bry - len),
        };
        const bool fovHot = (hot == ui::Handle::Fov);
        drawLinesSuite(ds, ctx, segs, 16, fovHot ? kInkHot : kInkLight, fovHot ? 2.0f : 1.2f, sdx, sdy);
    }

    // 4. Top-left HUD readout.
    if (ds->drawText && ds->setColour) {
        char line[128] = {};
        const int written = formatHudLine(line, sizeof(line), values, layout);
        if (written > 0 && static_cast<std::size_t>(written) < sizeof(line)) {
            const double marginX = std::max(10.0 * pixelScaleX, 0.02 * layout.viewport.w);
            const double marginY = std::max(12.0 * pixelScaleY, 0.025 * layout.viewport.h);
            const OfxPointD pos = frame.toCanon(layout.viewport.x + marginX, layout.viewport.y + marginY);
            const OfxPointD shadowPos{pos.x + sdx, pos.y + sdy};
            const int align = kOfxDrawTextAlignmentLeft | kOfxDrawTextAlignmentTop;
            ds->setColour(ctx, &kInkShadow);
            (void)ds->drawText(ctx, line, &shadowPos, align);
            ds->setColour(ctx, &kInkLight);
            (void)ds->drawText(ctx, line, &pos, align);
        }
    }
}

// ===========================================================================
//  Drawing: lightweight OpenGL 1.1 fallback (OverlayInteractV1)
//
//  Resolved dynamically from opengl32.dll on Windows (which any V1 OpenGL host
//  already has loaded when calling kOfxInteractActionDraw) so OpenOSV.ofx adds
//  zero static/delay-load DLL dependencies.
// ===========================================================================

void drawWithOpenGL(const CanonicalFrame& frame, const ui::Layout& layout, ui::Handle hot, double pixelScaleX,
                    double pixelScaleY) noexcept {
    if (!layout.valid) {
        return;
    }
#if defined(_WIN32)
    HMODULE gl = ::GetModuleHandleW(L"opengl32.dll");
    if (!gl) {
        return;
    }
    using GlPushAttribFn = void(WINAPI*)(unsigned int);
    using GlPopAttribFn = void(WINAPI*)();
    using GlEnableFn = void(WINAPI*)(unsigned int);
    using GlBlendFuncFn = void(WINAPI*)(unsigned int, unsigned int);
    using GlLineWidthFn = void(WINAPI*)(float);
    using GlColor4fFn = void(WINAPI*)(float, float, float, float);
    using GlBeginFn = void(WINAPI*)(unsigned int);
    using GlEndFn = void(WINAPI*)();
    using GlVertex2dFn = void(WINAPI*)(double, double);

    const auto glPushAttribFn = reinterpret_cast<GlPushAttribFn>(::GetProcAddress(gl, "glPushAttrib"));
    const auto glPopAttribFn = reinterpret_cast<GlPopAttribFn>(::GetProcAddress(gl, "glPopAttrib"));
    const auto glEnableFn = reinterpret_cast<GlEnableFn>(::GetProcAddress(gl, "glEnable"));
    const auto glBlendFuncFn = reinterpret_cast<GlBlendFuncFn>(::GetProcAddress(gl, "glBlendFunc"));
    const auto glLineWidthFn = reinterpret_cast<GlLineWidthFn>(::GetProcAddress(gl, "glLineWidth"));
    const auto glColor4fFn = reinterpret_cast<GlColor4fFn>(::GetProcAddress(gl, "glColor4f"));
    const auto glBeginFn = reinterpret_cast<GlBeginFn>(::GetProcAddress(gl, "glBegin"));
    const auto glEndFn = reinterpret_cast<GlEndFn>(::GetProcAddress(gl, "glEnd"));
    const auto glVertex2dFn = reinterpret_cast<GlVertex2dFn>(::GetProcAddress(gl, "glVertex2d"));
    if (!glColor4fFn || !glBeginFn || !glEndFn || !glVertex2dFn) {
        return;
    }
    constexpr unsigned int kGlAllAttribBits = 0x000FFFFFu;
    constexpr unsigned int kGlBlend = 0x0BE2u;
    constexpr unsigned int kGlLineSmooth = 0x0B20u;
    constexpr unsigned int kGlSrcAlpha = 0x0302u;
    constexpr unsigned int kGlOneMinusSrcAlpha = 0x0303u;
    constexpr unsigned int kGlLines = 0x0001u;
    constexpr unsigned int kGlLineStrip = 0x0003u;

    if (glPushAttribFn) glPushAttribFn(kGlAllAttribBits);
    if (glEnableFn) {
        glEnableFn(kGlBlend);
        glEnableFn(kGlLineSmooth);
    }
    if (glBlendFuncFn) glBlendFuncFn(kGlSrcAlpha, kGlOneMinusSrcAlpha);

    const auto strokeLines = [&](const OfxPointD* pts, int count, const OfxRGBAColourF& ink, float w) {
        if (glLineWidthFn) glLineWidthFn(w + 1.0f);
        glColor4fFn(kInkShadow.r, kInkShadow.g, kInkShadow.b, kInkShadow.a);
        glBeginFn(kGlLines);
        for (int i = 0; i < count; ++i) {
            glVertex2dFn(pts[i].x + pixelScaleX, pts[i].y - pixelScaleY);
        }
        glEndFn();
        if (glLineWidthFn) glLineWidthFn(w);
        glColor4fFn(ink.r, ink.g, ink.b, ink.a);
        glBeginFn(kGlLines);
        for (int i = 0; i < count; ++i) {
            glVertex2dFn(pts[i].x, pts[i].y);
        }
        glEndFn();
    };
    const auto strokeStrip = [&](const OfxPointD* pts, int count, const OfxRGBAColourF& ink, float w) {
        if (glLineWidthFn) glLineWidthFn(w + 1.0f);
        glColor4fFn(kInkShadow.r, kInkShadow.g, kInkShadow.b, kInkShadow.a);
        glBeginFn(kGlLineStrip);
        for (int i = 0; i < count; ++i) {
            glVertex2dFn(pts[i].x + pixelScaleX, pts[i].y - pixelScaleY);
        }
        glEndFn();
        if (glLineWidthFn) glLineWidthFn(w);
        glColor4fFn(ink.r, ink.g, ink.b, ink.a);
        glBeginFn(kGlLineStrip);
        for (int i = 0; i < count; ++i) {
            glVertex2dFn(pts[i].x, pts[i].y);
        }
        glEndFn();
    };
#elif defined(__APPLE__)
    glPushAttrib(GL_ALL_ATTRIB_BITS);
    glEnable(GL_BLEND);
    glEnable(GL_LINE_SMOOTH);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    const auto strokeLines = [&](const OfxPointD* pts, int count, const OfxRGBAColourF& ink, float w) {
        glLineWidth(w + 1.0f);
        glColor4f(kInkShadow.r, kInkShadow.g, kInkShadow.b, kInkShadow.a);
        glBegin(GL_LINES);
        for (int i = 0; i < count; ++i) {
            glVertex2d(pts[i].x + pixelScaleX, pts[i].y - pixelScaleY);
        }
        glEnd();
        glLineWidth(w);
        glColor4f(ink.r, ink.g, ink.b, ink.a);
        glBegin(GL_LINES);
        for (int i = 0; i < count; ++i) {
            glVertex2d(pts[i].x, pts[i].y);
        }
        glEnd();
    };
    const auto strokeStrip = [&](const OfxPointD* pts, int count, const OfxRGBAColourF& ink, float w) {
        glLineWidth(w + 1.0f);
        glColor4f(kInkShadow.r, kInkShadow.g, kInkShadow.b, kInkShadow.a);
        glBegin(GL_LINE_STRIP);
        for (int i = 0; i < count; ++i) {
            glVertex2d(pts[i].x + pixelScaleX, pts[i].y - pixelScaleY);
        }
        glEnd();
        glLineWidth(w);
        glColor4f(ink.r, ink.g, ink.b, ink.a);
        glBegin(GL_LINE_STRIP);
        for (int i = 0; i < count; ++i) {
            glVertex2d(pts[i].x, pts[i].y);
        }
        glEnd();
    };
#else
    (void)frame;
    (void)hot;
    (void)pixelScaleX;
    (void)pixelScaleY;
    return;
#endif

#if defined(_WIN32) || defined(__APPLE__)
    const double arm = std::max(6.0 * std::max(pixelScaleX, pixelScaleY),
                                0.02 * std::min(layout.viewport.w, layout.viewport.h));
    const double gap = arm * 0.35;
    const ui::PointF c = layout.centre;
    const OfxPointD cross[8] = {
        frame.toCanon(c.x - arm, c.y), frame.toCanon(c.x - gap, c.y),
        frame.toCanon(c.x + gap, c.y), frame.toCanon(c.x + arm, c.y),
        frame.toCanon(c.x, c.y - arm), frame.toCanon(c.x, c.y - gap),
        frame.toCanon(c.x, c.y + gap), frame.toCanon(c.x, c.y + arm),
    };
    strokeLines(cross, 8, hot == ui::Handle::PanTilt ? kInkHot : kInkLight, hot == ui::Handle::PanTilt ? 1.6f : 1.1f);

    constexpr int kSteps = 24;
    OfxPointD arc[kSteps + 1];
    const bool rollHot = (hot == ui::Handle::Roll);
    for (const double baseDeg : {0.0, 180.0}) {
        for (int i = 0; i <= kSteps; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(kSteps);
            const double rad = (baseDeg - ui::kRollArcHalfSweepDeg + t * (2.0 * ui::kRollArcHalfSweepDeg)) * kDegToRad;
            arc[i] = frame.toCanon(layout.centre.x + layout.rollRingRadius * std::cos(rad),
                                   layout.centre.y + layout.rollRingRadius * std::sin(rad));
        }
        strokeStrip(arc, kSteps + 1, rollHot ? kInkHot : kInkLight, rollHot ? 2.0f : 1.2f);
    }

    ui::RectF grips[4];
    if (ui::fovGripRects(layout, grips) == 4) {
        const double len = layout.fovGripSize * 0.55;
        const double trx = grips[1].x + grips[1].w;
        const double bly = grips[2].y + grips[2].h;
        const double brx = grips[3].x + grips[3].w;
        const double bry = grips[3].y + grips[3].h;
        const OfxPointD segs[16] = {
            frame.toCanon(grips[0].x, grips[0].y), frame.toCanon(grips[0].x + len, grips[0].y),
            frame.toCanon(grips[0].x, grips[0].y), frame.toCanon(grips[0].x, grips[0].y + len),
            frame.toCanon(trx, grips[1].y),        frame.toCanon(trx - len, grips[1].y),
            frame.toCanon(trx, grips[1].y),        frame.toCanon(trx, grips[1].y + len),
            frame.toCanon(grips[2].x, bly),        frame.toCanon(grips[2].x + len, bly),
            frame.toCanon(grips[2].x, bly),        frame.toCanon(grips[2].x, bly - len),
            frame.toCanon(brx, bry),               frame.toCanon(brx - len, bry),
            frame.toCanon(brx, bry),               frame.toCanon(brx, bry - len),
        };
        const bool fovHot = (hot == ui::Handle::Fov);
        strokeLines(segs, 16, fovHot ? kInkHot : kInkLight, fovHot ? 2.0f : 1.2f);
    }

#if defined(_WIN32)
    if (glPopAttribFn) glPopAttribFn();
#else
    glPopAttrib();
#endif
#endif
}

// ===========================================================================
//  Shared action dispatcher for V2 and V1
// ===========================================================================

OfxStatus dispatch(const char* action, const void* handle, OfxPropertySetHandle inArgs, bool isV2) noexcept {
    try {
        OfxInteractHandle interact = static_cast<OfxInteractHandle>(const_cast<void*>(handle));

        if (isAction(action, kOfxActionDescribeInteract)) {
            return kOfxStatOK;
        }

        if (isAction(action, kOfxActionCreateInstanceInteract)) {
            OfxPropertySetHandle props = interactProps(interact);
            if (!props) {
                return kOfxStatErrBadHandle;
            }
            auto* state = new (std::nothrow) InteractState();
            if (!state) {
                return kOfxStatErrMemory;
            }
            if (!setPointer(props, kOfxPropInstanceData, state)) {
                delete state;
                return kOfxStatFailed;
            }
            // Slave redraws to every camera parameter (and Output mode on
            // OpenOSV Source) so Inspector slider drags update the overlay.
            const char* const slaved[] = {
                cam::kPan,      cam::kTilt, cam::kRoll,       cam::kDjiFov,          cam::kCorrection,
                cam::kZoom,     cam::kFov,  cam::kDistortion, cam::kLens,            cam::kOutputResolution,
            };
            int idx = 0;
            for (const char* name : slaved) {
                (void)setString(props, kOfxInteractPropSlaveToParam, name, idx++);
            }
            if (OfxImageEffectHandle eff = effectOf(interact, inArgs)) {
                if (OfxParamSetHandle ps = effectParams(eff); ps && paramHandle(ps, source::kOutput) != nullptr) {
                    (void)setString(props, kOfxInteractPropSlaveToParam, source::kOutput, idx++);
                }
            }
            return kOfxStatOK;
        }

        if (isAction(action, kOfxActionDestroyInstanceInteract)) {
            InteractState* state = stateOf(interact);
            if (OfxPropertySetHandle props = interactProps(interact)) {
                (void)setPointer(props, kOfxPropInstanceData, nullptr);
            }
            if (state) {
                closeEditGroup(*state);
                delete state;
            }
            return kOfxStatOK;
        }

        InteractState* state = stateOf(interact);
        OfxImageEffectHandle effect = effectOf(interact, inArgs);
        OfxParamSetHandle params = effectParams(effect);
        const OfxTime time = getDouble(inArgs, kOfxPropTime, 0, 0.0);

        if (isAction(action, kOfxInteractActionDraw)) {
            if (!effect || !params || !overlayActive(params, time)) {
                return kOfxStatOK;
            }
            const CanonicalFrame frame = canonicalFrameFor(effect, time);
            const ui::Layout layout = layoutFor(effect, params, time, frame);
            if (!layout.valid) {
                return kOfxStatOK;
            }
            const ui::CameraValues hostValues = readCameraValues(params, time);
            const ui::CameraValues shown =
                (state && state->hasLive)
                    ? ui::mergeLiveReadout(hostValues, state->liveValues, state->liveTouched)
                    : hostValues;
            const ui::Handle hot = state ? (state->drag.active ? state->drag.handle : state->hot) : ui::Handle::None;
            double ps[2] = {1.0, 1.0};
            if (!getDoubles(inArgs, kOfxInteractPropPixelScale, ps, 2) || !(ps[0] > 0.0) || !(ps[1] > 0.0)) {
                ps[0] = ps[1] = 1.0;
            }
            OfxDrawContextHandle drawCtx =
                static_cast<OfxDrawContextHandle>(getPointer(inArgs, kOfxInteractPropDrawContext));
            const OfxDrawSuiteV1* ds = suites().draw;
            if (ds && drawCtx) {
                drawWithDrawSuite(ds, drawCtx, frame, layout, shown, hot, ps[0], ps[1]);
                return kOfxStatOK;
            }
            if (!isV2) {
                drawWithOpenGL(frame, layout, hot, ps[0], ps[1]);
            }
            return kOfxStatOK;
        }

        if (isAction(action, kOfxInteractActionPenDown)) {
            if (!state || !effect || !params || !overlayActive(params, time)) {
                return kOfxStatReplyDefault;
            }
            double pen[2] = {0.0, 0.0};
            if (!getDoubles(inArgs, kOfxInteractPropPenPosition, pen, 2)) {
                return kOfxStatReplyDefault;
            }
            const CanonicalFrame frame = canonicalFrameFor(effect, time);
            rf::ViewSetup view;
            const ui::Layout layout = layoutFor(effect, params, time, frame, &view);
            if (!layout.valid) {
                return kOfxStatReplyDefault;
            }
            const ui::PointF where = frame.toFrame(pen[0], pen[1]);
            const ui::Handle hitHandle = ui::hitTest(layout, where);
            if (hitHandle == ui::Handle::None) {
                return kOfxStatReplyDefault;
            }

            const std::uint32_t mods = currentModifiers(*state);
            ui::DragState drag;
            drag.active = true;
            drag.handle = hitHandle;
            drag.anchor = where;
            drag.last = where;
            drag.layout = layout;
            drag.geometry = ui::FrameGeometry{frame.originX, frame.originY, frame.width, frame.height, true};
            drag.start = readCameraValues(params, time);
            drag.sensitivity = ui::kPanTiltSensitivity;
            drag.mode = ui::resolveDragMode(hitHandle, mods);
            drag.axisLocked = false;
            if (hitHandle == ui::Handle::PanTilt && view.valid) {
                drag.grab = ui::beginSphereGrab(view.params.projection, view.params.focalPx, view.params.eyeOffset,
                                                view.params.tanHalfH, view.params.tanHalfV, layout, drag.start, where);
            }
            drag.startRollAngleDeg = 0.0;
            if (hitHandle == ui::Handle::Roll) {
                const double dx = where.x - layout.centre.x;
                const double dy = where.y - layout.centre.y;
                drag.startRollAngleDeg = (dx == 0.0 && dy == 0.0) ? 0.0 : std::atan2(dy, dx) * kRadToDeg;
            }

            state->drag = drag;
            state->hot = hitHandle;
            state->hasLive = true;
            state->liveValues = drag.start;
            state->liveTouched = ui::kChangedNone;
            openEditGroup(*state, params);
            interactRedraw(interact);
            return kOfxStatOK;
        }

        if (isAction(action, kOfxInteractActionPenMotion)) {
            if (!state || !effect || !params || !overlayActive(params, time)) {
                return kOfxStatReplyDefault;
            }
            double pen[2] = {0.0, 0.0};
            if (!getDoubles(inArgs, kOfxInteractPropPenPosition, pen, 2)) {
                return kOfxStatReplyDefault;
            }
            if (!state->drag.active) {
                const CanonicalFrame frame = canonicalFrameFor(effect, time);
                const ui::Layout layout = layoutFor(effect, params, time, frame);
                const ui::Handle hovered = layout.valid ? ui::hitTest(layout, frame.toFrame(pen[0], pen[1]))
                                                        : ui::Handle::None;
                if (hovered != state->hot) {
                    state->hot = hovered;
                    interactRedraw(interact);
                }
                return kOfxStatReplyDefault;
            }

            // Reconstruct the frame transform pinned at PenDown so a repaint
            // mid-drag never shifts the anchor.
            const CanonicalFrame pinned{
                state->drag.geometry.originX,
                state->drag.geometry.originY,
                state->drag.geometry.width,
                state->drag.geometry.height,
                state->drag.geometry.valid,
            };
            const ui::PointF where = pinned.toFrame(pen[0], pen[1]);
            const std::uint32_t mods = currentModifiers(*state);
            const ui::CameraValues updated = ui::applyDrag(state->drag, where, mods);
            const std::uint32_t changed = ui::changedFieldsFor(state->drag.mode, state->drag.start.dji);
            const double aspect = (state->drag.layout.valid && state->drag.layout.viewport.h > 0.0)
                                      ? (state->drag.layout.viewport.w / state->drag.layout.viewport.h)
                                      : 0.0;
            commitDragValues(params, updated, changed, aspect, time);
            state->hasLive = true;
            state->liveValues = updated;
            state->liveTouched |= changed;
            interactRedraw(interact);
            return kOfxStatOK;
        }

        if (isAction(action, kOfxInteractActionPenUp)) {
            if (!state || !state->drag.active) {
                return kOfxStatReplyDefault;
            }
            // Apply final pointer position if supplied on PenUp.
            double pen[2] = {0.0, 0.0};
            if (params && getDoubles(inArgs, kOfxInteractPropPenPosition, pen, 2) && state->drag.geometry.valid) {
                const CanonicalFrame pinned{
                    state->drag.geometry.originX,
                    state->drag.geometry.originY,
                    state->drag.geometry.width,
                    state->drag.geometry.height,
                    true,
                };
                const ui::PointF where = pinned.toFrame(pen[0], pen[1]);
                const ui::CameraValues updated = ui::applyDrag(state->drag, where, currentModifiers(*state));
                const std::uint32_t changed = ui::changedFieldsFor(state->drag.mode, state->drag.start.dji);
                const double aspect = (state->drag.layout.valid && state->drag.layout.viewport.h > 0.0)
                                          ? (state->drag.layout.viewport.w / state->drag.layout.viewport.h)
                                          : 0.0;
                commitDragValues(params, updated, changed, aspect, time);
            }
            state->drag = ui::DragState{};
            state->hasLive = false;
            state->liveTouched = ui::kChangedNone;
            closeEditGroup(*state);
            interactRedraw(interact);
            return kOfxStatOK;
        }

        if (isAction(action, kOfxInteractActionLoseFocus)) {
            if (state) {
                state->drag = ui::DragState{};
                state->hot = ui::Handle::None;
                state->keyMods = ui::kModNone;
                state->hasLive = false;
                state->liveTouched = ui::kChangedNone;
                closeEditGroup(*state);
            }
            return kOfxStatOK;
        }

        if (isAction(action, kOfxInteractActionGainFocus)) {
            return kOfxStatOK;
        }

        if (isAction(action, kOfxInteractActionKeyDown)) {
            if (state) {
                const std::uint32_t bit = modifierBitForKeySym(getInt(inArgs, kOfxPropKeySym, 0, 0));
                if (bit != ui::kModNone) {
                    state->keyMods |= bit;
                }
            }
            return kOfxStatReplyDefault;
        }

        if (isAction(action, kOfxInteractActionKeyUp)) {
            if (state) {
                const std::uint32_t bit = modifierBitForKeySym(getInt(inArgs, kOfxPropKeySym, 0, 0));
                if (bit != ui::kModNone) {
                    state->keyMods &= ~bit;
                }
            }
            return kOfxStatReplyDefault;
        }

        return kOfxStatReplyDefault;
    } catch (...) {
        PluginLog::error("ofx interact: exception in action '{}'", action ? action : "?");
        return kOfxStatFailed;
    }
}

}  // namespace

OfxStatus mainEntryV2(const char* action, const void* handle, OfxPropertySetHandle inArgs,
                      OfxPropertySetHandle /*outArgs*/) noexcept {
    return dispatch(action, handle, inArgs, /*isV2=*/true);
}

OfxStatus mainEntryV1(const char* action, const void* handle, OfxPropertySetHandle inArgs,
                      OfxPropertySetHandle /*outArgs*/) noexcept {
    return dispatch(action, handle, inArgs, /*isV2=*/false);
}

}  // namespace osv::ofx::interact
