// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "bsparser.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace bs {
namespace demux {

/*
 * -----------------------------------------------------------
 * Container / track metadata
 * -----------------------------------------------------------
 *
 * A codec-neutral view of the standard tag sets carried by MP4
 * (udta/meta/ilst) and Matroska (Info/Tags).  `creation_time` is
 * Unix seconds (0 = unset); `custom` holds container-specific
 * key/value pairs that have no dedicated field.
 */
struct ContainerMetadata {
    std::string title;
    std::string artist;
    std::string comment;
    std::string copyright;
    std::int64_t creation_time = 0;

    std::vector<std::pair<std::string, std::string>> custom;

    /* Chapters: (start timestamp in track/movie units, title). */
    struct Chapter {
        std::int64_t time = 0;
        std::string title;
    };
    std::vector<Chapter> chapters;
};

/*
 * -----------------------------------------------------------
 * Container formats
 * -----------------------------------------------------------
 */
enum class Container : std::uint8_t {
    Unknown, Mp4, MpegTs, Avi, Flv, Ivf, Mkv, Ogg, Ps, Wav,
    Mp3, Jpeg, Png, Gif
};

/* Unified codec IDs: demux uses the same bs::Codec values as the parser
 * and the muxer.  This alias keeps source compatibility. */
using AudioCodec = Codec;

[[nodiscard]]
inline constexpr unsigned audio_bits_per_sample(AudioCodec codec) noexcept {
    return codec_bits_per_sample(codec);
}

/*
 * -----------------------------------------------------------
 * Image metadata
 * -----------------------------------------------------------
 *
 * Static images expose one sample; animated images (GIF) expose
 * one sample per frame.  Palette spans point into the demuxer's
 * file-backed buffer (usually an mmap of the input file) and
 * remain valid while the demuxer is alive.
 */
struct ImageInfo {
    bool animated = false;
    std::uint32_t canvas_width = 0;
    std::uint32_t canvas_height = 0;
    std::uint16_t loop_count = 0;
    bool has_loop_count = false;
    std::uint16_t background_index = 0;
    std::uint8_t pixel_aspect_ratio = 0;
    std::uint8_t bit_depth = 0;
    std::uint8_t color_type = 0;
    std::uint8_t components = 0;
    bool interlaced = false;
    bool progressive = false;
    std::span<const std::uint8_t> global_palette{};
};

struct ImageFrameInfo {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint16_t delay_num = 0;
    std::uint16_t delay_den = 100;
    std::uint8_t dispose = 0;
    std::uint8_t blend = 0;
    std::int16_t transparent_index = -1;
    bool interlaced = false;
    bool has_local_palette = false;
    std::span<const std::uint8_t> local_palette{};
    bool is_default_image = false;
};

/*
 * -----------------------------------------------------------
 * Zero-copy track / sample views
 * -----------------------------------------------------------
 *
 * A TrackView describes one container track. A SampleView is one
 * access unit / sample and points into the demuxer's file-backed
 * buffer (usually an mmap of the input file).
 *
 * `mmap_backed` tells the consumer how long the span is valid:
 *
 *   true   the span points into mapped file memory; it stays valid
 *          until seek() / close() / demuxer destruction.
 *   false  the span points into a small internal / borrowed buffer;
 *          copy it if it must outlive the next next() call.
 *
 * Image palette spans follow the same lifetime: they point into the
 * demuxer's file-backed buffer and remain valid while the demuxer
 * is alive.
 */
struct TrackView {
    std::uint32_t id = 0;
    Codec codec = Codec::Hevc;
    NalFramingMode framing = NalFramingMode::AnnexB;

    std::string codec_name;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t timescale = 0;
    std::string language;

    bool is_video = false;
    bool is_audio = false;
    bool is_subtitle = false;
    bool is_image = false;

    /* Image configuration (meaningful when is_image is true). */
    ImageInfo image{};

    /* Audio configuration (meaningful when is_audio is true). */
    AudioCodec audio_codec = AudioCodec::Unknown;
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::uint16_t bits_per_sample = 0;
    std::vector<std::uint8_t> audio_config; /* e.g. AAC AudioSpecificConfig */

    /* Subtitle/text identification (meaningful when is_subtitle is true). */
    std::string subtitle_codec; /* e.g. "tx3g", "WebVTT", "S_TEXT/UTF8" */

    std::size_t sample_count = 0;
    unsigned length_size = 4; /* for LengthPrefixed framing */
    bool mmap_backed = false;

    ContainerMetadata metadata; /* per-track tags, when the container carries them */
};

struct SampleView {
    std::uint32_t track_id = 0;
    std::size_t index = 0;

    std::span<const std::uint8_t> data{};

    std::int64_t pts = 0;
    std::int64_t dts = 0;
    std::int64_t duration = 0;
    bool is_key = true;

    NalFramingMode framing = NalFramingMode::AnnexB;
    bool mmap_backed = false;

    /* Per-frame image metadata (meaningful for image tracks). */
    ImageFrameInfo image{};

    [[nodiscard]]
    explicit operator bool() const noexcept {
        return !data.empty();
    }
};

/*
 * Internal index entry: where one sample lives in the file and how
 * it is timed.  The payload itself is never copied here.
 */
struct SampleEntry {
    std::size_t offset = 0;
    std::size_t size = 0;

    std::int64_t pts = 0;
    std::int64_t dts = 0;
    std::int64_t duration = 0;
    bool is_key = true;

    NalFramingMode framing = NalFramingMode::AnnexB;

    /* Per-frame image metadata (meaningful for image tracks). */
    ImageFrameInfo image{};

    /* Small parameter-set blob owned by the demuxer (not file-backed). */
    bool is_param_set = false;
};

}  // namespace demux
}  // namespace bs
