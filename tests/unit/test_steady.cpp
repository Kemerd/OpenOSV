// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// test_steady.cpp - the per-clip lens rotation (render/LensAlign.h) and the
// steady clip correction (render/ClipSteady.h).
//
// What is pinned, and why each matters:
//
//   * the rotation fit recovers a known rotation - from ideal cells, with a
//     near object and a drifting sky in the way, and end to end through the
//     real flow on synthetic fisheye frames rendered with a rotated rig - and
//     the fold turns the calibration rig into the true one (sign and half
//     split), so the stitch ends up aligned rather than doubly rotated;
//   * a fit that is not a calibration residual is refused, not applied;
//   * the sample frames depend on the clip alone, the medians are medians,
//     and a median seam is still a valid seam;
//   * Auto holds a static near object still and follows a moving one,
//     measured through the real flow;
//   * the clip correction is a function of its sample frames alone;
//   * on the sample clip: the rotation is the research's 0.36 deg, constant
//     over the clip, and aligns the ground with no grid; the clip correction
//     keeps the alignment of each frame's own grid while nothing moves.

#include "SynthFisheye.h"
#include "TestSample.h"

#include "osv/container/OsvFile.h"
#include "osv/geom/StreamScaling.h"
#include "osv/meta/CalibrationSelector.h"
#include "osv/meta/FormatDetector.h"
#include "osv/meta/MetadataTrack.h"
#include "osv/render/ClipSteady.h"
#include "osv/render/LensAlign.h"
#include "osv/render/ParallaxWarp.h"
#include "osv/render/SeamAnalysis.h"
#include "osv/render/SeamCarve.h"
#include "osv/video/DualStreamReader.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace osv;
using namespace osv::testsynth;

namespace {

/// The research's rotation on the sample clip (0.36 deg), used as the known
/// synthetic truth.
const Vec3d kTrueW{0.0016, 0.0003, -0.0061};

/// Local east / north unit vectors at (lon, lat) of the polar-axis frame.
void basis(double lon, double lat, Vec3d& eLon, Vec3d& eLat) {
    eLon = Vec3d{std::cos(lon), 0.0, -std::sin(lon)};
    eLat = Vec3d{-std::sin(lat) * std::sin(lon), std::cos(lat), -std::sin(lat) * std::cos(lon)};
}

/// Ideal raw cells of a grid whose flow is the rotation `w` (plus `extra` per
/// cell), 256 x 32 over +-6 deg, every cell trusted and well populated.
render::ParallaxCellStats rotationCells(const Vec3d& w,
                                        const std::function<void(double lonDeg, double& east, double& north,
                                                                 float& gate)>& extra = {}) {
    render::ParallaxCellStats s;
    s.w = 256;
    s.rows = 32;
    s.latTopRad = deg2rad(6.0);
    s.latStepRad = deg2rad(12.0) / 31.0;
    const std::size_t n = static_cast<std::size_t>(s.w) * s.rows;
    s.halfFlow.assign(n * 2u, 0.0f);
    s.pixels.assign(n, 40u);
    s.gate.assign(n, 1.0f);
    for (std::uint32_t r = 0; r < s.rows; ++r) {
        const double lat = s.latTopRad - r * s.latStepRad;
        for (std::uint32_t c = 0; c < s.w; ++c) {
            const double lon = c * kTwoPi / s.w - kPi;
            Vec3d eLon, eLat;
            basis(lon, lat, eLon, eLat);
            // The model: east = w . e_lat, north = -w . e_lon (true angles).
            double east = w.dot(eLat);
            double north = -w.dot(eLon);
            float gate = 1.0f;
            if (extra) {
                extra(rad2deg(lon), east, north, gate);
            }
            const std::size_t i = static_cast<std::size_t>(r) * s.w + c;
            // The grid stores HALF the disparity, longitude in longitude radians.
            s.halfFlow[i * 2u + 0u] = static_cast<float>(0.5 * east / std::cos(lat));
            s.halfFlow[i * 2u + 1u] = static_cast<float>(0.5 * north);
            s.gate[i] = gate;
        }
    }
    return s;
}

/// Angle (degrees) between two rotation vectors.
double angleBetweenDeg(const Vec3d& a, const Vec3d& b) { return rad2deg((a - b).norm()); }

/// A far-field scene with texture at several scales everywhere: what the
/// flow needs to lock onto, with nothing near the camera (pure rotation).
void texturedSky(int /*lens*/, const Vec3d& d, double /*thetaDeg*/, double rgb[3]) {
    const double v = 0.18 * (1.0 + 0.35 * std::sin(23.0 * d.x + 3.0 * d.z) * std::cos(19.0 * d.y + 1.3) +
                             0.25 * std::sin(61.0 * d.z + 7.0 * d.y) + 0.2 * std::cos(97.0 * d.x - 41.0 * d.y) +
                             0.12 * std::sin(173.0 * d.y + 131.0 * d.z));
    rgb[0] = rgb[1] = rgb[2] = std::max(0.01, v);
}

/// Synthetic uncorrected bands: lens 0 shows a texture displaced by
/// `disparity(col)` rows one way, lens 1 the other way (co-visible
/// everywhere).  2048 x 68 rows over +-6 deg, as the parallax band.
render::LensBands syntheticBands(const std::function<double(std::uint32_t col)>& disparity, std::uint32_t seed) {
    render::LensBands b;
    b.w = 2048;
    b.mapH = 1024;
    b.h = 68;
    b.rowOffset = b.mapH / 2u - b.h / 2u;
    const std::size_t n = static_cast<std::size_t>(b.w) * b.h;
    // A band-limited random texture, sampled bilinearly at shifted rows.
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> uni(0.0f, 1.0f);
    const std::uint32_t tw = b.w, th = b.h + 40u;
    std::vector<float> tex(static_cast<std::size_t>(tw) * th);
    for (float& t : tex) {
        t = uni(rng);
    }
    // Two box passes: correlation length of a few pixels.
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<float> tmp(tex.size());
        for (std::uint32_t y = 0; y < th; ++y) {
            for (std::uint32_t x = 0; x < tw; ++x) {
                float s = 0.0f;
                for (int k = -1; k <= 1; ++k) {
                    s += tex[static_cast<std::size_t>(y) * tw + (x + tw + k) % tw];
                    s += tex[static_cast<std::size_t>(std::clamp<int>(static_cast<int>(y) + k, 0, th - 1)) * tw + x];
                }
                tmp[static_cast<std::size_t>(y) * tw + x] = s / 6.0f;
            }
        }
        tex.swap(tmp);
    }
    const auto sampleTex = [&](std::uint32_t x, double y) {
        const double yy = std::clamp(y + 20.0, 0.0, static_cast<double>(th - 2));
        const std::uint32_t y0 = static_cast<std::uint32_t>(yy);
        const double t = yy - y0;
        return static_cast<float>(tex[static_cast<std::size_t>(y0) * tw + x] * (1.0 - t) +
                                  tex[static_cast<std::size_t>(y0 + 1) * tw + x] * t);
    };
    for (int l = 0; l < 2; ++l) {
        b.luma[l].assign(n, 0.0f);
        b.alpha[l].assign(n, 1.0f);
    }
    for (std::uint32_t y = 0; y < b.h; ++y) {
        for (std::uint32_t x = 0; x < b.w; ++x) {
            const double d = disparity(x);
            const std::size_t i = static_cast<std::size_t>(y) * b.w + x;
            b.luma[0][i] = 0.3f + 0.4f * sampleTex(x, y - 0.5 * d);
            b.luma[1][i] = 0.3f + 0.4f * sampleTex(x, y + 0.5 * d);
        }
    }
    return b;
}

/// The sample clip's calibration rig and a reader.
struct SampleClip {
    std::unique_ptr<OsvFile> file;
    meta::MetadataTrack track;
    meta::FormatInfo format;
    geom::LensRig rig;
    std::vector<std::uint32_t> sync;
};

Result<SampleClip> openSample() {
    SampleClip c;
    OSV_TRY_ASSIGN(OsvFile f, OsvFile::open(osvtest::sampleOsv()));
    c.file = std::make_unique<OsvFile>(std::move(f));
    OSV_TRY_ASSIGN(c.track, meta::MetadataTrack::load(*c.file));
    OSV_TRY_ASSIGN(c.format, meta::FormatDetector::detect(*c.file, &c.track));
    OSV_TRY_ASSIGN(meta::CalibrationSet cal, meta::CalibrationSelector::select(c.track.stream()));
    OSV_TRY_ASSIGN(geom::StreamScaling scaling,
                   geom::StreamScaling::derive(static_cast<int>(c.format.streamW), static_cast<int>(c.format.streamH),
                                               static_cast<int>(c.format.sensorW), static_cast<int>(c.format.sensorH),
                                               c.format.digitalFocalLength, 0.5 * (cal.slave.fx + cal.master.fx)));
    OSV_TRY_ASSIGN(c.rig, geom::LensRig::build(cal, scaling, geom::FocalSource::DigitalFocalLength,
                                               c.format.digitalFocalLength, geom::ExtrinsicConvention{}));
    if (const TrackInfo* t = c.file->track(c.format.videoTrackIds[0]); t && t->samples.hasSyncTable()) {
        c.sync = t->samples.syncSamples();
    }
    return c;
}

/// Overlap NCC of columns [c0, c1] (of 2048) and |lat| <= 4 deg, rendered
/// through the kernel with `warp` (null: no grid) - the osvtool seam metric.
double regionNcc(const geom::LensRig& rig, const video::FramePair& pair, const geom::BlendParams& blend,
                 const render::WarpGridView* warp, int c0, int c1, ThreadPool& pool) {
    render::BandParams band;
    band.bandHalfDeg = 4.0;
    auto bands = render::renderLensBands(rig, pair, blend, band, false, nullptr, pool, warp);
    REQUIRE(bands.ok());
    const render::LensBands& b = bands.value();
    double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0, n = 0;
    for (std::uint32_t r = 0; r < b.h; ++r) {
        for (int c = c0; c <= c1; ++c) {
            const std::size_t i = static_cast<std::size_t>(r) * b.w + static_cast<std::size_t>(c);
            if (b.alpha[0][i] > 0.5f && b.alpha[1][i] > 0.5f) {
                const double va = b.luma[0][i];
                const double vb = b.luma[1][i];
                sa += va;
                sb += vb;
                saa += va * va;
                sbb += vb * vb;
                sab += va * vb;
                n += 1.0;
            }
        }
    }
    REQUIRE(n > 100.0);
    const double ma = sa / n, mb = sb / n;
    return (sab / n - ma * mb) / std::sqrt((saa / n - ma * ma) * (sbb / n - mb * mb));
}

/// A grid as a view.
render::WarpGridView viewOf(const render::ParallaxWarpGrid& g) {
    return render::WarpGridView{g.uv.data(), g.w, g.h, g.latMinRad, g.latMaxRad};
}

}  // namespace

// ===========================================================================
//  1. The rotation fit
// ===========================================================================

TEST_CASE("the rotation fit recovers a known rotation from a grid's raw cells", "[steady][lensalign]") {
    SECTION("ideal cells") {
        auto fit = render::fitLensRotation(rotationCells(kTrueW));
        REQUIRE(fit.ok());
        CHECK(angleBetweenDeg(fit.value().wRad, kTrueW) < 1e-4);
        CHECK(fit.value().angleDeg == Catch::Approx(rad2deg(kTrueW.norm())).margin(1e-4));
        CHECK(fit.value().residualRmsDeg < 1e-4);
        CHECK(fit.value().inliers == fit.value().cells);
    }
    SECTION("noise, a near object and a drifting sky in the way") {
        std::mt19937 rng(7);
        std::normal_distribution<double> noise(0.0, deg2rad(0.02));
        auto cells = rotationCells(kTrueW, [&](double lonDeg, double& east, double& north, float& gate) {
            east += noise(rng);
            north += noise(rng);
            // The wing: 30 deg of longitude whose flow follows a near object
            // (half a degree along the meridian) - the robust fit's outliers.
            if (lonDeg > 150.0 && lonDeg < 180.0) {
                north += deg2rad(0.5);
            }
            // Open sky: DIS drifts by degrees there, but the benefit gate did
            // not trust it, so the fit must not see it at all.
            if (lonDeg > -150.0 && lonDeg < -60.0) {
                east += deg2rad(3.0);
                gate = 0.0f;
            }
        });
        auto fit = render::fitLensRotation(cells);
        REQUIRE(fit.ok());
        INFO(render::describeLensRotation(fit.value()));
        CHECK(angleBetweenDeg(fit.value().wRad, kTrueW) < 0.005);
        // The near object's cells dropped out: fewer inliers than cells.
        CHECK(fit.value().inliers < fit.value().cells);
        CHECK(fit.value().residualRmsDeg < 0.05);
    }
}

TEST_CASE("the rotation fit refuses what is not a calibration residual", "[steady][lensalign]") {
    SECTION("too few trusted cells (open sky)") {
        auto cells = rotationCells(kTrueW, [](double, double&, double&, float& gate) { gate = 0.0f; });
        auto fit = render::fitLensRotation(cells);
        REQUIRE_FALSE(fit.ok());
        CHECK(fit.error().code == ErrorCode::Unsupported);
    }
    SECTION("the trusted cells cover too short an arc to pin every axis") {
        auto cells = rotationCells(kTrueW, [](double lonDeg, double&, double&, float& gate) {
            gate = (lonDeg > 10.0 && lonDeg < 22.0) ? 1.0f : 0.0f;
        });
        auto fit = render::fitLensRotation(cells);
        REQUIRE_FALSE(fit.ok());
        CHECK(fit.error().code == ErrorCode::Unsupported);
    }
    SECTION("the cells disagree with any single rotation") {
        std::mt19937 rng(11);
        std::normal_distribution<double> wild(0.0, deg2rad(1.0));
        auto cells = rotationCells(kTrueW, [&](double, double& east, double& north, float&) {
            east = wild(rng);
            north = wild(rng);
        });
        auto fit = render::fitLensRotation(cells);
        REQUIRE_FALSE(fit.ok());
    }
    SECTION("an implausibly large rotation") {
        auto fit = render::fitLensRotation(rotationCells(kTrueW * 10.0));  // 3.6 degrees
        REQUIRE_FALSE(fit.ok());
    }
    SECTION("malformed statistics") {
        render::ParallaxCellStats bad = rotationCells(kTrueW);
        bad.gate.pop_back();
        auto fit = render::fitLensRotation(bad);
        REQUIRE_FALSE(fit.ok());
        CHECK(fit.error().code == ErrorCode::InvalidArgument);
    }
}

TEST_CASE("the clip's rotation is the median of agreeing frames, and none when they disagree", "[steady][lensalign]") {
    render::LensRotationFit a, b, c;
    a.wRad = kTrueW;
    b.wRad = kTrueW + Vec3d{deg2rad(0.004), 0.0, 0.0};
    c.wRad = kTrueW - Vec3d{0.0, deg2rad(0.003), 0.0};
    auto combined = render::combineLensRotations({a, b, c});
    REQUIRE(combined.ok());
    CHECK(combined.value().fits == 3u);
    CHECK(angleBetweenDeg(combined.value().wRad, kTrueW) < 0.005);
    CHECK(combined.value().spreadDeg < 0.01);

    // One frame a tenth of a degree off: not one rigid rotation.
    render::LensRotationFit off = a;
    off.wRad = kTrueW + Vec3d{deg2rad(0.1), 0.0, 0.0};
    CHECK_FALSE(render::combineLensRotations({a, off, off}).ok());
    // A single frame is not enough by default ...
    CHECK_FALSE(render::combineLensRotations({a}).ok());
    // ... and no finite frame at all is nothing.
    render::LensRotationFit nan = a;
    nan.wRad = Vec3d{std::nan(""), 0.0, 0.0};
    CHECK_FALSE(render::combineLensRotations({nan, nan}).ok());
}

TEST_CASE("the fold turns half the rotation into each lens, in opposite senses", "[steady][lensalign]") {
    auto rig = makeSyntheticRig(512);
    REQUIRE(rig.ok());
    geom::LensRig folded = rig.value();
    REQUIRE(render::applyLensRotation(folded, kTrueW).ok());
    // The master samples body direction d at R(+w/2) d, the slave at R(-w/2) d.
    const Vec3d d = Vec3d{0.3, 0.1, 0.95}.normalized();
    const Mat3d plus = render::rotationFromVector(kTrueW * 0.5);
    const Mat3d minus = render::rotationFromVector(kTrueW * -0.5);
    const Vec3d wantMaster = rig.value().bodyToLens[geom::kMasterLens] * (plus * d);
    const Vec3d wantSlave = rig.value().bodyToLens[geom::kSlaveLens] * (minus * d);
    CHECK((folded.bodyToLens[geom::kMasterLens] * d - wantMaster).norm() < 1e-12);
    CHECK((folded.bodyToLens[geom::kSlaveLens] * d - wantSlave).norm() < 1e-12);
    // Still rotations.
    CHECK(folded.bodyToLens[geom::kMasterLens].determinant() == Catch::Approx(1.0).margin(1e-12));

    // Garbage never reaches the rig.
    geom::LensRig untouched = rig.value();
    CHECK_FALSE(render::applyLensRotation(untouched, Vec3d{std::nan(""), 0.0, 0.0}).ok());
    CHECK_FALSE(render::applyLensRotation(untouched, Vec3d{deg2rad(11.0), 0.0, 0.0}).ok());
    CHECK(untouched.bodyToLens[geom::kMasterLens].distance(rig.value().bodyToLens[geom::kMasterLens]) == 0.0);
}

TEST_CASE("the rotation fit recovers a known rotation through the real flow on synthetic fisheyes",
          "[steady][lensalign][synthetic]") {
    ThreadPool pool;
    auto calibration = makeSyntheticRig(1024);
    REQUIRE(calibration.ok());
    // The lenses as they really are: the calibration with the rotation folded
    // in.  The frames are rendered with THEM, the analysis sees only the
    // calibration - so the fit must recover exactly the fold that turns one
    // into the other.
    geom::LensRig truth = calibration.value();
    REQUIRE(render::applyLensRotation(truth, kTrueW).ok());
    const SynthPair frame = synthPair(truth, texturedSky, pool);

    geom::BlendParams blend;
    blend.useOcclusionMask = false;
    render::ParallaxWarpParams pw;
    pw.backend = render::FlowBackendKind::Classical;
    render::LensRotationParams rp;
    rp.minFits = 1;  // one synthetic frame
    const render::ClipFrameSource source = [&](std::uint32_t) { return Result<video::FramePair>(frame.pair); };
    auto measured = render::measureLensRotation(calibration.value(), blend, {0}, source, pw, rp, pool);
    REQUIRE(measured.ok());
    INFO("refusals: " << (measured.value().refusals.empty() ? "" : measured.value().refusals.front()) << " / "
                      << measured.value().reason);
    REQUIRE(measured.value().accepted);
    const render::LensRotationFit& fit = measured.value().fit;
    INFO(render::describeLensRotation(fit));
    CHECK(angleBetweenDeg(fit.wRad, kTrueW) < 0.02);
    CHECK(fit.angleDeg == Catch::Approx(rad2deg(kTrueW.norm())).margin(0.02));

    // Folded in, nothing is left to fit.
    geom::LensRig aligned = calibration.value();
    REQUIRE(render::applyLensRotation(aligned, fit.wRad).ok());
    auto again = render::measureLensRotation(aligned, blend, {0}, source, pw, rp, pool);
    REQUIRE(again.ok());
    if (again.value().accepted) {
        CHECK(again.value().fit.angleDeg < 0.02);
    }
}

// ===========================================================================
//  2. Sample frames and medians
// ===========================================================================

TEST_CASE("the sample frames depend on the clip alone", "[steady][clip]") {
    // A short clip: the exact targets, decoded straight through.
    CHECK(render::clipSampleFrames(65, {0, 60}, 9) ==
          std::vector<std::uint32_t>{0, 8, 16, 24, 32, 40, 48, 56, 64});
    CHECK(render::clipSampleFrames(65, {0, 60}, 3, 0.1, 0.9) == std::vector<std::uint32_t>{6, 32, 58});
    // A long clip: every target snapped to its nearest sync frame.
    std::vector<std::uint32_t> sync;
    for (std::uint32_t s = 0; s < 3600; s += 60) {
        sync.push_back(s);
    }
    const auto longClip = render::clipSampleFrames(3600, sync, 9);
    REQUIRE(longClip.size() == 9u);
    for (const std::uint32_t f : longClip) {
        CHECK(f % 60u == 0u);
    }
    CHECK(longClip.front() == 0u);
    CHECK(longClip.back() == 3540u);
    // Deterministic, degenerate inputs handled.
    CHECK(render::clipSampleFrames(3600, sync, 9) == longClip);
    CHECK(render::clipSampleFrames(0, sync, 9).empty());
    CHECK(render::clipSampleFrames(5, {}, 9) == std::vector<std::uint32_t>{0, 1, 2, 3, 4});
    CHECK(render::clipSampleFrames(100, {}, 1) == std::vector<std::uint32_t>{50});
}

TEST_CASE("a sample the decoder refuses has fixed substitutes between its neighbours", "[steady][clip]") {
    // A long clip: the neighbouring SYNC frames, nearest first, the later on a tie.
    std::vector<std::uint32_t> sync;
    for (std::uint32_t s = 0; s < 3600; s += 60) {
        sync.push_back(s);
    }
    const auto samples = render::clipSampleFrames(3600, sync, 9);
    REQUIRE(samples == std::vector<std::uint32_t>{0, 420, 900, 1320, 1800, 2220, 2700, 3120, 3540});
    CHECK(render::clipSampleAlternates(1800, 3600, sync, samples) == std::vector<std::uint32_t>{1860, 1740});
    CHECK(render::clipSampleAlternates(0, 3600, sync, samples) == std::vector<std::uint32_t>{60, 120});
    CHECK(render::clipSampleAlternates(3540, 3600, sync, samples) == std::vector<std::uint32_t>{3480, 3420});
    CHECK(render::clipSampleAlternates(1800, 3600, sync, samples, 1) == std::vector<std::uint32_t>{1860});
    // Never past a neighbouring sample: 420's substitutes stay inside (0, 900).
    for (const std::uint32_t f : render::clipSampleAlternates(420, 3600, sync, samples, 50)) {
        CHECK(f > 0u);
        CHECK(f < 900u);
    }

    // A short clip: the plain neighbouring frames.
    const auto shortSamples = render::clipSampleFrames(65, {0, 60}, 9);
    CHECK(render::clipSampleAlternates(8, 65, {0, 60}, shortSamples) == std::vector<std::uint32_t>{9, 7});
    CHECK(render::clipSampleAlternates(64, 65, {0, 60}, shortSamples) == std::vector<std::uint32_t>{63, 62});
    // Neighbours with no room between them, a frame that is not a sample,
    // a frame past the clip, no substitutes asked for: none.
    CHECK(render::clipSampleAlternates(2, 5, {}, render::clipSampleFrames(5, {}, 9)).empty());
    CHECK(render::clipSampleAlternates(10, 65, {0, 60}, shortSamples).empty());
    CHECK(render::clipSampleAlternates(70, 65, {0, 60}, shortSamples).empty());
    CHECK(render::clipSampleAlternates(8, 65, {0, 60}, shortSamples, 0).empty());
}

TEST_CASE("a per-clip measurement skips a sample it cannot decode and fails only below its minimum",
          "[steady][clip][synthetic]") {
    ThreadPool pool;
    auto rig = makeSyntheticRig(1024);
    REQUIRE(rig.ok());
    const SynthPair frame = synthPair(rig.value(), texturedSky, pool);
    geom::BlendParams blend;
    blend.useOcclusionMask = false;
    const std::vector<std::uint32_t> frames = render::clipSampleFrames(65, {}, 9);
    REQUIRE(frames.size() == 9u);
    // The decoder refuses `bad`; everything else decodes (the same picture).
    const auto sourceFailing = [&](std::vector<std::uint32_t> bad) {
        return render::ClipFrameSource([&frame, bad](std::uint32_t f) -> Result<video::FramePair> {
            if (std::find(bad.begin(), bad.end(), f) != bad.end()) {
                return Error{ErrorCode::Decoder, "presentation time mismatch"};
            }
            video::FramePair p = frame.pair;
            p.index = f;
            return p;
        });
    };
    const render::ClipFrameAlternates alternates = [&](std::uint32_t f) {
        return render::clipSampleAlternates(f, 65, {}, frames);
    };
    render::ClipSteadyParams params;
    params.parallax.backend = render::FlowBackendKind::Classical;
    params.seamOn = false;  // the grid and the verdict are enough to show the sampling

    SECTION("one replaced, one skipped: measured on the rest, and said so") {
        // 16 is refused, its first substitute 17 too, its second (15) decodes;
        // 40 and both its substitutes are refused.
        auto m = render::measureClipSteady(rig.value(), blend, frames, sourceFailing({16, 17, 40, 41, 39}), params,
                                           pool, {}, {}, alternates);
        REQUIRE(m.ok());
        CHECK(m.value().frames == std::vector<std::uint32_t>{0, 8, 15, 24, 32, 48, 56, 64});
        REQUIRE(m.value().sampleNotes.size() == 2u);
        CHECK(m.value().sampleNotes[0].find("measured frame 15 in its place") != std::string::npos);
        CHECK(m.value().sampleNotes[1].find("frame 40 could not be decoded") != std::string::npos);
        CHECK(m.value().sampleNotes[1].find("skipped") != std::string::npos);
    }
    SECTION("fewer than the minimum decode: an error naming every refusal") {
        auto m = render::measureClipSteady(rig.value(), blend, frames, sourceFailing({0, 8, 16, 24, 32}), params,
                                           pool);
        REQUIRE_FALSE(m.ok());
        CHECK(m.error().message.find("only 4 of 9") != std::string::npos);
        CHECK(m.error().message.find("frame 32 could not be decoded") != std::string::npos);
    }
    SECTION("the lens rotation: two of three are enough") {
        render::ParallaxWarpParams pw;
        pw.backend = render::FlowBackendKind::Classical;
        const std::vector<std::uint32_t> three{6, 32, 58};
        auto m = render::measureLensRotation(rig.value(), blend, three, sourceFailing({32, 33, 31}), pw, {}, pool, {},
                                             [&](std::uint32_t f) {
                                                 return render::clipSampleAlternates(f, 65, {}, three);
                                             });
        REQUIRE(m.ok());
        CHECK(m.value().frames == std::vector<std::uint32_t>{6, 58});
        CHECK(m.value().sampleNotes.size() == 1u);
        auto none = render::measureLensRotation(rig.value(), blend, three, sourceFailing({6, 32}), pw, {}, pool);
        CHECK_FALSE(none.ok());
    }
}

TEST_CASE("with the seam on, the clip correction is one mesh field: no table under it, its lines kept straight",
          "[steady][clip][synthetic][mesh]") {
    // [WP-M] One picture of a textured sky seen by both lenses with no
    // parallax, nine times: every sample's mesh is the same field, so their
    // median is that field, and the line pass over the nine samples' lines
    // (the same lines nine times) has nothing left to straighten.  The clip
    // correction is then exactly one field of the mesh's layout - no seam
    // table under it (0.5.1's guarded grid carried a table share), no
    // fallback table (there IS a field).
    ThreadPool pool;
    auto rig = makeSyntheticRig(1024);
    REQUIRE(rig.ok());
    const SynthPair frame = synthPair(rig.value(), texturedSky, pool);
    geom::BlendParams blend;
    blend.useOcclusionMask = false;
    const std::vector<std::uint32_t> frames = render::clipSampleFrames(65, {}, 9);
    const render::ClipFrameSource source = [&frame](std::uint32_t f) -> Result<video::FramePair> {
        video::FramePair p = frame.pair;
        p.index = f;
        return p;
    };
    render::ClipSteadyParams params;
    params.parallax.backend = render::FlowBackendKind::Classical;
    params.seamOn = true;
    // Each sample's own mesh, as it is published for the stand-ins.
    std::vector<std::shared_ptr<const render::ParallaxWarpGrid>> sampleFields;
    const render::ClipSampleGridFn onSample = [&](std::uint32_t, std::shared_ptr<const render::ParallaxWarpGrid> g) {
        sampleFields.push_back(std::move(g));
    };

    auto measured = render::measureClipSteady(rig.value(), blend, frames, source, params, pool, onSample);
    REQUIRE(measured.ok());
    const render::ClipSteady& c = measured.value();
    INFO("solved " << c.acceptedGrids << " of " << c.frames.size() << ", " << c.lines << " lines, residual "
                   << c.lineResidualBeforePx << " -> " << c.lineResidualAfterPx << " px");
    REQUIRE(c.grid != nullptr);
    REQUIRE(c.grid->valid());
    // Every sample solved, and published as it was.
    REQUIRE(c.acceptedGrids == c.frames.size());
    REQUIRE(sampleFields.size() == c.frames.size());
    REQUIRE(sampleFields.front() != nullptr);
    // The mesh's own layout: the clip field IS a mesh field.
    const render::MeshWarpParams mesh;
    CHECK(c.grid->w == mesh.meshCols);
    CHECK(c.grid->h == sampleFields.front()->h);
    // The line pass straightens, never bends.
    CHECK(c.lineResidualAfterPx <= c.lineResidualBeforePx + 1e-9);
    // Nine identical samples: the clip field is the samples' field.
    auto change = render::meanAbsGridChangeDeg(*c.grid, *sampleFields.front(), params.parallax.band.bandHalfDeg);
    REQUIRE(change.ok());
    INFO("clip field vs a sample's own: mean |difference| " << change.value() << " deg");
    CHECK(change.value() < 0.01);
    // A field exists, so there is no fallback table.
    CHECK(c.seamTable == nullptr);
}

TEST_CASE("the clip correction's medians are medians, and a median seam is a valid seam", "[steady][clip]") {
    SECTION("grid") {
        render::ParallaxWarpGrid a;
        a.w = 8;
        a.h = 4;
        a.latMinRad = 0.1f;
        a.latMaxRad = -0.1f;
        a.uv.assign(64, 0.0f);
        render::ParallaxWarpGrid b = a, c = a;
        for (std::size_t i = 0; i < a.uv.size(); ++i) {
            a.uv[i] = 1.0f;
            b.uv[i] = 5.0f;
            c.uv[i] = static_cast<float>(i);
        }
        auto m = render::clipParallaxGrid({&a, &b, &c, nullptr});
        REQUIRE(m.ok());
        for (std::size_t i = 0; i < m.value().uv.size(); ++i) {
            const float want = std::clamp(static_cast<float>(i), 1.0f, 5.0f);
            CHECK(m.value().uv[i] == want);
        }
        render::ParallaxWarpGrid other = a;
        other.latMaxRad = -0.2f;
        CHECK_FALSE(render::clipParallaxGrid({&a, &other}).ok());
        CHECK_FALSE(render::clipParallaxGrid({}).ok());
    }
    SECTION("seam table") {
        const std::vector<float> a{0.0f, 1.0f, 2.0f}, b{2.0f, 1.0f, 0.0f}, c{1.0f, 5.0f, 1.0f};
        auto m = render::clipSeamTable({&a, &b, &c});
        REQUIRE(m.ok());
        CHECK(m.value() == std::vector<float>{1.0f, 1.0f, 1.0f});
        const std::vector<float> shorter{1.0f};
        CHECK_FALSE(render::clipSeamTable({&a, &shorter}).ok());
    }
    SECTION("carved seam") {
        // Three seams that each move at most 2 rows (of 0.1 deg) per column;
        // their median must too.
        const std::uint32_t cols = 64;
        std::vector<render::BlendSeam> seams(3);
        std::mt19937 rng(5);
        std::uniform_int_distribution<int> step(-2, 2);
        for (render::BlendSeam& s : seams) {
            s.columns = cols;
            s.table.assign(cols * 2u, 0.0f);
            s.nearWeight.assign(cols, 0.5f);
            s.edgeRad = 0.01f;
            int row = 0;
            for (std::uint32_t c = 0; c < cols; ++c) {
                row = std::clamp(row + step(rng), -20, 20);
                s.table[c * 2u] = static_cast<float>(deg2rad(0.1 * row));
                s.table[c * 2u + 1u] = static_cast<float>(deg2rad(0.5));
            }
        }
        auto m = render::clipBlendSeam({&seams[0], &seams[1], &seams[2]});
        REQUIRE(m.ok());
        CHECK(m.value().valid());
        for (std::uint32_t c = 1; c < cols; ++c) {
            const double d = rad2deg(std::fabs(m.value().table[c * 2u] - m.value().table[(c - 1) * 2u]));
            CHECK(d <= 0.2 + 1e-5);
        }
    }
}

// ===========================================================================
//  3. Auto
// ===========================================================================

TEST_CASE("Auto holds a static near object still and follows one that moves", "[steady][auto]") {
    ThreadPool pool;
    render::ParallaxWarpParams pw;
    pw.backend = render::FlowBackendKind::Classical;
    const auto decide = [&](const std::function<double(std::uint32_t k, std::uint32_t col)>& disparity) {
        // Five samples, each with its own texture (the scene changes) and the
        // near object's disparity as given; far content has none.
        std::vector<render::LensBands> bands;
        std::vector<std::shared_ptr<render::ParallaxWarpGrid>> grids;
        for (std::uint32_t k = 0; k < 5; ++k) {
            bands.push_back(syntheticBands([&](std::uint32_t col) { return disparity(k, col); }, 100u + k));
            auto g = render::parallaxFromBands(bands.back(), pw, &pool);
            REQUIRE(g.ok());
            grids.push_back(std::make_shared<render::ParallaxWarpGrid>(std::move(g).value()));
        }
        std::vector<const render::ParallaxWarpGrid*> ptrs;
        for (const auto& g : grids) {
            ptrs.push_back(g.get());
        }
        auto clip = render::clipParallaxGrid(ptrs);
        REQUIRE(clip.ok());
        const render::WarpGridView clipView = viewOf(clip.value());
        render::SeamCorrection clipCorr;
        clipCorr.warp = &clipView;
        std::vector<render::WarpGridView> views;
        views.reserve(grids.size());
        std::vector<render::SteadySample> samples;
        for (std::uint32_t k = 0; k < 5; ++k) {
            views.push_back(viewOf(*grids[k]));
            render::SteadySample s;
            s.frame = k * 8u;
            s.bands = &bands[k];
            s.own.warp = &views.back();
            samples.push_back(s);
        }
        auto d = render::decideSteady(samples, clipCorr, render::SteadyDecisionParams{}, &pool);
        REQUIRE(d.ok());
        return d.value();
    };
    // A near object 4 rows (0.7 deg) of disparity wide, over 100 columns -
    // and a nearer one of 12 rows (2.1 deg, a metre away) for the moving
    // cases, where the gate must see its parallax above the noise.
    const auto object = [](std::uint32_t col, std::uint32_t start) {
        return (col >= start && col < start + 100u) ? 4.0 : 0.0;
    };
    const auto nearObject = [](std::uint32_t col, std::uint32_t start) {
        return (col >= start && col < start + 100u) ? 12.0 : 0.0;
    };

    SECTION("static: the same place in every sample (a wing, a helmet visor)") {
        const render::SteadyDecision d = decide([&](std::uint32_t, std::uint32_t col) { return object(col, 600); });
        INFO(render::describeSteadyDecision(d));
        CHECK(d.steady);
        CHECK(d.judged > 0u);  // the object was judged, not skipped
        CHECK(d.failed == 0u);
        // The own and clip corrections move the picture alike everywhere: a
        // static object's field IS the median's.
        for (const render::SteadySectorScore& r : d.scores) {
            INFO("frame " << r.frame << " sector " << r.sector);
            CHECK(r.fieldDiffDeg < 0.5);
        }
    }
    SECTION("moving: somewhere else in every sample (a person walking past)") {
        const render::SteadyDecision d =
            decide([&](std::uint32_t k, std::uint32_t col) { return nearObject(col, 300u + 350u * k); });
        INFO(render::describeSteadyDecision(d));
        CHECK_FALSE(d.steady);
        CHECK(d.failed > 0u);
        CHECK(d.worstKeep < 0.4);
        // The failures are geometric: where the object is, its own field
        // differs from the median by its parallax.
        CHECK(d.worstFieldDiffDeg >= 0.5);
    }
    SECTION("the geometric gate alone turns a moving object's failures into agreement") {
        // With the gate set above any possible difference, the same moving
        // object's NCC failures are all counted as agreed: the verdict then
        // rests on the NCC alone, as it did before the gate existed.  This
        // pins that the gate is what tells the two apart.
        std::vector<render::LensBands> bands;
        std::vector<std::shared_ptr<render::ParallaxWarpGrid>> grids;
        for (std::uint32_t k = 0; k < 5; ++k) {
            bands.push_back(
                syntheticBands([&](std::uint32_t col) { return nearObject(col, 300u + 350u * k); }, 100u + k));
            auto g = render::parallaxFromBands(bands.back(), pw, &pool);
            REQUIRE(g.ok());
            grids.push_back(std::make_shared<render::ParallaxWarpGrid>(std::move(g).value()));
        }
        std::vector<const render::ParallaxWarpGrid*> ptrs;
        for (const auto& g : grids) {
            ptrs.push_back(g.get());
        }
        auto clip = render::clipParallaxGrid(ptrs);
        REQUIRE(clip.ok());
        const render::WarpGridView clipView = viewOf(clip.value());
        render::SeamCorrection clipCorr;
        clipCorr.warp = &clipView;
        std::vector<render::WarpGridView> views;
        views.reserve(grids.size());
        std::vector<render::SteadySample> samples;
        for (std::uint32_t k = 0; k < 5; ++k) {
            views.push_back(viewOf(*grids[k]));
            render::SteadySample s;
            s.frame = k * 8u;
            s.bands = &bands[k];
            s.own.warp = &views.back();
            samples.push_back(s);
        }
        render::SteadyDecisionParams wide;
        wide.minFieldDiffDeg = 10.0;  // nothing differs by that much
        auto d = render::decideSteady(samples, clipCorr, wide, &pool);
        REQUIRE(d.ok());
        INFO(render::describeSteadyDecision(d.value()));
        CHECK(d.value().failed == 0u);
        CHECK(d.value().agreed > 0u);
        CHECK(d.value().steady);
        // And switched off (0), every NCC failure counts, as before.
        wide.minFieldDiffDeg = 0.0;
        auto off = render::decideSteady(samples, clipCorr, wide, &pool);
        REQUIRE(off.ok());
        CHECK(off.value().failed > 0u);
        CHECK(off.value().agreed == 0u);
        CHECK_FALSE(off.value().steady);
    }
    SECTION("nothing near at all") {
        const render::SteadyDecision d = decide([](std::uint32_t, std::uint32_t) { return 0.0; });
        INFO(render::describeSteadyDecision(d));
        CHECK(d.steady);
    }
}

TEST_CASE("the geometric gate tells a texture loss from a moved object, exactly", "[steady][auto]") {
    // Hand-made 1-D tables, so the geometry is known to the digit: every
    // sample's own table and the clip's table.  The bands are a different
    // random texture per sample, which is what makes the NCC lose when a
    // table shifts it against the other lens.
    ThreadPool pool;
    constexpr std::uint32_t kSamples = 4;
    std::vector<render::LensBands> bands;
    for (std::uint32_t k = 0; k < kSamples; ++k) {
        // The object: 0.7 deg of disparity over columns 600-700 in every sample.
        bands.push_back(syntheticBands([](std::uint32_t col) { return (col >= 600u && col < 700u) ? 4.0 : 0.0; },
                                       300u + k));
    }
    const auto tableWith = [](double deg, std::uint32_t c0, std::uint32_t c1) {
        std::vector<float> t(2048, 0.0f);
        for (std::uint32_t c = c0; c < c1; ++c) {
            t[c] = static_cast<float>(deg);
        }
        return t;
    };
    const std::vector<float> clipTable = tableWith(0.7, 600, 700);   // the clip's: the object's parallax
    const std::vector<float> sameTable = tableWith(0.7, 600, 700);   // an own table that agrees with it
    const std::vector<float> movedTable = tableWith(0.7, 1200, 1300);  // an own table that put the object elsewhere
    render::SeamCorrection clip;
    clip.seamShiftDeg = &clipTable;

    SECTION("own tables identical to the clip's: nothing can fail") {
        std::vector<render::SteadySample> samples;
        for (std::uint32_t k = 0; k < kSamples; ++k) {
            render::SteadySample s;
            s.frame = k * 8u;
            s.bands = &bands[k];
            s.own.seamShiftDeg = &sameTable;
            samples.push_back(s);
        }
        auto d = render::decideSteady(samples, clip, render::SteadyDecisionParams{}, &pool);
        REQUIRE(d.ok());
        INFO(render::describeSteadyDecision(d.value()));
        CHECK(d.value().steady);
        CHECK(d.value().failed == 0u);
        for (const render::SteadySectorScore& r : d.value().scores) {
            CHECK(r.fieldDiffDeg == Catch::Approx(0.0).margin(1e-6));
        }
    }
    SECTION("an own table that moves the object: the difference is its parallax, and it fails") {
        // One sample's own correction has the object 0.7 deg at columns
        // 1200-1300 (where the clip table has none) and none at 600-700
        // (where the clip has 0.7): both sectors differ by 0.7 deg.
        std::vector<render::SteadySample> samples;
        for (std::uint32_t k = 0; k < kSamples; ++k) {
            render::SteadySample s;
            s.frame = k * 8u;
            s.bands = &bands[k];
            s.own.seamShiftDeg = (k == 1) ? &movedTable : &sameTable;
            samples.push_back(s);
        }
        auto d = render::decideSteady(samples, clip, render::SteadyDecisionParams{}, &pool);
        REQUIRE(d.ok());
        INFO(render::describeSteadyDecision(d.value()));
        double largest = 0.0;
        for (const render::SteadySectorScore& r : d.value().scores) {
            if (r.frame == 8u) {
                largest = std::max(largest, r.fieldDiffDeg);
            } else {
                CHECK(r.fieldDiffDeg == Catch::Approx(0.0).margin(1e-6));
            }
        }
        // A sector wholly inside the moved object's columns differs by
        // exactly the object's parallax; the sector grid is 64 columns wide
        // (2048 / 32) so columns 1200-1300 cover sector 18 completely.
        CHECK(largest == Catch::Approx(0.7).margin(0.02));
        // With the gate at its default the moved sectors are failures (they
        // differ by 0.7 deg); with the gate above that they are "agreed".
        render::SteadyDecisionParams wide;
        wide.minFieldDiffDeg = 2.0;
        auto agreed = render::decideSteady(samples, clip, wide, &pool);
        REQUIRE(agreed.ok());
        CHECK(agreed.value().failed == 0u);
        CHECK(agreed.value().agreed == d.value().failed + d.value().agreed);
        CHECK(agreed.value().judged == d.value().judged);
    }
}

TEST_CASE("a moment's field renders only where it beats the clip field", "[steady][auto][prefer]") {
    ThreadPool pool;
    const render::MeshWarpParams mp;
    auto zeroLayout = render::meshWarpLayout(mp);
    REQUIRE(zeroLayout.ok());
    const render::ParallaxWarpGrid zero = zeroLayout.value();
    // A table of `deg` over band columns [c0, c1), 0 elsewhere, lifted into the mesh.
    const auto liftOf = [&](double deg, std::uint32_t c0, std::uint32_t c1) {
        std::vector<float> t(2048, 0.0f);
        for (std::uint32_t c = c0; c < c1; ++c) {
            t[c] = static_cast<float>(deg);
        }
        auto g = render::liftSeamTable(t, mp);
        REQUIRE(g.ok());
        return g.value();
    };
    // Mean |dLat| (radians) of a field's vertices over mesh columns whose
    // centre lies in band columns [c0, c1), on the middle row.
    const auto meanAbsDLat = [&](const render::ParallaxWarpGrid& g, std::uint32_t c0, std::uint32_t c1) {
        double s = 0.0;
        int k = 0;
        const std::uint32_t mid = g.h / 2u;
        for (std::uint32_t vx = 0; vx < g.w; ++vx) {
            const double col = (static_cast<double>(vx) + 0.5) * 2048.0 / g.w;
            if (col < c0 || col >= c1) {
                continue;
            }
            s += std::fabs(static_cast<double>(g.uv[(static_cast<std::size_t>(mid) * g.w + vx) * 2u + 1u]));
            ++k;
        }
        return k ? s / k : 0.0;
    };

    SECTION("a near object the clip field does not know: the moment's field renders there, the clip elsewhere") {
        // 0.7 deg of parallax over columns 600-700; the clip field has none.
        // syntheticBands' positive disparity puts lens 1's copy HIGHER in the
        // band (lens 1 at y + d/2 of the texture), the opposite of a real near
        // object's sign, so the table that lines it up is the negative one.
        const render::LensBands b =
            syntheticBands([](std::uint32_t col) { return (col >= 600u && col < 700u) ? 4.0 : 0.0; }, 11u);
        const render::ParallaxWarpGrid own = liftOf(-0.7, 600, 700);
        render::ClipPreferenceReport rep;
        auto out = render::preferClipCorrection(b, own, zero, {}, &pool, &rep);
        REQUIRE(out.ok());
        INFO(rep.summary());
        CHECK(rep.ownCells > 0u);
        // Over the object the moment's field is kept whole ...
        CHECK(meanAbsDLat(out.value(), 620, 680) == Catch::Approx(meanAbsDLat(own, 620, 680)).epsilon(0.02));
        CHECK(meanAbsDLat(own, 620, 680) > 0.0);
        // ... and far from it nothing moves (both fields are zero there).
        CHECK(meanAbsDLat(out.value(), 1200, 1400) == 0.0);
    }
    SECTION("a moment's field one period off on a repeated structure: the clip field stays") {
        // A pattern repeating every 8 band rows along the epipolar direction,
        // at no parallax; the moment's field claims one whole period (1.41
        // deg) over columns 600-700 - it lines the period up as well as zero
        // does, so it cannot earn its way in.
        render::LensBands b = syntheticBands([](std::uint32_t) { return 0.0; }, 13u);
        std::mt19937 rng(17u);
        std::normal_distribution<float> noise(0.0f, 0.004f);
        for (std::uint32_t y = 0; y < b.h; ++y) {
            for (std::uint32_t x = 0; x < b.w; ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * b.w + x;
                const float stripe = 0.2f * std::sin(2.0f * static_cast<float>(kPi) * static_cast<float>(y) / 8.0f);
                b.luma[0][i] = 0.5f + stripe + noise(rng);
                b.luma[1][i] = 0.5f + stripe + noise(rng);
            }
        }
        const double periodDeg = 8.0 * 180.0 / 1024.0;
        const render::ParallaxWarpGrid own = liftOf(periodDeg, 600, 700);
        render::ClipPreferenceReport rep;
        auto out = render::preferClipCorrection(b, own, zero, {}, &pool, &rep);
        REQUIRE(out.ok());
        INFO(rep.summary());
        CHECK(meanAbsDLat(own, 620, 680) > deg2rad(0.5));
        CHECK(meanAbsDLat(out.value(), 620, 680) < 0.1 * meanAbsDLat(own, 620, 680));
    }
    SECTION("the same near object on a thin overlap: the clip field holds") {
        // The first section's object, but in a mount arc: over columns
        // 520-780 the occlusion polygons leave the lenses 15 co-visible rows
        // of the band's 68 (lens 0 masked above, lens 1 below), as Hide Mount
        // leaves them along a car clip's mount arc.  The residual rule alone
        // would let the moment's field in; the coverage ramp keeps the clip.
        render::LensBands b =
            syntheticBands([](std::uint32_t col) { return (col >= 600u && col < 700u) ? 4.0 : 0.0; }, 11u);
        for (std::uint32_t r = 0; r < b.h; ++r) {
            for (std::uint32_t c = 520; c < 780; ++c) {
                const std::size_t i = static_cast<std::size_t>(r) * b.w + c;
                if (r < 26u) {
                    b.alpha[0][i] = 0.0f;
                }
                if (r >= 41u) {
                    b.alpha[1][i] = 0.0f;
                }
            }
        }
        const render::ParallaxWarpGrid own = liftOf(-0.7, 600, 700);
        render::ClipPreferenceReport rep;
        auto out = render::preferClipCorrection(b, own, zero, {}, &pool, &rep);
        REQUIRE(out.ok());
        INFO(rep.summary());
        CHECK(rep.thinCells > 0u);
        CHECK(meanAbsDLat(own, 620, 680) > 0.0);
        CHECK(meanAbsDLat(out.value(), 620, 680) == 0.0);
        // The ramp is a parameter: with no coverage required the residuals
        // decide again and the moment's field is back over the object.
        render::ClipPreferenceParams anyOverlap;
        anyOverlap.minCoverage = 0.0;
        anyOverlap.fullCoverage = 1e-6;
        auto ruled = render::preferClipCorrection(b, own, zero, anyOverlap, &pool);
        REQUIRE(ruled.ok());
        CHECK(meanAbsDLat(ruled.value(), 620, 680) > 0.5 * meanAbsDLat(own, 620, 680));
    }
    SECTION("the same field from the clip and the moment: exactly that field") {
        const render::LensBands b =
            syntheticBands([](std::uint32_t col) { return (col >= 600u && col < 700u) ? 4.0 : 0.0; }, 19u);
        const render::ParallaxWarpGrid both = liftOf(-0.7, 600, 700);
        auto out = render::preferClipCorrection(b, both, both, {}, &pool);
        REQUIRE(out.ok());
        for (std::size_t k = 0; k < both.uv.size(); ++k) {
            REQUIRE(out.value().uv[k] == Catch::Approx(both.uv[k]).margin(1e-9));
        }
    }
    SECTION("malformed input is refused") {
        const render::LensBands b = syntheticBands([](std::uint32_t) { return 0.0; }, 23u);
        render::ParallaxWarpGrid other = zero;
        other.w = zero.w / 2u;
        other.uv.resize(static_cast<std::size_t>(other.w) * other.h * 2u);
        CHECK_FALSE(render::preferClipCorrection(b, zero, other).ok());
        render::ClipPreferenceParams bad;
        bad.fullAdvantage = bad.minAdvantage;
        CHECK_FALSE(render::preferClipCorrection(b, zero, zero, bad).ok());
        render::ClipPreferenceParams badCoverage;
        badCoverage.fullCoverage = 1.5;
        CHECK_FALSE(render::preferClipCorrection(b, zero, zero, badCoverage).ok());
        badCoverage.fullCoverage = std::nan("");
        CHECK_FALSE(render::preferClipCorrection(b, zero, zero, badCoverage).ok());
        render::LensBands empty;
        CHECK_FALSE(render::preferClipCorrection(empty, zero, zero).ok());
    }
}

TEST_CASE("correctionDisplacement reads a table and a grid the way the bands are resampled", "[steady][auto]") {
    // A band with a 1-D table of 1 degree over its first half and 0 over
    // the rest: the displacement is 1 deg of full disparity (rows, master
    // south) there and nothing elsewhere; a grid of a constant half
    // displacement reads as twice that in both axes.
    const render::LensBands b = syntheticBands([](std::uint32_t) { return 0.0; }, 7u);
    std::vector<float> table(256, 0.0f);
    for (std::size_t c = 0; c < 128; ++c) {
        table[c] = 1.0f;
    }
    render::SeamCorrection withTable;
    withTable.seamShiftDeg = &table;
    auto moved = render::correctionDisplacement(b, withTable);
    REQUIRE(moved.ok());
    const render::CorrectionDisplacement& m = moved.value();
    REQUIRE(m.w == b.w);
    REQUIRE(m.h == b.h);
    const double rowsPerDeg = static_cast<double>(b.mapH) / 180.0;
    const std::size_t mid = static_cast<std::size_t>(b.h / 2) * b.w;
    CHECK(m.dx[mid + 100] == 0.0f);
    CHECK(m.dy[mid + 100] == Catch::Approx(rowsPerDeg).margin(1e-3));
    CHECK(m.dy[mid + b.w - 100] == 0.0f);
    // An empty correction moves nothing.
    auto none = render::correctionDisplacement(b, render::SeamCorrection{});
    REQUIRE(none.ok());
    CHECK(none.value().dx[mid + 100] == 0.0f);
    CHECK(none.value().dy[mid + 100] == 0.0f);
    // A grid: a constant half displacement of (0.1, -0.2) deg in (lon, lat)
    // over the whole band reads as (0.2, +0.4) deg of full disparity - a
    // latitude step south is a positive row step.
    render::ParallaxWarpGrid g;
    g.w = 8;
    g.h = 4;
    g.latMinRad = static_cast<float>(deg2rad(-12.0));
    g.latMaxRad = static_cast<float>(deg2rad(12.0));
    g.uv.assign(static_cast<std::size_t>(g.w) * g.h * 2u, 0.0f);
    for (std::size_t k = 0; k < static_cast<std::size_t>(g.w) * g.h; ++k) {
        g.uv[k * 2u] = static_cast<float>(deg2rad(0.1));
        g.uv[k * 2u + 1u] = static_cast<float>(deg2rad(-0.2));
    }
    const render::WarpGridView view = viewOf(g);
    render::SeamCorrection withGrid;
    withGrid.warp = &view;
    auto gridMove = render::correctionDisplacement(b, withGrid);
    REQUIRE(gridMove.ok());
    const double colsPerDeg = static_cast<double>(b.w) / 360.0;
    CHECK(gridMove.value().dx[mid + 100] == Catch::Approx(0.2 * colsPerDeg).margin(1e-2));
    CHECK(gridMove.value().dy[mid + 100] == Catch::Approx(0.4 * rowsPerDeg).margin(1e-2));
}

TEST_CASE("Auto tolerates a few small failures, never many or large ones", "[steady][auto]") {
    const render::SteadyDecisionParams p;
    // Nothing failed: steady, as before the tolerance existed.
    CHECK(render::steadyWithinTolerance(23, 0, 0.0, p));
    CHECK(render::steadyWithinTolerance(0, 0, 0.0, p));
    // 5 % of the judged sectors, rounded down: 77 judged tolerate 3 ...
    CHECK(render::steadyWithinTolerance(77, 3, 0.09, p));
    CHECK_FALSE(render::steadyWithinTolerance(77, 4, 0.05, p));
    // ... 20 tolerate one, 19 none.
    CHECK(render::steadyWithinTolerance(20, 1, 0.01, p));
    CHECK_FALSE(render::steadyWithinTolerance(19, 1, 0.01, p));
    // A rare failure that loses more than the sample's own largest kept loss is no transient.
    CHECK_FALSE(render::steadyWithinTolerance(77, 1, 0.15, p));
    // A user's car-mounted 8K clips (measured): follows scene, as they should.
    CHECK_FALSE(render::steadyWithinTolerance(77, 6, 0.152, p));
    CHECK_FALSE(render::steadyWithinTolerance(105, 11, 0.663, p));
    // Garbage tolerates nothing.
    CHECK_FALSE(render::steadyWithinTolerance(77, 1, std::nan(""), p));
    CHECK_FALSE(render::steadyWithinTolerance(2, 3, 0.0, p));
    render::SteadyDecisionParams bad;
    bad.maxFailedFraction = std::nan("");
    CHECK_FALSE(render::steadyWithinTolerance(77, 1, 0.01, bad));
    // decideSteady refuses the tolerance out of range.
    bad = render::SteadyDecisionParams{};
    bad.maxFailedLoss = -0.1;
    CHECK_FALSE(render::decideSteady({}, render::SeamCorrection{}, bad).ok());

    // The log line says when failures were tolerated.
    render::SteadyDecision d;
    d.judged = 40;
    d.failed = 1;
    d.worstFailedLoss = 0.05;
    d.steady = true;
    CHECK(render::describeSteadyDecision(d).find("within the tolerance") != std::string::npos);
}

TEST_CASE("decideSteady refuses malformed input", "[steady][auto]") {
    render::SteadySample s;
    s.bands = nullptr;
    CHECK_FALSE(render::decideSteady({s}, render::SeamCorrection{}, render::SteadyDecisionParams{}).ok());
    render::SteadyDecisionParams bad;
    bad.sectors = 0;
    CHECK_FALSE(render::decideSteady({}, render::SeamCorrection{}, bad).ok());
    bad = render::SteadyDecisionParams{};
    bad.maxLoss = std::nan("");
    CHECK_FALSE(render::decideSteady({}, render::SeamCorrection{}, bad).ok());
    bad = render::SteadyDecisionParams{};
    bad.minFieldDiffDeg = -1.0;
    CHECK_FALSE(render::decideSteady({}, render::SeamCorrection{}, bad).ok());
    bad.minFieldDiffDeg = std::nan("");
    CHECK_FALSE(render::decideSteady({}, render::SeamCorrection{}, bad).ok());
    // Nothing to judge is steady.
    auto none = render::decideSteady({}, render::SeamCorrection{}, render::SteadyDecisionParams{});
    REQUIRE(none.ok());
    CHECK(none.value().steady);
}

// ===========================================================================
//  4. The clip correction on the sample clip
// ===========================================================================

TEST_CASE("on the sample clip the lens rotation is 0.36 deg, the same all through, and aligns the ground",
          "[steady][lensalign][sample]") {
    OSV_REQUIRE_SAMPLE();
    auto clip = openSample();
    REQUIRE(clip.ok());
    auto reader = video::DualStreamReader::open(osvtest::sampleOsv(), clip.value().format);
    REQUIRE(reader.ok());
    ThreadPool pool;
    const geom::BlendParams blend;
    const std::vector<std::uint32_t> frames =
        render::clipSampleFrames(reader.value().frameCount(), clip.value().sync, render::kLensRotationSamples, 0.1,
                                 0.9);
    REQUIRE(frames == std::vector<std::uint32_t>{6, 32, 58});
    render::ParallaxWarpParams pw;
    pw.backend = render::FlowBackendKind::Classical;
    const render::ClipFrameSource source = [&](std::uint32_t f) { return reader.value().read(f); };
    auto measured = render::measureLensRotation(clip.value().rig, blend, frames, source, pw, {}, pool);
    REQUIRE(measured.ok());
    REQUIRE(measured.value().accepted);
    const render::LensRotationFit& fit = measured.value().fit;
    INFO(render::describeLensRotation(fit));
    // The research measured 0.353-0.377 deg from three flows (AI_STITCHING.md 3.3).
    CHECK(fit.angleDeg > 0.33);
    CHECK(fit.angleDeg < 0.40);
    CHECK(fit.fits == 3u);
    CHECK(fit.spreadDeg < 0.02);

    // Frame 32's ground, no grid at all: 0.37 through the calibration alone.
    auto pair = reader.value().read(32);
    REQUIRE(pair.ok());
    geom::LensRig aligned = clip.value().rig;
    REQUIRE(render::applyLensRotation(aligned, fit.wRad).ok());
    const double before = regionNcc(clip.value().rig, pair.value(), blend, nullptr, 1110, 1700, pool);
    const double after = regionNcc(aligned, pair.value(), blend, nullptr, 1110, 1700, pool);
    INFO("ground NCC, no grid: calibration " << before << ", rotation folded " << after);
    CHECK(before < 0.5);
    CHECK(after > 0.86);
}

TEST_CASE("on the sample clip the steady correction keeps each frame's alignment while nothing moves",
          "[steady][clip][sample]") {
    OSV_REQUIRE_SAMPLE();
    auto clip = openSample();
    REQUIRE(clip.ok());
    auto reader = video::DualStreamReader::open(osvtest::sampleOsv(), clip.value().format);
    REQUIRE(reader.ok());
    ThreadPool pool;
    const geom::BlendParams blend;
    render::ClipSteadyParams params;
    params.parallax.backend = render::FlowBackendKind::Classical;
    const std::vector<std::uint32_t> frames =
        render::clipSampleFrames(reader.value().frameCount(), clip.value().sync, render::kClipSteadySamples);
    REQUIRE(frames.size() == 9u);

    // Measured twice from sources that have been read in different orders:
    // the correction is a function of the sample frames alone.
    std::map<std::uint32_t, video::FramePair> decoded;
    for (const std::uint32_t f : frames) {
        auto p = reader.value().read(f);
        REQUIRE(p.ok());
        decoded.emplace(f, std::move(p).value());
    }
    const render::ClipFrameSource fromMap = [&](std::uint32_t f) -> Result<video::FramePair> {
        return decoded.at(f);
    };
    // Each sample's own mesh, kept as it is published: what the per-bucket
    // schedule renders its bucket with, and so what the clip field is held
    // against below.
    std::map<std::uint32_t, std::shared_ptr<const render::ParallaxWarpGrid>> own;
    const render::ClipSampleGridFn onSample = [&own](std::uint32_t f,
                                                     std::shared_ptr<const render::ParallaxWarpGrid> g) {
        own.emplace(f, std::move(g));
    };
    auto a = render::measureClipSteady(clip.value().rig, blend, frames, fromMap, params, pool, onSample);
    (void)reader.value().read(64);  // move the reader somewhere else first
    (void)reader.value().read(3);
    const render::ClipFrameSource fromReader = [&](std::uint32_t f) { return reader.value().read(f); };
    auto b = render::measureClipSteady(clip.value().rig, blend, frames, fromReader, params, pool);
    REQUIRE(a.ok());
    REQUIRE(b.ok());
    REQUIRE(a.value().grid);
    REQUIRE(b.value().grid);
    CHECK(a.value().grid->uv == b.value().grid->uv);
    REQUIRE(a.value().seam);
    REQUIRE(b.value().seam);
    CHECK(a.value().seam->table == b.value().seam->table);
    CHECK(a.value().acceptedGrids == 9u);
    INFO(render::describeSteadyDecision(a.value().decision));
    CHECK(a.value().decision.steady);  // a rigid mount: Auto holds it still

    // Every sample solved a mesh of its own (acceptedGrids said 9 above).
    for (const std::uint32_t f : frames) {
        REQUIRE(own.count(f) == 1u);
        REQUIRE(own.at(f) != nullptr);
    }

    // Frames 0 / 32 / 64: the clip field aligns the ground and the wing as
    // well as each frame's own mesh, rendered through the kernel here.
    const render::WarpGridView clipView = viewOf(*a.value().grid);
    for (const std::uint32_t f : {0u, 32u, 64u}) {
        const render::WarpGridView ownView = viewOf(*own.at(f));
        const video::FramePair& pair = decoded.at(f);
        const double groundOwn = regionNcc(clip.value().rig, pair, blend, &ownView, 1110, 1700, pool);
        const double groundClip = regionNcc(clip.value().rig, pair, blend, &clipView, 1110, 1700, pool);
        const double wingOwn = regionNcc(clip.value().rig, pair, blend, &ownView, 1880, 2040, pool);
        const double wingClip = regionNcc(clip.value().rig, pair, blend, &clipView, 1880, 2040, pool);
        INFO("frame " << f << ": ground own " << groundOwn << " clip " << groundClip << ", wing own " << wingOwn
                      << " clip " << wingClip);
        CHECK(groundClip > groundOwn - 0.005);
        CHECK(wingClip > wingOwn - 0.03);
    }

    // What the per-bucket schedule moves: consecutive samples' meshes differ
    // by many pixels at the nacelle (the glide spreads it over 8 frames); the
    // clip field is one mesh for every frame, so nothing is left to move.
    double worstPx = 0.0;
    std::size_t cells = 0;
    for (std::size_t k = 1; k < frames.size(); ++k) {
        const render::ParallaxWarpGrid& g0 = *own.at(frames[k - 1]);
        const render::ParallaxWarpGrid& g1 = *own.at(frames[k]);
        REQUIRE(g0.uv.size() == g1.uv.size());
        REQUIRE(g0.h > 1u);
        for (std::uint32_t r = 0; r < g0.h; ++r) {
            // The measured band only, not the fade to zero beyond it.  By
            // latitude: a mesh has 13 rows in all, so the old grid's count of
            // fade rows (decayRows, 8 a side) would skip every one of them.
            const double span = static_cast<double>(g0.latMaxRad) - g0.latMinRad;
            const double lat = rad2deg(g0.latMinRad + span * r / (g0.h - 1u));
            if (std::fabs(lat) > params.parallax.band.bandHalfDeg + 1e-3) {
                continue;
            }
            for (std::uint32_t c = 0; c < g0.w; ++c) {
                const double lon = c * 360.0 / g0.w - 180.0;
                if (lon < 150.5 || lon > 178.7) {
                    continue;
                }
                const std::size_t i = (static_cast<std::size_t>(r) * g0.w + c) * 2u;
                const double du = static_cast<double>(g1.uv[i]) - g0.uv[i];
                const double dv = static_cast<double>(g1.uv[i + 1]) - g0.uv[i + 1];
                worstPx = std::max(worstPx, rad2deg(std::hypot(du, dv)) * 6000.0 / 360.0);
                ++cells;
            }
        }
    }
    INFO("largest bucket-to-bucket change of the wing mesh: " << worstPx << " px at 6K over " << cells << " cells");
    REQUIRE(cells > 0u);  // no cells would read as nothing moving
    CHECK(worstPx > 4.0);
}
