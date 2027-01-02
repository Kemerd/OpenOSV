// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// The lens-protector guard's disk cache (plugins/importer/ProtectorGuard.h)
// across builds.  A verdict is scored through the lens rig a build reads from
// the clip, but the cache line names the file alone, so the line's version is
// all that keeps a verdict of an older reading from being taken over.
//
// No clip is decoded here.  The guard is given an empty FormatInfo, which the
// reader refuses before it opens any decoder, so a clip without a cached
// verdict comes back unmeasured - and that is the difference under test.

#include <catch2/catch_test_macros.hpp>

#include "PluginLog.h"
#include "ProtectorGuard.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

using namespace osv::premiere;

namespace {

/// Write a few bytes that stand in for a clip: the guard keys on the file's
/// path, size and time, never on what is in it.
std::filesystem::path standInClip(const std::filesystem::path& folder, const char* name) {
    const std::filesystem::path file = folder / name;
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << "not a clip";
    REQUIRE(out.good());
    return file;
}

/// A cache line as a build with line version `version` writes it, saying that
/// `file` was measured and needs no correction.
std::string cacheLine(const char* version, const std::filesystem::path& file) {
    const std::u8string u8 = std::filesystem::absolute(file).u8string();
    std::string path(reinterpret_cast<const char*>(u8.data()), u8.size());
    for (char& c : path) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    const long long mtime =
        static_cast<long long>(std::filesystem::last_write_time(file).time_since_epoch().count());
    return std::string(version) + '\t' + std::to_string(std::filesystem::file_size(file)) + '\t' +
           std::to_string(mtime) + "\tnone\t0.910000\t0.420000\t0.380000\t" + path + '\n';
}

}  // namespace

TEST_CASE("a lens-protector verdict of an older build is measured again", "[common][protector]") {
    // ---- the cache file, beside this run's own log --------------------------------
    REQUIRE(PluginLog::init(L"OpenOSVGuardTest"));
    const std::filesystem::path folder = std::filesystem::path(PluginLog::filePath()).parent_path();
    REQUIRE(folder.wstring().find(L"OpenOSV-tests") != std::wstring::npos);  // never the user's cache
    const std::filesystem::path older = standInClip(folder, "Measured-By-065.OSV");
    const std::filesystem::path current = standInClip(folder, "Measured-Now.OSV");
    const std::filesystem::path cacheFile = folder / kProtectorGuardCacheFile;
    {
        // One line as 0.6.5 wrote it, one of this build's.  The guard reads
        // the file once per process, on its first question, and this test is
        // the only one in the executable that asks it anything.
        std::ofstream out(cacheFile, std::ios::binary | std::ios::trunc);
        out << cacheLine("1", older) << cacheLine("2", current);
        REQUIRE(out.good());
    }

    // ---- the older line is skipped: the clip has to be measured --------------------
    const osv::meta::FormatInfo noTracks;
    const ProtectorGuardResult again = resolveProtectorGuard(older, noTracks, {}, {});
    INFO(again.summary);
    CHECK_FALSE(again.fromCache);
    CHECK_FALSE(again.measured);
    CHECK(again.direction == osv::geom::ProtectorDirection::Forward);

    // ---- this build's own line is taken, so a clip is measured only once -----------
    const ProtectorGuardResult cached = resolveProtectorGuard(current, noTracks, {}, {});
    INFO(cached.summary);
    CHECK(cached.fromCache);
    CHECK(cached.measured);
    CHECK(cached.direction == osv::geom::ProtectorDirection::None);
    CHECK(cached.ncc[0] == 0.91);

    PluginLog::shutdown();
    std::error_code ec;
    for (const std::filesystem::path& file : {older, current, cacheFile}) {
        std::filesystem::remove(file, ec);
    }
}
