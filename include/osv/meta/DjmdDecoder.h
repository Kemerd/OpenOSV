// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// DjmdDecoder: turns one raw djmd sample (a serialised ProductMeta message)
// into the typed structs of Types.h.
//
// Decoding is deliberately forgiving: every field is optional, unknown fields
// are skipped (and logged at debug level), a malformed sub-message is
// recorded in ProductMeta::warnings while the rest of the sample is still
// decoded.  Only a sample that yields no usable top-level field at all is
// reported as an error.
#pragma once

#include "osv/core/ByteSpan.h"
#include "osv/core/Result.h"
#include "osv/meta/Types.h"

#include <optional>
#include <string>
#include <vector>

namespace osv::meta {

class DjmdDecoder {
public:
    /// Decode a whole sample: ProductMeta {1 ClipMeta, 2 StreamMeta, 3 FrameMeta}.
    ///
    /// The field numbering inside ClipMeta, StreamMeta and FrameMeta depends
    /// on the camera (DjmdSchema).  A sample that carries a ClipMeta header
    /// names its own schema; every other sample (frames 1..N carry FrameMeta
    /// alone) is read with `schemaHint`, which MetadataTrack takes from
    /// sample 0.  ProductMeta::schema records the one used.
    ///
    /// The name is not the last word.  When the numbering it gives finds no
    /// lens calibration in a sample that carries a StreamMeta, every known
    /// schema is tried and the one under which the StreamMeta carries a
    /// calibration is used for the whole sample, ClipMeta included, with a
    /// warning that says so.  A camera whose firmware spells its schema name
    /// some other way therefore still opens.
    ///
    /// Returns InvalidArgument for an empty span and Malformed when the
    /// top-level scan produced nothing usable.
    [[nodiscard]] static Result<ProductMeta> decode(ByteSpan sample, DjmdSchema schemaHint = DjmdSchema::Osmo360);

    /// Decode a ClipMeta message body (field 1 payload of ProductMeta).  The
    /// body's own header names the schema its other fields are read with,
    /// unless `schema` forces one (decode() does, once the layout has shown
    /// the name wrong).  `warnings` (optional) receives non-fatal problems.
    [[nodiscard]] static Result<ClipMeta> decodeClipMeta(ByteSpan body, std::vector<std::string>* warnings = nullptr,
                                                         std::optional<DjmdSchema> schema = std::nullopt);

    /// Decode a StreamMeta message body (field 2 payload), including all 24
    /// PanoDewarpParams slots, numbered as `schema` numbers it.  On an
    /// Osmo 360 II the lens extrinsics come from the records' Euler angles:
    /// its cam_extri_q is relative to the master lens
    /// (DewarpParams::camExtriQFromEuler).
    [[nodiscard]] static Result<StreamMeta> decodeStreamMeta(ByteSpan body,
                                                             std::vector<std::string>* warnings = nullptr,
                                                             DjmdSchema schema = DjmdSchema::Osmo360);

    /// Decode one DewarpParams record (a PanoDewarpParams slot payload).
    [[nodiscard]] static Result<DewarpParams> decodeDewarp(ByteSpan body, std::vector<std::string>* warnings = nullptr);

    /// Decode a FrameMeta message body (field 3 payload), numbered as
    /// `schema` numbers it.
    [[nodiscard]] static Result<FrameMeta> decodeFrameMeta(ByteSpan body, std::vector<std::string>* warnings = nullptr,
                                                           DjmdSchema schema = DjmdSchema::Osmo360);

    /// Decode a Quaternion message {1 w, 2 x, 3 y, 4 z}; sets `present`.
    [[nodiscard]] static Quaternion decodeQuaternion(ByteSpan body, std::vector<std::string>* warnings = nullptr);
};

}  // namespace osv::meta
