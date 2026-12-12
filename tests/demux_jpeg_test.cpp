// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

/*
 * JPEG demuxer test: synthetic baseline / progressive / Exif files plus
 * malformed headers.  The demuxer only walks the marker stream up to SOS,
 * so the tests build headers and do not need real entropy-coded data.
 */
#include <demux/demuxer.hpp>

#include "test_temp.hpp"

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <span>
#include <string>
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

void put_u16(std::vector<std::uint8_t>& v, std::uint16_t value) {
    v.push_back(static_cast<std::uint8_t>(value >> 8));
    v.push_back(static_cast<std::uint8_t>(value & 0xFFu));
}

void put_u32_le(std::vector<std::uint8_t>& v, std::uint32_t value) {
    v.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    v.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
    v.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFu));
    v.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFu));
}

void put_u16_le(std::vector<std::uint8_t>& v, std::uint16_t value) {
    v.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    v.push_back(static_cast<std::uint8_t>(value >> 8));
}

void append(std::vector<std::uint8_t>& v, const std::vector<std::uint8_t>& tail) {
    v.insert(v.end(), tail.begin(), tail.end());
}

void append_ascii(std::vector<std::uint8_t>& v, const char* s) {
    while (*s != '\0') {
        v.push_back(static_cast<std::uint8_t>(*s++));
    }
}

std::vector<std::uint8_t> segment(
    std::uint8_t marker, const std::vector<std::uint8_t>& payload
) {
    std::vector<std::uint8_t> out;
    out.push_back(0xFF);
    out.push_back(marker);
    put_u16(out, static_cast<std::uint16_t>(payload.size() + 2u));
    append(out, payload);
    return out;
}

std::vector<std::uint8_t> jfif_app0() {
    std::vector<std::uint8_t> payload;
    append_ascii(payload, "JFIF");
    payload.push_back(0x00); /* identifier terminator */
    payload.push_back(0x01); /* version major */
    payload.push_back(0x02); /* version minor */
    payload.push_back(0x01); /* density units: dots per inch */
    put_u16(payload, 72);    /* X density */
    put_u16(payload, 72);    /* Y density */
    payload.push_back(0x00); /* thumbnail width */
    payload.push_back(0x00); /* thumbnail height */
    return segment(0xE0, payload);
}

std::vector<std::uint8_t> sof_segment(
    std::uint8_t marker,
    std::uint16_t width,
    std::uint16_t height,
    std::uint8_t precision = 8,
    std::uint8_t components = 3
) {
    std::vector<std::uint8_t> payload;
    payload.push_back(precision);
    put_u16(payload, height);
    put_u16(payload, width);
    payload.push_back(components);
    for (std::uint8_t i = 0; i < components; ++i) {
        payload.push_back(static_cast<std::uint8_t>(i + 1u));
        payload.push_back(0x11); /* 1x1 sampling */
        payload.push_back(i == 0 ? 0x00 : 0x01); /* quantisation table */
    }
    return segment(marker, payload);
}

std::vector<std::uint8_t> sos_segment(std::uint8_t components = 3) {
    std::vector<std::uint8_t> payload;
    payload.push_back(components);
    for (std::uint8_t i = 0; i < components; ++i) {
        payload.push_back(static_cast<std::uint8_t>(i + 1u));
        payload.push_back(static_cast<std::uint8_t>(i == 0 ? 0x00 : 0x11));
    }
    payload.push_back(0x00); /* Ss */
    payload.push_back(0x3F); /* Se */
    payload.push_back(0x00); /* Ah / Al */
    return segment(0xDA, payload);
}

std::vector<std::uint8_t> make_jpeg(
    std::uint8_t sof_marker = 0xC0,
    std::uint16_t width = 3,
    std::uint16_t height = 2,
    bool with_jfif = true
) {
    std::vector<std::uint8_t> jpeg{0xFF, 0xD8};
    if (with_jfif) {
        append(jpeg, jfif_app0());
    }
    append(jpeg, sof_segment(sof_marker, width, height));
    append(jpeg, sos_segment());
    /* A little fake entropy-coded payload, then EOI. */
    jpeg.insert(jpeg.end(), {0x12, 0x34, 0x56, 0x78});
    jpeg.push_back(0xFF);
    jpeg.push_back(0xD9);
    return jpeg;
}

/*
 * Minimal little-endian TIFF inside APP1:
 * IFD0 has orientation, make, model and an Exif-IFD pointer; the Exif
 * IFD carries DateTimeOriginal.
 */
std::vector<std::uint8_t> exif_app1() {
    std::vector<std::uint8_t> tiff;
    append_ascii(tiff, "II");
    put_u16_le(tiff, 42);
    put_u32_le(tiff, 8); /* IFD0 offset */

    /* IFD0: 4 entries at offset 8, table ends at 62. */
    put_u16_le(tiff, 4);
    put_u16_le(tiff, 0x0112); /* Orientation */
    put_u16_le(tiff, 3);      /* SHORT */
    put_u32_le(tiff, 1);
    put_u16_le(tiff, 6);      /* rotate 90 CW */
    put_u16_le(tiff, 0);
    put_u16_le(tiff, 0x010F); /* Make */
    put_u16_le(tiff, 2);      /* ASCII */
    put_u32_le(tiff, 5);      /* "Test\0" */
    put_u32_le(tiff, 62);     /* string offset */
    put_u16_le(tiff, 0x0110); /* Model */
    put_u16_le(tiff, 2);      /* ASCII */
    put_u32_le(tiff, 4);      /* "Cam\0" fits inline */
    tiff.insert(tiff.end(), {'C', 'a', 'm', 0x00});
    put_u16_le(tiff, 0x8769); /* Exif IFD pointer */
    put_u16_le(tiff, 4);      /* LONG */
    put_u32_le(tiff, 1);
    put_u32_le(tiff, 67);     /* Exif IFD offset */
    put_u32_le(tiff, 0);      /* next IFD */

    append_ascii(tiff, "Test"); /* make string at offset 62 */
    tiff.push_back(0x00);

    /* Exif IFD at 67: one DateTimeOriginal entry, table ends at 85. */
    put_u16_le(tiff, 1);
    put_u16_le(tiff, 0x9003); /* DateTimeOriginal */
    put_u16_le(tiff, 2);      /* ASCII */
    put_u32_le(tiff, 20);     /* includes terminator */
    put_u32_le(tiff, 85);     /* string offset */
    put_u32_le(tiff, 0);      /* next IFD */
    append_ascii(tiff, "2026:01:02 03:04:05");
    tiff.push_back(0x00);

    std::vector<std::uint8_t> payload;
    append_ascii(payload, "Exif");
    payload.push_back(0x00);
    payload.push_back(0x00);
    append(payload, tiff);
    return segment(0xE1, payload);
}

std::vector<std::uint8_t> xmp_app1() {
    std::vector<std::uint8_t> payload;
    append_ascii(payload, "http://ns.adobe.com/xap/1.0/");
    payload.push_back(0x00);
    append_ascii(payload, "<x:xmpmeta/>");
    return segment(0xE1, payload);
}

std::vector<std::uint8_t> icc_app2() {
    std::vector<std::uint8_t> payload;
    append_ascii(payload, "ICC_PROFILE");
    payload.push_back(0x00);
    payload.push_back(0x01); /* chunk sequence number */
    payload.push_back(0x02); /* total chunk count */
    payload.insert(payload.end(), {0x00, 0x00, 0x00, 0x00});
    return segment(0xE2, payload);
}

std::string custom_value(
    const bs::demux::ContainerMetadata& metadata, const std::string& key
) {
    for (const auto& entry : metadata.custom) {
        if (entry.first == key) {
            return entry.second;
        }
    }
    return {};
}

void test_baseline_file() {
    const std::vector<std::uint8_t> jpeg = make_jpeg(0xC0, 3, 2);
    const std::string path = bs_test::temp_path("jpeg_baseline", ".jpg");
    CHECK(bs_test::write_bytes(path, jpeg));

    auto demuxer = bs::demux::Demuxer::init(path);
    CHECK(demuxer.ok());
    CHECK(demuxer.container() == bs::demux::Container::Jpeg);
    CHECK(!demuxer.data().empty());

    auto tracks = demuxer.tracks();
    CHECK(tracks.size() == 1);
    if (!tracks.empty()) {
        auto& track = tracks[0];
        CHECK(track.id == 1);
        CHECK(track.is_image);
        CHECK(!track.is_audio);
        CHECK(!track.is_video);
        CHECK(!track.is_subtitle);
        CHECK(track.codec == bs::Codec::Jpeg);
        CHECK(track.codec_name == "jpeg");
        CHECK(track.width == 3);
        CHECK(track.height == 2);
        CHECK(track.timescale == 1);
        CHECK(track.sample_count == 1);
        CHECK(track.sampleCount() == 1);
        CHECK(track.image.animated == false);
        CHECK(track.image.canvas_width == 3);
        CHECK(track.image.canvas_height == 2);
        CHECK(track.image.bit_depth == 8);
        CHECK(track.image.components == 3);
        CHECK(track.image.progressive == false);

        bs::demux::SampleView sample;
        CHECK(track.next(sample));
        CHECK(sample.data.size() == jpeg.size());
        CHECK(sample.data.size() >= 2);
        if (sample.data.size() >= 2) {
            CHECK(sample.data[0] == 0xFF);
            CHECK(sample.data[1] == 0xD8);
        }
        CHECK(sample.pts == 0);
        CHECK(sample.dts == 0);
        CHECK(sample.duration == 1);
        CHECK(sample.is_key);
        CHECK(sample.framing == bs::NalFramingMode::RawFrame);
        CHECK(!track.hasNext());
    }

    const auto& metadata = demuxer.metadata();
    CHECK(custom_value(metadata, "jfif_version") == "1.2");
    CHECK(custom_value(metadata, "jfif_density_units") == "1");
    CHECK(custom_value(metadata, "jfif_x_density") == "72");
    CHECK(custom_value(metadata, "jfif_y_density") == "72");

    bs_test::remove_file(path);
}

void test_progressive_span() {
    const std::vector<std::uint8_t> jpeg = make_jpeg(0xC2, 4, 5);
    auto demuxer =
        bs::demux::Demuxer::init(std::span<const std::uint8_t>(jpeg.data(), jpeg.size()));

    CHECK(demuxer.ok());
    auto tracks = demuxer.tracks();
    CHECK(tracks.size() == 1);
    if (!tracks.empty()) {
        const auto& track = tracks[0];
        CHECK(track.codec == bs::Codec::Jpeg);
        CHECK(track.width == 4);
        CHECK(track.height == 5);
        CHECK(track.image.canvas_width == 4);
        CHECK(track.image.canvas_height == 5);
        CHECK(track.image.progressive == true);
    }

    /* A lossless SOF3 header must parse too (not progressive). */
    auto lossless = make_jpeg(0xC3, 6, 7);
    auto demuxer2 = bs::demux::Demuxer::init(
        std::span<const std::uint8_t>(lossless.data(), lossless.size())
    );
    CHECK(demuxer2.ok());
    auto tracks2 = demuxer2.tracks();
    CHECK(tracks2.size() == 1);
    if (!tracks2.empty()) {
        CHECK(tracks2[0].width == 6);
        CHECK(tracks2[0].height == 7);
        CHECK(tracks2[0].image.progressive == false);
    }
}

void test_exif_metadata() {
    std::vector<std::uint8_t> jpeg{0xFF, 0xD8};
    append(jpeg, jfif_app0());
    append(jpeg, exif_app1());
    append(jpeg, xmp_app1());
    append(jpeg, icc_app2());
    /* An extra 0xFF fill byte before SOF must be skipped. */
    jpeg.push_back(0xFF);
    append(jpeg, sof_segment(0xC0, 3, 2));
    append(jpeg, sos_segment());
    jpeg.push_back(0xFF);
    jpeg.push_back(0xD9);

    auto demuxer =
        bs::demux::Demuxer::init(std::span<const std::uint8_t>(jpeg.data(), jpeg.size()));
    CHECK(demuxer.ok());

    const auto& metadata = demuxer.metadata();
    CHECK(custom_value(metadata, "exif_orientation") == "6");
    CHECK(custom_value(metadata, "exif_make") == "Test");
    CHECK(custom_value(metadata, "exif_model") == "Cam");
    CHECK(custom_value(metadata, "exif_datetime_original") == "2026:01:02 03:04:05");
    CHECK(custom_value(metadata, "xmp_present") == "1");
    CHECK(custom_value(metadata, "icc_profile_present") == "1");
    CHECK(custom_value(metadata, "icc_profile_chunks") == "2");
}

void test_malformed() {
    /* APP0 segment length claims 16 bytes but the file ends after 3. */
    const std::vector<std::uint8_t> truncated_app0{
        0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A
    };
    auto a = bs::demux::Demuxer::init(
        std::span<const std::uint8_t>(truncated_app0.data(), truncated_app0.size())
    );
    CHECK(!a.ok());

    /* SOS and EOI without any SOF segment. */
    std::vector<std::uint8_t> missing_sof{0xFF, 0xD8};
    append(missing_sof, jfif_app0());
    append(missing_sof, sos_segment());
    missing_sof.push_back(0xFF);
    missing_sof.push_back(0xD9);
    auto b = bs::demux::Demuxer::init(
        std::span<const std::uint8_t>(missing_sof.data(), missing_sof.size())
    );
    CHECK(!b.ok());

    /* SOF present but width is zero. */
    std::vector<std::uint8_t> zero_width{0xFF, 0xD8};
    append(zero_width, sof_segment(0xC0, 0, 2));
    append(zero_width, sos_segment());
    zero_width.push_back(0xFF);
    zero_width.push_back(0xD9);
    auto c = bs::demux::Demuxer::init(
        std::span<const std::uint8_t>(zero_width.data(), zero_width.size())
    );
    CHECK(!c.ok());

    /* SOF present but the SOS length runs past EOF. */
    std::vector<std::uint8_t> truncated_sos{0xFF, 0xD8};
    append(truncated_sos, sof_segment(0xC0, 3, 2));
    truncated_sos.insert(truncated_sos.end(), {0xFF, 0xDA, 0x00, 0x0C});
    auto d = bs::demux::Demuxer::init(
        std::span<const std::uint8_t>(truncated_sos.data(), truncated_sos.size())
    );
    CHECK(!d.ok());

    /* EOI before any SOF. */
    const std::vector<std::uint8_t> eoi_only{0xFF, 0xD8, 0xFF, 0xD9};
    auto e = bs::demux::Demuxer::init(
        std::span<const std::uint8_t>(eoi_only.data(), eoi_only.size())
    );
    CHECK(!e.ok());
}

}  // namespace

int main() {
    test_baseline_file();
    test_progressive_span();
    test_exif_metadata();
    test_malformed();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }

    return 0;
}
