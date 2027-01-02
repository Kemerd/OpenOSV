// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors

#include "osv/io/FfmpegPipe.h"
#include "osv/core/Log.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <optional>
#include <sstream>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <dxgi.h>
#include <windows.h>
#else
// POSIX: the child is started with posix_spawnp and fed through a pipe.
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
extern char** environ;
#endif

namespace osv::io {

namespace {

/// Quote one argument for the Windows command line (CommandLineToArgvW rules).
std::wstring quoteArg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out = L"\"";
    unsigned backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
            continue;
        }
        out.append(backslashes, L'\\');
        backslashes = 0;
        out.push_back(c);
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

std::wstring widen(const std::string& s) {
#if defined(_WIN32)
    if (s.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
#else
    return std::wstring(s.begin(), s.end());
#endif
}

std::string narrow(const std::wstring& s) {
#if defined(_WIN32)
    if (s.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed, nullptr, nullptr);
    return out;
#else
    return std::string(s.begin(), s.end());
#endif
}

/**
 * @brief Convert a `std::filesystem::path` to UTF-8 without going through the Windows ANSI code page.
 *
 * On Windows, `std::filesystem::path::string()` encodes `wchar_t` through `CP_ACP`
 * (e.g. Windows-1252), which `widen()` then decodes as `CP_UTF8` via
 * `MultiByteToWideChar(CP_UTF8, ...)`, corrupting or dropping non-ASCII characters
 * (such as `Pääkanava` -> `Pkanava`).  `u8string()` converts directly from UTF-16
 * to UTF-8 on Windows and is a byte-preserving pass-through on POSIX.
 *
 * @param p  Filesystem path to encode as UTF-8.
 * @return   UTF-8 byte string representation of `p`.
 */
std::string pathToUtf8(const std::filesystem::path& p) {
    const std::u8string u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

#if !defined(_WIN32)
/// Quote one argument the way a POSIX shell would read it back.  Only used
/// for the logged command line; the child itself receives argv verbatim.
std::string shellQuote(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n'\"\\$`*?[]{}()<>|&;#~") == std::string::npos) {
        return arg;
    }
    std::string out = "'";
    for (const char c : arg) {
        if (c == '\'') {
            // Close the quote, emit an escaped quote, reopen.
            out += "'\\''";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('\'');
    return out;
}

/// Wait up to `timeoutMs` for `pid` to exit.  Returns true (and the raw wait
/// status) when it did; false while it is still running.
bool waitForExit(pid_t pid, unsigned timeoutMs, int* status) noexcept {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        int st = 0;
        const pid_t r = ::waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            if (status) {
                *status = st;
            }
            return true;
        }
        if (r < 0 && errno != EINTR) {
            // ECHILD: somebody else reaped it, so it is gone either way.
            if (status) {
                *status = 0;
            }
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

/// Exit code of a wait status: the process's own code, 128 + the signal for a
/// process that was killed (the shell convention), -1 when neither applies.
int exitCodeOf(int status) noexcept {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

/// Search PATH for an executable file called `name` - what SearchPathW does
/// on Windows.  Empty when there is none.
std::filesystem::path searchPath(const char* name) {
    if (!name || !*name) {
        return {};
    }
    const char* path = std::getenv("PATH");
    if (!path || !*path) {
        return {};
    }
    const std::string all(path);
    std::size_t start = 0;
    for (;;) {
        const std::size_t end = all.find(':', start);
        const std::string dir = all.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty()) {
            const std::filesystem::path candidate = std::filesystem::path(dir) / name;
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec) && ::access(candidate.c_str(), X_OK) == 0) {
                return candidate;
            }
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return {};
}
#endif

/// Largest audio seek, in microseconds, that still fits ffmpeg's own time
/// unit (AV_TIME_BASE, a signed 64-bit microsecond count) with room to
/// spare: about 285 000 years, so only a garbage value ever reaches it.
constexpr double kMaxAudioSeekUs = 9.0e18;

/**
 * @brief The audio input's seek in whole microseconds (ffmpeg's time unit).
 *
 * The seek is carried as an integer so the argument is an exact decimal:
 * a double formatted straight to text could print 12.499999 for 12.5.
 *
 * @param seconds  FfmpegPipeOptions::audioStartSeconds as the caller set it.
 * @return  The seek rounded to the nearest microsecond; 0 when it rounds
 *          to nothing (no seek at all); -1 when `seconds` is NaN, infinite,
 *          negative or beyond kMaxAudioSeekUs (not a time - the caller
 *          treats it as 0 and open() says so).
 */
[[nodiscard]] std::int64_t audioSeekMicroseconds(double seconds) noexcept {
    // Anything that is not a finite, non-negative time is refused outright.
    if (!std::isfinite(seconds) || seconds < 0.0) {
        return -1;
    }
    const double us = seconds * 1.0e6;
    // A value llround could not represent is garbage, not a clip position.
    if (!(us < kMaxAudioSeekUs)) {
        return -1;
    }
    return static_cast<std::int64_t>(std::llround(us));
}

/**
 * @brief Seconds as ffmpeg's `-ss` reads them, from whole microseconds.
 *
 * Integer arithmetic gives exactly six decimals ("12.500000"), with no
 * locale or binary-fraction surprises.
 *
 * @param us  A positive microsecond count (audioSeekMicroseconds() > 0).
 * @return    "<seconds>.<6 digits>".
 */
[[nodiscard]] std::string seekArgument(std::int64_t us) {
    // Defensive: a negative count never reaches here, but never prints "-0.x".
    if (us < 0) {
        us = 0;
    }
    return std::format("{}.{:06}", us / 1000000, us % 1000000);
}

/// Read an environment variable as UTF-8, or empty string when unset.
[[nodiscard]] std::string readEnvUtf8(const char* name) {
    if (!name || !*name) {
        return {};
    }
#if defined(_WIN32)
    const std::wstring wname = widen(name);
    if (const wchar_t* val = _wgetenv(wname.c_str()); val && *val) {
        return narrow(val);
    }
#else
    if (const char* val = std::getenv(name); val && *val) {
        return std::string(val);
    }
#endif
    return {};
}

/// Split an optional space-separated flag string (e.g. OPENOSV_NVENC_EXTRA)
/// into individual argv tokens, honouring simple single/double quotes.
void appendSplitArgs(const std::string& raw, std::vector<std::string>& out) {
    std::string cur;
    bool inToken = false;
    char quote = '\0';
    for (const char ch : raw) {
        if (quote != '\0') {
            if (ch == quote) {
                quote = '\0';
            } else {
                cur.push_back(ch);
            }
            continue;
        }
        if (ch == '"' || ch == '\'') {
            quote = ch;
            inToken = true;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (inToken) {
                out.push_back(std::move(cur));
                cur.clear();
                inToken = false;
            }
            continue;
        }
        cur.push_back(ch);
        inToken = true;
    }
    if (inToken) {
        out.push_back(std::move(cur));
    }
}

/// Trim ASCII whitespace from both ends of a string.
[[nodiscard]] std::string trimAscii(const std::string& s) {
    const std::size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

/// Parse an adapter/GPU index string (e.g. "0", "1", or "" / "auto").
/// Returns nullopt if empty, "auto", or invalid; when non-empty and invalid,
/// `*invalid` is set to true so open() can refuse it.
[[nodiscard]] std::optional<int> parseAmfAdapter(const std::string& raw, bool* invalid = nullptr) {
    if (invalid) {
        *invalid = false;
    }
    const std::string trimmed = trimAscii(raw);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    std::string lower = trimmed;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower == "auto") {
        return std::nullopt;
    }
    if (trimmed.size() > 6 || !std::all_of(trimmed.begin(), trimmed.end(),
                                           [](unsigned char c) { return c >= '0' && c <= '9'; })) {
        if (invalid) {
            *invalid = true;
        }
        return std::nullopt;
    }
    try {
        const int idx = std::stoi(trimmed);
        if (idx >= 0) {
            return idx;
        }
    } catch (...) {
    }
    if (invalid) {
        *invalid = true;
    }
    return std::nullopt;
}

#if defined(_WIN32)
/// One graphics adapter as DXGI numbers it - the numbering ffmpeg's d3d11va
/// device, and so --encoder-gpu for AMF and QSV, uses.
struct DxgiAdapter {
    int index = 0;
    unsigned vendor = 0;
    SIZE_T vram = 0;
    bool software = false;
    std::string name;
};
constexpr unsigned kVendorAmd = 0x1002u;
constexpr unsigned kVendorIntel = 0x8086u;

/// Every DXGI adapter (via dynamically loaded dxgi.dll); empty when DXGI
/// cannot be asked.
[[nodiscard]] std::vector<DxgiAdapter> listDxgiAdapters() {
    std::vector<DxgiAdapter> out;
    using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    HMODULE dxgi = ::LoadLibraryW(L"dxgi.dll");
    if (!dxgi) {
        return out;
    }
    auto createFactory = reinterpret_cast<CreateFactoryFn>(::GetProcAddress(dxgi, "CreateDXGIFactory1"));
    IDXGIFactory1* factory = nullptr;
    if (!createFactory || FAILED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) ||
        !factory) {
        ::FreeLibrary(dxgi);
        return out;
    }
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &adapter)) || !adapter) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            out.push_back({static_cast<int>(i), desc.VendorId, desc.DedicatedVideoMemory,
                           (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0, narrow(desc.Description)});
        }
        adapter->Release();
    }
    factory->Release();
    ::FreeLibrary(dxgi);
    return out;
}

/// The index of the AMD adapter with the largest DedicatedVideoMemory when
/// multiple adapters exist so hybrid laptops (e.g. iGPU adapter 0 + discrete
/// RX 6700S adapter 1) automatically encode on the discrete Radeon GPU
/// instead of the iGPU.
struct AmfAutoAdapter {
    int index = -1;
    std::string name;
};

[[nodiscard]] std::optional<AmfAutoAdapter> detectBestAmdAdapter() {
    int hwAdapterCount = 0;
    const std::vector<DxgiAdapter> adapters = listDxgiAdapters();
    const DxgiAdapter* best = nullptr;
    for (const DxgiAdapter& a : adapters) {
        if (a.software) {
            continue;
        }
        ++hwAdapterCount;
        if (a.vendor == kVendorAmd && (best == nullptr || a.vram > best->vram)) {
            best = &a;
        }
    }
    // Only inject -init_hw_device automatically when the best AMD adapter is
    // not already adapter 0 (single-GPU AMD machines already use adapter 0).
    if (best != nullptr && best->index > 0 && hwAdapterCount > 1) {
        return AmfAutoAdapter{best->index, best->name};
    }
    return std::nullopt;
}

/// Why `codec` (AMF or QSV) cannot run on adapter `index`, or empty when it
/// can.  ffmpeg does not complain about an adapter that does not exist: it
/// quietly encodes on the default one, so this has to be asked first.
[[nodiscard]] std::string adapterProblem(const std::string& codec, int index) {
    const std::vector<DxgiAdapter> adapters = listDxgiAdapters();
    if (adapters.empty()) {
        return {};  // DXGI gave no answer: nothing to judge by
    }
    const bool amf = codec.find("amf") != std::string::npos;
    const DxgiAdapter* chosen = nullptr;
    std::string known;
    for (const DxgiAdapter& a : adapters) {
        if (a.software) {
            continue;
        }
        known += (known.empty() ? "" : ", ") + std::to_string(a.index) + " = " + a.name;
        if (a.index == index) {
            chosen = &a;
        }
    }
    const std::string list = known.empty() ? std::string(" (this computer has none)") : " (GPUs here: " + known + ")";
    if (chosen == nullptr) {
        return "there is no GPU " + std::to_string(index) + " on this computer" + list;
    }
    if (chosen->vendor != (amf ? kVendorAmd : kVendorIntel)) {
        return "GPU " + std::to_string(index) + " (" + chosen->name + ") cannot run " + codec + ", which needs an " +
               (amf ? "AMD" : "Intel") + " GPU" + list;
    }
    return {};
}
#endif

std::vector<std::string> buildFfmpegArgsImpl(const FfmpegPipeOptions& o, const std::string& codec,
                                             const std::filesystem::path& out) {
    const bool isNvenc = codec.find("nvenc") != std::string::npos;
    const bool isAmf = codec.find("amf") != std::string::npos;
    const bool isQsv = codec.find("qsv") != std::string::npos;

    std::vector<std::string> a;
    a.push_back("-hide_banner");
    a.push_back("-loglevel");
    a.push_back("error");
    a.push_back("-y");
#if defined(_WIN32)
    // Optional Windows DXGI / D3D11 adapter selector for AMF / QSV on hybrid laptops:
    // explicit --encoder-gpu wins, then OPENOSV_AMF_ADAPTER, then automatic selection
    // of the highest-VRAM AMD adapter when it is not adapter 0 (e.g. iGPU=0, RX 6700S=1).
    if (isAmf || isQsv) {
        std::optional<int> adapter = parseAmfAdapter(o.encoderGpu);
        if (isAmf && !adapter.has_value()) {
            adapter = parseAmfAdapter(readEnvUtf8("OPENOSV_AMF_ADAPTER"));
        }
        if (isAmf && !adapter.has_value()) {
            if (const auto best = detectBestAmdAdapter(); best.has_value()) {
                adapter = best->index;
            }
        }
        if (adapter.has_value()) {
            a.push_back("-init_hw_device");
            a.push_back("d3d11va=dx11:" + std::to_string(*adapter));
            if (isAmf) {
                a.push_back("-init_hw_device");
                a.push_back("amf=amf@dx11");
                a.push_back("-filter_hw_device");
                a.push_back("amf");
            } else {
                a.push_back("-init_hw_device");
                a.push_back("qsv=qsv@dx11");
                a.push_back("-filter_hw_device");
                a.push_back("qsv");
            }
        }
    }
#else
    (void)isQsv;
#endif
    // Input 0: raw frames on stdin.
    const std::string inputFmt = o.inputPixFmt.empty() ? std::string("rgb48le") : o.inputPixFmt;
    const bool isP010Input = (inputFmt == "p010le");
    a.push_back("-f");
    a.push_back("rawvideo");
    a.push_back("-pix_fmt");
    a.push_back(inputFmt);
    a.push_back("-s");
    a.push_back(std::to_string(o.width) + "x" + std::to_string(o.height));
    a.push_back("-r");
    {
        std::ostringstream fps;
        fps.precision(6);
        fps << std::fixed << o.fps;
        a.push_back(fps.str());
    }
    a.push_back("-i");
    a.push_back("-");
    // Input 1: audio source (optional).
    const bool audio = !o.audioSource.empty();
    if (audio) {
        // Where the copy starts: the moment of the first rendered frame.  An
        // input-side seek (before this input's -i, after the stdin one) moves
        // the audio input alone and rebases its timestamps to 0, so it lines
        // up with the first piped frame.  No seek at 0, so a render from the
        // clip's start keeps its exact command line.  A value that is not a
        // time is copied from the start (open() has logged it).
        const std::int64_t seekUs = audioSeekMicroseconds(o.audioStartSeconds);
        if (seekUs > 0) {
            a.push_back("-ss");
            a.push_back(seekArgument(seekUs));
        }
        a.push_back("-i");
        // Encode the audio source path as UTF-8 so `widen()` reconstructs the
        // exact UTF-16 path on Windows even when it contains non-ASCII characters.
        a.push_back(pathToUtf8(o.audioSource));
        a.push_back("-map");
        a.push_back("0:v:0");
        a.push_back("-map");
        a.push_back("1:a:0?");
        a.push_back("-c:a");
        a.push_back("copy");
        a.push_back("-shortest");
    }
    a.push_back("-c:v");
    a.push_back(codec);
    a.push_back("-pix_fmt");
    // Hardware HEVC encoders (AMF / NVENC / QSV) ingest p010le natively with
    // zero CPU swscale conversion; software libx265 expects yuv420p10le.
    a.push_back((isP010Input && (isAmf || isNvenc || isQsv)) ? std::string("p010le") : o.pixFmt);
    // Quality knobs differ per encoder family.
    if (isNvenc) {
        a.push_back("-preset");
        a.push_back("p7");
        a.push_back("-rc");
        a.push_back("vbr");
        a.push_back("-cq");
        a.push_back(std::to_string(o.crf));
        a.push_back("-b:v");
        a.push_back("0");
        a.push_back("-profile:v");
        a.push_back("main10");
        a.push_back("-tune");
        a.push_back("hq");
        a.push_back("-multipass");
        a.push_back("fullres");
        a.push_back("-rc-lookahead");
        a.push_back("32");
        a.push_back("-spatial-aq");
        a.push_back("1");
        a.push_back("-aq-strength");
        a.push_back("8");
        // NVIDIA NVENC HEVC UHQ requires 4 B-frames (rejects -bf 0..3 with
        // invalid param (8)).
        bool nvencUhq = false;
        if (const std::string envExtra = readEnvUtf8("OPENOSV_NVENC_EXTRA"); !envExtra.empty()) {
            std::vector<std::string> envTokens;
            appendSplitArgs(envExtra, envTokens);
            for (std::size_t i = 0; i + 1 < envTokens.size(); ++i) {
                if (envTokens[i] == "-tune" && envTokens[i + 1] == "uhq") {
                    nvencUhq = true;
                }
            }
        }
        a.push_back("-g");
        a.push_back("100");
        a.push_back("-bf");
        a.push_back(nvencUhq ? "4" : "2");
        if (const auto gpuIdx = parseAmfAdapter(o.encoderGpu); gpuIdx.has_value()) {
            a.push_back("-gpu");
            a.push_back(std::to_string(*gpuIdx));
        }
    } else if (isAmf) {
        // AMD AMF encoders (hevc_amf, h264_amf, av1_amf) do not accept -crf and
        // silently fall back to a low default bitrate (~25 Mbps at 8K) unless
        // Constant QP rate control (-rc cqp) with explicit I/P quantizers is set.
        // If OPENOSV_AMF_EXTRA explicitly selects another rate control (-rc),
        // let it own rate-control options without leaving conflicting -qp_i/-qp_p.
        std::vector<std::string> envTokens;
        if (const std::string envExtra = readEnvUtf8("OPENOSV_AMF_EXTRA"); !envExtra.empty()) {
            appendSplitArgs(envExtra, envTokens);
        }
        const bool envSetsRc = std::find(envTokens.begin(), envTokens.end(), "-rc") != envTokens.end();
        if (!envSetsRc) {
            const std::string qp = std::to_string(std::clamp(o.crf, 0, 51));
            a.push_back("-rc");
            a.push_back("cqp");
            a.push_back("-qp_i");
            a.push_back(qp);
            a.push_back("-qp_p");
            a.push_back(qp);
        }
    } else if (isQsv) {
        // Intel QSV HEVC uses -global_quality (ICQ) rather than -crf.
        // If OPENOSV_QSV_EXTRA specifies its own rate control (-q, -b:v, or
        // -global_quality) or -preset, let it own those without conflicts.
        std::vector<std::string> envTokens;
        if (const std::string envExtra = readEnvUtf8("OPENOSV_QSV_EXTRA"); !envExtra.empty()) {
            appendSplitArgs(envExtra, envTokens);
        }
        const auto hasToken = [&](std::string_view flag) {
            return std::find(envTokens.begin(), envTokens.end(), flag) != envTokens.end();
        };
        if (!hasToken("-preset")) {
            a.push_back("-preset");
            a.push_back("slow");
        }
        if (!hasToken("-profile:v") && !hasToken("-profile")) {
            a.push_back("-profile:v");
            a.push_back("main10");
        }
        if (!hasToken("-global_quality") && !hasToken("-q") && !hasToken("-q:v") && !hasToken("-b:v")) {
            a.push_back("-global_quality");
            a.push_back(std::to_string(std::clamp(o.crf, 1, 51)));
        }
    } else if (codec == "libx265") {
        std::vector<std::string> envTokens;
        if (const std::string envExtra = readEnvUtf8("OPENOSV_X265_EXTRA"); !envExtra.empty()) {
            appendSplitArgs(envExtra, envTokens);
        }
        const auto hasToken = [&](std::string_view flag) {
            return std::find(envTokens.begin(), envTokens.end(), flag) != envTokens.end();
        };
        if (!hasToken("-crf") && !hasToken("-qp") && !hasToken("-b:v")) {
            a.push_back("-crf");
            a.push_back(std::to_string(o.crf));
        }
        if (!hasToken("-preset")) {
            a.push_back("-preset");
            a.push_back("medium");
        }
        std::string params = "profile=main10";
        if (o.transfer == PipeTransfer::HLG) {
            params += ":colorprim=bt2020:transfer=arib-std-b67:colormatrix=bt2020nc";
        } else if (o.transfer == PipeTransfer::PQ) {
            params += ":colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc";
        }
        // Merge any user -x265-params from OPENOSV_X265_EXTRA so profile=main10
        // and BT.2020/HLG/PQ VUI signalling are always preserved.
        for (std::size_t i = 0; i + 1 < envTokens.size(); ++i) {
            if (envTokens[i] == "-x265-params" && !envTokens[i + 1].empty()) {
                params.push_back(':');
                params.append(envTokens[i + 1]);
                ++i;
            }
        }
        a.push_back("-x265-params");
        a.push_back(params);
    } else {
        a.push_back("-crf");
        a.push_back(std::to_string(o.crf));
    }
    // Colour signalling.  Some ffmpeg builds ignore -color_primaries /
    // -color_trc as plain output options, so the setparams filter stamps the
    // frames as well; both together give a correct VUI and colr box.
    const std::string rangePrefix = isP010Input ? "range=tv:" : "";
    if (o.transfer == PipeTransfer::Rec709) {
        a.push_back("-vf");
        a.push_back("setparams=" + rangePrefix + "color_primaries=bt709:color_trc=bt709:colorspace=bt709");
    } else {
        a.push_back("-vf");
        a.push_back("setparams=" + rangePrefix + "color_primaries=bt2020:color_trc=" +
                    (o.transfer == PipeTransfer::HLG ? "arib-std-b67" : "smpte2084") + ":colorspace=bt2020nc");
    }
    if (o.transfer == PipeTransfer::Rec709) {
        a.push_back("-color_primaries");
        a.push_back("bt709");
        a.push_back("-color_trc");
        a.push_back("bt709");
        a.push_back("-colorspace");
        a.push_back("bt709");
    } else {
        a.push_back("-color_primaries");
        a.push_back("bt2020");
        a.push_back("-color_trc");
        a.push_back(o.transfer == PipeTransfer::HLG ? "arib-std-b67" : "smpte2084");
        a.push_back("-colorspace");
        a.push_back("bt2020nc");
    }
    a.push_back("-color_range");
    a.push_back("tv");
    a.push_back("-movflags");
    a.push_back(o.faststart ? "+write_colr+faststart" : "+write_colr");
    a.push_back("-tag:v");
    a.push_back("hvc1");
    for (const std::string& extra : o.extraArgs) {
        a.push_back(extra);
    }
    if (isNvenc) {
        // Optional runtime override (e.g. "-multipass qres -rc-lookahead 16"):
        // appended last before the output path so ffmpeg applies it over the
        // defaults above without requiring a recompile.
        if (const std::string envExtra = readEnvUtf8("OPENOSV_NVENC_EXTRA"); !envExtra.empty()) {
            appendSplitArgs(envExtra, a);
        }
        // Apply caller-computed VRAM lookahead guard after OPENOSV_NVENC_EXTRA
        // so pipe-fallback NVENC respects the same 8-12 GB VRAM cap as Direct NVENC.
        if (o.nvencLookaheadCap.has_value() && *o.nvencLookaheadCap >= 0) {
            a.push_back("-rc-lookahead");
            a.push_back(std::to_string(*o.nvencLookaheadCap));
        }
    } else if (isAmf) {
        // Optional runtime override for AMF (e.g. "-quality quality -vbaq true -g 60 -bf 0"):
        // parsed cleanly into argv tokens with no shell/cmd.exe expansion.
        if (const std::string envExtra = readEnvUtf8("OPENOSV_AMF_EXTRA"); !envExtra.empty()) {
            appendSplitArgs(envExtra, a);
        }
    } else if (isQsv) {
        if (const std::string envExtra = readEnvUtf8("OPENOSV_QSV_EXTRA"); !envExtra.empty()) {
            appendSplitArgs(envExtra, a);
        }
    } else if (codec == "libx265") {
        if (const std::string envExtra = readEnvUtf8("OPENOSV_X265_EXTRA"); !envExtra.empty()) {
            std::vector<std::string> envTokens;
            appendSplitArgs(envExtra, envTokens);
            // -x265-params pairs were already merged into the HDR -x265-params above.
            for (std::size_t i = 0; i < envTokens.size(); ++i) {
                if (envTokens[i] == "-x265-params") {
                    if (i + 1 < envTokens.size()) {
                        ++i;
                    }
                    continue;
                }
                a.push_back(envTokens[i]);
            }
        }
    }
    // Encode the output path as UTF-8 so non-ASCII filenames survive `widen()`.
    a.push_back(pathToUtf8(out));
    return a;
}

}  // namespace

/// Build the ffmpeg argument vector for the given codec (see the header).
std::vector<std::string> buildFfmpegArgs(const FfmpegPipeOptions& o, const std::string& codec,
                                         const std::filesystem::path& out) {
    return buildFfmpegArgsImpl(o, codec, out);
}

struct FfmpegPipeWriter::Impl {
    std::string commandLine;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t frames = 0;
    std::vector<std::uint8_t> rowBuffer;
    bool closed = false;
#if defined(_WIN32)
    HANDLE process = nullptr;
    HANDLE stdinWrite = nullptr;
#else
    pid_t process = -1;   ///< The ffmpeg child, -1 when there is none.
    int stdinWrite = -1;  ///< Our end of its stdin pipe, -1 when closed.
#endif

    std::string codec;  ///< The encoder asked for, for the messages.

    /// The end of a message about an ffmpeg that quit.  ffmpeg has printed the
    /// real reason itself; this names the encoder and the usual way out.
    [[nodiscard]] std::string encoderHint() const {
        return " (encoder " + codec + "). If this computer cannot use that encoder, choose another one; "
               "OpenOSV does not switch encoders by itself";
    }

    /// True while the pipe into the child is open.
    [[nodiscard]] bool pipeOpen() const noexcept {
#if defined(_WIN32)
        return stdinWrite != nullptr;
#else
        return stdinWrite >= 0;
#endif
    }

    ~Impl() { terminate(); }

    void terminate() noexcept {
#if defined(_WIN32)
        if (stdinWrite) {
            CloseHandle(stdinWrite);
            stdinWrite = nullptr;
        }
        if (process) {
            // Give ffmpeg a moment to finish on its own before killing it.
            if (WaitForSingleObject(process, 2000) != WAIT_OBJECT_0) {
                TerminateProcess(process, 1);
            }
            CloseHandle(process);
            process = nullptr;
        }
#else
        if (stdinWrite >= 0) {
            ::close(stdinWrite);
            stdinWrite = -1;
        }
        if (process > 0) {
            // The same grace period as on Windows, then SIGKILL - and reap it
            // either way so no zombie is left behind.
            int status = 0;
            if (!waitForExit(process, 2000, &status)) {
                ::kill(process, SIGKILL);
                (void)waitForExit(process, 2000, &status);
            }
            process = -1;
        }
#endif
    }

    /// Start the process with `args`; returns false when it could not be
    /// created or died within `probeMs` milliseconds (bad codec etc.).
    bool start(const std::filesystem::path& exe, const std::vector<std::string>& args, unsigned probeMs,
               std::string* error) {
#if defined(_WIN32)
        std::wstring cmd = quoteArg(exe.wstring());
        for (const std::string& arg : args) {
            cmd.push_back(L' ');
            cmd.append(quoteArg(widen(arg)));
        }
        commandLine = narrow(cmd);

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE readEnd = nullptr;
        HANDLE writeEnd = nullptr;
        // Larger pipe buffer (16 MiB) reduces write stalls on 8K rgb48le frames (~177 MiB/frame).
        if (!CreatePipe(&readEnd, &writeEnd, &sa, 16u << 20)) {
            if (error) {
                *error = "CreatePipe failed";
            }
            return false;
        }
        // Our write end must not be inherited by the child.
        SetHandleInformation(writeEnd, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = readEnd;
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> mutableCmd(cmd.begin(), cmd.end());
        mutableCmd.push_back(L'\0');
        const BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                       nullptr, &si, &pi);
        CloseHandle(readEnd);  // child holds its own copy now
        if (!ok) {
            CloseHandle(writeEnd);
            if (error) {
                *error = "CreateProcess failed (" + std::to_string(GetLastError()) + ")";
            }
            return false;
        }
        CloseHandle(pi.hThread);
        process = pi.hProcess;
        stdinWrite = writeEnd;

        // Probe: a bad codec makes ffmpeg exit almost immediately.
        if (WaitForSingleObject(process, probeMs) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(process, &code);
            CloseHandle(stdinWrite);
            stdinWrite = nullptr;
            CloseHandle(process);
            process = nullptr;
            if (error) {
                *error = "ffmpeg exited early with code " + std::to_string(code) + encoderHint();
            }
            return false;
        }
        return true;
#else
        // argv: the executable, then every argument verbatim (no shell).
        commandLine = shellQuote(exe.string());
        std::vector<std::string> storage;
        storage.reserve(args.size() + 1);
        storage.push_back(exe.string());
        for (const std::string& arg : args) {
            storage.push_back(arg);
            commandLine.push_back(' ');
            commandLine.append(shellQuote(arg));
        }
        std::vector<char*> argv;
        argv.reserve(storage.size() + 1);
        for (std::string& a : storage) {
            argv.push_back(a.data());
        }
        argv.push_back(nullptr);

        int fds[2] = {-1, -1};
        if (::pipe(fds) != 0) {
            if (error) {
                *error = std::string("pipe failed: ") + std::strerror(errno);
            }
            return false;
        }
        // Our write end must not leak into the child (or into any other child
        // the process starts later); the read end becomes the child's stdin.
        (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
#if defined(F_SETNOSIGPIPE)
        // macOS: a write into a pipe whose reader died fails with EPIPE
        // instead of raising SIGPIPE, which would kill the whole process.
        (void)::fcntl(fds[1], F_SETNOSIGPIPE, 1);
#endif

        posix_spawn_file_actions_t actions;
        if (::posix_spawn_file_actions_init(&actions) != 0) {
            ::close(fds[0]);
            ::close(fds[1]);
            if (error) {
                *error = "posix_spawn_file_actions_init failed";
            }
            return false;
        }
        (void)::posix_spawn_file_actions_adddup2(&actions, fds[0], STDIN_FILENO);
        (void)::posix_spawn_file_actions_addclose(&actions, fds[0]);
        (void)::posix_spawn_file_actions_addclose(&actions, fds[1]);

        // posix_spawnp searches PATH for a bare "ffmpeg", like CreateProcessW.
        pid_t pid = -1;
        const int rc = ::posix_spawnp(&pid, storage.front().c_str(), &actions, nullptr, argv.data(), environ);
        ::posix_spawn_file_actions_destroy(&actions);
        ::close(fds[0]);  // the child holds its own copy now
        if (rc != 0) {
            ::close(fds[1]);
            if (error) {
                *error = std::string("posix_spawnp failed: ") + std::strerror(rc);
            }
            return false;
        }
        process = pid;
        stdinWrite = fds[1];

        // Probe: a bad codec makes ffmpeg exit almost immediately.
        int status = 0;
        if (waitForExit(process, probeMs, &status)) {
            ::close(stdinWrite);
            stdinWrite = -1;
            process = -1;
            if (error) {
                *error = "ffmpeg exited early with code " + std::to_string(exitCodeOf(status)) + encoderHint();
            }
            return false;
        }
        return true;
#endif
    }

    bool writeAll(const std::uint8_t* data, std::size_t bytes) noexcept {
#if defined(_WIN32)
        while (bytes > 0) {
            DWORD written = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(bytes, 4u << 20));
            if (!WriteFile(stdinWrite, data, chunk, &written, nullptr) || written == 0) {
                return false;
            }
            data += written;
            bytes -= written;
        }
        return true;
#else
        if (stdinWrite < 0 || (!data && bytes > 0)) {
            return false;
        }
#if !defined(F_SETNOSIGPIPE)
        // No per-descriptor opt-out on this system: block SIGPIPE on this
        // thread while writing and swallow the one a failed write raised, so
        // a dead encoder is a failed write instead of a killed process.
        sigset_t pipeSet;
        sigset_t previous;
        sigemptyset(&pipeSet);
        sigaddset(&pipeSet, SIGPIPE);
        const bool masked = ::pthread_sigmask(SIG_BLOCK, &pipeSet, &previous) == 0;
#endif
        bool ok = true;
        while (bytes > 0) {
            const std::size_t chunk = std::min<std::size_t>(bytes, 1u << 20);
            const ssize_t written = ::write(stdinWrite, data, chunk);
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written <= 0) {
                ok = false;
                break;
            }
            data += written;
            bytes -= static_cast<std::size_t>(written);
        }
#if !defined(F_SETNOSIGPIPE)
        if (masked) {
            if (!ok && errno == EPIPE) {
                const timespec zero{0, 0};
                (void)::sigtimedwait(&pipeSet, nullptr, &zero);
            }
            (void)::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
        }
#endif
        return ok;
#endif
    }
};

FfmpegPipeWriter::FfmpegPipeWriter() : m_impl(std::make_unique<Impl>()) {}
FfmpegPipeWriter::~FfmpegPipeWriter() = default;
FfmpegPipeWriter::FfmpegPipeWriter(FfmpegPipeWriter&&) noexcept = default;
FfmpegPipeWriter& FfmpegPipeWriter::operator=(FfmpegPipeWriter&&) noexcept = default;

std::filesystem::path FfmpegPipeWriter::resolveExecutable(const std::filesystem::path& preferred) {
    if (!preferred.empty()) {
        return preferred;
    }
#if defined(_WIN32)
    // Read the wide environment variable on Windows so non-ASCII paths are preserved.
    if (const wchar_t* wenv = _wgetenv(L"OSV_FFMPEG_EXE")) {
        if (*wenv) {
            return std::filesystem::path(wenv);
        }
    }
#else
    if (const char* env = std::getenv("OSV_FFMPEG_EXE")) {
        if (*env) {
            return std::filesystem::path(env);
        }
    }
#endif
#if defined(_WIN32)
    wchar_t found[MAX_PATH] = {};
    if (SearchPathW(nullptr, L"ffmpeg", L".exe", MAX_PATH, found, nullptr) > 0) {
        return std::filesystem::path(found);
    }
#else
    if (std::filesystem::path found = searchPath("ffmpeg"); !found.empty()) {
        return found;
    }
#endif
    return std::filesystem::path("ffmpeg");
}

Result<FfmpegPipeWriter> FfmpegPipeWriter::open(const FfmpegPipeOptions& options, const std::filesystem::path& out) {
    if (options.width == 0 || options.height == 0 || options.fps <= 0.0) {
        return Error{ErrorCode::InvalidArgument, "FfmpegPipeWriter: invalid size or fps"};
    }
    // An audio start that is not a time (NaN, infinite, negative) must not
    // reach the command line: buildFfmpegArgs copies from the start instead,
    // and this is the one place that says so.
    if (!options.audioSource.empty() && audioSeekMicroseconds(options.audioStartSeconds) < 0) {
        log::warn("ffmpeg: audio start {} s is not a usable time; copying the audio from the start of the file",
                  options.audioStartSeconds);
    }
    const std::filesystem::path exe = resolveExecutable(options.ffmpegExe);
    FfmpegPipeWriter w;
    w.m_impl->width = options.width;
    w.m_impl->height = options.height;
    w.m_impl->codec = options.codec;
    std::string error;
    {
        bool invalidEncoderGpu = false;
        const auto parsedCliGpu = parseAmfAdapter(options.encoderGpu, &invalidEncoderGpu);
        if (invalidEncoderGpu) {
            return Error{ErrorCode::InvalidArgument, "encoder GPU '" + options.encoderGpu +
                                                         "' is not a GPU number (use 0, 1, ... or auto)"};
        }
        if (parsedCliGpu.has_value()) {
            if (options.codec.find("nvenc") != std::string::npos) {
                log::info("ffmpeg: using explicit NVIDIA NVENC GPU {}", *parsedCliGpu);
            }
        }
    }
#if defined(_WIN32)
    if (options.codec.find("amf") != std::string::npos || options.codec.find("qsv") != std::string::npos) {
        const auto parsedCli = parseAmfAdapter(options.encoderGpu);
        if (parsedCli.has_value()) {
            if (const std::string why = adapterProblem(options.codec, *parsedCli); !why.empty()) {
                return Error{ErrorCode::InvalidArgument, "encoder GPU: " + why};
            }
            log::info("ffmpeg: using explicit {} DXGI adapter {}", options.codec, *parsedCli);
        } else if (options.codec.find("amf") != std::string::npos) {
            const std::string rawAdapter = readEnvUtf8("OPENOSV_AMF_ADAPTER");
            bool invalidAdapter = false;
            const auto parsedAdapter = parseAmfAdapter(rawAdapter, &invalidAdapter);
            if (invalidAdapter) {
                return Error{ErrorCode::InvalidArgument,
                             "OPENOSV_AMF_ADAPTER '" + rawAdapter + "' is not a GPU number (use 0, 1, ... or auto)"};
            }
            if (parsedAdapter.has_value()) {
                if (const std::string why = adapterProblem(options.codec, *parsedAdapter); !why.empty()) {
                    return Error{ErrorCode::InvalidArgument, "OPENOSV_AMF_ADAPTER: " + why};
                }
                log::info("ffmpeg: using OPENOSV_AMF_ADAPTER={}", *parsedAdapter);
            } else if (const auto best = detectBestAmdAdapter(); best.has_value()) {
                log::info("ffmpeg: auto-selecting discrete AMD AMF adapter {} ({})", best->index, best->name);
            }
        }
    }
#endif
    // One attempt, with the encoder and GPU that were asked for.  Never another
    // one: a render that quietly moved to a slower encoder or the wrong GPU
    // could run for hours before anybody noticed, so it stops and says why.
    const auto args = buildFfmpegArgsImpl(options, options.codec, out);
    if (w.m_impl->start(exe, args, 1500, &error)) {
        log::info("ffmpeg: {}", w.m_impl->commandLine);
        return w;
    }
    return Error{ErrorCode::Io, "cannot start ffmpeg (" + pathToUtf8(exe) + "): " + error};
}

Status FfmpegPipeWriter::writeFrame(const render::ImageRGBAf& image) {
    Impl& impl = *m_impl;
    if (!impl.pipeOpen()) {
        return failStatus(ErrorCode::Io, "ffmpeg pipe is not open");
    }
    if (!image.valid()) {
        return failStatus(ErrorCode::InvalidArgument, "writeFrame: invalid image");
    }
    // Convert in 64-row batches (~2.9 MiB at 8K) into rgb48le (3 x uint16 little endian)
    // to cut WriteFile/write syscalls by 60x compared to one-row writes.
    constexpr std::uint32_t kBatchRows = 64u;
    const std::size_t rowBytes = static_cast<std::size_t>(image.w) * 3u * 2u;
    const std::uint32_t batchCap = std::min<std::uint32_t>(kBatchRows, image.h);
    impl.rowBuffer.resize(rowBytes * batchCap);
    for (std::uint32_t y0 = 0; y0 < image.h; y0 += batchCap) {
        const std::uint32_t rows = std::min<std::uint32_t>(batchCap, image.h - y0);
        for (std::uint32_t r = 0; r < rows; ++r) {
            const float* src = image.row(y0 + r);
            std::uint8_t* dstRow = impl.rowBuffer.data() + static_cast<std::size_t>(r) * rowBytes;
#if defined(_WIN32) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
            auto* dst16 = reinterpret_cast<std::uint16_t*>(dstRow);
            for (std::uint32_t x = 0; x < image.w; ++x) {
                const float* p = src + static_cast<std::size_t>(x) * 4u;
                std::uint16_t* o = dst16 + static_cast<std::size_t>(x) * 3u;
                for (int c = 0; c < 3; ++c) {
                    const float v = p[c];
                    std::uint32_t q = 0;
                    if (v > 0.0f) {
                        q = v >= 1.0f ? 65535u : static_cast<std::uint32_t>(v * 65535.0f + 0.5f);
                    }
                    o[c] = static_cast<std::uint16_t>(q);
                }
            }
#else
            for (std::uint32_t x = 0; x < image.w; ++x) {
                for (int c = 0; c < 3; ++c) {
                    const float v = src[x * 4 + c];
                    std::uint32_t q = 0;
                    if (v > 0.0f) {
                        q = v >= 1.0f ? 65535u : static_cast<std::uint32_t>(v * 65535.0f + 0.5f);
                    }
                    dstRow[(x * 3 + c) * 2] = static_cast<std::uint8_t>(q & 0xFF);
                    dstRow[(x * 3 + c) * 2 + 1] = static_cast<std::uint8_t>(q >> 8);
                }
            }
#endif
        }
        if (!impl.writeAll(impl.rowBuffer.data(), rowBytes * rows)) {
            return failStatus(ErrorCode::Io, "ffmpeg stopped taking frames (encoder " + impl.codec + ")");
        }
    }
    ++impl.frames;
    return okStatus();
}

Status FfmpegPipeWriter::writeFrameRgb48(const std::uint8_t* data, std::size_t bytes) {
    Impl& impl = *m_impl;
    if (!impl.pipeOpen()) {
        return failStatus(ErrorCode::Io, "ffmpeg pipe is not open");
    }
    const std::size_t expected = static_cast<std::size_t>(impl.width) * static_cast<std::size_t>(impl.height) * 6u;
    if (!data || bytes != expected) {
        return failStatus(ErrorCode::InvalidArgument, "writeFrameRgb48: buffer size mismatch");
    }
    if (!impl.writeAll(data, bytes)) {
        return failStatus(ErrorCode::Io, "ffmpeg stopped taking frames (encoder " + impl.codec + ")");
    }
    ++impl.frames;
    return okStatus();
}

Status FfmpegPipeWriter::writeFrameP010(const std::uint8_t* data, std::size_t bytes) {
    Impl& impl = *m_impl;
    if (!impl.pipeOpen()) {
        return failStatus(ErrorCode::Io, "ffmpeg pipe is not open");
    }
    if ((impl.width & 1u) != 0u || (impl.height & 1u) != 0u) {
        return failStatus(ErrorCode::InvalidArgument, "writeFrameP010: p010le requires even width and height");
    }
    const std::size_t expected = static_cast<std::size_t>(impl.width) * static_cast<std::size_t>(impl.height) * 3u;
    if (!data || bytes != expected) {
        return failStatus(ErrorCode::InvalidArgument, "writeFrameP010: buffer size mismatch");
    }
    if (!impl.writeAll(data, bytes)) {
        return failStatus(ErrorCode::Io, "ffmpeg stopped taking frames (encoder " + impl.codec + ")");
    }
    ++impl.frames;
    return okStatus();
}

Status FfmpegPipeWriter::close() {
    Impl& impl = *m_impl;
    if (impl.closed) {
        return okStatus();
    }
    impl.closed = true;
#if defined(_WIN32)
    if (impl.stdinWrite) {
        CloseHandle(impl.stdinWrite);
        impl.stdinWrite = nullptr;
    }
    if (impl.process) {
        WaitForSingleObject(impl.process, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(impl.process, &code);
        CloseHandle(impl.process);
        impl.process = nullptr;
        if (code != 0) {
            return failStatus(ErrorCode::Io, "ffmpeg exited with code " + std::to_string(code) + impl.encoderHint());
        }
    }
#else
    if (impl.stdinWrite >= 0) {
        ::close(impl.stdinWrite);
        impl.stdinWrite = -1;
    }
    if (impl.process > 0) {
        // A blocking wait, as WaitForSingleObject(INFINITE) above: the encoder
        // is flushing its last frames and writing the moov atom.
        int status = 0;
        pid_t r = -1;
        do {
            r = ::waitpid(impl.process, &status, 0);
        } while (r < 0 && errno == EINTR);
        impl.process = -1;
        const int code = r < 0 ? 0 : exitCodeOf(status);
        if (code != 0) {
            return failStatus(ErrorCode::Io, "ffmpeg exited with code " + std::to_string(code) + impl.encoderHint());
        }
    }
#endif
    return okStatus();
}

const std::string& FfmpegPipeWriter::commandLine() const noexcept { return m_impl->commandLine; }

std::uint64_t FfmpegPipeWriter::framesWritten() const noexcept { return m_impl->frames; }

}  // namespace osv::io
