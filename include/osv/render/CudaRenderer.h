// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// CudaRenderer: executes osv_kernel.h on an NVIDIA GPU through the CUDA
// runtime.  Input planes are uploaded into pitched device buffers (or used in
// place when the decoder left them on the device), the parameter block travels
// by value as a __grid_constant__ kernel argument (no mutable global device
// state, so several renderers can coexist in one process), and the float RGBA
// result is read back through pinned host memory.
//
// Numerical policy: compiled with -fmad=false and without fast-math so the
// result matches the CPU reference renderer to a few ulp (see docs).
#pragma once

#include "osv/render/Renderer.h"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace osv::render {

class CudaRenderer final : public IRenderer {
public:
    ~CudaRenderer() override;

    /// Create a renderer on CUDA device `deviceIndex`.  Fails with Gpu when no
    /// usable device exists (the reason is in the error message).
    static Result<std::unique_ptr<CudaRenderer>> create(int deviceIndex = 0);

    /// Create a renderer matching an explicit index ("0", "1", ...) or
    /// case-insensitive name/arch substring (e.g. "4090", "rtx", "sm_89").
    static Result<std::unique_ptr<CudaRenderer>> create(std::string_view deviceSelector);

    /// Set the process-wide preferred CUDA device selector (from `--gpu`).
    /// Empty or "auto" clears the override so `OSV_CUDA_DEVICE` or automatic
    /// discrete/largest-VRAM selection is used.
    static void setPreferredDevice(std::string deviceSelector);

    /// Currently configured preferred CUDA device selector.
    [[nodiscard]] static std::string preferredDevice();

    /// Resolve a selector ("auto", ordinal, or name substring) to a valid
    /// CUDA device ordinal, or return an error listing available CUDA devices.
    static Result<int> resolveDeviceSelector(std::string_view deviceSelector);

    /// Preferred CUDA device ordinal: honours `setPreferredDevice()` and
    /// `OSV_CUDA_DEVICE`, otherwise favours discrete GPUs with largest VRAM.
    static int preferredDeviceIndex();

    /// True when at least one CUDA device with compute capability >= 5.0 is
    /// present and the driver is new enough for the runtime.  `reason` (may
    /// be null) receives a short explanation when false.
    static bool available(std::string* reason);

    /// Number of CUDA devices (0 when the runtime cannot initialise).
    static int deviceCount();

    /// Human readable name of a device ("NVIDIA GeForce RTX 5090 (sm_120)").
    static std::string deviceName(int deviceIndex);

    Result<ImageRGBAf> render(const RenderJob& job) override;
    /// Reuses `out`'s allocation across same-sized frames (IRenderer::renderInto).
    Status renderInto(const RenderJob& job, ImageRGBAf& out) override;
    [[nodiscard]] bool supportsRgb48() const noexcept override { return true; }
    Status renderIntoRgb48(const RenderJob& job, Rgb48Buffer& outRgb48) override;
    [[nodiscard]] bool supportsP010() const noexcept override { return true; }
    Status renderIntoP010(const RenderJob& job, Rgb48Buffer& outP010) override;
    [[nodiscard]] const char* name() const noexcept override { return "cuda"; }

    /// Render and leave the result on the device.  Returns the float4 buffer
    /// (row pitch in bytes via `pitchBytes`); the memory belongs to the
    /// renderer and stays valid until the next render call or destruction.
    /// This is the entry point the Premiere effect will use.
    Result<void*> renderToDevice(const RenderJob& job, std::size_t* pitchBytes);

    /// Single-pass GPU stitch directly into caller-owned CUDA device p010le
    /// planes (e.g. an FFmpeg AV_PIX_FMT_CUDA NVENC surface) with zero D2H copy.
    /// Synchronises the renderer stream before returning so the planes are
    /// immediately readable on any stream in the same CUDA context.
    Status renderToDeviceP010(const RenderJob& job, std::uint16_t* dstY, std::size_t yPitchBytes, std::uint16_t* dstUV,
                              std::size_t uvPitchBytes);

    /// CUDA device ordinal this renderer runs on.
    [[nodiscard]] int deviceIndex() const noexcept;

private:
    CudaRenderer();
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

/// Run the equirect reframe entry point (osvReframeEquirectPixel) on CUDA
/// device `deviceIndex` for a host-resident source frame: uploads `pixels`
/// (src.h rows of src.pitchBytes bytes), launches the kernel and reads the
/// float RGBA result back.  Synchronous; every device allocation is released
/// before returning.  This is the verification path that proves the device
/// build of the shared function agrees with the CPU one; the Premiere effect
/// runs the same kernel on the host's own buffers.
Result<ImageRGBAf> cudaReframeEquirect(int deviceIndex, const OsvReframeParams& params, const OsvRgbaSource& src,
                                       const void* pixels);

/// [WP-SEAMTOOLS] Build the seam smoothing's two-lens low band (SeamTools.h)
/// from DEVICE planes in the CUDA context current on this thread, on
/// `stream` (a cudaStream_t / CUstream of that context, or null for its
/// default stream), WITHOUT synchronising: whoever reads `dst` must order
/// its work after `stream`.
///
/// `dst` and `scratch` are device buffers of seamLowTableFloats(params)
/// floats each in that context; `planes` the two lens descriptors of
/// `params` (render::fillDevicePlane).  This is the direct path's build: the
/// importer's engine calls it in the effect's context, on the effect's
/// stream.  InvalidArgument for smoothing that is off, malformed fields or a
/// null buffer; Gpu for a launch the driver refused.
[[nodiscard]] Status cudaBuildSeamLowBand(const OsvRenderParams& params, const OsvPlane planes[2], float* dst,
                                          float* scratch, void* stream);

}  // namespace osv::render
