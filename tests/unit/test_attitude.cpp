// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Tests for the attitude side of osv_geom: AttitudeTrack (sparse / dense
// placement, slerp lookup, IMU clock fit), ConventionProbe and the
// stabilisation corrections.  The [sample] cases read the sample clip and
// SKIP when it is absent; everything else runs on synthetic data.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "SynthOsmo360II.h"
#include "TestSample.h"

#include "osv/container/OsvFile.h"
#include "osv/core/Math.h"
#include "osv/geom/AttitudeTrack.h"
#include "osv/geom/ConventionProbe.h"
#include "osv/geom/LensRig.h"
#include "osv/geom/Stabilization.h"
#include "osv/geom/StreamScaling.h"
#include "osv/meta/CalibrationSelector.h"
#include "osv/meta/MetadataTrack.h"
#include "osv/meta/Types.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace osv;
using namespace osv::geom;

namespace {

/// Frame period of the 59.94 fps sample clip (us).
constexpr double kFramePeriodUs = 1001.0 * 1.0e6 / 60000.0;

/// Open the sample clip and load its primary metadata track.  Both results
/// are checked so a failure is reported at the call site.  The pair lives
/// on the heap because the MetadataTrack keeps a pointer to the OsvFile it
/// was loaded from, so the two must never be moved apart.
struct SampleMeta {
    OsvFile file;
    meta::MetadataTrack track;
};

std::unique_ptr<SampleMeta> openSample(const std::filesystem::path& path) {
    auto s = std::make_unique<SampleMeta>();
    auto file = OsvFile::open(path);
    REQUIRE(file.ok());
    s->file = std::move(file).value();
    auto track = meta::MetadataTrack::load(s->file);
    REQUIRE(track.ok());
    s->track = std::move(track).value();
    return s;
}

std::unique_ptr<SampleMeta> openSample() { return openSample(osvtest::sampleOsv()); }

/// The reading 0.4.x / 0.5.0 levelled with: the plain XYZW, body -> world,
/// -Y up.  Kept to show what the 0.5.1 reading replaces.
constexpr AttitudeConvention kReading050{QuatOrder::XYZW, AttitudeSense::BodyToWorld, WorldUp::NegY, false};

/// Encode a worldFromBody rotation into the four stored floats so that
/// reading them under `conv` reproduces it (the inverse of
/// worldFromBodyQuat()).  Used to synthesise probe data with a known truth.
meta::Quaternion encode(const Quatd& worldFromBodyIn, const AttitudeConvention& conv) {
    // Undo the rig relabelling first: worldFromBodyQuat maps the IMU's
    // (w; x, y, z) to the rig's (w; y, -z, -x), so the inverse takes the
    // rig's (w; x, y, z) back to (w; -z, x, -y).
    const Quatd worldFromBody =
        conv.rigAxes ? Quatd{worldFromBodyIn.w, -worldFromBodyIn.z, worldFromBodyIn.x, -worldFromBodyIn.y}
                     : worldFromBodyIn;
    // The stored rotation is either body->world or world->body.
    const Quatd stored = (conv.sense == AttitudeSense::WorldToBody) ? worldFromBody.conj() : worldFromBody;
    meta::Quaternion q;
    q.present = true;
    if (conv.order == QuatOrder::WXYZ) {
        q.w = static_cast<float>(stored.w);
        q.x = static_cast<float>(stored.x);
        q.y = static_cast<float>(stored.y);
        q.z = static_cast<float>(stored.z);
    } else {
        // toQuatdXYZW() reads the stored (w, x, y, z) fields as (x, y, z, w).
        q.w = static_cast<float>(stored.x);
        q.x = static_cast<float>(stored.y);
        q.y = static_cast<float>(stored.z);
        q.z = static_cast<float>(stored.w);
    }
    return q;
}

/// Uniformly distributed random unit quaternion.
Quatd randomQuat(std::mt19937_64& rng) {
    std::normal_distribution<double> gauss(0.0, 1.0);
    return Quatd{gauss(rng), gauss(rng), gauss(rng), gauss(rng)}.normalized();
}

bool sameConvention(const AttitudeConvention& a, const AttitudeConvention& b) {
    return a.order == b.order && a.sense == b.sense && a.up == b.up && a.rigAxes == b.rigAxes;
}

/// The up axis with its sign reversed (Y <-> -Y, Z <-> -Z).
WorldUp oppositeUp(WorldUp up) {
    switch (up) {
        case WorldUp::Y: return WorldUp::NegY;
        case WorldUp::NegY: return WorldUp::Y;
        case WorldUp::Z: return WorldUp::NegZ;
        case WorldUp::NegZ: return WorldUp::Z;
    }
    return up;
}

/// True when the two readings decode the quaternion identically and differ at
/// most in the sign of the up axis. A gravity probe cannot tell +up with +g
/// from -up with -g (the stored quaternions and the measured vectors are the
/// same numbers), so that pair counts as one recovered convention.
bool sameUpToSign(const AttitudeConvention& a, const AttitudeConvention& b) {
    return a.order == b.order && a.sense == b.sense && a.rigAxes == b.rigAxes &&
           (a.up == b.up || a.up == oppositeUp(b.up));
}

}  // namespace

// -----------------------------------------------------------------------------
//  Convention helpers
// -----------------------------------------------------------------------------
TEST_CASE("Attitude convention helpers round trip through encode()", "[attitude]") {
    std::mt19937_64 rng(11u);
    // Every plain reading, and each of them with the rig relabelling (the
    // default among them).
    std::vector<AttitudeConvention> all = ConventionProbe::candidates();
    for (const AttitudeConvention& plain : ConventionProbe::candidates()) {
        REQUIRE_FALSE(plain.rigAxes);
        AttitudeConvention rig = plain;
        rig.rigAxes = true;
        all.push_back(rig);
    }
    REQUIRE(all.size() == 32);
    for (const AttitudeConvention& conv : all) {
        for (int n = 0; n < 50; ++n) {
            const Quatd truth = randomQuat(rng);
            const meta::Quaternion stored = encode(truth, conv);
            const Quatd decoded = worldFromBodyQuat(stored, conv);
            // float storage limits the agreement to ~1e-7 rad.
            REQUIRE(decoded.angleTo(truth) < 1e-6);
            // bodyFromWorldMatrix is the transpose of worldFromBody.
            const Mat3d bw = bodyFromWorldMatrix(stored, conv);
            REQUIRE(bw.distance(decoded.toMatrix().transposed()) < 1e-12);
        }
    }
    // Absent quaternion -> identity, with and without the rig relabelling.
    meta::Quaternion absent;
    REQUIRE(worldFromBodyQuat(absent, AttitudeConvention{}).angleTo(Quatd::identity()) == 0.0);
    REQUIRE(worldFromBodyQuat(absent, kReading050).angleTo(Quatd::identity()) == 0.0);
    REQUIRE(worldUpVector(WorldUp::Y).y == 1.0);
    REQUIRE(worldUpVector(WorldUp::Z).z == 1.0);
    REQUIRE(attitudeConventionName(AttitudeConvention{}) == "XYZW/WorldToBody/Z/rig");
    REQUIRE(attitudeConventionName(kReading050) == "XYZW/BodyToWorld/-Y");
    REQUIRE(std::string(attitudeSenseName(AttitudeSense::BodyToWorld)) == "BodyToWorld");
    REQUIRE(std::string(worldUpName(WorldUp::Z)) == "Z");
    REQUIRE(ConventionProbe::candidates().size() == 16);
}

TEST_CASE("The default attitude reading is q' = (f3; -f1, f2, f0) body -> world, +Z up", "[attitude]") {
    // The default, spelled out: the stored floats read (x, y, z, w) as a
    // world -> body rotation, with the IMU's axes relabelled into the rig's.
    const AttitudeConvention def{};
    REQUIRE(def.order == QuatOrder::XYZW);
    REQUIRE(def.sense == AttitudeSense::WorldToBody);
    REQUIRE(def.up == WorldUp::Z);
    REQUIRE(def.rigAxes);
    REQUIRE(worldUpVector(def.up).z == 1.0);

    // Closed form against the three-step reading, on arbitrary unit floats.
    std::mt19937_64 rng(31u);
    for (int n = 0; n < 200; ++n) {
        const Quatd r = randomQuat(rng);
        meta::Quaternion stored;
        stored.present = true;
        stored.w = static_cast<float>(r.w);  // f0
        stored.x = static_cast<float>(r.x);  // f1
        stored.y = static_cast<float>(r.y);  // f2
        stored.z = static_cast<float>(r.z);  // f3
        const Quatd expected =
            Quatd{stored.z, -stored.x, stored.y, stored.w}.normalized();  // (f3; -f1, f2, f0)
        const Quatd got = worldFromBodyQuat(stored, def);
        INFO("n " << n);
        // angleTo() resolves ~3e-8 near zero (acos of 1 - eps).
        REQUIRE(got.angleTo(expected) < 1e-7);
        // The same rotation as K * R_v^T * K^T, R_v = the 0.5.0 reading and
        // K: (x, y, z) -> (y, -z, -x): the transposed rotation, relabelled.
        const Mat3d k = Mat3d::fromColumns(Vec3d{0.0, 0.0, -1.0}, Vec3d{1.0, 0.0, 0.0}, Vec3d{0.0, -1.0, 0.0});
        REQUIRE((k * Vec3d{1.0, 2.0, 3.0} - Vec3d{2.0, -3.0, -1.0}).norm() < 1e-15);
        REQUIRE_THAT(k.determinant(), Catch::Matchers::WithinAbs(1.0, 1e-15));
        const Mat3d rv = worldFromBodyQuat(stored, kReading050).toMatrix();
        REQUIRE(got.toMatrix().distance(k * rv.transposed() * k.transposed()) < 1e-12);
    }
}

// -----------------------------------------------------------------------------
//  AttitudeTrack on synthetic samples
// -----------------------------------------------------------------------------
TEST_CASE("AttitudeTrack slerp midpoint, clamping and tidying", "[attitude]") {
    AttitudeTrack::Options options;
    std::vector<AttitudeTrack::Sample> samples;
    // Deliberately unsorted, with a duplicate time and a NaN entry.
    samples.push_back({1000.0, Quatd::fromAxisAngle(Vec3d{0.0, 0.0, 1.0}, deg2rad(90.0))});
    samples.push_back({0.0, Quatd::identity()});
    samples.push_back({0.0, Quatd::fromAxisAngle(Vec3d{1.0, 0.0, 0.0}, 1.0)});  // duplicate time, dropped
    samples.push_back({std::nan(""), Quatd::identity()});                       // dropped
    samples.push_back({2000.0, Quatd::fromAxisAngle(Vec3d{0.0, 0.0, 1.0}, deg2rad(180.0))});

    auto built = AttitudeTrack::fromSamples(samples, options);
    REQUIRE(built.ok());
    const AttitudeTrack& track = built.value();
    REQUIRE(track.sampleCount() == 3);
    REQUIRE(track.beginUs() == 0.0);
    REQUIRE(track.endUs() == 2000.0);
    REQUIRE(track.samples()[0].tUs == 0.0);
    REQUIRE(track.samples()[0].worldFromBody.angleTo(Quatd::identity()) < 1e-12);

    // Midpoint of a 90 deg turn is a 45 deg turn about the same axis.
    const Quatd mid = track.worldFromBody(500.0);
    REQUIRE(mid.angleTo(Quatd::fromAxisAngle(Vec3d{0.0, 0.0, 1.0}, deg2rad(45.0))) < 1e-12);
    const Vec3d turned = mid.rotate(Vec3d{0.0, 1.0, 0.0});
    REQUIRE_THAT(turned.x, Catch::Matchers::WithinAbs(-std::sqrt(0.5), 1e-12));
    REQUIRE_THAT(turned.y, Catch::Matchers::WithinAbs(std::sqrt(0.5), 1e-12));
    // Exact hits and clamping at both ends.
    REQUIRE(track.worldFromBody(1000.0).angleTo(samples[0].worldFromBody) < 1e-12);
    REQUIRE(track.worldFromBody(-5000.0).angleTo(Quatd::identity()) < 1e-12);
    REQUIRE(track.worldFromBody(9999.0).angleTo(samples[4].worldFromBody) < 1e-12);
    REQUIRE(track.worldFromBody(std::nan("")).angleTo(Quatd::identity()) < 1e-12);
    // The interpolation is continuous across a sample: 0.002 us on a track
    // turning 90 deg per 1000 us is 3.14e-6 rad, nothing more.
    const double step = track.worldFromBody(999.999).angleTo(track.worldFromBody(1000.001));
    REQUIRE(step < 1e-5);
    REQUIRE_THAT(step, Catch::Matchers::WithinAbs(0.002 / 1000.0 * kHalfPi, 1e-7));
    // The default reading's world: +Z up.
    REQUIRE(track.worldUp().z == 1.0);
    REQUIRE(track.clockFit().n == 0);

    // Nothing usable -> error, and an empty track answers identity.
    REQUIRE_FALSE(AttitudeTrack::fromSamples({}, options).ok());
    REQUIRE_FALSE(AttitudeTrack::fromSamples({{std::nan(""), Quatd::identity()}}, options).ok());
    AttitudeTrack empty;
    REQUIRE(empty.sampleCount() == 0);
    REQUIRE(empty.worldFromBody(0.0).angleTo(Quatd::identity()) == 0.0);
}

TEST_CASE("AttitudeTrack::fitClock recovers an exact linear clock", "[attitude]") {
    // ts = 1.0004 * t + 12345 ticks, 17 samples per batch, 16 batches.
    std::vector<AttitudeTrack::ClockObservation> obs;
    for (int i = 0; i < 16; ++i) {
        const double t = 30669420766.0 + i * kFramePeriodUs;
        obs.push_back({t, 1.0004 * t + 12345.0, 17});
    }
    const AttitudeTrack::ClockFit fit = AttitudeTrack::fitClock(obs);
    REQUIRE(fit.n == 16);
    REQUIRE_THAT(fit.ticksPerUs, Catch::Matchers::WithinAbs(1.0004, 1e-9));
    REQUIRE(fit.rmsUs < 1e-3);
    REQUIRE_THAT(fit.ticksPerSample, Catch::Matchers::WithinAbs(1.0004 * kFramePeriodUs / 17.0, 1e-6));
    // Too few / non-finite observations give no fit rather than garbage.
    REQUIRE(AttitudeTrack::fitClock({}).n == 0);
    REQUIRE(AttitudeTrack::fitClock({obs[0]}).n == 0);
    REQUIRE(AttitudeTrack::fitClock({obs[0], {std::nan(""), 1.0, 17}}).n == 0);
}

// -----------------------------------------------------------------------------
//  ConventionProbe on synthetic gravity data
// -----------------------------------------------------------------------------
TEST_CASE("ConventionProbe recovers every convention from synthetic gravity", "[attitude][probe]") {
    std::mt19937_64 rng(2026u);
    std::normal_distribution<double> noise(0.0, 0.02);
    for (const AttitudeConvention& truth : ConventionProbe::candidates()) {
        // Random orientations; the accelerometer sees world-up in the body
        // frame (plus a little noise) - as +g, then as -g to exercise the flip.
        for (const double sign : {1.0, -1.0}) {
            std::vector<ProbeSample> samples;
            const Vec3d up = worldUpVector(truth.up);
            for (int n = 0; n < 200; ++n) {
                const Quatd worldFromBody = randomQuat(rng);
                const Vec3d accBody = worldFromBody.conj().rotate(up) * (9.81 * sign) +
                                      Vec3d{noise(rng), noise(rng), noise(rng)};
                samples.push_back({encode(worldFromBody, truth), Vec3f(accBody)});
            }
            const std::vector<ConventionScore> scores = ConventionProbe::scoreAll(samples);
            REQUIRE(scores.size() == 16);
            const ConventionScore best = ConventionProbe::best(scores);
            INFO("truth " << attitudeConventionName(truth) << " sign " << sign << " best "
                          << attitudeConventionName(best.conv) << " mean " << best.meanGravityAngleDeg);
            REQUIRE(sameUpToSign(best.conv, truth));
            REQUIRE(best.framesUsed == 200);
            REQUIRE(best.meanGravityAngleDeg < 1.0);
            // The sign flag absorbs whichever of the two equivalent readings
            // won: the same up axis sees the flip directly, the opposite axis
            // sees it inverted.
            const bool expectFlip = sameConvention(best.conv, truth) ? (sign < 0.0) : (sign > 0.0);
            REQUIRE(best.accSignFlipped == expectFlip);
            // Every wrong reading is far off (random orientations average
            // ~90 deg folded to ~45 deg).
            for (const ConventionScore& s : scores) {
                if (!sameUpToSign(s.conv, truth)) {
                    REQUIRE(s.meanGravityAngleDeg > 8.0);
                }
            }
        }
    }
    // No data: a default score with zero frames.
    const ConventionScore none = ConventionProbe::best(ConventionProbe::scoreAll(std::vector<ProbeSample>{}));
    REQUIRE(none.framesUsed == 0);
    // Frames without attitude or with a zero acc are ignored.
    std::vector<ProbeSample> junk;
    junk.push_back({meta::Quaternion{}, Vec3f{0.0f, 0.0f, 1.0f}});
    junk.push_back({encode(Quatd::identity(), AttitudeConvention{}), Vec3f{0.0f, 0.0f, 0.0f}});
    REQUIRE(ConventionProbe::score(junk, AttitudeConvention{}).framesUsed == 0);
}

// -----------------------------------------------------------------------------
//  ConventionProbe::autoDetect - the reading every `auto` caller uses
// -----------------------------------------------------------------------------
//
//  The default reading's world is level (+Z up) by construction, so `auto`
//  never levels on the accelerometer.  camera_acc is a body-frame specific
//  force in its own axis order, (a_y, a_x, -a_z) in rig axes; its clip mean
//  is the gravity reaction on a car or a tripod and must agree with the
//  reading's body up.  That agreement is the canary.
namespace {

/// The rig-axes vector `r` as camera_acc stores it: the map (a_y, a_x, -a_z)
/// is its own inverse, so (r.y, r.x, -r.z).
Vec3d accelerometerFromRig(const Vec3d& r) { return Vec3d{r.y, r.x, -r.z}; }

/// A car clip with a known truth: a camera mounted on its side with the
/// given tilt (the day clip: world up sits 28 deg from the body's -X towards
/// +Z), driving `turnDeg` of heading about the true vertical with a little
/// pitch and roll from the road.  Returns the true worldFromBody per frame.
std::vector<Quatd> carTurn(double mountTiltDeg, double turnDeg, int frames) {
    // The mount: a turn about the body's +Y that carries the body up
    // (-cos t, 0, sin t) onto +Z.
    const Quatd mount = Quatd::fromAxisAngle(Vec3d{0.0, 1.0, 0.0}, deg2rad(90.0 - mountTiltDeg));
    std::vector<Quatd> out;
    out.reserve(static_cast<std::size_t>(frames));
    for (int k = 0; k < frames; ++k) {
        const double s = frames > 1 ? static_cast<double>(k) / static_cast<double>(frames - 1) : 0.0;
        // Road pitch and body roll: a degree, slowly varying.
        const Quatd road = Quatd::fromAxisAngle(Vec3d{1.0, 0.0, 0.0}, deg2rad(1.0 * std::sin(7.0 * s))) *
                           Quatd::fromAxisAngle(Vec3d{0.0, 1.0, 0.0}, deg2rad(0.8 * std::cos(5.0 * s)));
        const Quatd heading = Quatd::fromAxisAngle(Vec3d{0.0, 0.0, 1.0}, deg2rad(turnDeg * s));
        out.push_back((heading * road * mount).normalized());
    }
    return out;
}

/// Probe samples for a truth sequence: the attitude stored through `conv`,
/// the accelerometer reading the body's gravity reaction (1 g up, plus
/// Gaussian noise of `noiseG`).
std::vector<ProbeSample> probeSamples(const std::vector<Quatd>& truth, const AttitudeConvention& conv, double noiseG,
                                      std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::normal_distribution<double> noise(0.0, noiseG);
    std::vector<ProbeSample> samples;
    samples.reserve(truth.size());
    for (const Quatd& q : truth) {
        const Vec3d upBody = q.conj().rotate(Vec3d{0.0, 0.0, 1.0});
        const Vec3d acc = accelerometerFromRig(upBody) + Vec3d{noise(rng), noise(rng), noise(rng)};
        samples.push_back({encode(q, conv), Vec3f(acc)});
    }
    return samples;
}

/// The default reading, no measured up: what every autoDetect must return.
void requireDefaultReading(const AutoConvention& a) {
    INFO(a.reason);
    REQUIRE(sameConvention(a.conv, AttitudeConvention{}));
    REQUIRE(a.measuredUp.norm() == 0.0);
    // The log line always says what the levelling is based on.
    REQUIRE(a.reason.find("level on the attitude's own up (Z)") == 0);
}

}  // namespace

TEST_CASE("ConventionProbe::autoDetect levels on the attitude alone; the accelerometer agrees on a car",
          "[attitude][probe]") {
    // ---- the day clip's geometry: 28 deg mount tilt, a 106 deg turn ----------------
    const std::vector<Quatd> truth = carTurn(28.0, 106.0, 256);
    const AutoConvention a = ConventionProbe::autoDetect(probeSamples(truth, AttitudeConvention{}, 0.05, 7u));
    requireDefaultReading(a);
    REQUIRE(a.framesUsed == 256);
    REQUIRE(a.canaryMeasured);
    REQUIRE(a.canaryJudged);
    REQUIRE_FALSE(a.canaryWarning);
    // Noise and the road's pitch / roll only: well under a degree.
    REQUIRE(a.canaryDeg < 1.0);
    REQUIRE_THAT(a.meanAccG, Catch::Matchers::WithinAbs(1.0, 0.02));
    REQUIRE(a.spreadDeg < 10.0);
    REQUIRE(a.reason.find("accelerometer canary: gravity") != std::string::npos);

    // ---- applyTo hands over the reading and clears a stale measured up --------------
    AttitudeTrack::Options options;
    options.conv = kReading050;
    options.measuredUp = Vec3d{0.1, -1.0, 0.3};
    a.applyTo(options);
    REQUIRE(sameConvention(options.conv, AttitudeConvention{}));
    REQUIRE(options.measuredUp.norm() == 0.0);
    auto track = AttitudeTrack::fromSamples({{0.0, Quatd::identity()}, {1000.0, Quatd::identity()}}, options);
    REQUIRE(track.ok());
    REQUIRE(rad2deg(track.value().worldUp().angleTo(Vec3d{0.0, 0.0, 1.0})) < 1e-12);

    // ---- the accelerometer cannot move the levelling, whatever it says ----------------
    // A clean 1 g reaction 40 deg away from the reading's up: the canary
    // fires, the reading stays.
    std::vector<ProbeSample> off = probeSamples(truth, AttitudeConvention{}, 0.02, 8u);
    const Quatd skew = Quatd::fromAxisAngle(Vec3d{0.0, 1.0, 0.0}, deg2rad(40.0));
    // accelerometerFromRig is its own inverse: the inner call takes the
    // stored acc to rig axes, the outer one back to the sensor's.
    for (ProbeSample& s : off) {
        s.acc = Vec3f(accelerometerFromRig(skew.rotate(accelerometerFromRig(s.acc.toDouble()))));
    }
    const AutoConvention warned = ConventionProbe::autoDetect(off);
    requireDefaultReading(warned);
    REQUIRE(warned.canaryJudged);
    REQUIRE(warned.canaryWarning);
    REQUIRE_THAT(warned.canaryDeg, Catch::Matchers::WithinAbs(40.0, 1.0));
    REQUIRE(warned.reason.find("WARNING accelerometer canary") != std::string::npos);
    // Just inside the threshold: no warning.  The turn is about the body's
    // +Y, perpendicular to the body up (-cos 28, 0, sin 28), so the angle
    // between the two is the full turn.
    std::vector<ProbeSample> near = probeSamples(truth, AttitudeConvention{}, 0.0, 9u);
    const Quatd small = Quatd::fromAxisAngle(Vec3d{0.0, 1.0, 0.0}, deg2rad(kAttitudeCanaryWarnDeg - 1.0));
    for (ProbeSample& s : near) {
        s.acc = Vec3f(accelerometerFromRig(small.rotate(accelerometerFromRig(s.acc.toDouble()))));
    }
    const AutoConvention quiet = ConventionProbe::autoDetect(near);
    REQUIRE(quiet.canaryJudged);
    REQUIRE_FALSE(quiet.canaryWarning);
    REQUIRE_THAT(quiet.canaryDeg, Catch::Matchers::WithinAbs(kAttitudeCanaryWarnDeg - 1.0, 0.5));
}

TEST_CASE("ConventionProbe::autoDetect reports no canary verdict when the accelerometer is not gravity",
          "[attitude][probe]") {
    const std::vector<Quatd> truth = carTurn(28.0, 60.0, 256);
    // No data, and fewer than the 8 frames a measurement needs.
    {
        const AutoConvention a = ConventionProbe::autoDetect(std::vector<ProbeSample>{});
        requireDefaultReading(a);
        REQUIRE_FALSE(a.canaryMeasured);
        REQUIRE_FALSE(a.canaryWarning);
        REQUIRE(a.framesUsed == 0);
    }
    {
        std::vector<ProbeSample> few = probeSamples(truth, AttitudeConvention{}, 0.01, 1u);
        few.resize(7);
        const AutoConvention a = ConventionProbe::autoDetect(few);
        requireDefaultReading(a);
        REQUIRE_FALSE(a.canaryMeasured);
        REQUIRE(a.framesUsed == 7);
    }
    // Aerobatics (the direction swings far more than 35 deg), free fall and
    // a sustained 2 g: measured, never judged, never a warning, even with a
    // gravity far from the reading's up.
    const auto scaled = [&](double gain, double noiseG, std::uint64_t seed) {
        std::vector<ProbeSample> s = probeSamples(truth, AttitudeConvention{}, 0.0, seed);
        std::mt19937_64 rng(seed + 100u);
        std::normal_distribution<double> noise(0.0, noiseG);
        for (ProbeSample& p : s) {
            p.acc = Vec3f(p.acc.toDouble() * gain + Vec3d{noise(rng), noise(rng), noise(rng)});
        }
        return s;
    };
    for (const auto& [gain, noiseG] : {std::pair{1.0, 1.2}, std::pair{0.2, 0.01}, std::pair{2.0, 0.01}}) {
        const AutoConvention a = ConventionProbe::autoDetect(scaled(gain, noiseG, 2u));
        INFO("gain " << gain << " noise " << noiseG);
        requireDefaultReading(a);
        REQUIRE(a.canaryMeasured);
        REQUIRE_FALSE(a.canaryJudged);
        REQUIRE_FALSE(a.canaryWarning);
        REQUIRE(a.reason.find("canary not judged") != std::string::npos);
    }
    // An upside-down accelerometer (gravity 180 deg from the reading's up) on
    // a noisy aerial clip: still no verdict.
    {
        std::vector<ProbeSample> s = scaled(-1.0, 1.2, 3u);
        const AutoConvention a = ConventionProbe::autoDetect(s);
        requireDefaultReading(a);
        REQUIRE_FALSE(a.canaryWarning);
    }
    // Zero / non-finite accelerations and frames without an attitude are
    // ignored rather than averaged in.
    std::vector<ProbeSample> junk = probeSamples(truth, AttitudeConvention{}, 0.01, 6u);
    junk.resize(10);
    junk.push_back({encode(truth[0], AttitudeConvention{}), Vec3f{0.0f, 0.0f, 0.0f}});
    junk.push_back({encode(truth[0], AttitudeConvention{}),
                    Vec3f{std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f}});
    junk.push_back({meta::Quaternion{}, Vec3f{0.0f, 0.0f, 1.0f}});
    const AutoConvention fromJunk = ConventionProbe::autoDetect(junk);
    requireDefaultReading(fromJunk);
    REQUIRE(fromJunk.framesUsed == 10);
    REQUIRE(fromJunk.canaryJudged);
    REQUIRE(fromJunk.canaryDeg < 1.0);
}

TEST_CASE("A car turning about the true vertical levels with the 0.5.1 reading and not with 0.5.0's",
          "[attitude][probe][stab]") {
    // The day clip's geometry: a camera on its side, 28 deg mount tilt, a
    // 106 deg turn.  The stored floats are what the camera would write if
    // the 0.5.1 reading is right (encoded through its inverse); the 0.5.0
    // rule reads the same floats as XYZW / body -> world and levels on the
    // accelerometer mapped as a world-frame vector, (a.z, a.y, -a.x).
    constexpr int kFrames = 300;
    const std::vector<Quatd> truth = carTurn(28.0, 106.0, kFrames);
    const std::vector<ProbeSample> samples = probeSamples(truth, AttitudeConvention{}, 0.0, 12u);

    // ---- both readings as tracks, exactly as the engine builds them ----------------
    AttitudeTrack::Options now;
    ConventionProbe::autoDetect(samples).applyTo(now);
    AttitudeTrack::Options before;
    before.conv = kReading050;
    {
        Vec3d mean{0.0, 0.0, 0.0};
        for (const ProbeSample& s : samples) {
            mean += s.acc.toDouble();
        }
        const Vec3d m = mean.normalized();
        before.measuredUp = Vec3d{m.z, m.y, -m.x};  // 0.5.0's measured up
    }
    std::vector<AttitudeTrack::Sample> nowSamples;
    std::vector<AttitudeTrack::Sample> beforeSamples;
    for (int k = 0; k < kFrames; ++k) {
        const double t = 1000.0 * k;
        nowSamples.push_back({t, worldFromBodyQuat(samples[static_cast<std::size_t>(k)].attitude, now.conv)});
        beforeSamples.push_back(
            {t, worldFromBodyQuat(samples[static_cast<std::size_t>(k)].attitude, before.conv)});
    }
    auto nowTrack = AttitudeTrack::fromSamples(nowSamples, now);
    auto beforeTrack = AttitudeTrack::fromSamples(beforeSamples, before);
    REQUIRE(nowTrack.ok());
    REQUIRE(beforeTrack.ok());

    // ---- Horizon Lock: where the render's zenith sits in the body --------------------
    // C maps view rays into the body, so C * (0,0,1) is the render's up as the
    // body sees it; the truth is the body's real up.
    StabilizationParams horizon;
    horizon.mode = StabilizationMode::HorizonLock;
    double worstNow = 0.0;
    double bestBefore = 180.0;
    for (int k = 0; k < kFrames; ++k) {
        const double t = 1000.0 * k;
        const Vec3d trueUp = truth[static_cast<std::size_t>(k)].conj().rotate(Vec3d{0.0, 0.0, 1.0});
        const Mat3d cNow = stabilizationBodyFromWorld(nowTrack.value().worldFromBody(t), horizon,
                                                      nowTrack.value().worldFromBody(0.0), nowTrack.value().worldUp());
        const Mat3d cBefore =
            stabilizationBodyFromWorld(beforeTrack.value().worldFromBody(t), horizon,
                                       beforeTrack.value().worldFromBody(0.0), beforeTrack.value().worldUp());
        worstNow = std::max(worstNow, rad2deg((cNow * Vec3d{0.0, 0.0, 1.0}).angleTo(trueUp)));
        bestBefore = std::min(bestBefore, rad2deg((cBefore * Vec3d{0.0, 0.0, 1.0}).angleTo(trueUp)));
    }
    INFO("horizon error: 0.5.1 worst " << worstNow << " deg, 0.5.0 best " << bestBefore << " deg");
    REQUIRE(worstNow < 0.5);
    // 0.5.0 levels on the body's -X every frame: off by the full mount tilt.
    REQUIRE(bestBefore > 20.0);

    // ---- Full: a fixed world direction (the sun) stays put in the view --------------
    StabilizationParams full;
    full.mode = StabilizationMode::Full;
    const Vec3d sunWorld = Vec3d{0.3, 0.9, 0.12}.normalized();
    Vec3d firstNow;
    Vec3d firstBefore;
    double driftNow = 0.0;
    double driftBefore = 0.0;
    for (int k = 0; k < kFrames; ++k) {
        const double t = 1000.0 * k;
        // The sun as the camera body sees it, then into each reading's view.
        const Vec3d sunBody = truth[static_cast<std::size_t>(k)].conj().rotate(sunWorld);
        const Mat3d cNow = stabilizationBodyFromWorld(nowTrack.value().worldFromBody(t), full,
                                                      nowTrack.value().worldFromBody(0.0), nowTrack.value().worldUp());
        const Mat3d cBefore =
            stabilizationBodyFromWorld(beforeTrack.value().worldFromBody(t), full,
                                       beforeTrack.value().worldFromBody(0.0), beforeTrack.value().worldUp());
        const Vec3d vNow = cNow.transposed() * sunBody;
        const Vec3d vBefore = cBefore.transposed() * sunBody;
        if (k == 0) {
            firstNow = vNow;
            firstBefore = vBefore;
        }
        driftNow = std::max(driftNow, rad2deg(vNow.angleTo(firstNow)));
        driftBefore = std::max(driftBefore, rad2deg(vBefore.angleTo(firstBefore)));
    }
    INFO("sun drift in the Full view: 0.5.1 " << driftNow << " deg, 0.5.0 " << driftBefore << " deg");
    REQUIRE(driftNow < 0.5);
    REQUIRE(driftBefore > 20.0);
}

TEST_CASE("AttitudeTrack::worldUp ignores a degenerate measured up", "[attitude]") {
    AttitudeTrack::Options options;
    options.conv.up = WorldUp::Z;
    for (const Vec3d bad : {Vec3d{0.0, 0.0, 0.0}, Vec3d{std::numeric_limits<double>::quiet_NaN(), 1.0, 0.0}}) {
        options.measuredUp = bad;
        auto track = AttitudeTrack::fromSamples({{0.0, Quatd::identity()}, {1000.0, Quatd::identity()}}, options);
        REQUIRE(track.ok());
        REQUIRE(rad2deg(track.value().worldUp().angleTo(Vec3d{0.0, 0.0, 1.0})) < 1e-9);
    }
    // A non-unit measurement comes back normalised.
    options.measuredUp = Vec3d{0.0, -3.0, 0.0};
    auto track = AttitudeTrack::fromSamples({{0.0, Quatd::identity()}, {1000.0, Quatd::identity()}}, options);
    REQUIRE(track.ok());
    REQUIRE_THAT(track.value().worldUp().y, Catch::Matchers::WithinAbs(-1.0, 1e-12));
}

// -----------------------------------------------------------------------------
//  Stabilisation
// -----------------------------------------------------------------------------
TEST_CASE("Stabilization corrections: Off, Full, HorizonLock, Smooth", "[attitude][stab]") {
    const Vec3d worldUp{0.0, 0.0, 1.0};
    const Quatd reference = Quatd::fromAxisAngle(Vec3d{0.0, 0.0, 1.0}, deg2rad(30.0));  // heading 30 deg
    std::mt19937_64 rng(5u);
    const Quatd moved = randomQuat(rng);
    StabilizationParams params;

    // Off: identity whatever the motion.
    params.mode = StabilizationMode::Off;
    REQUIRE(stabilizationBodyFromWorld(moved, params, reference, worldUp).distance(Mat3d::identity()) == 0.0);

    // Full: identity on the reference frame itself ...
    params.mode = StabilizationMode::Full;
    REQUIRE(stabilizationBodyFromWorld(reference, params, reference, worldUp).distance(Mat3d::identity()) < 1e-12);
    // ... and otherwise it glues the view to the reference pose: a view ray
    // mapped into the current body and then to world equals the same ray
    // mapped through the reference pose.
    {
        const Mat3d c = stabilizationBodyFromWorld(moved, params, reference, worldUp);
        const Vec3d ray{0.3, 0.9, -0.1};
        const Vec3d viaCurrent = moved.toMatrix() * (c * ray);
        const Vec3d viaReference = reference.toMatrix() * ray;
        REQUIRE((viaCurrent - viaReference).norm() < 1e-12);
        REQUIRE((c * c.transposed()).distance(Mat3d::identity()) < 1e-12);
    }

    // HorizonLock: a body rolled 10 deg about its forward axis is levelled;
    // its heading is kept.
    params.mode = StabilizationMode::HorizonLock;
    {
        const Quatd rolled = Quatd::fromAxisAngle(Vec3d{0.0, 1.0, 0.0}, deg2rad(10.0));
        const Mat3d c = stabilizationBodyFromWorld(rolled, params, Quatd::identity(), worldUp);
        // The view's up axis must coincide with the world up seen from the body.
        const Vec3d viewUpInBody = c * Vec3d{0.0, 0.0, 1.0};
        const Vec3d worldUpInBody = rolled.toMatrix().transposed() * worldUp;
        REQUIRE((viewUpInBody - worldUpInBody).norm() < 1e-12);
        // The view's forward axis is horizontal in the world.
        const Vec3d viewForwardWorld = rolled.toMatrix() * (c * Vec3d{0.0, 1.0, 0.0});
        REQUIRE_THAT(viewForwardWorld.dot(worldUp), Catch::Matchers::WithinAbs(0.0, 1e-12));
        REQUIRE_THAT(viewForwardWorld.y, Catch::Matchers::WithinAbs(1.0, 1e-12));
        // A body pitched up 20 deg with a 45 deg heading: the heading survives,
        // the pitch is cancelled.
        const Quatd pitched = Quatd::fromAxisAngle(Vec3d{0.0, 0.0, 1.0}, deg2rad(45.0)) *
                              Quatd::fromAxisAngle(Vec3d{1.0, 0.0, 0.0}, deg2rad(20.0));
        const Mat3d c2 = stabilizationBodyFromWorld(pitched, params, Quatd::identity(), worldUp);
        const Vec3d fwdWorld = pitched.toMatrix() * (c2 * Vec3d{0.0, 1.0, 0.0});
        REQUIRE_THAT(fwdWorld.z, Catch::Matchers::WithinAbs(0.0, 1e-12));
        REQUIRE_THAT(rad2deg(std::atan2(-fwdWorld.x, fwdWorld.y)), Catch::Matchers::WithinAbs(45.0, 1e-9));
        // With lockYaw the heading snaps back to the reference heading (0).
        StabilizationParams yawLocked = params;
        yawLocked.lockYaw = true;
        const Mat3d c3 = stabilizationBodyFromWorld(pitched, yawLocked, Quatd::identity(), worldUp);
        const Vec3d fwdWorld3 = pitched.toMatrix() * (c3 * Vec3d{0.0, 1.0, 0.0});
        REQUIRE((fwdWorld3 - Vec3d{0.0, 1.0, 0.0}).norm() < 1e-12);
        // With nothing locked the view follows the body: identity.
        StabilizationParams free = params;
        free.lockPitch = false;
        free.lockRoll = false;
        REQUIRE(stabilizationBodyFromWorld(pitched, free, Quatd::identity(), worldUp).distance(Mat3d::identity()) <
                1e-12);
    }

    // Smooth: with the smoothed orientation equal to the current one the
    // correction is identity; without a smoothed value it is identity too.
    params.mode = StabilizationMode::Smooth;
    REQUIRE(stabilizationBodyFromWorld(moved, params, reference, worldUp, moved).distance(Mat3d::identity()) < 1e-12);
    REQUIRE(stabilizationBodyFromWorld(moved, params, reference, worldUp).distance(Mat3d::identity()) == 0.0);
    // Degenerate input never produces NaNs.
    params.mode = StabilizationMode::Full;
    const Quatd nanQ{std::nan(""), 0.0, 0.0, 0.0};
    REQUIRE(stabilizationBodyFromWorld(nanQ, params, reference, worldUp).distance(Mat3d::identity()) == 0.0);
    REQUIRE(std::string(stabilizationModeName(StabilizationMode::HorizonLock)) == "HorizonLock");
}

// -----------------------------------------------------------------------------
//  SmoothLevel: RockSteady and Horizon Leveling at the same time
// -----------------------------------------------------------------------------
namespace {

/// The view's world heading in degrees (the angle of its forward axis about
/// world +Z, measured from +Y towards -X, as VirtualCamera's yaw).
double viewHeadingDeg(const Quatd& worldFromBody, const Mat3d& correction) {
    const Vec3d fwd = worldFromBody.toMatrix() * (correction * Vec3d{0.0, 1.0, 0.0});
    return rad2deg(std::atan2(-fwd.x, fwd.y));
}

/// Angle in degrees between the view's up axis in the world and world up:
/// zero for a level horizon.
double viewTiltDeg(const Quatd& worldFromBody, const Mat3d& correction, const Vec3d& worldUp) {
    const Vec3d up = worldFromBody.toMatrix() * (correction * Vec3d{0.0, 0.0, 1.0});
    return rad2deg(up.angleTo(worldUp));
}

/// Body pose from a heading, pitch and roll in degrees (VirtualCamera order).
Quatd poseDeg(double headingDeg, double pitchDeg, double rollDeg) {
    return Quatd::fromAxisAngle(Vec3d{0.0, 0.0, 1.0}, deg2rad(headingDeg)) *
           Quatd::fromAxisAngle(Vec3d{1.0, 0.0, 0.0}, deg2rad(pitchDeg)) *
           Quatd::fromAxisAngle(Vec3d{0.0, 1.0, 0.0}, deg2rad(rollDeg));
}

}  // namespace

TEST_CASE("Stabilization SmoothLevel levels pitch and roll and follows the smoothed heading", "[attitude][stab]") {
    const Vec3d worldUp{0.0, 0.0, 1.0};
    StabilizationParams level;
    level.mode = StabilizationMode::SmoothLevel;
    StabilizationParams horizon;
    horizon.mode = StabilizationMode::HorizonLock;

    // Only the two smoothing modes read the smoothed sequence.
    REQUIRE(stabilizationUsesSmoothing(StabilizationMode::Smooth));
    REQUIRE(stabilizationUsesSmoothing(StabilizationMode::SmoothLevel));
    REQUIRE_FALSE(stabilizationUsesSmoothing(StabilizationMode::Off));
    REQUIRE_FALSE(stabilizationUsesSmoothing(StabilizationMode::HorizonLock));
    REQUIRE_FALSE(stabilizationUsesSmoothing(StabilizationMode::Full));
    REQUIRE(std::string(stabilizationModeName(StabilizationMode::SmoothLevel)) == "SmoothLevel");

    SECTION("one frame: the heading is the smoothed one, pitch and roll are level") {
        // A shaken body (heading 40, pitched and rolled) whose smoothed pose
        // heads 30 deg with a different tilt.  The reference heading (25 deg)
        // only sets the levelled basis and must not leak into the result.
        const Quatd body = poseDeg(40.0, 15.0, -8.0);
        const Quatd smoothed = poseDeg(30.0, 5.0, 3.0);
        const Quatd reference = poseDeg(25.0, 0.0, 0.0);
        const Mat3d c = stabilizationBodyFromWorld(body, level, reference, worldUp, smoothed);
        // A proper rotation.
        REQUIRE((c * c.transposed()).distance(Mat3d::identity()) < 1e-12);
        // Level: the view's up is world up, its forward is horizontal.
        REQUIRE(viewTiltDeg(body, c, worldUp) < 1e-9);
        const Vec3d fwd = body.toMatrix() * (c * Vec3d{0.0, 1.0, 0.0});
        REQUIRE_THAT(fwd.z, Catch::Matchers::WithinAbs(0.0, 1e-12));
        // The smoothed heading, not the body's 40 deg.
        REQUIRE_THAT(viewHeadingDeg(body, c), Catch::Matchers::WithinAbs(30.0, 1e-9));
        // HorizonLock on the same body keeps the body's own heading.
        const Mat3d h = stabilizationBodyFromWorld(body, horizon, reference, worldUp);
        REQUIRE_THAT(viewHeadingDeg(body, h), Catch::Matchers::WithinAbs(40.0, 1e-9));
        // Smooth on the same pair keeps the smoothed tilt: not level.
        StabilizationParams smooth;
        smooth.mode = StabilizationMode::Smooth;
        const Mat3d s = stabilizationBodyFromWorld(body, smooth, reference, worldUp, smoothed);
        REQUIRE(viewTiltDeg(body, s, worldUp) > 4.0);
    }

    SECTION("equals HorizonLock when the orientation is already smooth or no smoothed pose is given") {
        std::mt19937_64 rng(17u);
        for (int n = 0; n < 50; ++n) {
            const Quatd body = randomQuat(rng);
            const Quatd reference = randomQuat(rng);
            const Mat3d h = stabilizationBodyFromWorld(body, horizon, reference, worldUp);
            // Smoothed == body (a still camera, or smoothing that changed nothing).
            REQUIRE(stabilizationBodyFromWorld(body, level, reference, worldUp, body).distance(h) < 1e-12);
            // No smoothed pose, or one that is not finite: the horizon lock of the body.
            REQUIRE(stabilizationBodyFromWorld(body, level, reference, worldUp).distance(h) < 1e-12);
            const Quatd nanQ{std::nan(""), 0.0, 0.0, 0.0};
            REQUIRE(stabilizationBodyFromWorld(body, level, reference, worldUp, nanQ).distance(h) < 1e-12);
        }
        // A non-finite body is identity, as for every mode.
        const Quatd nanQ{std::nan(""), 0.0, 0.0, 0.0};
        REQUIRE(stabilizationBodyFromWorld(nanQ, level, Quatd::identity(), worldUp, Quatd::identity())
                    .distance(Mat3d::identity()) == 0.0);
    }

    SECTION("the axis locks mean what they mean for HorizonLock") {
        // Yaw locked too: the smoothed heading no longer matters, the view
        // holds the reference heading exactly as HorizonLock does.
        StabilizationParams levelYaw = level;
        levelYaw.lockYaw = true;
        StabilizationParams horizonYaw = horizon;
        horizonYaw.lockYaw = true;
        const Quatd body = poseDeg(40.0, 15.0, -8.0);
        const Quatd smoothed = poseDeg(30.0, 5.0, 3.0);
        const Quatd reference = poseDeg(25.0, 0.0, 0.0);
        const Mat3d a = stabilizationBodyFromWorld(body, levelYaw, reference, worldUp, smoothed);
        const Mat3d b = stabilizationBodyFromWorld(body, horizonYaw, reference, worldUp);
        REQUIRE(a.distance(b) < 1e-12);
        REQUIRE_THAT(viewHeadingDeg(body, a), Catch::Matchers::WithinAbs(25.0, 1e-9));
        // Nothing locked: the view is the smoothed pose itself, as Smooth.
        StabilizationParams free = level;
        free.lockPitch = false;
        free.lockRoll = false;
        StabilizationParams smooth;
        smooth.mode = StabilizationMode::Smooth;
        REQUIRE(stabilizationBodyFromWorld(body, free, reference, worldUp, smoothed)
                    .distance(stabilizationBodyFromWorld(body, smooth, reference, worldUp, smoothed)) < 1e-12);
    }

    SECTION("a shaky pan: the shake leaves the heading, the horizon stays level") {
        // A steady 0.5 deg / frame pan with +-3 deg of heading shake, a
        // camera held 10 deg nose-up with +-2 deg of pitch shake and +-1.5
        // deg of roll shake, alternating every frame.
        constexpr int kFrames = 121;
        std::vector<Quatd> bodies;
        bodies.reserve(kFrames);
        for (int k = 0; k < kFrames; ++k) {
            const double shake = (k % 2 == 0) ? 1.0 : -1.0;
            bodies.push_back(poseDeg(0.5 * k + 3.0 * shake, 10.0 + 2.0 * shake, -1.5 * shake));
        }
        const std::vector<Quatd> smoothed = Smoother(15.0).smooth(bodies);
        REQUIRE(smoothed.size() == bodies.size());
        const Quatd reference = bodies.front();
        double worstLevelDeg = 0.0;
        double worstHeadingErrLevel = 0.0;
        double worstHeadingErrHorizon = 0.0;
        double leastSmoothTiltDeg = 180.0;
        StabilizationParams smooth;
        smooth.mode = StabilizationMode::Smooth;
        for (int k = 0; k < kFrames; ++k) {
            const Quatd& body = bodies[static_cast<std::size_t>(k)];
            const Quatd& sm = smoothed[static_cast<std::size_t>(k)];
            const Mat3d c = stabilizationBodyFromWorld(body, level, reference, worldUp, sm);
            worstLevelDeg = std::max(worstLevelDeg, viewTiltDeg(body, c, worldUp));
            // Away from the ends, where the window is whole, the heading is
            // the pan itself: the Gaussian mean of the shake is ~0.
            if (k >= 45 && k <= kFrames - 46) {
                const double pan = 0.5 * k;
                worstHeadingErrLevel = std::max(worstHeadingErrLevel, std::fabs(viewHeadingDeg(body, c) - pan));
                const Mat3d h = stabilizationBodyFromWorld(body, horizon, reference, worldUp);
                worstHeadingErrHorizon = std::max(worstHeadingErrHorizon, std::fabs(viewHeadingDeg(body, h) - pan));
                const Mat3d s = stabilizationBodyFromWorld(body, smooth, reference, worldUp, sm);
                leastSmoothTiltDeg = std::min(leastSmoothTiltDeg, viewTiltDeg(body, s, worldUp));
            }
        }
        // Level on every frame, the ends included.
        REQUIRE(worstLevelDeg < 1e-9);
        // The shake is gone from the heading ...
        REQUIRE(worstHeadingErrLevel < 0.25);
        // ... where HorizonLock carries all 3 deg of it ...
        REQUIRE(worstHeadingErrHorizon > 2.9);
        // ... and Smooth alone keeps the 10 deg nose-up tilt.
        REQUIRE(leastSmoothTiltDeg > 9.0);
    }

    SECTION("smoothing disabled: every frame is HorizonLock") {
        std::mt19937_64 rng(23u);
        std::vector<Quatd> bodies;
        for (int k = 0; k < 20; ++k) {
            bodies.push_back(randomQuat(rng));
        }
        // sigma <= 0 hands the input straight back.
        const std::vector<Quatd> smoothed = Smoother(0.0).smooth(bodies);
        REQUIRE(smoothed.size() == bodies.size());
        for (std::size_t k = 0; k < bodies.size(); ++k) {
            const Mat3d c = stabilizationBodyFromWorld(bodies[k], level, bodies.front(), worldUp, smoothed[k]);
            const Mat3d h = stabilizationBodyFromWorld(bodies[k], horizon, bodies.front(), worldUp);
            REQUIRE(c.distance(h) < 1e-12);
        }
    }
}

TEST_CASE("A lens-up / lens-down rig levels with a steady heading", "[attitude][stab]") {
    // The Avata 360 flies its 360 camera with one lens up and one down: the
    // body's +Y (the lens axis) is vertical.  Z-up world here.
    const Vec3d worldUp{0.0, 0.0, 1.0};
    // Body +Y straight up: rotX(90) takes +Y to +Z (and +Z to -Y).
    const Quatd upright = Quatd::fromAxisAngle(Vec3d{1.0, 0.0, 0.0}, deg2rad(90.0));
    // The drone tilting 5 degrees forward, back and sideways, and turning.
    const auto tilted = [&](const Vec3d& axis, double deg) {
        return Quatd::fromAxisAngle(axis, deg2rad(deg)) * upright;
    };
    const std::vector<Quatd> clip = {
        upright,
        tilted(Vec3d{1.0, 0.0, 0.0}, 5.0),
        tilted(Vec3d{1.0, 0.0, 0.0}, -5.0),
        tilted(Vec3d{0.0, 1.0, 0.0}, 5.0),
        tilted(Vec3d{0.0, 1.0, 0.0}, -5.0),
        tilted(Vec3d{0.0, 0.0, 1.0}, 30.0),
    };

    // The mount: a quarter turn with the upward lens axis as up.
    const Mat3d mount = levellingMount(clip, worldUp);
    REQUIRE(mount.distance(Mat3d::identity()) > 1.0);
    REQUIRE((mount.transposed() * mount).distance(Mat3d::identity()) < 1e-12);
    REQUIRE_THAT(mount.determinant(), Catch::Matchers::WithinAbs(1.0, 1e-12));
    REQUIRE((mount.col(2) - Vec3d{0.0, 1.0, 0.0}).norm() < 1e-12);   // up = the body's +Y
    REQUIRE((mount.col(1) - Vec3d{0.0, 0.0, -1.0}).norm() < 1e-12);  // forward = the body's -Z

    StabilizationParams mounted;
    mounted.mode = StabilizationMode::HorizonLock;
    mounted.mount = mount;
    StabilizationParams unmounted;
    unmounted.mode = StabilizationMode::HorizonLock;
    const auto viewForward = [&](const Quatd& body, const StabilizationParams& p) {
        return body.toMatrix() * (stabilizationBodyFromWorld(body, p, upright, worldUp) * Vec3d{0.0, 1.0, 0.0});
    };
    const auto viewUp = [&](const Quatd& body, const StabilizationParams& p) {
        return body.toMatrix() * (stabilizationBodyFromWorld(body, p, upright, worldUp) * Vec3d{0.0, 0.0, 1.0});
    };
    // Mounted: level on every pose, and the heading is the reference one
    // (the upright body's -Z: world +Y) through every tilt ...
    const Vec3d heading0 = viewForward(upright, mounted);
    REQUIRE((heading0 - Vec3d{0.0, 1.0, 0.0}).norm() < 1e-9);
    double worstTiltHeadingDeg = 0.0;
    double worstUnmountedDeg = 0.0;
    for (std::size_t k = 1; k + 1 < clip.size(); ++k) {
        INFO("pose " << k);
        REQUIRE((viewUp(clip[k], mounted) - worldUp).norm() < 1e-9);
        worstTiltHeadingDeg = std::max(worstTiltHeadingDeg, rad2deg(viewForward(clip[k], mounted).angleTo(heading0)));
        worstUnmountedDeg =
            std::max(worstUnmountedDeg, rad2deg(viewForward(clip[k], unmounted).angleTo(viewForward(upright, unmounted))));
    }
    INFO("worst heading change over 5 deg tilts: mounted " << worstTiltHeadingDeg << " deg, unmounted "
                                                          << worstUnmountedDeg << " deg");
    REQUIRE(worstTiltHeadingDeg < 0.5);
    // ... where the unmounted levelling, in gimbal lock, swings by tens of degrees.
    REQUIRE(worstUnmountedDeg > 30.0);
    // ... and a turn of the aircraft still turns the view.
    const Vec3d turned = viewForward(clip.back(), mounted);
    REQUIRE_THAT(rad2deg(turned.angleTo(heading0)), Catch::Matchers::WithinAbs(30.0, 1e-6));
    REQUIRE_THAT(turned.dot(worldUp), Catch::Matchers::WithinAbs(0.0, 1e-9));

    // SmoothLevel uses the same frame.
    StabilizationParams smoothLevel = mounted;
    smoothLevel.mode = StabilizationMode::SmoothLevel;
    const Mat3d cs = stabilizationBodyFromWorld(clip[3], smoothLevel, upright, worldUp, clip[3]);
    REQUIRE((clip[3].toMatrix() * (cs * Vec3d{0.0, 0.0, 1.0}) - worldUp).norm() < 1e-9);

    // The other lens up - the Avata 360, master lens (+Y) down: up is the
    // body's -Y and the forward stays its -Z, the aircraft's nose, so the
    // right is -X (the +Y-up frame turned half a turn about the vertical).
    std::vector<Quatd> flipped;
    for (const Quatd& q : clip) {
        flipped.push_back(q * Quatd::fromAxisAngle(Vec3d{1.0, 0.0, 0.0}, deg2rad(180.0)));
    }
    const Mat3d flippedMount = levellingMount(flipped, worldUp);
    REQUIRE((flippedMount.col(2) - Vec3d{0.0, -1.0, 0.0}).norm() < 1e-12);
    REQUIRE((flippedMount.col(1) - Vec3d{0.0, 0.0, -1.0}).norm() < 1e-12);
    REQUIRE((flippedMount.col(0) - Vec3d{-1.0, 0.0, 0.0}).norm() < 1e-12);
    REQUIRE_THAT(flippedMount.determinant(), Catch::Matchers::WithinAbs(1.0, 1e-12));
    REQUIRE((mount.col(0) - Vec3d{1.0, 0.0, 0.0}).norm() < 1e-12);

    // ... which is the frame the product is known to fly in before any
    // attitude is read, while the Osmo 360's is the identity.
    REQUIRE(flippedMount.distance(productMount(meta::DjmdSchema::Avata360)) < 1e-12);
    REQUIRE(productMount(meta::DjmdSchema::Osmo360).distance(Mat3d::identity()) == 0.0);
    // The Osmo 360 II's lenses are level like the Osmo 360's, and its view
    // faces out of the other one: half a turn about the vertical.
    const Mat3d halfTurn = productMount(meta::DjmdSchema::Osmo360II);
    REQUIRE((halfTurn.col(0) - Vec3d{-1.0, 0.0, 0.0}).norm() == 0.0);
    REQUIRE((halfTurn.col(1) - Vec3d{0.0, -1.0, 0.0}).norm() == 0.0);
    REQUIRE((halfTurn.col(2) - Vec3d{0.0, 0.0, 1.0}).norm() == 0.0);
    REQUIRE(halfTurn.determinant() == 1.0);
    // All three products are levelled by the rigAxes IMU reading; an unknown
    // schema is not.  Only the Osmo 360's has been checked on footage, and
    // nothing may report more than that.
    REQUIRE(attitudeReadingVerified(meta::DjmdSchema::Osmo360));
    REQUIRE(attitudeReadingVerified(meta::DjmdSchema::Avata360));
    REQUIRE(attitudeReadingVerified(meta::DjmdSchema::Osmo360II));
    REQUIRE_FALSE(attitudeReadingVerified(static_cast<meta::DjmdSchema>(99)));
    REQUIRE(attitudeReadingSeenOnFootage(meta::DjmdSchema::Osmo360));
    REQUIRE_FALSE(attitudeReadingSeenOnFootage(meta::DjmdSchema::Avata360));
    REQUIRE_FALSE(attitudeReadingSeenOnFootage(meta::DjmdSchema::Osmo360II));
    REQUIRE_FALSE(attitudeReadingSeenOnFootage(static_cast<meta::DjmdSchema>(99)));
}

TEST_CASE("The levelling mount of a known product", "[attitude][stab]") {
    const Vec3d worldUp{0.0, 0.0, 1.0};
    // A handheld, lenses-level clip: headings all round, up to 30 degrees of
    // tilt, every pose followed by `turn` in the body.
    const auto handheld = [](const Quatd& turn) {
        std::mt19937_64 rng(31u);
        std::uniform_real_distribution<double> heading(-180.0, 180.0);
        std::uniform_real_distribution<double> tilt(-30.0, 30.0);
        std::vector<Quatd> clip;
        for (int i = 0; i < 64; ++i) {
            const double yaw = deg2rad(heading(rng));
            const double pitch = deg2rad(tilt(rng));
            const double roll = deg2rad(tilt(rng));
            clip.push_back(Quatd::fromMatrix(Mat3d::rotZ(yaw) * Mat3d::rotX(pitch) * Mat3d::rotY(roll)) * turn);
        }
        return clip;
    };
    const auto about = [](const Vec3d& axis, double deg) { return Quatd::fromAxisAngle(axis, deg2rad(deg)); };
    const std::vector<Quatd> upright = handheld(Quatd::identity());
    const std::vector<Quatd> upsideDown = handheld(about(Vec3d{0.0, 1.0, 0.0}, 180.0));
    const std::vector<Quatd> onItsSide = handheld(about(Vec3d{0.0, 1.0, 0.0}, 90.0));
    const std::vector<Quatd> lensUp = handheld(about(Vec3d{1.0, 0.0, 0.0}, 90.0));
    const std::vector<Quatd> lensDown = handheld(about(Vec3d{1.0, 0.0, 0.0}, -90.0));

    // The Osmo 360 and the Avata 360 measure what they always measured, to
    // the last bit, however the camera is held.
    for (const meta::DjmdSchema schema : {meta::DjmdSchema::Osmo360, meta::DjmdSchema::Avata360}) {
        for (const std::vector<Quatd>* clip : {&upright, &upsideDown, &onItsSide, &lensUp, &lensDown}) {
            const Mat3d known = levellingMount(*clip, worldUp, schema);
            const Mat3d plain = levellingMount(*clip, worldUp);
            for (int i = 0; i < 9; ++i) {
                REQUIRE(known.m[i] == plain.m[i]);
            }
        }
    }

    // The Osmo 360 II: upright it is the product's own mount, so switching
    // stabilisation on does not turn the view round ...
    const meta::DjmdSchema ii = meta::DjmdSchema::Osmo360II;
    REQUIRE(levellingMount(upright, worldUp, ii).distance(productMount(ii)) < 1e-12);
    // ... upside down the same forward with the other side up ...
    const Mat3d down = levellingMount(upsideDown, worldUp, ii);
    REQUIRE((down.col(1) - Vec3d{0.0, -1.0, 0.0}).norm() < 1e-12);
    REQUIRE((down.col(2) - Vec3d{0.0, 0.0, -1.0}).norm() < 1e-12);
    REQUIRE_THAT(down.determinant(), Catch::Matchers::WithinAbs(1.0, 1e-12));
    // ... and with no side of it vertical, the frame of its attitude reading.
    const Mat3d neither = Mat3d::fromColumns(Vec3d{1.0, 0.0, 0.0}, Vec3d{0.0, 0.0, -1.0}, Vec3d{0.0, 1.0, 0.0});
    for (const std::vector<Quatd>* clip : {&onItsSide, &lensUp, &lensDown}) {
        REQUIRE(levellingMount(*clip, worldUp, ii).distance(neither) < 1e-12);
    }
    // Nothing to measure (no samples, garbage, no up): a proper rotation
    // still, and non-finite samples do not sway the good ones.
    const double nan = std::numeric_limits<double>::quiet_NaN();
    REQUIRE(levellingMount({}, worldUp, ii).distance(neither) < 1e-12);
    REQUIRE(levellingMount({Quatd{nan, 0.0, 0.0, 0.0}}, worldUp, ii).distance(neither) < 1e-12);
    REQUIRE(levellingMount(upright, Vec3d{0.0, 0.0, 0.0}, ii).distance(neither) < 1e-12);
    std::vector<Quatd> withGarbage = upright;
    withGarbage.push_back(Quatd{nan, nan, nan, nan});
    REQUIRE(levellingMount(withGarbage, worldUp, ii).distance(productMount(ii)) < 1e-12);
}

namespace {

/// A clip opened the way the engines open one, from bytes in memory: the
/// metadata track, the lens rig of its selected calibration at its own
/// stream scale, and the stabilisation correction of every frame
/// (ImporterInstance::rebuildStabilization and stabilizationFor, step by
/// step, and osvtool's Pipeline alike).
struct OpenedClip {
    SampleMeta meta;
    LensRig rig;
    std::vector<Quatd> perFrame;  ///< body -> world per frame (empty with stabilisation off).

    /// view -> body of every frame under `mode`.
    std::vector<Mat3d> corrections(StabilizationMode mode) {
        const std::uint32_t frames = meta.track.frameCount();
        StabilizationParams params;
        params.mode = mode;
        params.mount = productMount(meta.track.schema());
        if (mode == StabilizationMode::Off) {
            return std::vector<Mat3d>(frames, params.mount);
        }
        AttitudeTrack::Options options;
        ConventionProbe::autoDetect(meta.track).applyTo(options);
        options.vibrationCutoffHz = captureMatchedCutoffHz(meta.track.clip(), kStabilisationVibrationCutoffHz);
        auto built = AttitudeTrack::build(meta.track, options);
        REQUIRE(built.ok());
        REQUIRE(built.value().sampleCount() == frames);
        const Vec3d up = built.value().worldUp();
        const Quatd reference = built.value().worldFromBody(built.value().beginUs());
        perFrame = built.value().perFrame(meta.track);
        params.mount = levellingMount(perFrame, up, meta.track.schema());
        std::vector<Quatd> smoothed;
        if (stabilizationUsesSmoothing(mode)) {
            smoothed = Smoother(params.smoothSigmaFrames).smooth(perFrame);
        }
        std::vector<Mat3d> out;
        for (std::uint32_t i = 0; i < frames; ++i) {
            std::optional<Quatd> s;
            if (!smoothed.empty()) {
                s = smoothed[i];
            }
            out.push_back(stabilizationBodyFromWorld(perFrame[i], params, reference, up, s));
        }
        return out;
    }
};

/// Open an Osmo 360 II clip whose schema is spelled `proto`, one attitude per
/// frame.  On the heap: the track keeps a pointer to its file.
std::unique_ptr<OpenedClip> openOsmo360II(const std::string& proto, const std::vector<meta::Quaternion>& attitudes) {
    auto c = std::make_unique<OpenedClip>();
    auto file = OsvFile::fromBuffer(osvtest::osmo360ii::clip(proto, attitudes));
    REQUIRE(file.ok());
    c->meta.file = std::move(file).value();
    auto track = meta::MetadataTrack::load(c->meta.file);
    REQUIRE(track.ok());
    c->meta.track = std::move(track).value();
    REQUIRE(c->meta.track.frameCount() == attitudes.size());
    // ---- the rig, from the clip's own calibration and its own scale ------------
    auto calibration = meta::CalibrationSelector::select(c->meta.track.stream(), {}, nullptr);
    REQUIRE(calibration.ok());
    REQUIRE(calibration.value().sourceMaster == "native_refine_master");
    const meta::ClipMeta& clip = c->meta.track.clip();
    const double fx = 0.5 * (calibration.value().slave.fx + calibration.value().master.fx);
    auto scaling = StreamScaling::derive(3000, 3000, static_cast<int>(clip.sensorW), static_cast<int>(clip.sensorH),
                                         clip.digitalFocalLength, fx);
    REQUIRE(scaling.ok());
    REQUIRE(scaling.value().scale == 3000.0 / 3840.0);
    auto rig = LensRig::build(calibration.value(), scaling.value(), FocalSource::DigitalFocalLength,
                              clip.digitalFocalLength, ExtrinsicConvention{});
    REQUIRE(rig.ok());
    c->rig = std::move(rig).value();
    return c;
}

}  // namespace

TEST_CASE("The Osmo 360 II keeps the view and the horizon it had as an Avata 360", "[attitude][stab]") {
    // Before the camera was known its clips were read as an Avata 360's: the
    // stored quaternion, relative to the master lens, as body -> lens, and the
    // aircraft's mount.  The very same bytes under a name nobody knows still
    // are, so that is the old reading, run through the same code.  The new one
    // takes the lens extrinsics from the Euler angles and turns the mount with
    // the body.  Every view ray must land where it did, on the same lens; what
    // may differ is the camera's own roll, pitch and yaw in the body, 1.1 deg
    // in all, which the old reading did not have.
    const Vec3d worldUp{0.0, 0.0, 1.0};
    const AttitudeConvention conv{};

    // ---- the poses -----------------------------------------------------------------
    // The recorded first frame, then a handheld stretch around it: headings
    // that turn and tilts of up to 20 degrees.
    std::vector<Quatd> poses{worldFromBodyQuat(osvtest::osmo360ii::kFirstAttitude, conv)};
    std::mt19937_64 rng(1702u);
    std::uniform_real_distribution<double> tilt(-20.0, 20.0);
    for (int i = 1; i < 40; ++i) {
        poses.push_back(Quatd::fromMatrix(Mat3d::rotZ(deg2rad(9.0 * i)) * Mat3d::rotX(deg2rad(tilt(rng))) *
                                          Mat3d::rotY(deg2rad(tilt(rng)))));
    }
    // encode() is the inverse of the reading, the recorded floats included.
    REQUIRE(std::fabs(encode(poses[0], conv).x - osvtest::osmo360ii::kFirstAttitude.x) < 1e-6);

    // ---- the view directions: the whole sphere -------------------------------------
    std::vector<Vec3d> views{Vec3d{0.0, 1.0, 0.0}, Vec3d{0.0, 0.0, 1.0}, Vec3d{1.0, 0.0, 0.0}};
    std::normal_distribution<double> gauss(0.0, 1.0);
    for (int i = 0; i < 200; ++i) {
        views.push_back(Vec3d{gauss(rng), gauss(rng), gauss(rng)}.normalized());
    }

    struct Hold {
        const char* name;
        double rollDeg;  ///< Turn about the camera's own forward.
        double pitchDeg; ///< Turn about its right.
    };
    const Hold holds[] = {{"upright", 0.0, 0.0},
                          {"upside down", 180.0, 0.0},
                          {"on its side", 90.0, 0.0},
                          {"a lens up", 0.0, 90.0},
                          {"the other lens up", 0.0, -90.0}};
    for (const Hold& hold : holds) {
        const Quatd turn = Quatd::fromMatrix(Mat3d::rotX(deg2rad(hold.pitchDeg)) * Mat3d::rotY(deg2rad(hold.rollDeg)));
        std::vector<meta::Quaternion> attitudes;
        for (const Quatd& pose : poses) {
            attitudes.push_back(encode(pose * turn, conv));
        }
        const auto before = openOsmo360II("dvtm_unknown.proto", attitudes);
        const auto now = openOsmo360II(meta::kOsmo360IIProtoFile, attitudes);
        REQUIRE(before->meta.track.schema() == meta::DjmdSchema::Avata360);
        REQUIRE(now->meta.track.schema() == meta::DjmdSchema::Osmo360II);

        // The bodies differ as the two readings say: the old one is the master
        // lens itself, the new one the Osmo 360's, whose seam plane every
        // stage of the stitch is built around.
        REQUIRE(rad2deg(before->rig.opticalAxisBody(kMasterLens).angleTo(Vec3d{0.0, 0.0, 1.0})) < 1e-3);
        REQUIRE(rad2deg(now->rig.opticalAxisBody(kMasterLens).angleTo(Vec3d{0.0, 1.0, 0.0})) < 0.5);
        REQUIRE(rad2deg(now->rig.opticalAxisBody(kSlaveLens).angleTo(Vec3d{0.0, -1.0, 0.0})) < 0.5);
        REQUIRE(rad2deg(now->rig.imageDownBody(kMasterLens).angleTo(Vec3d{0.0, 0.0, -1.0})) < 1.5);

        for (const StabilizationMode mode : {StabilizationMode::Off, StabilizationMode::HorizonLock,
                                             StabilizationMode::Full, StabilizationMode::Smooth,
                                             StabilizationMode::SmoothLevel}) {
            const std::vector<Mat3d> c0 = before->corrections(mode);
            const std::vector<Mat3d> c1 = now->corrections(mode);
            REQUIRE(c0.size() == c1.size());
            double worstDeg = 0.0;
            double worstTiltDeg = 0.0;
            std::size_t otherLens = 0;
            for (std::size_t f = 0; f < c0.size(); ++f) {
                for (const Vec3d& view : views) {
                    Vec3d was[kLensCount];
                    Vec3d is[kLensCount];
                    for (int lens = 0; lens < kLensCount; ++lens) {
                        const auto l = static_cast<std::size_t>(lens);
                        was[lens] = before->rig.bodyToLens[l] * (c0[f] * view);
                        is[lens] = now->rig.bodyToLens[l] * (c1[f] * view);
                        worstDeg = std::max(worstDeg, rad2deg(was[lens].angleTo(is[lens])));
                    }
                    // The lens that sees the ray nearer its axis.  Within 1.5
                    // degrees of the seam the two are as good as equal.
                    const bool wasMaster = was[kMasterLens].z > was[kSlaveLens].z;
                    const bool isMaster = is[kMasterLens].z > is[kSlaveLens].z;
                    if (std::fabs(was[kMasterLens].z) > std::sin(deg2rad(1.5)) && wasMaster != isMaster) {
                        ++otherLens;
                    }
                }
                // Both levelled modes put the view's up on the world's.
                if (mode == StabilizationMode::HorizonLock || mode == StabilizationMode::SmoothLevel) {
                    const Vec3d up = now->perFrame[f].toMatrix() * (c1[f] * Vec3d{0.0, 0.0, 1.0});
                    worstTiltDeg = std::max(worstTiltDeg, rad2deg(up.angleTo(worldUp)));
                }
            }
            INFO(hold.name << ", " << stabilizationModeName(mode) << ": worst ray " << worstDeg << " deg, "
                           << otherLens << " on the other lens, horizon " << worstTiltDeg << " deg");
            REQUIRE(worstDeg < 1.5);
            REQUIRE(worstDeg > 0.5);  // the camera's own 1.07 deg of roll is in it now
            REQUIRE(otherLens == 0);
            REQUIRE(worstTiltDeg < 1e-4);
            // And the view looks out of the slave lens where nothing moves it.
            if (mode == StabilizationMode::Off) {
                const Vec3d forward = c1[0] * Vec3d{0.0, 1.0, 0.0};
                REQUIRE(rad2deg(forward.angleTo(now->rig.opticalAxisBody(kSlaveLens))) < 1.0);
            }
        }
    }
}

TEST_CASE("A lenses-level rig keeps the unmounted levelling exactly", "[attitude][stab]") {
    const Vec3d worldUp{0.0, 0.0, 1.0};
    std::mt19937_64 rng(11u);
    // Handheld: +Y within 40 degrees of the horizon on every pose.
    std::vector<Quatd> clip;
    for (int i = 0; i < 64; ++i) {
        const double yaw = deg2rad(std::uniform_real_distribution<double>(-180.0, 180.0)(rng));
        const double pitch = deg2rad(std::uniform_real_distribution<double>(-40.0, 40.0)(rng));
        const double roll = deg2rad(std::uniform_real_distribution<double>(-60.0, 60.0)(rng));
        clip.push_back(Quatd::fromMatrix(Mat3d::rotZ(yaw) * Mat3d::rotX(pitch) * Mat3d::rotY(roll)));
    }
    const Mat3d mount = levellingMount(clip, worldUp);
    REQUIRE(mount.distance(Mat3d::identity()) == 0.0);
    // With the identity mount the correction is bit for bit what it was.
    for (const StabilizationMode mode : {StabilizationMode::HorizonLock, StabilizationMode::SmoothLevel}) {
        StabilizationParams plain;
        plain.mode = mode;
        StabilizationParams withMount = plain;
        withMount.mount = mount;
        for (std::size_t k = 0; k < clip.size(); ++k) {
            const Mat3d a = stabilizationBodyFromWorld(clip[k], plain, clip[0], worldUp, clip[(k + 1) % clip.size()]);
            const Mat3d b =
                stabilizationBodyFromWorld(clip[k], withMount, clip[0], worldUp, clip[(k + 1) % clip.size()]);
            for (int i = 0; i < 9; ++i) {
                REQUIRE(a.m[i] == b.m[i]);
            }
        }
    }
    // Degenerate input: no samples, non-finite samples or no up axis.
    REQUIRE(levellingMount({}, worldUp).distance(Mat3d::identity()) == 0.0);
    const double nan = std::numeric_limits<double>::quiet_NaN();
    REQUIRE(levellingMount({Quatd{nan, 0.0, 0.0, 0.0}}, worldUp).distance(Mat3d::identity()) == 0.0);
    REQUIRE(levellingMount(clip, Vec3d{0.0, 0.0, 0.0}).distance(Mat3d::identity()) == 0.0);
    // A mount that is not a rotation is ignored rather than applied.
    StabilizationParams corrupt;
    corrupt.mode = StabilizationMode::HorizonLock;
    corrupt.mount = Mat3d::fromColumns(Vec3d{2.0, 0.0, 0.0}, Vec3d{0.0, 1.0, 0.0}, Vec3d{0.0, 0.0, 1.0});
    StabilizationParams plain;
    plain.mode = StabilizationMode::HorizonLock;
    REQUIRE(stabilizationBodyFromWorld(clip[3], corrupt, clip[0], worldUp)
                .distance(stabilizationBodyFromWorld(clip[3], plain, clip[0], worldUp)) == 0.0);
}

TEST_CASE("Quaternion log/exp and ZXY Euler round trips", "[attitude][stab]") {
    std::mt19937_64 rng(9u);
    for (int n = 0; n < 200; ++n) {
        const Quatd q = randomQuat(rng);
        // angleTo() resolves only ~3e-8 near identity (acos of 1 - eps), so
        // compare components, allowing for the q / -q sign ambiguity.
        const Quatd back = quatExp(quatLog(q));
        const double dPlus = std::fabs(back.w - q.w) + std::fabs(back.x - q.x) + std::fabs(back.y - q.y) +
                             std::fabs(back.z - q.z);
        const double dMinus = std::fabs(back.w + q.w) + std::fabs(back.x + q.x) + std::fabs(back.y + q.y) +
                              std::fabs(back.z + q.z);
        REQUIRE(std::min(dPlus, dMinus) < 1e-12);
        const Vec3d v = quatLog(q);
        REQUIRE(v.norm() <= kPi + 1e-12);
        // Euler decomposition of a rotation built from the same angles.
        const Mat3d r = q.toMatrix();
        const EulerZXY e = eulerZXY(r);
        REQUIRE(fromEulerZXY(e).distance(r) < 1e-9);
    }
    // Known angles come back as given.
    EulerZXY given;
    given.yaw = deg2rad(20.0);
    given.pitch = deg2rad(-35.0);
    given.roll = deg2rad(12.0);
    const EulerZXY back = eulerZXY(fromEulerZXY(given));
    REQUIRE_THAT(back.yaw, Catch::Matchers::WithinAbs(given.yaw, 1e-12));
    REQUIRE_THAT(back.pitch, Catch::Matchers::WithinAbs(given.pitch, 1e-12));
    REQUIRE_THAT(back.roll, Catch::Matchers::WithinAbs(given.roll, 1e-12));
    // Small and zero rotations.
    REQUIRE(quatLog(Quatd::identity()).norm() == 0.0);
    REQUIRE(quatExp(Vec3d{}).angleTo(Quatd::identity()) == 0.0);
    REQUIRE(quatExp(Vec3d{std::nan(""), 0.0, 0.0}).angleTo(Quatd::identity()) == 0.0);
    const Vec3d tiny{1e-9, -2e-9, 3e-9};
    REQUIRE((quatLog(quatExp(tiny)) - tiny).norm() < 1e-15);
}

TEST_CASE("Smoother: Gaussian log-map window", "[attitude][stab]") {
    // A constant sequence is unchanged.
    const Quatd constant = Quatd::fromAxisAngle(Vec3d{1.0, 2.0, 3.0}, 0.7);
    std::vector<Quatd> flat(50, constant);
    const Smoother smoother(5.0);
    REQUIRE(smoother.halfWidth() == 15);
    for (const Quatd& q : smoother.smooth(flat)) {
        REQUIRE(q.angleTo(constant) < 1e-12);
    }
    // A slow rotation with jitter: the smoothed track stays close to the
    // underlying slow rotation and is smoother than the input.
    std::mt19937_64 rng(3u);
    std::normal_distribution<double> jitter(0.0, deg2rad(2.0));
    std::vector<Quatd> noisy;
    std::vector<Quatd> clean;
    for (int i = 0; i < 300; ++i) {
        const Quatd base = Quatd::fromAxisAngle(Vec3d{0.0, 0.0, 1.0}, deg2rad(0.2 * i));
        clean.push_back(base);
        noisy.push_back(base * quatExp(Vec3d{jitter(rng), jitter(rng), jitter(rng)}));
    }
    const std::vector<Quatd> smoothed = smoother.smooth(noisy);
    REQUIRE(smoothed.size() == noisy.size());
    double noisyErr = 0.0;
    double smoothErr = 0.0;
    for (std::size_t i = 20; i + 20 < noisy.size(); ++i) {
        noisyErr += noisy[i].angleTo(clean[i]);
        smoothErr += smoothed[i].angleTo(clean[i]);
    }
    REQUIRE(smoothErr < 0.5 * noisyErr);
    // Sigma <= 0 disables smoothing; out-of-range index is identity.
    const Smoother off(0.0);
    REQUIRE(off.halfWidth() == 0);
    REQUIRE(off.smoothedAt(noisy, 7).angleTo(noisy[7]) < 1e-12);
    REQUIRE(smoother.smoothedAt(noisy, 999).angleTo(Quatd::identity()) == 0.0);
    REQUIRE(smoother.smooth({}).empty());
}

// -----------------------------------------------------------------------------
//  Sample clip
// -----------------------------------------------------------------------------
TEST_CASE("AttitudeTrack sparse track reproduces the per-frame attitude", "[attitude][sample]") {
    OSV_REQUIRE_SAMPLE();
    const std::unique_ptr<SampleMeta> sample = openSample();
    const SampleMeta& s = *sample;
    REQUIRE(s.track.frameCount() == 65);

    AttitudeTrack::Options options;
    auto built = AttitudeTrack::build(s.track, options);
    REQUIRE(built.ok());
    const AttitudeTrack& track = built.value();
    REQUIRE(track.sampleCount() == 65);
    REQUIRE(track.beginUs() < track.endUs());

    for (std::uint32_t i = 0; i < s.track.frameCount(); ++i) {
        const auto frame = s.track.frame(i);
        REQUIRE(frame.ok());
        REQUIRE(frame.value().camera.attitude.present);
        const Quatd expected = worldFromBodyQuat(frame.value().camera.attitude, options.conv);
        const Quatd got = track.worldFromBody(static_cast<double>(frame.value().timestampUs));
        INFO("frame " << i);
        REQUIRE(got.angleTo(expected) < 1e-6);
    }
    // Between frames the track moves a little but never jumps (static clip).
    const double t0 = static_cast<double>(s.track.frame(0).value().timestampUs);
    REQUIRE(track.worldFromBody(t0 + 0.5 * kFramePeriodUs).angleTo(track.worldFromBody(t0)) < deg2rad(0.5));
}

TEST_CASE("Capture timing: readout, the middle row's moment and the matched cutoff", "[attitude][timing]") {
    // The three modes measured against their own pictures (AttitudeTrack.h).
    meta::ClipMeta k8;
    k8.lro = 4226;  // ns per sensor line
    k8.sensorH = 3840;
    meta::ClipMeta k6;
    k6.lro = 3429;
    k6.sensorH = 3840;
    REQUIRE_THAT(sensorReadoutUs(k8), Catch::Matchers::WithinAbs(16227.84, 0.01));
    REQUIRE_THAT(sensorReadoutUs(k6), Catch::Matchers::WithinAbs(13167.36, 0.01));

    // readout / 2 - exposure / 2, within a third of a millisecond of the
    // moment the far field says each clip's middle row was taken.
    const auto exposure = [](std::int32_t num, std::int32_t den) {
        meta::CameraFrame camera;
        camera.exposureTime = {num, den};
        return camera;
    };
    REQUIRE_THAT(captureCentreOffsetUs(k8, exposure(1, 2567)), Catch::Matchers::WithinAbs(8080.0, 300.0));  // day
    REQUIRE_THAT(captureCentreOffsetUs(k8, exposure(1, 100)), Catch::Matchers::WithinAbs(3270.0, 300.0));   // night
    REQUIRE_THAT(captureCentreOffsetUs(k6, exposure(1, 208)), Catch::Matchers::WithinAbs(4330.0, 300.0));   // airborne
    // A frame without a usable exposure is an instant: half the readout.
    REQUIRE_THAT(captureCentreOffsetUs(k8, meta::CameraFrame{}), Catch::Matchers::WithinAbs(8113.92, 0.01));
    REQUIRE_THAT(captureCentreOffsetUs(k8, exposure(1, 0)), Catch::Matchers::WithinAbs(8113.92, 0.01));
    REQUIRE_THAT(captureCentreOffsetUs(k8, exposure(-1, 100)), Catch::Matchers::WithinAbs(8113.92, 0.01));
    REQUIRE_THAT(captureCentreOffsetUs(k8, exposure(2, 1)), Catch::Matchers::WithinAbs(8113.92, 0.01));  // 2 s: absurd

    // The cutoff follows the readout: 0.459 / readout.
    REQUIRE_THAT(captureMatchedCutoffHz(k8, 12.0), Catch::Matchers::WithinAbs(28.3, 0.2));
    REQUIRE_THAT(captureMatchedCutoffHz(k6, 12.0), Catch::Matchers::WithinAbs(34.9, 0.2));

    // Nothing recorded, or nothing believable: no readout, no shift, the fallback.
    meta::ClipMeta none;
    REQUIRE(sensorReadoutUs(none) == 0.0);
    REQUIRE(captureCentreOffsetUs(none, exposure(1, 100)) == 0.0);
    REQUIRE(captureMatchedCutoffHz(none, 12.0) == 12.0);
    meta::ClipMeta absurd;
    absurd.lro = 4000000;  // 4 ms per line: 15 s per frame
    absurd.sensorH = 3840;
    REQUIRE(sensorReadoutUs(absurd) == 0.0);
    REQUIRE(captureMatchedCutoffHz(absurd, 12.0) == 12.0);
    // A slow readout never hides a shake below the fallback; a very fast one
    // stops at 60 Hz; a nonsensical fallback is no cutoff.
    meta::ClipMeta slow;
    slow.lro = 12000;
    slow.sensorH = 3840;  // 46 ms: matched cutoff 10 Hz
    REQUIRE(captureMatchedCutoffHz(slow, 12.0) == 12.0);
    meta::ClipMeta fast;
    fast.lro = 500;
    fast.sensorH = 3840;  // 1.9 ms: matched cutoff 239 Hz
    REQUIRE(captureMatchedCutoffHz(fast, 12.0) == 60.0);
    REQUIRE(captureMatchedCutoffHz(none, std::numeric_limits<double>::quiet_NaN()) == 0.0);
    REQUIRE(captureMatchedCutoffHz(none, -5.0) == 0.0);
}

TEST_CASE("AttitudeTrack dense track: a frame's stamp reads the attitude of its middle row", "[attitude][sample]") {
    OSV_REQUIRE_SAMPLE();
    const std::unique_ptr<SampleMeta> sample = openSample();
    const SampleMeta& s = *sample;
    // The sample clip records its sensor's readout: the measured rule applies.
    REQUIRE(s.track.clip().imuSamplingRate == 1000);
    REQUIRE(sensorReadoutUs(s.track.clip()) > 10000.0);

    AttitudeTrack::Options options;
    options.dense = true;
    auto built = AttitudeTrack::build(s.track, options);
    REQUIRE(built.ok());
    const AttitudeTrack& dense = built.value();
    // 16-17 quaternions per frame.
    REQUIRE(dense.sampleCount() >= 65u * 16u);
    REQUIRE(dense.sampleCount() <= 65u * 17u);

    // Every frame, from its own batch alone: the batch says when its first
    // sample was taken, the middle row was taken readout / 2 - exposure / 2
    // after the frame stamp, and the track at the frame stamp must be the
    // batch's attitude at exactly that moment.
    double meanIndex = 0.0;
    for (std::uint32_t i = 0; i < s.track.frameCount(); ++i) {
        const auto frame = s.track.frame(i);
        REQUIRE(frame.ok());
        REQUIRE(frame.value().imu.has_value());
        const meta::ImuBatch& batch = frame.value().imu->current;
        REQUIRE(batch.q.size() > 8);
        const std::int32_t stampAfterFrame = static_cast<std::int32_t>(
            batch.ts - static_cast<std::uint32_t>(frame.value().timestampUs & 0xFFFFFFFFull));
        // The batch starts within a millisecond or so of its frame's stamp
        // (-979 .. +26 us on the 8K clips measured, up to +168 us here).
        REQUIRE(stampAfterFrame <= 1500);
        REQUIRE(stampAfterFrame >= -1500);
        const double centreUs = captureCentreOffsetUs(s.track.clip(), frame.value().camera);
        REQUIRE(centreUs > 3000.0);
        REQUIRE(centreUs < 6000.0);
        const double index = (centreUs - static_cast<double>(stampAfterFrame)) / 1000.0;
        meanIndex += index;
        const std::size_t lo = static_cast<std::size_t>(std::floor(index));
        REQUIRE(lo + 1 < batch.q.size());
        const Quatd qa = worldFromBodyQuat(batch.q[lo], options.conv);
        const Quatd qb = worldFromBodyQuat(batch.q[lo + 1], options.conv);
        const Quatd expected = Quatd::slerp(qa, qb, index - static_cast<double>(lo));
        const Quatd got = dense.worldFromBody(static_cast<double>(frame.value().timestampUs));
        INFO("frame " << i << ": batch index " << index);
        REQUIRE(got.angleTo(expected) < 1e-4);
    }
    // On this clip that is between samples 4 and 5 - the old fixed anchor
    // was nearly right here, and nowhere else (8 at 8K by day).
    meanIndex /= static_cast<double>(s.track.frameCount());
    INFO("mean batch index of the middle row " << meanIndex);
    REQUIRE(meanIndex > 4.0);
    REQUIRE(meanIndex < 5.5);
}

// -----------------------------------------------------------------------------
//  The vibration low-pass
// -----------------------------------------------------------------------------
TEST_CASE("AttitudeTrack::lowPass keeps a slow turn and removes an engine vibration", "[attitude]") {
    // 1 kHz samples over 2 s: a 5 degree yaw swing at 0.5 Hz (the motion a
    // stabiliser must follow) with a 0.05 degree buzz at 89 Hz on top (the
    // airborne sample clip's engine line).
    constexpr double kRate = 1000.0;
    constexpr double kSeconds = 2.0;
    std::vector<AttitudeTrack::Sample> noisy;
    std::vector<Quatd> clean;
    for (int i = 0; i <= static_cast<int>(kRate * kSeconds); ++i) {
        const double t = static_cast<double>(i) / kRate;
        const double slow = deg2rad(5.0) * std::sin(2.0 * kPi * 0.5 * t);
        const double buzz = deg2rad(0.05) * std::sin(2.0 * kPi * 89.0 * t);
        const Quatd slowQ = quatExp(Vec3d{0.0, 0.0, slow});
        clean.push_back(slowQ);
        noisy.push_back(AttitudeTrack::Sample{t * 1.0e6, slowQ * quatExp(Vec3d{0.0, 0.0, buzz})});
    }
    const std::vector<AttitudeTrack::Sample> filtered = AttitudeTrack::lowPass(noisy, 12.0);
    REQUIRE(filtered.size() == noisy.size());
    double worstToClean = 0.0;
    double worstNoisy = 0.0;
    // Away from the ends, where the window is one-sided.
    for (std::size_t i = 100; i + 100 < filtered.size(); ++i) {
        REQUIRE(filtered[i].tUs == noisy[i].tUs);
        worstToClean = std::max(worstToClean, rad2deg(filtered[i].worldFromBody.angleTo(clean[i])));
        worstNoisy = std::max(worstNoisy, rad2deg(noisy[i].worldFromBody.angleTo(clean[i])));
    }
    // The buzz is gone (0.05 deg -> under 0.005 deg) and the slow swing is
    // kept to within a hundredth of a degree (-3 dB at 12 Hz leaves 0.5 Hz
    // attenuated by less than 0.1 %).
    REQUIRE(worstNoisy > 0.045);
    REQUIRE(worstToClean < 0.01);

    // No cutoff, or a nonsensical one: the samples come back as they are.
    for (const double cutoff : {0.0, -3.0, std::numeric_limits<double>::quiet_NaN()}) {
        const std::vector<AttitudeTrack::Sample> same = AttitudeTrack::lowPass(noisy, cutoff);
        REQUIRE(same.size() == noisy.size());
        REQUIRE(same[500].worldFromBody.angleTo(noisy[500].worldFromBody) < 1e-12);
    }
    REQUIRE(AttitudeTrack::lowPass({}, 12.0).empty());
    REQUIRE(AttitudeTrack::lowPass({noisy[0]}, 12.0).size() == 1);
}

TEST_CASE("AttitudeTrack with a vibration cutoff is dense and steadies the sample's per-frame attitude",
          "[attitude][sample]") {
    OSV_REQUIRE_SAMPLE();
    const std::unique_ptr<SampleMeta> sample = openSample();
    const SampleMeta& s = *sample;

    AttitudeTrack::Options sparseOpt;
    auto sparseBuilt = AttitudeTrack::build(s.track, sparseOpt);
    REQUIRE(sparseBuilt.ok());
    const AttitudeTrack& sparse = sparseBuilt.value();
    REQUIRE_FALSE(sparse.dense());
    REQUIRE(sparse.vibrationCutoffHz() == 0.0);

    AttitudeTrack::Options filteredOpt;
    filteredOpt.vibrationCutoffHz = 12.0;
    auto filteredBuilt = AttitudeTrack::build(s.track, filteredOpt);
    REQUIRE(filteredBuilt.ok());
    const AttitudeTrack& filtered = filteredBuilt.value();
    // Dense without asking for it: the cutoff needs every batch sample.
    REQUIRE(filtered.dense());
    REQUIRE(filtered.vibrationCutoffHz() == 12.0);
    REQUIRE(filtered.sampleCount() >= 65u * 16u);

    // One orientation per frame from each, at the frame timestamps.
    const std::vector<Quatd> a = sparse.perFrame(s.track);
    const std::vector<Quatd> b = filtered.perFrame(s.track);
    REQUIRE(a.size() == 65);
    REQUIRE(b.size() == 65);
    // The sparse per-frame samples carry the engine's 89 Hz line aliased to a
    // sign flip every frame (+-0.1-0.2 deg); the filtered track does not.
    double sparseStep = 0.0;
    double filteredStep = 0.0;
    double worstApart = 0.0;
    for (std::size_t i = 1; i < a.size(); ++i) {
        sparseStep += std::pow(rad2deg(a[i].angleTo(a[i - 1])), 2.0);
        filteredStep += std::pow(rad2deg(b[i].angleTo(b[i - 1])), 2.0);
        worstApart = std::max(worstApart, rad2deg(a[i].angleTo(b[i])));
    }
    sparseStep = std::sqrt(sparseStep / static_cast<double>(a.size() - 1));
    filteredStep = std::sqrt(filteredStep / static_cast<double>(a.size() - 1));
    INFO("frame-to-frame rotation rms: sparse " << sparseStep << " deg, filtered " << filteredStep << " deg; "
         << "largest difference between the two per-frame attitudes " << worstApart << " deg");
    REQUIRE(sparseStep > 0.08);
    REQUIRE(filteredStep < 0.4 * sparseStep);
    // And it is the same clip: the filtered attitude never strays from the
    // recorded one by more than the vibration it took out.
    REQUIRE(worstApart < 0.5);
}

TEST_CASE("AttitudeTrack clock fit: 1006 ticks per IMU sample", "[attitude][sample]") {
    OSV_REQUIRE_SAMPLE();
    const std::unique_ptr<SampleMeta> sample = openSample();
    const SampleMeta& s = *sample;
    auto built = AttitudeTrack::build(s.track, AttitudeTrack::Options{});
    REQUIRE(built.ok());
    const AttitudeTrack::ClockFit fit = built.value().clockFit();
    REQUIRE(fit.n == 65);
    // The attitude clock advances 1006 ticks per ~1 kHz IMU sample and runs
    // at the same rate as the frame timestamps (about 16684 ticks per frame
    // period).
    REQUIRE_THAT(fit.ticksPerSample, Catch::Matchers::WithinAbs(1006.0, 5.0));
    REQUIRE_THAT(fit.ticksPerUs, Catch::Matchers::WithinAbs(1.0, 1e-3));
    REQUIRE_THAT(fit.ticksPerUs * kFramePeriodUs, Catch::Matchers::WithinAbs(16683.5, 20.0));
    // Each batch starts on the first IMU sample after the frame time, so the
    // residual is uniform over one 1 ms sample period: rms ~ 1000 / sqrt(12)
    // = 289 us.  Anything much larger would mean the clocks drift apart.
    REQUIRE(fit.rmsUs < 400.0);
    REQUIRE(fit.rmsUs > 0.0);
}

TEST_CASE("ConventionProbe on the sample clip", "[attitude][sample]") {
    OSV_REQUIRE_SAMPLE();
    const std::unique_ptr<SampleMeta> sample = openSample();
    const SampleMeta& s = *sample;

    // camera_acc on this (static) clip is a motion measurement, not a clean
    // gravity vector: its magnitude swings between 0.4 and 3.4 while the
    // attitude drifts 1.35 deg over the whole clip, so no reading scores
    // well against it.  The probe must still run over every frame and
    // return a well-formed ranking.
    const std::vector<ConventionScore> scores = ConventionProbe::scoreAll(s.track);
    REQUIRE(scores.size() == 16);
    for (const ConventionScore& sc : scores) {
        REQUIRE(sc.framesUsed == 65);
        REQUIRE(std::isfinite(sc.meanGravityAngleDeg));
        REQUIRE(sc.meanGravityAngleDeg >= 0.0);
        REQUIRE(sc.meanGravityAngleDeg <= 90.0);
        REQUIRE(sc.stdDeg >= 0.0);
    }
    const ConventionScore best = ConventionProbe::best(s.track);
    REQUIRE(best.framesUsed == 65);
    for (const ConventionScore& sc : scores) {
        REQUIRE(best.meanGravityAngleDeg <= sc.meanGravityAngleDeg);
    }

    // Discriminating check (verified by rendering with horizon lock): the
    // sample clip was shot from an aircraft with the lens axes horizontal and
    // the sky centred on the body -X direction.  Under the default reading
    // (q' = (f3; -f1, f2, f0), +Z up) the world up vector lands near body -X
    // on every frame - and so it does under the 0.5.0 reading (XYZW,
    // body->world, -Y up): at this one, nearly constant pose the two agree,
    // which is why the sample could never tell them apart.  The reading
    // assumed before both (XYZW, world->body, +Y up) does not level the
    // picture at all.
    const auto frame0 = s.track.frame(0);
    REQUIRE(frame0.ok());
    const meta::Quaternion att = frame0.value().camera.attitude;
    REQUIRE(att.present);
    REQUIRE_THAT(att.w, Catch::Matchers::WithinAbs(0.46131432, 1e-6));
    const AttitudeConvention documented{};
    REQUIRE(documented.order == QuatOrder::XYZW);
    REQUIRE(documented.sense == AttitudeSense::WorldToBody);
    REQUIRE(documented.up == WorldUp::Z);
    REQUIRE(documented.rigAxes);
    const Vec3d skyBody{-1.0, 0.0, 0.0};
    const Vec3d upDocumented = bodyFromWorldMatrix(att, documented) * worldUpVector(documented.up);
    INFO("world up in body frame: " << upDocumented.x << ", " << upDocumented.y << ", " << upDocumented.z);
    REQUIRE(rad2deg(upDocumented.angleTo(skyBody)) < 15.0);
    const Vec3d up050 = bodyFromWorldMatrix(att, kReading050) * worldUpVector(kReading050.up);
    REQUIRE(rad2deg(up050.angleTo(skyBody)) < 15.0);
    const AttitudeConvention previous{QuatOrder::XYZW, AttitudeSense::WorldToBody, WorldUp::Y, false};
    const Vec3d upPrevious = bodyFromWorldMatrix(att, previous) * worldUpVector(WorldUp::Y);
    REQUIRE(rad2deg(upPrevious.angleTo(skyBody)) > 30.0);
    // And it holds for every frame of the clip, not just the first.
    for (std::uint32_t i = 0; i < s.track.frameCount(); ++i) {
        const auto f = s.track.frame(i);
        REQUIRE(f.ok());
        const Vec3d up = bodyFromWorldMatrix(f.value().camera.attitude, documented) * worldUpVector(documented.up);
        REQUIRE(rad2deg(up.angleTo(skyBody)) < 15.0);
    }
}

TEST_CASE("On the sample clip the 0.5.1 body up equals the 0.5.0 -Y body up within 1 deg on every frame",
          "[attitude][sample]") {
    // The maintainer's airborne sample was levelled by eye under the 0.5.0
    // reading (-Y up); its horizon must not move with the new reading.
    // Both the .OSV and its .LRF proxy, every recorded frame.
    OSV_REQUIRE_SAMPLE();
    std::vector<std::filesystem::path> clips{osvtest::sampleOsv()};
    if (osvtest::haveSampleLrf()) {
        clips.push_back(osvtest::sampleLrf());
    }
    for (const std::filesystem::path& clip : clips) {
        const std::unique_ptr<SampleMeta> sample = openSample(clip);
        const meta::MetadataTrack& track = sample->track;
        REQUIRE(track.frameCount() > 0);
        double worstDeg = 0.0;
        std::uint32_t compared = 0;
        for (std::uint32_t i = 0; i < track.frameCount(); ++i) {
            const auto f = track.frame(i);
            REQUIRE(f.ok());
            const meta::Quaternion& att = f.value().camera.attitude;
            if (!att.present) {
                continue;
            }
            const Vec3d upNow = bodyFromWorldMatrix(att, AttitudeConvention{}) * Vec3d{0.0, 0.0, 1.0};
            const Vec3d up050 = bodyFromWorldMatrix(att, kReading050) * Vec3d{0.0, -1.0, 0.0};
            worstDeg = std::max(worstDeg, rad2deg(upNow.angleTo(up050)));
            ++compared;
        }
        INFO(clip.filename().string() << ": " << compared << " frames, worst " << worstDeg << " deg");
        REQUIRE(compared == track.frameCount());
        REQUIRE(worstDeg < 1.0);
        // The accelerometer canary has no verdict on an airborne clip: its
        // camera_acc measures the flight, not gravity.
        const AutoConvention a = ConventionProbe::autoDetect(track);
        INFO(a.reason);
        REQUIRE(sameConvention(a.conv, AttitudeConvention{}));
        REQUIRE(a.measuredUp.norm() == 0.0);
        REQUIRE_FALSE(a.canaryJudged);
        REQUIRE_FALSE(a.canaryWarning);
    }
}

TEST_CASE("Stabilization Full on the sample clip is identity at the reference frame", "[attitude][sample]") {
    OSV_REQUIRE_SAMPLE();
    const std::unique_ptr<SampleMeta> sample = openSample();
    const SampleMeta& s = *sample;
    auto built = AttitudeTrack::build(s.track, AttitudeTrack::Options{});
    REQUIRE(built.ok());
    const AttitudeTrack& track = built.value();
    const Quatd reference = track.worldFromBody(track.beginUs());
    StabilizationParams params;
    params.mode = StabilizationMode::Full;
    REQUIRE(stabilizationBodyFromWorld(reference, params, reference, track.worldUp()).distance(Mat3d::identity()) <
            1e-12);
    // The last frame drifted about 1.35 deg from the first: the correction
    // is a rotation of that size, not identity and not garbage.
    const Quatd last = track.worldFromBody(track.endUs());
    const Mat3d c = stabilizationBodyFromWorld(last, params, reference, track.worldUp());
    const double angleDeg = rad2deg(Quatd::fromMatrix(c).angleTo(Quatd::identity()));
    REQUIRE(angleDeg > 0.5);
    REQUIRE(angleDeg < 3.0);
    // HorizonLock with the documented +Z-up reading keeps the view level.
    params.mode = StabilizationMode::HorizonLock;
    const Mat3d h = stabilizationBodyFromWorld(last, params, reference, track.worldUp());
    const Vec3d viewUpWorld = last.toMatrix() * (h * Vec3d{0.0, 0.0, 1.0});
    REQUIRE(rad2deg(viewUpWorld.angleTo(track.worldUp())) < 1e-6);
}

TEST_CASE("The sample clip is a lenses-level rig: its levelling mount is the identity", "[attitude][sample]") {
    OSV_REQUIRE_SAMPLE();
    const std::unique_ptr<SampleMeta> sample = openSample();
    auto built = AttitudeTrack::build(sample->track, AttitudeTrack::Options{});
    REQUIRE(built.ok());
    std::vector<Quatd> bodies;
    for (const auto& s : built.value().samples()) {
        bodies.push_back(s.worldFromBody);
    }
    REQUIRE(!bodies.empty());
    // A handheld Osmo 360: every levelled render stays exactly as it was.
    REQUIRE(levellingMount(bodies, built.value().worldUp()).distance(Mat3d::identity()) == 0.0);
}

TEST_CASE("Stabilization SmoothLevel on the sample clip is level on every frame and steadier in heading",
          "[attitude][sample]") {
    OSV_REQUIRE_SAMPLE();
    const std::unique_ptr<SampleMeta> sample = openSample();
    auto built = AttitudeTrack::build(sample->track, AttitudeTrack::Options{});
    REQUIRE(built.ok());
    const AttitudeTrack& track = built.value();
    REQUIRE(track.sampleCount() > 2);
    // The per-sample sequence and its smoothing, exactly as the importer
    // builds them (ImporterInstance::rebuildStabilization).
    std::vector<Quatd> bodies;
    for (const auto& s : track.samples()) {
        bodies.push_back(s.worldFromBody);
    }
    StabilizationParams level;
    level.mode = StabilizationMode::SmoothLevel;
    StabilizationParams horizon;
    horizon.mode = StabilizationMode::HorizonLock;
    const std::vector<Quatd> smoothed = Smoother(level.smoothSigmaFrames).smooth(bodies);
    REQUIRE(smoothed.size() == bodies.size());
    const Quatd reference = track.worldFromBody(track.beginUs());
    const Vec3d up = track.worldUp();

    // The view's forward axis in the world, on the horizontal plane.
    const auto forward = [](const Quatd& body, const Mat3d& c) {
        return body.toMatrix() * (c * Vec3d{0.0, 1.0, 0.0});
    };
    double worstTiltDeg = 0.0;
    double levelTravelDeg = 0.0;
    double horizonTravelDeg = 0.0;
    Vec3d prevLevel;
    Vec3d prevHorizon;
    for (std::size_t k = 0; k < bodies.size(); ++k) {
        const Mat3d c = stabilizationBodyFromWorld(bodies[k], level, reference, up, smoothed[k]);
        const Mat3d hz = stabilizationBodyFromWorld(bodies[k], horizon, reference, up);
        worstTiltDeg = std::max(worstTiltDeg, viewTiltDeg(bodies[k], c, up));
        // Frame-to-frame heading change: how much the view swings.
        const Vec3d fl = forward(bodies[k], c);
        const Vec3d fh = forward(bodies[k], hz);
        if (k > 0) {
            levelTravelDeg += rad2deg(fl.angleTo(prevLevel));
            horizonTravelDeg += rad2deg(fh.angleTo(prevHorizon));
        }
        prevLevel = fl;
        prevHorizon = fh;
    }
    INFO("heading travel: smooth + horizon lock " << levelTravelDeg << " deg, horizon lock " << horizonTravelDeg
                                                  << " deg");
    // Level on every sample, like HorizonLock ...
    REQUIRE(worstTiltDeg < 1e-6);
    // ... and the view swings no more than HorizonLock's, which carries the
    // body's heading shake.
    REQUIRE(levelTravelDeg <= horizonTravelDeg + 1e-9);
}
