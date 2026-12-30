// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Pipeline: the object graph shared by `render`, `seam` and `selfcheck`.
// Opens the clip, decodes the metadata, builds the lens rig, the attitude
// timeline, the colour parameters, the dual-stream decoder and the renderer
// from one options struct that every command fills from CLI11 flags.
#pragma once

#include "osv/color/ColorParams.h"
#include "osv/container/OsvFile.h"
#include "osv/core/Result.h"
#include "osv/core/ThreadPool.h"
#include "osv/geom/AttitudeTrack.h"
#include "osv/geom/Blend.h"
#include "osv/geom/LensRig.h"
#include "osv/geom/Stabilization.h"
#include "osv/meta/FormatInfo.h"
#include "osv/meta/MetadataTrack.h"
#include "osv/meta/Types.h"
#include "osv/render/Renderer.h"
#include "osv/video/DualStreamReader.h"
#include "osv/video/HwAccel.h"

#include <CLI/CLI.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace osvtool {

/// Everything a command can influence about how a clip is interpreted.
struct PipelineOptions {
    std::filesystem::path input;

    // Calibration / geometry conventions (defaults = verified values)
    /// auto | native | lens-guards | underwater - CalibrationSelector::choose().
    /// "auto" follows the recorded accessory (what "native" used to do
    /// implicitly); "native" now really forces the bare-lens set.
    std::string calib = "auto";
    /// auto | none | forward | inverse - the lens-protector field-angle
    /// correction.  "auto" applies DJI's (forward) direction exactly when the
    /// calibration choice resolves to lens protectors without a dedicated
    /// set, as the importer does (which additionally verifies it on frame 0);
    /// the others force a direction whatever the calibration says.
    std::string protector = "auto";
    std::optional<double> stitchDistanceM;        ///< far_XX preset selection
    std::optional<double> cropScale;              ///< override StreamScaling
    std::string focalSource = "dfl";              ///< dfl | scaled
    std::string extrinsicOrder = "wxyz";          ///< wxyz | xyzw
    std::string extrinsicSense = "body2lens";     ///< body2lens | lens2body
    double lensFovDeg = 195.18;
    double featherDeg = 4.0;
    bool occlusionMask = true;
    /// Source Settings "Hide Mount": "" (not given: --occlusion decides) | on
    /// | off | auto.  Auto measures the mount mask on the clip's nine sample
    /// frames (render/MountMask.h) and rebuilds the rig's occlusion polygons
    /// from it, as the plug-ins do, so `seam` and `render --engine classic`
    /// see the importer's mask.
    std::string hideMount;
    bool blend = true;

    // Stabilisation
    std::string stab = "off";                     ///< off | horizon | full | smooth | smooth-horizon
    std::string attitudeConvention = "auto";      ///< auto | xyzw-b2w-ny | wxyz-w2b-z | ...
    double smoothSigmaFrames = 15.0;

    // Colour
    std::string color = "pq";                     ///< pq | hlg | 709 | linear | dlogm
    std::string fit = "osmo360";                  ///< osmo360 | avata360 | dji | pocket3
    std::string inputEncoding = "auto";           ///< auto | dlogm | hlg | normal
    double exposureStops = 0.0;
    std::string look = "dji";                     ///< dji | standard (Rec.709 output only)
    std::string hdrPeak = "1000";                 ///< [WP-HDRPEAK] 1000 | 600 | 400 | 203 nits (PQ output only)
    /// [WP-HDRTONE] aces-bright | aces-detailed | bt2408-natural | bt2408-punchy
    /// | bt2408-neutral (D-Log M to PQ / HLG only)
    std::string tone = "aces-bright";

    // Decode / render backends
    std::string hw = "none";                      ///< none | d3d11va | cuda | auto
    std::string device = "auto";                  ///< cpu | cuda | hip | opencl | auto
    std::string gpu;                              ///< GPU index or name substring for CUDA/HIP/OpenCL (overrides OSV_*_DEVICE)
    std::string clDevice;                         ///< OpenCL device index or name substring (overrides OSV_CL_DEVICE)
    int threads = 0;

    /// True when a per-frame analysis (seam search, gain match, parallax)
    /// reads the decoded pixels on the CPU.  Those analyses shade bands from
    /// HOST planes, so a CUDA decode must then copy its frames back instead
    /// of leaving them on the GPU for the zero-copy render.  Not a flag -
    /// the command sets it from the analyses it was asked for.
    bool hostFramesRequired = false;
};

/// Register the option flags shared by the commands on `sub`.
void addPipelineOptions(CLI::App* sub, PipelineOptions& opt);

/// The opened pipeline.
struct Pipeline {
    PipelineOptions options;
    std::unique_ptr<osv::OsvFile> file;
    osv::meta::MetadataTrack track;
    osv::meta::FormatInfo format;
    osv::meta::CalibrationSet calibration;
    osv::geom::LensRig rig;
    osv::geom::BlendParams blendParams;
    osv::color::InputEncoding inputEncoding = osv::color::InputEncoding::DLogM;
    osv::color::OutputTransfer outputTransfer = osv::color::OutputTransfer::PQ;
    OsvColorParams color{};
    std::optional<osv::geom::AttitudeTrack> attitude;
    osv::geom::StabilizationParams stabParams;
    std::vector<osv::Quatd> smoothedAttitude;    ///< Per-frame smoothed quaternions (Smooth / SmoothLevel).
    osv::Quatd referenceAttitude;
    std::unique_ptr<osv::ThreadPool> pool;
    std::unique_ptr<osv::video::DualStreamReader> reader;
    std::unique_ptr<osv::render::IRenderer> renderer;
    std::string rendererName;
    std::vector<std::string> notes;

    /// Open everything.  Fails with Io for a missing file and Malformed for a
    /// clip without usable calibration.
    static osv::Result<std::unique_ptr<Pipeline>> open(const PipelineOptions& options, bool needRenderer = true);

    /// Body-from-world correction for `frameIndex` (identity when off).
    [[nodiscard]] osv::Mat3d stabilizationFor(std::uint32_t frameIndex) const;

    /// Number of video frames.
    [[nodiscard]] std::uint32_t frameCount() const noexcept;

    /// Frame rate.
    [[nodiscard]] double fps() const noexcept;

    /// [WP-STEADY] 0-based sync (intra) frame indices of the first lens's
    /// video track, ascending; empty when the track has no sync table (every
    /// frame is then a sync frame) or the container is not open.  The
    /// per-clip analyses snap their sample frames to these on a long clip
    /// (render::clipSampleFrames), exactly as the importer does.
    [[nodiscard]] std::vector<std::uint32_t> syncFrames() const;
};

/// Parse "WxH" into two integers (false on malformed input).
bool parseSize(const std::string& text, int& w, int& h);

}  // namespace osvtool
