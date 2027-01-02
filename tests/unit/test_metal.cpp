// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Metal renderer tests (macOS).  Everything here runs on synthetic lens
// frames (SynthFisheye.h), so a Mac without the sample clip - a CI runner -
// still proves that the shared shader compiled as the Metal Shading Language
// renders what the CPU reference renders.  On a Mac without a usable Metal
// device every case SKIPs.  The sample-clip parity test lives with the CUDA
// and OpenCL ones in test_render.cpp.
//
// The job with every optional block of the shader switched on is built outside
// the Metal-only part, so every platform compiles it and checks on the CPU
// that each block really changes the picture - a parity test over blocks that
// do nothing would prove nothing.

#include <catch2/catch_test_macros.hpp>

#include "SynthFisheye.h"

#include "osv/color/ColorParams.h"
#include "osv/core/Math.h"
#include "osv/core/ThreadPool.h"
#include "osv/geom/EquirectMap.h"
#include "osv/geom/VirtualCamera.h"
#include "osv/render/CpuRenderer.h"
#include "osv/render/Flare.h"
#include "osv/render/ImageRGBAf.h"
#include "osv/render/LensShading.h"
#include "osv/render/PhotoSeam.h"
#include "osv/render/RenderParamsBuilder.h"
#include "osv/render/Renderer.h"

#if defined(OSV_HAVE_METAL)
#include "osv/render/MetalRenderer.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace osv;
using namespace osv::testsynth;

namespace {

/// Stream size of the synthetic lenses (small enough to synthesise quickly).
constexpr int kStream = 768;

/// A scene with detail fine enough to show a fraction of a degree of movement
/// and still no hard edge: three plane waves of about 8 degrees, one along
/// each body axis, so there is texture in every direction and no pole.  On
/// smoothScene() below, a stitch that ignored the seam shift or the parallax
/// warp altogether still met the 60 dB parity bar.
void rippleScene(int, const Vec3d& d, double, double rgb[3]) {
    const double v = 0.32 + 0.09 * (std::sin(45.0 * d.x) + std::sin(45.0 * d.y + 1.0) + std::sin(45.0 * d.z + 2.0));
    rgb[0] = v * 1.10;
    rgb[1] = v;
    rgb[2] = v * 0.85;
}

// ---------------------------------------------------------------------------
//  The job with every optional block switched on
// ---------------------------------------------------------------------------

/// How an output pixel becomes a ray in the jobs below.
enum class View {
    PolarEquirect,  ///< The full sphere with the seam along the equator.
    Camera,         ///< A rectilinear camera looking across the seam.
    DjiSphere       ///< The DJI sphere camera, through the stitch kernel.
};

/// Name of a view for the test messages.
const char* viewName(View view) {
    switch (view) {
    case View::PolarEquirect: return "polar equirect";
    case View::Camera: return "camera";
    case View::DjiSphere: return "dji sphere";
    }
    return "?";
}

/// A colour block and the name the test messages use for it.
struct NamedColour {
    const char* name;
    OsvColorParams params;
};

/// Colour blocks that between them run every optional stage of ColorMath.h:
/// the DJI look, a luminance HDR tone style followed by the HDR peak
/// roll-off, a per-channel style on HLG, and the D-Log M passthrough, whose
/// gain and shading go through the inverse log curve.
std::vector<NamedColour> optionalColours() {
    const auto make = [](color::OutputTransfer transfer, float peakNits, color::HdrTone tone) {
        return color::makeColorParams(color::kDefaultDlogMFit, transfer, 0.25f, color::InputEncoding::DLogM, true, 10,
                                      nullptr, color::kBt2408SceneScale, color::Look::DjiStudio, peakNits, tone);
    };
    return {
        {"709, DJI look", make(color::OutputTransfer::Rec709, color::kDefaultHdrPeakNits, color::kDefaultHdrTone)},
        {"PQ, luminance tone, 400 nits", make(color::OutputTransfer::PQ, 400.0f, color::HdrTone::Bt2408Natural)},
        {"HLG, per-channel tone",
         make(color::OutputTransfer::HLG, color::kDefaultHdrPeakNits, color::HdrTone::Aces2Bright)},
        {"passthrough",
         make(color::OutputTransfer::Passthrough, color::kDefaultHdrPeakNits, color::kDefaultHdrTone)},
    };
}

/// One optional block of the shader and the field that switches it.
struct OptionalBlock {
    const char* name;
    int OsvRenderParams::*enabled;
};

/// Every optional block optionalBlocksJob() switches on.
constexpr OptionalBlock kOptionalBlocks[] = {
    {"seam shift", &OsvRenderParams::seamShiftEnabled},
    {"parallax warp", &OsvRenderParams::warpEnabled},
    {"blend seam", &OsvRenderParams::blendSeamEnabled},
    {"seam smoothing", &OsvRenderParams::seamSmoothEnabled},
    {"photometric field", &OsvRenderParams::photoEnabled},
    {"flare removal", &OsvRenderParams::flareEnabled},
    {"lens shading", &OsvRenderParams::shadeEnabled},
};

/// A job with every optional block of the shader in force at once, each table
/// smooth and of a realistic size.
///
/// Smooth on purpose, like the scenes: where a table or the picture has a hard
/// edge, a last-ulp difference between two math libraries becomes a whole step
/// on that pixel, and that says nothing about the backend.
Result<render::RenderJob> optionalBlocksJob(const geom::LensRig& rig, const video::FramePair& pair,
                                            const OsvColorParams& colour, View view) {
    render::RenderParamsBuilder b;
    b.rig(rig).color(colour).gain(Vec3d{1.20, 1.12, 1.06}, Vec3d{0.84, 0.90, 0.96});

    // ---- output geometry ----------------------------------------------------------
    geom::VirtualCamera cam;
    cam.w = 640;
    cam.h = 360;
    cam.hfovDeg = 80.0;
    cam.yawDeg = 80.0;  // across the seam
    cam.pitchDeg = 10.0;
    if (view == View::PolarEquirect) {
        geom::EquirectMap map;
        map.layout = geom::EquirectLayout::PolarAxis;
        map.w = 1024;
        map.h = 512;
        b.equirect(map);
    } else {
        b.camera(cam);
    }

    // ---- 1-D seam shift: degrees of disparity per longitude column -------------------
    std::vector<float> shift(720);
    for (std::size_t c = 0; c < shift.size(); ++c) {
        const double lon = kTwoPi * static_cast<double>(c) / static_cast<double>(shift.size());
        shift[c] = static_cast<float>(1.0 + 0.5 * std::sin(2.0 * lon));
    }
    b.seam(shift);

    // ---- 2-D parallax warp: radians, fading to zero at the grid's first and last row ----
    constexpr std::uint32_t kWarpW = 128;
    constexpr std::uint32_t kWarpH = 17;
    std::vector<float> uv(static_cast<std::size_t>(kWarpW) * kWarpH * 2u);
    for (std::uint32_t row = 0; row < kWarpH; ++row) {
        const double fade = std::sin(kPi * static_cast<double>(row) / static_cast<double>(kWarpH - 1));
        for (std::uint32_t col = 0; col < kWarpW; ++col) {
            const double lon = kTwoPi * static_cast<double>(col) / static_cast<double>(kWarpW);
            const std::size_t cell = (static_cast<std::size_t>(row) * kWarpW + col) * 2u;
            uv[cell] = static_cast<float>(deg2rad(0.50 * fade * std::cos(lon)));
            uv[cell + 1u] = static_cast<float>(deg2rad(0.60 * fade * std::sin(3.0 * lon)));
        }
    }
    b.warp(uv, kWarpW, kWarpH, static_cast<float>(deg2rad(-12.0)), static_cast<float>(deg2rad(12.0)));

    // ---- carved blend seam (latitude, feather half width) and its smoothing ------------
    constexpr std::uint32_t kSeamColumns = 1024;
    std::vector<float> seamTable(static_cast<std::size_t>(kSeamColumns) * 2u);
    for (std::uint32_t c = 0; c < kSeamColumns; ++c) {
        const double lon = kTwoPi * static_cast<double>(c) / static_cast<double>(kSeamColumns);
        seamTable[c * 2u] = static_cast<float>(deg2rad(1.5 * std::sin(lon)));
        seamTable[c * 2u + 1u] = static_cast<float>(deg2rad(0.8));
    }
    b.blendSeam(seamTable, kSeamColumns, static_cast<float>(deg2rad(0.5)));
    b.seamSmooth(4.0);

    // ---- photometric field: a log2 gain per channel, and one lens's rim pulled in -------
    render::PhotoSeamField field;
    field.w = 64;
    field.h = 8;
    field.latMinRad = static_cast<float>(deg2rad(-7.59));
    field.latMaxRad = static_cast<float>(deg2rad(7.59));
    field.thetaMaxRad[0] = field.thetaMaxRad[1] = static_cast<float>(deg2rad(97.59));
    field.gain.resize(static_cast<std::size_t>(field.w) * field.h * 3u);
    field.rim.resize(static_cast<std::size_t>(field.w) * 2u);
    for (std::uint32_t col = 0; col < field.w; ++col) {
        const double lon = kTwoPi * static_cast<double>(col) / static_cast<double>(field.w);
        for (std::uint32_t row = 0; row < field.h; ++row) {
            for (std::uint32_t c = 0; c < 3; ++c) {
                field.gain[(static_cast<std::size_t>(row) * field.w + col) * 3u + c] =
                    static_cast<float>(0.25 + 0.10 * std::sin(lon + c) + 0.02 * row);
            }
        }
        field.rim[col * 2u] = static_cast<float>(deg2rad(93.0 + 1.5 * std::sin(lon)));
        field.rim[col * 2u + 1u] = static_cast<float>(deg2rad(96.0));
    }
    b.photo(field, render::PhotoSeamParams{});

    // ---- flare: a veil and one wide, soft, tilted ghost with a rim in each lens ---------
    render::FlareModel flare;
    for (std::size_t lens = 0; lens < 2; ++lens) {
        render::FlareGhost g;
        g.cx = rig.lens[lens].cx + 12.0;
        g.cy = rig.lens[lens].cy - 8.0;
        g.hx = 0.33 * rig.streamW;
        g.hy = 0.28 * rig.streamW;
        g.radius = 0.15 * rig.streamW;
        g.angleRad = 0.4;
        g.soft = 0.03 * rig.streamW;
        g.amp = {0.050, 0.035, 0.025};
        g.rim = {0.010, 0.008, 0.006};
        g.gradX = {0.008, 0.004, 0.002};
        g.gradY = {-0.004, 0.003, 0.002};
        flare.lens[lens].ghosts.push_back(g);
        flare.lens[lens].veil = {0.004, 0.005, 0.006};
    }
    b.flare(flare);

    // ---- shading: a ring of missing light near each rim, stronger on one side -----------
    render::LensShadingModel shading = render::emptyLensShadingModel(render::LensShadingParams{});
    for (int lens = 0; lens < 2; ++lens) {
        shading.lens[lens].colour = {1.20f, 0.95f, 0.70f};
        for (int knot = 0; knot < OSV_SHADE_THETA_N; ++knot) {
            const double radial = std::sin(kPi * static_cast<double>(knot) / (OSV_SHADE_THETA_N - 1));
            for (int sector = 0; sector < OSV_SHADE_PHI_N; ++sector) {
                const double phi = kTwoPi * (sector + 0.5) / OSV_SHADE_PHI_N;
                shading.lens[lens].amount[static_cast<std::size_t>(knot * OSV_SHADE_PHI_N + sector)] =
                    static_cast<float>(0.03 * radial * (1.0 + 0.5 * std::cos(phi)));
            }
        }
    }
    b.shading(shading);

    OSV_TRY_ASSIGN(render::RenderJob job, b.build(pair));
    if (view == View::DjiSphere) {
        // The builder has no name for this projection (the effect fills its
        // own block), so it is set by hand: a 60 degree vertical field of
        // view from 0.8 radii behind the centre.  Below 1 every pixel sees the
        // sphere; beyond it the picture ends in a hard edge.
        job.params.projection = OSV_PROJ_DJI_SPHERE;
        job.params.focalPx = static_cast<float>(0.5 * cam.h / std::tan(deg2rad(30.0)));
        job.params.eyeOffset = 0.8f;
    }
    return job;
}

}  // namespace

TEST_CASE("the optional-blocks job puts every optional block of the shader to work", "[render]") {
    auto rig = makeSyntheticRig(kStream);
    REQUIRE(rig.ok());
    ThreadPool pool(4);
    const SynthPair scene = synthPair(rig.value(), rippleScene, pool);
    render::CpuRenderer cpu(pool);

    // ---- the colour blocks carry what their names say ------------------------------------
    const std::vector<NamedColour> colours = optionalColours();
    REQUIRE(colours.size() == 4);
    CHECK(colours[0].params.look.id == OSV_LOOK_DJI);
    CHECK(colours[1].params.hdrToneMode == OSV_HDR_TONE_LUMINANCE);
    CHECK(colours[1].params.hdrPeakNits == 400.0f);
    CHECK(colours[2].params.hdrToneMode == OSV_HDR_TONE_PER_CHANNEL);
    CHECK(colours[3].params.transfer == OSV_TRANSFER_PASSTHROUGH);

    // ---- switching any one block off changes the picture, in every view --------------------
    for (const View view : {View::PolarEquirect, View::Camera, View::DjiSphere}) {
        INFO("view " << viewName(view));
        auto job = optionalBlocksJob(rig.value(), scene.pair, colours[0].params, view);
        INFO((job.ok() ? std::string("built") : job.error().message));
        REQUIRE(job.ok());
        CHECK(job.value().params.flare[0].ghostCount == 1);
        CHECK(job.value().params.flare[1].ghostCount == 1);
        auto full = cpu.render(job.value());
        REQUIRE(full.ok());
        for (const OptionalBlock& block : kOptionalBlocks) {
            INFO("without " << block.name);
            REQUIRE(job.value().params.*block.enabled == 1);
            render::RenderJob without = job.value();
            without.params.*block.enabled = 0;
            auto part = cpu.render(without);
            REQUIRE(part.ok());
            REQUIRE(part.value().data.size() == full.value().data.size());
            // A backend that ignored the block must FAIL the 60 dB parity bar
            // below, with room to spare, or that bar would not test the block.
            const render::ImageDiffStats stats = render::compareImages16(full.value(), part.value());
            CHECK(stats.psnrDb < 55.0);
        }
    }
}

#if defined(OSV_HAVE_METAL)

namespace {

/// A scene with smooth structure everywhere: sinusoids in longitude and
/// latitude, tinted per channel so a channel swap cannot hide.  Smooth on
/// purpose for the parity bar: across a HARD edge a last-ulp difference in a
/// sample coordinate moves a bilinear tap from one side to the other and
/// turns into several codes on that pixel (measured: 0.1 % of an equirect of
/// the checker below differ by more than 2 codes, at 108 dB PSNR), which is
/// a property of the edge, not of the backend.
void smoothScene(int, const Vec3d& d, double, double rgb[3]) {
    const double lon = std::atan2(d.x, d.y);
    const double lat = std::asin(std::clamp(d.z, -1.0, 1.0));
    const double v = 0.30 + 0.12 * std::sin(3.0 * lon) * std::cos(2.0 * lat) + 0.08 * std::cos(5.0 * lat + lon);
    rgb[0] = v * 1.10;
    rgb[1] = v;
    rgb[2] = v * 0.85;
}

/// A scene with hard edges everywhere: a longitude / latitude checker in the
/// body frame, tinted like the smooth one.
void tintedChecker(int, const Vec3d& d, double, double rgb[3]) {
    const double lon = std::atan2(d.x, d.y);
    const double lat = std::asin(std::clamp(d.z, -1.0, 1.0));
    const int a = static_cast<int>(std::floor(rad2deg(lon) / 9.0));
    const int b = static_cast<int>(std::floor(rad2deg(lat) / 9.0));
    const double v = ((a + b) & 1) ? 0.55 : 0.12;
    rgb[0] = v * 1.10;
    rgb[1] = v;
    rgb[2] = v * 0.85;
}

/// Create the renderer or SKIP when this Mac has no Metal device.
std::unique_ptr<render::MetalRenderer> metalOrSkip() {
    std::string reason;
    if (!render::MetalRenderer::available(&reason)) {
        SKIP("Metal unavailable: " << reason);
    }
    auto r = render::MetalRenderer::create(0);
    INFO((r.ok() ? std::string() : r.error().message));
    REQUIRE(r.ok());
    return std::move(r).value();
}

/// CPU vs Metal on one job, to the same bar as the CUDA / OpenCL parity tests.
void requireParity(render::IRenderer& gpu, const render::RenderJob& job, ThreadPool& pool, const char* label) {
    render::CpuRenderer cpu(pool);
    auto ref = cpu.render(job);
    REQUIRE(ref.ok());
    auto test = gpu.render(job);
    INFO(label << ": " << (test.ok() ? std::string("ok") : test.error().message));
    REQUIRE(test.ok());
    const render::ImageDiffStats stats = render::compareImages16(ref.value(), test.value());
    INFO(label << ": PSNR " << stats.psnrDb << " dB, max " << stats.maxAbsCode << " codes, within2 "
               << stats.fractionWithin2);
    CHECK(stats.psnrDb >= 60.0);
    CHECK(stats.fractionWithin2 >= 0.9995);
    CHECK(stats.maxAbsCode <= 64);
}

}  // namespace

TEST_CASE("Metal names its device and builds its kernel library", "[render][metal]") {
    auto metal = metalOrSkip();
    CHECK(std::string(metal->name()) == "metal");
    CHECK(render::MetalRenderer::deviceCount() >= 1);
    CHECK(render::MetalRenderer::deviceName(0) != "unknown");
    CHECK(render::MetalRenderer::deviceName(-1) == "unknown");
    INFO("library: " << (metal->usesPrecompiledLibrary() ? "precompiled metallib" : "run-time compile")
                     << ", log: " << metal->buildLog());
    SUCCEED();
    // An index past the end is an argument error, not a crash.
    CHECK(render::MetalRenderer::create(render::MetalRenderer::deviceCount()).error().code ==
          ErrorCode::InvalidArgument);
}

TEST_CASE("Metal renders the synthetic scene like the CPU reference", "[render][metal]") {
    auto metal = metalOrSkip();
    auto rig = makeSyntheticRig(kStream);
    REQUIRE(rig.ok());
    ThreadPool pool(4);
    const SynthPair scene = synthPair(rig.value(), smoothScene, pool);

    // Equirect (both layouts) and three virtual cameras, through every
    // output transfer the kernel implements.
    for (const color::OutputTransfer t : {color::OutputTransfer::PQ, color::OutputTransfer::HLG,
                                          color::OutputTransfer::Rec709, color::OutputTransfer::Linear,
                                          color::OutputTransfer::Passthrough}) {
        const OsvColorParams cp = color::makeColorParams(color::kDefaultDlogMFit, t, 0.0f);
        for (const geom::EquirectLayout layout : {geom::EquirectLayout::Standard, geom::EquirectLayout::PolarAxis}) {
            geom::EquirectMap map;
            map.layout = layout;
            map.w = 1024;
            map.h = 512;
            auto job = render::RenderParamsBuilder().rig(rig.value()).equirect(map).color(cp).build(scene.pair);
            REQUIRE(job.ok());
            requireParity(*metal, job.value(), pool, "equirect");
        }
        for (const geom::Projection projection :
             {geom::Projection::Rectilinear, geom::Projection::Stereographic, geom::Projection::EyeOffset}) {
            geom::VirtualCamera cam;
            cam.projection = projection;
            cam.eyeOffset = 0.5;
            cam.w = 640;
            cam.h = 360;
            cam.hfovDeg = projection == geom::Projection::Rectilinear ? 100.0 : 200.0;
            cam.yawDeg = 80.0;  // across the seam
            cam.pitchDeg = 10.0;
            auto job = render::RenderParamsBuilder().rig(rig.value()).camera(cam).color(cp).build(scene.pair);
            REQUIRE(job.ok());
            requireParity(*metal, job.value(), pool, "camera");
        }
    }

    // Hard edges: the same bar the seam tools' GPU test holds every backend
    // to on its hard-edged scene - the image as a whole at >= 60 dB, no pixel
    // off by more than 64 codes.
    const SynthPair edges = synthPair(rig.value(), tintedChecker, pool);
    const OsvColorParams pq = color::makeColorParams(color::kDefaultDlogMFit, color::OutputTransfer::PQ, 0.0f);
    geom::EquirectMap map;
    map.w = 1024;
    map.h = 512;
    auto job = render::RenderParamsBuilder().rig(rig.value()).equirect(map).color(pq).build(edges.pair);
    REQUIRE(job.ok());
    render::CpuRenderer cpu(pool);
    auto ref = cpu.render(job.value());
    auto test = metal->render(job.value());
    REQUIRE(ref.ok());
    REQUIRE(test.ok());
    const render::ImageDiffStats stats = render::compareImages16(ref.value(), test.value());
    INFO("checker: PSNR " << stats.psnrDb << " dB, max " << stats.maxAbsCode << " codes, within2 "
                          << stats.fractionWithin2);
    CHECK(stats.psnrDb >= 60.0);
    CHECK(stats.maxAbsCode <= 64);
}

TEST_CASE("Metal renders frame after frame, and changing sizes, without drift", "[render][metal]") {
    auto metal = metalOrSkip();
    auto rig = makeSyntheticRig(kStream);
    REQUIRE(rig.ok());
    ThreadPool pool(4);
    const SynthPair scene = synthPair(rig.value(), tintedChecker, pool);
    const OsvColorParams cp = color::makeColorParams(color::kDefaultDlogMFit, color::OutputTransfer::PQ, 0.0f);

    // Buffers grow and are reused: a small, a large and the small size again
    // must each render exactly what they rendered the first time.
    std::vector<render::ImageRGBAf> first;
    for (const int w : {256, 1024, 256}) {
        geom::EquirectMap map;
        map.w = w;
        map.h = w / 2;
        auto job = render::RenderParamsBuilder().rig(rig.value()).equirect(map).color(cp).build(scene.pair);
        REQUIRE(job.ok());
        auto a = metal->render(job.value());
        auto b = metal->render(job.value());
        REQUIRE(a.ok());
        REQUIRE(b.ok());
        CHECK(a.value().data == b.value().data);
        first.push_back(std::move(a).value());
    }
    CHECK(first[0].data == first[2].data);
}

TEST_CASE("Metal renders every optional block of the shader like the CPU reference", "[render][metal]") {
    auto metal = metalOrSkip();
    auto rig = makeSyntheticRig(kStream);
    REQUIRE(rig.ok());
    ThreadPool pool(4);
    const SynthPair scene = synthPair(rig.value(), rippleScene, pool);
    render::CpuRenderer cpu(pool);

    // The picture as a whole at >= 60 dB, the bar the seam smoothing's own GPU
    // test uses.  Not requireParity(): its per-pixel limits are made for a
    // stitch without tables, and here a single sample may cross a table cell.
    for (const NamedColour& colour : optionalColours()) {
        for (const View view : {View::PolarEquirect, View::Camera, View::DjiSphere}) {
            INFO(colour.name << ", " << viewName(view));
            auto job = optionalBlocksJob(rig.value(), scene.pair, colour.params, view);
            REQUIRE(job.ok());
            auto ref = cpu.render(job.value());
            REQUIRE(ref.ok());
            auto test = metal->render(job.value());
            INFO((test.ok() ? std::string("rendered") : test.error().message));
            REQUIRE(test.ok());
            const render::ImageDiffStats stats = render::compareImages16(ref.value(), test.value());
            INFO("PSNR " << stats.psnrDb << " dB, max " << stats.maxAbsCode << " codes, within2 "
                         << stats.fractionWithin2);
            CHECK(stats.psnrDb >= 60.0);
        }
    }
}

TEST_CASE("Metal renderInto reuses the caller's image and renders what render() does", "[render][metal]") {
    auto metal = metalOrSkip();
    auto rig = makeSyntheticRig(kStream);
    REQUIRE(rig.ok());
    ThreadPool pool(4);
    const SynthPair scene = synthPair(rig.value(), smoothScene, pool);
    const OsvColorParams cp = color::makeColorParams(color::kDefaultDlogMFit, color::OutputTransfer::PQ, 0.0f);

    // The same image goes through every step, as the importer's does.  Before
    // each render it is filled with a value no transfer produces, so a pixel
    // the kernel failed to write cannot pass for a fresh one.
    constexpr float kSentinel = -123.0f;
    render::ImageRGBAf out;
    const auto sameAsRender = [&](const render::RenderJob& job) {
        auto fresh = metal->render(job);
        REQUIRE(fresh.ok());
        std::fill(out.data.begin(), out.data.end(), kSentinel);
        const Status into = metal->renderInto(job, out);
        INFO((into.ok() ? std::string("rendered") : into.error().message));
        REQUIRE(into.ok());
        REQUIRE(out.valid());
        CHECK(out.w == fresh.value().w);
        CHECK(out.h == fresh.value().h);
        REQUIRE(out.data.size() == fresh.value().data.size());
        CHECK(std::memcmp(out.data.data(), fresh.value().data.data(), out.data.size() * sizeof(float)) == 0);
    };
    const auto equirectJob = [&](int w) {
        geom::EquirectMap map;
        map.w = w;
        map.h = w / 2;
        auto job = render::RenderParamsBuilder().rig(rig.value()).equirect(map).color(cp).build(scene.pair);
        REQUIRE(job.ok());
        return std::move(job).value();
    };

    // ---- the same size again and again: one allocation ---------------------------------
    // Looked at after EVERY frame.  A renderer that moved a new image in each
    // time holds the old one until the new one exists, so two frames in a row
    // can never share an address; over more frames the allocator may hand the
    // first address out again, and a single look at the end would miss it.
    const render::RenderJob large = equirectJob(1024);
    sameAsRender(large);  // `out` starts empty and is given its size here
    const float* storage = out.data.data();
    for (int frame = 0; frame < 2; ++frame) {
        sameAsRender(large);
        CHECK(out.data.data() == storage);
    }

    // ---- another size, then a job with the seam smoothing's extra passes, then back -------
    sameAsRender(equirectJob(256));
    auto blocks = optionalBlocksJob(rig.value(), scene.pair, cp, View::Camera);
    REQUIRE(blocks.ok());
    sameAsRender(blocks.value());
    sameAsRender(large);

    // ---- a refused job reports why, and the next good one renders --------------------------
    CHECK(metal->renderInto(render::RenderJob{}, out).error().code == ErrorCode::InvalidArgument);
    render::RenderJob onDevice = large;
    onDevice.planesOnDevice[1] = true;
    CHECK(metal->renderInto(onDevice, out).error().code == ErrorCode::InvalidArgument);
    sameAsRender(large);
}

TEST_CASE("Metal refuses invalid jobs and CUDA device frames", "[render][metal]") {
    auto metal = metalOrSkip();
    render::RenderJob empty;
    CHECK(metal->render(empty).error().code == ErrorCode::InvalidArgument);

    auto rig = makeSyntheticRig(kStream);
    REQUIRE(rig.ok());
    ThreadPool pool(2);
    const SynthPair scene = synthPair(rig.value(), tintedChecker, pool);
    geom::EquirectMap map;
    map.w = 128;
    map.h = 64;
    const OsvColorParams cp = color::makeColorParams(color::kDefaultDlogMFit, color::OutputTransfer::PQ, 0.0f);
    auto job = render::RenderParamsBuilder().rig(rig.value()).equirect(map).color(cp).build(scene.pair);
    REQUIRE(job.ok());
    render::RenderJob onDevice = job.value();
    onDevice.planesOnDevice[0] = true;
    CHECK(metal->render(onDevice).error().code == ErrorCode::InvalidArgument);
}

TEST_CASE("makeRenderer picks Metal by name and for auto", "[render][metal]") {
    ThreadPool pool(2);
    std::string chosen;
    auto named = render::makeRenderer("metal", pool, &chosen);
    if (!render::MetalRenderer::available(nullptr)) {
        CHECK_FALSE(named.ok());
        SKIP("no Metal device");
    }
    REQUIRE(named.ok());
    CHECK(chosen == "metal");
    auto best = render::makeRenderer("auto", pool, &chosen);
    REQUIRE(best.ok());
    CHECK(chosen == "metal");  // no CUDA on a Mac: Metal is the best there is
}

#else

TEST_CASE("makeRenderer reports Metal as not compiled in off macOS", "[render][metal]") {
    ThreadPool pool(1);
    auto r = render::makeRenderer("metal", pool, nullptr);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().code == ErrorCode::Unsupported);
}

#endif
