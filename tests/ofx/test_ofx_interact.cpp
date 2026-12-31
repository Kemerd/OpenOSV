// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// test_ofx_interact.cpp - DJI Studio-style OpenFX viewer overlay interact
// tests for BOTH OpenOSV 360 Reframe and OpenOSV Source.

#include "OfxTestSupport.h"

#include "OfxCamera.h"
#include "OfxSource.h"

#include "ofxKeySyms.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace osv::ofxtest;
namespace cam = osv::ofx::camera;
namespace src = osv::ofx::source;

namespace {

using InteractEntry = OfxStatus (*)(const char*, const void*, OfxPropertySetHandle, OfxPropertySetHandle);

/// Small RAII helper that creates and destroys a mock overlay interact on an
/// effect instance, driving it through the real entry point exported by
/// OpenOSV.ofx.
struct OverlaySession {
    InteractEntry entry = nullptr;
    Effect& effect;
    Interact interact;
    bool created = false;

    OverlaySession(PluginHarness& plugin, Effect& eff, const char* propName = kOfxImageEffectPluginPropOverlayInteractV2)
        : effect(eff) {
        entry = reinterpret_cast<InteractEntry>(plugin.descriptor.props.getPointer(propName));
        REQUIRE(entry != nullptr);
        interact.props.setPointer(kOfxPropEffectInstance, effect.handle());
        REQUIRE(entry(kOfxActionDescribeInteract, interact.handle(), nullptr, nullptr) == kOfxStatOK);
        REQUIRE(entry(kOfxActionCreateInstanceInteract, interact.handle(), nullptr, nullptr) == kOfxStatOK);
        created = true;
    }

    ~OverlaySession() {
        if (created && entry) {
            (void)entry(kOfxActionDestroyInstanceInteract, interact.handle(), nullptr, nullptr);
        }
    }

    PropertySet makeInArgs(double time) {
        PropertySet inArgs;
        inArgs.setPointer(kOfxPropEffectInstance, effect.handle());
        inArgs.setDouble(kOfxPropTime, time);
        inArgs.setDoubles(kOfxImageEffectPropRenderScale, {1.0, 1.0});
        inArgs.setDoubles(kOfxInteractPropPixelScale, {1.0, 1.0});
        return inArgs;
    }

    OfxStatus draw(DrawRecorder& rec, double time = 0.0) {
        PropertySet inArgs = makeInArgs(time);
        inArgs.setPointer(kOfxInteractPropDrawContext, rec.handle());
        return entry(kOfxInteractActionDraw, interact.handle(), inArgs.handle(), nullptr);
    }

    OfxStatus penDown(double x, double y, double time = 0.0) {
        PropertySet inArgs = makeInArgs(time);
        inArgs.setDoubles(kOfxInteractPropPenPosition, {x, y});
        inArgs.setDouble(kOfxInteractPropPenPressure, 1.0);
        return entry(kOfxInteractActionPenDown, interact.handle(), inArgs.handle(), nullptr);
    }

    OfxStatus penMotion(double x, double y, double time = 0.0) {
        PropertySet inArgs = makeInArgs(time);
        inArgs.setDoubles(kOfxInteractPropPenPosition, {x, y});
        inArgs.setDouble(kOfxInteractPropPenPressure, 1.0);
        return entry(kOfxInteractActionPenMotion, interact.handle(), inArgs.handle(), nullptr);
    }

    OfxStatus penUp(double x, double y, double time = 0.0) {
        PropertySet inArgs = makeInArgs(time);
        inArgs.setDoubles(kOfxInteractPropPenPosition, {x, y});
        inArgs.setDouble(kOfxInteractPropPenPressure, 0.0);
        return entry(kOfxInteractActionPenUp, interact.handle(), inArgs.handle(), nullptr);
    }

    OfxStatus keyDown(int keySym, double time = 0.0) {
        PropertySet inArgs = makeInArgs(time);
        inArgs.setInt(kOfxPropKeySym, keySym);
        return entry(kOfxInteractActionKeyDown, interact.handle(), inArgs.handle(), nullptr);
    }

    OfxStatus keyUp(int keySym, double time = 0.0) {
        PropertySet inArgs = makeInArgs(time);
        inArgs.setInt(kOfxPropKeySym, keySym);
        return entry(kOfxInteractActionKeyUp, interact.handle(), inArgs.handle(), nullptr);
    }
};

}  // namespace

TEST_CASE("both OpenFX effects advertise V2 and V1 overlay interacts outside VEGAS", "[ofx][interact]") {
    if (MockHost::instance().isVegas()) {
        SKIP("VEGAS does not use OpenFX viewer interacts");
    }
    Fixture& f = Fixture::get();
    REQUIRE(f.ready);

    CHECK(f.reframe.descriptor.props.getPointer(kOfxImageEffectPluginPropOverlayInteractV2) != nullptr);
    CHECK(f.reframe.descriptor.props.getPointer(kOfxImageEffectPluginPropOverlayInteractV1) != nullptr);
    CHECK(f.source.descriptor.props.getPointer(kOfxImageEffectPluginPropOverlayInteractV2) != nullptr);
    CHECK(f.source.descriptor.props.getPointer(kOfxImageEffectPluginPropOverlayInteractV1) != nullptr);
}

TEST_CASE("VEGAS descriptors omit viewer overlay interacts", "[ofx][.vegas][interact]") {
    if (!MockHost::instance().isVegas()) {
        SKIP("needs OSV_MOCK_OFX_PROFILE=vegas");
    }
    Fixture& f = Fixture::get();
    REQUIRE(f.ready);

    CHECK_FALSE(f.reframe.descriptor.props.has(kOfxImageEffectPluginPropOverlayInteractV2));
    CHECK_FALSE(f.reframe.descriptor.props.has(kOfxImageEffectPluginPropOverlayInteractV1));
    CHECK_FALSE(f.source.descriptor.props.has(kOfxImageEffectPluginPropOverlayInteractV2));
    CHECK_FALSE(f.source.descriptor.props.has(kOfxImageEffectPluginPropOverlayInteractV1));
}

TEST_CASE("OpenOSV 360 Reframe overlay draws HUD, drags Pan/Tilt like DJI Studio, rolls, and zooms",
          "[ofx][reframe][interact]") {
    if (MockHost::instance().isVegas()) {
        SKIP("VEGAS does not use OpenFX viewer interacts");
    }
    Fixture& f = Fixture::get();
    REQUIRE(f.ready);

    OfxStatus st = kOfxStatFailed;
    auto effect = f.reframe.createInstance(kOfxImageEffectContextFilter, 1920, 1080, 29.97, &st);
    REQUIRE(st == kOfxStatOK);

    OverlaySession overlay(f.reframe, *effect);

    // Slaved to camera params so Inspector edits redraw the overlay.
    const std::vector<std::string> slaved = overlay.interact.props.getStrings(kOfxInteractPropSlaveToParam);
    CHECK(std::find(slaved.begin(), slaved.end(), cam::kPan) != slaved.end());
    CHECK(std::find(slaved.begin(), slaved.end(), cam::kTilt) != slaved.end());
    CHECK(std::find(slaved.begin(), slaved.end(), cam::kRoll) != slaved.end());
    CHECK(std::find(slaved.begin(), slaved.end(), cam::kDjiFov) != slaved.end());

    // 1. Draw via OfxDrawSuiteV1 produces crosshair, roll arcs, corner grips, and HUD text.
    {
        DrawRecorder rec;
        REQUIRE(overlay.draw(rec) == kOfxStatOK);
        CHECK(rec.linePrimitives >= 4);   // crosshair + corner grips (shadow + ink)
        CHECK(rec.stripPrimitives >= 4);  // 2 roll arcs (shadow + ink)
        REQUIRE(rec.texts.size() >= 1);
        CHECK(rec.texts.back().find("Pan 0.0") != std::string::npos);
        CHECK(rec.texts.back().find("Zoom ") != std::string::npos);
    }

    // 2. DJI Studio grab-the-scene Pan & Tilt drag:
    //    - Drag RIGHT (+x) -> Pan INCREASES (scene follows cursor right).
    //    - Drag UP    (+y in OFX canonical) -> Tilt DECREASES (scene follows cursor up).
    {
        const double startPan = effect->params.find(cam::kPan)->d;
        const double startTilt = effect->params.find(cam::kTilt)->d;
        const double startRoll = effect->params.find(cam::kRoll)->d;
        const double startDjiFov = effect->params.find(cam::kDjiFov)->d;
        const int groupsBefore = effect->params.editGroups;

        REQUIRE(overlay.penDown(960.0, 540.0, 10.0) == kOfxStatOK);
        CHECK(effect->params.editDepth == 1);
        REQUIRE(overlay.penMotion(1160.0, 640.0, 10.0) == kOfxStatOK);
        REQUIRE(overlay.penUp(1160.0, 640.0, 10.0) == kOfxStatOK);

        CHECK(effect->params.editDepth == 0);
        CHECK(effect->params.editGroups == groupsBefore + 1);
        CHECK(effect->params.find(cam::kPan)->d > startPan + 5.0);
        CHECK(effect->params.find(cam::kTilt)->d < startTilt - 2.0);
        // Untouched controls stay untouched (no spurious keyframes).
        CHECK(effect->params.find(cam::kRoll)->d == Catch::Approx(startRoll));
        CHECK(effect->params.find(cam::kDjiFov)->d == Catch::Approx(startDjiFov));
    }

    // 3. Shift-constrained drag locks to one axis (horizontal -> Pan only).
    {
        const double panBefore = effect->params.find(cam::kPan)->d;
        const double tiltBefore = effect->params.find(cam::kTilt)->d;

        REQUIRE(overlay.keyDown(kOfxKey_Shift_L, 12.0) == kOfxStatReplyDefault);
        REQUIRE(overlay.penDown(960.0, 540.0, 12.0) == kOfxStatOK);
        REQUIRE(overlay.penMotion(820.0, 542.0, 12.0) == kOfxStatOK);
        REQUIRE(overlay.penUp(820.0, 542.0, 12.0) == kOfxStatOK);
        REQUIRE(overlay.keyUp(kOfxKey_Shift_L, 12.0) == kOfxStatReplyDefault);

        CHECK(effect->params.find(cam::kPan)->d < panBefore - 3.0);
        CHECK(effect->params.find(cam::kTilt)->d == Catch::Approx(tiltBefore));
    }

    // 4. Right-hand Roll arc drag (at radius = 0.5 * 1080 * 0.84 = 453.6 from centre (960, 540)).
    {
        const double panBefore = effect->params.find(cam::kPan)->d;
        const double rollBefore = effect->params.find(cam::kRoll)->d;
        const double r = 0.5 * 1080.0 * 0.84;

        REQUIRE(overlay.penDown(960.0 + r, 540.0, 15.0) == kOfxStatOK);
        // Move downward in canonical (clockwise on screen) along the right arc.
        REQUIRE(overlay.penMotion(960.0 + r * std::cos(-0.2), 540.0 + r * std::sin(-0.2), 15.0) == kOfxStatOK);
        REQUIRE(overlay.penUp(960.0 + r * std::cos(-0.2), 540.0 + r * std::sin(-0.2), 15.0) == kOfxStatOK);

        CHECK(std::fabs(effect->params.find(cam::kRoll)->d - rollBefore) > 5.0);
        CHECK(effect->params.find(cam::kPan)->d == Catch::Approx(panBefore));
    }

    // 5. Corner FOV grip drag (top-left corner in canonical is near (30, 1050)) updates DJI FOV + Zoom.
    {
        const double djiFovBefore = effect->params.find(cam::kDjiFov)->d;
        const double zoomBefore = effect->params.find(cam::kZoom)->d;
        const double panBefore = effect->params.find(cam::kPan)->d;

        REQUIRE(overlay.penDown(30.0, 1050.0, 20.0) == kOfxStatOK);
        // Drag downward (-y in OFX canonical -> +dy in ReframeUi) -> widens Zoom/FOV.
        REQUIRE(overlay.penMotion(30.0, 930.0, 20.0) == kOfxStatOK);
        REQUIRE(overlay.penUp(30.0, 930.0, 20.0) == kOfxStatOK);

        CHECK(effect->params.find(cam::kZoom)->d > zoomBefore + 5.0);
        CHECK(effect->params.find(cam::kDjiFov)->d != Catch::Approx(djiFovBefore));
        CHECK(effect->params.find(cam::kPan)->d == Catch::Approx(panBefore));
        CHECK(effect->params.find(cam::kPreset)->i == 0);  // flipped to Custom
    }

    // 6. Keyframed Pan records a keyframe at the current time rather than overwriting static value.
    {
        Param* pan = effect->params.find(cam::kPan);
        pan->dkeys[0.0] = 0.0;
        pan->dkeys[30.0] = 10.0;

        REQUIRE(overlay.penDown(960.0, 540.0, 15.0) == kOfxStatOK);
        REQUIRE(overlay.penMotion(1060.0, 540.0, 15.0) == kOfxStatOK);
        REQUIRE(overlay.penUp(1060.0, 540.0, 15.0) == kOfxStatOK);

        CHECK(pan->dkeys.count(15.0) == 1u);
        CHECK(pan->dkeys[15.0] > 5.0);
    }

    (void)f.reframe.destroyInstance(*effect);
}

TEST_CASE("OpenOSV Source overlay works in Reframed view and steps aside in 360 equirect",
          "[ofx][source][interact]") {
    if (MockHost::instance().isVegas()) {
        SKIP("VEGAS does not use OpenFX viewer interacts");
    }
    Fixture& f = Fixture::get();
    REQUIRE(f.ready);

    OfxStatus st = kOfxStatFailed;
    auto effect = f.source.createInstance(kOfxImageEffectContextGenerator, 1920, 1080, 29.97, &st);
    REQUIRE(st == kOfxStatOK);

    OverlaySession overlay(f.source, *effect);

    // Slaved to Output mode as well as camera params.
    const std::vector<std::string> slaved = overlay.interact.props.getStrings(kOfxInteractPropSlaveToParam);
    CHECK(std::find(slaved.begin(), slaved.end(), src::kOutput) != slaved.end());

    // 1. Default Output = Reframed view: draws HUD and drags Pan/Tilt.
    {
        DrawRecorder rec;
        REQUIRE(overlay.draw(rec) == kOfxStatOK);
        CHECK(rec.drawCalls > 0);
        CHECK(rec.texts.size() >= 1);

        const double panBefore = effect->params.find(cam::kPan)->d;
        REQUIRE(overlay.penDown(960.0, 540.0, 0.0) == kOfxStatOK);
        REQUIRE(overlay.penMotion(1120.0, 540.0, 0.0) == kOfxStatOK);
        REQUIRE(overlay.penUp(1120.0, 540.0, 0.0) == kOfxStatOK);
        CHECK(effect->params.find(cam::kPan)->d > panBefore + 5.0);
    }

    // 2. Output = 360 equirect: draws nothing and passes clicks back to the host.
    effect->params.find(src::kOutput)->i = src::kOutputEquirect;
    {
        DrawRecorder rec;
        REQUIRE(overlay.draw(rec) == kOfxStatOK);
        CHECK(rec.drawCalls == 0);
        CHECK(rec.texts.empty());

        const double panBefore = effect->params.find(cam::kPan)->d;
        CHECK(overlay.penDown(960.0, 540.0, 0.0) == kOfxStatReplyDefault);
        CHECK(effect->params.find(cam::kPan)->d == Catch::Approx(panBefore));
    }

    (void)f.source.destroyInstance(*effect);
}
