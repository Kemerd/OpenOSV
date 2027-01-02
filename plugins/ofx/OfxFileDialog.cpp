// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// OfxFileDialog.cpp - the Windows dialogs behind "Choose .OSV File..." and
// "Save Audio...", and the path clean-up both platforms share.  The macOS
// panels are in
// OfxFileDialogMac.mm.  The dialog's owner is the host's own window when the
// host names one (VEGAS Pro's "OfxPropVegasHostHWnd"), else the active
// window (DaVinci Resolve).

#include "OfxFileDialog.h"

#include "PluginLog.h"

#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <commdlg.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <filesystem>
#include <vector>
#endif  // _WIN32

namespace osv::ofx {

#if defined(_WIN32)
using osv::premiere::PluginLog;

namespace {

/// UTF-8 -> UTF-16; empty on any conversion failure.
[[nodiscard]] std::wstring widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int n = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                                        nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), wide.data(), n);
    return wide;
}

/// UTF-16 -> UTF-8; empty on any conversion failure.
[[nodiscard]] std::string narrow(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int n = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), utf8.data(), n,
                          nullptr, nullptr);
    return utf8;
}

/// The window a dialog belongs to: the one the host names, while it is still
/// a live window, else the active one.  The dialog then stays on top of the
/// host and blocks it like any modal dialog.
[[nodiscard]] HWND dialogOwner(void* ownerWindow) {
    HWND owner = static_cast<HWND>(ownerWindow);
    if (owner && !::IsWindow(owner)) {
        PluginLog::warn("ofx source: the host's window handle is not a window; the active window owns the "
                        "dialog instead");
        owner = nullptr;
    }
    if (!owner) {
        owner = ::GetActiveWindow() ? ::GetActiveWindow() : ::GetForegroundWindow();
    }
    return owner;
}

/// COM on this thread for the life of the object.  A host's UI thread usually
/// has it already, possibly in another mode: both are fine to use, and only
/// our own successful call is undone.
class ComScope {
public:
    ComScope() noexcept : m_result(::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
    ~ComScope() {
        if (SUCCEEDED(m_result)) {
            ::CoUninitialize();
        }
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;

private:
    HRESULT m_result;
};

}  // namespace
#endif  // _WIN32

std::string cleanPath(std::string text) {
    // Whitespace first, then one level of matching quotes, then whitespace
    // that was inside them.
    const auto trim = [](std::string& s) {
        const char* ws = " \t\r\n";
        const std::size_t first = s.find_first_not_of(ws);
        if (first == std::string::npos) {
            s.clear();
            return;
        }
        const std::size_t last = s.find_last_not_of(ws);
        s = s.substr(first, last - first + 1);
    };
    trim(text);
    if (text.size() >= 2 && ((text.front() == '"' && text.back() == '"') || (text.front() == '\'' && text.back() == '\''))) {
        text = text.substr(1, text.size() - 2);
        trim(text);
    }
    return text;
}

#if defined(_WIN32)
std::optional<std::string> chooseOsvFile(const std::string& startPath, void* ownerWindow) noexcept {
    try {
        // Room for any path Windows can hand back (long paths included).
        std::vector<wchar_t> buffer(32768, L'\0');

        // Start in the folder of the current clip, when there is one.
        std::wstring initialDir;
        const std::wstring current = widen(cleanPath(startPath));
        if (!current.empty()) {
            std::error_code ec;
            const std::filesystem::path p(current);
            const std::filesystem::path dir = p.has_parent_path() ? p.parent_path() : std::filesystem::path{};
            if (!dir.empty() && std::filesystem::is_directory(dir, ec)) {
                initialDir = dir.wstring();
            }
        }

        // Pairs of (label, pattern), double-NUL terminated.
        static const wchar_t kFilter[] =
            L"DJI Osmo 360 clips (*.OSV, *.LRF)\0*.osv;*.lrf\0"
            L"All files (*.*)\0*.*\0";

        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = dialogOwner(ownerWindow);
        ofn.lpstrFilter = kFilter;
        ofn.nFilterIndex = 1;
        ofn.lpstrFile = buffer.data();
        ofn.nMaxFile = static_cast<DWORD>(buffer.size());
        ofn.lpstrInitialDir = initialDir.empty() ? nullptr : initialDir.c_str();
        ofn.lpstrTitle = L"Choose a DJI Osmo 360 clip";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;

        if (!::GetOpenFileNameW(&ofn)) {
            const DWORD err = ::CommDlgExtendedError();
            if (err != 0) {
                PluginLog::warn("ofx source: the Open dialog failed (CommDlgExtendedError {})", err);
            }
            return std::nullopt;  // cancelled, or failed and logged
        }
        std::string chosen = narrow(std::wstring(buffer.data()));
        if (chosen.empty()) {
            return std::nullopt;
        }
        return chosen;
    } catch (...) {
        PluginLog::warn("ofx source: exception while showing the Open dialog");
        return std::nullopt;
    }
}

std::optional<std::string> chooseAudioFile(const std::string& clipPath, void* ownerWindow) noexcept {
    try {
        const ComScope com;
        // Released before `com` is, as COM requires: declared after it.
        Microsoft::WRL::ComPtr<IFileSaveDialog> dialog;
        HRESULT hr = ::CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
        if (FAILED(hr)) {
            PluginLog::warn("ofx source: the Save dialog could not be created (0x{:08X})", static_cast<unsigned>(hr));
            return std::nullopt;
        }

        // M4A first, so it is the default.  The name carries no extension:
        // with a default extension set, the dialog adds the chosen type's.
        static const COMDLG_FILTERSPEC kTypes[] = {
            {L"M4A - the camera's own audio, copied (*.m4a)", L"*.m4a"},
            {L"WAV - decoded to 32-bit float, about 10 times larger (*.wav)", L"*.wav"},
        };
        const std::filesystem::path clip(widen(cleanPath(clipPath)));
        dialog->SetFileTypes(static_cast<UINT>(std::size(kTypes)), kTypes);
        dialog->SetFileTypeIndex(1);
        dialog->SetDefaultExtension(L"m4a");
        dialog->SetTitle(L"Save the clip's audio");
        dialog->SetFileName(clip.stem().c_str());
        FILEOPENDIALOGOPTIONS options = 0;
        if (SUCCEEDED(dialog->GetOptions(&options))) {
            dialog->SetOptions(options | FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM |
                               FOS_NOCHANGEDIR);
        }
        Microsoft::WRL::ComPtr<IShellItem> folder;
        if (clip.has_parent_path() &&
            SUCCEEDED(::SHCreateItemFromParsingName(clip.parent_path().c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dialog->SetFolder(folder.Get());
        }

        hr = dialog->Show(dialogOwner(ownerWindow));
        if (FAILED(hr)) {
            if (hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                PluginLog::warn("ofx source: the Save dialog failed (0x{:08X})", static_cast<unsigned>(hr));
            }
            return std::nullopt;
        }
        Microsoft::WRL::ComPtr<IShellItem> item;
        PWSTR text = nullptr;
        if (FAILED(dialog->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &text)) || !text) {
            PluginLog::warn("ofx source: the Save dialog returned no file path");
            return std::nullopt;
        }
        const std::wstring chosen(text);
        ::CoTaskMemFree(text);
        std::string utf8 = narrow(chosen);
        if (utf8.empty()) {
            return std::nullopt;
        }
        return utf8;
    } catch (...) {
        PluginLog::warn("ofx source: exception while showing the Save dialog");
        return std::nullopt;
    }
}
#endif  // _WIN32

}  // namespace osv::ofx
