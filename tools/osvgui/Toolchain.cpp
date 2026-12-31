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

/// Parse the final `bitrate=<num>kbits/s` value from ffmpeg `-stats` output,
/// or -1.0 when absent / unparseable.
[[nodiscard]] double parseStatsBitrateKbps(std::string_view text) {
    const std::size_t pos = text.rfind("bitrate=");
    if (pos == std::string_view::npos) {
        return -1.0;
    }
    std::size_t i = pos + 8;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) {
        ++i;
    }
    if (i >= text.size() || text[i] == 'N') {
        return -1.0;
    }
    std::string num;
    while (i < text.size() && ((text[i] >= '0' && text[i] <= '9') || text[i] == '.')) {
        num.push_back(text[i++]);
    }
    if (num.empty()) {
        return -1.0;
    }
    try {
        return std::stod(num);
    } catch (...) {
        return -1.0;
    }
}

constexpr int kCapProbeTimeoutMs = 8000;

/// Probe 10-bit hevc_amf feature support on the active Windows DXGI adapter.
void probeAmfCapabilities(const fs::path& ffmpeg, const GuiSettings& settings, ToolchainReport& r) {
    EncoderCaps& ec = r.caps.encoder;
    std::vector<std::string> hwPrefix;
    int activeAdapter = -1;
#if defined(_WIN32)
    if (!settings.encoderGpu.empty()) {
        activeAdapter = std::atoi(settings.encoderGpu.c_str());
    } else if (!settings.amfAdapter.empty()) {
        activeAdapter = std::atoi(settings.amfAdapter.c_str());
    } else {
        std::uint64_t bestVram = 0;
        for (const DxgiAdapterInfo& a : r.caps.dxgiAdapters) {
            if (a.vendorId == 0x1002u && (activeAdapter < 0 || a.vramMB > bestVram)) {
                activeAdapter = a.index;
                bestVram = a.vramMB;
            }
        }
    }
    if (activeAdapter >= 0) {
        hwPrefix = {"-init_hw_device", "d3d11va=dx11:" + std::to_string(activeAdapter),
                    "-init_hw_device", "amf=amf@dx11",
                    "-filter_hw_device", "amf"};
    }
#else
    (void)settings;
#endif
    const auto runBoolProbe = [&](const std::vector<std::string>& encArgs) -> bool {
        std::vector<std::string> a = {"-hide_banner", "-loglevel", "error", "-nostdin"};
        a.insert(a.end(), hwPrefix.begin(), hwPrefix.end());
        for (const char* t : {"-f", "lavfi", "-i", "color=c=black:s=320x240:r=30", "-frames:v", "5",
                              "-c:v", "hevc_amf", "-pix_fmt", "yuv420p10le"}) {
            a.emplace_back(t);
        }
        a.insert(a.end(), encArgs.begin(), encArgs.end());
        a.emplace_back("-f");
        a.emplace_back("null");
        a.emplace_back("-");
        const CaptureResult res = runCapture(ffmpeg, a, kCapProbeTimeoutMs);
        return res.started && !res.timedOut && res.exitCode == 0;
    };

    const auto runBitrateProbe = [&](const std::vector<std::string>& encArgs) -> double {
        std::vector<std::string> a = {"-hide_banner", "-loglevel", "error", "-stats", "-nostdin", "-y"};
        a.insert(a.end(), hwPrefix.begin(), hwPrefix.end());
        for (const char* t : {"-f", "lavfi", "-i", "testsrc2=s=320x240:r=30", "-frames:v", "15",
                              "-c:v", "hevc_amf", "-pix_fmt", "yuv420p10le"}) {
            a.emplace_back(t);
        }
        a.insert(a.end(), encArgs.begin(), encArgs.end());
        a.emplace_back("-f");
        a.emplace_back("hevc");
#if defined(_WIN32)
        a.emplace_back("NUL");
#else
        a.emplace_back("/dev/null");
#endif
        const CaptureResult res = runCapture(ffmpeg, a, kCapProbeTimeoutMs);
        if (!res.started || res.timedOut || res.exitCode != 0) {
            return -1.0;
        }
        return parseStatsBitrateKbps(res.output);
    };

    // Baseline check first so we only record probedAmf when AMF actually works on this adapter.
    if (!runBoolProbe({"-rc", "cqp", "-qp_i", "18", "-qp_p", "18"})) {
        return;
    }
    ec.probedAmf = true;
    ec.amfUsageHq = runBoolProbe({"-rc", "cqp", "-qp_i", "18", "-qp_p", "18", "-usage", "high_quality"});
    ec.amfPreanalysis = runBoolProbe({"-rc", "vbr_peak", "-b:v", "2M", "-preanalysis", "true"});
    ec.amfBFrames = runBoolProbe({"-rc", "cqp", "-qp_i", "18", "-qp_p", "18", "-bf", "2"});

    // Empirically verify QVBR and HQVBR actually respond to quality/bitrate (on RDNA2 / VCN 3.0
    // 10-bit HEVC they exit 0 while silently encoding at a fixed unthrottled QP).
    const double q10 = runBitrateProbe({"-rc", "qvbr", "-qvbr_quality_level", "10"});
    const double q45 = runBitrateProbe({"-rc", "qvbr", "-qvbr_quality_level", "45"});
    ec.amfQvbr = (q10 > 0.0 && q45 > 0.0 && q10 > q45 * 1.25);

    const double hqLow = runBitrateProbe({"-rc", "hqvbr", "-b:v", "400k", "-maxrate", "500k", "-bufsize", "500k"});
    const double hqHigh = runBitrateProbe({"-rc", "hqvbr", "-b:v", "8M", "-maxrate", "10M", "-bufsize", "10M"});
    ec.amfHqvbr = (hqLow > 0.0 && hqHigh > 0.0 && hqHigh > hqLow * 1.25);

    std::string adapterTag = activeAdapter >= 0 ? (" (adapter " + std::to_string(activeAdapter) + ")") : std::string();
    r.notes.push_back(std::string("AMF 10-bit capabilities") + adapterTag +
                      ": Usage HQ=" + (ec.amfUsageHq ? "yes" : "no") +
                      ", Pre-analysis=" + (ec.amfPreanalysis ? "yes" : "no") +
                      ", QVBR=" + (ec.amfQvbr ? "yes" : "no") +
                      ", HQVBR=" + (ec.amfHqvbr ? "yes" : "no") +
                      ", B-frames=" + (ec.amfBFrames ? "yes" : "no"));
}

/// Probe 10-bit hevc_nvenc feature support on the active NVIDIA GPU.
void probeNvencCapabilities(const fs::path& ffmpeg, const GuiSettings& settings, ToolchainReport& r) {
    EncoderCaps& ec = r.caps.encoder;
    const std::string gpu = !settings.encoderGpu.empty() ? settings.encoderGpu : settings.nvencGpu;
    const auto runBoolProbe = [&](const std::vector<std::string>& encArgs) -> bool {
        std::vector<std::string> a = {"-hide_banner", "-loglevel", "error", "-nostdin",
                                      "-f", "lavfi", "-i", "color=c=black:s=320x240:r=30",
                                      "-frames:v", "5", "-c:v", "hevc_nvenc", "-pix_fmt", "yuv420p10le",
                                      "-rc", "vbr", "-cq", "18", "-b:v", "0", "-profile:v", "main10"};
        if (!gpu.empty()) {
            a.emplace_back("-gpu");
            a.push_back(gpu);
        }
        a.insert(a.end(), encArgs.begin(), encArgs.end());
        a.emplace_back("-f");
        a.emplace_back("null");
        a.emplace_back("-");
        const CaptureResult res = runCapture(ffmpeg, a, kCapProbeTimeoutMs);
        return res.started && !res.timedOut && res.exitCode == 0;
    };

    if (!runBoolProbe({"-preset", "p5"})) {
        return;
    }
    ec.probedNvenc = true;
    ec.nvencTuneUhq = runBoolProbe({"-preset", "p7", "-tune", "uhq"});
    ec.nvencBFrames = runBoolProbe({"-preset", "p5", "-bf", "2", "-b_ref_mode", "middle"});
    ec.nvencTemporalAq = runBoolProbe({"-preset", "p5", "-temporal-aq", "1"});
    ec.nvencSplitEncode = runBoolProbe({"-preset", "p5", "-split_encode_mode", "forced"});

    std::string gpuTag = !gpu.empty() ? (" (GPU " + gpu + ")") : std::string();
    r.notes.push_back(std::string("NVENC 10-bit capabilities") + gpuTag +
                      ": Tune UHQ=" + (ec.nvencTuneUhq ? "yes" : "no") +
                      ", B-frames=" + (ec.nvencBFrames ? "yes" : "no") +
                      ", Temporal AQ=" + (ec.nvencTemporalAq ? "yes" : "no") +
                      ", Split-frame=" + (ec.nvencSplitEncode ? "yes" : "no"));
}

/// Probe 10-bit hevc_qsv feature support on the active Intel GPU / DXGI adapter.
void probeQsvCapabilities(const fs::path& ffmpeg, const GuiSettings& settings, ToolchainReport& r) {
    EncoderCaps& ec = r.caps.encoder;
    std::vector<std::string> hwPrefix;
    int activeAdapter = -1;
#if defined(_WIN32)
    if (!settings.encoderGpu.empty()) {
        activeAdapter = std::atoi(settings.encoderGpu.c_str());
    } else {
        for (const DxgiAdapterInfo& a : r.caps.dxgiAdapters) {
            if (a.vendorId == 0x8086u) {
                activeAdapter = a.index;
                break;
            }
        }
    }
    if (activeAdapter >= 0) {
        hwPrefix = {"-init_hw_device", "d3d11va=dx11:" + std::to_string(activeAdapter),
                    "-init_hw_device", "qsv=qsv@dx11",
                    "-filter_hw_device", "qsv"};
    }
#else
    (void)settings;
#endif
    const auto runBoolProbe = [&](const std::vector<std::string>& encArgs) -> bool {
        std::vector<std::string> a = {"-hide_banner", "-loglevel", "error", "-nostdin"};
        a.insert(a.end(), hwPrefix.begin(), hwPrefix.end());
        for (const char* t : {"-f", "lavfi", "-i", "color=c=black:s=320x240:r=30", "-frames:v", "5",
                              "-c:v", "hevc_qsv", "-pix_fmt", "yuv420p10le", "-profile:v", "main10",
                              "-global_quality", "18"}) {
            a.emplace_back(t);
        }
        a.insert(a.end(), encArgs.begin(), encArgs.end());
        a.emplace_back("-f");
        a.emplace_back("null");
        a.emplace_back("-");
        const CaptureResult res = runCapture(ffmpeg, a, kCapProbeTimeoutMs);
        return res.started && !res.timedOut && res.exitCode == 0;
    };

    if (!runBoolProbe({"-preset", "slow"})) {
        return;
    }
    ec.probedQsv = true;
    ec.qsvLowPower = runBoolProbe({"-preset", "slow", "-low_power", "1"});
    ec.qsvExtbrcLookahead = runBoolProbe({"-preset", "slow", "-extbrc", "1", "-look_ahead_depth", "20"});
    ec.qsvBFrames = runBoolProbe({"-preset", "slow", "-bf", "2"});

    std::string adapterTag = activeAdapter >= 0 ? (" (adapter " + std::to_string(activeAdapter) + ")") : std::string();
    r.notes.push_back(std::string("QSV 10-bit capabilities") + adapterTag +
                      ": Low-power=" + (ec.qsvLowPower ? "yes" : "no") +
                      ", ExtBRC lookahead=" + (ec.qsvExtbrcLookahead ? "yes" : "no") +
                      ", B-frames=" + (ec.qsvBFrames ? "yes" : "no"));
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

        // ---- 5. Per-card hardware encoder capability probe ----------------------------------------
        const std::string activeCodec = effectiveCodec(settings, r.caps);
        const auto hasEncoder = [&](std::string_view name) {
            return std::find(r.hevcEncoders.begin(), r.hevcEncoders.end(), name) != r.hevcEncoders.end();
        };
        if ((activeCodec == "hevc_amf" || r.caps.autoCodec == "hevc_amf") && hasEncoder("hevc_amf")) {
            probeAmfCapabilities(r.ffmpeg, settings, r);
        }
        if ((activeCodec == "hevc_nvenc" || r.caps.autoCodec == "hevc_nvenc") && hasEncoder("hevc_nvenc")) {
            probeNvencCapabilities(r.ffmpeg, settings, r);
        }
        if ((activeCodec == "hevc_qsv" || r.caps.autoCodec == "hevc_qsv") && hasEncoder("hevc_qsv")) {
            probeQsvCapabilities(r.ffmpeg, settings, r);
        }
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
