// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// PbWriter.h: the tiny protobuf encoder the metadata tests build their
// messages with.
#pragma once

#include "osv/core/ByteSpan.h"

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace osvtest {

// -----------------------------------------------------------------------------
//  Minimal protobuf encoder (independent of the library's decoder)
// -----------------------------------------------------------------------------

/// Builds a serialised message byte by byte.  Every method appends and
/// returns *this so messages can be written as one expression.
struct Pb {
    std::vector<std::uint8_t> b;

    /// Raw base-128 varint.
    Pb& varint(std::uint64_t v) {
        do {
            std::uint8_t byte = static_cast<std::uint8_t>(v & 0x7Fu);
            v >>= 7;
            if (v != 0) {
                byte |= 0x80u;
            }
            b.push_back(byte);
        } while (v != 0);
        return *this;
    }
    /// Field tag (number << 3 | wire).
    Pb& tag(std::uint32_t number, unsigned wire) { return varint((static_cast<std::uint64_t>(number) << 3) | wire); }
    /// Varint field.
    Pb& vint(std::uint32_t number, std::uint64_t v) { return tag(number, 0).varint(v); }
    /// Fixed32 field from raw bits.
    Pb& fixed32(std::uint32_t number, std::uint32_t bits) {
        tag(number, 5);
        for (int i = 0; i < 4; ++i) {
            b.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
        }
        return *this;
    }
    /// Fixed32 float field.
    Pb& f32(std::uint32_t number, float f) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        return fixed32(number, bits);
    }
    /// Fixed64 field from raw bits.
    Pb& fixed64(std::uint32_t number, std::uint64_t bits) {
        tag(number, 1);
        for (int i = 0; i < 8; ++i) {
            b.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
        }
        return *this;
    }
    /// Fixed64 double field.
    Pb& f64(std::uint32_t number, double d) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &d, sizeof(bits));
        return fixed64(number, bits);
    }
    /// Length-delimited field from raw bytes.
    Pb& bytes(std::uint32_t number, const std::vector<std::uint8_t>& payload) {
        tag(number, 2).varint(payload.size());
        b.insert(b.end(), payload.begin(), payload.end());
        return *this;
    }
    /// String field.
    Pb& str(std::uint32_t number, const std::string& s) {
        return bytes(number, std::vector<std::uint8_t>(s.begin(), s.end()));
    }
    /// Embedded message field.
    Pb& msg(std::uint32_t number, const Pb& inner) { return bytes(number, inner.b); }
    /// Deprecated group: start tag, inner fields, end tag.
    Pb& group(std::uint32_t number, const Pb& inner) {
        tag(number, 3);
        b.insert(b.end(), inner.b.begin(), inner.b.end());
        return tag(number, 4);
    }
    /// Packed floats (one length-delimited element).
    Pb& packedFloats(std::uint32_t number, const std::vector<float>& values) {
        std::vector<std::uint8_t> payload;
        for (const float f : values) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &f, sizeof(bits));
            for (int i = 0; i < 4; ++i) {
                payload.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
            }
        }
        return bytes(number, payload);
    }
    /// Packed varints (one length-delimited element).
    Pb& packedVarints(std::uint32_t number, const std::vector<std::uint64_t>& values) {
        Pb inner;
        for (const std::uint64_t v : values) {
            inner.varint(v);
        }
        return bytes(number, inner.b);
    }
    /// Append raw bytes verbatim (for deliberately malformed input).
    Pb& raw(std::initializer_list<std::uint8_t> bytesIn) {
        b.insert(b.end(), bytesIn.begin(), bytesIn.end());
        return *this;
    }

    [[nodiscard]] osv::ByteSpan span() const { return osv::ByteSpan(b); }
};

}  // namespace osvtest
