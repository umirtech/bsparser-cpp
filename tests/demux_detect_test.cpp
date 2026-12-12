// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

/*
 * Container detection test for the local elementary formats
 * (GIF / JPEG / PNG / MP3).  Exits non-zero on the first mismatch
 * summary so ctest reports the failing case.
 */
#include <demux/detect.hpp>

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(                                                        \
                stderr, "CHECK failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__  \
            );                                                                   \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

constexpr bs::demux::Container kGif = bs::demux::Container::Gif;
constexpr bs::demux::Container kJpeg = bs::demux::Container::Jpeg;
constexpr bs::demux::Container kPng = bs::demux::Container::Png;
constexpr bs::demux::Container kMp3 = bs::demux::Container::Mp3;
constexpr bs::demux::Container kUnknown = bs::demux::Container::Unknown;

}  // namespace

int main() {
    using bs::demux::sniff;

    /* GIF87a / GIF89a. */
    const std::vector<std::uint8_t> gif87{'G', 'I', 'F', '8', '7', 'a', 0x01, 0x00};
    const std::vector<std::uint8_t> gif89{'G', 'I', 'F', '8', '9', 'a', 0x01, 0x00};
    CHECK(sniff(gif87) == kGif);
    CHECK(sniff(gif89) == kGif);

    /* JPEG SOI + first marker. */
    const std::vector<std::uint8_t> jpeg{0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10};
    CHECK(sniff(jpeg) == kJpeg);

    /* PNG signature. */
    const std::vector<std::uint8_t> png{0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    CHECK(sniff(png) == kPng);

    /* ID3v2 tag announcing an MP3 stream. */
    const std::vector<std::uint8_t> id3{'I', 'D', '3', 0x04, 0x00, 0x00, 0x00, 0x00};
    CHECK(sniff(id3) == kMp3);

    /*
     * Two consecutive MPEG-1 Layer III frame headers, 128 kbps,
     * 44.1 kHz, stereo, no padding.  Frame length is
     * 144 * 128000 / 44100 = 417 bytes.
     */
    std::vector<std::uint8_t> mp3(421, 0x00);
    const std::uint8_t header[4] = {0xFF, 0xFB, 0x90, 0x00};
    for (std::size_t i = 0; i < 4; ++i) {
        mp3[i] = header[i];
        mp3[417 + i] = header[i];
    }
    CHECK(sniff(mp3) == kMp3);

    /* Unknown bytes must not be mistaken for any local format. */
    const std::vector<std::uint8_t> unknown{
        'n', 'o', 't', 'a', ' ', 'f', 'o', 'r', 'm', 'a', 't', '!', '!', '!', '!', '!'
    };
    CHECK(sniff(unknown) == kUnknown);

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }

    return 0;
}
