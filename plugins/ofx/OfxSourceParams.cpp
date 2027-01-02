// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// OfxSourceParams.cpp - the OpenOSV Source generator's stitching and colour
// controls (OfxSourceParams.h): the list every host shares, plus Output
// Levels under VEGAS Pro.

#include "OfxSourceParams.h"

#include "PluginLog.h"

#include <string_view>

namespace osv::ofx::source_params {

using osv::premiere::PluginLog;
using osv::premiere::sourcesettings::ControlValues;

namespace {

/// A stitching setting is a property of the recording, not of a moment in
/// it: none of these controls keyframes (the Premiere effect marks every one
/// PF_ParamFlag_CANNOT_TIME_VARY for the same reason).
constexpr bool kStatic = false;

/// A slider in the Source Settings effect's own units.
[[nodiscard]] DoubleRange slider(double min, double max, double value, int digits, double increment) noexcept {
    DoubleRange r;
    r.min = min;
    r.max = max;
    r.displayMin = min;
    r.displayMax = max;
    r.value = value;
    r.digits = digits;
    r.increment = increment;
    return r;
}

}  // namespace

// ===========================================================================
//  describe
// ===========================================================================

void describe(OfxParamSetHandle set, HostProfile profile) noexcept {
    if (!set) {
        return;
    }

    // ---- Colour ---------------------------------------------------------------
    defineGroup(set, kColourGroup, {"Colour", nullptr, nullptr, true}, true);
    defineChoice(set, kColorOutput,
                 {"Colour Output",
                  "What the stitched picture is encoded as. Rec. 709 suits a default Resolve timeline; pick PQ or HLG "
                  "for HDR, or D-Log M to grade from the camera's log with your own LUT.",
                  kColourGroup, kStatic},
                 OSV_SS_COLOR_ITEMS, kColorOutputDefault0);
    // VEGAS only: the levels the finished pixels are packed in, right under
    // the encoding it qualifies.  VEGAS never level-converts a generator's
    // output, and no OpenFX property says which levels the project uses, so
    // the choice is the user's - or the VEGAS extension's, which reads the
    // project's pixel format and sets it by name.
    if (profile == HostProfile::Vegas) {
        defineChoice(set, kOutputLevels,
                     {"Output Levels",
                      "Studio RGB for 8-bit and 32-bit video-levels projects, Full range for 32-bit full-range "
                      "projects. VEGAS never converts a generator's levels, so pick the one your project uses.",
                      kColourGroup, kStatic},
                     kOutputLevelsItems, kOutputLevelsDefault0);
    }
    // [WP-HDRTONE] How D-Log M becomes PQ / HLG display light, right under
    // the output it shapes (under Output Levels in VEGAS), with the hint
    // Premiere's panel cannot show.
    defineChoice(set, kHdrTone, {OSV_SS_HDR_TONE_NAME, OSV_SS_HDR_TONE_HINT, kColourGroup, kStatic},
                 OSV_SS_HDR_TONE_ITEMS, OSV_SS_HDR_TONE_DEFAULT - 1);
    defineChoice(set, kLook,
                 {"Look (Rec. 709 only)",
                  "DJI renders D-Log M the way DJI Studio does. OpenOSV standard is the neutral HLG-in-709 rendering.",
                  kColourGroup, kStatic},
                 OSV_SS_LOOK_ITEMS, OSV_SS_LOOK_DEFAULT - 1);
    defineChoice(set, kHdrPeak,
                 {"HDR Peak (PQ only)",
                  "The display peak PQ highlights roll off into. Mid-tones and faces stay put.", kColourGroup,
                  kStatic},
                 OSV_SS_HDR_PEAK_ITEMS, OSV_SS_HDR_PEAK_DEFAULT - 1);
    defineChoice(set, kStabilization,
                 {"Stabilisation",
                  "From the camera's own gyro. Smooth + Horizon Lock is DJI's RockSteady with Horizon Leveling.",
                  kColourGroup, kStatic},
                 OSV_SS_STAB_ITEMS, OSV_SS_STAB_DEFAULT - 1);

    // ---- Stitching (collapsed: the defaults are the recommended stitch) -----
    defineGroup(set, kStitchGroup, {"Stitching", nullptr, nullptr, true}, false);
    defineBool(set, kSeamSearch,
               {"Seam Search", "Finds the stitch distance that lines the two lenses up, per stretch of frames.",
                kStitchGroup, kStatic},
               OSV_SS_SEAM_SEARCH_DEFAULT != 0);
    defineBool(set, kGainMatch,
               {"Exposure Match", "Evens the two lenses' brightness across the seam.", kStitchGroup, kStatic},
               OSV_SS_GAIN_MATCH_DEFAULT != 0);
    defineChoice(set, kCalibration,
                 {"Calibration",
                  "Which lens calibration to stitch with. Auto follows what the camera recorded.", kStitchGroup,
                  kStatic},
                 OSV_SS_CALIB_ITEMS, OSV_SS_CALIB_DEFAULT - 1);
    defineBool(set, kFlareRemoval,
               {"Sun Ghost Removal", "Removes the lens ghosts a low sun leaves near the seam.", kStitchGroup, kStatic},
               OSV_SS_FLARE_REMOVAL_DEFAULT != 0);
    defineChoice(set, kSkySeamFix,
                 {"Sky Seam Fix",
                  "Rim only ends each lens where it stops being trustworthy. Rim and colour also evens colour "
                  "across the overlap.",
                  kStitchGroup, kStatic},
                 OSV_SS_PHOTO_SEAM_ITEMS, OSV_SS_PHOTO_SEAM_DEFAULT - 1);
    defineDouble(set, kSkySeamStrength,
                 {"Sky Seam Strength", "How much of the colour correction is applied, in percent.", kStitchGroup,
                  kStatic},
                 slider(OSV_SS_PHOTO_STRENGTH_MIN, OSV_SS_PHOTO_STRENGTH_MAX, OSV_SS_PHOTO_STRENGTH_DEFAULT, 0, 1.0));
    defineDouble(set, kSeamEdgeInset,
                 {"Seam Edge Inset", "How far inside each lens's edge the blend ends, in degrees.", kStitchGroup,
                  kStatic},
                 slider(OSV_SS_SEAM_INSET_MIN, OSV_SS_SEAM_INSET_MAX, OSV_SS_SEAM_INSET_DEFAULT, 1, 0.1));
    defineDouble(set, kSeamBlend,
                 {"Seam Blend", "The feather where the two lenses agree, in degrees.", kStitchGroup, kStatic},
                 slider(OSV_SS_SEAM_BLEND_MIN, OSV_SS_SEAM_BLEND_MAX, OSV_SS_SEAM_BLEND_DEFAULT, 2, 0.05));
    defineDouble(set, kParallaxBlend,
                 {"Parallax Blend", "The feather where they disagree, in degrees. 0 is a hard cut.", kStitchGroup,
                  kStatic},
                 slider(OSV_SS_PARALLAX_BLEND_MIN, OSV_SS_PARALLAX_BLEND_MAX, OSV_SS_PARALLAX_BLEND_DEFAULT, 2, 0.05));
    defineDouble(set, kSeamSmoothing,
                 {"Seam Smoothing", "Blends colour across this half width while detail still switches at the seam.",
                  kStitchGroup, kStatic},
                 slider(OSV_SS_SEAM_SMOOTHING_MIN, OSV_SS_SEAM_SMOOTHING_MAX, OSV_SS_SEAM_SMOOTHING_DEFAULT, 2, 0.05));
    defineDouble(set, kNearOffset,
                 {"Near Offset", "Nudges near content along the seam, in degrees.", kStitchGroup, kStatic},
                 slider(OSV_SS_SEAM_OFFSET_MIN, OSV_SS_SEAM_OFFSET_MAX, OSV_SS_SEAM_OFFSET_DEFAULT, 2, 0.01));
    defineDouble(set, kFarOffset,
                 {"Far Offset", "Nudges far content along the seam, in degrees.", kStitchGroup, kStatic},
                 slider(OSV_SS_SEAM_OFFSET_MIN, OSV_SS_SEAM_OFFSET_MAX, OSV_SS_SEAM_OFFSET_DEFAULT, 2, 0.01));
    defineChoice(set, kLensShading,
                 {"Lens Shading", "Takes out the dark ring a lens facing the sun leaves on the sky seam.", kStitchGroup,
                  kStatic},
                 OSV_SS_LENS_SHADING_ITEMS, OSV_SS_LENS_SHADING_DEFAULT - 1);
    defineDouble(set, kShadingStrength,
                 {"Shading Strength", "How much of the measured shading correction is applied, in percent.",
                  kStitchGroup, kStatic},
                 slider(OSV_SS_SHADING_STRENGTH_MIN, OSV_SS_SHADING_STRENGTH_MAX, OSV_SS_SHADING_STRENGTH_DEFAULT, 0,
                        1.0));
    defineChoice(set, kParallaxGrid,
                 {"Parallax Grid",
                  "Steady holds the seam still for a rigid mount. Follows scene re-measures it for handheld shots.",
                  kStitchGroup, kStatic},
                 OSV_SS_PARALLAX_GRID_ITEMS, OSV_SS_PARALLAX_GRID_DEFAULT - 1);
    defineChoice(set, kLensAlignment,
                 {"Lens Alignment", "Fits the small rotation between the two lenses once per clip.", kStitchGroup,
                  kStatic},
                 OSV_SS_LENS_ALIGN_ITEMS, OSV_SS_LENS_ALIGN_DEFAULT - 1);
    // Scene Light and Lens Focal: the same items and hints as the Source
    // Settings effect and the importer's dialog (SourceSettingsParams.h).
    defineChoice(set, kSceneLight, {"Scene Light", OSV_SS_SCENE_LIGHT_HINT, kStitchGroup, kStatic},
                 OSV_SS_SCENE_LIGHT_ITEMS, OSV_SS_SCENE_LIGHT_DEFAULT - 1);
    defineChoice(set, kLensFocal, {"Lens Focal", OSV_SS_LENS_FOCAL_HINT, kStitchGroup, kStatic},
                 OSV_SS_LENS_FOCAL_ITEMS, OSV_SS_LENS_FOCAL_DEFAULT - 1);
    // Hide Mount: the same items and hint as the Source Settings effect and
    // the importer's dialog.  Last in the Stitching group, where a car or
    // helmet user looking for the seam's fix finds it next to the other
    // per-clip stitch choices.
    defineChoice(set, kHideMount, {"Hide Mount", OSV_SS_HIDE_MOUNT_HINT, kStitchGroup, kStatic},
                 OSV_SS_HIDE_MOUNT_ITEMS, OSV_SS_HIDE_MOUNT_DEFAULT - 1);

    // ---- Advanced (collapsed) ---------------------------------------------------
    defineGroup(set, kAdvancedGroup, {"Advanced", nullptr, nullptr, true}, false);
    defineChoice(set, kDlogmCurve,
                 {"D-Log M Curve", "The D-Log M decoding curve. Pick the camera that shot the clip.", kAdvancedGroup,
                  kStatic},
                 OSV_SS_FIT_ITEMS, OSV_SS_FIT_DEFAULT - 1);
    DoubleRange exposure;
    exposure.min = OSV_SS_EXPOSURE_VALID_MIN;
    exposure.max = OSV_SS_EXPOSURE_VALID_MAX;
    exposure.displayMin = OSV_SS_EXPOSURE_SLIDER_MIN;
    exposure.displayMax = OSV_SS_EXPOSURE_SLIDER_MAX;
    exposure.value = OSV_SS_EXPOSURE_DEFAULT;
    exposure.digits = 2;
    exposure.increment = 0.05;
    defineDouble(set, kExposure,
                 {"Exposure", "Shifts exposure before the output transform, in stops.", kAdvancedGroup, kStatic},
                 exposure);
    // Auto walks HostContext's order, and that order starts with the
    // platform's own GPU API - which is also what OSV_SS_DEVICE_ITEMS lists.
    // The hint has to name the same one: a Mac has no CUDA to pick.
#if defined(__APPLE__)
    constexpr const char* kRenderDeviceHint = "Where the stitch runs. Auto picks Metal, then OpenCL, then the CPU.";
#else
    constexpr const char* kRenderDeviceHint = "Where the stitch runs. Auto picks CUDA, then OpenCL, then the CPU.";
#endif
    defineChoice(set, kRenderDevice, {"Render Device", kRenderDeviceHint, kAdvancedGroup, kStatic},
                 OSV_SS_DEVICE_ITEMS, OSV_SS_DEVICE_DEFAULT - 1);
    // Premiere's "Output Size": the stitched sphere's size.  In Reframed
    // view mode it is the sphere the camera samples; a 360 equirect output
    // is always rendered straight at the timeline's size instead.
    defineChoice(set, kSphereSize,
                 {"Sphere Size",
                  "The stitched sphere the camera looks into. Native keeps every pixel the camera recorded; smaller "
                  "is faster.",
                  kAdvancedGroup, kStatic},
                 OSV_SS_SIZE_ITEMS, OSV_SS_SIZE_DEFAULT - 1);
    // VEGAS only: let Draft / Preview playback stitch the camera's .LRF
    // proxy.  VEGAS's Preview window plays at Preview quality by default and
    // a file render uses Good or Best, so the switch costs a final render
    // nothing; it is here for the user who wants the .OSV while cutting too.
    if (profile == HostProfile::Vegas) {
        defineBool(set, kPlaybackProxy,
                   {"Playback Proxy",
                    "At Draft and Preview quality, plays the .LRF the camera recorded beside the .OSV: smooth on "
                    "any machine. Good and Best always stitch the .OSV.",
                    kAdvancedGroup, kStatic},
                   kPlaybackProxyDefault);
    }
}

// ===========================================================================
//  read
// ===========================================================================

ControlValues read(OfxParamSetHandle set, OfxTime time) noexcept {
    ControlValues c;
    // Every popup is read 0-based and stored 1-based, the numbering
    // prefsFromControls() validates against; a missing control keeps the
    // ControlValues default (the Source Settings effect's), except Colour
    // Output, whose OpenFX default differs on purpose (see the header).
    const auto popup = [&](const char* name, int default1) noexcept { return intAt(set, name, time, default1 - 1) + 1; };
    const auto boolean = [&](const char* name, bool fallback) noexcept {
        return intAt(set, name, time, fallback ? 1 : 0) != 0;
    };

    c.colorOutput = popup(kColorOutput, kColorOutputDefault0 + 1);
    c.hdrTone = popup(kHdrTone, c.hdrTone);  // [WP-HDRTONE]
    c.rec709Look = popup(kLook, c.rec709Look);
    c.hdrPeak = popup(kHdrPeak, c.hdrPeak);
    c.stabilization = popup(kStabilization, c.stabilization);

    c.seamSearch = boolean(kSeamSearch, c.seamSearch);
    c.gainMatch = boolean(kGainMatch, c.gainMatch);
    c.calibration = popup(kCalibration, c.calibration);
    c.flareRemoval = boolean(kFlareRemoval, c.flareRemoval);
    c.photoSeam = popup(kSkySeamFix, c.photoSeam);
    c.photoStrengthPercent = doubleAt(set, kSkySeamStrength, time, c.photoStrengthPercent);
    c.seamInsetDeg = doubleAt(set, kSeamEdgeInset, time, c.seamInsetDeg);
    c.seamBlendDeg = doubleAt(set, kSeamBlend, time, c.seamBlendDeg);
    c.parallaxBlendDeg = doubleAt(set, kParallaxBlend, time, c.parallaxBlendDeg);
    c.seamSmoothingDeg = doubleAt(set, kSeamSmoothing, time, c.seamSmoothingDeg);
    c.nearOffsetDeg = doubleAt(set, kNearOffset, time, c.nearOffsetDeg);
    c.farOffsetDeg = doubleAt(set, kFarOffset, time, c.farOffsetDeg);
    c.lensShading = popup(kLensShading, c.lensShading);
    c.shadingStrengthPercent = doubleAt(set, kShadingStrength, time, c.shadingStrengthPercent);
    c.parallaxGrid = popup(kParallaxGrid, c.parallaxGrid);
    c.lensAlign = popup(kLensAlignment, c.lensAlign);
    c.sceneLight = popup(kSceneLight, c.sceneLight);
    c.lensFocal = popup(kLensFocal, c.lensFocal);
    // A project saved before the control existed has no value for it: the
    // host answers with the default (On), the mask the clip always had.
    c.hideMount = popup(kHideMount, c.hideMount);

    c.dlogmFit = popup(kDlogmCurve, c.dlogmFit);
    c.exposureStops = doubleAt(set, kExposure, time, c.exposureStops);
    c.renderDevice = popup(kRenderDevice, c.renderDevice);
    c.outputSize = popup(kSphereSize, c.outputSize);
    // "Program Monitor Colour" steers Premiere's direct GPU path, which has
    // no OpenFX counterpart; it keeps its default.
    return c;
}

OutputLevels outputLevelsAt(OfxParamSetHandle set, OfxTime time, HostProfile profile) noexcept {
    // Outside VEGAS there is no control, and the output is what it always
    // was: full range.
    if (profile != HostProfile::Vegas) {
        return OutputLevels::Full;
    }
    // The control is static, but a keyframe-capable host still answers per
    // time; anything but a known item keeps the documented default.
    const int item = intAt(set, kOutputLevels, time, kOutputLevelsDefault0);
    if (item == static_cast<int>(OutputLevels::Full)) {
        return OutputLevels::Full;
    }
    if (item == static_cast<int>(OutputLevels::Studio)) {
        return OutputLevels::Studio;
    }
    PluginLog::oncef("ofx/source/levels-item", PluginLog::Level::Warn,
                     "ofx source: Output Levels reads {}, not an item; using Studio RGB", item);
    return static_cast<OutputLevels>(kOutputLevelsDefault0);
}

bool playbackProxyAt(OfxParamSetHandle set, OfxTime time, HostProfile profile) noexcept {
    // Outside VEGAS there is no control and no playback frame to serve from
    // a proxy: the file the user chose is the file that renders.
    if (profile != HostProfile::Vegas) {
        return false;
    }
    // A checkbox reads as an int; a host that cannot answer keeps the
    // documented default.
    return intAt(set, kPlaybackProxy, time, kPlaybackProxyDefault ? 1 : 0) != 0;
}

bool owns(const char* name) noexcept {
    if (!name) {
        return false;
    }
    const std::string_view n(name);
    if (n == kOutputLevels || n == kPlaybackProxy) {
        return true;  // VEGAS only, but ours wherever they exist
    }
    for (const char* p : kAllParams) {
        if (n == p) {
            return true;
        }
    }
    return false;
}

}  // namespace osv::ofx::source_params
