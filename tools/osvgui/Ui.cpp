// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Ui.cpp - OpenOSV Studio's window and the batch behind it (see Ui.h).
//
// Reading guide: frame() first (the layout of the whole window), then the
// background polling that feeds it (render worker, scans, tool probe), then
// the batch, then one drawing function per region, top to bottom.

#include "Ui.h"

#include "Icon.h"
#include "Platform.h"
#include "Progress.h"
#include "Style.h"
#include "Widgets.h"

#include <imgui_internal.h>  // ErrorRecoveryStoreState / TryToRecoverState
#include <imgui_stdlib.h>    // InputText with std::string

#if defined(__APPLE__)
#ifndef GL_SILENCE_DEPRECATION
#define GL_SILENCE_DEPRECATION
#endif
#endif
#include <GLFW/glfw3.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <optional>
#include <system_error>
#include <utility>

#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F  // OpenGL 1.2; Windows' gl.h stops at 1.1
#endif

namespace osvgui {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using ui::px;

namespace {

// ---------------------------------------------------------------------------
//  Layout constants (design points; px() scales them)
// ---------------------------------------------------------------------------
constexpr float kRowHeight = 58.0f;     ///< One clip in the queue.
constexpr float kFooterHeight = 66.0f;  ///< The bar with Start / Stop.
constexpr float kHeaderHeight = 50.0f;  ///< Logo and title.
constexpr float kWideLayout = 900.0f;   ///< From here the settings sit beside the queue.
constexpr std::size_t kMaxLogLines = 20000;

/// Log line kinds (App::LogLine::kind).
constexpr int kLogOutput = 0;
constexpr int kLogProgress = 1;
constexpr int kLogError = 2;
constexpr int kLogHeading = 3;
constexpr int kLogNote = 4;

/// Where to get FFmpeg.
constexpr const char* kFfmpegUrl = "https://ffmpeg.org/download.html";
/// The guide's section on this app.
constexpr const char* kDocsUrl = "https://github.com/Kemerd/OpenOSV#openosv-studio-the-batch-app";

/// printf into a std::string.
template <typename... Args> std::string format(const char* fmt, Args... args) {
    char buf[512];
    std::snprintf(buf, sizeof(buf), fmt, args...);
    return buf;
}

/// Seconds since `t`.
double secondsSince(Clock::time_point t) {
    return std::chrono::duration<double>(Clock::now() - t).count();
}

/// "3 clips" / "1 clip".
std::string clipCount(std::size_t n) {
    return std::to_string(n) + (n == 1 ? " clip" : " clips");
}

/// A slider label in whole degrees ("-30°").
std::string degrees(float value) {
    // + 0.0 turns a rounded -0 into 0, so a centred slider never reads "-0°".
    return format("%.0f\xC2\xB0", static_cast<double>(std::round(value)) + 0.0);
}

/// The quality slider's label: the number and what it means.
std::string qualityLabel(float value) {
    const int crf = static_cast<int>(std::lround(value));
    const char* grade = crf <= 14 ? "archival" : crf <= 20 ? "high" : crf <= 26 ? "balanced" : "small";
    return format("%d  \xC2\xB7  %s", crf, grade);
}

std::string framesOrOffLabel(float value) {
    const int n = static_cast<int>(std::lround(value));
    return n <= 0 ? std::string("Off") : format("%d frames", n);
}

std::string gopOrAutoLabel(float value) {
    const int n = static_cast<int>(std::lround(value));
    return n <= 0 ? std::string("Auto") : format("%d frames", n);
}

std::string intSliderLabel(float value) {
    return std::to_string(static_cast<int>(std::lround(value)));
}

std::string intOrAutoLabel(float value) {
    const int n = static_cast<int>(std::lround(value));
    return n <= 0 ? std::string("Auto") : std::to_string(n);
}

std::string aqStrengthFloatLabel(float value) {
    const double rounded = std::round(static_cast<double>(value) * 10.0) / 10.0;
    return format("%.1f", rounded);
}

/// Draw text with the bold face at `size`.
void boldText(const char* text, float size, const ImVec4& colour) {
    ImGui::PushFont(style::fonts().bold, size);
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

/// Draw small secondary text (no wrapping).
void smallText(const std::string& text, const ImVec4& colour) {
    ImGui::PushFont(nullptr, style::kSmallSize);
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

/// The suffixed variant of `path` for the n-th collision: "a_360 (2).mp4".
fs::path withSuffix(const fs::path& path, int n) {
    fs::path out = path.parent_path() / path.stem();
    out += " (" + std::to_string(n) + ")";
    out += path.extension();
    return out;
}

/// A key for output collisions (case-insensitive on Windows).
std::string outputKey(const fs::path& path) {
    std::string key = pathToUtf8(path.lexically_normal());
#if defined(_WIN32)
    for (char& c : key) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
#endif
    return key;
}

}  // namespace

// ===========================================================================
//  Life cycle
// ===========================================================================

App::App(AppOptions options)
    : m_settings(std::move(options.settings))
    , m_settingsPath(std::move(options.settingsPath))
    , m_runner([] { glfwPostEmptyEvent(); })
    , m_autoStart(options.autoStart) {
    m_savedText = settingsToJsonText(m_settings);
    if (!options.loadError.empty()) {
        appendLog("Settings file unreadable, defaults used: " + options.loadError, kLogError);
    }
    if (!options.initialPaths.empty()) {
        addPaths(std::move(options.initialPaths));
    }
}

App::~App() {
    // A render still running (quit from the modal): end it and tidy its
    // unfinished output before the process goes.
    try {
        if (m_runner.busy()) {
            m_runner.stop();
            m_runner.reset();
            if (m_batch.currentId != 0 && !m_batch.outputExisted && !m_batch.currentOutput.empty()) {
                std::error_code ec;
                fs::remove(m_batch.currentOutput, ec);
            }
        }
        for (auto& scan : m_scans) {
            if (scan.valid()) {
                scan.wait();
            }
        }
        platform::keepAwake(false);
        platform::setTaskbarProgress(m_native, -1.0, false, false);
        if (m_logoTexture != 0) {
            const GLuint texture = m_logoTexture;
            glDeleteTextures(1, &texture);
        }
    } catch (...) {
        // Nothing more can be done on the way out.
    }
}

void App::attach(GLFWwindow* window, void* nativeHandle) {
    m_window = window;
    m_native = nativeHandle;
    createLogo();
    platform::styleTitleBar(m_native, darkTheme(), darkTheme() ? 0x121214u : 0xF2F2F7u);
    appendLog("OpenOSV Studio. Settings: " +
                  (m_settingsPath.empty() ? std::string("not saved (no location)") : pathToUtf8(m_settingsPath)),
              kLogNote);
    m_toolchain.start(m_settings);
}

void App::createLogo() {
    // The app icon, drawn at twice the size it is shown for a crisp header
    // on any display.
    const int size = 96;
    const std::vector<std::uint8_t> pixels = renderAppIcon(size);
    GLuint texture = 0;
    glGenTextures(1, &texture);
    if (texture == 0) {
        return;
    }
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    m_logoTexture = texture;
}

void App::setScale(float scale) noexcept {
    style::apply(darkTheme(), scale);
}

ImVec4 App::clearColour() const noexcept {
    return style::palette().window;
}

double App::waitSeconds() const noexcept {
    const bool toastVisible = ImGui::GetTime() - m_toast.shownAt < 4.0;
    if (ui::animating() || !m_scans.empty() || toastVisible || m_confirmClose) {
        return 0.0;
    }
    if (m_batch.active || m_runner.busy()) {
        return 0.25;
    }
    if (m_toolchain.probing()) {
        return 0.1;
    }
    return 1.0;
}

bool App::settled() const noexcept {
    return m_scans.empty() && m_haveTools && !m_toolchain.probing() && m_frames > 20;
}

// ===========================================================================
//  The frame
// ===========================================================================

void App::frame() {
    ++m_frames;
    ui::beginFrame();

    // An exception anywhere below (an allocation, a filesystem call) must
    // not leave ImGui's window stack half open: remember it, and unwind to
    // it if something throws.
    ImGuiErrorRecoveryState recovery;
    ImGui::ErrorRecoveryStoreState(&recovery);
    try {
        pollBackground();

        // ---- the root window: the whole client area -----------------------------------
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##OpenOSVStudio", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNavFocus);
        ImGui::PopStyleVar(3);

        const float W = viewport->WorkSize.x;
        const float H = viewport->WorkSize.y;
        const float margin = W < px(760.0f) ? px(14.0f) : px(22.0f);
        const float gap = px(14.0f);
        const float innerW = std::max(1.0f, W - 2.0f * margin);

        // ---- top: header and banners --------------------------------------------------------
        float y = px(14.0f);
        drawHeader(margin, y, innerW);
        y += px(kHeaderHeight) + px(10.0f);
        y += drawBanners(margin, y, innerW);

        // ---- bottom up: footer, log (slides), command --------------------------------------
        const float footerH = px(kFooterHeight);
        const float logTarget = m_settings.showLog ? std::clamp(H * 0.28f, px(150.0f), px(320.0f)) : 0.0f;
        const float logH = std::max(0.0f, ui::spring(ImGui::GetID("##logHeight"), logTarget, 260.0f, 1.0f));
        const float commandH = H < px(640.0f) ? px(96.0f) : px(118.0f);
        const float bottom = H - footerH - gap * 0.6f;
        const float logY = bottom - logH;
        const float commandY = logY - (logH > 1.0f ? gap * std::min(1.0f, logH / px(40.0f)) : 0.0f) - commandH;
        const float mainH = std::max(px(120.0f), commandY - gap - y);

        // ---- the main area ----------------------------------------------------------------------
        const bool wide = innerW >= px(kWideLayout);
        ImGui::SetCursorPos(ImVec2(margin, y));
        if (wide) {
            const float rightW = std::clamp(innerW * 0.38f, px(360.0f), px(470.0f));
            const float leftW = innerW - rightW - gap;
            drawQueue(ImVec2(leftW, mainH));
            ImGui::SetCursorPos(ImVec2(margin + leftW + gap, y));
            ImGui::BeginChild("##settingsScroll", ImVec2(rightW, mainH), ImGuiChildFlags_None,
                              ImGuiWindowFlags_NoBackground);
            drawSettings(ImGui::GetContentRegionAvail().x);
            ImGui::EndChild();
        } else {
            // Narrow: one scrolling column, the queue first.
            ImGui::BeginChild("##stack", ImVec2(innerW, mainH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
            const float queueH = std::max(px(250.0f), mainH * 0.55f);
            drawQueue(ImVec2(ImGui::GetContentRegionAvail().x, queueH));
            ImGui::Dummy(ImVec2(0.0f, px(4.0f)));
            drawSettings(ImGui::GetContentRegionAvail().x);
            ImGui::EndChild();
        }

        // ---- command, log, footer -------------------------------------------------------------
        ImGui::SetCursorPos(ImVec2(margin, commandY));
        drawCommand(innerW, commandH);
        if (logH > 1.0f) {
            ImGui::SetCursorPos(ImVec2(margin, logY));
            drawLog(innerW, logH);
        }
        drawFooter(0.0f, H - footerH, W, footerH);
        drawToast();
        drawCloseModal();

        // ---- keyboard ----------------------------------------------------------------------------
        const ImGuiIO& io = ImGui::GetIO();
        if (!io.WantTextInput && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
            if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_O)) {
                addFolderDialog();
            } else if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O)) {
                addFilesDialog();
            }
            if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Enter) && !m_batch.active && canStart(nullptr)) {
                startBatch();
            }
            if (m_selectedId != 0 &&
                (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace))) {
                const ClipItem* item = m_queue.find(m_selectedId);
                if (item && item->status != ClipStatus::Rendering) {
                    m_queue.remove(m_selectedId);
                    m_selectedId = 0;
                }
            }
        }
        ImGui::End();
    } catch (const std::exception& e) {
        ImGui::ErrorRecoveryTryToRecoverState(&recovery);
        appendLog(std::string("Interface error: ") + e.what(), kLogError);
    } catch (...) {
        ImGui::ErrorRecoveryTryToRecoverState(&recovery);
        appendLog("Interface error.", kLogError);
    }
}

// ===========================================================================
//  Background: render worker, scans, tool probe, saving
// ===========================================================================

void App::tick() {
    try {
        pollBackground();
    } catch (const std::exception& e) {
        appendLog(std::string("Background error: ") + e.what(), kLogError);
    } catch (...) {
        appendLog("Background error.", kLogError);
    }
}

void App::pollBackground() {
    pollScans();
    pollToolchain();
    pollRunner();
    // The batch moves on as soon as the worker is free.  Clips that end
    // without a render (skipped, or osvtool would not start) are settled
    // here in one go, not one per frame; every pass either starts a render,
    // ends the batch, or finishes one clip, so the loop is bounded by the
    // queue.
    while (m_batch.active && !m_runner.busy() && m_batch.currentId == 0) {
        const std::size_t before = m_batch.finished;
        startNextClip();
        if (m_batch.currentId != 0 || !m_batch.active || m_batch.finished == before) {
            break;
        }
    }
    // --start: once the clips are queued and the tools are known.
    if (m_autoStart && m_scans.empty() && m_haveTools) {
        m_autoStart = false;
        if (canStart(nullptr)) {
            startBatch();
        }
    }
    updateSessionState();
    autosave(false);
}

void App::pollRunner() {
    // ---- the tool's output into the log ----------------------------------------------------
    std::vector<std::string> lines;
    m_runner.takeLines(lines);
    for (std::string& line : lines) {
        int kind = kLogOutput;
        if (parseProgressLine(line)) {
            kind = kLogProgress;
        } else if (errorMessage(line)) {
            kind = kLogError;
        }
        appendLog(std::move(line), kind);
    }
    if (m_batch.currentId == 0) {
        return;
    }

    // ---- the clip in flight ------------------------------------------------------------------
    const RunnerState state = m_runner.state();
    if (ClipItem* item = m_queue.find(m_batch.currentId)) {
        item->elapsedSec = secondsSince(m_batch.clipStart);
        if (state.haveProgress) {
            item->framesDone = state.progress.done;
            item->framesTotal = state.progress.total;
            item->fps = state.progress.fps;
            item->device = state.progress.device;
        }
    }
    if (state.finished) {
        finishClip();
    }
}

void App::pollScans() {
    for (auto it = m_scans.begin(); it != m_scans.end();) {
        if (!it->valid() || it->wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        ScanResult result;
        try {
            result = it->get();
        } catch (...) {
            result.problems.push_back("The scan failed.");
        }
        it = m_scans.erase(it);

        const std::size_t added = m_queue.add(result.clips);
        for (const std::string& problem : result.problems) {
            appendLog(problem, kLogError);
        }
        // One short sentence about what happened.
        std::string message;
        if (added > 0) {
            message = "Added " + clipCount(added);
        } else if (!result.clips.empty()) {
            message = "Already in the queue";
        } else {
            message = "No .OSV clips there";
        }
        if (result.skippedProxies > 0) {
            message += "  \xC2\xB7  " + std::to_string(result.skippedProxies) + " .LRF skipped";
        }
        if (result.skippedEmpty > 0) {
            message += "  \xC2\xB7  " + std::to_string(result.skippedEmpty) + " empty skipped";
        }
        if (result.truncated) {
            message += "  \xC2\xB7  stopped at 20000";
        }
        toast(message, added == 0 && result.clips.empty());
        appendLog(message, kLogNote);
    }
}

void App::pollToolchain() {
    std::optional<ToolchainReport> report = m_toolchain.take();
    if (!report) {
        return;
    }
    m_tools = std::move(*report);
    m_haveTools = true;
    for (const std::string& note : m_tools.notes) {
        appendLog(note, kLogNote);
    }
    // Remember the encoder test's answer for this ffmpeg.
    if (!m_tools.encoderCache.ffmpegPath.empty()) {
        m_settings.encoderCache = m_tools.encoderCache;
    }
    // Auto-clear any saved encoder options that the active GPU does not support.
    const EncoderCaps& ec = m_tools.caps.encoder;
    if (ec.probedAmf) {
        if (!ec.amfUsageHq && m_settings.amfUsage == "high_quality") {
            m_settings.amfUsage.clear();
            appendLog("AMF: reset Usage from High Quality to Default (unsupported on this GPU for 10-bit HEVC).",
                      kLogNote);
        }
        if (!ec.amfPreanalysis && m_settings.amfPreanalysis == "true") {
            m_settings.amfPreanalysis.clear();
            m_settings.amfPaLookahead = 0;
            appendLog("AMF: disabled Pre-analysis (unsupported on this GPU for 10-bit HEVC).", kLogNote);
        }
        if ((!ec.amfQvbr && m_settings.amfRc == "qvbr") || (!ec.amfHqvbr && m_settings.amfRc == "hqvbr")) {
            const std::string prev = m_settings.amfRc;
            m_settings.amfRc = "vbr_peak";
            appendLog("AMF: switched Rate control from " + prev +
                          " to VBR Peak (this GPU ignores bitrate/quality caps in " + prev + ").",
                      kLogNote);
        }
        if (!ec.amfBFrames && !m_settings.amfBFrames.empty() && m_settings.amfBFrames != "0") {
            m_settings.amfBFrames = "0";
            appendLog("AMF: set B-frames to 0 (unsupported on this GPU for HEVC).", kLogNote);
        }
    }
    if (ec.probedNvenc) {
        if (!ec.nvencTuneUhq && m_settings.nvencTune == "uhq") {
            m_settings.nvencTune = "hq";
            appendLog("NVENC: switched Tune from UHQ to HQ (UHQ requires RTX 40/50).", kLogNote);
        }
        if (!ec.nvencBFrames && m_settings.nvencBFrames != "0") {
            m_settings.nvencBFrames = "0";
            m_settings.nvencBRefMode.clear();
            appendLog("NVENC: disabled HEVC B-frames (unsupported on this GPU).", kLogNote);
        }
        if (!ec.nvencTemporalAq && m_settings.nvencTemporalAq) {
            m_settings.nvencTemporalAq = false;
            appendLog("NVENC: disabled Temporal AQ (unsupported on this GPU for HEVC).", kLogNote);
        }
        if (!ec.nvencSplitEncode && !m_settings.nvencSplitEncode.empty()) {
            m_settings.nvencSplitEncode.clear();
            appendLog("NVENC: reset Split-frame encode to Auto (unsupported by this FFmpeg/driver).", kLogNote);
        }
    }
    if (ec.probedQsv) {
        if (!ec.qsvLowPower && m_settings.qsvLowPower == "true") {
            m_settings.qsvLowPower.clear();
            appendLog("QSV: reset Low-power mode to Auto (unsupported on this GPU for 10-bit HEVC).", kLogNote);
        }
        if (!ec.qsvExtbrcLookahead && m_settings.qsvLookahead > 0) {
            m_settings.qsvLookahead = 0;
            appendLog("QSV: disabled ExtBRC lookahead depth (unsupported on this GPU for 10-bit HEVC).", kLogNote);
        }
        if (!ec.qsvBFrames && !m_settings.qsvBFrames.empty() && m_settings.qsvBFrames != "0") {
            m_settings.qsvBFrames = "0";
            appendLog("QSV: set B-frames to 0 (unsupported on this GPU for 10-bit HEVC).", kLogNote);
        }
    }
    if (m_reprobe) {
        m_reprobe = false;
        m_toolchain.start(m_settings);
    }
}

void App::autosave(bool force) {
    const double now = ImGui::GetTime();
    if (!force && now - m_lastSaveCheck < 0.75) {
        return;
    }
    m_lastSaveCheck = now;
    try {
        // ---- the window, unless minimised (its size then means nothing) -------------------
        if (m_window && !glfwGetWindowAttrib(m_window, GLFW_ICONIFIED)) {
            const bool maximized = glfwGetWindowAttrib(m_window, GLFW_MAXIMIZED) != 0;
            m_settings.window.maximized = maximized;
            if (!maximized) {
                int x = 0, y = 0, w = 0, h = 0;
                glfwGetWindowPos(m_window, &x, &y);
                glfwGetWindowSize(m_window, &w, &h);
                if (w > 0 && h > 0) {
                    m_settings.window.x = x;
                    m_settings.window.y = y;
                    m_settings.window.width = w;
                    m_settings.window.height = h;
                }
            }
        }
        // ---- the command it would run, for the record ----------------------------------------
        m_settings.lastCommandLine = previewCommand();

        const std::string text = settingsToJsonText(m_settings);
        if (text.empty() || text == m_savedText || m_settingsPath.empty()) {
            return;
        }
        std::string error;
        if (saveSettings(m_settingsPath, m_settings, &error)) {
            m_savedText = text;
        } else {
            // Once per distinct failure, not every second.
            static std::string lastError;
            if (error != lastError) {
                lastError = error;
                appendLog("Can't save settings: " + error, kLogError);
            }
        }
    } catch (...) {
        // Saving is best effort; the next check tries again.
    }
}

void App::saveNow() noexcept {
    autosave(true);
}

void App::updateSessionState() {
    // Keep the machine awake while a batch runs.
    if (m_batch.active != m_sessionAwake) {
        m_sessionAwake = m_batch.active;
        platform::keepAwake(m_sessionAwake);
    }
    // Taskbar progress: the batch's overall fraction.
    double fraction = -1.0;
    if (m_batch.active) {
        const std::size_t queued = m_queue.count(ClipStatus::Queued);
        const std::size_t current = m_batch.currentId != 0 ? 1 : 0;
        double currentFraction = 0.0;
        if (const ClipItem* item = m_queue.find(m_batch.currentId); item && item->framesTotal > 0) {
            currentFraction = static_cast<double>(item->framesDone) / static_cast<double>(item->framesTotal);
        }
        const double total = static_cast<double>(m_batch.finished + queued + current);
        fraction = total > 0.0 ? (static_cast<double>(m_batch.finished) + currentFraction) / total : 0.0;
    }
    if (std::fabs(fraction - m_taskbarFraction) > 0.004) {
        m_taskbarFraction = fraction;
        platform::setTaskbarProgress(m_native, fraction, m_batch.pauseAfterCurrent, m_batch.failed > 0);
    }
}

// ===========================================================================
//  Adding clips
// ===========================================================================

void App::addPaths(std::vector<fs::path> paths) {
    if (paths.empty()) {
        return;
    }
    try {
        // The scan can take a while on a big card or a network share: off
        // the UI thread, with the result collected in pollScans().  A copy
        // goes to the worker, so `paths` is intact for the fallback below.
        m_scans.push_back(std::async(std::launch::async, [paths] { return scanPaths(paths); }));
    } catch (...) {
        // No thread to be had: scan here rather than drop the paths.
        std::promise<ScanResult> done;
        done.set_value(scanPaths(paths));
        m_scans.push_back(done.get_future());
    }
}

void App::addFilesDialog() {
    std::vector<fs::path> picked = platform::chooseClips(m_native);
    if (!picked.empty()) {
        addPaths(std::move(picked));
    }
}

void App::addFolderDialog() {
    std::vector<fs::path> picked = platform::chooseFolders(m_native, "Add folders", true);
    if (!picked.empty()) {
        addPaths(std::move(picked));
    }
}

// ===========================================================================
//  The batch
// ===========================================================================

bool App::ffmpegMissing() const noexcept {
    return m_haveTools && m_tools.ffmpeg.empty();
}

bool App::canStart(std::string* why) const {
    const auto no = [why](const char* reason) {
        if (why) {
            *why = reason;
        }
        return false;
    };
    if (m_batch.active) {
        return no("Already rendering.");
    }
    if (!m_haveTools) {
        return no("Still checking osvtool and FFmpeg.");
    }
    if (m_tools.osvtool.empty()) {
        return no("osvtool isn't here.");
    }
    if (outputIsVideo(m_settings) && m_tools.ffmpeg.empty()) {
        return no("FFmpeg is missing; video output needs it.");
    }
    if (!m_queue.firstQueued()) {
        return no(m_queue.empty() ? "Add clips first." : "Nothing left to render.");
    }
    return true;
}

void App::startBatch() {
    std::string why;
    if (!canStart(&why)) {
        toast(why, true);
        return;
    }
    // A snapshot: the settings are locked while it runs, and a clip added
    // mid-batch renders exactly like the others.
    m_batch = Batch{};
    m_batch.active = true;
    m_batch.settings = m_settings;
    m_batch.caps = m_tools.caps;
    m_batch.osvtool = m_tools.osvtool;
    const std::size_t queued = m_queue.count(ClipStatus::Queued);
    appendLog("Batch: " + clipCount(queued), kLogHeading);
    startNextClip();
}

void App::startNextClip() {
    ClipItem* next = m_queue.firstQueued();
    if (!next) {
        finishBatch("done");
        return;
    }

    // ---- where it goes; two clips never share an output within a batch ----------------
    fs::path output = outputPathFor(m_batch.settings, next->path);
    for (int n = 2; m_batch.outputs.count(outputKey(output)) > 0 && n < 1000; ++n) {
        output = withSuffix(outputPathFor(m_batch.settings, next->path), n);
    }
    m_batch.outputs.insert(outputKey(output));
    next->output = output;
    next->framesDone = 0;
    next->framesTotal = 0;
    next->fps = 0.0;
    next->device.clear();
    next->message.clear();
    next->elapsedSec = 0.0;

    std::error_code ec;
    // ---- "Skip clips already rendered" ------------------------------------------------------
    if (m_batch.settings.skipExisting && fs::exists(output, ec) && fs::file_size(output, ec) > 0 && !ec) {
        next->status = ClipStatus::Skipped;
        next->message = "Already rendered";
        ++m_batch.finished;
        appendLog("Skipped " + next->name + ": " + pathToUtf8(output.filename()) + " is already there.", kLogNote);
        return;  // the next frame starts the one after
    }

    // ---- the output folder must exist ---------------------------------------------------------
    if (output.has_parent_path() && !fs::is_directory(output.parent_path(), ec)) {
        fs::create_directories(output.parent_path(), ec);
        if (ec) {
            next->status = ClipStatus::Failed;
            next->message = "Can't create " + pathToUtf8(output.parent_path()) + ": " + ec.message();
            ++m_batch.finished;
            ++m_batch.failed;
            appendLog(next->message, kLogError);
            return;
        }
    }

    // ---- start osvtool ---------------------------------------------------------------------------
    const std::vector<std::string> args =
        buildRenderArgs(m_batch.settings, m_batch.caps, pathToUtf8(next->path), pathToUtf8(output));
    const EnvOverrides env = buildRenderEnv(m_batch.settings, m_batch.caps);
    std::vector<std::string> argv{pathToUtf8(m_batch.osvtool)};
    argv.insert(argv.end(), args.begin(), args.end());
    appendLog(next->name, kLogHeading);
    appendLog(formatCommandWithEnv(env, argv, nativeShellStyle()), kLogNote);

    m_batch.outputExisted = fs::exists(output, ec);
    std::string error;
    if (!m_runner.start(m_batch.osvtool, args, &error, env)) {
        next->status = ClipStatus::Failed;
        next->message = error;
        ++m_batch.finished;
        ++m_batch.failed;
        appendLog(error, kLogError);
        return;
    }
    next->status = ClipStatus::Rendering;
    m_batch.currentId = next->id;
    m_batch.currentOutput = output;
    m_batch.clipStart = Clock::now();
}

void App::finishClip() {
    const RunnerState state = m_runner.state();
    m_runner.reset();
    ClipItem* item = m_queue.find(m_batch.currentId);
    const std::uint64_t id = m_batch.currentId;
    m_batch.currentId = 0;
    ++m_batch.finished;
    if (!item) {
        return;  // removed meanwhile (the UI does not allow it, but be safe)
    }
    (void)id;
    item->elapsedSec = secondsSince(m_batch.clipStart);
    if (state.haveProgress) {
        item->framesDone = state.progress.done;
        item->framesTotal = state.progress.total;
        item->fps = state.progress.fps;
        item->device = state.progress.device;
    }

    std::error_code ec;
    if (state.stopRequested) {
        // ---- stopped: an unfinished file is no file at all ------------------------------------
        item->status = ClipStatus::Stopped;
        item->message = "Stopped";
        if (!m_batch.outputExisted && !m_batch.currentOutput.empty()) {
            fs::remove(m_batch.currentOutput, ec);
        }
        appendLog("Stopped " + item->name + ".", kLogNote);
        m_batch.active = false;
        m_batch.paused = m_queue.firstQueued() != nullptr;
    } else if (state.exitCode == 0) {
        // ---- done -----------------------------------------------------------------------------------
        item->status = ClipStatus::Done;
        m_batch.doneSeconds += item->elapsedSec;
        m_batch.doneBytes += item->sizeBytes;
        appendLog("Done: " + pathToUtf8(item->output) + " in " + formatDuration(item->elapsedSec) + ".", kLogNote);
    } else {
        // ---- failed: the tool's own words -------------------------------------------------------------
        item->status = ClipStatus::Failed;
        item->message = !state.lastError.empty()  ? state.lastError
                        : !state.lastLine.empty() ? state.lastLine
                                                  : "osvtool exited with code " + std::to_string(state.exitCode);
        ++m_batch.failed;
        appendLog("Failed: " + item->name + ": " + item->message, kLogError);
    }

    // ---- pause after this clip ---------------------------------------------------------------------
    if (m_batch.active && m_batch.pauseAfterCurrent) {
        m_batch.active = false;
        m_batch.paused = m_queue.firstQueued() != nullptr;
        m_batch.pauseAfterCurrent = false;
        appendLog("Paused.", kLogNote);
        if (!m_batch.paused) {
            finishBatch("done");
        }
    }
}

void App::finishBatch(const char* why) {
    m_batch.active = false;
    m_batch.pauseAfterCurrent = false;
    m_batch.paused = false;
    const std::size_t done = m_batch.finished - m_batch.failed;
    std::string summary = "Batch " + std::string(why ? why : "done") + ": " + std::to_string(done) + " finished";
    if (m_batch.failed > 0) {
        summary += ", " + std::to_string(m_batch.failed) + " failed";
    }
    appendLog(summary + ".", kLogHeading);
    toast(summary, m_batch.failed > 0);
    // Tell the user, when they are elsewhere.
    if (m_window && !glfwGetWindowAttrib(m_window, GLFW_FOCUSED)) {
        glfwRequestWindowAttention(m_window);
    }
}

void App::stopBatch() {
    if (m_runner.busy()) {
        m_runner.stop();  // finishClip() marks the clip and ends the batch
    } else {
        m_batch.active = false;
    }
}

// ===========================================================================
//  Log and toast
// ===========================================================================

void App::appendLog(std::string text, int kind) {
    try {
        if (m_log.size() >= kMaxLogLines) {
            m_log.pop_front();
        }
        m_log.push_back(LogLine{std::move(text), kind});
    } catch (...) {
        // A log line is never worth an exception.
    }
}

void App::toast(std::string text, bool error) {
    m_toast.text = std::move(text);
    m_toast.error = error;
    m_toast.shownAt = ImGui::GetTime();
}

// ===========================================================================
//  Command preview
// ===========================================================================

fs::path App::previewClip() const {
    if (const ClipItem* q = m_queue.firstQueued()) {
        return q->path;
    }
    if (!m_queue.empty()) {
        return m_queue.items().front().path;
    }
    return {};
}

std::string App::previewCommand() const {
    try {
        const fs::path clip = previewClip();
        const std::string exe = m_tools.osvtool.empty() ? std::string("osvtool") : pathToUtf8(m_tools.osvtool);
        std::vector<std::string> argv{exe};
        // No clip yet: a stand-in name, so the options can still be read.
        const std::vector<std::string> args = clip.empty()
                                                  ? buildRenderArgs(m_settings, m_tools.caps, std::string("CLIP.OSV"),
                                                                    outputFileName(m_settings, fs::path("CLIP.OSV")))
                                                  : buildRenderArgs(m_settings, m_tools.caps, clip);
        argv.insert(argv.end(), args.begin(), args.end());
        return formatCommandWithEnv(buildRenderEnv(m_settings, m_tools.caps), argv, nativeShellStyle());
    } catch (...) {
        return {};
    }
}

std::string App::previewBatchCommand() const {
    try {
        const fs::path clip = previewClip();
        const std::string exe = m_tools.osvtool.empty() ? std::string("osvtool") : pathToUtf8(m_tools.osvtool);
        const fs::path folder = clip.empty() ? fs::path(".") : clip.parent_path();
        return batchCommandLine(m_settings, m_tools.caps, exe, folder, nativeShellStyle());
    } catch (...) {
        return {};
    }
}

// ===========================================================================
//  Header and banners
// ===========================================================================

void App::drawHeader(float x, float y, float width) {
    const style::Palette& p = style::palette();
    const float logo = px(36.0f);
    ImGui::SetCursorPos(ImVec2(x, y + (px(kHeaderHeight) - logo) * 0.5f));
    if (m_logoTexture != 0) {
        ImGui::Image(ImTextureRef(static_cast<ImTextureID>(static_cast<std::uintptr_t>(m_logoTexture))),
                     ImVec2(logo, logo));
    } else {
        ImGui::Dummy(ImVec2(logo, logo));
    }

    // ---- title and subtitle --------------------------------------------------------------------
    ImGui::SetCursorPos(ImVec2(x + logo + px(12.0f), y + px(3.0f)));
    ImGui::BeginGroup();
    boldText("OpenOSV Studio", style::kTitleSize, p.text);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - px(8.0f));
    smallText("Stitch, reframe and batch-render Osmo 360 clips.", p.text2);
    ImGui::EndGroup();

    // ---- right: guide and theme ----------------------------------------------------------------
    const float button = ImGui::GetFrameHeight();
    const float right = x + width;
    ImGui::SetCursorPos(ImVec2(right - button, y + (px(kHeaderHeight) - button) * 0.5f));
    const bool dark = darkTheme();
    if (ui::iconButton("##theme", dark ? ui::Icon::Sun : ui::Icon::Moon, dark ? "Light mode" : "Dark mode")) {
        m_settings.theme = dark ? "light" : "dark";
        style::apply(!dark, style::scale());
        platform::styleTitleBar(m_native, !dark, !dark ? 0x121214u : 0xF2F2F7u);
    }
    ImGui::SetCursorPos(ImVec2(right - 2.0f * button - px(4.0f), y + (px(kHeaderHeight) - button) * 0.5f));
    if (ui::iconButton("##docs", ui::Icon::Reveal, "Open the guide")) {
        platform::openUrl(kDocsUrl);
    }
}

float App::drawBanners(float x, float y, float width) {
    const style::Palette& p = style::palette();
    float used = 0.0f;

    // One banner: a tinted card with an icon, a sentence and its buttons.
    const auto banner = [&](const char* id, const ImVec4& tint, ui::Icon icon, const char* title, const char* body,
                            const auto& buttons) {
        ImGui::SetCursorPos(ImVec2(x, y + used));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, style::mix(p.surface, tint, p.dark ? 0.14f : 0.10f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(tint.x, tint.y, tint.z, 0.35f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(14.0f), px(10.0f)));
        ImGui::BeginChild(id, ImVec2(width, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY |
                              ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoScrollbar);
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float iconSize = px(22.0f);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddCircleFilled(ImVec2(start.x + iconSize * 0.5f, start.y + iconSize * 0.5f + px(2.0f)), iconSize * 0.5f,
                            style::u32(tint), 24);
        ui::drawIcon(dl, icon, ImVec2(start.x + iconSize * 0.5f, start.y + iconSize * 0.5f + px(2.0f)), iconSize * 0.8f,
                     style::u32(p.onAccent));
        ImGui::SetCursorScreenPos(ImVec2(start.x + iconSize + px(12.0f), start.y));
        ImGui::BeginGroup();
        boldText(title, style::kBodySize, p.text);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(px(160.0f), width - px(420.0f)));
        ImGui::PushFont(nullptr, style::kSmallSize);
        ImGui::PushStyleColor(ImGuiCol_Text, p.text2);
        ImGui::TextUnformatted(body);
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        // Buttons: on the right when there is room, else underneath.
        if (width > px(700.0f)) {
            ImGui::SameLine();
        }
        buttons();
        ImGui::EndChild();
        used += ImGui::GetItemRectSize().y + px(10.0f);
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
    };

    const auto reprobe = [this] {
        if (m_toolchain.probing()) {
            m_reprobe = true;
        } else {
            m_toolchain.start(m_settings);
        }
    };

    if (m_haveTools && m_tools.osvtool.empty()) {
        banner("##noOsvtool", p.danger, ui::Icon::Alert, "osvtool isn't here",
               "OpenOSV Studio renders with osvtool. Keep osvgui next to osvtool (the zip's cli folder), or put "
               "osvtool on PATH.",
               [&] {
                   const float bw = ui::buttonWidth("Check again", ui::Icon::Retry);
                   ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - bw - px(14.0f)));
                   if (ui::button("Check again", ui::Icon::Retry)) {
                       reprobe();
                   }
               });
    }
    if (ffmpegMissing() && outputIsVideo(m_settings)) {
        banner("##noFfmpeg", p.warning, ui::Icon::Alert, "FFmpeg is missing",
               "Video goes out through FFmpeg. Install it, or show OpenOSV Studio where ffmpeg is.", [&] {
                   const float w1 = ui::buttonWidth("Get FFmpeg", ui::Icon::Reveal);
                   const float w2 = ui::buttonWidth("Locate...", ui::Icon::Folder);
                   const float w3 = ui::buttonWidth("Check again", ui::Icon::Retry);
                   const float spacing = ImGui::GetStyle().ItemSpacing.x;
                   ImGui::SetCursorPosX(std::max(
                       ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - (w1 + w2 + w3 + 2.0f * spacing) - px(14.0f)));
                   if (ui::button("Get FFmpeg", ui::Icon::Reveal, ui::ButtonKind::Primary)) {
                       platform::openUrl(kFfmpegUrl);
                   }
                   ImGui::SameLine();
                   if (ui::button("Locate...", ui::Icon::Folder)) {
                       if (auto picked = platform::chooseProgram(m_native, "Where is ffmpeg?")) {
                           m_settings.ffmpegPath = pathToUtf8(*picked);
                           reprobe();
                       }
                   }
                   ImGui::SameLine();
                   if (ui::button("Check again", ui::Icon::Retry)) {
                       reprobe();
                   }
               });
    }
    return used;
}

// ===========================================================================
//  The queue
// ===========================================================================

void App::drawQueue(ImVec2 size) {
    const style::Palette& p = style::palette();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, p.surface);
    ImGui::PushStyleColor(ImGuiCol_Border, p.border);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(16.0f), px(14.0f)));
    ImGui::BeginChild("##queueCard", size, ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    // ---- header: title, counts, actions ---------------------------------------------------------
    const float frameH = ImGui::GetFrameHeight();
    const float avail = ImGui::GetContentRegionAvail().x;
    const ImVec2 start = ImGui::GetCursorPos();
    ImGui::SetCursorPos(ImVec2(start.x, start.y + (frameH - px(20.0f)) * 0.5f));
    boldText("Queue", style::kHeadingSize, p.text);
    ImGui::SameLine(0.0f, px(10.0f));
    ImGui::SetCursorPosY(start.y + (frameH - px(16.0f)) * 0.5f);
    std::string counts;
    if (m_queue.empty()) {
        counts = m_scans.empty() ? std::string() : std::string("Scanning...");
    } else {
        counts = clipCount(m_queue.size()) + "  \xC2\xB7  " + formatBytes(m_queue.totalBytes());
        if (!m_scans.empty()) {
            counts += "  \xC2\xB7  scanning...";
        }
    }
    smallText(counts, p.text2);

    // Buttons, right-aligned; icon-only when the card is narrow.
    const bool compact = avail < px(430.0f);
    const float spacing = ImGui::GetStyle().ItemSpacing.x * 0.6f;
    const float w1 = compact ? frameH : ui::buttonWidth("Add files", ui::Icon::Plus);
    const float w2 = compact ? frameH : ui::buttonWidth("Add folder", ui::Icon::Folder);
    const float w3 = frameH;
    ImGui::SetCursorPos(ImVec2(start.x + avail - (w1 + w2 + w3 + 2.0f * spacing), start.y));
    const bool dialogs = platform::haveDialogs();
    if (compact ? ui::iconButton("##addFiles", ui::Icon::Plus, "Add files", dialogs)
                : ui::button("Add files", ui::Icon::Plus, ui::ButtonKind::Secondary, 0.0f, 0.0f, dialogs)) {
        addFilesDialog();
    }
    ImGui::SameLine(0.0f, spacing);
    if (compact ? ui::iconButton("##addFolder", ui::Icon::Folder, "Add folder", dialogs)
                : ui::button("Add folder", ui::Icon::Folder, ui::ButtonKind::Secondary, 0.0f, 0.0f, dialogs)) {
        addFolderDialog();
    }
    ImGui::SameLine(0.0f, spacing);
    if (ui::iconButton("##queueMenu", ui::Icon::ChevronDown, "More")) {
        ImGui::OpenPopup("##queueMenuPopup");
    }
    if (ImGui::BeginPopup("##queueMenuPopup")) {
        const std::size_t finished =
            m_queue.size() - m_queue.count(ClipStatus::Queued) - m_queue.count(ClipStatus::Rendering);
        if (ImGui::MenuItem("Clear finished", nullptr, false, finished > 0)) {
            m_queue.removeFinished();
        }
        if (ImGui::MenuItem("Render finished again", nullptr, false, finished > 0 && !m_batch.active)) {
            for (ClipItem& item : m_queue.items()) {
                if (isFinished(item.status)) {
                    item.status = ClipStatus::Queued;
                    item.message.clear();
                }
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Clear queue", nullptr, false, !m_queue.empty() && !m_batch.active)) {
            m_queue.clear();
            m_selectedId = 0;
        }
        ImGui::EndPopup();
    }

    ImGui::SetCursorPosY(start.y + frameH + px(10.0f));
    ui::hairline();
    ImGui::Dummy(ImVec2(0.0f, px(2.0f)));

    // ---- the list (or the drop zone) ------------------------------------------------------------------
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, px(2.0f)));
    ImGui::BeginChild("##queueList", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    if (m_queue.empty()) {
        drawEmptyState();
    } else {
        drawQueueRows();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

void App::drawEmptyState() {
    const style::Palette& p = style::palette();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 region = ImGui::GetContentRegionAvail();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // ---- the drop zone ------------------------------------------------------------------------------
    const float inset = px(6.0f);
    const ImVec2 a(origin.x + inset, origin.y + inset);
    const ImVec2 b(origin.x + region.x - inset, origin.y + region.y - inset);
    dl->AddRectFilled(a, b, style::u32(p.field, p.dark ? 0.35f : 0.55f), px(14.0f));
    ui::dashedRect(dl, a, b, style::u32(p.text3, 0.55f), px(14.0f), px(1.5f), px(7.0f), px(5.0f));

    // ---- icon, words, buttons, centred ------------------------------------------------------------------
    const float iconR = px(30.0f);
    const float titleSize = style::kHeadingSize + 1.0f;
    const char* title = "Drop .OSV files or folders here";
    const char* body = "Folders are searched all the way down. .LRF proxies are skipped.";
    const float buttonsW = ui::buttonWidth("Add files...", ui::Icon::Plus, ui::ButtonKind::Primary) +
                           ui::buttonWidth("Add folder...", ui::Icon::Folder) + px(10.0f);
    const float blockH = iconR * 2.0f + px(16.0f) + px(24.0f) + px(22.0f) + px(18.0f) + ImGui::GetFrameHeight();
    float y = origin.y + std::max(px(12.0f), (region.y - blockH) * 0.5f);
    const float cx = origin.x + region.x * 0.5f;

    // A soft accent disc with the tray icon; it breathes a little on a
    // spring when the window gains focus, to invite the drop.
    dl->AddCircleFilled(ImVec2(cx, y + iconR), iconR, style::u32(p.accent, p.dark ? 0.16f : 0.12f), 48);
    ui::drawIcon(dl, ui::Icon::Tray, ImVec2(cx, y + iconR), iconR * 1.05f, style::u32(p.accent));
    y += iconR * 2.0f + px(16.0f);

    ImGui::PushFont(style::fonts().bold, titleSize);
    const ImVec2 titleSize2 = ImGui::CalcTextSize(title);
    dl->AddText(ImVec2(std::round(cx - titleSize2.x * 0.5f), y), style::u32(p.text), title);
    ImGui::PopFont();
    y += titleSize2.y + px(6.0f);

    ImGui::PushFont(nullptr, style::kSmallSize);
    const std::string bodyShown = ui::ellipsize(body, region.x - px(40.0f), false);
    const ImVec2 bodySize = ImGui::CalcTextSize(bodyShown.c_str());
    dl->AddText(ImVec2(std::round(cx - bodySize.x * 0.5f), y), style::u32(p.text2), bodyShown.c_str());
    ImGui::PopFont();
    y += bodySize.y + px(18.0f);

    if (platform::haveDialogs()) {
        ImGui::SetCursorScreenPos(ImVec2(std::round(cx - buttonsW * 0.5f), y));
        if (ui::button("Add files...", ui::Icon::Plus, ui::ButtonKind::Primary)) {
            addFilesDialog();
        }
        ImGui::SameLine(0.0f, px(10.0f));
        if (ui::button("Add folder...", ui::Icon::Folder)) {
            addFolderDialog();
        }
    }
    // Claim the region so the child's layout is complete.
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy(ImVec2(region.x, std::max(1.0f, region.y - px(2.0f))));
}

void App::drawQueueRows() {
    const style::Palette& p = style::palette();
    std::vector<ClipItem>& items = m_queue.items();
    const float rowH = px(kRowHeight);
    const float spacing = ImGui::GetStyle().ItemSpacing.y;
    std::optional<std::pair<std::size_t, std::size_t>> move;
    std::uint64_t removeId = 0;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(items.size()), rowH + spacing);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            if (row < 0 || static_cast<std::size_t>(row) >= items.size()) {
                continue;
            }
            ClipItem& item = items[static_cast<std::size_t>(row)];
            ImGui::PushID(static_cast<int>(item.id & 0x7FFFFFFF));
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;

            // ---- the row is one item: select, open, context menu, drag ----------------------
            ImGui::SetNextItemAllowOverlap();
            const bool clicked = ImGui::InvisibleButton("##row", ImVec2(width, rowH));
            const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
            const ImGuiID rowId = ImGui::GetItemID();
            const ImVec2 afterRow = ImGui::GetCursorScreenPos();
            if (clicked) {
                m_selectedId = item.id;
            }
            if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                std::error_code ec;
                if (item.status == ClipStatus::Done && fs::exists(item.output, ec)) {
                    platform::openWithDefaultApp(item.output);
                } else {
                    platform::revealInFileManager(item.path);
                }
            }
            if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_None)) {
                const std::size_t from = static_cast<std::size_t>(row);
                ImGui::SetDragDropPayload("OSV_QUEUE_ROW", &from, sizeof(from));
                ImGui::TextUnformatted(item.name.c_str());
                ImGui::EndDragDropSource();
            }
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("OSV_QUEUE_ROW")) {
                    if (payload->DataSize == sizeof(std::size_t)) {
                        std::size_t from = 0;
                        std::memcpy(&from, payload->Data, sizeof(from));
                        move = std::make_pair(from, static_cast<std::size_t>(row));
                    }
                }
                ImGui::EndDragDropTarget();
            }
            if (ImGui::BeginPopupContextItem("##rowMenu")) {
                std::error_code ec;
                const bool haveOutput = !item.output.empty() && fs::exists(item.output, ec);
                if (ImGui::MenuItem("Show clip in folder")) {
                    platform::revealInFileManager(item.path);
                }
                if (ImGui::MenuItem("Open render", nullptr, false, haveOutput)) {
                    platform::openWithDefaultApp(item.output);
                }
                if (ImGui::MenuItem("Show render in folder", nullptr, false, haveOutput)) {
                    platform::revealInFileManager(item.output);
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Render again", nullptr, false, isFinished(item.status))) {
                    item.status = ClipStatus::Queued;
                    item.message.clear();
                }
                if (ImGui::MenuItem("Move to top", nullptr, false, row > 0)) {
                    move = std::make_pair(static_cast<std::size_t>(row), std::size_t{0});
                }
                if (ImGui::MenuItem("Remove", nullptr, false, item.status != ClipStatus::Rendering)) {
                    removeId = item.id;
                }
                ImGui::EndPopup();
            }
            if (hovered && !ImGui::IsMouseDragging(ImGuiMouseButton_Left) &&
                ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenOverlappedByItem)) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(px(520.0f));
                ImGui::TextUnformatted(pathToUtf8(item.path).c_str());
                if (!item.output.empty()) {
                    ImGui::TextColored(p.text2, "Out: %s", pathToUtf8(item.output).c_str());
                }
                if (!item.message.empty()) {
                    ImGui::TextColored(item.status == ClipStatus::Failed ? p.danger : p.text2, "%s",
                                       item.message.c_str());
                }
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }

            // ---- background: selection and a gliding hover -----------------------------------
            const float hover = ui::spring(rowId, hovered ? 1.0f : 0.0f, 500.0f, 1.0f);
            const bool selected = m_selectedId == item.id;
            if (selected) {
                dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + rowH), style::u32(p.selection), px(10.0f));
            } else if (hover > 0.01f) {
                dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + rowH), style::u32(p.surfaceAlt, hover), px(10.0f));
            }

            // ---- status glyph -----------------------------------------------------------------------
            const ImVec2 glyph(pos.x + px(22.0f), pos.y + rowH * 0.5f);
            const float r = px(11.0f);
            const float fraction = item.framesTotal > 0
                                       ? static_cast<float>(item.framesDone) / static_cast<float>(item.framesTotal)
                                       : 0.0f;
            switch (item.status) {
            case ClipStatus::Queued:
                dl->AddCircle(glyph, r * 0.72f, style::u32(p.text3), 32, px(1.6f));
                break;
            case ClipStatus::Rendering: {
                dl->AddCircle(glyph, r * 0.80f, style::u32(p.trackOff), 32, px(2.6f));
                if (item.framesTotal == 0) {
                    ui::spinner(dl, glyph, r * 0.80f, style::u32(p.accent), px(2.6f));
                } else {
                    // A ring that fills with the clip: progress at a glance,
                    // and nothing to animate between progress lines.
                    const float shown = ui::spring(rowId ^ 0x2545F491u, fraction, 90.0f, 1.0f);
                    const float a0 = -3.14159265f * 0.5f;
                    dl->PathClear();
                    dl->PathArcTo(glyph, r * 0.80f, a0, a0 + 2.0f * 3.14159265f * std::clamp(shown, 0.02f, 1.0f), 40);
                    dl->PathStroke(style::u32(p.accent), ImDrawFlags_None, px(2.6f));
                }
                break;
            }
            case ClipStatus::Done:
                dl->AddCircleFilled(glyph, r, style::u32(p.success), 32);
                ui::drawIcon(dl, ui::Icon::Check, glyph, r * 1.15f, style::u32(p.onAccent));
                break;
            case ClipStatus::Failed:
                dl->AddCircleFilled(glyph, r, style::u32(p.danger), 32);
                ui::drawIcon(dl, ui::Icon::Alert, glyph, r * 1.2f, style::u32(p.onAccent));
                break;
            case ClipStatus::Stopped:
                dl->AddCircleFilled(glyph, r, style::u32(p.warning), 32);
                ui::drawIcon(dl, ui::Icon::Stop, glyph, r * 0.9f, style::u32(p.onAccent));
                break;
            case ClipStatus::Skipped:
                dl->AddCircle(glyph, r * 0.9f, style::u32(p.text3), 32, px(1.6f));
                ui::drawIcon(dl, ui::Icon::Skip, glyph, r * 0.95f, style::u32(p.text3));
                break;
            }

            // ---- right side: what is happening ------------------------------------------------------
            std::string status;
            std::string detail;
            ImVec4 statusColour = p.text2;
            switch (item.status) {
            case ClipStatus::Queued:
                status = "Queued";
                break;
            case ClipStatus::Rendering:
                statusColour = p.accent;
                if (item.framesTotal > 0) {
                    const ProgressLine line{item.framesDone, item.framesTotal, item.fps, item.device};
                    const double eta = etaSeconds(line);
                    status = format("%d%%", static_cast<int>(std::lround(fraction * 100.0f)));
                    if (eta >= 0.0) {
                        status += "  \xC2\xB7  " + formatDuration(eta) + " left";
                    }
                    detail = format("%u / %u frames  \xC2\xB7  %.1f fps", item.framesDone, item.framesTotal, item.fps);
                    if (!item.device.empty()) {
                        detail += "  \xC2\xB7  " + item.device;
                    }
                } else {
                    status = "Starting...";
                    detail = formatDuration(item.elapsedSec);
                }
                break;
            case ClipStatus::Done:
                status = "Done";
                statusColour = p.success;
                detail = "in " + formatDuration(item.elapsedSec);
                break;
            case ClipStatus::Failed:
                status = "Failed";
                statusColour = p.danger;
                break;
            case ClipStatus::Stopped:
                status = "Stopped";
                statusColour = p.warning;
                break;
            case ClipStatus::Skipped:
                status = "Skipped";
                detail = item.message;
                break;
            }
            const float rightW = std::min(px(230.0f), width * 0.38f);
            const float textX = pos.x + px(46.0f);
            const float nameW = std::max(px(40.0f), width - (textX - pos.x) - rightW - px(12.0f));
            const float line1 = pos.y + px(10.0f);
            const float line2 = pos.y + px(31.0f);

            // Name (bold) and its folder / error underneath.
            ImGui::PushFont(style::fonts().bold, style::kBodySize);
            const std::string name = ui::ellipsize(item.name, nameW, false);
            dl->AddText(ImVec2(textX, line1), style::u32(p.text), name.c_str());
            ImGui::PopFont();
            ImGui::PushFont(nullptr, style::kSmallSize);
            if (item.status == ClipStatus::Failed && !item.message.empty()) {
                const std::string message = ui::ellipsize(item.message, nameW + rightW * 0.5f, false);
                dl->AddText(ImVec2(textX, line2), style::u32(p.danger), message.c_str());
            } else {
                const std::string sizeText = "  \xC2\xB7  " + formatBytes(item.sizeBytes);
                const float sizeW = ImGui::CalcTextSize(sizeText.c_str()).x;
                const std::string folder = ui::ellipsize(item.folder, std::max(px(20.0f), nameW - sizeW), true);
                dl->AddText(ImVec2(textX, line2), style::u32(p.text2), (folder + sizeText).c_str());
            }

            ImGui::PopFont();

            // Status on the right (the remove button makes room on hover).
            const bool showRemove = hovered && item.status != ClipStatus::Rendering;
            const float rightEdge =
                pos.x + width - px(12.0f) - (showRemove ? ImGui::GetFrameHeight() + px(4.0f) : 0.0f);
            ImGui::PushFont(style::fonts().bold, style::kSmallSize);
            const std::string statusShown = ui::ellipsize(status, rightW, false);
            const float statusW = ImGui::CalcTextSize(statusShown.c_str()).x;
            dl->AddText(ImVec2(rightEdge - statusW, line1 + px(1.0f)), style::u32(statusColour), statusShown.c_str());
            ImGui::PopFont();
            ImGui::PushFont(nullptr, style::kSmallSize);
            if (!detail.empty()) {
                const std::string detailShown = ui::ellipsize(detail, rightW, false);
                const float detailW = ImGui::CalcTextSize(detailShown.c_str()).x;
                dl->AddText(ImVec2(rightEdge - detailW, line2), style::u32(p.text3), detailShown.c_str());
            }
            ImGui::PopFont();

            // A thin bar along the bottom of a rendering row.
            if (item.status == ClipStatus::Rendering) {
                ui::drawProgress(dl, ImVec2(textX, pos.y + rowH - px(8.0f)),
                                 ImVec2(pos.x + width - px(12.0f) - textX, px(3.0f)), rowId ^ 0x68E31DA4u, fraction,
                                 style::u32(p.accent), item.framesTotal == 0);
            }

            // ---- remove, on hover --------------------------------------------------------------------------
            if (showRemove) {
                const float b = ImGui::GetFrameHeight();
                ImGui::SetCursorScreenPos(ImVec2(pos.x + width - px(8.0f) - b, pos.y + (rowH - b) * 0.5f));
                if (ui::iconButton("##remove", ui::Icon::Close, "Remove from the queue")) {
                    removeId = item.id;
                }
                ImGui::SetCursorScreenPos(afterRow);
            }
            ImGui::PopID();
        }
    }
    clipper.End();

    // ---- changes after the loop, so the list never shifts under it -----------------------------------
    if (move && move->first != move->second) {
        m_queue.move(move->first, move->second);
    }
    if (removeId != 0) {
        m_queue.remove(removeId);
        if (m_selectedId == removeId) {
            m_selectedId = 0;
        }
    }
}

// ===========================================================================
//  Settings
// ===========================================================================

void App::drawSettings(float width) {
    const style::Palette& p = style::palette();
    ImGui::PushItemWidth(-1.0f);
    ImGui::BeginGroup();

    if (m_batch.active) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.text2);
        ImGui::PushFont(nullptr, style::kSmallSize);
        ImGui::TextWrapped("Settings are locked while the batch renders. Pause to change them for the next clips.");
        ImGui::PopFont();
        ImGui::PopStyleColor();
    }

    drawOutputCard(width);
    drawColourCard(width);
    drawMotionCard(width);
    drawEncodingCard(width);
    drawDestinationCard(width);
    drawAdvancedCard(width);
    ImGui::Dummy(ImVec2(0.0f, px(6.0f)));
    ImGui::EndGroup();
    ImGui::PopItemWidth();
}

void App::drawOutputCard(float) {
    GuiSettings& s = m_settings;
    const bool editable = !m_batch.active;
    ui::sectionHeader("Output");
    ui::beginCard("##outputCard");
    ui::segmentedChoice(
        "##mode", kModes, s.mode, ImGui::GetContentRegionAvail().x, editable,
        "Choose between a full 360-degree equirectangular video or a fixed flat (reframed) camera view.\n\n"
        "Recommendations:\n"
        "- 360 equirect: For YouTube 360, VR headsets, or further reframing in Premiere / Resolve.\n"
        "- Reframed: For standard flat 16:9 or 9:16 social videos straight from the .OSV clip.");

    if (s.mode == "equirect") {
        const float w = ui::rowLabel(
            "Size", editable,
            "Output resolution of the 2:1 equirectangular 360 stitch.\n\n"
            "Recommendations:\n"
            "- Native / 8K (7680x3840): Best sharpness for YouTube 8K 360, VR headsets, and archival.\n"
            "- 6K / 4K: Much faster exports and smaller files for mobile viewing or drafts.");
        ui::comboChoice("##equirectSize", kEquirectSizes, s.equirectSize, w, editable);
        ui::caption(s.equirectSize == "native" ? "Native keeps the camera's own resolution."
                                               : "The whole sphere, 2:1. Every 360 player and editor takes it.");
    } else {
        float w = ui::rowLabel(
            "Size", editable,
            "Resolution and aspect ratio of the reframed flat video.\n\n"
            "Recommendations:\n"
            "- 4K UHD (3840x2160): Best detail for YouTube and TV playback.\n"
            "- Full HD (1920x1080): Fast sharing and smaller files.\n"
            "- Vertical (1080x1920): Ready for Shorts, Reels, and TikTok.");
        ui::comboChoice("##reframeSize", kReframeSizes, s.reframeSize, w, editable);
        w = ui::rowLabel(
            "View", editable,
            "Virtual lens projection preset for reframing.\n\n"
            "Recommendations:\n"
            "- Wide / Dewarping: Natural action-cam look with minimal straight-line bending.\n"
            "- Ultra wide: Immersive POV for sports and tight interiors.\n"
            "- Crystal ball / Asteroid: Creative tiny-planet effects.\n"
            "- Custom field of view: Exact rectilinear FOV slider.");
        ui::comboChoice("##view", kViews, s.view, w, editable);

        // Angles, whole degrees (what the eye can tell apart in a view).
        const auto angle = [&](const char* label, const char* id, double& target, float lo, float hi, float reset,
                               const char* tip) {
            const float width = ui::rowLabel(label, editable, tip);
            float value = static_cast<float>(target);
            if (ui::slider(id, &value, lo, hi, reset, width, &degrees, editable)) {
                target = std::round(value);
            }
        };
        if (s.view == "custom") {
            angle("Field of view", "##fov", s.fov, 20.0f, 170.0f, 90.0f,
                  "Horizontal rectilinear field of view in degrees (20-170). Double-click slider to reset.\n\n"
                  "Recommendations:\n"
                  "- Natural / cinematic framing: 70-95 deg.\n"
                  "- Action POV: 100-120 deg.");
        }
        angle("Pan", "##yaw", s.yaw, -180.0f, 180.0f, 0.0f,
              "Horizontal camera heading (yaw, -180 to +180 deg). Double-click slider to reset to 0.\n\n"
              "Use to aim forward (0 deg), backward (+/-180 deg), or toward either side.");
        angle("Tilt", "##pitch", s.pitch, -90.0f, 90.0f, 0.0f,
              "Vertical camera pitch (-90 down to +90 up). Double-click slider to reset to 0.\n\n"
              "Use to level the horizon or frame subjects above/below the camera.");
        angle("Roll", "##roll", s.roll, -180.0f, 180.0f, 0.0f,
              "Camera bank/roll rotation (-180 to +180 deg). Double-click slider to reset to 0.\n\n"
              "Leave at 0 deg for a level horizon, or adjust for Dutch-angle framing.");
        if (s.yaw != 0.0 || s.pitch != 0.0 || s.roll != 0.0) {
            if (ui::button("Straighten up", ui::Icon::Retry, ui::ButtonKind::Plain, 0.0f, 0.0f, editable)) {
                s.yaw = 0.0;
                s.pitch = 0.0;
                s.roll = 0.0;
            }
        }
        ui::caption("One fixed view for the whole clip. Double-click a slider to reset it.");
    }
    ui::endCard();
}

void App::drawColourCard(float) {
    GuiSettings& s = m_settings;
    const bool editable = !m_batch.active && !s.useUserDefaults;
    ui::sectionHeader("Colour");
    ui::beginCard("##colourCard");
    if (s.useUserDefaults) {
        ui::caption("From your Premiere defaults.");
    }
    ui::segmentedChoice(
        "##color", kColors, s.color, ImGui::GetContentRegionAvail().x, editable,
        "Output colour space and HDR transfer function.\n\n"
        "Recommendations:\n"
        "- Auto: Outputs HDR10 (PQ) for D-Log M clips and SDR (Rec.709) for standard clips.\n"
        "- HDR10 (PQ): Best for YouTube HDR, HDR TVs, and Apple Vision Pro.\n"
        "- HLG: HDR that also looks natural on SDR monitors and VR headsets.\n"
        "- SDR (Rec.709): Universal compatibility for social media and non-HDR screens.");
    const char* note = "D-Log M clips come out HDR10. SDR clips stay SDR.";
    if (s.color == "pq") {
        note = "Rec.2100 PQ: what YouTube HDR and HDR TVs expect.";
    } else if (s.color == "hlg") {
        note = "Rec.2100 HLG: HDR that still looks right on an SDR screen.";
    } else if (s.color == "709") {
        note = "Rec.709: plays right everywhere.";
    }
    ui::caption(note);
    if (s.color != "709") {
        const float w = ui::rowLabel(
            "HDR style", editable,
            "Tone-mapping curve used when rendering HDR10 (PQ) or HLG from D-Log M.\n\n"
            "Recommendations:\n"
            "- Sunny outdoor scenes: ACES 2 Bright (vibrant highlights).\n"
            "- Indoor / high-contrast / night: ACES 2 Detailed (preserves highlight & shadow texture).\n"
            "- Broadcast / neutral grading: BT.2408 Natural, Punchy, or Neutral.");
        ui::comboChoice("##tone", kTones, s.tone, w, editable);
    }
    if (s.color == "709" || s.color == "auto") {
        const float w = ui::rowLabel(
            "SDR look", editable,
            "Colour rendering style for Rec.709 SDR outputs.\n\n"
            "Recommendations:\n"
            "- Ready-to-share punchy colour: DJI Studio.\n"
            "- Neutral / balanced base for further grading: Standard.");
        ui::comboChoice("##look", kLooks, s.look, w, editable);
    }
    ui::endCard();
}

void App::drawMotionCard(float) {
    GuiSettings& s = m_settings;
    const bool editable = !m_batch.active;
    const bool own = editable && !s.useUserDefaults;
    ui::sectionHeader("Motion and stitch");
    ui::beginCard("##motionCard");
    const float w = ui::rowLabel(
        "Stabilisation", own,
        "Gyro-based camera stabilisation applied during stitching.\n\n"
        "Recommendations:\n"
        "- Smooth + horizon lock (default): Best all-rounder for walking, travel, and VR comfort.\n"
        "- Horizon lock: Keeps the horizon level while following your turns immediately.\n"
        "- Direction lock: Locks compass heading as well (great for vehicles or steady POV).\n"
        "- Smooth: Softens jitter without forcing a flat horizon (aerial / rollercoasters).\n"
        "- Off: Raw unstabilised tripod or locked-mount footage.");
    ui::comboChoice("##stab", kStabs, s.stab, w, own);
    ui::toggleRow(
        "Remove sun ghosts", &s.flare, own,
        "Detects and suppresses internal lens flare / sun-ghost artifacts opposite bright light sources.\n\n"
        "Recommendations:\n"
        "- Outdoor sunny shoots: On (default).\n"
        "- Indoor / night scenes or testing raw lens output: Off (slightly faster).");
    ui::hairline();
    ui::toggleRow(
        "Use my Premiere defaults", &s.useUserDefaults, editable,
        "Loads your saved Source Settings defaults from Premiere / Resolve (%APPDATA%\\OpenOSV\\defaults.json) via --use-user-defaults.\n\n"
        "Recommendations:\n"
        "- On: Guarantees batch renders match your NLE plug-in look, stabilisation, and Native size.\n"
        "- Off: Uses the exact Colour and Motion controls configured in OpenOSV Studio.");
    ui::caption(s.useUserDefaults
                    ? "Colour, stabilisation and sun ghosts follow the Source Settings you saved as Premiere's "
                      "default. So does Native size."
                    : "Off: every render uses exactly what is set here.");
    ui::endCard();
}

void App::drawEncodingCard(float) {
    const style::Palette& p = style::palette();
    GuiSettings& s = m_settings;
    const bool editable = !m_batch.active;
    const bool video = outputIsVideo(s);
    ui::sectionHeader("Encoding");
    ui::beginCard("##encodingCard");
    if (!video) {
        ui::caption("The file name has no video extension, so frames are written as stills.");
    }
    const bool on = editable && video;

    // ---- encoder: auto (what the probe found) or a fixed one -------------------------------------
    float w = ui::rowLabel(
        "Encoder", on,
        "HEVC (10-bit H.265) video encoder used by FFmpeg.\n\n"
        "Recommendations:\n"
        "- Fast GPU exports: NVIDIA NVENC, AMD AMF, or Intel Quick Sync.\n"
        "- Archival / smallest file at highest quality: CPU (x265) (much slower).\n"
        "- Auto picks the best working hardware encoder found on this PC.");
    const auto labelFor = [&](const Choice& c) -> std::string {
        if (std::string_view(c.token) == "auto") {
            if (!m_haveTools || m_toolchain.probing()) {
                return "Auto  \xC2\xB7  testing...";
            }
            if (m_tools.caps.autoCodec.empty()) {
                return "Auto  \xC2\xB7  osvtool's choice";
            }
            return std::string("Auto  \xC2\xB7  ") + choiceLabel(kCodecs, m_tools.caps.autoCodec);
        }
        return c.label;
    };
    const Choice* current = &kCodecs[0];
    for (const Choice& c : kCodecs) {
        if (s.codec == c.token) {
            current = &c;
        }
    }
    ImGui::BeginDisabled(!on);
    if (ui::beginCombo("##codec", labelFor(*current).c_str(), w, on)) {
        for (const Choice& c : kCodecs) {
            const bool selected = s.codec == c.token;
            const bool listed = std::string_view(c.token) == "auto" || !m_haveTools ||
                                std::find(m_tools.hevcEncoders.begin(), m_tools.hevcEncoders.end(), c.token) !=
                                    m_tools.hevcEncoders.end();
            std::string label = labelFor(c);
            if (!listed) {
                label += "  (not in this FFmpeg)";
            }
            ImGui::PushStyleColor(ImGuiCol_Text, listed ? p.text : p.text3);
            if (ImGui::Selectable(label.c_str(), selected)) {
                if (s.codec != c.token) {
                    s.codec = c.token;
                    if (m_toolchain.probing()) {
                        m_reprobe = true;
                    } else {
                        m_toolchain.start(s);
                    }
                }
            }
            ImGui::PopStyleColor();
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();

    // ---- encoder GPU (for hardware encoders: AMF / NVENC / QSV) -----------------------------------
    const std::string activeCodec = effectiveCodec(s, m_tools.caps);
    const bool isAmf = activeCodec.find("amf") != std::string::npos;
    const bool isNvenc = activeCodec.find("nvenc") != std::string::npos;
    const bool isQsv = activeCodec.find("qsv") != std::string::npos;
    const bool isX265 = activeCodec == "libx265";
    if (isAmf || isNvenc || isQsv) {
        const auto encGpuLabel = [&](const Choice& c) -> std::string {
            if (c.token[0] == '\0') {
                if (isAmf) {
                    const DxgiAdapterInfo* bestAmd = nullptr;
                    for (const DxgiAdapterInfo& a : m_tools.caps.dxgiAdapters) {
                        if (a.vendorId == 0x1002u && (!bestAmd || a.vramMB > bestAmd->vramMB)) {
                            bestAmd = &a;
                        }
                    }
                    if (bestAmd) {
                        return format("Auto  \xC2\xB7  [%d] %s (%.1f GB)", bestAmd->index, bestAmd->name.c_str(),
                                      static_cast<double>(bestAmd->vramMB) / 1024.0);
                    }
                    return "Auto (Discrete AMD GPU)";
                }
                if (isQsv) {
                    for (const DxgiAdapterInfo& a : m_tools.caps.dxgiAdapters) {
                        if (a.vendorId == 0x8086u) {
                            return format("Auto  \xC2\xB7  [%d] %s", a.index, a.name.c_str());
                        }
                    }
                    return "Auto (Default QSV GPU)";
                }
                if (isNvenc && m_tools.caps.cudaDevices.size() == 1) {
                    return format("Auto  \xC2\xB7  [%d] %s", m_tools.caps.cudaDevices.front().index,
                                  m_tools.caps.cudaDevices.front().name.c_str());
                }
                return "Auto (Default NVENC GPU)";
            }
            const int idx = std::atoi(c.token);
            if (isNvenc) {
                for (const GpuDeviceInfo& g : m_tools.caps.cudaDevices) {
                    if (g.index == idx) {
                        return format("[%d] %s", g.index, g.name.c_str());
                    }
                }
                return c.label;
            }
            for (const DxgiAdapterInfo& a : m_tools.caps.dxgiAdapters) {
                if (a.index == idx) {
                    return format("[%d] %s (%.1f GB)", a.index, a.name.c_str(),
                                  static_cast<double>(a.vramMB) / 1024.0);
                }
            }
            return c.label;
        };
        const Choice* curEncGpu = &kGpuIndices[0];
        for (const Choice& c : kGpuIndices) {
            if (s.encoderGpu == c.token) {
                curEncGpu = &c;
            }
        }
        const float egw = ui::rowLabel(
            "Encoder GPU", on,
            "Selects which GPU hardware encoder handles compression on multi-GPU or hybrid-laptop systems.\n\n"
            "Recommendations:\n"
            "- Leave on Auto to prefer your discrete GPU automatically.\n"
            "- Pick a specific GPU if you want to offload encoding to an iGPU or second card.");
        ImGui::BeginDisabled(!on);
        if (ui::beginCombo("##encoderGpu", encGpuLabel(*curEncGpu).c_str(), egw, on)) {
            for (const Choice& c : kGpuIndices) {
                if (c.token[0] != '\0') {
                    const int idx = std::atoi(c.token);
                    if (isNvenc && !m_tools.caps.cudaDevices.empty()) {
                        const bool exists = std::any_of(
                            m_tools.caps.cudaDevices.begin(), m_tools.caps.cudaDevices.end(),
                            [idx](const GpuDeviceInfo& g) { return g.index == idx; });
                        if (!exists) {
                            continue;
                        }
                    } else if ((isAmf || isQsv) && !m_tools.caps.dxgiAdapters.empty()) {
                        const bool exists = std::any_of(
                            m_tools.caps.dxgiAdapters.begin(), m_tools.caps.dxgiAdapters.end(),
                            [idx](const DxgiAdapterInfo& a) { return a.index == idx; });
                        if (!exists) {
                            continue;
                        }
                    } else if (idx > 3) {
                        continue;
                    }
                }
                const bool selected = s.encoderGpu == c.token;
                if (ImGui::Selectable(encGpuLabel(c).c_str(), selected)) {
                    const bool changed = (s.encoderGpu != c.token);
                    s.encoderGpu = c.token;
                    // Clear legacy fields so the unified selector is the single source of truth.
                    s.amfAdapter.clear();
                    s.nvencGpu.clear();
                    if (changed) {
                        if (m_toolchain.probing()) {
                            m_reprobe = true;
                        } else {
                            m_toolchain.start(s);
                        }
                    }
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
    }

    // ---- quality ----------------------------------------------------------------------------------
    w = ui::rowLabel(
        "Quality", on,
        "Target visual quality passed to the encoder (NVENC CQ, AMF CQP/QVBR, QSV Global Quality, x265 CRF). Lower values preserve more detail at higher bitrates.\n\n"
        "Recommendations:\n"
        "- Archival / re-editing master: 14-16\n"
        "- High-quality 8K 360 / YouTube HDR: 18-20\n"
        "- Balanced VR / sharing: 21-24\n"
        "- Compact files / quick previews: 25-28");
    float crf = static_cast<float>(s.crf);
    if (ui::slider("##crf", &crf, 10.0f, 35.0f, 18.0f, w, &qualityLabel, on)) {
        s.crf = static_cast<int>(std::lround(crf));
    }
    ui::caption("Lower is better and bigger. 18 looks like the source.");

    // ---- codec-specific FFmpeg tuning (passed via env vars, no cmd.exe quoting) -------------------
    const auto comboRow = [&](const char* label, const char* id, std::span<const Choice> choices, std::string& val,
                              bool enabled, const char* tip = nullptr) {
        const float cw = ui::rowLabel(label, enabled, tip);
        ImGui::BeginDisabled(!enabled);
        if (ui::beginCombo(id, choiceLabel(choices, val), cw, enabled)) {
            for (const Choice& c : choices) {
                const bool selected = val == c.token;
                if (ImGui::Selectable(c.label, selected)) {
                    val = c.token;
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
    };

    if (isAmf || isNvenc || isQsv || isX265) {
        ui::hairline();
        const ImVec2 hPos = ImGui::GetCursorScreenPos();
        const float hAvail = ImGui::GetContentRegionAvail().x;
        const float hHeight = ImGui::GetFrameHeight();
        if (ImGui::InvisibleButton("##encoderTuningHeader", ImVec2(hAvail, hHeight))) {
            s.encoderTuningOpen = !s.encoderTuningOpen;
        }
        const bool hHovered = ImGui::IsItemHovered();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ui::drawIcon(dl, s.encoderTuningOpen ? ui::Icon::ChevronDown : ui::Icon::ChevronRight,
                     ImVec2(hPos.x + px(8.0f), hPos.y + hHeight * 0.5f), px(11.0f),
                     style::u32(hHovered ? p.text : p.text2));
        const char* tuningTitle = isAmf     ? "AMD AMF tuning"
                                  : isNvenc ? "NVIDIA NVENC tuning"
                                  : isQsv   ? "Intel QSV tuning"
                                            : "Software x265 tuning";
        ImGui::PushFont(style::fonts().bold, style::kSmallSize);
        const ImVec2 titleSz = ImGui::CalcTextSize(tuningTitle);
        dl->AddText(ImVec2(hPos.x + px(20.0f), hPos.y + (hHeight - titleSz.y) * 0.5f),
                    style::u32(hHovered ? p.text : p.text2), tuningTitle);
        ImGui::PopFont();

        const EncoderCaps& ec = m_tools.caps.encoder;
        if (s.encoderTuningOpen && isAmf) {
            const bool allowUsageHq = !ec.probedAmf || ec.amfUsageHq;
            const bool allowPa = !ec.probedAmf || ec.amfPreanalysis;
            const bool allowQvbr = !ec.probedAmf || ec.amfQvbr;
            const bool allowHqvbr = !ec.probedAmf || ec.amfHqvbr;
            const bool allowBf = !ec.probedAmf || ec.amfBFrames;

            if (ui::button("Reset", ui::Icon::Retry, ui::ButtonKind::Plain, 0.0f, 0.0f, on)) {
                s.encoderGpu.clear();
                s.amfAdapter.clear();
                s.amfQuality.clear();
                s.amfUsage.clear();
                s.amfRc = "cqp";
                s.amfBitrateMbps = 0;
                s.amfMaxrateMbps = 0;
                s.amfBufsizeMbps = 0;
                s.amfVbaq.clear();
                s.amfPreanalysis.clear();
                s.amfPaLookahead = 0;
                s.amfHighMotionBoost.clear();
                s.amfPreencode.clear();
                s.amfGop = 0;
                s.amfBFrames.clear();
                s.amfExtra.clear();
            }

            comboRow("Quality preset", "##amfQuality", kAmfQualities, s.amfQuality, on,
                     "Controls AMF motion-search depth and compression effort.\n\n"
                     "Recommendations:\n"
                     "- Final 8K 360 / YouTube / archival: High Quality or Quality.\n"
                     "- Balanced speed and quality: Balanced.\n"
                     "- Fast drafts or previews: Speed.");
            // Filtered Usage combo (hides High Quality on GPUs that reject it for 10-bit HEVC).
            {
                const float uw = ui::rowLabel(
                    "Usage", on,
                    "Hardware tuning profile for AMF's internal encoding pipeline.\n\n"
                    "Recommendations:\n"
                    "- General 8K 360 exports: Default or Transcoding (most reliable across RDNA generations).\n"
                    "- Maximum quality (RDNA 3/4 where supported): High Quality.\n"
                    "- Low-latency workflows: Low Latency HQ.");
                ImGui::BeginDisabled(!on);
                if (ui::beginCombo("##amfUsage", choiceLabel(kAmfUsages, s.amfUsage), uw, on)) {
                    for (const Choice& c : kAmfUsages) {
                        if (!allowUsageHq && std::string_view(c.token) == "high_quality") {
                            continue;
                        }
                        const bool selected = s.amfUsage == c.token;
                        if (ImGui::Selectable(c.label, selected)) {
                            s.amfUsage = c.token;
                        }
                        if (selected) {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::EndDisabled();
            }
            // Filtered Rate control combo (only exposes modes verified to work on this GPU).
            {
                const float rw = ui::rowLabel(
                    "Rate control", on,
                    "Determines how AMF distributes bitrate across frames.\n\n"
                    "Recommendations:\n"
                    "- CQP: Consistent frame quality driven by the Quality slider (no bitrate cap; great for mastering).\n"
                    "- VBR Peak: Obeys Target/Max Mbps caps cleanly (best for controlled 8K 360 file sizes, especially on RX 6000 / RDNA 2).\n"
                    "- QVBR / HQVBR (RDNA 3/4): Quality-targeted VBR with adaptive bitrate limits.");
                ImGui::BeginDisabled(!on);
                if (ui::beginCombo("##amfRc", choiceLabel(kAmfRcs, s.amfRc), rw, on)) {
                    for (const Choice& c : kAmfRcs) {
                        if (!allowQvbr && std::string_view(c.token) == "qvbr") {
                            continue;
                        }
                        if (!allowHqvbr && std::string_view(c.token) == "hqvbr") {
                            continue;
                        }
                        const bool selected = s.amfRc == c.token;
                        if (ImGui::Selectable(c.label, selected)) {
                            s.amfRc = c.token;
                        }
                        if (selected) {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::EndDisabled();
            }
            if (s.amfRc == "hqvbr" || s.amfRc == "vbr_peak") {
                const float bw = ui::rowLabel(
                    "Target (Mbps)", on,
                    "Average target bitrate (-b:v) in megabits per second.\n\n"
                    "Recommendations:\n"
                    "- 8K 360 HLG/PQ final export: 120-150 Mbps.\n"
                    "- 8K 360 archival / high-motion: 160-220 Mbps.\n"
                    "- 4K 360 or reframed 4K: 45-80 Mbps.\n"
                    "- 1080p reframed: 15-25 Mbps.");
                ImGui::SetNextItemWidth(bw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##amfBitrate", &s.amfBitrateMbps, 0, 0)) {
                    s.amfBitrateMbps = std::clamp(s.amfBitrateMbps, 0, 500);
                }
                ImGui::EndDisabled();
                if (s.amfBitrateMbps == 0) {
                    ui::caption("0 = Auto. Set Target (e.g. 120\xE2\x80\x93" "200 Mbps for 8K 360) or FFmpeg uses a low default.");
                }
            }
            if (s.amfRc == "hqvbr" || s.amfRc == "vbr_peak" || s.amfRc == "qvbr") {
                const float mw = ui::rowLabel(
                    "Max (Mbps)", on,
                    "Peak bitrate ceiling (-maxrate) allowed during complex or fast-motion scenes.\n\n"
                    "Recommendations:\n"
                    "- Set ~1.3x-1.6x Target so action scenes do not starve (e.g. 200 Mbps Max for 120-150 Mbps Target at 8K 360).\n"
                    "- For strict VR headset playback limits: 150-200 Mbps.");
                ImGui::SetNextItemWidth(mw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##amfMaxrate", &s.amfMaxrateMbps, 0, 0)) {
                    s.amfMaxrateMbps = std::clamp(s.amfMaxrateMbps, 0, 500);
                }
                ImGui::EndDisabled();
                const float bfw = ui::rowLabel(
                    "Buffer (Mbps)", on,
                    "VBV decoder buffer size (-bufsize) controlling how long bitrate spikes may last.\n\n"
                    "Recommendations:\n"
                    "- General 8K 360: 1.0x-1.5x Max (e.g. 200-300 Mbps).\n"
                    "- Tighter bitrate control for streaming/VR players: equal to Max.");
                ImGui::SetNextItemWidth(bfw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##amfBufsize", &s.amfBufsizeMbps, 0, 0)) {
                    s.amfBufsizeMbps = std::clamp(s.amfBufsizeMbps, 0, 500);
                }
                ImGui::EndDisabled();
                ui::caption("Bitrates in Mbps (0 = Auto, max 500).");
            }
            if (s.amfRc != "cqp") {
                comboRow("VBAQ", "##amfVbaq", kTriState, s.amfVbaq, on,
                         "Variance-Based Adaptive Quantization allocates extra bits to smooth gradients and dark shadows.\n\n"
                         "Recommendations:\n"
                         "- HDR, skies, and night/low-light 360: On (reduces banding).\n"
                         "- Fast drafts or strict bitrate testing: Auto or Off.");
                comboRow("High-motion boost", "##amfHighMotion", kTriState, s.amfHighMotionBoost, on,
                         "Dynamically increases bit allocation during rapid camera movement or high-action motion.\n\n"
                         "Recommendations:\n"
                         "- Sports, walking, vehicles, and handheld 360: On.\n"
                         "- Static tripod shots: Auto or Off.");
                comboRow("Pre-encode", "##amfPreencode", kTriState, s.amfPreencode, on,
                         "Runs a quick pre-pass before encoding to improve bitrate distribution and scene-cut handling.\n\n"
                         "Recommendations:\n"
                         "- Final exports (VBR Peak / QVBR / HQVBR): On.\n"
                         "- Maximum encode speed: Off.");
            }
            if (allowPa) {
                comboRow("Pre-analysis", "##amfPreanalysis", kTriState, s.amfPreanalysis, on,
                         "Multi-frame lookahead analysis on RDNA 3/4 GPUs for smarter bit allocation and scene-change detection.\n\n"
                         "Recommendations:\n"
                         "- Final 8K 360 / archival exports: On.\n"
                         "- Maximum speed / lower VRAM usage: Off.");
                if (s.amfPreanalysis == "true") {
                    const float pw = ui::rowLabel(
                        "PA lookahead", on,
                        "Number of future frames analyzed by Pre-analysis (-pa_lookahead_buffer_depth).\n\n"
                        "Recommendations:\n"
                        "- Final quality exports: 16-32 frames.\n"
                        "- Faster turnaround / lower VRAM: 8-16 frames.");
                    float pa = static_cast<float>(s.amfPaLookahead);
                    if (ui::slider("##amfPaLookahead", &pa, 0.0f, 41.0f, 16.0f, pw, &gopOrAutoLabel, on)) {
                        s.amfPaLookahead = static_cast<int>(std::lround(pa));
                    }
                }
            }
            {
                const float gw = ui::rowLabel(
                    "GOP length", on,
                    "Frames between keyframes (-g). Longer GOPs compress better; shorter GOPs scrub and seek faster.\n\n"
                    "Recommendations:\n"
                    "- YouTube / VR players (30 or 60 fps): 60 frames.\n"
                    "- Heavy NLE timeline editing: 30 frames (or 1x fps).\n"
                    "- Smaller archival files: 120-240 frames (or Auto).");
                float gop = static_cast<float>(s.amfGop);
                if (ui::slider("##amfGop", &gop, 0.0f, 300.0f, 60.0f, gw, &gopOrAutoLabel, on)) {
                    s.amfGop = static_cast<int>(std::lround(gop));
                }
            }
            if (allowBf) {
                comboRow("B-frames", "##amfBf", kAmfBFrames, s.amfBFrames, on,
                         "Consecutive bidirectional frames (-bf) that improve compression efficiency.\n\n"
                         "Recommendations:\n"
                         "- Maximum compatibility / fast NLE scrubbing: 0.\n"
                         "- Smaller YouTube / archival files (RDNA 3/4): 2.");
            }

            const float fw = ui::rowLabel(
                "Extra flags", on,
                "Additional raw FFmpeg encoder options appended via OPENOSV_AMF_EXTRA.\n\n"
                "Leave empty unless overriding specific hevc_amf flags.");
            ImGui::SetNextItemWidth(fw);
            ImGui::BeginDisabled(!on);
            ImGui::PushFont(style::fonts().mono, style::kMonoSize);
            ImGui::InputTextWithHint("##amfExtra", "-pix_fmt p010le", &s.amfExtra);
            ImGui::PopFont();
            ImGui::EndDisabled();
            if (ec.probedAmf) {
                std::string hidden;
                const auto addHidden = [&](const char* name) {
                    if (!hidden.empty()) {
                        hidden += ", ";
                    }
                    hidden += name;
                };
                if (!ec.amfQvbr) addHidden("QVBR");
                if (!ec.amfHqvbr) addHidden("HQVBR");
                if (!ec.amfPreanalysis) addHidden("Pre-analysis");
                if (!ec.amfUsageHq) addHidden("Usage HQ");
                if (!ec.amfBFrames) addHidden("B-frames");
                if (hidden.empty()) {
                    ui::caption("All 10-bit AMF features supported on this GPU.");
                } else {
                    ui::caption(("Hidden (unsupported on this GPU for 10-bit HEVC): " + hidden + ".").c_str());
                }
            } else {
                ui::caption("Appended after the controls above via OPENOSV_AMF_EXTRA (no cmd.exe quoting).");
            }
        } else if (s.encoderTuningOpen && isNvenc) {
            const bool allowUhq = !ec.probedNvenc || ec.nvencTuneUhq;
            const bool allowBf = !ec.probedNvenc || ec.nvencBFrames;
            const bool allowTaq = !ec.probedNvenc || ec.nvencTemporalAq;
            const bool allowSplit = !ec.probedNvenc || ec.nvencSplitEncode;

            if (ui::button("Reset", ui::Icon::Retry, ui::ButtonKind::Plain, 0.0f, 0.0f, on)) {
                s.nvencPreset = "p7";
                s.nvencTune = "hq";
                s.nvencRc = "vbr";
                s.nvencBitrateMbps = 0;
                s.nvencMaxrateMbps = 0;
                s.nvencBufsizeMbps = 0;
                s.nvencMultipass = "fullres";
                s.nvencSplitEncode.clear();
                s.nvencLookahead = 32;
                s.nvencSpatialAq = true;
                s.nvencAqStrength = 8;
                s.nvencTemporalAq = false;
                s.nvencBFrames = allowBf ? "2" : "0";
                s.nvencBRefMode.clear();
                s.nvencGop = 100;
                s.encoderGpu.clear();
                s.nvencGpu.clear();
                s.nvencExtra.clear();
            }

            comboRow("Preset", "##nvencPreset", kNvencPresets, s.nvencPreset, on,
                     "Controls NVENC search depth and quality-vs-speed trade-off (p1 fastest to p7 best).\n\n"
                     "Recommendations:\n"
                     "- Final 8K 360 / YouTube HDR / archival: p7 (default).\n"
                     "- Faster daily exports with minimal loss: p5 or p6.\n"
                     "- Quick rough previews: p3 or p4.");
            // Filtered Tune combo (hides UHQ on pre-RTX 40 GPUs).
            {
                const float tw = ui::rowLabel(
                    "Tune", on,
                    "Optimizes NVENC's internal encoding strategy for quality, latency, or lossless output.\n\n"
                    "Recommendations:\n"
                    "- General 8K 360 exports: HQ (default; fastest and lowest VRAM, stays 100% in VRAM on 8 GB GPUs).\n"
                    "- Maximum compression efficiency & fine detail (RTX 40/50, 10-12+ GB VRAM at 8K): UHQ (requires 4 B-frames and ~9-10 GB VRAM at 8K; on 12 GB GPUs osvtool auto-caps Lookahead, while on 8 GB GPUs HQ is ~15% faster with zero paging and UHQ auto-disables Lookahead).\n"
                    "- Lossless intermediate master: Lossless (very large files).");
                ImGui::BeginDisabled(!on);
                if (ui::beginCombo("##nvencTune", choiceLabel(kNvencTunes, s.nvencTune), tw, on)) {
                    for (const Choice& c : kNvencTunes) {
                        if (!allowUhq && std::string_view(c.token) == "uhq") {
                            continue;
                        }
                        const bool selected = s.nvencTune == c.token;
                        if (ImGui::Selectable(c.label, selected)) {
                            s.nvencTune = c.token;
                            if (s.nvencTune == "uhq") {
                                s.nvencBFrames = "4";
                            }
                        }
                        if (selected) {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::EndDisabled();
            }
            if (s.nvencTune == "uhq" && s.nvencBFrames != "4") {
                s.nvencBFrames = "4";
            }
            comboRow("Rate control", "##nvencRc", kNvencRcs, s.nvencRc, on,
                     "Controls how NVENC targets visual quality across scenes.\n\n"
                     "Recommendations:\n"
                     "- VBR (CQ quality): Adapts bitrate to motion and detail using the Quality slider (recommended for almost all renders). Leave Target at 0 for pure CQ, or set Max/Buffer for capped CQ.\n"
                     "- ConstQP: Locks a fixed quantizer on every frame (predictable quality for testing or mastering, larger files).");
            if (s.nvencRc == "vbr") {
                const float bw = ui::rowLabel(
                    "Target (Mbps)", on,
                    "Average target bitrate (-b:v) in megabits per second. Leave at 0 for quality-driven CQ (-b:v 0).\n\n"
                    "Recommendations:\n"
                    "- General 8K 360 / HDR (CQ quality): 0 (recommended — lets NVENC follow the Quality slider).\n"
                    "- Fixed-budget 8K 360 VBR: 120-150 Mbps (with Max ~200 Mbps).\n"
                    "- 4K 360 or reframed 4K: 45-80 Mbps.");
                ImGui::SetNextItemWidth(bw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##nvencBitrate", &s.nvencBitrateMbps, 0, 0)) {
                    s.nvencBitrateMbps = std::clamp(s.nvencBitrateMbps, 0, 500);
                }
                ImGui::EndDisabled();
                const float mw = ui::rowLabel(
                    "Max (Mbps)", on,
                    "Peak bitrate ceiling (-maxrate) allowed during noisy, complex, or fast-motion scenes.\n\n"
                    "Recommendations:\n"
                    "- Uncapped archival CQ: 0 (no ceiling; noisy 8K scenes can spike >200 Mbps).\n"
                    "- Capped CQ for VR headsets (Quest / Vision Pro) & predictable sizes: 150-200 Mbps (keep Target at 0).\n"
                    "- Target VBR: ~1.3x-1.6x Target.");
                ImGui::SetNextItemWidth(mw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##nvencMaxrate", &s.nvencMaxrateMbps, 0, 0)) {
                    s.nvencMaxrateMbps = std::clamp(s.nvencMaxrateMbps, 0, 500);
                }
                ImGui::EndDisabled();
                const float bfw = ui::rowLabel(
                    "Buffer (Mbps)", on,
                    "VBV decoder buffer size (-bufsize) controlling how long peak bitrate bursts may last.\n\n"
                    "Recommendations:\n"
                    "- Uncapped CQ: 0 (Auto).\n"
                    "- Capped CQ / general 8K 360: 1.0x-1.5x Max (e.g. 200-300 Mbps for 200 Mbps Max).\n"
                    "- Strict VR headset playback limits: equal to Max.");
                ImGui::SetNextItemWidth(bfw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##nvencBufsize", &s.nvencBufsizeMbps, 0, 0)) {
                    s.nvencBufsizeMbps = std::clamp(s.nvencBufsizeMbps, 0, 500);
                }
                ImGui::EndDisabled();
                ui::caption("Bitrates in Mbps (0 = Uncapped / Auto, max 500). Leave Target at 0 for CQ quality.");
            }
            comboRow("Multipass", "##nvencMultipass", kNvencMultipasses, s.nvencMultipass, on,
                     "Performs a second frame pass to refine bitrate and macroblock allocation.\n\n"
                     "Recommendations:\n"
                     "- Final 8K 360 / archival exports: Full-res (2-pass).\n"
                     "- Balanced speed and quality: Quarter-res (2-pass).\n"
                     "- Fastest draft encodes: Disabled (1-pass).");
            if (allowSplit) {
                comboRow("Split-frame encode", "##nvencSplitEncode", kNvencSplitEncodeModes, s.nvencSplitEncode, on,
                         "Splits each 4K/8K frame horizontally across multiple hardware NVENC engines simultaneously (-split_encode_mode).\n\n"
                         "Recommendations:\n"
                         "- Dual/Triple-NVENC GPUs (RTX 4070 Ti / 4080 / 4090 / 5070 Ti / 5080 / 5090): Forced (All NVENCs) — unlocks ~60%+ faster 8K p7 / fullres encodes because Auto leaves extra NVENC engines idle on p7 fullres.\n"
                         "- Single-NVENC GPUs (RTX 30xx, 4060, 4070, 5070): Auto.\n"
                         "- Troubleshooting or strict single-tile compatibility: Disabled.");
            }
            {
                const float lw = ui::rowLabel(
                    "Lookahead", on,
                    "Buffers future frames (-rc-lookahead) to improve scene-cut detection, adaptive B-frames, and rate control.\n\n"
                    "Recommendations:\n"
                    "- Final exports & high-motion 360 (Tune HQ): 24-32 frames on 12+ GB GPUs, 12-16 frames on 8 GB GPUs (osvtool auto-caps Lookahead from free VRAM).\n"
                    "- 8K Tune UHQ on 12 GB GPUs (RTX 4070 Ti / 4070 Super): 12-16 frames (auto-capped to 0 on 8 GB GPUs).\n"
                    "- Off (0): Lowest VRAM and latency.");
                float la = static_cast<float>(s.nvencLookahead);
                if (ui::slider("##nvencLookahead", &la, 0.0f, 32.0f, 32.0f, lw, &framesOrOffLabel, on)) {
                    s.nvencLookahead = static_cast<int>(std::lround(la));
                }
            }
            ui::toggleRow(
                "Spatial AQ", &s.nvencSpatialAq, on,
                "Redistributes bits within each frame toward smooth regions (skies, dark shadows) to prevent banding and blocking.\n\n"
                "Recommendations:\n"
                "- 360 skies, HDR, and night footage: On (default).\n"
                "- Disable only when matching strict PSNR/metric tests.");
            if (s.nvencSpatialAq) {
                const float aqw = ui::rowLabel(
                    "AQ strength", on,
                    "How aggressively Spatial AQ shifts bits from complex texture to smooth areas (1-15).\n\n"
                    "Recommendations:\n"
                    "- General 8K 360 / HDR: 8 (balanced default).\n"
                    "- Night / dark skies with banding: 10-12.\n"
                    "- Bright daytime foliage / fine detail priority: 5-7.");
                float aq = static_cast<float>(s.nvencAqStrength);
                if (ui::slider("##nvencAqStrength", &aq, 1.0f, 15.0f, 8.0f, aqw, &intSliderLabel, on)) {
                    s.nvencAqStrength = static_cast<int>(std::lround(aq));
                }
            }
            if (allowTaq) {
                ui::toggleRow(
                    "Temporal AQ", &s.nvencTemporalAq, on,
                    "Shifts bits across frames toward static or slow-moving details (requires Lookahead > 0).\n\n"
                    "Recommendations:\n"
                    "- Tripod 360, slow pans, talking-head reframes: On.\n"
                    "- Fast handheld action / sports: Off (avoids starving moving subjects).");
            }
            if (allowBf) {
                const bool bfEditable = on && s.nvencTune != "uhq";
                comboRow("B-frames", "##nvencBf", kNvencBFrames, s.nvencBFrames, bfEditable,
                         "Consecutive bidirectional frames (-bf) that significantly reduce file size at equal quality.\n\n"
                         "Recommendations:\n"
                         "- YouTube / VR / general exports: 2 (default).\n"
                         "- Tune UHQ (RTX 40/50): locked to 4 (required by NVIDIA NVENC UHQ hardware).\n"
                         "- Ultra-snappy NLE timeline scrubbing: 0 (with Tune HQ).");
                comboRow("B-ref mode", "##nvencBRef", kNvencBRefModes, s.nvencBRefMode, on,
                         "Allows B-frames to be used as references for other frames, improving compression efficiency.\n\n"
                         "Recommendations:\n"
                         "- YouTube / VR / archival: Middle (or Auto).\n"
                         "- Maximum playback compatibility on older devices: Disabled.");
            }
            {
                const float gw = ui::rowLabel(
                    "GOP length", on,
                    "Frames between keyframes (-g). Longer GOPs shrink files; shorter GOPs improve seeking and editing.\n\n"
                    "Recommendations:\n"
                    "- YouTube / VR playback: 60-100 frames (default 100).\n"
                    "- NLE editing (Premiere / Resolve): 30-60 frames.\n"
                    "- Compact archival files: 120-240 frames.");
                float gop = static_cast<float>(s.nvencGop);
                if (ui::slider("##nvencGop", &gop, 0.0f, 300.0f, 100.0f, gw, &gopOrAutoLabel, on)) {
                    s.nvencGop = static_cast<int>(std::lround(gop));
                }
            }

            const float nw = ui::rowLabel(
                "Extra flags", on,
                "Additional raw FFmpeg encoder options appended via OPENOSV_NVENC_EXTRA (e.g. -tf_level 4 for RTX 40/50 temporal filtering).\n\n"
                "Leave empty for normal renders.");
            ImGui::SetNextItemWidth(nw);
            ImGui::BeginDisabled(!on);
            ImGui::PushFont(style::fonts().mono, style::kMonoSize);
            ImGui::InputTextWithHint("##nvencExtra", "-nonref_p 1 -tf_level 4", &s.nvencExtra);
            ImGui::PopFont();
            ImGui::EndDisabled();
            if (ec.probedNvenc) {
                std::string hidden;
                const auto addHidden = [&](const char* name) {
                    if (!hidden.empty()) {
                        hidden += ", ";
                    }
                    hidden += name;
                };
                if (!ec.nvencTuneUhq) addHidden("Tune UHQ");
                if (!ec.nvencBFrames) addHidden("B-frames");
                if (!ec.nvencTemporalAq) addHidden("Temporal AQ");
                if (!ec.nvencSplitEncode) addHidden("Split-frame encode");
                if (hidden.empty()) {
                    ui::caption("All 10-bit NVENC features supported on this GPU.");
                } else {
                    ui::caption(("Hidden (unsupported on this GPU for 10-bit HEVC): " + hidden + ".").c_str());
                }
            } else {
                ui::caption("Appended after the controls above via OPENOSV_NVENC_EXTRA (no cmd.exe quoting).");
            }
        } else if (s.encoderTuningOpen && isQsv) {
            const bool allowLowPower = !ec.probedQsv || ec.qsvLowPower;
            const bool allowLookahead = !ec.probedQsv || ec.qsvExtbrcLookahead;
            const bool allowBf = !ec.probedQsv || ec.qsvBFrames;

            if (ui::button("Reset", ui::Icon::Retry, ui::ButtonKind::Plain, 0.0f, 0.0f, on)) {
                s.encoderGpu.clear();
                s.qsvPreset = "slow";
                s.qsvRc = "icq";
                s.qsvBitrateMbps = 0;
                s.qsvMaxrateMbps = 0;
                s.qsvBufsizeMbps = 0;
                s.qsvExtbrc.clear();
                s.qsvLookahead = 0;
                s.qsvMbbrc.clear();
                s.qsvRdo.clear();
                s.qsvLowPower.clear();
                s.qsvGop = 0;
                s.qsvBFrames.clear();
                s.qsvAsyncDepth = 0;
                s.qsvExtra.clear();
            }

            comboRow("Preset", "##qsvPreset", kQsvPresets, s.qsvPreset, on,
                     "Controls Intel Quick Sync search effort and quality-vs-speed trade-off.\n\n"
                     "Recommendations:\n"
                     "- Final 8K 360 / archival exports: Slow or Slower (Very Slow for max quality).\n"
                     "- Balanced everyday exports: Medium.\n"
                     "- Fast previews: Fast or Very Fast.");
            comboRow("Rate control", "##qsvRc", kQsvRcs, s.qsvRc, on,
                     "Controls how Intel QSV allocates bits across frames.\n\n"
                     "Recommendations:\n"
                     "- ICQ (Global Quality): Adapts bitrate to scene complexity using the Quality slider (recommended for most renders).\n"
                     "- CQP: Fixed quantizer per frame (consistent quality, larger files).\n"
                     "- VBR: Targets a specific Mbps budget with optional peak limits.");
            if (s.qsvRc == "vbr") {
                const float bw = ui::rowLabel(
                    "Target (Mbps)", on,
                    "Average target bitrate (-b:v) in Mbps for VBR mode.\n\n"
                    "Recommendations:\n"
                    "- 8K 360 HLG/PQ: 120-150 Mbps.\n"
                    "- 4K 360 or reframed 4K: 45-80 Mbps.\n"
                    "- 1080p reframed: 15-25 Mbps.");
                ImGui::SetNextItemWidth(bw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##qsvBitrate", &s.qsvBitrateMbps, 0, 0)) {
                    s.qsvBitrateMbps = std::clamp(s.qsvBitrateMbps, 0, 500);
                }
                ImGui::EndDisabled();
                const float mw = ui::rowLabel(
                    "Max (Mbps)", on,
                    "Peak bitrate ceiling (-maxrate) during complex scenes.\n\n"
                    "Recommendations:\n"
                    "- Set ~1.3x-1.6x Target (e.g. 200 Mbps for 120-150 Mbps 8K 360).\n"
                    "- Leave at 0 for uncapped VBR spikes.");
                ImGui::SetNextItemWidth(mw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##qsvMaxrate", &s.qsvMaxrateMbps, 0, 0)) {
                    s.qsvMaxrateMbps = std::clamp(s.qsvMaxrateMbps, 0, 500);
                }
                ImGui::EndDisabled();
                const float bfw = ui::rowLabel(
                    "Buffer (Mbps)", on,
                    "VBV buffer size (-bufsize) controlling how long peak bitrate bursts may last.\n\n"
                    "Recommendations:\n"
                    "- General 8K 360: 1.0x-1.5x Max (e.g. 200-300 Mbps).\n"
                    "- Strict VR player compatibility: equal to Max.");
                ImGui::SetNextItemWidth(bfw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##qsvBufsize", &s.qsvBufsizeMbps, 0, 0)) {
                    s.qsvBufsizeMbps = std::clamp(s.qsvBufsizeMbps, 0, 500);
                }
                ImGui::EndDisabled();
                ui::caption("Bitrates in Mbps (0 = Auto / 150M default Target, max 500).");
            }
            comboRow("Extended BRC", "##qsvExtbrc", kTriState, s.qsvExtbrc, on,
                     "Enables Intel's enhanced bitrate control (-extbrc) for better scene-cut and gradient handling; also unlocks Lookahead depth.\n\n"
                     "Recommendations:\n"
                     "- Final 8K 360 / HDR exports: On.\n"
                     "- Simple/fast encodes: Auto.");
            if (s.qsvExtbrc == "true" && allowLookahead) {
                const float lw = ui::rowLabel(
                    "Lookahead depth", on,
                    "Future frames analyzed by Extended BRC (-look_ahead_depth, 0-100).\n\n"
                    "Recommendations:\n"
                    "- Final exports & action 360: 20-40 frames.\n"
                    "- Lower VRAM / faster startup: 10-20 frames or Off (0).");
                float la = static_cast<float>(s.qsvLookahead);
                if (ui::slider("##qsvLookahead", &la, 0.0f, 100.0f, 20.0f, lw, &framesOrOffLabel, on)) {
                    s.qsvLookahead = static_cast<int>(std::lround(la));
                }
            }
            comboRow("MB-level BRC", "##qsvMbbrc", kTriState, s.qsvMbbrc, on,
                     "Macroblock-level bitrate control (-mbbrc) adjusts quantizers locally inside each frame.\n\n"
                     "Recommendations:\n"
                     "- Detailed 360 scenes, HDR skies, and VBR/ICQ: On.\n"
                     "- Leave Auto if unsure.");
            comboRow("RDO", "##qsvRdo", kTriState, s.qsvRdo, on,
                     "Rate-Distortion Optimization (-rdo) evaluates extra block coding modes to preserve fine detail.\n\n"
                     "Recommendations:\n"
                     "- Final quality exports: On.\n"
                     "- Maximum encode speed: Off.");
            if (allowLowPower) {
                comboRow("Low-power mode", "##qsvLowPower", kTriState, s.qsvLowPower, on,
                         "Uses Intel's fixed-function VDENC hardware path (-low_power) instead of shader-assisted encoding.\n\n"
                         "Recommendations:\n"
                         "- Intel Arc & modern Core Ultra iGPUs: Auto or On (fast and power-efficient).\n"
                         "- Set Off only if a driver/feature requires the legacy full-shader path.");
            }
            {
                const float gw = ui::rowLabel(
                    "GOP length", on,
                    "Frames between keyframes (-g).\n\n"
                    "Recommendations:\n"
                    "- YouTube / VR playback: 60-100 frames.\n"
                    "- NLE timeline editing: 30 frames.\n"
                    "- Smaller archival files: 120-240 frames (or Auto).");
                float gop = static_cast<float>(s.qsvGop);
                if (ui::slider("##qsvGop", &gop, 0.0f, 300.0f, 60.0f, gw, &gopOrAutoLabel, on)) {
                    s.qsvGop = static_cast<int>(std::lround(gop));
                }
            }
            if (allowBf) {
                comboRow("B-frames", "##qsvBf", kQsvBFrames, s.qsvBFrames, on,
                         "Consecutive bidirectional frames (-bf) for higher compression efficiency.\n\n"
                         "Recommendations:\n"
                         "- YouTube / archival: 2-3 (or Auto).\n"
                         "- Fast NLE scrubbing / low latency: 0.");
            }
            {
                const float aw = ui::rowLabel(
                    "Async depth", on,
                    "Maximum frames processed concurrently inside the QSV hardware queue (-async_depth).\n\n"
                    "Recommendations:\n"
                    "- Default (Auto = 4): Best for most GPUs.\n"
                    "- Intel Arc dGPUs for higher throughput: 4-8.\n"
                    "- Tight VRAM laptops: 1-2.");
                float ad = static_cast<float>(s.qsvAsyncDepth);
                if (ui::slider("##qsvAsyncDepth", &ad, 0.0f, 16.0f, 4.0f, aw, &intOrAutoLabel, on)) {
                    s.qsvAsyncDepth = static_cast<int>(std::lround(ad));
                }
            }

            const float qw = ui::rowLabel(
                "Extra flags", on,
                "Additional raw FFmpeg encoder options appended via OPENOSV_QSV_EXTRA (e.g. -adaptive_i 1 -adaptive_b 1).\n\n"
                "Leave empty for normal renders.");
            ImGui::SetNextItemWidth(qw);
            ImGui::BeginDisabled(!on);
            ImGui::PushFont(style::fonts().mono, style::kMonoSize);
            ImGui::InputTextWithHint("##qsvExtra", "-adaptive_i 1 -adaptive_b 1", &s.qsvExtra);
            ImGui::PopFont();
            ImGui::EndDisabled();
            if (ec.probedQsv) {
                std::string hidden;
                const auto addHidden = [&](const char* name) {
                    if (!hidden.empty()) {
                        hidden += ", ";
                    }
                    hidden += name;
                };
                if (!ec.qsvLowPower) addHidden("Low-power mode");
                if (!ec.qsvExtbrcLookahead) addHidden("ExtBRC lookahead");
                if (!ec.qsvBFrames) addHidden("B-frames");
                if (hidden.empty()) {
                    ui::caption("All 10-bit QSV features supported on this GPU.");
                } else {
                    ui::caption(("Hidden (unsupported on this GPU for 10-bit HEVC): " + hidden + ".").c_str());
                }
            } else {
                ui::caption("Appended after the controls above via OPENOSV_QSV_EXTRA (no cmd.exe quoting).");
            }
        } else if (s.encoderTuningOpen && isX265) {
            if (ui::button("Reset", ui::Icon::Retry, ui::ButtonKind::Plain, 0.0f, 0.0f, on)) {
                s.x265Preset = "medium";
                s.x265Tune.clear();
                s.x265Rc = "crf";
                s.x265BitrateMbps = 0;
                s.x265MaxrateMbps = 0;
                s.x265BufsizeMbps = 0;
                s.x265AqMode.clear();
                s.x265AqStrength = 1.0;
                s.x265Sao.clear();
                s.x265StrongIntra.clear();
                s.x265Gop = 0;
                s.x265BFrames.clear();
                s.x265Params.clear();
                s.x265Extra.clear();
            }

            comboRow("Preset", "##x265Preset", kX265Presets, s.x265Preset, on,
                     "Controls CPU encoding effort and compression efficiency. Slower presets produce smaller files at the same quality.\n\n"
                     "Recommendations:\n"
                     "- Best balance at 8K 360: Medium (default) or Slow.\n"
                     "- Archival mastering (overnight): Slow or Slower.\n"
                     "- Quick CPU tests / previews: Fast or Very Fast.\n"
                     "- Avoid Placebo (negligible gain for extreme render time).");
            comboRow("Tune", "##x265Tune", kX265Tunes, s.x265Tune, on,
                     "Adjusts x265 psycho-visual and filter heuristics for specific content types.\n\n"
                     "Recommendations:\n"
                     "- General daytime 360: Default (None).\n"
                     "- Night / noisy high-ISO 360: Grain (preserves natural texture instead of smearing).\n"
                     "- Older VR headsets struggling with 8K decode: Fast Decode.");
            comboRow("Rate control", "##x265Rc", kX265Rcs, s.x265Rc, on,
                     "Controls how x265 allocates bits across the video.\n\n"
                     "Recommendations:\n"
                     "- CRF: Constant visual quality driven by the Quality slider (best choice for almost everything).\n"
                     "- VBR: Aims for a target Mbps budget (useful for strict file-size limits).\n"
                     "- CQP: Fixed quantizer on every frame (for testing or mastering).");
            if (s.x265Rc == "vbr") {
                const float bw = ui::rowLabel(
                    "Target (Mbps)", on,
                    "Average target bitrate (-b:v) in Mbps for VBR mode.\n\n"
                    "Recommendations:\n"
                    "- 8K 360 HLG/PQ (x265 is more efficient than HW encoders): 80-120 Mbps.\n"
                    "- 4K 360 or reframed 4K: 30-60 Mbps.\n"
                    "- 1080p reframed: 10-20 Mbps.");
                ImGui::SetNextItemWidth(bw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##x265Bitrate", &s.x265BitrateMbps, 0, 0)) {
                    s.x265BitrateMbps = std::clamp(s.x265BitrateMbps, 0, 500);
                }
                ImGui::EndDisabled();
            }
            if (s.x265Rc != "cqp") {
                const float mw = ui::rowLabel(
                    "Max (Mbps)", on,
                    "Optional VBV peak bitrate ceiling (-maxrate). Works in both VBR and CRF mode to cap playback spikes.\n\n"
                    "Recommendations:\n"
                    "- Uncapped archival CRF: 0 (Auto).\n"
                    "- VR headsets with bitrate limits (8K 360): 150-200 Mbps.");
                ImGui::SetNextItemWidth(mw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##x265Maxrate", &s.x265MaxrateMbps, 0, 0)) {
                    s.x265MaxrateMbps = std::clamp(s.x265MaxrateMbps, 0, 500);
                }
                ImGui::EndDisabled();
                const float bfw = ui::rowLabel(
                    "Buffer (Mbps)", on,
                    "Optional VBV decoder buffer size (-bufsize) paired with Max (Mbps).\n\n"
                    "Recommendations:\n"
                    "- Leave 0 when Max is 0.\n"
                    "- When capping bitrate: 1.0x-1.5x Max (e.g. 200-250 Mbps).");
                ImGui::SetNextItemWidth(bfw);
                ImGui::BeginDisabled(!on);
                if (ImGui::InputInt("##x265Bufsize", &s.x265BufsizeMbps, 0, 0)) {
                    s.x265BufsizeMbps = std::clamp(s.x265BufsizeMbps, 0, 500);
                }
                ImGui::EndDisabled();
                ui::caption("Optional VBV caps in Mbps (0 = uncapped, max 500).");
            }
            comboRow("AQ mode", "##x265AqMode", kX265AqModes, s.x265AqMode, on,
                     "Adaptive Quantization strategy (aq-mode) controlling how bits move between textured, flat, and dark regions.\n\n"
                     "Recommendations:\n"
                     "- General daytime 360: 2 (Auto-variance) or Auto.\n"
                     "- Night / low-light HDR 360: 3 (Dark-scene bias, protects shadow gradients).\n"
                     "- Sharp high-detail architecture/foliage: 4 (Auto-variance + edge).");
            if (s.x265AqMode != "0") {
                const float aqw = ui::rowLabel(
                    "AQ strength", on,
                    "Intensity of Adaptive Quantization (aq-strength, 0.0-3.0; default 1.0).\n\n"
                    "Recommendations:\n"
                    "- General footage: 0.8-1.0.\n"
                    "- Dark skies / gradient banding prevention: 1.1-1.3.\n"
                    "- Maximum sharpness on bright high-texture scenes: 0.6-0.8.");
                float aq = static_cast<float>(s.x265AqStrength);
                if (ui::slider("##x265AqStrength", &aq, 0.0f, 3.0f, 1.0f, aqw, &aqStrengthFloatLabel, on)) {
                    s.x265AqStrength = std::round(static_cast<double>(aq) * 10.0) / 10.0;
                }
            }
            comboRow("SAO filter", "##x265Sao", kTriState, s.x265Sao, on,
                     "Sample Adaptive Offset in-loop smoothing filter (sao=1/0).\n\n"
                     "Recommendations:\n"
                     "- High-quality 8K 360 (CRF <= 20): Off preserves razor-sharp foliage, skin, and fine grain.\n"
                     "- Lower bitrates (CRF >= 24): On or Auto helps suppress compression ringing and blocking.");
            comboRow("Strong intra smooth", "##x265StrongIntra", kTriState, s.x265StrongIntra, on,
                     "Applies bilinear smoothing across large 32x32 intra blocks (strong-intra-smoothing).\n\n"
                     "Recommendations:\n"
                     "- High-bitrate 8K mastering: Off keeps sharp high-contrast edges and text cleaner.\n"
                     "- Lower bitrates / smooth skies: Auto or On reduces blocky transitions.");
            {
                const float gw = ui::rowLabel(
                    "GOP length", on,
                    "Maximum frames between keyframes (-g / keyint).\n\n"
                    "Recommendations:\n"
                    "- YouTube / VR seeking: 60-120 frames.\n"
                    "- Maximum archival compression: Auto (x265 default 250).\n"
                    "- NLE timeline editing: 30-60 frames.");
                float gop = static_cast<float>(s.x265Gop);
                if (ui::slider("##x265Gop", &gop, 0.0f, 300.0f, 60.0f, gw, &gopOrAutoLabel, on)) {
                    s.x265Gop = static_cast<int>(std::lround(gop));
                }
            }
            comboRow("B-frames", "##x265Bf", kX265BFrames, s.x265BFrames, on,
                     "Maximum consecutive B-frames (-bf) for higher compression.\n\n"
                     "Recommendations:\n"
                     "- General exports: Auto (4).\n"
                     "- Maximum archival compression (Slow/Slower presets): 6-8.\n"
                     "- Fast NLE editing: 0.");

            const float pw = ui::rowLabel(
                "x265 params", on,
                "Extra colon-separated libx265 options merged safely with OpenOSV's HDR VUI tags (profile=main10, BT.2020, HLG/PQ).\n\n"
                "Examples:\n"
                "- Crisp mastering: deblock=-1,-1:psy-rd=2.0:psy-rdoq=1.0\n"
                "- Multi-core limit: pools=8");
            ImGui::SetNextItemWidth(pw);
            ImGui::BeginDisabled(!on);
            ImGui::PushFont(style::fonts().mono, style::kMonoSize);
            ImGui::InputTextWithHint("##x265Params", "deblock=-1,-1:psy-rd=2.0", &s.x265Params);
            ImGui::PopFont();
            ImGui::EndDisabled();

            const float xw = ui::rowLabel(
                "Extra flags", on,
                "Additional raw FFmpeg options appended via OPENOSV_X265_EXTRA.\n\n"
                "Leave empty for normal renders.");
            ImGui::SetNextItemWidth(xw);
            ImGui::BeginDisabled(!on);
            ImGui::PushFont(style::fonts().mono, style::kMonoSize);
            ImGui::InputTextWithHint("##x265Extra", "-threads 0", &s.x265Extra);
            ImGui::PopFont();
            ImGui::EndDisabled();
            ui::caption("x265 params are merged with HDR VUI tags (BT.2020/HLG/PQ) via OPENOSV_X265_EXTRA.");
        }
    }

    ui::hairline();
    ui::toggleRow(
        "Keep audio", &s.audio, on,
        "Copies the source clip's original audio stream directly into the MP4 with zero re-encoding.\n\n"
        "Recommendations:\n"
        "- Leave On for normal exports; turn Off for silent B-roll or time-lapses.");
    // The 360 tag: only for an equirect video, only when osvtool has it.
    if (s.mode == "equirect" && m_tools.caps.sphericalMetadata) {
        ui::toggleRow(
            "Tag as 360 video (YouTube, VR players)", &s.sphericalMetadata, on,
            "Injects Spherical Video V1 + V2 metadata into the finished equirectangular MP4.\n\n"
            "Recommendations:\n"
            "- Leave On for YouTube, Meta Quest, Apple Vision Pro, and 360 players.");
    }
    ui::endCard();
}

void App::drawDestinationCard(float) {
    const style::Palette& p = style::palette();
    GuiSettings& s = m_settings;
    const bool editable = !m_batch.active;
    ui::sectionHeader("Destination");
    ui::beginCard("##destinationCard");

    // ---- where: next to each clip, or one folder ----------------------------------------------------
    static const char* const kWhere[] = {"Next to each clip", "One folder"};
    int where = s.outputFolder.empty() ? 0 : 1;
    if (ui::segmented(
            "##where", kWhere, 2, &where, ImGui::GetContentRegionAvail().x, editable,
            "Where finished renders are saved.\n\n"
            "Recommendations:\n"
            "- Next to each clip: Keeps exports alongside their original .OSV files.\n"
            "- One folder: Sends every batch export to a single drive or SSD (great when reading off an SD card).")) {
        if (where == 1) {
            // Choosing "One folder" asks which, at once; cancelling keeps
            // the renders next to their clips.
            const std::vector<fs::path> picked = platform::chooseFolders(m_native, "Save renders to", false);
            if (!picked.empty()) {
                s.outputFolder = pathToUtf8(picked.front());
            }
        } else {
            s.outputFolder.clear();
        }
    }
    if (!s.outputFolder.empty()) {
        const float avail = ImGui::GetContentRegionAvail().x;
        const float changeW = ui::buttonWidth("Change...", ui::Icon::Folder);
        const float pathW = std::max(px(40.0f), avail - changeW - ImGui::GetStyle().ItemSpacing.x);
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, p.text);
        ImGui::TextUnformatted(ui::ellipsize(s.outputFolder, pathW, true).c_str());
        ImGui::PopStyleColor();
        ui::tooltip(s.outputFolder.c_str());
        ImGui::SameLine(avail - changeW + ImGui::GetStyle().WindowPadding.x);
        if (ui::button("Change...", ui::Icon::Folder, ui::ButtonKind::Secondary, 0.0f, 0.0f, editable)) {
            const std::vector<fs::path> picked = platform::chooseFolders(m_native, "Save renders to", false);
            if (!picked.empty()) {
                s.outputFolder = pathToUtf8(picked.front());
            }
        }
    }

    // ---- the file name ------------------------------------------------------------------------------
    std::string& pattern = s.mode == "reframe" ? s.reframePattern : s.equirectPattern;
    const char* hint = s.mode == "reframe" ? "{name}_reframe.mp4" : "{name}_360.mp4";
    const float w = ui::rowLabel(
        "File name", editable,
        "Output filename template using tokens: {name}, {mode}, {preset}, {size}.\n\n"
        "Recommendations:\n"
        "- Video: End with .mp4 or .mov (e.g. {name}_360.mp4).\n"
        "- Still frames: End with .png, .tif, or .exr (bypasses FFmpeg).");
    ImGui::SetNextItemWidth(w);
    ImGui::BeginDisabled(!editable);
    ImGui::InputTextWithHint("##pattern", hint, &pattern);
    ImGui::EndDisabled();
    const fs::path example = previewClip();
    const std::string exampleName = outputFileName(s, example.empty() ? fs::path("CAM_0001.OSV") : example);
    ui::caption(("{name} {mode} {preset} {size}  \xE2\x86\x92  " + exampleName).c_str());
    ui::toggleRow(
        "Skip clips already rendered", &s.skipExisting, editable,
        "Skips any queued clip whose output file already exists and is non-empty.\n\n"
        "Recommendations:\n"
        "- On: Safe for resuming interrupted overnight batches or re-running a folder.\n"
        "- Off: Overwrites existing renders when testing new settings.");
    ui::endCard();
}

void App::drawAdvancedCard(float) {
    const style::Palette& p = style::palette();
    GuiSettings& s = m_settings;
    const bool editable = !m_batch.active;

    // ---- a disclosure header ---------------------------------------------------------------------
    ImGui::Dummy(ImVec2(0.0f, px(2.0f)));
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    if (ImGui::InvisibleButton("##advancedHeader", ImVec2(width, ImGui::GetFrameHeight()))) {
        s.advancedOpen = !s.advancedOpen;
    }
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float h = ImGui::GetFrameHeight();
    ui::drawIcon(dl, s.advancedOpen ? ui::Icon::ChevronDown : ui::Icon::ChevronRight,
                 ImVec2(pos.x + px(10.0f), pos.y + h * 0.5f), px(12.0f), style::u32(hovered ? p.text : p.text2));
    ImGui::PushFont(style::fonts().bold, style::kSmallSize);
    const ImVec2 textSize = ImGui::CalcTextSize("Advanced");
    dl->AddText(ImVec2(pos.x + px(22.0f), pos.y + (h - textSize.y) * 0.5f), style::u32(hovered ? p.text : p.text2),
                "Advanced");
    ImGui::PopFont();
    if (!s.advancedOpen) {
        return;
    }

    ui::beginCard("##advancedCard");
    // ---- render backend & hardware decode --------------------------------------------------------------
    const auto deviceSupported = [&](std::string_view token) -> bool {
        if (!m_haveTools || !m_tools.caps.probedBackends) {
            return true;
        }
        if (token == "cuda") {
            return m_tools.caps.hasCuda;
        }
        if (token == "hip") {
            return m_tools.caps.hasHip;
        }
        if (token == "opencl") {
            return m_tools.caps.hasOpenCl;
        }
        return true;
    };
    const float dw = ui::rowLabel(
        "Render device", editable,
        "Compute backend used for dual-fisheye stitching, colour pipeline, and optical flow (--device).\n\n"
        "Recommendations:\n"
        "- Auto: Picks NVIDIA CUDA -> AMD HIP -> OpenCL -> CPU automatically.\n"
        "- NVIDIA GPUs: NVIDIA CUDA (fastest, enables zero-copy NVDEC).\n"
        "- AMD Radeon GPUs: AMD HIP (native ROCm + GPU rgb48le path).\n"
        "- Intel GPUs / fallback: OpenCL.\n"
        "- Debugging / reference check: CPU (very slow).");
    ImGui::BeginDisabled(!editable);
    if (ui::beginCombo("##renderDevice", choiceLabel(kDevices, s.device), dw, editable)) {
        for (const Choice& c : kDevices) {
            const bool selected = s.device == c.token;
            const bool supported = deviceSupported(c.token);
            std::string label = c.label;
            if (!supported) {
                label += "  (not in this osvtool)";
            }
            ImGui::PushStyleColor(ImGuiCol_Text, supported ? p.text : p.text3);
            if (ImGui::Selectable(label.c_str(), selected)) {
                s.device = c.token;
            }
            ImGui::PopStyleColor();
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (!deviceSupported(s.device)) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
        ImGui::TextWrapped("This osvtool build does not include %s; rendering will fail fast instead of falling back.",
                           choiceLabel(kDevices, s.device));
        ImGui::PopStyleColor();
    }

    if (s.device != "cpu") {
        const std::vector<GpuDeviceInfo>* gpus = nullptr;
        if (s.device == "cuda") {
            gpus = &m_tools.caps.cudaDevices;
        } else if (s.device == "hip") {
            gpus = &m_tools.caps.hipDevices;
        } else if (s.device == "opencl") {
            gpus = &m_tools.caps.openclDevices;
        } else {
            // Auto order matches HostContext: cuda -> hip -> opencl.
            if (!m_tools.caps.cudaDevices.empty()) {
                gpus = &m_tools.caps.cudaDevices;
            } else if (!m_tools.caps.hipDevices.empty()) {
                gpus = &m_tools.caps.hipDevices;
            } else if (!m_tools.caps.openclDevices.empty()) {
                gpus = &m_tools.caps.openclDevices;
            }
        }
        const auto gpuLabel = [&](const Choice& c) -> std::string {
            if (c.token[0] == '\0') {
                if (gpus && gpus->size() == 1) {
                    return format("Auto  \xC2\xB7  [%d] %s", gpus->front().index, gpus->front().name.c_str());
                }
                return c.label;
            }
            const int idx = std::atoi(c.token);
            if (gpus) {
                for (const GpuDeviceInfo& g : *gpus) {
                    if (g.index == idx) {
                        return format("[%d] %s", g.index, g.name.c_str());
                    }
                }
            }
            return c.label;
        };
        const Choice* curGpu = &kGpuIndices[0];
        for (const Choice& c : kGpuIndices) {
            if (s.gpu == c.token) {
                curGpu = &c;
            }
        }
        const float gw = ui::rowLabel(
            "Compute GPU", editable,
            "Selects which GPU runs stitching, DIS optical flow, and flare removal (--gpu).\n\n"
            "Recommendations:\n"
            "- Auto (default): Automatically chooses the discrete / highest-VRAM GPU over an iGPU.\n"
            "- Multi-GPU rigs: Pick a specific GPU index to split work or isolate a card.");
        ImGui::BeginDisabled(!editable);
        if (ui::beginCombo("##renderGpu", gpuLabel(*curGpu).c_str(), gw, editable)) {
            for (const Choice& c : kGpuIndices) {
                if (c.token[0] != '\0' && gpus && !gpus->empty()) {
                    const int idx = std::atoi(c.token);
                    const bool exists = std::any_of(gpus->begin(), gpus->end(),
                                                    [idx](const GpuDeviceInfo& g) { return g.index == idx; });
                    if (!exists) {
                        continue;
                    }
                }
                const bool selected = s.gpu == c.token;
                if (ImGui::Selectable(gpuLabel(c).c_str(), selected)) {
                    s.gpu = c.token;
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
    }

    const float hwW = ui::rowLabel(
        "HW decode", editable,
        "Hardware decoder used to unpack the camera's dual 10-bit HEVC lens streams (--hw).\n\n"
        "Recommendations:\n"
        "- Auto (default): Uses GPU hardware decode automatically (D3D11VA / NVDEC).\n"
        "- NVDEC (CUDA): Best on NVIDIA GPUs for zero-copy VRAM decode.\n"
        "- D3D11VA (Windows GPU): Best on AMD and Intel GPUs.\n"
        "- Software (CPU): Fallback only if a damaged clip fails hardware decode.");
    ImGui::BeginDisabled(!editable);
    if (ui::beginCombo("##hwDecode", choiceLabel(kHwAccels, s.hwAccel), hwW, editable)) {
        for (const Choice& c : kHwAccels) {
            const bool selected = s.hwAccel == c.token;
            if (ImGui::Selectable(c.label, selected)) {
                s.hwAccel = c.token;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    ui::caption("Compute GPU selects --gpu for stitching & optical flow; Auto picks the discrete GPU.");
    ui::hairline();

    // ---- FFmpeg ----------------------------------------------------------------------------------------
    std::string where;
    if (!m_haveTools) {
        where = "Looking...";
    } else if (m_tools.ffmpeg.empty()) {
        where = "Not found";
    } else {
        where = pathToUtf8(m_tools.ffmpeg);
    }
    const float w = ui::rowLabel(
        "FFmpeg", editable,
        "External ffmpeg.exe binary used to encode 10-bit HEVC video and copy source audio.\n\n"
        "Recommendations:\n"
        "- Leave on PATH if FFmpeg is installed system-wide, or use Locate... to point at a specific build.");
    ImGui::PushStyleColor(ImGuiCol_Text, m_tools.ffmpeg.empty() && m_haveTools ? p.warning : p.text2);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(ui::ellipsize(where, w, true).c_str());
    ImGui::PopStyleColor();
    ui::tooltip(where.c_str());
    if (ui::button("Locate...", ui::Icon::Folder, ui::ButtonKind::Secondary, 0.0f, 0.0f, editable)) {
        if (auto picked = platform::chooseProgram(m_native, "Where is ffmpeg?")) {
            s.ffmpegPath = pathToUtf8(*picked);
            if (m_toolchain.probing()) {
                m_reprobe = true;
            } else {
                m_toolchain.start(s);
            }
        }
    }
    if (!s.ffmpegPath.empty()) {
        ImGui::SameLine();
        if (ui::button("Use PATH", ui::Icon::Retry, ui::ButtonKind::Plain, 0.0f, 0.0f, editable)) {
            s.ffmpegPath.clear();
            if (m_toolchain.probing()) {
                m_reprobe = true;
            } else {
                m_toolchain.start(s);
            }
        }
    }
    ui::hairline();

    // ---- extra arguments -----------------------------------------------------------------------------------
    const float ew = ui::rowLabel(
        "Extra arguments", editable,
        "Additional osvtool render CLI flags appended verbatim to every command. Any option given here overrides the matching GUI control.\n\n"
        "Examples:\n"
        "- Test a short slice: --range 0-299\n"
        "- Single frame check: --frame 120\n"
        "- Disable parallax warp: --no-parallax");
    ImGui::SetNextItemWidth(ew);
    ImGui::BeginDisabled(!editable);
    ImGui::PushFont(style::fonts().mono, style::kMonoSize);
    ImGui::InputTextWithHint("##extra", "--range 0-299", &s.extraArgs);
    ImGui::PopFont();
    ImGui::EndDisabled();
    ui::caption("Added to every command. An option here replaces the same one above.");
    ui::hairline();

    // ---- where the settings live ------------------------------------------------------------------------------
    ui::caption(("Settings are saved to " + pathToUtf8(m_settingsPath)).c_str());
    if (!m_settingsPath.empty()) {
        if (ui::button("Show settings file", ui::Icon::Reveal, ui::ButtonKind::Plain)) {
            platform::revealInFileManager(m_settingsPath);
        }
    }
    ui::endCard();
}

// ===========================================================================
//  Command preview, log, footer
// ===========================================================================

void App::drawCommand(float width, float height) {
    const style::Palette& p = style::palette();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, p.surface);
    ImGui::PushStyleColor(ImGuiCol_Border, p.border);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(16.0f), px(10.0f)));
    ImGui::BeginChild("##commandCard", ImVec2(width, height),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    // ---- header: title, form, copy -------------------------------------------------------------------
    const float frameH = ImGui::GetFrameHeight();
    const float avail = ImGui::GetContentRegionAvail().x;
    const ImVec2 start = ImGui::GetCursorPos();
    ImGui::SetCursorPos(ImVec2(start.x, start.y + (frameH - px(18.0f)) * 0.5f));
    boldText("Command", style::kBodySize, p.text);
    ImGui::SameLine(0.0f, px(10.0f));
    ImGui::SetCursorPosY(start.y + (frameH - px(16.0f)) * 0.5f);
    const bool batch = m_settings.batchPreview;
    std::string note;
    if (batch) {
        note = nativeShellStyle() == ShellStyle::Windows ? "every .OSV in the next clip's folder (cmd; %%f in a .cmd)"
                                                         : "every .OSV in the next clip's folder (sh)";
    } else {
        note = previewClip().empty() ? "add a clip to see its exact command" : "exactly what runs for the next clip";
    }
    const float segW = std::min(px(220.0f), avail * 0.4f);
    const float copyW = ui::buttonWidth("Copy", ui::Icon::Copy);
    const float noteW = std::max(0.0f, avail - segW - copyW - px(130.0f));
    smallText(ui::ellipsize(note, noteW, false), p.text3);

    ImGui::SetCursorPos(ImVec2(start.x + avail - segW - copyW - ImGui::GetStyle().ItemSpacing.x, start.y));
    static const char* const kForms[] = {"This clip", "Whole folder"};
    int form = batch ? 1 : 0;
    if (ui::segmented("##form", kForms, 2, &form, segW)) {
        m_settings.batchPreview = form == 1;
    }
    ImGui::SameLine();
    m_previewText = m_settings.batchPreview ? previewBatchCommand() : previewCommand();
    if (ui::button("Copy", ui::Icon::Copy)) {
        ImGui::SetClipboardText(m_previewText.c_str());
        toast("Command copied");
    }

    // ---- the command itself: selectable, read-only, wrapped -----------------------------------------------
    ImGui::SetCursorPosY(start.y + frameH + px(8.0f));
    ImGui::PushFont(style::fonts().mono, style::kMonoSize);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, p.field);
    ImGui::PushStyleColor(ImGuiCol_Text, p.text2);
    ImGui::InputTextMultiline("##commandText", &m_previewText,
                              ImVec2(-1.0f, std::max(px(24.0f), ImGui::GetContentRegionAvail().y)),
                              ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_WordWrap);
    ImGui::PopStyleColor(2);
    ImGui::PopFont();

    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

void App::drawLog(float width, float height) {
    const style::Palette& p = style::palette();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, p.surface);
    ImGui::PushStyleColor(ImGuiCol_Border, p.border);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(16.0f), px(10.0f)));
    ImGui::BeginChild("##logCard", ImVec2(width, height),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const float frameH = ImGui::GetFrameHeight();
    const float avail = ImGui::GetContentRegionAvail().x;
    const ImVec2 start = ImGui::GetCursorPos();
    ImGui::SetCursorPos(ImVec2(start.x, start.y + (frameH - px(18.0f)) * 0.5f));
    boldText("Log", style::kBodySize, p.text);
    const float copyW = ui::buttonWidth("Copy", ui::Icon::Copy, ui::ButtonKind::Plain);
    const float clearW = ui::buttonWidth("Clear", ui::Icon::Trash, ui::ButtonKind::Plain);
    ImGui::SetCursorPos(ImVec2(start.x + avail - copyW - clearW - ImGui::GetStyle().ItemSpacing.x, start.y));
    if (ui::button("Copy", ui::Icon::Copy, ui::ButtonKind::Plain)) {
        std::string all;
        for (const LogLine& line : m_log) {
            all += line.text;
            all += '\n';
        }
        ImGui::SetClipboardText(all.c_str());
        toast("Log copied");
    }
    ImGui::SameLine();
    if (ui::button("Clear", ui::Icon::Trash, ui::ButtonKind::Plain)) {
        m_log.clear();
    }

    // ---- the lines: virtualised, following the tail unless scrolled up ------------------------------------
    ImGui::SetCursorPosY(start.y + frameH + px(6.0f));
    ImGui::PushFont(style::fonts().mono, style::kMonoSize);
    ImGui::BeginChild("##logLines", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
    const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 2.0f;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(m_log.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const LogLine& line = m_log[static_cast<std::size_t>(i)];
            ImVec4 colour = p.text2;
            switch (line.kind) {
            case kLogProgress:
                colour = p.text3;
                break;
            case kLogError:
                colour = p.danger;
                break;
            case kLogHeading:
                colour = p.text;
                break;
            case kLogNote:
                colour = p.accent;
                break;
            default:
                break;
            }
            ImGui::PushStyleColor(ImGuiCol_Text, colour);
            ImGui::TextUnformatted(line.text.c_str());
            ImGui::PopStyleColor();
        }
    }
    clipper.End();
    if (atBottom && m_logFollow) {
        ImGui::SetScrollHereY(1.0f);
    }
    m_logFollow = atBottom || ImGui::GetScrollMaxY() <= 0.0f;
    ImGui::EndChild();
    ImGui::PopFont();

    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

void App::drawFooter(float x, float y, float width, float height) {
    const style::Palette& p = style::palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetWindowPos();
    dl->AddLine(ImVec2(origin.x + x, origin.y + y), ImVec2(origin.x + x + width, origin.y + y), style::u32(p.border),
                1.0f);

    const float margin = width < px(760.0f) ? px(14.0f) : px(22.0f);
    const float frameH = ImGui::GetFrameHeight();
    const float buttonH = frameH + px(4.0f);
    const float midY = y + height * 0.5f;

    // ---- what is going on -----------------------------------------------------------------------------------
    std::string title = "Ready";
    std::string detail;
    const std::size_t queued = m_queue.count(ClipStatus::Queued);
    double overall = -1.0;
    if (m_batch.active) {
        const std::size_t current = m_batch.currentId != 0 ? 1 : 0;
        const std::size_t total = m_batch.finished + queued + current;
        title = "Rendering " + std::to_string(std::min(total, m_batch.finished + 1)) + " of " + std::to_string(total);
        if (m_batch.pauseAfterCurrent) {
            title += "  \xC2\xB7  pausing after this clip";
        }
        // ETA: the clip's own, plus the rest at the rate seen so far
        // (render seconds per source byte: bigger clips take longer).
        double currentFraction = 0.0;
        double clipLeft = -1.0;
        double rate = -1.0;
        std::uintmax_t queuedBytes = 0;
        for (const ClipItem& item : m_queue.items()) {
            if (item.status == ClipStatus::Queued) {
                queuedBytes += item.sizeBytes;
            }
        }
        if (const ClipItem* item = m_queue.find(m_batch.currentId)) {
            if (item->framesTotal > 0) {
                currentFraction = static_cast<double>(item->framesDone) / static_cast<double>(item->framesTotal);
                clipLeft = etaSeconds(ProgressLine{item->framesDone, item->framesTotal, item->fps, item->device});
                if (currentFraction > 0.05 && item->sizeBytes > 0) {
                    rate = (item->elapsedSec / currentFraction) / static_cast<double>(item->sizeBytes);
                }
            }
            if (!item->device.empty() && item->fps > 0.0) {
                detail = format("%.1f fps  \xC2\xB7  ", item->fps) + item->device;
            }
        }
        if (m_batch.doneBytes > 0) {
            rate = m_batch.doneSeconds / static_cast<double>(m_batch.doneBytes);
        }
        if (clipLeft >= 0.0 && (queuedBytes == 0 || rate > 0.0)) {
            const double left = clipLeft + (rate > 0.0 ? rate * static_cast<double>(queuedBytes) : 0.0);
            detail = "about " + formatDuration(left) + " left" + (detail.empty() ? "" : "  \xC2\xB7  " + detail);
        } else if (detail.empty()) {
            detail = "working out the time left...";
        }
        overall =
            total > 0 ? (static_cast<double>(m_batch.finished) + currentFraction) / static_cast<double>(total) : 0.0;
    } else if (m_batch.paused && queued > 0) {
        title = "Paused";
        detail = clipCount(queued) + " left";
    } else if (!m_haveTools || m_toolchain.probing()) {
        detail = "Checking osvtool and FFmpeg...";
    } else if (queued > 0) {
        detail = clipCount(queued) + " to render";
    } else if (!m_queue.empty()) {
        title = m_batch.finished > 0 ? "Done" : "Ready";
        detail = "Nothing left to render";
    } else {
        detail = "Add clips to begin.";
    }

    ImGui::SetCursorPos(ImVec2(x + margin, midY - px(19.0f)));
    boldText(title.c_str(), style::kBodySize, p.text);
    ImGui::SetCursorPos(ImVec2(x + margin, midY + px(1.0f)));
    smallText(detail, p.text2);

    // ---- buttons, right to left --------------------------------------------------------------------------------
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    float right = x + width - margin;
    const auto place = [&](float w) {
        right -= w;
        ImGui::SetCursorPos(ImVec2(right, midY - buttonH * 0.5f));
        right -= spacing;
    };

    if (!m_batch.active) {
        std::string why;
        const bool ready = canStart(&why);
        const char* label = m_batch.paused && queued > 0 ? "Resume" : "Start";
        const float w = std::max(px(110.0f), ui::buttonWidth(label, ui::Icon::Play, ui::ButtonKind::Primary));
        place(w);
        if (ui::button(label, ui::Icon::Play, ui::ButtonKind::Primary, w, buttonH, ready)) {
            startBatch();
        }
        if (!ready) {
            ui::tooltip(why.c_str());
        }
    } else {
        const char* pauseLabel = m_batch.pauseAfterCurrent ? "Keep going" : "Pause after this clip";
        const ui::Icon pauseIcon = m_batch.pauseAfterCurrent ? ui::Icon::Play : ui::Icon::Pause;
        const float pw = ui::buttonWidth(pauseLabel, pauseIcon);
        place(pw);
        if (ui::button(pauseLabel, pauseIcon, ui::ButtonKind::Secondary, pw, buttonH)) {
            m_batch.pauseAfterCurrent = !m_batch.pauseAfterCurrent;
        }
        const float sw = ui::buttonWidth("Stop", ui::Icon::Stop, ui::ButtonKind::Destructive);
        place(sw);
        if (ui::button("Stop", ui::Icon::Stop, ui::ButtonKind::Destructive, sw, buttonH)) {
            stopBatch();
        }
        ui::tooltip("Stop now. The clip in progress is left unfinished.");
    }
    const float lw = ui::buttonWidth("Log", ui::Icon::Terminal, ui::ButtonKind::Plain);
    place(lw);
    if (ui::button("Log", ui::Icon::Terminal, ui::ButtonKind::Plain, lw, buttonH)) {
        m_settings.showLog = !m_settings.showLog;
    }

    // ---- the overall bar, between the words and the buttons ----------------------------------------------------
    if (overall >= 0.0) {
        const float barX = x + margin + px(260.0f);
        const float barW = right - barX - px(8.0f);
        if (barW > px(60.0f)) {
            ImGui::SetCursorPos(ImVec2(barX, midY - px(3.0f)));
            ui::progressBar("##overall", static_cast<float>(overall), barW, px(6.0f), style::u32(p.accent),
                            m_batch.currentId != 0 && overall <= 0.0);
        }
    }
}

void App::drawToast() {
    const style::Palette& p = style::palette();
    const double age = ImGui::GetTime() - m_toast.shownAt;
    const float alpha = ui::spring(ImGui::GetID("##toastAlpha"), age < 3.2 ? 1.0f : 0.0f, 220.0f, 1.0f);
    if (alpha < 0.01f || m_toast.text.empty()) {
        return;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImGui::PushFont(nullptr, style::kSmallSize + 0.5f);
    const ImVec2 size = ImGui::CalcTextSize(m_toast.text.c_str());
    const float padX = px(16.0f);
    const float padY = px(9.0f);
    const float lift = (1.0f - alpha) * px(10.0f);
    const ImVec2 centre(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                        viewport->WorkPos.y + viewport->WorkSize.y - px(kFooterHeight) - px(28.0f) + lift);
    const ImVec2 a(centre.x - size.x * 0.5f - padX, centre.y - size.y * 0.5f - padY);
    const ImVec2 b(centre.x + size.x * 0.5f + padX, centre.y + size.y * 0.5f + padY);
    const ImVec4 fill = p.dark ? style::mix(p.popup, p.text, 0.08f) : ImVec4(0.11f, 0.11f, 0.12f, 1.0f);
    dl->AddRectFilled(ImVec2(a.x, a.y + px(2.0f)), ImVec2(b.x, b.y + px(2.0f)), style::u32(p.shadow, 0.5f * alpha),
                      (b.y - a.y) * 0.5f);
    dl->AddRectFilled(a, b, style::u32(fill, 0.97f * alpha), (b.y - a.y) * 0.5f);
    const ImVec4 ink =
        m_toast.error ? style::mix(p.danger, ImVec4(1, 1, 1, 1), 0.25f) : ImVec4(0.96f, 0.96f, 0.97f, 1.0f);
    dl->AddText(ImVec2(a.x + padX, a.y + padY), style::u32(ink, alpha), m_toast.text.c_str());
    ImGui::PopFont();
}

void App::drawCloseModal() {
    const style::Palette& p = style::palette();
    if (m_confirmClose) {
        ImGui::OpenPopup("##confirmClose");
        m_confirmClose = false;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f, viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
        ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(22.0f), px(18.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(14.0f));
    if (ImGui::BeginPopupModal("##confirmClose", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar |
                                   ImGuiWindowFlags_NoMove)) {
        boldText("Stop rendering and quit?", style::kHeadingSize, p.text);
        smallText("The clip in progress is left unfinished; the rest stay queued for next time.", p.text2);
        ImGui::Dummy(ImVec2(0.0f, px(6.0f)));
        const float w1 = ui::buttonWidth("Keep rendering");
        const float w2 = ui::buttonWidth("Stop and quit", ui::Icon::None, ui::ButtonKind::Destructive);
        const float avail = ImGui::GetContentRegionAvail().x;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                             std::max(0.0f, avail - w1 - w2 - ImGui::GetStyle().ItemSpacing.x));
        if (ui::button("Keep rendering") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ui::button("Stop and quit", ui::Icon::None, ui::ButtonKind::Destructive)) {
            // End the render now (the destructor tidies its output) and go.
            m_batch.active = false;
            m_quit = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
}

void App::requestClose() {
    if (m_batch.active && m_runner.busy()) {
        m_confirmClose = true;
        glfwPostEmptyEvent();
        return;
    }
    m_quit = true;
}

}  // namespace osvgui
