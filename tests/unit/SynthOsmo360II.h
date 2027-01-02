// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// SynthOsmo360II.h: an Osmo 360 II clip's metadata, built in memory.
//
// The lens records, the clip's sizes and the first frame's attitude are the
// numbers a recorded 6K clip of that camera holds (issue #17's probe report);
// everything else is the least a clip needs to open.  The same bytes can be
// written under any schema name, which is how the tests compare today's
// reading with the one such a clip got before the camera was known: under a
// name nobody knows, the layout alone makes it an Avata 360.
#pragma once

#include "PbWriter.h"

#include "osv/core/Math.h"
#include "osv/meta/Types.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

namespace osvtest::osmo360ii {

/// One lens record as the camera writes it.
struct LensRecord {
    float fx, fy, cx, cy;
    float k[5];
    float qw, qx, qy, qz;      ///< cam_extri_q (28): master lens -> this lens.
    float yaw, pitch, roll;    ///< 12 / 13 / 14, degrees: body -> this lens.
};

/// native_refine (slots 1 / 2), what the clip stitches with.
inline constexpr LensRecord kSlave{1046.4489f, 1046.3051f, 1927.0834f, 1917.8043f,
                                   {0.0605115f, -0.0054815f, 0.0088339f, -0.0071233f, 0.0010989f},
                                   -0.0003088f, 0.0038693f, -0.9999924f, -0.0002420f,
                                   -179.749f, 90.168f, 0.629f};
inline constexpr LensRecord kMaster{1045.8528f, 1045.5737f, 1922.3263f, 1916.8185f,
                                    {0.0638524f, -0.0087718f, 0.0080542f, -0.0061054f, 0.0009123f},
                                    1.0f, 0.0f, 0.0f, 0.0f,
                                    0.286f, 90.193f, 1.073f};

/// camera_attitude of the clip's first frame, the four floats in file order.
inline constexpr osv::meta::Quaternion kFirstAttitude{0.914708f, -0.043152f, -0.325054f, 0.236194f, true};

/// Microseconds between the clip's frames (25 fps) and the first timestamp.
inline constexpr std::uint64_t kFramePeriodUs = 40000;
inline constexpr std::uint64_t kFirstTimestampUs = 2001378400ull;

/// The record as a DewarpParams message.  `withAngles` false leaves the Euler
/// fields out; `imuQ` (w, x, y, z) is cam_imu_extri_q, whose value on a real
/// clip nobody has reported yet, so the tests pick their own.
inline Pb dewarp(const LensRecord& r, bool withAngles = true, const osv::Quatd& imuQ = osv::Quatd::identity()) {
    Pb d;
    d.f32(1, r.fx).f32(2, r.fy).f32(3, r.cx).f32(4, r.cy);
    d.f32(5, r.k[0]).f32(6, r.k[1]).f32(7, r.k[2]).f32(8, r.k[3]);
    d.f32(10, 3840.0f).f32(11, 3840.0f);
    if (withAngles) {
        d.f32(12, r.yaw).f32(13, r.pitch).f32(14, r.roll);
    }
    d.f32(15, r.k[4]);
    d.packedFloats(21, {r.qw, r.qx, r.qy, r.qz});
    d.f32(24, 8.0f).f32(25, 32.5f);
    d.msg(26, Pb().f32(1, static_cast<float>(imuQ.w)).f32(2, static_cast<float>(imuQ.x))
                  .f32(3, static_cast<float>(imuQ.y)).f32(4, static_cast<float>(imuQ.z)));
    d.msg(28, Pb().f32(1, r.qw).f32(2, r.qx).f32(3, r.qy).f32(4, r.qz));
    return d;
}

/// A slot the camera had no calibration for: zeros, and no angles at all.
inline Pb emptyDewarp() {
    Pb d;
    d.packedFloats(21, {0.0f, 0.0f, 0.0f, 0.0f});
    d.msg(28, Pb().f32(1, 0.0f).f32(2, 0.0f).f32(3, 0.0f).f32(4, 0.0f));
    return d;
}

/// The FrameMeta of frame `index`, its attitude in camera_attitude.
inline Pb frameMeta(std::size_t index, const osv::meta::Quaternion& attitude) {
    Pb camera;
    camera.msg(3, Pb().f32(1, 1600.0f));  // iso
    camera.msg(22, Pb().f32(1, attitude.w).f32(2, attitude.x).f32(3, attitude.y).f32(4, attitude.z));
    Pb frame;
    frame.msg(1, Pb().vint(1, index).vint(2, kFirstTimestampUs + index * kFramePeriodUs).vint(3, 0));
    frame.msg(2, camera);
    return frame;
}

/// The StreamMeta: numbered as this camera (and the Avata 360) numbers it.
inline Pb streamMeta(bool withAngles = true) {
    Pb pano;
    const osv::Quatd imuQ{0.5, 0.5, -0.5, 0.5};
    pano.msg(1, dewarp(kSlave, withAngles, imuQ)).msg(2, dewarp(kMaster, withAngles, imuQ));
    pano.msg(5, emptyDewarp()).msg(6, emptyDewarp());
    Pb stream;
    stream.msg(1, Pb().str(3, "video"));
    stream.msg(2, Pb().msg(4, Pb()));  // colour mode Normal: proto3 writes no 0
    stream.msg(3, Pb().vint(1, 3000).vint(2, 3000).f32(3, 25.0f).vint(4, 1).vint(5, 10));
    stream.msg(4, Pb().vint(1, 3));    // fov_type
    stream.msg(5, pano);               // pano_dewarp_params
    stream.msg(6, Pb());               // extri_lens_mode Native
    return stream;
}

/// Sample 0 of the clip under the schema name `proto`: ClipMeta, StreamMeta
/// and the first frame.  It records no digital_focal_length, as the camera
/// does not.
inline Pb firstSample(const std::string& proto, const osv::meta::Quaternion& attitude = kFirstAttitude,
                      bool withAngles = true) {
    Pb clip;
    clip.msg(1, Pb().str(1, proto).str(2, "02.01.30").str(3, "2.1.6").str(6, "01.02.10.30").str(10, "Osmo 360 II"));
    clip.msg(2, Pb().vint(1, 2).vint(2, 1));
    clip.msg(7, Pb().vint(1, 1));                    // eis_status RockSteady
    clip.msg(8, Pb().vint(1, 1000));                 // imu_sampling_rate
    clip.msg(9, Pb().f32(1, 25.0f));                 // sensor_fps
    clip.msg(12, Pb().vint(1, 3840).vint(2, 3840));  // sensor_res
    return Pb().msg(1, clip).msg(2, streamMeta(withAngles)).msg(3, frameMeta(0, attitude));
}

// -----------------------------------------------------------------------------
//  The container around it: one djmd track, one chunk
// -----------------------------------------------------------------------------

/// Big-endian integers of `bytes` bytes each, back to back.
inline std::vector<std::uint8_t> be(std::initializer_list<std::uint64_t> values, int bytes = 4) {
    std::vector<std::uint8_t> out;
    for (const std::uint64_t v : values) {
        for (int i = bytes - 1; i >= 0; --i) {
            out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    }
    return out;
}

/// An MP4 box: size, four-character type, the payload parts in order.
inline std::vector<std::uint8_t> box(const char* type, std::initializer_list<std::vector<std::uint8_t>> parts) {
    std::vector<std::uint8_t> payload;
    for (const std::vector<std::uint8_t>& p : parts) {
        payload.insert(payload.end(), p.begin(), p.end());
    }
    std::vector<std::uint8_t> out = be({payload.size() + 8});
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

/// A whole clip: the schema name and one camera_attitude per frame.  It holds
/// the metadata track alone; there is no video in it.
inline std::vector<std::uint8_t> clip(const std::string& proto, const std::vector<osv::meta::Quaternion>& attitudes) {
    // ---- the samples, one after the other ------------------------------------------
    std::vector<std::uint8_t> media;
    std::vector<std::uint8_t> sizes;
    for (std::size_t i = 0; i < attitudes.size(); ++i) {
        const Pb sample = i == 0 ? firstSample(proto, attitudes[i]) : Pb().msg(3, frameMeta(i, attitudes[i]));
        media.insert(media.end(), sample.b.begin(), sample.b.end());
        const std::vector<std::uint8_t> size = be({sample.b.size()});
        sizes.insert(sizes.end(), size.begin(), size.end());
    }
    // ---- ftyp, mdat, moov ------------------------------------------------------------
    const std::uint64_t count = attitudes.size();
    constexpr std::uint64_t kTimescale = 25;
    const std::vector<std::uint8_t> matrix =
        be({0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000});
    const std::vector<std::uint8_t> zeros8(8, 0);
    const std::vector<std::uint8_t> ftyp = box("ftyp", {{'i', 's', 'o', 'm'}, be({0x200}), {'i', 's', 'o', 'm'}});
    const std::vector<std::uint8_t> mdat = box("mdat", {media});
    const std::uint64_t firstByte = ftyp.size() + 8;
    const auto stbl = box(
        "stbl", {box("stsd", {be({0, 1}), box("djmd", {std::vector<std::uint8_t>(6, 0), be({1}, 2)})}),
                 box("stts", {be({0, 1, count, 1})}), box("stsc", {be({0, 1, 1, count, 1})}),
                 box("stsz", {be({0, 0, count}), sizes}), box("stco", {be({0, 1, firstByte})})});
    const auto mdia = box("mdia", {box("mdhd", {be({0, 0, 0, kTimescale, count}), be({0x55C4, 0}, 2)}),
                                   box("hdlr", {be({0, 0}), {'m', 'e', 't', 'a'}, be({0, 0, 0}), {0}}),
                                   box("minf", {stbl})});
    const auto tkhd = box("tkhd", {be({2, 0, 0, 1, 0, count}), zeros8, zeros8, matrix, be({0, 0})});
    const auto mvhd = box("mvhd", {be({0, 0, 0, kTimescale, count, 0x10000}), be({0x0100}, 2),
                                   std::vector<std::uint8_t>(10, 0), matrix, std::vector<std::uint8_t>(24, 0),
                                   be({2})});
    const auto moov = box("moov", {mvhd, box("trak", {tkhd, mdia})});

    std::vector<std::uint8_t> file = ftyp;
    file.insert(file.end(), mdat.begin(), mdat.end());
    file.insert(file.end(), moov.begin(), moov.end());
    return file;
}

}  // namespace osvtest::osmo360ii
