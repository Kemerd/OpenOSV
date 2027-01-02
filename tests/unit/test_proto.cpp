// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Tests for the hand-rolled protobuf layer of osv_meta: ProtoScanner wire
// decoding, the packed/unpacked repeated helpers, the schema-less tree and
// the typed DjmdDecoder on synthetic messages.  None of these need the sample
// clip; every message is built here with a tiny encoder.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "PbWriter.h"
#include "SynthOsmo360II.h"
#include "TestSample.h"

#include "osv/core/ByteSpan.h"
#include "osv/meta/CalibrationSelector.h"
#include "osv/meta/DjmdDecoder.h"
#include "osv/meta/MetaJson.h"
#include "osv/meta/ProtoTree.h"
#include "osv/meta/ProtoWire.h"
#include "osv/meta/Types.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace osv;
using namespace osv::meta;
using Catch::Matchers::WithinRel;
using osvtest::Pb;

namespace {

/// Scan every field of `span` into a vector (helper for the tests).
std::vector<ProtoField> scanAll(ByteSpan span, bool* failed = nullptr) {
    ProtoScanner scanner(span);
    std::vector<ProtoField> out;
    ProtoField f;
    while (scanner.next(f)) {
        out.push_back(f);
    }
    if (failed) {
        *failed = scanner.failed();
    }
    return out;
}

/// int64 -> the 64-bit two's complement varint value protobuf uses.
std::uint64_t asVarint(std::int64_t v) { return static_cast<std::uint64_t>(v); }

}  // namespace

// -----------------------------------------------------------------------------
//  ProtoScanner
// -----------------------------------------------------------------------------

TEST_CASE("ProtoScanner decodes every wire type in order", "[meta][proto]") {
    Pb m;
    m.vint(1, 300);
    m.f64(2, 2.5);
    m.str(3, "abc");
    m.group(4, Pb().vint(1, 99).str(2, "in group"));
    m.f32(5, 1.5f);
    m.vint(6, 7);

    bool failed = true;
    const std::vector<ProtoField> fields = scanAll(m.span(), &failed);
    REQUIRE_FALSE(failed);
    // The group (field 4) is consumed transparently and never returned.
    REQUIRE(fields.size() == 5);

    REQUIRE(fields[0].number == 1);
    REQUIRE(fields[0].wire == WireType::Varint);
    REQUIRE(fields[0].varint == 300);
    REQUIRE(fields[0].asU32() == 300u);

    REQUIRE(fields[1].number == 2);
    REQUIRE(fields[1].wire == WireType::Fixed64);
    REQUIRE(fields[1].asDouble() == 2.5);

    REQUIRE(fields[2].number == 3);
    REQUIRE(fields[2].wire == WireType::LengthDelimited);
    REQUIRE(fields[2].asString() == "abc");
    REQUIRE(fields[2].bytes.size() == 3);

    REQUIRE(fields[3].number == 5);
    REQUIRE(fields[3].wire == WireType::Fixed32);
    REQUIRE(fields[3].asFloat() == 1.5f);

    REQUIRE(fields[4].number == 6);
    REQUIRE(fields[4].varint == 7);

    // A second scanner over the same bytes reports atEnd() once drained.
    ProtoScanner scanner(m.span());
    ProtoField f;
    while (scanner.next(f)) {
    }
    REQUIRE(scanner.atEnd());
    REQUIRE(scanner.pos() == scanner.size());
}

TEST_CASE("ProtoField typed accessors follow protobuf conventions", "[meta][proto]") {
    // int32 -1 is transmitted as the 64-bit two's complement varint.
    Pb m;
    m.vint(1, asVarint(-1));
    m.vint(2, 1);  // zigzag 1 == -1
    m.vint(3, 0);
    m.fixed32(4, 0xFFFFFFFFu);
    m.f32(5, -3.25f);
    const std::vector<ProtoField> fields = scanAll(m.span());
    REQUIRE(fields.size() == 5);
    REQUIRE(fields[0].asI32() == -1);
    REQUIRE(fields[0].asI64() == -1);
    REQUIRE(fields[0].asU32() == 0xFFFFFFFFu);
    REQUIRE(fields[0].asBool());
    REQUIRE(fields[1].asZigzag() == -1);
    REQUIRE_FALSE(fields[2].asBool());
    // sfixed32 reading of all-ones is -1; unsigned reading is the raw bits.
    REQUIRE(fields[3].asI32() == -1);
    REQUIRE(fields[3].asU32() == 0xFFFFFFFFu);
    REQUIRE(fields[3].asI64() == -1);
    REQUIRE(fields[4].asFloat() == -3.25f);
    REQUIRE(fields[4].asDouble() == -3.25);
    // asString on a non length-delimited field is empty, never garbage.
    REQUIRE(fields[4].asString().empty());
    REQUIRE(wireTypeName(WireType::Fixed32) == std::string("fixed32"));
}

TEST_CASE("ProtoScanner rejects a field number of zero", "[meta][proto]") {
    // Tag byte 0x00 -> number 0, wire 0.
    Pb m;
    m.raw({0x00, 0x01});
    bool failed = false;
    const std::vector<ProtoField> fields = scanAll(m.span(), &failed);
    REQUIRE(fields.empty());
    REQUIRE(failed);

    // The largest legal number is accepted, one more is rejected.
    Pb ok;
    ok.vint(kMaxProtoFieldNumber, 1);
    REQUIRE(scanAll(ok.span(), &failed).size() == 1);
    REQUIRE_FALSE(failed);

    Pb tooBig;
    tooBig.varint((static_cast<std::uint64_t>(kMaxProtoFieldNumber) + 1) << 3).varint(1);
    REQUIRE(scanAll(tooBig.span(), &failed).empty());
    REQUIRE(failed);
}

TEST_CASE("ProtoScanner rejects reserved wire types 6 and 7", "[meta][proto]") {
    for (const std::uint8_t wire : {std::uint8_t{6}, std::uint8_t{7}}) {
        Pb m;
        m.raw({static_cast<std::uint8_t>((1u << 3) | wire), 0x00, 0x00});
        bool failed = false;
        REQUIRE(scanAll(m.span(), &failed).empty());
        REQUIRE(failed);
    }
}

TEST_CASE("ProtoScanner rejects varints longer than ten bytes", "[meta][proto]") {
    // Eleven continuation bytes as a tag.
    Pb tag;
    for (int i = 0; i < 11; ++i) {
        tag.raw({0x80});
    }
    tag.raw({0x01});
    bool failed = false;
    REQUIRE(scanAll(tag.span(), &failed).empty());
    REQUIRE(failed);

    // Same as a varint payload after a valid tag.
    Pb payload;
    payload.tag(1, 0);
    for (int i = 0; i < 11; ++i) {
        payload.raw({0x80});
    }
    payload.raw({0x01});
    REQUIRE(scanAll(payload.span(), &failed).empty());
    REQUIRE(failed);

    // A ten byte varint is the legal maximum and decodes.
    Pb legal;
    legal.vint(1, UINT64_MAX);
    const std::vector<ProtoField> fields = scanAll(legal.span(), &failed);
    REQUIRE_FALSE(failed);
    REQUIRE(fields.size() == 1);
    REQUIRE(fields[0].varint == UINT64_MAX);
}

TEST_CASE("ProtoScanner stops on a truncated length-delimited field but keeps earlier fields", "[meta][proto]") {
    Pb m;
    m.vint(1, 1);
    m.tag(2, 2).varint(10).raw({0xAA, 0xBB, 0xCC});  // claims 10 bytes, has 3
    ProtoScanner scanner(m.span());
    ProtoField f;
    REQUIRE(scanner.next(f));
    REQUIRE(f.number == 1);
    REQUIRE_FALSE(scanner.next(f));
    REQUIRE(scanner.failed());
    REQUIRE_FALSE(scanner.failure().empty());
    REQUIRE_FALSE(scanner.atEnd());
    // Once failed the scanner stays failed.
    REQUIRE_FALSE(scanner.next(f));

    // Truncated fixed payloads fail the same way.
    Pb fx;
    fx.vint(1, 5).tag(2, 5).raw({0x01, 0x02});
    bool failed = false;
    REQUIRE(scanAll(fx.span(), &failed).size() == 1);
    REQUIRE(failed);
    Pb fx64;
    fx64.tag(2, 1).raw({0x01, 0x02, 0x03});
    REQUIRE(scanAll(fx64.span(), &failed).empty());
    REQUIRE(failed);
}

TEST_CASE("ProtoScanner requires balanced groups", "[meta][proto]") {
    // End-group without a start.
    Pb end;
    end.tag(4, 4);
    bool failed = false;
    REQUIRE(scanAll(end.span(), &failed).empty());
    REQUIRE(failed);

    // Start-group never closed: the fields inside are consumed, then failure.
    Pb open;
    open.vint(1, 1).tag(4, 3).vint(2, 2);
    const std::vector<ProtoField> fields = scanAll(open.span(), &failed);
    REQUIRE(fields.size() == 1);
    REQUIRE(failed);

    // Nested groups are skipped as a unit.
    Pb nested;
    nested.group(4, Pb().vint(1, 1).group(5, Pb().vint(2, 2))).vint(9, 9);
    const std::vector<ProtoField> after = scanAll(nested.span(), &failed);
    REQUIRE_FALSE(failed);
    REQUIRE(after.size() == 1);
    REQUIRE(after[0].number == 9);
}

TEST_CASE("Empty and single-byte inputs are handled", "[meta][proto]") {
    bool failed = false;
    REQUIRE(scanAll(ByteSpan{}, &failed).empty());
    REQUIRE_FALSE(failed);
    ProtoScanner empty(ByteSpan{});
    REQUIRE(empty.atEnd());

    // A lone tag with no payload is truncated.
    Pb lone;
    lone.tag(1, 0);
    REQUIRE(scanAll(lone.span(), &failed).empty());
    REQUIRE(failed);
}

// -----------------------------------------------------------------------------
//  Repeated scalar helpers
// -----------------------------------------------------------------------------

TEST_CASE("Packed and unpacked repeated scalars decode identically", "[meta][proto]") {
    const std::vector<float> floats = {1.5f, -2.25f, 3.0f, 1e-7f};
    const std::vector<std::int32_t> i32s = {-1, 2, 2147483647, -2147483647 - 1};
    const std::vector<std::uint32_t> u32s = {0u, 1u, 4294967295u};
    const std::vector<std::int64_t> i64s = {-5, 0, 1LL << 40, -(1LL << 40)};
    const std::vector<std::uint64_t> u64s = {1ull << 40, UINT64_MAX, 7ull};

    // ---- packed: one element per field ----
    Pb packed;
    packed.packedFloats(1, floats);
    {
        std::vector<std::uint64_t> raw;
        for (const std::int32_t v : i32s) {
            raw.push_back(asVarint(v));
        }
        packed.packedVarints(2, raw);
    }
    packed.packedVarints(3, {0u, 1u, 4294967295u});
    {
        std::vector<std::uint64_t> raw;
        for (const std::int64_t v : i64s) {
            raw.push_back(asVarint(v));
        }
        packed.packedVarints(4, raw);
    }
    packed.packedVarints(5, u64s);

    // ---- unpacked: one element per value, interleaved with other fields ----
    Pb unpacked;
    for (std::size_t i = 0; i < floats.size(); ++i) {
        unpacked.f32(1, floats[i]);
        unpacked.vint(9, i);  // an unrelated field between the values
    }
    for (const std::int32_t v : i32s) {
        unpacked.vint(2, asVarint(v));
    }
    for (const std::uint32_t v : u32s) {
        unpacked.vint(3, v);
    }
    for (const std::int64_t v : i64s) {
        unpacked.vint(4, asVarint(v));
    }
    for (const std::uint64_t v : u64s) {
        unpacked.vint(5, v);
    }

    for (const Pb* m : {&packed, &unpacked}) {
        std::vector<float> outF;
        std::vector<std::int32_t> outI32;
        std::vector<std::uint32_t> outU32;
        std::vector<std::int64_t> outI64;
        std::vector<std::uint64_t> outU64;
        bool failed = false;
        for (const ProtoField& f : scanAll(m->span(), &failed)) {
            switch (f.number) {
            case 1: REQUIRE(appendRepeatedFloat(f, outF)); break;
            case 2: REQUIRE(appendRepeatedI32(f, outI32)); break;
            case 3: REQUIRE(appendRepeatedU32(f, outU32)); break;
            case 4: REQUIRE(appendRepeatedI64(f, outI64)); break;
            case 5: REQUIRE(appendRepeatedU64(f, outU64)); break;
            default: break;
            }
        }
        REQUIRE_FALSE(failed);
        REQUIRE(outF == floats);
        REQUIRE(outI32 == i32s);
        REQUIRE(outU32 == u32s);
        REQUIRE(outI64 == i64s);
        REQUIRE(outU64 == u64s);
    }
}

TEST_CASE("Repeated helpers reject payloads of the wrong shape", "[meta][proto]") {
    // A packed float run must be a whole number of 4-byte values.
    Pb bad;
    bad.bytes(1, {0x00, 0x00, 0x00, 0x00, 0x00});
    bad.f64(2, 1.0);
    bad.tag(3, 2).varint(2).raw({0x80, 0x80});  // packed varints, last one truncated
    const std::vector<ProtoField> fields = scanAll(bad.span());
    REQUIRE(fields.size() == 3);
    std::vector<float> floats;
    REQUIRE_FALSE(appendRepeatedFloat(fields[0], floats));
    REQUIRE(floats.empty());
    REQUIRE_FALSE(appendRepeatedFloat(fields[1], floats));  // fixed64 is not a float
    std::vector<double> doubles;
    REQUIRE(appendRepeatedDouble(fields[1], doubles));
    REQUIRE(doubles.size() == 1);
    std::vector<std::uint32_t> u32s;
    REQUIRE_FALSE(appendRepeatedU32(fields[2], u32s));
}

// -----------------------------------------------------------------------------
//  ProtoTree
// -----------------------------------------------------------------------------

TEST_CASE("decodeTree retains unknown fields and nests messages", "[meta][proto]") {
    Pb m;
    m.vint(1, 42);
    m.str(99, "hello");
    m.msg(7, Pb().vint(1, 5).f32(2, 0.5f));
    m.bytes(8, {0x01, 0x02, 0xFF});  // not a message: tag 0x01 has number 0

    const ProtoTree tree = decodeTree(m.span());
    REQUIRE_FALSE(tree.failed);
    REQUIRE(tree.fields.size() == 4);
    REQUIRE(tree.nodeCount == 6);

    REQUIRE(tree.fields[0].number == 1);
    REQUIRE(tree.fields[0].varint == 42);

    // Unknown field 99 is kept verbatim and recognised as a string.
    const ProtoNode* unknown = findChild(tree.fields, 99);
    REQUIRE(unknown != nullptr);
    REQUIRE_FALSE(unknown->isMessage);
    REQUIRE(unknown->isPrintableAscii());
    REQUIRE(std::string(unknown->bytes.begin(), unknown->bytes.end()) == "hello");

    const ProtoNode* nested = findChild(tree.fields, 7);
    REQUIRE(nested != nullptr);
    REQUIRE(nested->isMessage);
    REQUIRE(nested->children.size() == 2);
    REQUIRE(nested->children[0].varint == 5);
    REQUIRE(nested->children[1].wire == WireType::Fixed32);
    // The raw bytes stay available even for nested nodes.
    REQUIRE_FALSE(nested->bytes.empty());

    const ProtoNode* blob = findChild(tree.fields, 8);
    REQUIRE(blob != nullptr);
    REQUIRE_FALSE(blob->isMessage);
    REQUIRE(blob->bytes.size() == 3);
    REQUIRE(findChild(tree.fields, 1234) == nullptr);
}

TEST_CASE("looksLikeMessage heuristic", "[meta][proto]") {
    REQUIRE_FALSE(looksLikeMessage(ByteSpan{}));
    const std::string video = "video";
    REQUIRE_FALSE(looksLikeMessage(ByteSpan(reinterpret_cast<const std::uint8_t*>(video.data()), video.size())));
    Pb ok;
    ok.vint(1, 1);
    REQUIRE(looksLikeMessage(ok.span()));
    Pb truncated;
    truncated.tag(1, 0);
    REQUIRE_FALSE(looksLikeMessage(truncated.span()));
    // A group makes the heuristic say no even though the scanner accepts it.
    Pb grouped;
    grouped.group(1, Pb().vint(1, 1));
    REQUIRE_FALSE(looksLikeMessage(grouped.span()));
}

TEST_CASE("decodeTree honours the nesting limit", "[meta][proto]") {
    // 20 wrapper messages around {1: 1}.
    Pb inner;
    inner.vint(1, 1);
    Pb current = inner;
    for (int i = 0; i < 20; ++i) {
        Pb wrapper;
        wrapper.msg(2, current);
        current = wrapper;
    }
    auto chainLength = [](const ProtoTree& tree) {
        REQUIRE(tree.fields.size() == 1);
        const ProtoNode* node = &tree.fields.front();
        int levels = 0;
        while (node->isMessage) {
            REQUIRE(node->children.size() == 1);
            ++levels;
            node = &node->children.front();
        }
        return levels;
    };
    // Default limit (12): nodes at depth 12 stay opaque bytes.
    REQUIRE(chainLength(decodeTree(current.span())) == 12);
    // A generous limit expands all 20 wrappers; the innermost field is a varint.
    REQUIRE(chainLength(decodeTree(current.span(), 0, 64)) == 20);
    // A zero limit expands nothing.
    REQUIRE(chainLength(decodeTree(current.span(), 0, 0)) == 0);
    // Starting at depth 11 leaves one level.
    REQUIRE(chainLength(decodeTree(current.span(), 11, 12)) == 1);

    // The node budget caps the total.
    const ProtoTree capped = decodeTree(current.span(), 0, 64, 5);
    REQUIRE(capped.nodeCount == 5);
}

TEST_CASE("decodeTree reports a malformed nested payload as truncated", "[meta][proto]") {
    // Field 3 holds bytes that begin like a message but end in a truncated
    // varint; the heuristic keeps it opaque and the top level stays clean.
    Pb m;
    m.vint(1, 1).bytes(3, {0x08, 0x80});
    ProtoTree tree = decodeTree(m.span());
    REQUIRE_FALSE(tree.failed);
    REQUIRE(tree.fields.size() == 2);
    REQUIRE_FALSE(tree.fields[1].isMessage);

    // A top-level truncation is reported with a reason.
    Pb bad;
    bad.vint(1, 1).tag(2, 2).varint(50);
    tree = decodeTree(bad.span());
    REQUIRE(tree.failed);
    REQUIRE_FALSE(tree.failure.empty());
    REQUIRE(tree.fields.size() == 1);
}

// -----------------------------------------------------------------------------
//  DjmdDecoder on synthetic ProductMeta messages
// -----------------------------------------------------------------------------

namespace {

/// A DewarpParams record with the core fields; `widthAsFloat` picks the
/// encoding of fields 10/11 (the camera writes fixed32 floats).
Pb makeDewarp(float fx, float fy, float cx, float cy, bool widthAsFloat, const Quaternion& q) {
    Pb d;
    d.f32(1, fx).f32(2, fy).f32(3, cx).f32(4, cy);
    d.f32(5, 0.0667397f).f32(6, -0.0128859f).f32(7, 0.0103815f).f32(8, -0.00677581f);
    d.f32(9, 0.0f);
    if (widthAsFloat) {
        d.f32(10, 3840.0f).f32(11, 3840.0f);
    } else {
        d.vint(10, 3840).vint(11, 3840);
    }
    d.f32(12, -179.6f).f32(13, 90.2f).f32(14, 0.06f);
    d.f32(15, 0.00098791f);
    d.packedFloats(20, {-2.25e-4f, -1.34e-4f});
    d.packedFloats(21, {q.w, q.x, q.y, q.z});
    d.packedFloats(22, {1920.0f, 317.85f, 518.14f});
    d.packedFloats(23, {3735.0f, 2845.0f, 3096.3f});
    d.f32(24, 8.0f).f32(25, -1000.0f);
    d.packedFloats(27, {-2.25e-4f, -1.34e-4f});
    d.msg(28, Pb().f32(1, q.w).f32(2, q.x).f32(3, q.y).f32(4, q.z));
    return d;
}

/// A lens record the way the Avata 360 writes one: intrinsics, size and the
/// extrinsic as the Euler angles (12 / 13 / 14) alone - no cam_extri_q (28),
/// four zeros in q (21).
Pb makeEulerDewarp(float fx, float cx, float cy, float k1, float yaw, float pitch, float roll) {
    Pb d;
    d.f32(1, fx).f32(2, fx).f32(3, cx).f32(4, cy);
    d.f32(5, k1).f32(6, -0.0128859f).f32(7, 0.0103815f).f32(8, -0.00677581f);
    d.f32(10, 3840.0f).f32(11, 3840.0f);
    d.f32(12, yaw).f32(13, pitch).f32(14, roll);
    d.packedFloats(21, {0.0f, 0.0f, 0.0f, 0.0f});
    d.f32(24, 8.0f).f32(25, 32.5f);
    return d;
}

/// What the Avata 360 leaves in native_refine (1/2): a temperature and the
/// angles, no intrinsics.
Pb makeSparseDewarp(float yaw, float pitch, float roll) {
    Pb d;
    d.f32(12, yaw).f32(13, pitch).f32(14, roll);
    d.packedFloats(21, {0.0f, 0.0f, 0.0f, 0.0f});
    d.f32(25, 32.5f);
    return d;
}

/// An all-zero 159-byte style empty slot (zeros in the repeated fields only).
Pb makeEmptyDewarp() {
    Pb d;
    d.packedFloats(20, {0.0f, 0.0f});
    d.packedFloats(21, {0.0f, 0.0f, 0.0f, 0.0f});
    d.packedFloats(22, std::vector<float>(14, 0.0f));
    d.packedFloats(23, std::vector<float>(14, 0.0f));
    d.packedFloats(27, {0.0f, 0.0f});
    d.msg(28, Pb().f32(1, 0.0f).f32(2, 0.0f).f32(3, 0.0f).f32(4, 0.0f));
    return d;
}

/// A complete synthetic sample 0: ClipMeta + StreamMeta + FrameMeta.
/// `extraStream`, when given, is written as a second StreamMeta after the
/// first (a clip that describes more than one stream).
Pb makeProductMeta(const Pb* extraStream = nullptr) {
    const Quaternion qs{0.0026615f, 0.0019091f, -0.7056412f, 0.7085618f, true};
    const Quaternion qm{0.7036960f, 0.7103991f, -0.0046943f, -0.0110939f, true};

    Pb header;
    header.str(1, "dvtm_test.proto").str(2, "02.01.15").str(3, "2.0.8").str(5, "SN123").str(6, "10.00.25.29");
    header.vint(7, 1).vint(8, 2).vint(9, 30669420766ull).str(10, "Osmo 360");

    Pb clip;
    clip.msg(1, header);
    clip.msg(2, Pb().vint(1, 1).vint(2, 1));
    clip.msg(3, Pb().packedFloats(1, {0.1551311f, 0.1371409f, -0.0938614f, 0.0041704f}));
    clip.msg(4, Pb().vint(1, 17282160));
    clip.msg(5, Pb().vint(1, 4));
    clip.msg(8, Pb().f32(1, 829.3612f));
    clip.msg(9, Pb().vint(1, 0));
    clip.msg(10, Pb().vint(1, 1000));
    clip.msg(11, Pb().f32(1, 59.939388f));
    clip.msg(12, Pb().vint(1, asVarint(-136)));
    clip.msg(13, Pb().vint(1, 3429));
    clip.msg(14, Pb().vint(1, 3840).vint(2, 3840));
    clip.msg(15, Pb().packedVarints(1, {19, 10}));
    clip.msg(16, Pb());
    clip.msg(17, Pb());
    clip.vint(99, 5);  // unknown field: dropped without complaint

    Pb pano;
    pano.msg(1, makeDewarp(1043.8802f, 1043.6731f, 1917.0421f, 1919.1294f, true, qs));
    pano.msg(2, makeDewarp(1043.0103f, 1042.9268f, 1908.8036f, 1918.7257f, false, qm));
    pano.msg(3, makeEmptyDewarp());
    pano.msg(4, makeEmptyDewarp());
    pano.msg(15, makeDewarp(1041.78f, 1041.78f, 1917.0f, 1919.0f, true, qs));
    pano.msg(16, makeDewarp(1040.97f, 1040.97f, 1908.0f, 1918.0f, true, qm));

    Pb stream;
    stream.msg(1, Pb().vint(1, 0).vint(2, 0).str(3, "video"));
    stream.msg(3, Pb().vint(1, 3000).vint(2, 3000).f32(3, 59.94f).vint(4, 1).vint(5, 10).vint(6, 4).vint(7, 0).vint(8, 1));
    stream.msg(4, Pb().vint(1, 19));
    stream.msg(5, Pb().vint(1, 3));
    stream.msg(6, pano);
    stream.msg(7, Pb().vint(1, 0));
    stream.msg(8, Pb().vint(1, 7));

    const Quaternion att{0.46131432f, 0.54081959f, 0.54205739f, 0.44819313f, true};
    Pb batch;
    batch.vint(1, 604649192).vint(2, 238617);
    for (int i = 0; i < 17; ++i) {
        const float w = att.w + 0.001f * static_cast<float>(i - 4);
        batch.msg(3, Pb().f32(1, w).f32(2, att.x).f32(3, att.y).f32(4, att.z));
    }
    batch.f32(4, -0.9025f);

    Pb camera;
    camera.msg(1, Pb().vint(1, 1).str(4, "camera"));
    camera.msg(2, Pb().f32(1, 0.0f));
    camera.msg(3, Pb().f32(1, 142.0f));
    camera.msg(4, Pb().packedVarints(1, {1, 208}));
    camera.msg(5, Pb().f32(1, 1.0f));
    camera.msg(6, Pb().vint(1, 6545));
    camera.msg(7, Pb().vint(1, 0));
    camera.msg(8, Pb().vint(1, 0));
    camera.msg(9, Pb().f32(1, att.w).f32(2, att.x).f32(3, att.y).f32(4, att.z));
    camera.msg(10, Pb().f32(2, 0.3f).f32(3, -1.5f).f32(4, 0.25f));
    camera.msg(15, Pb().f32(1, 9.88f).f32(2, 201.98f).f32(6, 1.49f));
    camera.msg(16, Pb().f32(1, 22.0f));
    camera.msg(17, Pb().vint(1, 100).vint(1, 1000));  // unpacked repeated int32

    Pb imu;
    imu.msg(1, Pb().vint(1, 2));
    imu.msg(2, Pb().msg(1, batch));
    imu.msg(3, Pb().vint(1, 5));

    Pb frame;
    frame.msg(1, Pb().vint(1, 0).vint(2, 30669420766ull).vint(3, 0));
    frame.msg(2, camera);
    frame.msg(3, imu);
    frame.msg(4, Pb().msg(1, Pb().vint(1, 3).str(4, "Osmo OQ001").f32(5, 59.94f)));

    Pb product;
    product.msg(1, clip).msg(2, stream);
    if (extraStream != nullptr) {
        product.msg(2, *extraStream);
    }
    product.msg(3, frame);
    return product;
}

}  // namespace

TEST_CASE("A StreamMeta with calibration is not displaced by a later one without", "[meta][proto]") {
    // A second StreamMeta (an audio stream's, say) after the video's: proto3's
    // last-wins would hand the clip an uncalibrated StreamMeta and the whole
    // clip would open as "no lens calibration".
    const Pb audio = Pb().msg(1, Pb().vint(1, 1).vint(2, 1).str(3, "audio"));
    const Result<ProductMeta> decoded = DjmdDecoder::decode(makeProductMeta(&audio).span());
    REQUIRE(decoded.ok());
    const ProductMeta& p = decoded.value();
    REQUIRE(p.warnings.empty());
    REQUIRE(p.schema == DjmdSchema::Osmo360);
    REQUIRE(p.stream.has_value());
    REQUIRE(p.stream->name == "video");
    REQUIRE(p.stream->dewarp.get(PanoDewarpParams::NativeRefineSlave) != nullptr);
    REQUIRE(p.stream->dewarp.get(PanoDewarpParams::NativeRefineMaster) != nullptr);
}

TEST_CASE("DjmdDecoder decodes a synthetic ProductMeta", "[meta][proto]") {
    const Pb sample = makeProductMeta();
    const Result<ProductMeta> decoded = DjmdDecoder::decode(sample.span());
    REQUIRE(decoded.ok());
    const ProductMeta& p = decoded.value();
    REQUIRE(p.warnings.empty());

    // ---- ClipMeta ----
    REQUIRE(p.clip.has_value());
    const ClipMeta& c = *p.clip;
    REQUIRE(c.header.protoFileName == "dvtm_test.proto");
    REQUIRE(c.header.libVersion == "02.01.15");
    REQUIRE(c.header.serialNumber == "SN123");
    REQUIRE(c.header.firmware == "10.00.25.29");
    REQUIRE(c.header.clipTimestampUs == 30669420766ull);
    REQUIRE(c.header.productName == "Osmo 360");
    REQUIRE(c.videoStreamCount == 1);
    REQUIRE(c.audioStreamCount == 1);
    REQUIRE(c.distortionCoefficients.size() == 4);
    REQUIRE_THAT(c.distortionCoefficients[0], WithinRel(0.1551311f, 1e-6f));
    REQUIRE(c.sensorReadoutTime == 17282160);
    REQUIRE(c.sensorReadDirection == 4);
    REQUIRE_THAT(c.digitalFocalLength, WithinRel(829.3612f, 1e-6f));
    REQUIRE(c.eisStatus == EisStatus::Off);
    REQUIRE(c.imuSamplingRate == 1000);
    REQUIRE(c.itd == -136);
    REQUIRE(c.lro == 3429);
    REQUIRE(c.sensorW == 3840);
    REQUIRE(c.sensorH == 3840);
    REQUIRE(c.fNumber == std::vector<std::uint32_t>{19, 10});
    for (const std::size_t bit : {1, 2, 3, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}) {
        INFO("present bit " << bit);
        REQUIRE(c.present.test(bit));
    }
    REQUIRE_FALSE(c.present.test(6));
    REQUIRE_FALSE(c.present.test(7));

    // ---- StreamMeta ----
    REQUIRE(p.stream.has_value());
    const StreamMeta& s = *p.stream;
    REQUIRE(s.id == 0);
    REQUIRE(s.name == "video");
    REQUIRE(s.video.width == 3000);
    REQUIRE(s.video.height == 3000);
    REQUIRE(s.video.bitDepthValid);
    REQUIRE(s.video.bitDepth == 10);
    REQUIRE(s.video.bitFormat == 4);
    REQUIRE(s.video.codec == 1);
    REQUIRE(s.colorMode == ColorMode::DLogM);
    REQUIRE(s.fovType == 3);
    REQUIRE(s.extriLensMode == ExtriLensMode::Native);
    REQUIRE(s.shadingCalibModeNum == 7);
    REQUIRE(s.present.test(6));

    // Width/height decode to 3840 whether written as float or varint.
    const DewarpParams* slave = s.dewarp.get(PanoDewarpParams::NativeRefineSlave);
    const DewarpParams* master = s.dewarp.get(PanoDewarpParams::NativeRefineMaster);
    REQUIRE(slave != nullptr);
    REQUIRE(master != nullptr);
    REQUIRE(slave->width == 3840);
    REQUIRE(slave->height == 3840);
    REQUIRE(master->width == 3840);
    REQUIRE(master->height == 3840);
    REQUIRE_THAT(slave->fx, WithinRel(1043.8802f, 1e-6f));
    REQUIRE_THAT(slave->k[4], WithinRel(0.00098791f, 1e-6f));
    REQUIRE(slave->k[5] == 0.0f);
    REQUIRE(slave->p.size() == 2);
    REQUIRE(slave->q.size() == 4);
    REQUIRE(slave->occlusionPtX.size() == 3);
    REQUIRE(slave->camExtriQ.present);
    REQUIRE_THAT(slave->camExtriQ.y, WithinRel(-0.7056412f, 1e-6f));
    REQUIRE_FALSE(slave->camImuExtriQ.present);
    REQUIRE(slave->lensModel == 8.0f);
    REQUIRE(slave->temperature == -1000.0f);
    REQUIRE(slave->hasCore());
    REQUIRE_FALSE(slave->isEmpty());
    REQUIRE(slave->present.test(10));
    REQUIRE(slave->present.test(28));
    REQUIRE_FALSE(slave->present.test(26));

    // Empty slots are stored but hidden by get().
    REQUIRE(s.dewarp.byField[3].has_value());
    REQUIRE(s.dewarp.byField[3]->isEmpty());
    REQUIRE_FALSE(s.dewarp.byField[3]->hasCore());
    REQUIRE(s.dewarp.get(3) == nullptr);
    REQUIRE(s.dewarp.get(0) == nullptr);
    REQUIRE(s.dewarp.get(25) == nullptr);
    REQUIRE(s.dewarp.get(11) == nullptr);
    REQUIRE(std::string(PanoDewarpParams::fieldName(15)) == "far_09_slave");
    REQUIRE(std::string(PanoDewarpParams::fieldName(0)) == "unknown");
    REQUIRE(std::string(PanoDewarpParams::fieldName(99)) == "unknown");

    // ---- FrameMeta ----
    REQUIRE(p.frame.has_value());
    const FrameMeta& f = *p.frame;
    REQUIRE(f.seq == 0);
    REQUIRE(f.timestampUs == 30669420766ull);
    REQUIRE(f.streamId == 0);
    REQUIRE(f.camera.iso == 142.0f);
    REQUIRE(f.camera.exposureTime == std::vector<std::int32_t>{1, 208});
    REQUIRE(f.camera.wbCct == 6545);
    REQUIRE(f.camera.attitude.present);
    REQUIRE_THAT(f.camera.attitude.w, WithinRel(0.46131432f, 1e-6f));
    REQUIRE(f.camera.accPresent);
    REQUIRE(f.camera.acc.y == -1.5f);
    REQUIRE_THAT(f.camera.aecLuxIdx, WithinRel(201.98f, 1e-6f));
    REQUIRE(f.camera.sensorTemperature == 22.0f);
    REQUIRE(f.camera.eqFocal == std::vector<std::int32_t>{100, 1000});
    REQUIRE(f.imu.has_value());
    REQUIRE(f.imu->current.present);
    REQUIRE(f.imu->current.q.size() == 17);
    REQUIRE(f.imu->current.ts == 604649192);
    REQUIRE(f.imu->current.vsync == 238617);
    REQUIRE_THAT(f.imu->current.offset, WithinRel(-0.9025f, 1e-6f));
    REQUIRE_FALSE(f.imu->prev.present);
    REQUIRE_FALSE(f.imu->next.present);
    REQUIRE(f.imu->vsyncPos == 5);
    // The anchor sample equals the camera attitude by construction.
    REQUIRE(f.imu->current.q[4].w == f.camera.attitude.w);
    REQUIRE(f.gimbalDeviceName == "Osmo OQ001");
    REQUIRE_THAT(f.gimbalDeviceFrequency, WithinRel(59.94f, 1e-6f));

    // ---- CalibrationSelector on the synthetic stream ----
    std::vector<std::string> warnings;
    const Result<CalibrationSet> native = CalibrationSelector::select(s, {}, &warnings);
    REQUIRE(native.ok());
    REQUIRE(native.value().sourceSlave == "native_refine_slave");
    REQUIRE(native.value().sourceMaster == "native_refine_master");
    REQUIRE(native.value().slave.fx == slave->fx);
    REQUIRE(warnings.empty());

    // Only the 0.9 m preset exists: every distance maps to it with a note,
    // except an exact 0.9 which is silent.
    CalibrationSelector::Options far;
    far.stitchDistanceM = 1.6;
    const Result<CalibrationSet> preset = CalibrationSelector::select(s, far, &warnings);
    REQUIRE(preset.ok());
    REQUIRE(preset.value().sourceSlave == "far_09_slave");
    REQUIRE(warnings.size() == 1);
    warnings.clear();
    far.stitchDistanceM = 0.9;
    REQUIRE(CalibrationSelector::select(s, far, &warnings).ok());
    REQUIRE(warnings.empty());
    far.stitchDistanceM = -1.0;
    REQUIRE(CalibrationSelector::select(s, far, &warnings).code() == ErrorCode::InvalidArgument);

    // The refined pair is the only native pair: !preferRefined still lands on it.
    CalibrationSelector::Options rawFirst;
    rawFirst.preferRefined = false;
    warnings.clear();
    const Result<CalibrationSet> raw = CalibrationSelector::select(s, rawFirst, &warnings);
    REQUIRE(raw.ok());
    REQUIRE(raw.value().sourceSlave == "native_refine_slave");
    REQUIRE(warnings.size() == 1);

    // Lens guards are absent: fallback to native with a warning.
    CalibrationSelector::Options guards;
    guards.lensModeOverride = ExtriLensMode::LensGuards;
    warnings.clear();
    REQUIRE(CalibrationSelector::select(s, guards, &warnings).ok());
    REQUIRE(warnings.size() == 2);  // override note + fallback note
}

TEST_CASE("DjmdDecoder records malformed sub-messages and keeps going", "[meta][proto]") {
    // ClipMeta whose header payload is garbage but whose focal length is fine.
    Pb clip;
    clip.bytes(1, {0x00, 0xFF});             // tag 0 -> malformed header
    clip.msg(8, Pb().f32(1, 829.3612f));
    clip.vint(2, 7);                         // known field with the wrong wire type
    Pb product;
    product.msg(1, clip);

    const Result<ProductMeta> decoded = DjmdDecoder::decode(product.span());
    REQUIRE(decoded.ok());
    REQUIRE(decoded.value().clip.has_value());
    REQUIRE_THAT(decoded.value().clip->digitalFocalLength, WithinRel(829.3612f, 1e-6f));
    REQUIRE(decoded.value().clip->present.test(8));
    REQUIRE_FALSE(decoded.value().clip->present.test(2));
    REQUIRE(decoded.value().warnings.size() == 2);
    REQUIRE(decoded.value().warnings[0].find("ClipMeta.header") != std::string::npos);
    REQUIRE(decoded.value().warnings[1].find("wire type") != std::string::npos);
    REQUIRE_FALSE(decoded.value().stream.has_value());
    REQUIRE_FALSE(decoded.value().frame.has_value());
}

TEST_CASE("DjmdDecoder rejects empty and useless samples", "[meta][proto]") {
    REQUIRE(DjmdDecoder::decode(ByteSpan{}).code() == ErrorCode::InvalidArgument);

    // Only unknown fields: nothing usable.
    Pb unknown;
    unknown.vint(9, 1).str(10, "x");
    REQUIRE(DjmdDecoder::decode(unknown.span()).code() == ErrorCode::Malformed);

    // Garbage bytes.
    Pb garbage;
    garbage.raw({0x00, 0x00, 0x00});
    REQUIRE(DjmdDecoder::decode(garbage.span()).code() == ErrorCode::Malformed);

    // A FrameMeta alone is enough.
    Pb frameOnly;
    frameOnly.msg(3, Pb().msg(1, Pb().vint(1, 4).vint(2, 123).vint(3, 0)));
    const Result<ProductMeta> ok = DjmdDecoder::decode(frameOnly.span());
    REQUIRE(ok.ok());
    REQUIRE(ok.value().frame.has_value());
    REQUIRE(ok.value().frame->seq == 4);
    REQUIRE(ok.value().frame->timestampUs == 123);
    REQUIRE_FALSE(ok.value().frame->imu.has_value());
    REQUIRE_FALSE(ok.value().frame->camera.attitude.present);
}

TEST_CASE("A lens extrinsic written only as Euler angles becomes the quaternion the camera left out",
          "[meta][proto]") {
    // The Osmo 360 sample clip's far_09 records: their yaw / pitch / roll
    // and the cam_extri_q the camera wrote beside them.  Read back without
    // field 28 and with q zeroed, the way the Avata 360 writes a record, the
    // relation qY(yaw) * qZ(roll) * qX(pitch) must give the same quaternion.
    SECTION("The Osmo 360's own relation, slave and master") {
        std::vector<std::string> warnings;
        const Result<DewarpParams> slave = DjmdDecoder::decodeDewarp(
            makeEulerDewarp(1041.7777f, 1906.92f, 1911.23f, 0.0674f, -179.63262939453125f, 90.24027252197266f,
                            0.06085320562124252f)
                .span(),
            &warnings);
        REQUIRE(slave.ok());
        REQUIRE(warnings.empty());
        const DewarpParams& s = slave.value();
        REQUIRE(s.camExtriQ.present);
        REQUIRE(s.camExtriQFromEuler);
        REQUIRE(s.hasCore());
        REQUIRE_FALSE(s.present.test(28));
        REQUIRE_THAT(s.camExtriQ.w, Catch::Matchers::WithinAbs(0.0026384538f, 5e-5f));
        REQUIRE_THAT(s.camExtriQ.x, Catch::Matchers::WithinAbs(0.0018969558f, 5e-5f));
        REQUIRE_THAT(s.camExtriQ.y, Catch::Matchers::WithinAbs(-0.7056176662f, 5e-5f));
        REQUIRE_THAT(s.camExtriQ.z, Catch::Matchers::WithinAbs(0.7085853219f, 5e-5f));

        const Result<DewarpParams> master = DjmdDecoder::decodeDewarp(
            makeEulerDewarp(1040.965f, 1926.75f, 1923.78f, 0.0910f, 0.5247750282f, 90.54442596f, -1.27772522f).span(),
            &warnings);
        REQUIRE(master.ok());
        const DewarpParams& m = master.value();
        REQUIRE(m.camExtriQFromEuler);
        REQUIRE(m.hasCore());
        REQUIRE_THAT(m.camExtriQ.w, Catch::Matchers::WithinAbs(0.7037245035f, 5e-5f));
        REQUIRE_THAT(m.camExtriQ.x, Catch::Matchers::WithinAbs(0.7103707194f, 5e-5f));
        REQUIRE_THAT(m.camExtriQ.y, Catch::Matchers::WithinAbs(-0.0046989629f, 5e-5f));
        REQUIRE_THAT(m.camExtriQ.z, Catch::Matchers::WithinAbs(-0.0110999774f, 5e-5f));
    }

    SECTION("A quaternion the camera wrote is never replaced") {
        const Quaternion q{0.0026615f, 0.0019091f, -0.7056412f, 0.7085618f, true};
        const Result<DewarpParams> rec = DjmdDecoder::decodeDewarp(makeDewarp(1061.9f, 1061.7f, 1917.0f, 1919.1f, true, q).span());
        REQUIRE(rec.ok());
        REQUIRE_FALSE(rec.value().camExtriQFromEuler);
        REQUIRE(rec.value().present.test(28));
        REQUIRE(rec.value().camExtriQ.w == q.w);
        REQUIRE(rec.value().camExtriQ.z == q.z);
    }

    SECTION("A usable 4-float copy counts as written") {
        Pb d = makeEulerDewarp(1041.0f, 1917.0f, 1919.0f, 0.066f, -179.6f, 90.2f, 0.06f);
        d.packedFloats(21, {0.7037f, 0.7104f, -0.0047f, -0.0111f});  // a second field 21
        const Result<DewarpParams> rec = DjmdDecoder::decodeDewarp(d.span());
        REQUIRE(rec.ok());
        // Repeated payloads of field 21 are appended, so q has eight floats:
        // not a usable copy, and the angles build the quaternion.
        REQUIRE(rec.value().q.size() == 8);
        REQUIRE(rec.value().camExtriQFromEuler);
        Pb clean;
        clean.f32(1, 1041.0f).f32(2, 1041.0f).f32(3, 1917.0f).f32(4, 1919.0f).f32(10, 3840.0f).f32(11, 3840.0f);
        clean.f32(12, -179.6f).f32(13, 90.2f).f32(14, 0.06f);
        clean.packedFloats(21, {0.7037f, 0.7104f, -0.0047f, -0.0111f});
        const Result<DewarpParams> viaCopy = DjmdDecoder::decodeDewarp(clean.span());
        REQUIRE(viaCopy.ok());
        REQUIRE_FALSE(viaCopy.value().camExtriQFromEuler);
        REQUIRE_FALSE(viaCopy.value().camExtriQ.present);
        REQUIRE(viaCopy.value().hasCore());  // through the copy, as before
    }

    SECTION("Without the three angles nothing is built") {
        Pb d;
        d.f32(1, 1041.0f).f32(2, 1041.0f).f32(3, 1917.0f).f32(4, 1919.0f).f32(10, 3840.0f).f32(11, 3840.0f);
        d.f32(12, -179.6f).f32(13, 90.2f);  // no roll
        d.packedFloats(21, {0.0f, 0.0f, 0.0f, 0.0f});
        const Result<DewarpParams> rec = DjmdDecoder::decodeDewarp(d.span());
        REQUIRE(rec.ok());
        REQUIRE_FALSE(rec.value().camExtriQ.present);
        REQUIRE_FALSE(rec.value().camExtriQFromEuler);
        REQUIRE_FALSE(rec.value().hasCore());
    }

    SECTION("Angles without intrinsics build a quaternion but no core") {
        const Result<DewarpParams> rec = DjmdDecoder::decodeDewarp(makeSparseDewarp(-179.489f, 90.159f, 0.334f).span());
        REQUIRE(rec.ok());
        REQUIRE(rec.value().camExtriQFromEuler);
        REQUIRE_FALSE(rec.value().hasCore());
        REQUIRE_FALSE(rec.value().isEmpty());
    }
}

TEST_CASE("Quaternion decoding zero-fills missing components", "[meta][proto]") {
    Pb partial;
    partial.f32(1, 0.5f).f32(4, 0.25f);
    const Quaternion q = DjmdDecoder::decodeQuaternion(partial.span());
    REQUIRE(q.present);
    REQUIRE(q.w == 0.5f);
    REQUIRE(q.x == 0.0f);
    REQUIRE(q.y == 0.0f);
    REQUIRE(q.z == 0.25f);
    // The two Quatd conversions expose both component orders.
    REQUIRE(q.toQuatdWXYZ().w == 0.5);
    REQUIRE(q.toQuatdXYZW().x == 0.5);
    REQUIRE(q.toQuatdXYZW().w == 0.25);
}

namespace {

/// A synthetic Avata 360 sample, numbered the way the Avata 360's schema
/// numbers it.  Its StreamMeta is the shape a contributor recorded on three
/// Avata 360 clips (camera_stream_meta at 2 with the colour mode at 2.4, an
/// empty fov_type at 4, the calibration at 5); ClipMeta and FrameMeta follow
/// the same schema.  `colorWrapper` is StreamMeta 2.4's payload, or null to
/// leave 2.4 out; `streamFirst` puts StreamMeta ahead of ClipMeta;
/// `withClip` false leaves ClipMeta out (every sample after the first).
/// `asRecorded` shapes the sample the way the aircraft's firmware 01.00.05 /
/// 01.00.06 writes a clip: the lens records in native_refine_far (3/4) with
/// their extrinsic as Euler angles only, native_refine (1/2) with a
/// temperature and the angles but no intrinsics, no digital focal length
/// and no per-frame camera_attitude / camera_acc (the fused IMU batch is
/// the only attitude).
Pb makeAvataSample(const char* proto, const Pb* colorWrapper, bool streamFirst = false, bool withClip = true,
                   bool asRecorded = false) {
    const Quaternion qs{0.0026615f, 0.0019091f, -0.7056412f, 0.7085618f, true};
    const Quaternion qm{0.7036960f, 0.7103991f, -0.0046943f, -0.0110939f, true};

    // ---- ClipMeta: Avata numbering (digital_focal_length 6, sensor_res 12) ----
    Pb header;
    header.str(1, proto).str(3, "1.0.0").str(10, "DJI Avata360");
    Pb clip;
    clip.msg(1, header);
    clip.msg(2, Pb().vint(1, 2).vint(2, 1));
    clip.msg(5, Pb().vint(1, 4));
    if (!asRecorded) {
        clip.msg(6, Pb().f32(1, 1061.25f));          // digital_focal_length
    }
    clip.msg(7, Pb().vint(1, 0));                    // eis_status
    clip.msg(8, Pb().vint(1, 1000));                 // imu_sampling_rate (the Osmo's focal-length number)
    clip.msg(9, Pb().f32(1, 59.94f));                // sensor_fps
    clip.msg(12, Pb().vint(1, 3840).vint(2, 3840));  // sensor_res
    clip.msg(13, Pb().vint(1, 2));                   // style_filter_mode
    clip.msg(14, Pb().vint(1, 7680));                // flat_res: no Osmo counterpart, dropped
    clip.msg(15, Pb().vint(1, 1));                   // yltm_enable

    // ---- StreamMeta: camera_stream_meta 2, fov_type 4, pano 5, lens mode 6 ----
    Pb camera;
    camera.msg(1, Pb().vint(2, 1).str(4, "DJI FCA188"));
    camera.msg(3, Pb().str(1, "SN"));
    if (colorWrapper != nullptr) {
        camera.msg(4, *colorWrapper);
    }
    camera.msg(5, Pb());
    Pb pano;
    if (asRecorded) {
        pano.msg(1, makeSparseDewarp(-179.489f, 90.159f, 0.334f));
        pano.msg(2, makeSparseDewarp(0.326f, 90.126f, 1.342f));
        pano.msg(3, makeEulerDewarp(1046.98f, 1906.92f, 1911.23f, 0.0674f, -179.489f, 90.159f, 0.334f));
        pano.msg(4, makeEulerDewarp(1038.19f, 1926.75f, 1923.78f, 0.0910f, 0.326f, 90.126f, 1.342f));
        for (std::uint32_t slot = 5; slot <= 24; ++slot) {
            pano.msg(slot, makeEmptyDewarp());
        }
    } else {
        pano.msg(1, makeDewarp(1061.9f, 1061.7f, 1917.0f, 1919.1f, true, qs));
        pano.msg(2, makeDewarp(1061.0f, 1060.9f, 1908.8f, 1918.7f, true, qm));
    }
    Pb stream;
    stream.msg(1, Pb().str(3, "video"));
    stream.msg(2, camera);
    stream.msg(3, Pb().vint(1, 3840).vint(2, 3840).vint(5, 10));
    stream.msg(4, Pb());             // fov_type: empty on every Avata 360 sample seen
    stream.msg(5, pano);             // pano_dewarp_params
    stream.msg(6, Pb().vint(1, 1));  // extri_lens_mode = lens guards

    // ---- FrameMeta: camera 2 (attitude 22, acc 23), IMU 3, drone 4, gimbal 5 ----
    const Quaternion att{0.46131432f, 0.54081959f, 0.54205739f, 0.44819313f, true};
    Pb cameraFrame;
    cameraFrame.msg(3, Pb().f32(1, 100.0f));     // iso
    cameraFrame.msg(12, Pb().f32(1, 41.5f));     // sensor_temperature
    cameraFrame.msg(15, Pb().f32(1, 1061.25f));  // per-frame digital_focal_length: dropped
    if (!asRecorded) {
        cameraFrame.msg(22, Pb().f32(1, att.w).f32(2, att.x).f32(3, att.y).f32(4, att.z));  // camera_attitude
        cameraFrame.msg(23, Pb().f32(2, 0.1f).f32(3, 9.7f).f32(4, -0.2f));                  // camera_acc
    }
    cameraFrame.msg(24, Pb().f32(1, 3.0f));      // sharpness
    Pb single;  // IMU_single_attitude_after_fusion: the only attitude batch here
    single.vint(1, 1234).vint(2, 99);
    single.msg(3, Pb().f32(1, att.w).f32(2, att.x).f32(3, att.y).f32(4, att.z));
    Pb imu;
    imu.msg(1, Pb().vint(1, 2));
    imu.msg(3, Pb().vint(1, 1));
    imu.msg(4, single);
    Pb frame;
    frame.msg(1, Pb().vint(1, 0).vint(2, 1000).vint(3, 0));
    frame.msg(2, cameraFrame);
    frame.msg(3, imu);
    frame.msg(4, Pb().msg(2, Pb().f32(1, 5.0f)));  // drone_frame_meta: the aircraft's own, not used
    frame.msg(5, Pb().msg(1, Pb().str(4, "Avata gimbal").f32(5, 59.94f)));

    Pb product;
    if (!withClip) {
        product.msg(3, frame);
    } else if (streamFirst) {
        product.msg(2, stream).msg(1, clip).msg(3, frame);
    } else {
        product.msg(1, clip).msg(2, stream).msg(3, frame);
    }
    return product;
}

}  // namespace

TEST_CASE("The Avata 360 schema: calibration, focal length, colour mode and attitude", "[meta][proto]") {
    const auto decodeAll = [](const Pb& sample) {
        const Result<ProductMeta> decoded = DjmdDecoder::decode(sample.span());
        REQUIRE(decoded.ok());
        REQUIRE(decoded.value().clip.has_value());
        REQUIRE(decoded.value().stream.has_value());
        REQUIRE(decoded.value().frame.has_value());
        return decoded.value();
    };
    const Pb dlogm = Pb().vint(1, 19);
    const Pb empty;

    SECTION("A clip the way the aircraft records it stitches from native_refine_far") {
        // Firmware 01.00.05 / 01.00.06: the records the clip was refused for
        // ("no lens calibration") before the Euler extrinsic was read.
        const ProductMeta p = decodeAll(makeAvataSample(kAvata360ProtoFile, &dlogm, false, true, true));
        REQUIRE(p.schema == DjmdSchema::Avata360);
        const StreamMeta& s = *p.stream;
        // 1/2 hold angles and a temperature: not empty, not a calibration.
        REQUIRE(s.dewarp.get(PanoDewarpParams::NativeRefineSlave) != nullptr);
        REQUIRE_FALSE(s.dewarp.get(PanoDewarpParams::NativeRefineSlave)->hasCore());
        // 3/4 are the lens records, their quaternion built from the angles.
        const DewarpParams* slave = s.dewarp.get(PanoDewarpParams::NativeRefineFarSlave);
        const DewarpParams* master = s.dewarp.get(PanoDewarpParams::NativeRefineFarMaster);
        REQUIRE(slave != nullptr);
        REQUIRE(master != nullptr);
        REQUIRE(slave->hasCore());
        REQUIRE(master->hasCore());
        REQUIRE(slave->camExtriQFromEuler);
        REQUIRE(master->camExtriQFromEuler);
        // Close to the Osmo 360's own lens placement, as they should be.
        REQUIRE_THAT(master->camExtriQ.w, Catch::Matchers::WithinAbs(0.7063f, 2e-3f));
        REQUIRE_THAT(master->camExtriQ.x, Catch::Matchers::WithinAbs(0.7079f, 2e-3f));
        REQUIRE_THAT(slave->camExtriQ.y, Catch::Matchers::WithinAbs(-0.7061f, 2e-3f));
        REQUIRE_THAT(slave->camExtriQ.z, Catch::Matchers::WithinAbs(0.7081f, 2e-3f));
        // One line says where the extrinsics came from; nothing else to say.
        REQUIRE(p.warnings.size() == 1);
        REQUIRE(p.warnings.front().find("Euler") != std::string::npos);
        // The selector lands on 3/4 with a note, so the clip opens.
        std::vector<std::string> notes;
        const Result<CalibrationSet> set = CalibrationSelector::select(s, {}, &notes);
        REQUIRE(set.ok());
        REQUIRE(set.value().sourceSlave == "native_refine_far_slave");
        REQUIRE(set.value().sourceMaster == "native_refine_far_master");
        REQUIRE_THAT(set.value().slave.fx, WithinRel(1046.98f, 1e-6f));
        // The sample records lens guards, so the first note is that fallback;
        // the second is the walk down to native_refine_far.
        REQUIRE(notes.size() == 2);
        REQUIRE(notes.back().find("native_refine_far") != std::string::npos);
        // No digital focal length (the stream is the calibration's 3840) and
        // no per-frame attitude; the fused IMU batch is still there.
        REQUIRE(p.clip->digitalFocalLength == 0.0f);
        REQUIRE_FALSE(p.frame->camera.attitude.present);
        REQUIRE_FALSE(p.frame->camera.accPresent);
        REQUIRE(p.frame->imu.has_value());
        REQUIRE(p.frame->imu->current.present);
    }

    SECTION("Every message reads in the Avata numbering") {
        const ProductMeta p = decodeAll(makeAvataSample(kAvata360ProtoFile, &dlogm));
        REQUIRE(p.schema == DjmdSchema::Avata360);
        REQUIRE(p.warnings.empty());

        // ClipMeta: 6 is the digital focal length, 8 the IMU rate, 12 the sensor.
        const ClipMeta& c = *p.clip;
        REQUIRE_THAT(c.digitalFocalLength, WithinRel(1061.25f, 1e-6f));
        REQUIRE(c.imuSamplingRate == 1000);
        REQUIRE(c.sensorW == 3840);
        REQUIRE(c.sensorH == 3840);
        REQUIRE_THAT(c.sensorFps, WithinRel(59.94f, 1e-6f));
        REQUIRE(c.styleFilterMode == 2);
        REQUIRE(c.yltmEnable == 1);
        // present bits are canonical (Osmo 360) numbers whatever the camera.
        for (const std::size_t bit : {1, 2, 5, 8, 9, 10, 11, 14, 16, 17}) {
            INFO("canonical ClipMeta bit " << bit);
            REQUIRE(c.present.test(bit));
        }
        REQUIRE_FALSE(c.present.test(6));
        REQUIRE_FALSE(c.present.test(12));

        // StreamMeta: the calibration at 5, the lens mode at 6, the colour at 2.4.
        const StreamMeta& s = *p.stream;
        REQUIRE(s.colorMode == ColorMode::DLogM);
        REQUIRE(s.present.test(4));
        REQUIRE(s.video.width == 3840);
        REQUIRE(s.name == "video");
        REQUIRE(s.fovType == 0);
        REQUIRE(s.present.test(5));
        REQUIRE(s.present.test(6));
        REQUIRE(s.extriLensMode == ExtriLensMode::LensGuards);
        REQUIRE(s.present.test(7));
        const DewarpParams* slave = s.dewarp.get(PanoDewarpParams::NativeRefineSlave);
        const DewarpParams* master = s.dewarp.get(PanoDewarpParams::NativeRefineMaster);
        REQUIRE(slave != nullptr);
        REQUIRE(master != nullptr);
        REQUIRE(slave->hasCore());
        REQUIRE(master->hasCore());
        REQUIRE_THAT(slave->fx, WithinRel(1061.9f, 1e-6f));
        REQUIRE_THAT(master->camExtriQ.w, WithinRel(0.7036960f, 1e-6f));
        // ... and the selector stitches with it, exactly as on an Osmo 360.
        const Result<CalibrationSet> set = CalibrationSelector::select(s, {}, nullptr);
        REQUIRE(set.ok());
        REQUIRE(set.value().sourceSlave == "native_refine_slave");

        // FrameMeta: attitude 22, acc 23, the single IMU batch, gimbal at 5.
        const FrameMeta& f = *p.frame;
        REQUIRE(f.camera.iso == 100.0f);
        REQUIRE(f.camera.sensorTemperature == 41.5f);
        REQUIRE(f.camera.sharpness == 3.0f);
        REQUIRE(f.camera.attitude.present);
        REQUIRE_THAT(f.camera.attitude.w, WithinRel(0.46131432f, 1e-6f));
        REQUIRE(f.camera.accPresent);
        REQUIRE(f.camera.acc.y == 9.7f);
        REQUIRE(f.imu.has_value());
        REQUIRE(f.imu->current.present);
        REQUIRE(f.imu->current.ts == 1234);
        REQUIRE(f.imu->current.q.size() == 1);
        REQUIRE(f.imu->vsyncPos == 1);
        REQUIRE(f.gimbalDeviceName == "Avata gimbal");
    }
    SECTION("StreamMeta ahead of ClipMeta") {
        const ProductMeta p = decodeAll(makeAvataSample(kAvata360ProtoFile, &dlogm, true));
        REQUIRE(p.schema == DjmdSchema::Avata360);
        REQUIRE(p.stream->colorMode == ColorMode::DLogM);
        REQUIRE(p.stream->dewarp.get(PanoDewarpParams::NativeRefineMaster) != nullptr);
        REQUIRE(p.frame->camera.attitude.present);
    }
    SECTION("An empty 2.4 is proto3's unwritten 0, Normal") {
        const ProductMeta p = decodeAll(makeAvataSample(kAvata360ProtoFile, &empty));
        REQUIRE(p.stream->colorMode == ColorMode::Normal);
        REQUIRE(p.stream->present.test(4));
    }
    SECTION("No 2.4 is not recorded, never Normal") {
        const ProductMeta p = decodeAll(makeAvataSample(kAvata360ProtoFile, nullptr));
        REQUIRE(p.stream->colorMode == ColorMode::Unknown);
        REQUIRE_FALSE(p.stream->present.test(4));
        REQUIRE_FALSE(p.warnings.empty());
    }
    SECTION("2.4 is the library ColorMode, so HLG reads as HLG") {
        // The Osmo 360's StreamMeta 4 and the Avata 360's 2.4 are the same
        // library message and enumeration.
        const Pb hlg = Pb().vint(1, 9);
        const ProductMeta p = decodeAll(makeAvataSample(kAvata360ProtoFile, &hlg));
        REQUIRE(p.stream->colorMode == ColorMode::HLG);
        REQUIRE(p.stream->present.test(4));
    }
    SECTION("A name nobody knows is read by the layout") {
        // The Avata layout under a name the decoder has never seen (another
        // firmware's spelling): read as an Osmo 360 there is no calibration,
        // because 5 is fov_type; read as an Avata 360 there is, so the whole
        // sample is read that way: calibration, colour mode, the ClipMeta's
        // focal length and sensor size, the frame's attitude.  One warning
        // says so, and nothing from the Osmo reading is left behind.
        const ProductMeta p = decodeAll(makeAvataSample("dvtm_drone.proto", &dlogm));
        REQUIRE(p.schema == DjmdSchema::Avata360);
        REQUIRE(p.clip->header.protoFileName == "dvtm_drone.proto");
        REQUIRE(p.stream->dewarp.get(PanoDewarpParams::NativeRefineSlave) != nullptr);
        REQUIRE(p.stream->dewarp.get(PanoDewarpParams::NativeRefineMaster) != nullptr);
        REQUIRE(p.stream->colorMode == ColorMode::DLogM);
        REQUIRE(p.stream->extriLensMode == ExtriLensMode::LensGuards);
        REQUIRE_THAT(p.clip->digitalFocalLength, WithinRel(1061.25f, 1e-6f));
        REQUIRE(p.clip->sensorW == 3840);
        REQUIRE(p.clip->imuSamplingRate == 1000);
        REQUIRE(p.frame->camera.attitude.present);
        REQUIRE(p.frame->imu.has_value());
        REQUIRE(p.frame->imu->current.ts == 1234);
        REQUIRE(p.warnings.size() == 1);
        REQUIRE(p.warnings[0].find("Osmo 360 numbering") != std::string::npos);
        REQUIRE(p.warnings[0].find("Avata 360 numbering") != std::string::npos);
        REQUIRE(p.warnings[0].find("dvtm_drone.proto") != std::string::npos);
    }
    SECTION("Even the Osmo 360's own name does not override the layout") {
        // The same bytes under the Osmo 360's name.  Before the layout check
        // this read as an Osmo clip with no calibration, the IMU rate as the
        // focal length and flat_res as the sensor size.
        const ProductMeta p = decodeAll(makeAvataSample(kOsmo360ProtoFile, &dlogm));
        REQUIRE(p.schema == DjmdSchema::Avata360);
        REQUIRE(p.stream->dewarp.get(PanoDewarpParams::NativeRefineSlave) != nullptr);
        REQUIRE_THAT(p.clip->digitalFocalLength, WithinRel(1061.25f, 1e-6f));
        REQUIRE(p.clip->sensorW == 3840);
        REQUIRE(p.frame->camera.attitude.present);
        REQUIRE(p.warnings.size() == 1);
    }
    SECTION("The Osmo 360 layout under an unknown name stays an Osmo 360") {
        // makeProductMeta names "dvtm_test.proto", which nothing recognises:
        // the Osmo numbering finds its calibration, so no other is tried and
        // nothing is said.
        const Result<ProductMeta> decoded = DjmdDecoder::decode(makeProductMeta().span());
        REQUIRE(decoded.ok());
        REQUIRE(decoded.value().schema == DjmdSchema::Osmo360);
        REQUIRE(decoded.value().warnings.empty());
        REQUIRE(decoded.value().stream->dewarp.get(PanoDewarpParams::NativeRefineSlave) != nullptr);
    }
    SECTION("A clip with no calibration in any numbering keeps the named reading") {
        // An Avata-named sample whose StreamMeta holds no calibration at all:
        // the Osmo reading is tried and finds none either, so the Avata
        // reading stands, and the warning is the one about the colour mode
        // only, not one about a schema.
        Pb product;
        Pb header;
        header.str(1, kAvata360ProtoFile).str(10, "DJI Avata360");
        product.msg(1, Pb().msg(1, header));
        product.msg(2, Pb().msg(1, Pb().str(3, "video")).msg(3, Pb().vint(1, 3840).vint(2, 3840)));
        const Result<ProductMeta> decoded = DjmdDecoder::decode(product.span());
        REQUIRE(decoded.ok());
        REQUIRE(decoded.value().schema == DjmdSchema::Avata360);
        REQUIRE(decoded.value().stream.has_value());
        REQUIRE(decoded.value().stream->name == "video");
        for (const std::string& w : decoded.value().warnings) {
            INFO(w);
            REQUIRE(w.find("numbering") == std::string::npos);
        }
    }
    SECTION("Frames without a ClipMeta are read in the schema they are given") {
        // Samples 1..N carry FrameMeta alone; MetadataTrack passes sample 0's
        // schema as the hint.
        const Pb frameOnly = makeAvataSample(kAvata360ProtoFile, &dlogm, false, false);
        const Result<ProductMeta> asAvata = DjmdDecoder::decode(frameOnly.span(), DjmdSchema::Avata360);
        REQUIRE(asAvata.ok());
        REQUIRE(asAvata.value().schema == DjmdSchema::Avata360);
        REQUIRE_FALSE(asAvata.value().clip.has_value());
        REQUIRE(asAvata.value().frame->camera.attitude.present);
        // Read as an Osmo 360 frame, 22 means nothing and the attitude is absent.
        const Result<ProductMeta> asOsmo = DjmdDecoder::decode(frameOnly.span());
        REQUIRE(asOsmo.ok());
        REQUIRE(asOsmo.value().schema == DjmdSchema::Osmo360);
        REQUIRE_FALSE(asOsmo.value().frame->camera.attitude.present);
    }
    SECTION("Schema names and lookup") {
        REQUIRE(djmdSchemaForProto(kAvata360ProtoFile) == DjmdSchema::Avata360);
        REQUIRE(djmdSchemaForProto(kOsmo360ProtoFile) == DjmdSchema::Osmo360);
        REQUIRE(djmdSchemaForProto("") == DjmdSchema::Osmo360);
        // The product's token, whatever its case or what surrounds it.
        REQUIRE(djmdSchemaForProto("dvtm_avata360.proto") == DjmdSchema::Avata360);
        REQUIRE(djmdSchemaForProto("DVTM_Avata360_v2.proto") == DjmdSchema::Avata360);
        REQUIRE(djmdSchemaForProto("avata360") == DjmdSchema::Avata360);
        // The Osmo 360 II the same way.
        REQUIRE(djmdSchemaForProto(kOsmo360IIProtoFile) == DjmdSchema::Osmo360II);
        REQUIRE(djmdSchemaForProto("dvtm_oq102.proto") == DjmdSchema::Osmo360II);
        REQUIRE(djmdSchemaForProto("DVTM_Oq102_v2.proto") == DjmdSchema::Osmo360II);
        // Anything else is the default, the Osmo 360: the layout check takes
        // it from there.
        REQUIRE(djmdSchemaForProto("dvtm_oq103.proto") == DjmdSchema::Osmo360);
        REQUIRE(djmdSchemaForProto("dvtm_avata.proto") == DjmdSchema::Osmo360);
        REQUIRE(std::string(djmdSchemaName(DjmdSchema::Avata360)) == "Avata 360");
        REQUIRE(std::string(djmdSchemaName(DjmdSchema::Osmo360II)) == "Osmo 360 II");
        REQUIRE(std::string(djmdSchemaName(static_cast<DjmdSchema>(200))) == "Unknown");
    }
}

TEST_CASE("The Osmo 360 II schema: the Avata numbering, lens extrinsics from the Euler angles", "[meta][proto]") {
    namespace ii = osvtest::osmo360ii;
    const auto decodeFirst = [](const Pb& sample) {
        const Result<ProductMeta> decoded = DjmdDecoder::decode(sample.span());
        REQUIRE(decoded.ok());
        REQUIRE(decoded.value().clip.has_value());
        REQUIRE(decoded.value().stream.has_value());
        REQUIRE(decoded.value().frame.has_value());
        return decoded.value();
    };
    /// The body direction lens record `d` looks along: R(q)^T * (0, 0, 1).
    const auto axisOf = [](const DewarpParams& d) {
        return d.camExtriQ.toQuatdWXYZ().normalized().toMatrix().transposed() * Vec3d{0.0, 0.0, 1.0};
    };
    /// The stored quaternion of a record is exactly what the camera wrote.
    const auto isStored = [](const Quaternion& q, const ii::LensRecord& r) {
        return q.present && q.w == r.qw && q.x == r.qx && q.y == r.qy && q.z == r.qz;
    };

    SECTION("Known by its name, every message in the Avata numbering") {
        const ProductMeta p = decodeFirst(ii::firstSample(kOsmo360IIProtoFile));
        REQUIRE(p.schema == DjmdSchema::Osmo360II);
        // ClipMeta: 8 is the IMU rate, 12 the sensor; no focal length at all.
        REQUIRE(p.clip->imuSamplingRate == 1000);
        REQUIRE(p.clip->sensorW == 3840);
        REQUIRE(p.clip->digitalFocalLength == 0.0f);
        // StreamMeta: the colour mode at 2.4 (Normal, recorded), fov at 4.
        REQUIRE(p.stream->colorMode == ColorMode::Normal);
        REQUIRE(p.stream->present.test(4));
        REQUIRE(p.stream->fovType == 3);
        // FrameMeta: the attitude at 22.
        REQUIRE(p.frame->camera.attitude.present);
        REQUIRE(p.frame->camera.attitude.w == ii::kFirstAttitude.w);
        // No line about a numbering the name did not give away, no line that
        // claims the quaternion was missing: one line, saying what it is.
        REQUIRE(p.warnings.size() == 1);
        REQUIRE(p.warnings[0].find("numbering") == std::string::npos);
        REQUIRE(p.warnings[0].find("no cam_extri_q") == std::string::npos);
        REQUIRE(p.warnings[0].find("2 record(s) write cam_extri_q relative to the master lens") != std::string::npos);
        REQUIRE(p.warnings[0].find("Osmo 360 II") != std::string::npos);
    }

    SECTION("Both lenses come from the angles, square to the seam plane") {
        const ProductMeta p = decodeFirst(ii::firstSample(kOsmo360IIProtoFile));
        const DewarpParams* slave = p.stream->dewarp.get(PanoDewarpParams::NativeRefineSlave);
        const DewarpParams* master = p.stream->dewarp.get(PanoDewarpParams::NativeRefineMaster);
        REQUIRE(slave != nullptr);
        REQUIRE(master != nullptr);
        REQUIRE(slave->hasCore());
        REQUIRE(master->hasCore());
        REQUIRE(slave->camExtriQFromEuler);
        REQUIRE(master->camExtriQFromEuler);
        // The Osmo 360's own body: master lens on +Y, slave lens on -Y.
        REQUIRE(rad2deg(axisOf(*master).angleTo(Vec3d{0.0, 1.0, 0.0})) < 0.5);
        REQUIRE(rad2deg(axisOf(*slave).angleTo(Vec3d{0.0, -1.0, 0.0})) < 0.5);
        // What the camera wrote is kept beside it, for the probe ...
        REQUIRE(isStored(slave->camExtriQRecorded, ii::kSlave));
        REQUIRE(isStored(master->camExtriQRecorded, ii::kMaster));
        REQUIRE(toJson(*slave).contains("camExtriQRecorded"));
        // ... and it agrees with the angles once it is read as what it is,
        // master lens -> lens: euler(slave) * euler(master)^-1.
        const Quatd relative = slave->camExtriQ.toQuatdWXYZ().normalized() *
                               master->camExtriQ.toQuatdWXYZ().normalized().conj();
        REQUIRE(rad2deg(relative.normalized().angleTo(slave->camExtriQRecorded.toQuatdWXYZ().normalized())) < 0.01);
        // The IMU quaternion is carried through untouched.
        REQUIRE(master->camImuExtriQ.present);
        REQUIRE(master->camImuExtriQ.y == -0.5f);
        // A slot the camera never filled stays an empty slot.
        REQUIRE(p.stream->dewarp.get(PanoDewarpParams::LensGuardsSlave) == nullptr);
        REQUIRE(p.stream->dewarp.get(PanoDewarpParams::LensGuardsMaster) == nullptr);
    }

    SECTION("Every other camera keeps the quaternion it wrote") {
        // The very same records under the Avata 360's name, and under a name
        // nobody knows: an Avata 360 by its layout, as before this camera was
        // known.  The stored quaternion stands, and only the unknown name
        // gets a line.
        for (const char* proto : {kAvata360ProtoFile, "dvtm_drone.proto"}) {
            INFO(proto);
            const ProductMeta p = decodeFirst(ii::firstSample(proto));
            REQUIRE(p.schema == DjmdSchema::Avata360);
            const DewarpParams* slave = p.stream->dewarp.get(PanoDewarpParams::NativeRefineSlave);
            const DewarpParams* master = p.stream->dewarp.get(PanoDewarpParams::NativeRefineMaster);
            REQUIRE(slave != nullptr);
            REQUIRE(master != nullptr);
            REQUIRE_FALSE(slave->camExtriQFromEuler);
            REQUIRE_FALSE(master->camExtriQFromEuler);
            REQUIRE(isStored(slave->camExtriQ, ii::kSlave));
            REQUIRE(isStored(master->camExtriQ, ii::kMaster));
            REQUIRE_FALSE(slave->camExtriQRecorded.present);
            REQUIRE_FALSE(toJson(*slave).contains("camExtriQRecorded"));
            REQUIRE(p.warnings.size() == (std::string(proto) == kAvata360ProtoFile ? 0u : 1u));
        }
        // The Osmo 360's own numbering, with angles beside the quaternion
        // (makeDewarp writes the slave's into both records).
        const Result<ProductMeta> osmo = DjmdDecoder::decode(makeProductMeta().span());
        REQUIRE(osmo.ok());
        REQUIRE(osmo.value().schema == DjmdSchema::Osmo360);
        const DewarpParams* master = osmo.value().stream->dewarp.get(PanoDewarpParams::NativeRefineMaster);
        REQUIRE(master != nullptr);
        REQUIRE_FALSE(master->camExtriQFromEuler);
        REQUIRE(master->camExtriQ.w == 0.7036960f);
        REQUIRE_FALSE(master->camExtriQRecorded.present);
    }

    SECTION("Without the angles the quaternion stays and the clip says so") {
        const ProductMeta p = decodeFirst(ii::firstSample(kOsmo360IIProtoFile, ii::kFirstAttitude, false));
        REQUIRE(p.schema == DjmdSchema::Osmo360II);
        const DewarpParams* slave = p.stream->dewarp.get(PanoDewarpParams::NativeRefineSlave);
        REQUIRE(slave != nullptr);
        REQUIRE_FALSE(slave->camExtriQFromEuler);
        REQUIRE(isStored(slave->camExtriQ, ii::kSlave));
        REQUIRE(p.warnings.size() == 1);
        REQUIRE(p.warnings[0].find("carry no Euler angles") != std::string::npos);
    }

    SECTION("The name does not override the Osmo 360's layout") {
        // An Osmo 360 II name over a sample in the original's numbering: the
        // layout check finds the calibration there and reads it as such.
        Pb product;
        product.msg(1, Pb().msg(1, Pb().str(1, kOsmo360IIProtoFile)));
        const Quaternion q{0.7036960f, 0.7103991f, -0.0046943f, -0.0110939f, true};
        product.msg(2, Pb().msg(6, Pb().msg(1, makeDewarp(1043.0f, 1042.9f, 1908.8f, 1918.7f, true, q))));
        const Result<ProductMeta> decoded = DjmdDecoder::decode(product.span());
        REQUIRE(decoded.ok());
        REQUIRE(decoded.value().schema == DjmdSchema::Osmo360);
        REQUIRE_FALSE(decoded.value().stream->dewarp.get(1)->camExtriQFromEuler);
    }
}

TEST_CASE("Enum names are stable and total", "[meta]") {
    REQUIRE(std::string(colorModeName(ColorMode::DLogM)) == "DLogM");
    REQUIRE(std::string(colorModeName(static_cast<ColorMode>(1234))) == "Unknown");
    REQUIRE(std::string(extriLensModeName(ExtriLensMode::Underwater)) == "Underwater");
    REQUIRE(std::string(extriLensModeName(static_cast<ExtriLensMode>(77))) == "Unknown");
    REQUIRE(std::string(eisStatusName(EisStatus::RockSteady)) == "RockSteady");
    REQUIRE(std::string(eisStatusName(static_cast<EisStatus>(-3))) == "Unknown");
}
