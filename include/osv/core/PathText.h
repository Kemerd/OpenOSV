// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// A path as text, for log lines and error messages.
//
// Not for opening files: every API that opens one takes the path itself, or
// the encoding it documents.
#pragma once

#include <filesystem>
#include <string>

namespace osv {

/**
 * @brief A path as UTF-8 text for a log line or an error message.
 *
 * path::string() goes through the ANSI code page on Windows and THROWS on a
 * character it has no room for, a Japanese folder name on a Western PC for
 * one.  The argument of a log call is built whether or not the line is
 * written, so that exception used to end a perfectly good open(), and in an
 * error path it replaced the Error the caller was about to get.  The UTF-8
 * form exists for every path.
 *
 * @param path  Any path, empty included.
 * @return      Its UTF-8 form; "?" when even that cannot be built.
 */
[[nodiscard]] inline std::string pathText(const std::filesystem::path& path) noexcept {
    try {
        const std::u8string text = path.u8string();
        return std::string(text.begin(), text.end());
    } catch (...) {
        return "?";
    }
}

}  // namespace osv
