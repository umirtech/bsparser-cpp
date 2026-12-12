// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

/*
 * GIF demuxer tests: synthetic GIF87a / GIF89a streams covering the logical
 * screen descriptor, global/local colour tables, graphic control extensions,
 * Netscape looping, comments and the LZW sub-block payload.  Malformed files
 * must fail Demuxer::init() cleanly, never throw.
 */
#include "demux/demuxer.hpp"
#include "demux/gif_demuxer.hpp"
#include "test_temp.hpp"

#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(                                                    \
                stderr, "CHECK failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__ \
            );                                                               \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

using Bytes = std::vector<std::uint8_t>;
using bs::Codec;
using bs::NalFramingMode;
using bs::demux::Container;
using bs::demux::detail::gif_index::ParseResult;

void put_u16(Bytes& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
}

void put_ascii(Bytes& out, const char* text, std::size_t len) {
    for (std::size_t i = 0; i < len; ++i) {
        out.push_back(static_cast<std::uint8_t>(text[i]));
    }
}

Bytes make_palette(unsigned entries) {
    Bytes palette;
    palette.reserve(entries * 3u);
    for (unsigned i = 0; i < entries; ++i) {
        palette.push_back(static_cast<std::uint8_t>((i * 37u) & 0xFFu));
        palette.push_back(static_cast<std::uint8_t>((i * 73u) & 0xFFu));
        palette.push_back(static_cast<std::uint8_t>((i * 109u) & 0xFFu));
    }
    return palette;
}

void put_screen(
    Bytes& out, std::uint16_t width, std::uint16_t height, std::uint8_t packed,
    std::uint8_t background = 0, std::uint8_t aspect = 0
) {
    put_u16(out, width);
    put_u16(out, height);
    out.push_back(packed);
    out.push_back(background);
    out.push_back(aspect);
}

void put_image(
    Bytes& out, std::uint16_t x, std::uint16_t y, std::uint16_t width,
    std::uint16_t height, std::uint8_t packed, const Bytes& local_palette,
    const Bytes& lzw
) {
    out.push_back(0x2Cu);
    put_u16(out, x);
    put_u16(out, y);
    put_u16(out, width);
    put_u16(out, height);
    out.push_back(packed);
    out.insert(out.end(), local_palette.begin(), local_palette.end());

    out.push_back(2); /* LZW minimum code size */
    out.push_back(static_cast<std::uint8_t>(lzw.size()));
    out.insert(out.end(), lzw.begin(), lzw.end());
    out.push_back(0); /* block terminator */
}

void put_gce(
    Bytes& out, std::uint8_t dispose, std::uint16_t delay_cs,
    int transparent_index
) {
    out.push_back(0x21);
    out.push_back(0xF9);
    out.push_back(4);
    const std::uint8_t transparent_flag = transparent_index >= 0 ? 0x01u : 0x00u;
    out.push_back(static_cast<std::uint8_t>((dispose << 2) | transparent_flag));
    put_u16(out, delay_cs);
    out.push_back(
        transparent_index >= 0 ? static_cast<std::uint8_t>(transparent_index) : 0
    );
    out.push_back(0); /* block terminator */
}

void put_comment(Bytes& out, const char* text, std::size_t len) {
    out.push_back(0x21);
    out.push_back(0xFE);
    out.push_back(static_cast<std::uint8_t>(len));
    put_ascii(out, text, len);
    out.push_back(0);
}

void put_netscape_loop(Bytes& out, std::uint16_t loops) {
    out.push_back(0x21);
    out.push_back(0xFF);
    out.push_back(11);
    put_ascii(out, "NETSCAPE2.0", 11);
    out.push_back(3);
    out.push_back(1);
    put_u16(out, loops);
    out.push_back(0);
}

Bytes make_static_gif89a() {
    Bytes gif;
    put_ascii(gif, "GIF89a", 6);
    put_screen(gif, 2, 2, 0x80); /* global table, 2 entries */

    const Bytes palette = make_palette(2);
    gif.insert(gif.end(), palette.begin(), palette.end());

    put_image(gif, 0, 0, 2, 2, 0x00, {}, {0x44, 0x01});
    gif.push_back(0x3B); /* trailer */
    return gif;
}

Bytes make_animated_gif89a() {
    Bytes gif;
    put_ascii(gif, "GIF89a", 6);
    put_screen(gif, 4, 4, 0x81, 1, 0); /* global table, 4 entries */

    const Bytes palette = make_palette(4);
    gif.insert(gif.end(), palette.begin(), palette.end());

    put_comment(gif, "hello ", 6);
    put_comment(gif, "world", 5);
    put_netscape_loop(gif, 3);

    put_gce(gif, 2, 10, 1);
    put_image(gif, 0, 0, 4, 4, 0x00, {}, {0x44, 0x01});

    put_gce(gif, 1, 20, -1);
    const Bytes local_palette = make_palette(2);
    /* Local table + interlaced image. */
    put_image(gif, 1, 1, 2, 2, 0xC0, local_palette, {0x6C, 0x01});

    gif.push_back(0x3B);
    return gif;
}

Bytes make_static_gif87a() {
    Bytes gif;
    put_ascii(gif, "GIF87a", 6);
    put_screen(gif, 1, 1, 0x80); /* global table, 2 entries */

    const Bytes palette = make_palette(2);
    gif.insert(gif.end(), palette.begin(), palette.end());

    put_image(gif, 0, 0, 1, 1, 0x00, {}, {0x44});
    gif.push_back(0x3B);
    return gif;
}

bool demux_ok(const Bytes& bytes) {
    auto demuxer = bs::demux::Demuxer::init(
        std::span<const std::uint8_t>(bytes.data(), bytes.size())
    );
    return demuxer.ok();
}

bool parse_bytes(const Bytes& bytes, ParseResult& out, std::size_t max_frames = 1000000u) {
    bs::demux::FileSource src;
    return src.open_span(bytes) &&
           bs::demux::detail::gif_index::parse_gif(src, out, max_frames);
}

void test_static_gif89a() {
    const Bytes gif = make_static_gif89a();

    ParseResult parsed;
    CHECK(parse_bytes(gif, parsed));
    CHECK(parsed.frames.size() == 1);
    CHECK(!parsed.image.animated);
    CHECK(parsed.image.canvas_width == 2 && parsed.image.canvas_height == 2);
    CHECK(parsed.image.global_palette.size() == 6);
    CHECK(!parsed.image.has_loop_count);
    CHECK(parsed.metadata.comment.empty());
    if (parsed.frames.size() == 1) {
        const auto& frame = parsed.frames[0];
        CHECK(frame.info.x == 0 && frame.info.y == 0);
        CHECK(frame.info.width == 2 && frame.info.height == 2);
        CHECK(frame.info.delay_num == 0 && frame.info.delay_den == 100);
        CHECK(frame.info.dispose == 0);
        CHECK(frame.info.transparent_index == -1);
        CHECK(frame.info.is_default_image);
        CHECK(!frame.info.interlaced);
        CHECK(!frame.info.has_local_palette);
        CHECK(frame.entry.size == 5); /* min size + len + 2 bytes + terminator */
        CHECK(frame.entry.pts == 0 && frame.entry.duration == 0);
    }

    const std::string path = bs_test::temp_path("gif_static", ".gif");
    CHECK(bs_test::write_bytes(path, gif));
    auto demuxer = bs::demux::Demuxer::init(path);
    CHECK(demuxer.ok());
    CHECK(demuxer.container() == Container::Gif);
    CHECK(demuxer.data().size() == gif.size());

    auto tracks = demuxer.tracks();
    CHECK(tracks.size() == 1);
    if (tracks.size() == 1) {
        auto& track = tracks[0];
        CHECK(track.id == 1);
        CHECK(track.is_image);
        CHECK(!track.is_video && !track.is_audio && !track.is_subtitle);
        CHECK(track.codec == Codec::Gif);
        CHECK(track.codec_name == "gif");
        CHECK(track.framing == NalFramingMode::RawFrame);
        CHECK(track.width == 2 && track.height == 2);
        CHECK(track.timescale == 100);
        CHECK(track.sample_count == 1);
        CHECK(track.sampleCount() == 1);
        CHECK(!track.image.animated);
        CHECK(track.image.canvas_width == 2 && track.image.canvas_height == 2);
        CHECK(track.image.global_palette.size() == 6);
        CHECK(track.image.global_palette[0] == 0x00);
        CHECK(track.image.global_palette[3] == 37);
        CHECK(track.image.global_palette.data() >= demuxer.data().data());
        CHECK(track.image.global_palette.data() <
              demuxer.data().data() + demuxer.data().size());
        CHECK(track.image.background_index == 0);
        CHECK(track.image.pixel_aspect_ratio == 0);
        CHECK(!track.image.has_loop_count);
        CHECK(!track.image.interlaced);

        bs::demux::SampleView sample;
        CHECK(track.next(sample));
        CHECK(!sample.data.empty());
        CHECK(sample.data.size() == 5);
        CHECK(sample.data[0] == 2); /* LZW minimum code size */
        CHECK(sample.data[1] == 2); /* first sub-block length */
        CHECK(sample.data[4] == 0); /* terminator inside the span */
        CHECK(sample.pts == 0);
        CHECK(sample.duration == 0);
        CHECK(sample.is_key);
        CHECK(sample.framing == NalFramingMode::RawFrame);
        CHECK(!track.next(sample));
    }
    bs_test::remove_file(path);
}

void test_animated_gif89a() {
    const Bytes gif = make_animated_gif89a();

    ParseResult parsed;
    CHECK(parse_bytes(gif, parsed));
    CHECK(parsed.frames.size() == 2);
    CHECK(parsed.image.animated);
    CHECK(parsed.image.canvas_width == 4 && parsed.image.canvas_height == 4);
    CHECK(parsed.image.global_palette.size() == 12);
    CHECK(parsed.image.background_index == 1);
    CHECK(parsed.image.has_loop_count);
    CHECK(parsed.image.loop_count == 3);
    CHECK(parsed.metadata.comment == "hello world");

    if (parsed.frames.size() == 2) {
        const auto& first = parsed.frames[0];
        CHECK(first.info.x == 0 && first.info.y == 0);
        CHECK(first.info.width == 4 && first.info.height == 4);
        CHECK(first.info.delay_num == 10);
        CHECK(first.info.delay_den == 100);
        CHECK(first.info.dispose == 2);
        CHECK(first.info.transparent_index == 1);
        CHECK(first.info.is_default_image);
        CHECK(!first.info.has_local_palette);
        CHECK(first.entry.pts == 0 && first.entry.duration == 10);

        const auto& second = parsed.frames[1];
        CHECK(second.info.x == 1 && second.info.y == 1);
        CHECK(second.info.width == 2 && second.info.height == 2);
        CHECK(second.info.delay_num == 20);
        CHECK(second.info.delay_den == 100);
        CHECK(second.info.dispose == 1);
        CHECK(second.info.transparent_index == -1);
        CHECK(!second.info.is_default_image);
        CHECK(second.info.interlaced);
        CHECK(second.info.has_local_palette);
        CHECK(second.info.local_palette.size() == 6);
        CHECK(second.info.local_palette[3] == 37);
        CHECK(second.info.local_palette.data() >= gif.data());
        CHECK(second.info.local_palette.data() < gif.data() + gif.size());
        CHECK(second.entry.pts == 10 && second.entry.duration == 20);
    }

    /* Loop count and application identifier land in container metadata. */
    bool saw_loop_metadata = false;
    bool saw_app_metadata = false;
    for (const auto& entry : parsed.metadata.custom) {
        if (entry.first == "gif:loop_count" && entry.second == "3") {
            saw_loop_metadata = true;
        }
        if (entry.first == "gif:application" && entry.second == "NETSCAPE2.0") {
            saw_app_metadata = true;
        }
    }
    CHECK(saw_loop_metadata);
    CHECK(saw_app_metadata);

    const std::string path = bs_test::temp_path("gif_animated", ".gif");
    CHECK(bs_test::write_bytes(path, gif));
    auto demuxer = bs::demux::Demuxer::init(path);
    CHECK(demuxer.ok());
    CHECK(demuxer.container() == Container::Gif);
    CHECK(demuxer.metadata().comment == "hello world");

    auto tracks = demuxer.tracks();
    CHECK(tracks.size() == 1);
    if (tracks.size() == 1) {
        auto& track = tracks[0];
        CHECK(track.is_image);
        CHECK(track.codec == Codec::Gif);
        CHECK(track.width == 4 && track.height == 4);
        CHECK(track.timescale == 100);
        CHECK(track.sample_count == 2);
        CHECK(track.image.animated);
        CHECK(track.image.has_loop_count);
        CHECK(track.image.loop_count == 3);
        CHECK(track.image.global_palette.size() == 12);
        CHECK(track.image.global_palette[3] == 37);
        CHECK(track.image.global_palette.data() >= demuxer.data().data());
        CHECK(track.image.global_palette.data() <
              demuxer.data().data() + demuxer.data().size());
        CHECK(!track.image.interlaced);

        bs::demux::SampleView first;
        CHECK(track.next(first));
        CHECK(!first.data.empty());
        CHECK(first.pts == 0 && first.duration == 10);
        CHECK(first.image.x == 0 && first.image.y == 0);
        CHECK(first.image.width == 4 && first.image.height == 4);
        CHECK(first.image.delay_num == 10);
        CHECK(first.image.delay_den == 100);
        CHECK(first.image.dispose == 2);
        CHECK(first.image.transparent_index == 1);
        CHECK(first.image.is_default_image);
        CHECK(!first.image.interlaced);
        CHECK(!first.image.has_local_palette);
        CHECK(first.image.local_palette.empty());

        bs::demux::SampleView second;
        CHECK(track.next(second));
        CHECK(!second.data.empty());
        CHECK(second.pts == 10 && second.duration == 20);
        CHECK(second.image.x == 1 && second.image.y == 1);
        CHECK(second.image.width == 2 && second.image.height == 2);
        CHECK(second.image.delay_num == 20);
        CHECK(second.image.delay_den == 100);
        CHECK(second.image.dispose == 1);
        CHECK(second.image.transparent_index == -1);
        CHECK(!second.image.is_default_image);
        CHECK(second.image.interlaced);
        CHECK(second.image.has_local_palette);
        CHECK(second.image.local_palette.size() == 6);
        CHECK(second.image.local_palette[3] == 37);
        CHECK(second.image.local_palette.data() >= demuxer.data().data());
        CHECK(second.image.local_palette.data() <
              demuxer.data().data() + demuxer.data().size());
        CHECK(!track.next(second));
    }
    bs_test::remove_file(path);
}

void test_static_gif87a() {
    const Bytes gif = make_static_gif87a();

    ParseResult parsed;
    CHECK(parse_bytes(gif, parsed));
    CHECK(parsed.frames.size() == 1);
    CHECK(!parsed.image.animated);
    CHECK(parsed.image.global_palette.size() == 6);
    if (parsed.frames.size() == 1) {
        CHECK(parsed.frames[0].info.delay_num == 0);
        CHECK(parsed.frames[0].info.dispose == 0);
        CHECK(parsed.frames[0].info.transparent_index == -1);
        CHECK(parsed.frames[0].info.is_default_image);
    }

    auto demuxer = bs::demux::Demuxer::init(
        std::span<const std::uint8_t>(gif.data(), gif.size())
    );
    CHECK(demuxer.ok());
    CHECK(demuxer.container() == Container::Gif);
    auto tracks = demuxer.tracks();
    CHECK(tracks.size() == 1);
    if (tracks.size() == 1) {
        CHECK(tracks[0].is_image);
        CHECK(tracks[0].codec == Codec::Gif);
        CHECK(tracks[0].sample_count == 1);
        CHECK(tracks[0].image.global_palette.size() == 6);
    }
}

void test_malformed() {
    /* Truncated logical screen descriptor. */
    {
        const Bytes bytes{'G', 'I', 'F', '8', '9', 'a', 0x02, 0x00, 0x02};
        CHECK(!demux_ok(bytes));
    }

    /* Global palette flagged but its bytes run past EOF. */
    {
        Bytes bytes;
        put_ascii(bytes, "GIF89a", 6);
        put_screen(bytes, 2, 2, 0x87); /* 256-entry table requested */
        CHECK(!demux_ok(bytes));

        ParseResult parsed;
        parsed.image.loop_count = 99; /* must be cleared on failure */
        CHECK(!parse_bytes(bytes, parsed));
        CHECK(parsed.frames.empty());
        CHECK(parsed.image.loop_count == 0);
    }

    /* Sub-block length past EOF (no terminating zero either). */
    {
        Bytes bytes;
        put_ascii(bytes, "GIF89a", 6);
        put_screen(bytes, 2, 2, 0x00);
        bytes.push_back(0x2C);
        put_u16(bytes, 0);
        put_u16(bytes, 0);
        put_u16(bytes, 2);
        put_u16(bytes, 2);
        bytes.push_back(0x00);
        bytes.push_back(2); /* LZW minimum code size */
        bytes.push_back(5); /* claimed sub-block length */
        bytes.push_back(0x44);
        bytes.push_back(0x01);
        CHECK(!demux_ok(bytes));
    }

    /* Valid structure with no image frames. */
    {
        Bytes bytes;
        put_ascii(bytes, "GIF89a", 6);
        put_screen(bytes, 2, 2, 0x00);
        bytes.push_back(0x3B);
        CHECK(!demux_ok(bytes));
    }

    /* Image rectangle outside the logical screen. */
    {
        Bytes bytes;
        put_ascii(bytes, "GIF89a", 6);
        put_screen(bytes, 2, 2, 0x00);
        put_image(bytes, 2, 0, 2, 2, 0x00, {}, {0x44});
        bytes.push_back(0x3B);
        CHECK(!demux_ok(bytes));
    }

    /* Malformed graphic control extension (block size must be 4). */
    {
        Bytes bytes;
        put_ascii(bytes, "GIF89a", 6);
        put_screen(bytes, 2, 2, 0x00);
        bytes.push_back(0x21);
        bytes.push_back(0xF9);
        bytes.push_back(3);
        bytes.push_back(0);
        bytes.push_back(0);
        bytes.push_back(0);
        bytes.push_back(0);
        put_image(bytes, 0, 0, 2, 2, 0x00, {}, {0x44});
        bytes.push_back(0x3B);
        CHECK(!demux_ok(bytes));
    }

    /*
     * Missing trailer after a complete frame is accepted by design (real
     * files are often truncated after the last frame).
     */
    {
        Bytes bytes = make_static_gif89a();
        CHECK(bytes.back() == 0x3B);
        bytes.pop_back();
        CHECK(demux_ok(bytes));

        auto demuxer = bs::demux::Demuxer::init(
            std::span<const std::uint8_t>(bytes.data(), bytes.size())
        );
        CHECK(demuxer.ok());
        auto tracks = demuxer.tracks();
        CHECK(tracks.size() == 1 && tracks[0].sample_count == 1);
    }

    /* Frame-count cap: the low-level parser must fail without partial output. */
    {
        Bytes bytes;
        put_ascii(bytes, "GIF89a", 6);
        put_screen(bytes, 2, 2, 0x00);
        put_image(bytes, 0, 0, 2, 2, 0x00, {}, {0x44});
        put_image(bytes, 0, 0, 2, 2, 0x00, {}, {0x44});
        put_image(bytes, 0, 0, 2, 2, 0x00, {}, {0x44});
        bytes.push_back(0x3B);

        ParseResult parsed;
        CHECK(!parse_bytes(bytes, parsed, 2));
        CHECK(parsed.frames.empty());

        CHECK(parse_bytes(bytes, parsed));
        CHECK(parsed.frames.size() == 3);
    }
}

}  // namespace

int main() {
    test_static_gif89a();
    test_animated_gif89a();
    test_static_gif87a();
    test_malformed();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }

    return 0;
}
