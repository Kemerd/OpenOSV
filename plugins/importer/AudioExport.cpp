// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 The OpenOSV Contributors
//
// Saving a clip's sound as .m4a (copied) or .wav (decoded); see AudioExport.h.

#include "AudioExport.h"

#include "ImporterAudio.h"

#include "osv/io/WavWriter.h"

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4244 4819)  // FFmpeg's headers, as in ImporterAudio.cpp
#endif

extern "C" {
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
}

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <system_error>
#include <vector>

namespace osv::premiere {

namespace {

[[nodiscard]] std::string ffError(int code) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    if (av_strerror(code, buf, sizeof(buf)) < 0) {
        return "ffmpeg error " + std::to_string(code);
    }
    return std::string(buf);
}

/// FFmpeg takes UTF-8 paths on every platform.
[[nodiscard]] std::string utf8Path(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

[[nodiscard]] std::u8string lowerExtension(const std::filesystem::path& path) {
    std::u8string ext = path.extension().u8string();
    for (char8_t& c : ext) {
        if (c >= u8'A' && c <= u8'Z') {
            c = static_cast<char8_t>(c - u8'A' + u8'a');
        }
    }
    return ext;
}

/// Everything the copy holds open.  Whatever way the copy ends, the files
/// are closed, and an unfinished output is removed.
struct Remux {
    AVFormatContext* in = nullptr;
    AVFormatContext* out = nullptr;
    AVPacket* packet = nullptr;
    std::filesystem::path partial;

    Remux() = default;
    Remux(const Remux&) = delete;
    Remux& operator=(const Remux&) = delete;
    ~Remux() {
        av_packet_free(&packet);
        (void)closeOutput();
        avformat_close_input(&in);
        if (!partial.empty()) {
            std::error_code ec;
            std::filesystem::remove(partial, ec);
        }
    }

    /// Close the output; the value is avio_closep()'s, which is where a full
    /// disk shows up last.
    [[nodiscard]] int closeOutput() noexcept {
        int err = 0;
        if (out) {
            if (out->pb) {
                err = avio_closep(&out->pb);
            }
            avformat_free_context(out);
            out = nullptr;
        }
        return err;
    }
};

/// Copy the AAC track into an .m4a without decoding it.
[[nodiscard]] Result<AudioExportInfo> copyToM4a(const std::filesystem::path& clip, const std::filesystem::path& out) {
    Remux mux;

    // ---- the clip's audio track, and nothing else --------------------------------
    int err = avformat_open_input(&mux.in, utf8Path(clip).c_str(), nullptr, nullptr);
    if (err < 0) {
        return Error{ErrorCode::Io, "cannot open the clip: " + ffError(err)};
    }
    err = avformat_find_stream_info(mux.in, nullptr);
    if (err < 0) {
        return Error{ErrorCode::Malformed, "cannot read the clip's tracks: " + ffError(err)};
    }
    const int index = av_find_best_stream(mux.in, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (index < 0) {
        return Error{ErrorCode::NotFound, "the clip has no audio track"};
    }
    // The demuxer skips a discarded track's samples without reading them, so
    // gigabytes of video cost nothing.
    for (unsigned i = 0; i < mux.in->nb_streams; ++i) {
        mux.in->streams[i]->discard = static_cast<int>(i) == index ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    }
    const AVStream* source = mux.in->streams[index];
    if (source->codecpar->codec_id != AV_CODEC_ID_AAC) {
        return Error{ErrorCode::Unsupported, "the clip's audio is not AAC; save it as .wav instead"};
    }

    // ---- the output --------------------------------------------------------------
    std::filesystem::path partial = out;
    partial += ".partial";
    const std::string partialUtf8 = utf8Path(partial);
    err = avformat_alloc_output_context2(&mux.out, nullptr, "ipod", utf8Path(out).c_str());  // FFmpeg's name for .m4a
    if (err < 0 || !mux.out) {
        return Error{ErrorCode::Unsupported, "no .m4a writer: " + ffError(err)};
    }
    AVStream* target = avformat_new_stream(mux.out, nullptr);
    if (!target) {
        return Error{ErrorCode::Internal, "avformat_new_stream failed"};
    }
    err = avcodec_parameters_copy(target->codecpar, source->codecpar);
    if (err < 0) {
        return Error{ErrorCode::Internal, "avcodec_parameters_copy failed: " + ffError(err)};
    }
    target->codecpar->codec_tag = 0;  // the writer picks its own
    target->time_base = source->time_base;
    err = avio_open(&mux.out->pb, partialUtf8.c_str(), AVIO_FLAG_WRITE);
    if (err < 0) {
        return Error{ErrorCode::Io, "cannot create the audio file: " + ffError(err)};
    }
    mux.partial = partial;  // ours from here on, so ours to remove
    err = avformat_write_header(mux.out, nullptr);
    if (err < 0) {
        return Error{ErrorCode::Io, "cannot start the audio file: " + ffError(err)};
    }

    // ---- packet by packet, times included ------------------------------------------
    mux.packet = av_packet_alloc();
    if (!mux.packet) {
        return Error{ErrorCode::Internal, "av_packet_alloc failed"};
    }
    AudioExportInfo info;
    std::int64_t end = 0;
    for (;;) {
        err = av_read_frame(mux.in, mux.packet);
        if (err == AVERROR_EOF) {
            break;
        }
        if (err < 0) {
            return Error{ErrorCode::Io, "cannot read the clip's audio: " + ffError(err)};
        }
        if (mux.packet->stream_index != index) {
            av_packet_unref(mux.packet);
            continue;
        }
        if (mux.packet->pts != AV_NOPTS_VALUE) {
            end = std::max(end, mux.packet->pts + mux.packet->duration);
        }
        av_packet_rescale_ts(mux.packet, source->time_base, target->time_base);
        mux.packet->stream_index = target->index;
        mux.packet->pos = -1;
        err = av_interleaved_write_frame(mux.out, mux.packet);  // takes the packet
        if (err < 0) {
            return Error{ErrorCode::Io, "cannot write the audio file: " + ffError(err)};
        }
        ++info.packets;
    }
    if (info.packets == 0) {
        return Error{ErrorCode::NotFound, "the clip's audio track is empty"};
    }
    info.sampleRate = static_cast<std::uint32_t>(source->codecpar->sample_rate);
    info.channels = static_cast<std::uint32_t>(source->codecpar->ch_layout.nb_channels);
    info.seconds = static_cast<double>(end) * av_q2d(source->time_base);

    // ---- finish, then give it its name ---------------------------------------------
    err = av_write_trailer(mux.out);
    const int closed = mux.closeOutput();
    if (err < 0 || closed < 0) {
        return Error{ErrorCode::Io, "cannot finish the audio file: " + ffError(err < 0 ? err : closed)};
    }
    std::error_code ec;
    std::filesystem::rename(partial, out, ec);
    if (ec) {
        return Error{ErrorCode::Io, "cannot rename the finished audio file: it may be open in another program"};
    }
    mux.partial.clear();
    return info;
}

/// Sample frames decoded per block: 16 KiB a channel.
constexpr std::uint32_t kWavBlockFrames = 4096;

/// Decode the track through AudioDecoder into a 32-bit float WAV.  The whole
/// track is never held in memory.
[[nodiscard]] Result<AudioExportInfo> decodeToWav(const std::filesystem::path& clip, const std::filesystem::path& out) {
    OSV_TRY_ASSIGN(AudioDecoder dec, AudioDecoder::open(clip));
    const std::int32_t channels = dec.channels();
    const double rate = dec.sampleRate();
    const std::int64_t total = dec.durationSamples();
    if (channels <= 0 || !(rate >= 1.0) || rate > 4294967295.0) {
        return Error{ErrorCode::Malformed, "the audio track reports no usable channel count or rate"};
    }
    if (total <= 0) {
        return Error{ErrorCode::Malformed, "the audio track does not report its length"};
    }

    // The 4 GiB guard fires here, before any decoding.
    AudioExportInfo info;
    info.wav = true;
    info.sampleRate = static_cast<std::uint32_t>(std::llround(rate));
    info.channels = static_cast<std::uint32_t>(channels);
    OSV_TRY_ASSIGN(io::WavWriter writer, io::WavWriter::open(out, info.sampleRate, info.channels,
                                                             static_cast<std::uint64_t>(total)));

    const auto channelCount = static_cast<std::size_t>(channels);
    std::vector<std::vector<float>> planes(channelCount, std::vector<float>(kWavBlockFrames));
    std::vector<float*> planePtrs(channelCount);
    for (std::size_t c = 0; c < channelCount; ++c) {
        planePtrs[c] = planes[c].data();
    }
    std::vector<float> interleaved(static_cast<std::size_t>(kWavBlockFrames) * channelCount);
    dec.resetSequential();
    for (std::int64_t done = 0; done < total;) {
        // Ask for exactly what is left, so the decoder's end-of-stream
        // zero-fill never adds samples beyond the track length.
        const auto want = static_cast<std::uint32_t>(std::min<std::int64_t>(kWavBlockFrames, total - done));
        OSV_TRY(dec.readSequential(want, planePtrs.data()));
        for (std::uint32_t i = 0; i < want; ++i) {
            for (std::size_t c = 0; c < channelCount; ++c) {
                interleaved[static_cast<std::size_t>(i) * channelCount + c] = planes[c][i];
            }
        }
        OSV_TRY(writer.write(interleaved.data(), want));
        done += want;
    }
    OSV_TRY(writer.finalize());
    info.sampleFrames = total;
    info.seconds = static_cast<double>(total) / rate;
    return info;
}

}  // namespace

bool isAudioExportPath(const std::filesystem::path& path) {
    const std::u8string ext = lowerExtension(path);
    return ext == u8".m4a" || ext == u8".wav";
}

Result<AudioExportInfo> saveClipAudio(const std::filesystem::path& clip, const std::filesystem::path& out) {
    if (!isAudioExportPath(out)) {
        return Error{ErrorCode::InvalidArgument, "the audio file's name must end in .m4a or .wav"};
    }
    return lowerExtension(out) == u8".wav" ? decodeToWav(clip, out) : copyToM4a(clip, out);
}

}  // namespace osv::premiere
