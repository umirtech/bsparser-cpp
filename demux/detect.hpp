// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "stream.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>

namespace bs {
namespace demux {

namespace detail {

/*
 * MPEG audio frame-header validation (ISO/IEC 11172-3 / 13818-3).
 *
 * Returns false for reserved / free-format bitrate and sample-rate
 * indices and stores the frame length in bytes when the four-byte
 * header is structurally valid.  `version` is the raw 2-bit version
 * field (0 = MPEG-2.5, 2 = MPEG-2, 3 = MPEG-1) and `layer` the raw
 * 2-bit layer field (3 = Layer I, 2 = Layer II, 1 = Layer III).
 */
inline bool mp3_frame_length(
    const std::uint8_t* h,
    unsigned& frame_length,
    unsigned& version,
    unsigned& layer
) {
    if (h[0] != 0xFFu || (h[1] & 0xE0u) != 0xE0u) {
        return false;
    }

    version = (h[1] >> 3) & 0x3u;
    if (version == 1u) {
        return false; /* reserved */
    }

    layer = (h[1] >> 1) & 0x3u;
    if (layer == 0u) {
        return false; /* reserved */
    }

    const unsigned bitrate_index = (h[2] >> 4) & 0xFu;
    if (bitrate_index == 0u || bitrate_index == 15u) {
        return false; /* free format / invalid */
    }

    const unsigned sample_rate_index = (h[2] >> 2) & 0x3u;
    if (sample_rate_index == 3u) {
        return false; /* reserved */
    }

    const unsigned padding = (h[2] >> 1) & 0x1u;
    const bool mpeg1 = version == 3u;
    const unsigned layer_index = 3u - layer; /* 0 = I, 1 = II, 2 = III */
    const unsigned version_index = mpeg1 ? 0u : (version == 2u ? 1u : 2u);

    static constexpr std::uint16_t kBitrates[2][3][16] = {
        /* MPEG-1: Layer I / II / III, kbps. */
        {
            {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0},
            {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0},
            {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0},
        },
        /* MPEG-2 / MPEG-2.5: Layer I / II / III, kbps. */
        {
            {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0},
            {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0},
            {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0},
        },
    };

    static constexpr std::uint32_t kSampleRates[3][3] = {
        {44100, 48000, 32000}, /* MPEG-1 */
        {22050, 24000, 16000}, /* MPEG-2 */
        {11025, 12000, 8000},  /* MPEG-2.5 */
    };

    const std::uint32_t bitrate =
        static_cast<std::uint32_t>(kBitrates[mpeg1 ? 0u : 1u][layer_index][bitrate_index]) *
        1000u;
    const std::uint32_t sample_rate = kSampleRates[version_index][sample_rate_index];

    unsigned bytes = 0;
    if (layer == 3u) { /* Layer I */
        bytes = (12u * bitrate / sample_rate + padding) * 4u;
    } else if (layer == 2u) { /* Layer II */
        bytes = 144u * bitrate / sample_rate + padding;
    } else { /* Layer III */
        bytes = (mpeg1 ? 144u : 72u) * bitrate / sample_rate + padding;
    }

    if (bytes < 4u) {
        return false;
    }

    frame_length = bytes;
    return true;
}

/*
 * Look for two consecutive valid frame headers inside the scan window.
 * Both headers must agree on the MPEG version and layer, which keeps
 * the heuristic conservative (a real stream never switches either).
 */
inline bool mp3_frame_pair(std::span<const std::uint8_t> data) {
    const std::size_t scan = std::min<std::size_t>(data.size(), 64u * 1024u);
    if (scan < 8u) {
        return false;
    }

    for (std::size_t i = 0; i + 4 <= scan; ++i) {
        if (data[i] != 0xFFu || (data[i + 1] & 0xE0u) != 0xE0u) {
            continue;
        }

        unsigned first_len = 0;
        unsigned first_version = 0;
        unsigned first_layer = 0;
        if (!mp3_frame_length(data.data() + i, first_len, first_version, first_layer)) {
            continue;
        }

        const std::size_t second = i + first_len;
        if (second + 4 > data.size()) {
            continue;
        }

        unsigned second_len = 0;
        unsigned second_version = 0;
        unsigned second_layer = 0;
        if (!mp3_frame_length(
                data.data() + second, second_len, second_version, second_layer
            )) {
            continue;
        }
        (void)second_len;

        if (second_version != first_version || second_layer != first_layer) {
            continue;
        }

        return true;
    }

    return false;
}

}  // namespace detail

/*
 * -----------------------------------------------------------
 * Container detection
 * -----------------------------------------------------------
 */
[[nodiscard]]
inline Container sniff(std::span<const std::uint8_t> data) {
    if (data.size() >= 3 && data[0] == 'F' && data[1] == 'L' && data[2] == 'V') {
        return Container::Flv;
    }

    if (data.size() >= 4 && std::memcmp(data.data(), "DKIF", 4) == 0) {
        return Container::Ivf;
    }

    /* Fixed image signatures. */
    if (data.size() >= 8 && data[0] == 0x89u && data[1] == 0x50u && data[2] == 0x4Eu &&
        data[3] == 0x47u && data[4] == 0x0Du && data[5] == 0x0Au && data[6] == 0x1Au &&
        data[7] == 0x0Au) {
        return Container::Png;
    }

    if (data.size() >= 3 && data[0] == 0xFFu && data[1] == 0xD8u && data[2] == 0xFFu) {
        return Container::Jpeg;
    }

    if (data.size() >= 6 && (std::memcmp(data.data(), "GIF87a", 6) == 0 ||
                             std::memcmp(data.data(), "GIF89a", 6) == 0)) {
        return Container::Gif;
    }

    /* An ID3 tag identifies an MP3 stream even before the first frame. */
    if (data.size() >= 3 && std::memcmp(data.data(), "ID3", 3) == 0) {
        return Container::Mp3;
    }

    if (data.size() >= 12 && std::memcmp(data.data(), "RIFF", 4) == 0) {
        const bool avi = std::memcmp(data.data() + 8, "AVI ", 4) == 0 ||
                         (data[8] == 'A' && data[9] == 'V' && data[10] == 'I' &&
                          (data[11] == 0x19 || data[11] == 0x18));
        if (avi) {
            return Container::Avi;
        }
        if (std::memcmp(data.data() + 8, "WAVE", 4) == 0) {
            return Container::Wav;
        }
    }

    if (data.size() >= 4 && data[0] == 0x1A && data[1] == 0x45 && data[2] == 0xDF &&
        data[3] == 0xA3) {
        return Container::Mkv;
    }

    const std::size_t scan = std::min<std::size_t>(data.size(), 64);

    /* QuickTime files often start with 'skip'/'free' and place 'moov' at the
     * very end.  Scan both the head and the tail for ISO-BMFF box types. */
    for (std::size_t i = 0; i + 8 <= scan; ++i) {
        if (std::memcmp(data.data() + i + 4, "ftyp", 4) == 0 ||
            std::memcmp(data.data() + i + 4, "moov", 4) == 0 ||
            std::memcmp(data.data() + i + 4, "moof", 4) == 0) {
            return Container::Mp4;
        }
    }
    if (data.size() > 64) {
        /* moov can be anywhere near the end of a QuickTime file.  Walk real
         * top-level boxes from the start to find it, with a cap on work. */
        std::size_t p = 0;
        for (unsigned steps = 0; steps < 64 && p + 8 <= data.size(); ++steps) {
            std::uint64_t size = 0;
            for (unsigned k = 0; k < 4 && p + k < data.size(); ++k) {
                size = (size << 8) | data[p + k];
            }
            if (size < 8 || size > data.size() - p) {
                break;
            }
            if (std::memcmp(data.data() + p + 4, "moov", 4) == 0) {
                return Container::Mp4;
            }
            p += static_cast<std::size_t>(size);
        }
        // Fallback: scan the last 1 KiB for a moov fourcc.
        const std::size_t tail = data.size() - std::min<std::size_t>(data.size(), 1024);
        for (std::size_t i = tail; i + 8 <= data.size(); ++i) {
            if (std::memcmp(data.data() + i + 4, "moov", 4) == 0) {
                return Container::Mp4;
            }
        }
    }

    if (data.size() >= 4 && data[0] == 0x4F && data[1] == 0x67 && data[2] == 0x67 &&
        data[3] == 0x53) {
        return Container::Ogg;
    }

    if (data.size() >= 4 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01 &&
        data[3] == 0xBA) {
        return Container::Ps;
    }

    for (std::size_t i = 0; i + 8 <= scan; ++i) {
        if (std::memcmp(data.data() + i + 4, "moof", 4) == 0) {
            return Container::Mp4;
        }
        if (std::memcmp(data.data() + i + 4, "sidx", 4) == 0) {
            return Container::Mp4;
        }
    }

    if (data.size() > 376 && data[0] == 0x47 && data[188] == 0x47 && data[376] == 0x47) {
        return Container::MpegTs;
    }

    /* Raw MPEG audio: two consecutive structural frame headers.  Kept last
     * because it is the only non-signature check. */
    if (detail::mp3_frame_pair(data)) {
        return Container::Mp3;
    }

    return Container::Unknown;
}

}  // namespace demux
}  // namespace bs
