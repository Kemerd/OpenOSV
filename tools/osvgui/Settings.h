// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Settings.h - everything OpenOSV Studio remembers between runs: the render
// options (each one an `osvtool render` option, see CommandBuilder.h), the
// destination, the window, and the last command line it built.
//
// Stored as JSON in the per-user settings folder:
//   Windows  %APPDATA%\OpenOSV\osvgui.json
//   macOS    ~/Library/Application Support/OpenOSV/osvgui.json
//   other    $XDG_CONFIG_HOME/openosv/osvgui.json (or ~/.config/...)
// OPENOSV_GUI_SETTINGS names another file (tests, portable setups).
//
// Reading is forgiving - a missing key keeps its default, a value that is
// not one of the known choices is replaced by the default, numbers are
// clamped - so a hand-edited or older file can never put the UI into a
// state osvtool would reject.  Writing is atomic (a sibling file renamed
// over the old one), so a crash mid-save never leaves half a file.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace osvgui {

// ===========================================================================
//  The choices each option offers
// ===========================================================================

/// One entry of a choice list: the token osvtool (or the settings file)
/// uses, and the label the UI shows.
struct Choice {
    const char* token;  ///< Stable identifier ("equirect", "pq", ...).
    const char* label;  ///< Short UI text, UTF-8.
};

/// Output: the whole sphere (`--mode equirect`) or a flat view (`--mode reframe`).
inline constexpr Choice kModes[] = {{"equirect", "360 equirect"}, {"reframe", "Reframed"}};

/// Equirect sizes.  "native" leaves `--size` out: the clip's own resolution
/// (or, with --use-user-defaults, the Output Size saved in Premiere).
inline constexpr Choice kEquirectSizes[] = {
    {"native", "Native"},
    {"7680x3840", "7680 \xC3\x97 3840  \xC2\xB7  8K"},
    {"5760x2880", "5760 \xC3\x97 2880  \xC2\xB7  6K"},
    {"3840x1920", "3840 \xC3\x97 1920  \xC2\xB7  4K"},
    {"2560x1280", "2560 \xC3\x97 1280"},
    {"1920x960", "1920 \xC3\x97 960"},
};

/// Reframe (flat video) sizes.
inline constexpr Choice kReframeSizes[] = {
    {"3840x2160", "3840 \xC3\x97 2160  \xC2\xB7  4K UHD"},
    {"2560x1440", "2560 \xC3\x97 1440  \xC2\xB7  QHD"},
    {"1920x1080", "1920 \xC3\x97 1080  \xC2\xB7  Full HD"},
    {"1080x1920", "1080 \xC3\x97 1920  \xC2\xB7  Vertical"},
};

/// Reframe views: DJI's presets (`--preset`), or "custom" for an explicit
/// rectilinear field of view (`--fov`).
inline constexpr Choice kViews[] = {
    {"wide", "Wide"},           {"ultra-wide", "Ultra wide"},
    {"dewarping", "Dewarping"}, {"crystal-ball", "Crystal ball"},
    {"asteroid", "Asteroid"},   {"custom", "Custom field of view"},
};

/// Colour output.  "auto" leaves `--color` out: D-Log M clips come out as
/// HDR10 (PQ), SDR recordings stay Rec.709 - osvtool's own rule.
inline constexpr Choice kColors[] = {{"auto", "Auto"}, {"pq", "HDR10"}, {"hlg", "HLG"}, {"709", "SDR"}};

/// HDR transfer function styles (`--tone`, PQ / HLG only).
inline constexpr Choice kTones[] = {
    {"aces-bright", "ACES 2 Bright (outdoor)"}, {"aces-detailed", "ACES 2 Detailed (indoor)"},
    {"bt2408-natural", "BT.2408 Natural"},      {"bt2408-punchy", "BT.2408 Punchy"},
    {"bt2408-neutral", "BT.2408 Neutral"},
};

/// Rec.709 looks (`--look`, SDR only).
inline constexpr Choice kLooks[] = {{"dji", "DJI Studio"}, {"standard", "Standard"}};

/// Stabilisation (`--stab`).  "full" is DJI Studio's direction lock.
inline constexpr Choice kStabs[] = {
    {"off", "Off"},
    {"horizon", "Horizon lock"},
    {"full", "Direction lock"},
    {"smooth", "Smooth"},
    {"smooth-horizon", "Smooth + horizon lock"},
};

/// Video encoders (`--codec`).  "auto" is the one the encoder probe found
/// working on this machine (CommandBuilder.h: pickEncoderOrder).
inline constexpr Choice kCodecs[] = {
    {"auto", "Auto"},
    {"hevc_nvenc", "NVIDIA NVENC"},
    {"hevc_amf", "AMD AMF"},
    {"hevc_qsv", "Intel Quick Sync"},
    {"hevc_videotoolbox", "Apple VideoToolbox"},
    {"libx265", "CPU (x265)"},
};

/// Render GPU/CPU backend (`--device`).  "auto" leaves `--device` out.
inline constexpr Choice kDevices[] = {
    {"auto", "Auto"},
    {"hip", "AMD HIP"},
    {"cuda", "NVIDIA CUDA"},
    {"opencl", "OpenCL"},
    {"cpu", "CPU"},
};

/// Compute GPU ordinal (`--gpu`).  "" leaves `--gpu` out (auto discrete GPU).
inline constexpr Choice kGpuIndices[] = {
    {"", "Auto (Discrete / Best GPU)"},
    {"0", "GPU 0"},
    {"1", "GPU 1"},
    {"2", "GPU 2"},
    {"3", "GPU 3"},
    {"4", "GPU 4"},
    {"5", "GPU 5"},
    {"6", "GPU 6"},
    {"7", "GPU 7"},
};

/// Hardware video decode (`--hw`).  "auto" leaves `--hw` out (plug-in engine default).
inline constexpr Choice kHwAccels[] = {
    {"auto", "Auto (GPU when available)"},
    {"d3d11va", "D3D11VA (Windows GPU)"},
    {"cuda", "NVDEC (CUDA)"},
    {"none", "Software (CPU)"},
};

/// Windows DXGI / D3D11 adapter index for AMD AMF (`OPENOSV_AMF_ADAPTER`).
inline constexpr Choice kAmfAdapters[] = {
    {"", "Auto (Discrete AMD GPU)"},
    {"0", "Adapter 0"},
    {"1", "Adapter 1"},
    {"2", "Adapter 2"},
    {"3", "Adapter 3"},
};

/// Tri-state toggle for optional FFmpeg boolean flags ("" = encoder default).
inline constexpr Choice kTriState[] = {
    {"", "Auto"},
    {"true", "On"},
    {"false", "Off"},
};

/// NVIDIA NVENC presets (`-preset`).
inline constexpr Choice kNvencPresets[] = {
    {"p7", "p7  (Slowest / Best)"},
    {"p6", "p6  (Slower)"},
    {"p5", "p5  (Slow)"},
    {"p4", "p4  (Medium)"},
    {"p3", "p3  (Fast)"},
    {"p2", "p2  (Faster)"},
    {"p1", "p1  (Fastest)"},
};

/// NVIDIA NVENC tuning (`-tune`).
inline constexpr Choice kNvencTunes[] = {
    {"hq", "HQ (High quality)"},
    {"uhq", "UHQ (Ultra HQ, RTX 40/50)"},
    {"ll", "Low latency"},
    {"lossless", "Lossless"},
};

/// NVIDIA NVENC rate control (`-rc`).
inline constexpr Choice kNvencRcs[] = {
    {"vbr", "VBR (CQ quality)"},
    {"constqp", "ConstQP"},
};

/// NVIDIA NVENC multipass (`-multipass`).
inline constexpr Choice kNvencMultipasses[] = {
    {"fullres", "Full-res (2-pass)"},
    {"qres", "Quarter-res (2-pass)"},
    {"disabled", "Disabled (1-pass)"},
};

/// NVIDIA NVENC split-frame encoding (`-split_encode_mode`, multi-NVENC GPUs).
inline constexpr Choice kNvencSplitEncodeModes[] = {
    {"", "Auto (Driver default)"},
    {"forced", "Forced (All NVENCs)"},
    {"2", "2 strips (Dual NVENC)"},
    {"3", "3 strips (Triple NVENC)"},
    {"disabled", "Disabled (Single NVENC)"},
};

/// NVIDIA NVENC B-frame reference mode (`-b_ref_mode`).
inline constexpr Choice kNvencBRefModes[] = {
    {"", "Auto"},
    {"middle", "Middle"},
    {"each", "Each"},
    {"disabled", "Disabled"},
};

/// NVIDIA NVENC GPU selector (`-gpu`).
inline constexpr Choice kNvencGpus[] = {
    {"", "Any"},
    {"0", "GPU 0"},
    {"1", "GPU 1"},
    {"2", "GPU 2"},
    {"3", "GPU 3"},
};

/// AMD AMF quality presets (`-quality`).
inline constexpr Choice kAmfQualities[] = {
    {"", "Default"},
    {"high_quality", "High Quality"},
    {"quality", "Quality"},
    {"balanced", "Balanced"},
    {"speed", "Speed"},
};

/// AMD AMF usage profiles (`-usage`).
inline constexpr Choice kAmfUsages[] = {
    {"", "Default"},
    {"transcoding", "Transcoding"},
    {"high_quality", "High Quality"},
    {"lowlatency", "Low Latency"},
    {"lowlatency_high_quality", "Low Latency HQ"},
};

/// AMD AMF rate control (`-rc`).
inline constexpr Choice kAmfRcs[] = {
    {"cqp", "CQP (Constant QP)"},
    {"qvbr", "QVBR (Quality VBR)"},
    {"hqvbr", "HQVBR (High-Quality VBR)"},
    {"vbr_peak", "VBR Peak"},
};

/// AMD AMF B-frame count (`-bf`, "" = encoder default).
inline constexpr Choice kAmfBFrames[] = {
    {"", "Auto"},
    {"0", "0  (Off)"},
    {"1", "1"},
    {"2", "2"},
    {"3", "3"},
};

/// NVIDIA NVENC B-frame count (`-bf`).
inline constexpr Choice kNvencBFrames[] = {
    {"0", "0  (Off)"},
    {"1", "1"},
    {"2", "2  (Default)"},
    {"3", "3"},
    {"4", "4"},
};

/// Intel QSV presets (`-preset`).
inline constexpr Choice kQsvPresets[] = {
    {"veryslow", "Very Slow  (Best)"},
    {"slower", "Slower"},
    {"slow", "Slow  (Default)"},
    {"medium", "Medium"},
    {"fast", "Fast"},
    {"faster", "Faster"},
    {"veryfast", "Very Fast  (Fastest)"},
};

/// Intel QSV rate control modes.
inline constexpr Choice kQsvRcs[] = {
    {"icq", "ICQ  (Global Quality)"},
    {"cqp", "CQP  (Constant QP)"},
    {"vbr", "VBR  (Target Bitrate)"},
};

/// Intel QSV B-frame count (`-bf`, "" = encoder default).
inline constexpr Choice kQsvBFrames[] = {
    {"", "Auto"},
    {"0", "0  (Off)"},
    {"1", "1"},
    {"2", "2"},
    {"3", "3"},
    {"4", "4"},
};

/// Software x265 speed/quality presets (`-preset`).
inline constexpr Choice kX265Presets[] = {
    {"ultrafast", "Ultrafast"},
    {"superfast", "Superfast"},
    {"veryfast", "Very Fast"},
    {"faster", "Faster"},
    {"fast", "Fast"},
    {"medium", "Medium  (Default)"},
    {"slow", "Slow"},
    {"slower", "Slower"},
    {"veryslow", "Very Slow"},
    {"placebo", "Placebo"},
};

/// Software x265 tuning (`-tune`).
inline constexpr Choice kX265Tunes[] = {
    {"", "Default (None)"},
    {"grain", "Grain"},
    {"animation", "Animation"},
    {"psnr", "PSNR"},
    {"ssim", "SSIM"},
    {"fastdecode", "Fast Decode"},
    {"zerolatency", "Zero Latency"},
};

/// Software x265 rate control modes.
inline constexpr Choice kX265Rcs[] = {
    {"crf", "CRF  (Constant Quality)"},
    {"cqp", "CQP  (Constant QP)"},
    {"vbr", "VBR  (Target Bitrate)"},
};

/// Software x265 adaptive quantization mode (`aq-mode`).
inline constexpr Choice kX265AqModes[] = {
    {"", "Auto (Default)"},
    {"0", "0  (Off)"},
    {"1", "1  (Variance)"},
    {"2", "2  (Auto-variance)"},
    {"3", "3  (Dark-scene bias)"},
    {"4", "4  (Auto-variance + edge)"},
};

/// Software x265 B-frame count (`-bf`).
inline constexpr Choice kX265BFrames[] = {
    {"", "Auto (4)"},
    {"0", "0  (Off)"},
    {"2", "2"},
    {"4", "4"},
    {"6", "6"},
    {"8", "8"},
};

/// Colour themes of the window itself.
inline constexpr Choice kThemes[] = {{"dark", "Dark"}, {"light", "Light"}};

/// Index of `token` in `choices`, or -1.
[[nodiscard]] int choiceIndex(std::span<const Choice> choices, std::string_view token) noexcept;

/// The label for `token`, or the token itself when it is not in the list.
[[nodiscard]] const char* choiceLabel(std::span<const Choice> choices, std::string_view token) noexcept;

// ===========================================================================
//  The settings
// ===========================================================================

/// Window placement, in GLFW screen coordinates.  x / y of INT32_MIN mean
/// "let the window manager place it".
struct WindowState {
    int x = INT32_MIN;
    int y = INT32_MIN;
    int width = 1240;
    int height = 820;
    bool maximized = false;

    bool operator==(const WindowState&) const = default;
};

/// The encoder the probe picked, and the ffmpeg it was picked for, so the
/// probe (a few test encodes) runs again only when ffmpeg changes.
struct EncoderCache {
    std::string ffmpegPath;        ///< UTF-8 path of the ffmpeg that was probed.
    std::uint64_t ffmpegSize = 0;  ///< Its size in bytes then.
    std::int64_t ffmpegTime = 0;   ///< Its last-write time then (file clock ticks).
    std::string codec;             ///< What it chose ("" = none worked).

    bool operator==(const EncoderCache&) const = default;
};

/// Every setting.  Defaults are the first-run state.
struct GuiSettings {
    // ---- output -----------------------------------------------------------------
    std::string mode = "equirect";          ///< kModes
    std::string equirectSize = "native";    ///< kEquirectSizes
    std::string reframeSize = "1920x1080";  ///< kReframeSizes
    std::string view = "wide";              ///< kViews
    double fov = 90.0;                      ///< Horizontal FOV, degrees (view "custom").
    double yaw = 0.0;                       ///< Pan, degrees (-180..180).
    double pitch = 0.0;                     ///< Tilt, degrees (-90..90).
    double roll = 0.0;                      ///< Roll, degrees (-180..180).

    // ---- colour and motion ---------------------------------------------------------
    std::string color = "auto";           ///< kColors
    std::string tone = "aces-bright";     ///< kTones
    std::string look = "dji";             ///< kLooks
    std::string stab = "smooth-horizon";  ///< kStabs (the Source Settings default)
    bool flare = true;                    ///< Sun ghost removal.
    /// Start from the Source Settings saved in Premiere; colour, stabilisation
    /// and sun ghost removal are then left to them (CommandBuilder.h).
    bool useUserDefaults = false;

    // ---- encoding -----------------------------------------------------------------------
    std::string codec = "auto";     ///< kCodecs
    std::string encoderGpu;         ///< kGpuIndices (--encoder-gpu; empty = Auto discrete GPU)
    int crf = 18;                   ///< Quality (-crf / -cq), 0..51, lower is better.
    bool audio = true;              ///< Copy the clip's audio into the video.
    bool sphericalMetadata = true;  ///< Tag equirect video as 360 (when osvtool supports it).

    // ---- NVENC structured tuning (defaults match FfmpegPipe.cpp built-ins) ----------------
    std::string nvencPreset = "p7";           ///< kNvencPresets
    std::string nvencTune = "hq";             ///< kNvencTunes
    std::string nvencRc = "vbr";              ///< kNvencRcs
    int nvencBitrateMbps = 0;                 ///< -b:v <N>M (0 = uncapped CQ / -b:v 0, 1..500; VBR)
    int nvencMaxrateMbps = 0;                 ///< -maxrate <N>M (0 = uncapped, 1..500; VBR / capped CQ)
    int nvencBufsizeMbps = 0;                 ///< -bufsize <N>M (0 = auto, 1..500; VBR / capped CQ)
    std::string nvencMultipass = "fullres";   ///< kNvencMultipasses
    std::string nvencSplitEncode;             ///< kNvencSplitEncodeModes (-split_encode_mode)
    int nvencLookahead = 32;                  ///< -rc-lookahead (0..32)
    bool nvencSpatialAq = true;               ///< -spatial-aq (0/1)
    int nvencAqStrength = 8;                  ///< -aq-strength (1..15)
    bool nvencTemporalAq = false;             ///< -temporal-aq (0/1)
    std::string nvencBFrames = "2";           ///< kNvencBFrames (-bf)
    std::string nvencBRefMode;                ///< kNvencBRefModes (-b_ref_mode)
    int nvencGop = 100;                       ///< -g (0 = auto, 1..300)
    std::string nvencGpu;                     ///< kNvencGpus (-gpu)
    std::string nvencExtra;                   ///< Extra OPENOSV_NVENC_EXTRA flags appended last.

    // ---- AMF structured tuning (defaults match FfmpegPipe.cpp built-ins) ------------------
    std::string amfAdapter;                   ///< Windows OPENOSV_AMF_ADAPTER (kAmfAdapters)
    std::string amfQuality;                   ///< kAmfQualities (-quality)
    std::string amfUsage;                     ///< kAmfUsages (-usage)
    std::string amfRc = "cqp";                ///< kAmfRcs (-rc)
    int amfBitrateMbps = 0;                   ///< -b:v <N>M (0 = auto, 1..500; HQVBR/VBR Peak)
    int amfMaxrateMbps = 0;                   ///< -maxrate <N>M (0 = auto, 1..500; QVBR/HQVBR/VBR Peak)
    int amfBufsizeMbps = 0;                   ///< -bufsize <N>M (0 = auto, 1..500; QVBR/HQVBR/VBR Peak)
    std::string amfVbaq;                      ///< kTriState (-vbaq)
    std::string amfPreanalysis;               ///< kTriState (-preanalysis)
    int amfPaLookahead = 0;                   ///< -pa_lookahead_buffer_depth (0 = auto, 1..41)
    std::string amfHighMotionBoost;           ///< kTriState (-high_motion_quality_boost_enable)
    std::string amfPreencode;                 ///< kTriState (-preencode)
    int amfGop = 0;                           ///< -g (0 = auto, 1..300)
    std::string amfBFrames;                   ///< kAmfBFrames (-bf)
    std::string amfExtra;                     ///< Extra OPENOSV_AMF_EXTRA flags appended last.

    // ---- Intel QSV structured tuning (defaults match FfmpegPipe.cpp built-ins) ------------
    std::string qsvPreset = "slow";           ///< kQsvPresets (-preset)
    std::string qsvRc = "icq";                ///< kQsvRcs (icq/cqp/vbr)
    int qsvBitrateMbps = 0;                   ///< -b:v <N>M (0 = auto, 1..500; VBR)
    int qsvMaxrateMbps = 0;                   ///< -maxrate <N>M (0 = auto, 1..500; VBR)
    int qsvBufsizeMbps = 0;                   ///< -bufsize <N>M (0 = auto, 1..500; VBR)
    std::string qsvExtbrc;                    ///< kTriState (-extbrc 1|0)
    int qsvLookahead = 0;                     ///< -look_ahead_depth (0 = off, 1..100; requires extbrc=1)
    std::string qsvMbbrc;                     ///< kTriState (-mbbrc 1|0)
    std::string qsvRdo;                       ///< kTriState (-rdo 1|0)
    std::string qsvLowPower;                  ///< kTriState (-low_power 1|0)
    int qsvGop = 0;                           ///< -g (0 = auto, 1..300)
    std::string qsvBFrames;                   ///< kQsvBFrames (-bf)
    int qsvAsyncDepth = 0;                    ///< -async_depth (0 = auto/4, 1..16)
    std::string qsvExtra;                     ///< Extra OPENOSV_QSV_EXTRA flags appended last.

    // ---- Software x265 structured tuning (defaults match FfmpegPipe.cpp built-ins) --------
    std::string x265Preset = "medium";        ///< kX265Presets (-preset)
    std::string x265Tune;                     ///< kX265Tunes (-tune)
    std::string x265Rc = "crf";               ///< kX265Rcs (crf/cqp/vbr)
    int x265BitrateMbps = 0;                  ///< -b:v <N>M (0 = auto, 1..500; VBR)
    int x265MaxrateMbps = 0;                  ///< -maxrate <N>M (0 = auto, 1..500; VBV cap)
    int x265BufsizeMbps = 0;                  ///< -bufsize <N>M (0 = auto, 1..500; VBV cap)
    std::string x265AqMode;                   ///< kX265AqModes (aq-mode)
    double x265AqStrength = 1.0;              ///< aq-strength (0.0..3.0; 1.0 = default)
    std::string x265Sao;                      ///< kTriState (sao=1|0)
    std::string x265StrongIntra;              ///< kTriState (strong-intra-smoothing=1|0)
    int x265Gop = 0;                          ///< -g (0 = auto, 1..300)
    std::string x265BFrames;                  ///< kX265BFrames (-bf)
    std::string x265Params;                   ///< Extra colon-separated -x265-params merged with HDR VUI.
    std::string x265Extra;                    ///< Extra OPENOSV_X265_EXTRA flags appended last.

    // ---- destination ------------------------------------------------------------------------
    std::string outputFolder;  ///< UTF-8; empty = next to each clip.
    std::string equirectPattern = "{name}_360.mp4";
    std::string reframePattern = "{name}_reframe.mp4";
    bool skipExisting = false;  ///< Leave clips whose output already exists.

    // ---- tools --------------------------------------------------------------------------------
    std::string device = "auto";   ///< kDevices (--device)
    std::string gpu;               ///< kGpuIndices (--gpu; empty = Auto discrete GPU)
    std::string hwAccel = "auto";  ///< kHwAccels (--hw)
    std::string ffmpegPath;        ///< UTF-8; empty = found on PATH.
    std::string extraArgs;         ///< Appended to every command, verbatim.

    // ---- the window ---------------------------------------------------------------------------
    std::string theme = "dark";  ///< kThemes
    bool showLog = false;        ///< Log pane open.
    bool batchPreview = false;   ///< Preview shows the whole-folder form.
    bool advancedOpen = false;   ///< The Advanced section is expanded.
    bool encoderTuningOpen = true;  ///< Codec-specific NVENC/AMF tuning drawer is expanded.
    WindowState window;

    // ---- remembered facts ----------------------------------------------------------------------
    EncoderCache encoderCache;
    std::string lastCommandLine;  ///< The preview as it was when the settings were saved.

    bool operator==(const GuiSettings&) const = default;
};

/// Bring every field into range: unknown tokens become their defaults,
/// numbers are clamped, over-long strings are cut.  Idempotent.
void sanitise(GuiSettings& settings) noexcept;

/// The file-name pattern in force for the settings' output mode.
[[nodiscard]] const std::string& activePattern(const GuiSettings& settings) noexcept;

// ===========================================================================
//  JSON
// ===========================================================================

/// The settings as pretty-printed JSON text (UTF-8).  Empty only when out
/// of memory.
[[nodiscard]] std::string settingsToJsonText(const GuiSettings& settings) noexcept;

/// Parse settings from JSON text.  Starts from `out` as it is (normally
/// the defaults), takes every recognised key, then sanitises.  False, with
/// `error` set, when the text is not a JSON object; `out` is then left
/// sanitised but otherwise untouched.
bool settingsFromJsonText(std::string_view text, GuiSettings& out, std::string* error = nullptr) noexcept;

// ===========================================================================
//  The file
// ===========================================================================

/// Where the settings live (see the file comment).  Empty when no location
/// can be determined (no APPDATA / HOME at all).
[[nodiscard]] std::filesystem::path defaultSettingsPath() noexcept;

/// Load from `path`.  A missing file is not an error: `out` keeps the
/// defaults and the result is true.  False with `error` for an unreadable
/// or malformed file (the defaults are kept then too).
bool loadSettings(const std::filesystem::path& path, GuiSettings& out, std::string* error = nullptr) noexcept;

/// Save to `path` atomically, creating its folder.  False with `error`.
bool saveSettings(const std::filesystem::path& path, const GuiSettings& settings,
                  std::string* error = nullptr) noexcept;

}  // namespace osvgui
