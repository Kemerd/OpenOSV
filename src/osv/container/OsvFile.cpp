// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// OsvFile: file mapping + parsed movie.  The parser proper is in
// MovieParser.cpp (OsvFile::parseMovie); this file owns the lifetime side of
// things - opening, wrapping buffers, and handing out sample spans that alias
// the mapping.

#include "osv/container/OsvFile.h"

#include "osv/core/Log.h"

#include <string>
#include <utility>

namespace osv {

namespace {

/**
 * @brief A path as UTF-8 text for a log line.
 *
 * path::string() goes through the ANSI code page on Windows and THROWS on a
 * character it has no room for, a Japanese folder name on a Western PC for
 * one.  The argument of a log call is built whether or not the line is
 * written, so that exception used to end a perfectly good open().
 *
 * @param path  Any path.
 * @return      Its UTF-8 form; "?" when even that cannot be built.
 */
[[nodiscard]] std::string pathText(const std::filesystem::path& path) noexcept {
    try {
        const std::u8string text = path.u8string();
        return std::string(text.begin(), text.end());
    } catch (...) {
        return "?";
    }
}

}  // namespace

// -----------------------------------------------------------------------------
//  Opening
// -----------------------------------------------------------------------------

Result<OsvFile> OsvFile::open(const std::filesystem::path& path) {
    // An empty path is a caller bug; report it rather than letting the OS
    // produce a confusing "file not found" for "".
    if (path.empty()) {
        return Error{ErrorCode::InvalidArgument, "OsvFile::open: empty path"};
    }

    // Map the whole file read-only.  MappedFile falls back to reading the
    // bytes into memory when mapping is impossible, so this is the only
    // path we need.
    Result<MappedFile> mapped = MappedFile::open(path);
    if (!mapped.ok()) {
        return Error(mapped.error());
    }

    OsvFile file;
    file.m_file = std::move(mapped).value();
    file.m_path = path;

    // Parse the top level + moov.  Warnings end up inside the MovieInfo.
    Result<MovieInfo> movie = parseMovie(file.m_file.span(), nullptr);
    if (!movie.ok()) {
        log::debug("OsvFile::open('{}') failed: {}", log::safe(pathText(path)), movie.error().toString());
        return Error(movie.error());
    }
    file.m_movie = std::move(movie).value();

    // A short summary at debug level helps when a host application swallows
    // our return values.
    log::debug("OsvFile::open('{}'): {} bytes, {} track(s), {} warning(s), camd={}", log::safe(pathText(path)),
               file.m_file.size(), file.m_movie.tracks.size(), file.m_movie.warnings.size(),
               file.m_movie.camdBox.has_value());
    return file;
}

Result<OsvFile> OsvFile::fromBuffer(std::vector<std::uint8_t> bytes, const std::string& name) {
    // Wrap the buffer so the spans in MovieInfo have stable storage that
    // moves with the OsvFile.
    OsvFile file;
    file.m_file = MappedFile::fromBuffer(std::move(bytes));
    file.m_path = std::filesystem::path(name);

    Result<MovieInfo> movie = parseMovie(file.m_file.span(), nullptr);
    if (!movie.ok()) {
        return Error(movie.error());
    }
    file.m_movie = std::move(movie).value();
    return file;
}

// -----------------------------------------------------------------------------
//  Sample access
// -----------------------------------------------------------------------------

Result<ByteSpan> OsvFile::sample(std::uint32_t trackId, std::uint32_t index) const {
    // Guard against use of a default-constructed / moved-from object.
    if (!m_file.isOpen()) {
        return Error{ErrorCode::InvalidArgument, "OsvFile::sample: file is not open"};
    }
    // readSample validates the track, the index and that the bytes are
    // really inside the mapping (a truncated recording has offsets past
    // the end for its last samples).
    return readSample(m_movie, trackId, index);
}

// -----------------------------------------------------------------------------
//  Nested metadata movie
// -----------------------------------------------------------------------------

Result<MovieInfo> OsvFile::camdMovie() const {
    if (!m_file.isOpen()) {
        return Error{ErrorCode::InvalidArgument, "OsvFile::camdMovie: file is not open"};
    }
    if (!m_movie.camdBox) {
        return Error{ErrorCode::NotFound, "file has no top-level 'camd' box"};
    }

    // The payload of 'camd' is a complete ISO BMFF file of its own whose
    // chunk offsets are relative to the payload start, so parsing the body
    // span as a root makes every offset line up without adjustment.
    const ByteSpan payload = m_movie.camdBox->body;
    if (payload.size() < 8) {
        return Error{ErrorCode::Truncated, "'camd' box payload is " + std::to_string(payload.size()) +
                                               " bytes, too small for a nested movie"};
    }

    WarningList warnings;
    Result<MovieInfo> nested = parseMovie(payload, &warnings);
    if (!nested.ok()) {
        // Prefix so the caller can tell the nested failure from the outer one.
        return Error{nested.error().code, "nested 'camd' movie: " + nested.error().message};
    }
    // Make the origin of the warnings obvious when they are merged into a
    // combined diagnostic list by the caller.
    for (std::string& w : nested.value().warnings) {
        w.insert(0, "camd: ");
    }
    return nested;
}

}  // namespace osv
