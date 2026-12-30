// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Toolchain.cpp - locating and probing osvtool and ffmpeg (see Toolchain.h).

#include "Toolchain.h"

#include "Platform.h"
#include "Queue.h"  // pathToUtf8 / pathFromUtf8
#include "Runner.h"

#include <chrono>
#include <cstdlib>
#include <exception>
#include <system_error>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <dxgi.h>
#include <windows.h>
#endif

namespace osvgui {

namespace fs = std::filesystem;

namespace {

/// Probe time limits.  Generous: a cold start of a GPU encoder (driver
/// load, first CUDA context) takes a few seconds on a busy machine.
constexpr int kHelpTimeoutMs = 15000;
constexpr int kEncodersTimeoutMs = 15000;
constexpr int kTestEncodeTimeoutMs = 25000;

/// OSV_FFMPEG_EXE, which osvtool honours before PATH.
[[nodiscard]] fs::path ffmpegFromEnvironment() {
#if defined(_WIN32)
    const DWORD needed = ::GetEnvironmentVariableW(L"OSV_FFMPEG_EXE", nullptr, 0);
    if (needed == 0) {
        return {};
    }
    std::wstring value(needed, L'\0');
    const DWORD got = ::GetEnvironmentVariableW(L"OSV_FFMPEG_EXE", value.data(), needed);
    if (got == 0 || got >= needed) {
        return {};
    }
    value.resize(got);
    return fs::path(value);
#else
    const char* value = std::getenv("OSV_FFMPEG_EXE");
    return (value && *value) ? fs::path(value) : fs::path();
#endif
}

/// Size and last-write time of a file, for the encoder cache key.
void fileStamp(const fs::path& path, std::uint64_t& size, std::int64_t& time) {
    std::error_code ec;
    const std::uintmax_t bytes = fs::file_size(path, ec);
    size = ec ? 0 : static_cast<std::uint64_t>(bytes);
    const fs::file_time_type stamp = fs::last_write_time(path, ec);
    time = ec ? 0 : static_cast<std::int64_t>(stamp.time_since_epoch().count());
}

/// The last non-empty line of some output, for a log note.
[[nodiscard]] std::string lastLine(const std::string& text) {
    std::size_t end = text.find_last_not_of(" \t\r\n");
    if (end == std::string::npos) {
        return {};
    }
    const std::size_t start = text.find_last_of("\r\n", end);
    return text.substr(start == std::string::npos ? 0 : start + 1,
                       end - (start == std::string::npos ? 0 : start + 1) + 1);
}

}  // namespace

// ===========================================================================
//  The probe
// ===========================================================================

ToolchainReport probeToolchain(const GuiSettings& settings) {
    ToolchainReport r;
    try {
        // ---- 1. osvtool ------------------------------------------------------------------
        r.osvtool = platform::findTool("osvtool");
        if (r.osvtool.empty()) {
            r.notes.push_back("osvtool was not found next to OpenOSV Studio or on PATH.");
        } else {
            r.notes.push_back("osvtool: " + pathToUtf8(r.osvtool));
            // ---- 2. what it knows -----------------------------------------------------------
            const CaptureResult help = runCapture(r.osvtool, {"render", "--help"}, kHelpTimeoutMs);
            if (!help.started) {
                r.notes.push_back("osvtool did not start: " + help.error);
            } else if (help.timedOut) {
                r.notes.push_back("osvtool render --help did not answer in time.");
            } else {
                r.caps.sphericalMetadata = helpMentionsSphericalMetadata(help.output);
                r.notes.push_back(std::string("360 metadata option: ") +
                                  (r.caps.sphericalMetadata ? "available" : "not in this osvtool"));
            }
            const CaptureResult ver = runCapture(r.osvtool, {"--version"}, kHelpTimeoutMs);
            if (ver.started && !ver.timedOut && ver.exitCode == 0) {
                r.caps.probedBackends = true;
                r.caps.hasCuda = ver.output.find("render_cuda") != std::string::npos;
                r.caps.hasHip = ver.output.find("render_hip") != std::string::npos;
                r.caps.hasOpenCl = ver.output.find("render_opencl") != std::string::npos;
                std::string backends;
                if (r.caps.hasCuda) {
                    backends += "cuda ";
                }
                if (r.caps.hasHip) {
                    backends += "hip ";
                }
                if (r.caps.hasOpenCl) {
                    backends += "opencl ";
                }
                backends += "cpu";
                r.notes.push_back("Render backends in osvtool: " + backends);

                // Parse per-backend GPU device lines from `osvtool --version`, e.g.:
                //   hip     : [0] AMD Radeon RX 6700S (gfx1032)
                //   opencl  : [1] gfx1035 (OpenCL 2.0 AMD-APP (3652.0))
                std::size_t pos = 0;
                while (pos < ver.output.size()) {
                    std::size_t end = ver.output.find('\n', pos);
                    if (end == std::string::npos) {
                        end = ver.output.size();
                    }
                    std::string line = ver.output.substr(pos, end - pos);
                    pos = end + 1;
                    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
                        line.pop_back();
                    }
                    const std::size_t colon = line.find(':');
                    if (colon == std::string::npos) {
                        continue;
                    }
                    std::string key = line.substr(0, colon);
                    const std::size_t kf = key.find_first_not_of(" \t");
                    const std::size_t kl = key.find_last_not_of(" \t");
                    if (kf == std::string::npos) {
                        continue;
                    }
                    key = key.substr(kf, kl - kf + 1);
                    std::vector<GpuDeviceInfo>* target = nullptr;
                    if (key == "cuda") {
                        target = &r.caps.cudaDevices;
                    } else if (key == "hip") {
                        target = &r.caps.hipDevices;
                    } else if (key == "opencl") {
                        target = &r.caps.openclDevices;
                    }
                    if (!target) {
                        continue;
                    }
                    std::string val = line.substr(colon + 1);
                    const std::size_t vf = val.find_first_not_of(" \t");
                    if (vf == std::string::npos || val[vf] != '[') {
                        continue;
                    }
                    const std::size_t rb = val.find(']', vf + 1);
                    if (rb == std::string::npos || rb == vf + 1) {
                        continue;
                    }
                    int idx = -1;
                    try {
                        idx = std::stoi(val.substr(vf + 1, rb - vf - 1));
                    } catch (...) {
                        continue;
                    }
                    std::string name = val.substr(rb + 1);
                    const std::size_t nf = name.find_first_not_of(" \t");
                    if (nf != std::string::npos) {
                        name = name.substr(nf);
                    }
                    if (idx >= 0 && !name.empty()) {
                        target->push_back(GpuDeviceInfo{idx, std::move(name)});
                    }
                }
                for (const GpuDeviceInfo& d : r.caps.cudaDevices) {
                    r.notes.push_back("CUDA GPU [" + std::to_string(d.index) + "]: " + d.name);
                }
                for (const GpuDeviceInfo& d : r.caps.hipDevices) {
                    r.notes.push_back("HIP GPU [" + std::to_string(d.index) + "]: " + d.name);
                }
                for (const GpuDeviceInfo& d : r.caps.openclDevices) {
                    r.notes.push_back("OpenCL GPU [" + std::to_string(d.index) + "]: " + d.name);
                }
            }
        }

        // ---- 2b. Windows DXGI adapters (so AMF adapter dropdown shows real GPU names) ----------
#if defined(_WIN32)
        {
            using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
            if (HMODULE dxgi = ::LoadLibraryW(L"dxgi.dll")) {
                if (auto createFactory = reinterpret_cast<CreateFactoryFn>(::GetProcAddress(dxgi, "CreateDXGIFactory1"))) {
                    IDXGIFactory1* factory = nullptr;
                    if (SUCCEEDED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) &&
                        factory) {
                        for (UINT i = 0;; ++i) {
                            IDXGIAdapter1* adapter = nullptr;
                            if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) {
                                break;
                            }
                            if (!adapter) {
                                continue;
                            }
                            DXGI_ADAPTER_DESC1 desc{};
                            if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                                DxgiAdapterInfo info;
                                info.index = static_cast<int>(i);
                                info.name = pathToUtf8(fs::path(std::wstring(desc.Description)));
                                info.vendorId = desc.VendorId;
                                info.vramMB = static_cast<std::uint64_t>(desc.DedicatedVideoMemory / (1024u * 1024u));
                                r.caps.dxgiAdapters.push_back(std::move(info));
                            }
                            adapter->Release();
                        }
                        factory->Release();
                    }
                }
                ::FreeLibrary(dxgi);
            }
            for (const DxgiAdapterInfo& a : r.caps.dxgiAdapters) {
                r.notes.push_back("DXGI adapter [" + std::to_string(a.index) + "]: " + a.name + " (" +
                                  std::to_string(a.vramMB) + " MB VRAM)");
            }
        }
#endif

        // ---- 3. ffmpeg --------------------------------------------------------------------------
        if (!settings.ffmpegPath.empty()) {
            const fs::path chosen = pathFromUtf8(settings.ffmpegPath);
            if (platform::isExecutableFile(chosen)) {
                r.ffmpeg = chosen;
                r.ffmpegFromSettings = true;
            } else {
                r.notes.push_back("The FFmpeg set in OpenOSV Studio is gone: " + settings.ffmpegPath);
            }
        }
        if (r.ffmpeg.empty()) {
            // osvtool reads OSV_FFMPEG_EXE and PATH by itself: no --ffmpeg.
            if (const fs::path env = ffmpegFromEnvironment(); platform::isExecutableFile(env)) {
                r.ffmpeg = env;
            } else if (const fs::path onPath = platform::findOnPath("ffmpeg"); !onPath.empty()) {
                r.ffmpeg = onPath;
            }
        }
        if (r.ffmpeg.empty()) {
            // Somewhere osvtool will not look: hand it over with --ffmpeg.
            const std::vector<fs::path> extra = platform::extraFfmpegLocations();
            if (!extra.empty()) {
                r.ffmpeg = extra.front();
                r.caps.ffmpegOverride = pathToUtf8(r.ffmpeg);
            }
        }
        if (r.ffmpeg.empty()) {
            r.notes.push_back("FFmpeg was not found: video output needs it.");
            return r;
        }
        r.notes.push_back("ffmpeg: " + pathToUtf8(r.ffmpeg));

        // ---- 4. the encoder ------------------------------------------------------------------------
        std::uint64_t size = 0;
        std::int64_t time = 0;
        fileStamp(r.ffmpeg, size, time);
        const std::string ffmpegUtf8 = pathToUtf8(r.ffmpeg);

        const CaptureResult list = runCapture(r.ffmpeg, {"-hide_banner", "-encoders"}, kEncodersTimeoutMs);
        if (!list.started || list.timedOut) {
            r.notes.push_back("ffmpeg -encoders failed: " + (list.started ? std::string("no answer") : list.error));
            return r;
        }
        r.hevcEncoders = pickEncoderOrder(parseVideoEncoders(list.output));

        const EncoderCache& cache = settings.encoderCache;
        if (cache.ffmpegPath == ffmpegUtf8 && cache.ffmpegSize == size && cache.ffmpegTime == time) {
            // The same ffmpeg as last time: its answer stands.
            r.caps.autoCodec = cache.codec;
            r.encoderFromCache = true;
        } else {
            // One tiny encode per candidate, best first; the first that
            // works is the one a render will use.
            for (const std::string& codec : r.hevcEncoders) {
                const auto t0 = std::chrono::steady_clock::now();
                const CaptureResult test =
                    runCapture(r.ffmpeg, testEncodeArgs(codec, settings.crf), kTestEncodeTimeoutMs);
                const auto ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
                        .count();
                if (test.started && !test.timedOut && test.exitCode == 0) {
                    r.caps.autoCodec = codec;
                    r.notes.push_back("Encoder test: " + codec + " works (" + std::to_string(ms) + " ms).");
                    break;
                }
                const std::string why = test.timedOut ? std::string("timed out") : lastLine(test.output);
                r.notes.push_back("Encoder test: " + codec + " is not usable here" + (why.empty() ? "." : ": " + why));
            }
        }
        r.encoderCache.ffmpegPath = ffmpegUtf8;
        r.encoderCache.ffmpegSize = size;
        r.encoderCache.ffmpegTime = time;
        r.encoderCache.codec = r.caps.autoCodec;
        r.notes.push_back(r.caps.autoCodec.empty()
                              ? "No HEVC encoder worked; osvtool will pick its own."
                              : "Auto encoder: " + r.caps.autoCodec + (r.encoderFromCache ? " (remembered)" : ""));
    } catch (const std::exception& e) {
        r.notes.push_back(std::string("Probe failed: ") + e.what());
    } catch (...) {
        r.notes.push_back("Probe failed.");
    }
    return r;
}

// ===========================================================================
//  Toolchain
// ===========================================================================

Toolchain::~Toolchain() {
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

void Toolchain::start(const GuiSettings& settings) {
    // One probe at a time.  A running one is short (seconds) and only ever
    // replaced after the user picked another ffmpeg, so waiting for it here
    // is rare and brief; its report is overwritten below anyway.
    if (m_thread.joinable()) {
        m_thread.join();
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_report.reset();
    }
    m_probing.store(true, std::memory_order_release);
    try {
        const GuiSettings copy = settings;
        m_thread = std::thread([this, copy] {
            ToolchainReport report = probeToolchain(copy);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_report = std::move(report);
            }
            m_probing.store(false, std::memory_order_release);
        });
    } catch (...) {
        // No thread available: probe inline rather than never.
        ToolchainReport report = probeToolchain(settings);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_report = std::move(report);
        m_probing.store(false, std::memory_order_release);
    }
}

std::optional<ToolchainReport> Toolchain::take() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_report) {
        return std::nullopt;
    }
    std::optional<ToolchainReport> out = std::move(m_report);
    m_report.reset();
    return out;
}

}  // namespace osvgui
