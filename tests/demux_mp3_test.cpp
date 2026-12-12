// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

/*
 * MP3 demuxer tests: synthetic raw MPEG audio plus ID3v2/ID3v1 tags,
 * a Xing VBR header and malformed inputs.
 */
#include <demux/demuxer.hpp>
#include "test_temp.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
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

void append_ascii(Bytes& out, const char* text) {
    while (*text != '\0') {
        out.push_back(static_cast<std::uint8_t>(*text++));
    }
}

void put_syncsafe32(Bytes& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 21) & 0x7Fu));
    out.push_back(static_cast<std::uint8_t>((value >> 14) & 0x7Fu));
    out.push_back(static_cast<std::uint8_t>((value >> 7) & 0x7Fu));
    out.push_back(static_cast<std::uint8_t>(value & 0x7Fu));
}

void write_be32_at(Bytes& out, std::size_t offset, std::uint32_t value) {
    out[offset] = static_cast<std::uint8_t>(value >> 24);
    out[offset + 1] = static_cast<std::uint8_t>(value >> 16);
    out[offset + 2] = static_cast<std::uint8_t>(value >> 8);
    out[offset + 3] = static_cast<std::uint8_t>(value);
}

void write_le32_at(Bytes& out, std::size_t offset, std::uint32_t value) {
    out[offset] = static_cast<std::uint8_t>(value);
    out[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    out[offset + 2] = static_cast<std::uint8_t>(value >> 16);
    out[offset + 3] = static_cast<std::uint8_t>(value >> 24);
}

Bytes utf8_bytes(const std::string& text) {
    return Bytes(text.begin(), text.end());
}

Bytes utf16le_bytes(const std::string& text) {
    Bytes out{0xFF, 0xFE};
    for (const char c : text) {
        out.push_back(static_cast<std::uint8_t>(c));
        out.push_back(0x00);
    }
    return out;
}

void append_text_frame(
    Bytes& payload,
    const char* id,
    std::uint8_t encoding,
    const Bytes& text
) {
    append_ascii(payload, id);
    put_syncsafe32(payload, static_cast<std::uint32_t>(text.size() + 1u));
    payload.push_back(0x00); /* status flags */
    payload.push_back(0x00); /* format flags */
    payload.push_back(encoding);
    payload.insert(payload.end(), text.begin(), text.end());
}

Bytes make_id3v24_tag() {
    Bytes payload;
    append_text_frame(payload, "TIT2", 3, utf8_bytes("Test Title"));
    append_text_frame(payload, "TPE1", 3, utf8_bytes("Test Artist"));
    append_text_frame(payload, "TALB", 1, utf16le_bytes("Test Album"));
    append_text_frame(payload, "TDRC", 3, utf8_bytes("2026"));

    /* TXXX: encoding + description NUL + value. */
    Bytes txxx;
    append_ascii(txxx, "TXXX");
    Bytes body{3};
    append_ascii(body, "CUSTOM");
    body.push_back(0x00);
    const auto value = utf8_bytes("custom-value");
    body.insert(body.end(), value.begin(), value.end());
    put_syncsafe32(txxx, static_cast<std::uint32_t>(body.size()));
    txxx.push_back(0x00);
    txxx.push_back(0x00);
    txxx.insert(txxx.end(), body.begin(), body.end());
    payload.insert(payload.end(), txxx.begin(), txxx.end());

    Bytes tag;
    append_ascii(tag, "ID3");
    tag.push_back(0x04); /* major */
    tag.push_back(0x00); /* revision */
    tag.push_back(0x00); /* flags */
    put_syncsafe32(tag, static_cast<std::uint32_t>(payload.size()));
    tag.insert(tag.end(), payload.begin(), payload.end());
    return tag;
}

Bytes make_id3v2_header(std::uint32_t payload_size) {
    Bytes tag;
    append_ascii(tag, "ID3");
    tag.push_back(0x04);
    tag.push_back(0x00);
    tag.push_back(0x00);
    put_syncsafe32(tag, payload_size);
    return tag;
}

/* MPEG-1 Layer III, 128 kbps, 44.1 kHz, stereo, no padding. */
Bytes make_frame(std::size_t length = 417) {
    Bytes frame(length, 0x00);
    frame[0] = 0xFF;
    frame[1] = 0xFB;
    frame[2] = 0x90;
    frame[3] = 0x00;
    return frame;
}

void append_id3v1(Bytes& out, const char* title, const char* artist, const char* album) {
    Bytes tail(128, 0x00);
    tail[0] = 'T';
    tail[1] = 'A';
    tail[2] = 'G';

    const auto set = [&](std::size_t offset, std::size_t room, const char* text) {
        const std::size_t n = std::min(room, std::strlen(text));
        std::memcpy(tail.data() + offset, text, n);
    };

    set(3, 30, title);
    set(33, 30, artist);
    set(63, 30, album);
    set(93, 4, "1999");
    set(97, 28, "V1 Comment");
    tail[125] = 0x00;
    tail[126] = 7; /* ID3v1.1 track */
    tail[127] = 17;
    out.insert(out.end(), tail.begin(), tail.end());
}

/* Minimal APEv2 tag: optional 32-byte header plus a 32-byte footer. */
Bytes make_ape_tag(bool with_header) {
    Bytes tag;

    const auto append_block = [&](std::uint32_t flags) {
        Bytes block(32, 0x00);
        std::memcpy(block.data(), "APETAGEX", 8);
        write_le32_at(block, 8, 2000u); /* version */
        write_le32_at(block, 12, 32u);  /* items + footer, no header */
        write_le32_at(block, 16, 0u);   /* item count */
        write_le32_at(block, 20, flags);
        tag.insert(tag.end(), block.begin(), block.end());
    };

    if (with_header) {
        append_block(0xC0000000u); /* header present + this is the header */
    }
    append_block(0x80000000u); /* header present */
    return tag;
}

const std::string* custom_value(
    const bs::demux::ContainerMetadata& md, const std::string& key
) {
    for (const auto& entry : md.custom) {
        if (entry.first == key) {
            return &entry.second;
        }
    }
    return nullptr;
}

void test_basic_id3() {
    const std::string path = bs_test::temp_path("mp3_basic", ".mp3");

    Bytes file = make_id3v24_tag();
    const std::size_t audio_start = file.size();
    for (int i = 0; i < 3; ++i) {
        const Bytes frame = make_frame();
        file.insert(file.end(), frame.begin(), frame.end());
    }
    const std::size_t audio_end = file.size();
    append_id3v1(file, "V1 Title", "V1 Artist", "V1 Album");

    CHECK(bs_test::write_bytes(path, file));

    auto demux = bs::demux::Demuxer::init(path);
    CHECK(demux.ok());
    CHECK(demux.container() == bs::demux::Container::Mp3);

    if (demux.ok()) {
        auto tracks = demux.tracks();
        CHECK(tracks.size() == 1);

        auto track = demux.track(0);
        CHECK(track.valid());
        CHECK(track.is_audio);
        CHECK(!track.is_video);
        CHECK(track.codec == bs::Codec::Mp3);
        CHECK(track.audio_codec == bs::Codec::Mp3);
        CHECK(track.framing == bs::NalFramingMode::RawFrame);
        CHECK(track.codec_name == "mp3");
        CHECK(track.sample_rate == 44100);
        CHECK(track.channels == 2);
        CHECK(track.bits_per_sample == 0);
        CHECK(track.timescale == 44100);
        CHECK(track.sample_count == 3);
        CHECK(track.sampleCount() == 3);

        const auto& md = demux.metadata();
        CHECK(md.title == "Test Title");
        CHECK(md.artist == "Test Artist");
        CHECK(md.comment == "V1 Comment");

        const std::string* album = custom_value(md, "album");
        CHECK(album != nullptr && *album == "Test Album");
        const std::string* year = custom_value(md, "year");
        CHECK(year != nullptr && *year == "2026");
        const std::string* track_no = custom_value(md, "track");
        CHECK(track_no != nullptr && *track_no == "7");
        const std::string* custom = custom_value(md, "CUSTOM");
        CHECK(custom != nullptr && *custom == "custom-value");

        auto s0 = track.next();
        auto s1 = track.next();
        auto s2 = track.next();
        CHECK(static_cast<bool>(s0));
        CHECK(static_cast<bool>(s1));
        CHECK(static_cast<bool>(s2));
        CHECK(!track.hasNext());

        CHECK(s0.pts == 0);
        CHECK(s1.pts == 1152);
        CHECK(s2.pts == 2304);
        CHECK(s0.dts == 0);
        CHECK(s1.dts == 1152);
        CHECK(s2.dts == 2304);
        CHECK(s0.duration == 1152);
        CHECK(s1.duration == 1152);
        CHECK(s2.duration == 1152);
        CHECK(s0.is_key);
        CHECK(s0.framing == bs::NalFramingMode::RawFrame);
        CHECK(s0.index == 0);
        CHECK(s2.index == 2);

        CHECK(s0.data.size() == 417);
        CHECK(!s0.data.empty());
        if (!s0.data.empty()) {
            CHECK(s0.data[0] == 0xFF);
        }
        CHECK(s2.data.size() == 417);

        /*
         * Three frames were indexed and the tags border the audio exactly,
         * proving the ID3v1 tail was not indexed as audio.
         */
        CHECK(audio_start + 3u * 417u == audio_end);
        CHECK(audio_end + 128u == file.size());
    }

    bs_test::remove_file(path);
}

void test_xing_header() {
    const std::string path = bs_test::temp_path("mp3_xing", ".mp3");

    Bytes file;
    Bytes first = make_frame();
    const std::size_t xing = 4u + 32u; /* MPEG-1 stereo side info */
    std::memcpy(first.data() + xing, "Xing", 4);
    write_be32_at(first, xing + 4, 0x03u); /* frames + bytes present */
    write_be32_at(first, xing + 8, 3u);
    write_be32_at(first, xing + 12, 3u * 417u);
    std::memcpy(first.data() + xing + 120, "LAME3.100", 9);

    file.insert(file.end(), first.begin(), first.end());
    for (int i = 0; i < 2; ++i) {
        const Bytes frame = make_frame();
        file.insert(file.end(), frame.begin(), frame.end());
    }

    CHECK(bs_test::write_bytes(path, file));

    auto demux = bs::demux::Demuxer::init(path);
    CHECK(demux.ok());
    CHECK(demux.container() == bs::demux::Container::Mp3);

    if (demux.ok()) {
        auto track = demux.track(0);
        CHECK(track.is_audio);
        CHECK(track.sample_count == 3);

        const auto first_sample = track.next();
        CHECK(static_cast<bool>(first_sample));
        CHECK(first_sample.pts == 0);
        CHECK(first_sample.duration == 1152);
        CHECK(first_sample.data.size() == 417);
        CHECK(first_sample.data[0] == 0xFF);

        const auto* vbr = custom_value(demux.metadata(), "vbr");
        CHECK(vbr != nullptr && *vbr == "xing");
        const auto* encoder = custom_value(demux.metadata(), "encoder");
        CHECK(encoder != nullptr && *encoder == "LAME3.100");
        const auto* frames = custom_value(demux.metadata(), "vbr_frames");
        CHECK(frames != nullptr && *frames == "3");
    }

    bs_test::remove_file(path);
}

void check_ape_order(const char* name, bool id3v1_before_ape) {
    const std::string path = bs_test::temp_path(name, ".mp3");

    Bytes file;
    for (int i = 0; i < 3; ++i) {
        const Bytes frame = make_frame();
        file.insert(file.end(), frame.begin(), frame.end());
    }
    const std::size_t audio_end = file.size();

    if (id3v1_before_ape) {
        append_id3v1(file, "V1 Title", "V1 Artist", "V1 Album");
        const Bytes ape = make_ape_tag(true);
        file.insert(file.end(), ape.begin(), ape.end());
    } else {
        const Bytes ape = make_ape_tag(true);
        file.insert(file.end(), ape.begin(), ape.end());
        append_id3v1(file, "V1 Title", "V1 Artist", "V1 Album");
    }

    CHECK(bs_test::write_bytes(path, file));

    auto demux = bs::demux::Demuxer::init(path);
    CHECK(demux.ok());
    if (demux.ok()) {
        auto track = demux.track(0);
        CHECK(track.sample_count == 3);
        CHECK(demux.metadata().title == "V1 Title");
        CHECK(demux.metadata().artist == "V1 Artist");

        auto s0 = track.next();
        auto s1 = track.next();
        auto s2 = track.next();
        CHECK(static_cast<bool>(s0));
        CHECK(static_cast<bool>(s1));
        CHECK(static_cast<bool>(s2));
        CHECK(!track.hasNext());
        CHECK(s0.pts == 0);
        CHECK(s2.pts == 2304);

        if (!s2.data.empty()) {
            const auto bytes = demux.data();
            const std::size_t last_end =
                static_cast<std::size_t>(s2.data.data() - bytes.data()) +
                s2.data.size();
            CHECK(last_end == audio_end);
        }
    }

    bs_test::remove_file(path);
}

void test_ape_tail_orders() {
    check_ape_order("mp3_ape_then_id3v1", false);
    check_ape_order("mp3_id3v1_then_ape", true);
}

void check_layer_stream(
    const char* name,
    std::uint8_t b1,
    std::uint8_t b2,
    std::uint8_t b3,
    std::size_t frame_length,
    std::int64_t samples_per_frame,
    std::uint32_t sample_rate,
    std::uint16_t channels
) {
    const std::string path = bs_test::temp_path(name, ".mp3");

    Bytes file;
    for (int i = 0; i < 3; ++i) {
        Bytes frame(frame_length, 0x00);
        frame[0] = 0xFF;
        frame[1] = b1;
        frame[2] = b2;
        frame[3] = b3;
        file.insert(file.end(), frame.begin(), frame.end());
    }

    CHECK(bs_test::write_bytes(path, file));

    auto demux = bs::demux::Demuxer::init(path);
    CHECK(demux.ok());
    if (demux.ok()) {
        auto track = demux.track(0);
        CHECK(track.sample_rate == sample_rate);
        CHECK(track.channels == channels);
        CHECK(track.sample_count == 3);

        auto s0 = track.next();
        auto s1 = track.next();
        auto s2 = track.next();
        CHECK(static_cast<bool>(s0));
        CHECK(static_cast<bool>(s1));
        CHECK(static_cast<bool>(s2));
        CHECK(s0.pts == 0);
        CHECK(s1.pts == samples_per_frame);
        CHECK(s2.pts == 2 * samples_per_frame);
        CHECK(s0.duration == samples_per_frame);
        CHECK(s1.duration == samples_per_frame);
        CHECK(s2.duration == samples_per_frame);
        CHECK(s0.data.size() == frame_length);
        CHECK(s1.data.size() == frame_length);
        CHECK(s2.data.size() == frame_length);
        if (!s0.data.empty()) {
            CHECK(s0.data[0] == 0xFF);
        }
    }

    bs_test::remove_file(path);
}

void test_layer_variants() {
    /* MPEG-1 Layer I, 128 kbps, 44.1 kHz, stereo. */
    check_layer_stream("mp3_layer1", 0xFF, 0x40, 0x00, 136, 384, 44100, 2);

    /* MPEG-1 Layer II, 128 kbps, 44.1 kHz, stereo. */
    check_layer_stream("mp3_layer2", 0xFD, 0x80, 0x00, 417, 1152, 44100, 2);

    /* MPEG-2 Layer III, 64 kbps, 22.05 kHz, mono. */
    check_layer_stream("mp3_mpeg2_l3", 0xF3, 0x80, 0xC0, 208, 576, 22050, 1);
}

void expect_rejected(const char* name, const Bytes& bytes) {
    const std::string path = bs_test::temp_path(name, ".mp3");
    CHECK(bs_test::write_bytes(path, bytes));

    auto demux = bs::demux::Demuxer::init(path);
    CHECK(!demux.ok());

    bs_test::remove_file(path);
}

void test_malformed() {
    /* ID3v2 with no audio frames at all. */
    Bytes id3_only = make_id3v2_header(10);
    id3_only.resize(20, 0x00);
    expect_rejected("mp3_id3_only", id3_only);

    /* Truncated MPEG header after a valid but empty ID3v2 tag. */
    Bytes truncated_header = make_id3v2_header(0);
    truncated_header.push_back(0xFF);
    truncated_header.push_back(0xFB);
    expect_rejected("mp3_trunc_header", truncated_header);

    /* Reserved bitrate index (15) followed by padding. */
    Bytes bad_bitrate = make_id3v2_header(0);
    bad_bitrate.push_back(0xFF);
    bad_bitrate.push_back(0xFB);
    bad_bitrate.push_back(0xF0);
    bad_bitrate.push_back(0x00);
    bad_bitrate.resize(bad_bitrate.size() + 500, 0x00);
    expect_rejected("mp3_bad_bitrate", bad_bitrate);

    /* Reserved sample-rate index (3). */
    Bytes bad_rate = make_id3v2_header(0);
    bad_rate.push_back(0xFF);
    bad_rate.push_back(0xFB);
    bad_rate.push_back(0x9C);
    bad_rate.push_back(0x00);
    bad_rate.resize(bad_rate.size() + 500, 0x00);
    expect_rejected("mp3_bad_rate", bad_rate);

    /* Valid header but the frame payload is truncated. */
    Bytes truncated_frame = make_id3v2_header(0);
    truncated_frame.push_back(0xFF);
    truncated_frame.push_back(0xFB);
    truncated_frame.push_back(0x90);
    truncated_frame.push_back(0x00);
    truncated_frame.resize(truncated_frame.size() + 100, 0x00);
    expect_rejected("mp3_trunc_frame", truncated_frame);

    /* ID3v2 header claims more bytes than the file contains. */
    Bytes truncated_tag = make_id3v2_header(100);
    truncated_tag.resize(60, 0x00);
    expect_rejected("mp3_trunc_tag", truncated_tag);

    /* Unsupported ID3v2 major version. */
    Bytes bad_version = make_id3v2_header(0);
    bad_version[3] = 0x09;
    expect_rejected("mp3_bad_id3ver", bad_version);
}

}  // namespace

int main() {
    test_basic_id3();
    test_xing_header();
    test_ape_tail_orders();
    test_layer_variants();
    test_malformed();

    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }

    std::cout << "all mp3 demux checks passed\n";
    return 0;
}
