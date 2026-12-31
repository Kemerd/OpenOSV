// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// OfxInteract.h - DJI Studio-style interactive viewer overlay for both
// OpenOSV 360 Reframe and OpenOSV Source (when Output == Reframed view).
//
// Reuses the SDK-free interaction core in plugins/reframe/ReframeUi.h/.cpp
// so Pan/Tilt grab-the-scene drag, symmetric Roll arcs, corner FOV/Zoom grips,
// modifier shortcuts (Shift = axis lock, Ctrl = zoom, Alt = roll) and live
// HUD readout match Premiere Pro and DJI Studio frame for frame.
//
// Supports both OpenFX 1.5 OverlayInteractV2 (OfxDrawSuiteV1, host- and GPU-
// API-independent) and OverlayInteractV1 (dynamic OpenGL 1.1 fallback when a
// host does not expose OfxDrawSuiteV1).
#pragma once

#include "OfxHost.h"

namespace osv::ofx::interact {

/// OpenFX 1.5 OverlayInteractV2 entry point (draws via OfxDrawSuiteV1).
OfxStatus mainEntryV2(const char* action, const void* handle, OfxPropertySetHandle inArgs,
                      OfxPropertySetHandle outArgs) noexcept;

/// OpenFX OverlayInteractV1 entry point (uses OfxDrawSuiteV1 if a draw context
/// is provided, otherwise falls back to lightweight OpenGL 1.1 calls).
OfxStatus mainEntryV1(const char* action, const void* handle, OfxPropertySetHandle inArgs,
                      OfxPropertySetHandle outArgs) noexcept;

}  // namespace osv::ofx::interact
