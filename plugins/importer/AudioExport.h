// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// AudioExport: save a clip's sound as a file an editor opens.
//
// An OpenFX generator has no audio, so the sound goes on the timeline as a
// file of its own.  Two forms, chosen by the output's extension:
//
//   * .m4a  the camera's AAC packets, copied unchanged into an MPEG-4 audio
//           file.  Packet times are copied too, so the sound starts where it
//           does in the clip; an edit list in the source survives the copy.
//   * .wav  the track decoded to 32-bit float, through AudioDecoder.
//
// Both write "<out>.partial" first and rename it when it is complete, and
// neither accepts another extension: a mistyped name can never overwrite the
// recording itself.
//
// SDK-free: shared by osvtool, OpenOSV Source (plugins/ofx) and the tests.
#pragma once

#include "osv/core/Result.h"

#include <cstdint>
#include <filesystem>

namespace osv::premiere {

/// What saveClipAudio() wrote.
struct AudioExportInfo {
    bool wav = false;               ///< True for a decoded WAV, false for copied AAC.
    std::uint32_t sampleRate = 0;   ///< Hz.
    std::uint32_t channels = 0;
    std::int64_t sampleFrames = 0;  ///< WAV: sample frames written.  M4A: 0.
    std::uint64_t packets = 0;      ///< M4A: AAC packets copied.  WAV: 0.
    double seconds = 0.0;           ///< Length of the sound written.
};

/// True when `path` ends in .m4a or .wav, in any case.
[[nodiscard]] bool isAudioExportPath(const std::filesystem::path& path);

/// Save the first audio track of `clip` as `out`.  Errors: InvalidArgument
/// (the extension is neither .m4a nor .wav), NotFound (no audio track), Io,
/// Malformed, Unsupported (a track an .m4a cannot hold).
[[nodiscard]] Result<AudioExportInfo> saveClipAudio(const std::filesystem::path& clip,
                                                    const std::filesystem::path& out);

}  // namespace osv::premiere
