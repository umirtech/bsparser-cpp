// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "es_reconstruct.hpp"
#include "stream.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace bs {
namespace demux {
namespace mp4 {

/*
 * -----------------------------------------------------------
 * MP4 / ISO-BMFF demuxer (limited)
 * -----------------------------------------------------------
 *
 * Indexes MP4/ISO-BMFF sample spans without copying payloads:
 *
 *   avc1 / hvc1 / vvc1  -> length-prefixed NAL spans (parameter sets
 *                          extracted from avcC/hvcC/vvcC)
 *   av01                -> OBU spans
 *   vp09 / vp08         -> raw frame spans
 *
 * Fragmented MP4 (`moof`) and files whose `moov` atom is at the end are
 * supported.
 */

namespace detail {

inline std::uint32_t read_u32(std::span<const std::uint8_t> d, std::size_t p) {
    if (p + 4 > d.size()) {
        throw std::out_of_range("MP4: truncated box field");
    }
    return (static_cast<std::uint32_t>(d[p]) << 24) | (static_cast<std::uint32_t>(d[p + 1]) << 16) |
           (static_cast<std::uint32_t>(d[p + 2]) << 8) | static_cast<std::uint32_t>(d[p + 3]);
}

inline std::uint64_t read_u64(std::span<const std::uint8_t> d, std::size_t p) {
    if (p + 8 > d.size()) {
        throw std::out_of_range("MP4: truncated box field");
    }
    return (static_cast<std::uint64_t>(read_u32(d, p)) << 32) | read_u32(d, p + 4);
}

inline bool is_fourcc(std::span<const std::uint8_t> d, std::size_t p, const char* s) {
    return p + 4 <= d.size() && std::memcmp(d.data() + p, s, 4) == 0;
}

struct Box {
    std::size_t start = 0;
    std::size_t data = 0;
    std::size_t end = 0;
};

inline Box box_at(std::span<const std::uint8_t> d, std::size_t p) {
    Box b;
    b.start = p;
    b.data = p;
    b.end = p;

    if (p > d.size() || d.size() - p < 8u) {
        return b;
    }

    std::uint64_t size = read_u32(d, p);
    std::size_t header_size = 8u;

    if (size == 1) {
        if (d.size() - p < 16u) {
            return b;
        }
        size = read_u64(d, p + 8);
        header_size = 16u;
    } else if (size == 0) {
        size = d.size() - p;
    }

    /*
     * The declared size includes the box header.  An extended-size box
     * with largesize < 16 is invalid; accepting it used to invert the
     * [data, end) interval and make `end - data` underflow.  Return an
     * empty box so every caller stops its walk instead.
     */
    if (size < header_size) {
        return b;
    }

    const std::uint64_t remaining = d.size() - p;
    b.data = p + header_size;
    b.end = size > remaining ? d.size() : p + static_cast<std::size_t>(size);

    return b;
}

/*
 * Find a child box of `type` within [begin, end). Returns its
 * position, or d.size() when absent.
 */
inline std::size_t find_child(
    std::span<const std::uint8_t> d, std::size_t begin, std::size_t end, const char* type
) {
    std::size_t p = begin;

    while (p + 8 <= end) {
        Box b = box_at(d, p);

        if (b.end <= p) {
            break;
        }

        if (p + 4 <= b.end && is_fourcc(d, p + 4, type)) {
            return p;
        }

        p = b.end;
    }

    return d.size();
}

struct VideoEntry {
    bool found = false;
    std::string fourcc;
    std::size_t config_offset = 0;
    std::size_t config_size = 0;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
};

/*
 * Parse stsd, locate the first video sample entry.
 */
inline VideoEntry parse_stsd(std::span<const std::uint8_t> d, std::size_t stsd_pos) {
    Box stsd = box_at(d, stsd_pos);

    VideoEntry e;

    if (stsd.data + 8 > stsd.end) {
        return e;
    }

    const std::uint32_t entry_count = read_u32(d, stsd.data + 4);

    std::size_t p = stsd.data + 8;

    for (std::uint32_t i = 0; i < entry_count && p + 8 <= stsd.end; ++i) {
        Box entry = box_at(d, p);

        if (entry.end <= p) {
            break;
        }

        const std::string type = std::string(reinterpret_cast<const char*>(d.data() + p + 4), 4);

        /* Any sample entry that is not a known audio/subtitle entry is
         * treated as video so unknown video codecs are still exposed. */
        const bool is_audio = type == "mp4a" || type == ".mp3" || type == "sowt" ||
                              type == "twos" || type == "in24" || type == "in32" ||
                              type == "fl32" || type == "fl64" || type == "Opus" ||
                              type == "fLaC" || type == "ac-3" || type == "ec-3";
        const bool is_subtitle = type == "tx3g" || type == "wvtt" || type == "sbtl";
        const bool is_video = !is_audio && !is_subtitle;

        if (is_video) {
            e.found = true;
            e.fourcc = type;

            /*
             * VisualSampleEntry layout (offsets within the entry):
             *   0-7   size + format
             *   8-13  SampleEntry reserved (6)
             *   14-15 data_reference_index
             *   16-17 pre_defined
             *   18-19 reserved
             *   20-31 pre_defined[3]
             *   32-33 width
             *   34-35 height
             */
            if (p + 36 <= entry.end) {
                e.width = static_cast<std::uint16_t>(read_u32(d, p + 32) >> 16);
                e.height = static_cast<std::uint16_t>(read_u32(d, p + 32) & 0xFFFFu);
            }

            /*
             * Locate the codec-config box (avcC/hvcC/vvcC/av1C).
             * Its offset within the sample entry varies between
             * muxers, so scan for the fourcc.
             */
            for (std::size_t q = p + 8; q + 8 <= entry.end; ++q) {
                if (is_fourcc(d, q + 4, "hvcC") || is_fourcc(d, q + 4, "avcC") ||
                    is_fourcc(d, q + 4, "vvcC") || is_fourcc(d, q + 4, "av1C")) {
                    Box cfg = box_at(d, q);
                    if (cfg.end > cfg.data && cfg.data <= entry.end) {
                        e.config_offset = cfg.data;
                        e.config_size = std::min(cfg.end, entry.end) - cfg.data;
                        break;
                    }
                }
            }

            return e;
        }

        p = entry.end;
    }

    return e;
}

struct AudioEntry {
    bool found = false;
    std::string fourcc;
    AudioCodec codec = AudioCodec::Unknown;
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::uint16_t bits_per_sample = 0;
    std::size_t config_offset = 0;
    std::size_t config_size = 0;
};

/* Parse stsd, locate the first audio sample entry. */
inline AudioEntry parse_stsd_audio(std::span<const std::uint8_t> d, std::size_t stsd_pos) {
    Box stsd = box_at(d, stsd_pos);
    AudioEntry e;
    if (stsd.data + 8 > stsd.end) {
        return e;
    }
    const std::uint32_t entry_count = read_u32(d, stsd.data + 4);
    std::size_t p = stsd.data + 8;
    for (std::uint32_t i = 0; i < entry_count && p + 8 <= stsd.end; ++i) {
        Box entry = box_at(d, p);
        if (entry.end <= p) {
            break;
        }
        const std::string type(reinterpret_cast<const char*>(d.data() + p + 4), 4);

        AudioCodec codec = AudioCodec::Unknown;
        if (type == "mp4a") codec = AudioCodec::Aac;
        else if (type == "sowt" || type == "twos" || type == "lpcm" || type == "in24" ||
                 type == "in32" || type == "fl32" || type == "fl64") {
            codec = AudioCodec::Pcm16;
        } else if (type == ".mp3") codec = AudioCodec::Mp3;
        else if (type == "Opus" || type == "opus") codec = AudioCodec::Opus;
        else if (type == "fLaC") codec = AudioCodec::Flac;
        else if (type == "ac-3") codec = AudioCodec::Ac3;
        else if (type == "ec-3") codec = AudioCodec::Ec3;
        else if (type == "dtsc" || type == "dtse" || type == "dtsl") codec = AudioCodec::Dts;

        if (codec != AudioCodec::Unknown) {
            e.found = true;
            e.fourcc = type;
            e.codec = codec;
            /*
             * AudioSampleEntry layout (offsets within the entry):
             *   0-7   size + format
             *   8-13  reserved (6)
             *   14-15 data_reference_index
             *   16-23 reserved (version/revision/vendor)
             *   24-25 channelcount
             *   26-27 samplesize
             *   28-29 pre_defined
             *   30-31 reserved
             *   32-35 samplerate (16.16 fixed point)
             */
            if (p + 36 <= entry.end) {
                e.channels = static_cast<std::uint16_t>(read_u32(d, p + 24) >> 16);
                const std::uint16_t sample_size =
                    static_cast<std::uint16_t>(read_u32(d, p + 26) >> 16);
                e.bits_per_sample = sample_size != 0u ? sample_size
                                                      : audio_bits_per_sample(codec);
                const std::uint32_t rate = read_u32(d, p + 32);
                e.sample_rate = rate >> 16u;
            }
            /* Locate codec config (esds for AAC, etc.). */
            for (std::size_t q = p + 8; q + 8 <= entry.end; ++q) {
                if (is_fourcc(d, q + 4, "esds")) {
                    Box cfg = box_at(d, q);
                    if (cfg.end > cfg.data && cfg.data <= entry.end) {
                        e.config_offset = cfg.data;
                        e.config_size = std::min(cfg.end, entry.end) - cfg.data;
                        break;
                    }
                }
            }
            return e;
        }
        p = entry.end;
    }
    return e;
}

}  // namespace detail

/*
 * Demux an MP4 file into an elementary stream.
 */
}  // namespace mp4
}  // namespace demux
}  // namespace bs
