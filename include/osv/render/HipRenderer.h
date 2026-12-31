// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// HipRenderer: executes osv_kernel.h on an AMD GPU natively through the HIP
// runtime (ROCm / AMD HIP SDK).  Input planes are uploaded into pitched device
// buffers (or used in place when already on the device), and the float RGBA
// result is read back through pinned host memory.
//
// Numerical policy: compiled with -ffp-contract=off and -fno-fast-math so the
// result matches the CPU reference renderer to a few ulp.
#pragma once

#include "osv/render/Renderer.h"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace osv::render {

class HipRenderer final : public IRenderer {
public:
    ~HipRenderer() override;

    /// Create a renderer on HIP device `deviceIndex`.  Fails with Gpu when no
    /// usable AMD HIP device exists (the reason is in the error message).
    static Result<std::unique_ptr<HipRenderer>> create(int deviceIndex = 0);

    /// Create a renderer matching an explicit index ("0", "1", ...) or
    /// case-insensitive name/arch substring (e.g. "6700", "gfx1032").
    static Result<std::unique_ptr<HipRenderer>> create(std::string_view deviceSelector);

    /// Set the process-wide preferred HIP device selector (from `--gpu`).
    /// Empty or "auto" clears the override so `OSV_HIP_DEVICE` or automatic
    /// discrete-GPU selection is used.
    static void setPreferredDevice(std::string deviceSelector);

    /// Currently configured preferred HIP device selector.
    [[nodiscard]] static std::string preferredDevice();

    /// Resolve a selector ("auto", ordinal, or name/arch substring) to a valid
    /// HIP device ordinal, or return an error listing available HIP devices.
    static Result<int> resolveDeviceSelector(std::string_view deviceSelector);

    /// True when at least one HIP device is present and the ROCm / AMD driver
    /// is usable.  `reason` (may be null) receives a short explanation when false.
    static bool available(std::string* reason);

    /// Number of HIP devices (0 when the runtime cannot initialise).
    static int deviceCount();

    /// Preferred HIP device ordinal: honours `setPreferredDevice()` and
    /// `OSV_HIP_DEVICE`, otherwise favours discrete (non-integrated) GPUs
    /// and largest VRAM so hybrid laptops pick the dGPU over an APU iGPU.
    static int preferredDeviceIndex();

    /// Human readable name of a device ("AMD Radeon RX 6700S (gfx1032)").
    static std::string deviceName(int deviceIndex);

    Result<ImageRGBAf> render(const RenderJob& job) override;
    /// Reuses `out`'s allocation across same-sized frames (IRenderer::renderInto).
    Status renderInto(const RenderJob& job, ImageRGBAf& out) override;
    [[nodiscard]] bool supportsRgb48() const noexcept override { return true; }
    Status renderIntoRgb48(const RenderJob& job, Rgb48Buffer& outRgb48) override;
    [[nodiscard]] bool supportsP010() const noexcept override { return true; }
    Status renderIntoP010(const RenderJob& job, Rgb48Buffer& outP010) override;
    [[nodiscard]] const char* name() const noexcept override { return "hip"; }

    /// Render and leave the result on the device.  Returns the float4 buffer
    /// (row pitch in bytes via `pitchBytes`); the memory belongs to the
    /// renderer and stays valid until the next render call or destruction.
    Result<void*> renderToDevice(const RenderJob& job, std::size_t* pitchBytes);

    /// HIP device ordinal this renderer runs on.
    [[nodiscard]] int deviceIndex() const noexcept;

private:
    HipRenderer();
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

/// Run the equirect reframe entry point (osvReframeEquirectPixel) on HIP
/// device `deviceIndex` for a host-resident source frame: uploads `pixels`
/// (src.h rows of src.pitchBytes bytes), launches the kernel and reads the
/// float RGBA result back.
Result<ImageRGBAf> hipReframeEquirect(int deviceIndex, const OsvReframeParams& params, const OsvRgbaSource& src,
                                      const void* pixels);

/// Build the seam smoothing's two-lens low band (SeamTools.h) from DEVICE
/// planes on the active HIP device, on `stream` (a hipStream_t, or null for
/// the default stream), WITHOUT synchronising.
[[nodiscard]] Status hipBuildSeamLowBand(const OsvRenderParams& params, const OsvPlane planes[2], float* dst,
                                         float* scratch, void* stream);

}  // namespace osv::render
