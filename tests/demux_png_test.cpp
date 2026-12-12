// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

/*
 * PNG demuxer tests: synthetic files only.  CRCs are written as zeroes on
 * purpose: the demuxer must validate chunk bounds but not CRC values.
 */
#include "demux/demuxer.hpp"
#include "test_temp.hpp"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "FAIL: " #cond " at line " << __LINE__ << "\n";     \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

using Bytes = std::vector<std::uint8_t>;

const std::uint8_t kSignature[8] = {
    0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au
};

void put_u16_be(Bytes& d, std::uint16_t v) {
    d.push_back(static_cast<std::uint8_t>(v >> 8));
    d.push_back(static_cast<std::uint8_t>(v));
}

void put_u32_be(Bytes& d, std::uint32_t v) {
    d.push_back(static_cast<std::uint8_t>(v >> 24));
    d.push_back(static_cast<std::uint8_t>(v >> 16));
    d.push_back(static_cast<std::uint8_t>(v >> 8));
    d.push_back(static_cast<std::uint8_t>(v));
}

void put_bytes(Bytes& d, const std::string& s) {
    d.insert(d.end(), s.begin(), s.end());
}

Bytes png_signature() {
    return Bytes(std::begin(kSignature), std::end(kSignature));
}

void append_chunk(Bytes& d, const char* type, const Bytes& payload) {
    put_u32_be(d, static_cast<std::uint32_t>(payload.size()));
    for (int i = 0; i < 4; ++i) {
        d.push_back(static_cast<std::uint8_t>(type[i]));
    }
    d.insert(d.end(), payload.begin(), payload.end());
    put_u32_be(d, 0u);  // CRC intentionally not validated
}

Bytes ihdr_payload(
    std::uint32_t width,
    std::uint32_t height,
    std::uint8_t depth,
    std::uint8_t color,
    std::uint8_t compression = 0,
    std::uint8_t filter = 0,
    std::uint8_t interlace = 0
) {
    Bytes d;
    put_u32_be(d, width);
    put_u32_be(d, height);
    d.push_back(depth);
    d.push_back(color);
    d.push_back(compression);
    d.push_back(filter);
    d.push_back(interlace);
    return d;
}

Bytes text_payload(const std::string& keyword, const std::string& text) {
    Bytes d;
    put_bytes(d, keyword);
    d.push_back(0u);
    put_bytes(d, text);
    return d;
}

Bytes itxt_payload(
    const std::string& keyword,
    const std::string& text,
    bool compressed = false
) {
    Bytes d;
    put_bytes(d, keyword);
    d.push_back(0u);
    d.push_back(compressed ? 1u : 0u);
    d.push_back(0u);  // compression method
    put_bytes(d, "en");
    d.push_back(0u);
    put_bytes(d, "");
    d.push_back(0u);
    put_bytes(d, text);
    return d;
}

Bytes fctl_payload(
    std::uint32_t sequence,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t x,
    std::uint32_t y
) {
    Bytes d;
    put_u32_be(d, sequence);
    put_u32_be(d, width);
    put_u32_be(d, height);
    put_u32_be(d, x);
    put_u32_be(d, y);
    put_u16_be(d, 1u);    // delay numerator
    put_u16_be(d, 10u);   // delay denominator
    d.push_back(0u);      // dispose
    d.push_back(0u);      // blend
    return d;
}

bool has_custom(
    const bs::demux::ContainerMetadata& m,
    const std::string& key,
    const std::string& value
) {
    for (const auto& kv : m.custom) {
        if (kv.first == key && kv.second == value) {
            return true;
        }
    }
    return false;
}

std::string write_png(const std::string& prefix, const Bytes& png) {
    const std::string path = bs_test::temp_path(prefix, ".png");
    CHECK(bs_test::write_bytes(path, png));
    return path;
}

void test_minimal() {
    Bytes png = png_signature();
    append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 8u, 6u));
    append_chunk(png, "IDAT", Bytes{});
    append_chunk(png, "IEND", Bytes{});

    const std::string path = write_png("png_min", png);
    auto d = bs::demux::Demuxer::init(path);

    CHECK(d.ok());
    CHECK(d.container() == bs::demux::Container::Png);

    auto tracks = d.tracks();
    CHECK(tracks.size() == 1u);
    if (tracks.size() == 1u) {
        auto& t = tracks[0];
        CHECK(t.id == 1u);
        CHECK(t.is_image);
        CHECK(!t.is_video);
        CHECK(!t.is_audio);
        CHECK(!t.is_subtitle);
        CHECK(t.codec == bs::Codec::Png);
        CHECK(t.codec_name == "png");
        CHECK(t.width == 1u);
        CHECK(t.height == 1u);
        CHECK(t.timescale == 1u);
        CHECK(t.sampleCount() == 1u);
        CHECK(t.framing == bs::NalFramingMode::RawFrame);

        CHECK(t.image.canvas_width == 1u);
        CHECK(t.image.canvas_height == 1u);
        CHECK(t.image.bit_depth == 8u);
        CHECK(t.image.color_type == 6u);
        CHECK(!t.image.interlaced);
        CHECK(!t.image.animated);
        CHECK(!t.image.has_loop_count);

        bs::demux::SampleView s;
        CHECK(t.next(s));
        CHECK(s);
        CHECK(s.data.size() == png.size());
        CHECK(s.data.size() >= 8u &&
              std::memcmp(s.data.data(), kSignature, 8u) == 0);
        CHECK(s.pts == 0);
        CHECK(s.dts == 0);
        CHECK(s.duration == 1);
        CHECK(s.is_key);
        CHECK(s.framing == bs::NalFramingMode::RawFrame);

        bs::demux::SampleView extra;
        CHECK(!t.next(extra));
    }

    bs_test::remove_file(path);
}

void test_metadata() {
    Bytes png = png_signature();
    append_chunk(png, "IHDR", ihdr_payload(4u, 2u, 8u, 2u));
    append_chunk(png, "tEXt", text_payload("Title", "Synthetic PNG"));
    append_chunk(png, "tEXt", text_payload("Author", "Alice"));
    append_chunk(png, "tEXt", text_payload("Comment", "hello"));
    append_chunk(png, "tEXt", text_payload("Software", "bsparser-test"));
    append_chunk(png, "iTXt", itxt_payload("Copyright", "CC0-1.0"));
    append_chunk(png, "iTXt", itxt_payload("Description", "ignored if compressed", true));
    append_chunk(
        png, "tIME", Bytes{0x07u, 0xE8u, 5u, 6u, 7u, 8u, 9u}
    );  // 2024-05-06 07:08:09 UTC
    append_chunk(png, "pHYs", Bytes{
        0x00u, 0x00u, 0x0Bu, 0x13u,  // 2835 px/metre
        0x00u, 0x00u, 0x0Bu, 0x13u,
        0x01u
    });
    append_chunk(png, "gAMA", Bytes{0x00u, 0x00u, 0xB1u, 0x8Fu});
    append_chunk(png, "IDAT", Bytes{});
    append_chunk(png, "IEND", Bytes{});

    const std::string path = write_png("png_meta", png);
    auto d = bs::demux::Demuxer::init(path);

    CHECK(d.ok());
    const auto& m = d.metadata();
    CHECK(m.title == "Synthetic PNG");
    CHECK(m.artist == "Alice");
    CHECK(m.comment == "hello");
    CHECK(m.copyright == "CC0-1.0");
    CHECK(has_custom(m, "Software", "bsparser-test"));
    CHECK(has_custom(m, "creation_time_utc", "2024-05-06 07:08:09 UTC"));
    CHECK(has_custom(m, "pixels_per_unit_x", "2835"));
    CHECK(has_custom(m, "pixels_per_unit_y", "2835"));
    CHECK(has_custom(m, "pixel_unit", "meter"));
    CHECK(has_custom(m, "gamma_x100000", "45455"));
    /* Compressed iTXt must not be decoded (no zlib), but must not fail. */
    bool compressed_seen = false;
    for (const auto& kv : m.custom) {
        if (kv.first.rfind("itxt_compressed_", 0) == 0) {
            compressed_seen = true;
        }
    }
    CHECK(compressed_seen);

    bs_test::remove_file(path);
}

void test_apng() {
    Bytes png = png_signature();
    append_chunk(png, "IHDR", ihdr_payload(2u, 2u, 8u, 6u));

    Bytes actl;
    put_u32_be(actl, 2u);  // frames
    put_u32_be(actl, 3u);  // loops
    append_chunk(png, "acTL", actl);

    append_chunk(png, "fcTL", fctl_payload(0u, 2u, 2u, 0u, 0u));
    append_chunk(png, "IDAT", Bytes{0x00u});
    append_chunk(png, "fcTL", fctl_payload(1u, 2u, 2u, 0u, 0u));

    Bytes fdat;
    put_u32_be(fdat, 2u);  // sequence number
    for (int i = 0; i < 4; ++i) {
        fdat.push_back(0u);
    }
    append_chunk(png, "fdAT", fdat);
    append_chunk(png, "IEND", Bytes{});

    const std::string path = write_png("png_apng", png);
    auto d = bs::demux::Demuxer::init(path);

    CHECK(d.ok());
    auto tracks = d.tracks();
    CHECK(tracks.size() == 1u);
    if (tracks.size() == 1u) {
        auto& t = tracks[0];
        CHECK(t.is_image);
        CHECK(t.image.animated);
        CHECK(t.image.has_loop_count);
        CHECK(t.image.loop_count == 3u);
        CHECK(t.image.canvas_width == 2u);
        CHECK(t.image.canvas_height == 2u);
        CHECK(t.sampleCount() == 1u);

        bs::demux::SampleView s;
        CHECK(t.next(s));
        CHECK(s.data.size() == png.size());
    }

    bs_test::remove_file(path);
}

void expect_rejected(const std::string& prefix, const Bytes& png) {
    const std::string path = write_png(prefix, png);
    auto d = bs::demux::Demuxer::init(path);
    CHECK(!d.ok());
    CHECK(d.tracks().empty());
    bs_test::remove_file(path);
}

void test_malformed() {
    /* IHDR not the first chunk. */
    {
        Bytes png = png_signature();
        append_chunk(png, "tEXt", text_payload("Title", "too early"));
        append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 8u, 6u));
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_bad_order", png);
    }

    /* Chunk length runs past EOF (header only, no payload/CRC). */
    {
        Bytes png = png_signature();
        append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 8u, 6u));
        put_u32_be(png, 0x1000u);
        put_bytes(png, "IDAT");
        expect_rejected("png_bad_len", png);
    }

    /* Chunk length claims more payload than remains. */
    {
        Bytes png = png_signature();
        append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 8u, 6u));
        put_u32_be(png, 100u);
        put_bytes(png, "IDAT");
        put_u32_be(png, 0u);  // only four payload bytes follow
        expect_rejected("png_short_payload", png);
    }

    /* Zero dimensions. */
    {
        Bytes png = png_signature();
        append_chunk(png, "IHDR", ihdr_payload(0u, 1u, 8u, 6u));
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_zero_w", png);
    }
    {
        Bytes png = png_signature();
        append_chunk(png, "IHDR", ihdr_payload(1u, 0u, 8u, 6u));
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_zero_h", png);
    }

    /* Reserved / unsupported color type and bit-depth combinations. */
    {
        Bytes png = png_signature();
        append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 8u, 1u));
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_color", png);
    }
    {
        Bytes png = png_signature();
        append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 4u, 2u));
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_depth", png);
    }
    {
        Bytes png = png_signature();
        append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 4u, 6u));
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_depth_rgba", png);
    }

    /* Invalid compression / filter / interlace methods. */
    {
        Bytes png = png_signature();
        append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 8u, 6u, 1u));
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_compression", png);
    }
    {
        Bytes png = png_signature();
        append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 8u, 6u, 0u, 1u));
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_filter", png);
    }
    {
        Bytes png = png_signature();
        append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 8u, 6u, 0u, 0u, 2u));
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_interlace", png);
    }

    /* IHDR with the wrong payload size. */
    {
        Bytes png = png_signature();
        Bytes short_ihdr(12u, 0u);
        append_chunk(png, "IHDR", short_ihdr);
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_short_ihdr", png);
    }

    /* Bad signature. */
    {
        Bytes png = png_signature();
        png[1] = 0x00u;
        append_chunk(png, "IHDR", ihdr_payload(1u, 1u, 8u, 6u));
        append_chunk(png, "IEND", Bytes{});
        expect_rejected("png_bad_sig", png);
    }
}

}  // namespace

int main() {
    test_minimal();
    test_metadata();
    test_apng();
    test_malformed();

    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    return 0;
}
