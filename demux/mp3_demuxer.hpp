// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "detect.hpp"
#include "file_source.hpp"
#include "index_types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace bs {
namespace demux {
namespace detail {
namespace mp3_index {

/*
 * -----------------------------------------------------------
 * MP3 local-file indexer
 * -----------------------------------------------------------
 *
 * An MP3 file is a bare sequence of MPEG audio frames, optionally
 * wrapped in ID3v2 (head), ID3v1 (tail) and APEv2 (before ID3v1 or
 * at EOF) tags.  Every frame is indexed directly, which gives exact
 * timing without trusting a Xing/VBRI frame count.  All parsing is
 * bounds-checked and capped: a tiny file must not force unbounded
 * allocations or loops.
 */

inline constexpr std::size_t kMaxId3Metadata = 16u * 1024u * 1024u;
inline constexpr std::size_t kMaxText = 64u * 1024u;
inline constexpr std::size_t kMaxCustomTags = 256u;
inline constexpr std::size_t kMaxId3Frames = 4096u;
inline constexpr std::size_t kMaxSamples = 2u * 1024u * 1024u;
inline constexpr std::size_t kMaxResync = 64u * 1024u;

inline std::uint16_t read_be16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((static_cast<unsigned>(p[0]) << 8) | p[1]);
}

inline std::uint32_t read_be32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

inline std::uint32_t read_le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

inline std::uint32_t read_syncsafe32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 21) |
           (static_cast<std::uint32_t>(p[1]) << 14) |
           (static_cast<std::uint32_t>(p[2]) << 7) | static_cast<std::uint32_t>(p[3]);
}

inline bool syncsafe_ok(const std::uint8_t* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        if ((p[i] & 0x80u) != 0) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* ID3v2                                                              */
/* ------------------------------------------------------------------ */

struct Id3v2Tag {
    bool present = false;
    unsigned version = 0; /* major: 2, 3 or 4 */
    unsigned flags = 0;
    std::size_t payload_offset = 0;
    std::size_t payload_size = 0;
    std::size_t total_size = 0; /* header + payload + optional footer */
};

/*
 * Validate and measure an ID3v2 tag at offset 0.  Returns true when the
 * input either carries no tag or carries a structurally valid one;
 * false means the tag header is malformed or truncated.  Version 2.x
 * is accepted for skipping even though only 2.3/2.4 frames are parsed.
 */
inline bool parse_id3v2_header(std::span<const std::uint8_t> data, Id3v2Tag& tag) {
    tag = Id3v2Tag{};

    if (data.size() < 3 || std::memcmp(data.data(), "ID3", 3) != 0) {
        return true; /* no tag */
    }

    tag.present = true;

    if (data.size() < 10) {
        return false; /* truncated header */
    }

    const unsigned major = data[3];
    const unsigned flags = data[5];

    if (major < 2u || major > 4u) {
        return false; /* unsupported / corrupt version */
    }

    if (!syncsafe_ok(data.data() + 6, 4)) {
        return false; /* size is not syncsafe */
    }

    const std::uint32_t payload_size = read_syncsafe32(data.data() + 6);
    const bool footer = (flags & 0x10u) != 0;
    const std::uint64_t total =
        10u + static_cast<std::uint64_t>(payload_size) + (footer ? 10u : 0u);

    if (total > data.size()) {
        return false; /* tag claims more bytes than the file has */
    }

    tag.version = major;
    tag.flags = flags;
    tag.payload_offset = 10;
    tag.payload_size = payload_size;
    tag.total_size = static_cast<std::size_t>(total);
    return true;
}

/* Undo ID3 unsynchronisation (FF 00 -> FF). */
inline std::vector<std::uint8_t> remove_unsync(std::span<const std::uint8_t> d) {
    std::vector<std::uint8_t> out;
    out.reserve(d.size());

    for (std::size_t i = 0; i < d.size(); ++i) {
        out.push_back(d[i]);
        if (d[i] == 0xFFu && i + 1 < d.size() && d[i + 1] == 0x00u) {
            ++i;
        }
    }

    return out;
}

inline void append_codepoint(std::string& s, std::uint32_t cp) {
    if (s.size() >= kMaxText) {
        return;
    }

    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        s.push_back('?');
        return;
    }

    if (cp < 0x80u) {
        s.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        s.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        s.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        s.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        s.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        s.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        s.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        s.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        s.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        s.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

inline std::string decode_latin1(std::span<const std::uint8_t> d) {
    std::string s;
    s.reserve(std::min<std::size_t>(d.size(), kMaxText));

    for (const std::uint8_t c : d) {
        if (c == 0u) {
            break;
        }
        if (c < 0x80u) {
            if (s.size() >= kMaxText) {
                break;
            }
            s.push_back(static_cast<char>(c));
        } else {
            if (s.size() + 2u > kMaxText) {
                break;
            }
            s.push_back(static_cast<char>(0xC0u | (c >> 6)));
            s.push_back(static_cast<char>(0x80u | (c & 0x3Fu)));
        }
    }

    return s;
}

inline std::string decode_utf8(std::span<const std::uint8_t> d) {
    std::string s;
    s.reserve(std::min<std::size_t>(d.size(), kMaxText));

    std::size_t i = 0;
    while (i < d.size() && s.size() < kMaxText) {
        const std::uint8_t c = d[i];
        if (c == 0u) {
            break;
        }
        if (c < 0x80u) {
            s.push_back(static_cast<char>(c));
            ++i;
            continue;
        }

        std::size_t len = 0;
        std::uint32_t cp = 0;
        std::uint32_t minimum = 0;
        if ((c & 0xE0u) == 0xC0u) {
            len = 2;
            cp = c & 0x1Fu;
            minimum = 0x80u;
        } else if ((c & 0xF0u) == 0xE0u) {
            len = 3;
            cp = c & 0x0Fu;
            minimum = 0x800u;
        } else if ((c & 0xF8u) == 0xF0u) {
            len = 4;
            cp = c & 0x07u;
            minimum = 0x10000u;
        } else {
            s.push_back('?');
            ++i;
            continue;
        }

        bool ok = i + len <= d.size();
        if (ok) {
            for (std::size_t k = 1; k < len; ++k) {
                const std::uint8_t cc = d[i + k];
                if ((cc & 0xC0u) != 0x80u) {
                    ok = false;
                    break;
                }
                cp = (cp << 6) | (cc & 0x3Fu);
            }
        }

        if (!ok || cp < minimum || cp > 0x10FFFFu ||
            (cp >= 0xD800u && cp <= 0xDFFFu)) {
            s.push_back('?');
            ++i;
            continue;
        }

        if (s.size() + len > kMaxText) {
            break;
        }
        s.append(reinterpret_cast<const char*>(d.data() + i), len);
        i += len;
    }

    return s;
}

inline std::string decode_utf16(std::span<const std::uint8_t> d, bool default_little) {
    std::string s;

    std::size_t i = 0;
    bool little = default_little;
    if (d.size() >= 2 && d[0] == 0xFFu && d[1] == 0xFEu) {
        little = true;
        i = 2;
    } else if (d.size() >= 2 && d[0] == 0xFEu && d[1] == 0xFFu) {
        little = false;
        i = 2;
    }

    while (i + 1 < d.size() && s.size() < kMaxText) {
        std::uint32_t u = little
            ? static_cast<std::uint32_t>(d[i]) |
                  (static_cast<std::uint32_t>(d[i + 1]) << 8)
            : (static_cast<std::uint32_t>(d[i]) << 8) |
                  static_cast<std::uint32_t>(d[i + 1]);
        i += 2;

        if (u == 0u) {
            break;
        }

        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 1 < d.size()) {
                const std::uint32_t lo = little
                    ? static_cast<std::uint32_t>(d[i]) |
                          (static_cast<std::uint32_t>(d[i + 1]) << 8)
                    : (static_cast<std::uint32_t>(d[i]) << 8) |
                          static_cast<std::uint32_t>(d[i + 1]);
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    u = 0x10000u + ((u - 0xD800u) << 10) + (lo - 0xDC00u);
                    i += 2;
                } else {
                    u = 0xFFFDu;
                }
            } else {
                u = 0xFFFDu;
            }
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            u = 0xFFFDu;
        }

        append_codepoint(s, u);
    }

    return s;
}

inline std::string decode_text(std::span<const std::uint8_t> d, std::uint8_t encoding) {
    switch (encoding) {
        case 1:
            return decode_utf16(d, true);
        case 2:
            return decode_utf16(d, false);
        case 3:
            return decode_utf8(d);
        default:
            return decode_latin1(d);
    }
}

inline std::string trim_text(std::string s) {
    const auto is_pad = [](char c) {
        return c == '\0' || c == ' ' || c == '\r' || c == '\n' || c == '\t';
    };

    std::size_t begin = 0;
    while (begin < s.size() && is_pad(s[begin])) {
        ++begin;
    }

    std::size_t end = s.size();
    while (end > begin && is_pad(s[end - 1])) {
        --end;
    }

    return s.substr(begin, end - begin);
}

inline void set_if_empty(std::string& dst, std::string value) {
    if (dst.empty() && !value.empty()) {
        dst = std::move(value);
    }
}

inline void add_custom(ContainerMetadata& md, std::string key, std::string value) {
    if (key.empty()) {
        return;
    }

    if (key.size() > kMaxText) {
        key.resize(kMaxText);
    }
    if (value.size() > kMaxText) {
        value.resize(kMaxText);
    }

    for (auto& entry : md.custom) {
        if (entry.first == key) {
            if (entry.second.empty()) {
                entry.second = std::move(value);
            }
            return;
        }
    }

    if (md.custom.size() >= kMaxCustomTags) {
        return;
    }

    md.custom.emplace_back(std::move(key), std::move(value));
}

/*
 * Split one encoding-aware text token from `d` at the first NUL
 * terminator (one byte for Latin-1/UTF-8, two for UTF-16).  Always
 * advances `pos` so frame parsing cannot loop on empty values.
 */
inline bool next_text_token(
    std::span<const std::uint8_t> d,
    std::size_t& pos,
    std::uint8_t encoding,
    std::span<const std::uint8_t>& out
) {
    const std::size_t unit = (encoding == 1u || encoding == 2u) ? 2u : 1u;

    if (pos > d.size()) {
        return false;
    }
    if (pos == d.size()) {
        out = {};
        return true;
    }

    const std::size_t start = pos;
    std::size_t i = pos;

    while (i + unit <= d.size()) {
        bool terminator = true;
        for (std::size_t k = 0; k < unit; ++k) {
            if (d[i + k] != 0u) {
                terminator = false;
                break;
            }
        }
        if (terminator) {
            out = d.subspan(start, i - start);
            pos = i + unit;
            return true;
        }
        i += unit;
    }

    out = d.subspan(start, d.size() - start);
    pos = d.size();
    return true;
}

inline void parse_text_frame(
    const std::uint8_t* id, std::span<const std::uint8_t> body, ContainerMetadata& md
) {
    if (body.empty()) {
        return;
    }

    const std::uint8_t encoding = body[0];
    std::size_t pos = 1;
    std::span<const std::uint8_t> raw;

    if (!next_text_token(body, pos, encoding, raw)) {
        return;
    }

    std::string value = trim_text(decode_text(raw, encoding));
    if (value.empty()) {
        return;
    }

    if (std::memcmp(id, "TIT2", 4) == 0) {
        set_if_empty(md.title, std::move(value));
    } else if (std::memcmp(id, "TPE1", 4) == 0) {
        set_if_empty(md.artist, std::move(value));
    } else if (std::memcmp(id, "TALB", 4) == 0) {
        add_custom(md, "album", std::move(value));
    } else if (std::memcmp(id, "TCOP", 4) == 0) {
        set_if_empty(md.copyright, std::move(value));
    } else if (std::memcmp(id, "TDRC", 4) == 0 ||
               std::memcmp(id, "TYER", 4) == 0) {
        add_custom(md, "year", std::move(value));
    } else if (std::memcmp(id, "TRCK", 4) == 0) {
        add_custom(md, "track", std::move(value));
    } else if (std::memcmp(id, "TCON", 4) == 0) {
        add_custom(md, "genre", std::move(value));
    }
}

inline void parse_comment_frame(std::span<const std::uint8_t> body, ContainerMetadata& md) {
    /* encoding(1) + language(3) + short description + NUL + text. */
    if (body.size() < 4) {
        return;
    }

    const std::uint8_t encoding = body[0];
    std::size_t pos = 4;
    std::span<const std::uint8_t> description;
    std::span<const std::uint8_t> raw;

    if (!next_text_token(body, pos, encoding, description)) {
        return;
    }
    if (!next_text_token(body, pos, encoding, raw)) {
        return;
    }

    std::string value = trim_text(decode_text(raw, encoding));
    if (!value.empty()) {
        set_if_empty(md.comment, std::move(value));
    }
}

inline void parse_txxx_frame(std::span<const std::uint8_t> body, ContainerMetadata& md) {
    /* encoding(1) + description + NUL + value. */
    if (body.empty()) {
        return;
    }

    const std::uint8_t encoding = body[0];
    std::size_t pos = 1;
    std::span<const std::uint8_t> description;
    std::span<const std::uint8_t> raw;

    if (!next_text_token(body, pos, encoding, description)) {
        return;
    }
    if (!next_text_token(body, pos, encoding, raw)) {
        return;
    }

    std::string key = trim_text(decode_text(description, encoding));
    if (key.empty()) {
        key = "TXXX";
    }

    add_custom(md, std::move(key), trim_text(decode_text(raw, encoding)));
}

inline bool is_frame_id(const std::uint8_t* p) {
    for (std::size_t i = 0; i < 4; ++i) {
        const std::uint8_t c = p[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
            return false;
        }
    }
    return true;
}

inline void parse_id3v2_frames(
    std::span<const std::uint8_t> payload, unsigned version, ContainerMetadata& md
) {
    std::size_t p = 0;
    std::size_t frame_count = 0;

    while (p + 10 <= payload.size() && frame_count < kMaxId3Frames) {
        const std::uint8_t* h = payload.data() + p;

        /* Padding starts at the first all-zero frame id. */
        if (h[0] == 0u && h[1] == 0u && h[2] == 0u && h[3] == 0u) {
            break;
        }
        if (!is_frame_id(h)) {
            break;
        }

        std::uint32_t frame_size = 0;
        if (version == 4u) {
            if (!syncsafe_ok(h + 4, 4)) {
                break;
            }
            frame_size = read_syncsafe32(h + 4);
        } else {
            frame_size = read_be32(h + 4);
        }

        if (frame_size == 0u || frame_size > payload.size() - p - 10) {
            break;
        }

        std::span<const std::uint8_t> body(payload.data() + p + 10, frame_size);
        const std::uint8_t format_flags = h[9];
        p += 10 + frame_size;
        ++frame_count;

        std::vector<std::uint8_t> unsynced;

        if (version == 4u) {
            /* compression / encryption */
            if ((format_flags & 0x0Cu) != 0) {
                continue;
            }
            if ((format_flags & 0x02u) != 0) {
                unsynced = remove_unsync(body);
                body = std::span<const std::uint8_t>(unsynced);
            }
            /* data length indicator */
            if ((format_flags & 0x01u) != 0) {
                if (body.size() < 4) {
                    continue;
                }
                body = body.subspan(4);
            }
        } else {
            /* ID3v2.3: compression(0x80) / encryption(0x40) / grouping(0x20) */
            if ((format_flags & 0xC0u) != 0) {
                continue;
            }
            if ((format_flags & 0x20u) != 0) {
                if (body.empty()) {
                    continue;
                }
                body = body.subspan(1);
            }
        }

        if (std::memcmp(h, "TXXX", 4) == 0) {
            parse_txxx_frame(body, md);
        } else if (std::memcmp(h, "COMM", 4) == 0) {
            parse_comment_frame(body, md);
        } else if (h[0] == 'T') {
            parse_text_frame(h, body, md);
        }
    }
}

inline bool skip_id3v2_extended_header(
    std::span<const std::uint8_t> payload,
    unsigned version,
    unsigned flags,
    std::size_t& offset
) {
    offset = 0;

    if ((flags & 0x40u) == 0) {
        return true;
    }

    if (version == 3u) {
        if (payload.size() < 4) {
            return false;
        }
        const std::uint32_t size = read_be32(payload.data());
        if (size > payload.size() - 4) {
            return false;
        }
        offset = 4 + static_cast<std::size_t>(size);
        return true;
    }

    if (version == 4u) {
        if (payload.size() < 4 || !syncsafe_ok(payload.data(), 4)) {
            return false;
        }
        const std::uint32_t size = read_syncsafe32(payload.data());
        if (size < 4u || size > payload.size()) {
            return false;
        }
        offset = size;
        return true;
    }

    return true;
}

inline void parse_id3v2_tag(
    std::span<const std::uint8_t> data, const Id3v2Tag& tag, ContainerMetadata& md
) {
    if (!tag.present || tag.version < 3u || tag.payload_size == 0) {
        return;
    }
    if (tag.payload_size > kMaxId3Metadata) {
        return; /* skip oversized tags rather than allocate them */
    }

    std::span<const std::uint8_t> payload(
        data.data() + tag.payload_offset, tag.payload_size
    );

    /*
     * ID3v2.3 unsynchronisation is applied to the whole tag after frame
     * sizes were written, so undo it before walking frames.  In v2.4 the
     * unsync flag is per-frame and handled inside the frame loop.
     */
    std::vector<std::uint8_t> unsynced;
    if (tag.version == 3u && (tag.flags & 0x80u) != 0) {
        unsynced = remove_unsync(payload);
        payload = std::span<const std::uint8_t>(unsynced);
    }

    std::size_t offset = 0;
    if (!skip_id3v2_extended_header(payload, tag.version, tag.flags, offset)) {
        return;
    }

    parse_id3v2_frames(payload.subspan(offset), tag.version, md);
}

/* ------------------------------------------------------------------ */
/* ID3v1 and APEv2                                                    */
/* ------------------------------------------------------------------ */

inline bool find_id3v1(std::span<const std::uint8_t> data, std::size_t& offset) {
    if (data.size() < 128) {
        return false;
    }

    offset = data.size() - 128;
    return std::memcmp(data.data() + offset, "TAG", 3) == 0;
}

inline std::string id3v1_field(
    std::span<const std::uint8_t> data, std::size_t offset, std::size_t length
) {
    if (offset > data.size() || length > data.size() - offset) {
        return {};
    }
    return trim_text(decode_latin1(data.subspan(offset, length)));
}

inline void parse_id3v1(
    std::span<const std::uint8_t> data, std::size_t offset, ContainerMetadata& md
) {
    if (offset > data.size() || data.size() - offset < 128) {
        return;
    }

    set_if_empty(md.title, id3v1_field(data, offset + 3, 30));
    set_if_empty(md.artist, id3v1_field(data, offset + 33, 30));

    const std::string album = id3v1_field(data, offset + 63, 30);
    if (!album.empty()) {
        add_custom(md, "album", album);
    }
    const std::string year = id3v1_field(data, offset + 93, 4);
    if (!year.empty()) {
        add_custom(md, "year", year);
    }

    const std::uint8_t* tail = data.data() + offset;
    const bool v11 = tail[125] == 0u && tail[126] != 0u;
    set_if_empty(md.comment, id3v1_field(data, offset + 97, v11 ? 28u : 30u));

    if (v11) {
        add_custom(md, "track", std::to_string(tail[126]));
    }
    if (tail[127] != 0xFFu) {
        add_custom(md, "genre", std::to_string(tail[127]));
    }
}

/*
 * Locate an APEv2 tag via its 32-byte footer and return the first byte
 * that belongs to audio.  The footer size field counts the items plus
 * footer, but not the optional 32-byte header.
 */
inline bool ape_audio_start(
    std::span<const std::uint8_t> data, std::size_t footer, std::size_t& start
) {
    if (footer > data.size() || data.size() - footer < 32) {
        return false;
    }

    const std::uint8_t* p = data.data() + footer;
    if (std::memcmp(p, "APETAGEX", 8) != 0) {
        return false;
    }

    const std::uint32_t tag_size = read_le32(p + 12);
    const std::uint32_t flags = read_le32(p + 20);
    const std::uint64_t footer_end = static_cast<std::uint64_t>(footer) + 32u;

    if (tag_size < 32u || static_cast<std::uint64_t>(tag_size) > footer_end) {
        return false;
    }

    std::size_t first = footer + 32 - tag_size;

    /* Bit 31 of the footer flags announces a 32-byte header. */
    if ((flags & 0x80000000u) != 0 && first >= 32) {
        if (std::memcmp(data.data() + first - 32, "APETAGEX", 8) == 0) {
            first -= 32;
        }
    }

    if (first > footer) {
        return false;
    }

    start = first;
    return true;
}

struct TailInfo {
    std::size_t audio_end = 0;
    bool has_id3v1 = false;
    std::size_t id3v1_offset = 0;
};

inline TailInfo scan_tail(std::span<const std::uint8_t> data) {
    TailInfo tail;
    tail.audio_end = data.size();

    /* APEv2 at the very end of the file. */
    std::size_t ape_start = data.size();
    bool has_ape = false;
    if (data.size() >= 32 && ape_audio_start(data, data.size() - 32, ape_start)) {
        has_ape = true;
    }

    /* ID3v1 at the very end of the file. */
    std::size_t id3v1_offset = data.size();
    bool has_id3v1 = find_id3v1(data, id3v1_offset);

    /*
     * ID3v1 can also sit directly before a trailing APEv2 tag; in that
     * order it is not the last 128 bytes of the file.
     */
    if (!has_id3v1 && has_ape && ape_start >= 128) {
        if (std::memcmp(data.data() + ape_start - 128, "TAG", 3) == 0) {
            id3v1_offset = ape_start - 128;
            has_id3v1 = true;
        }
    }

    if (has_id3v1) {
        tail.has_id3v1 = true;
        tail.id3v1_offset = id3v1_offset;
        tail.audio_end = std::min(tail.audio_end, id3v1_offset);
    }

    if (has_ape) {
        tail.audio_end = std::min(tail.audio_end, ape_start);
    } else if (has_id3v1 && id3v1_offset >= 32) {
        /* APEv2 directly before an ID3v1 tag at EOF. */
        std::size_t start = 0;
        if (ape_audio_start(data, id3v1_offset - 32, start)) {
            tail.audio_end = std::min(tail.audio_end, start);
        }
    }

    return tail;
}

/* ------------------------------------------------------------------ */
/* MPEG audio frames                                                  */
/* ------------------------------------------------------------------ */

struct Mp3Frame {
    unsigned version = 0; /* raw 2-bit field: 0 = 2.5, 2 = 2, 3 = 1 */
    unsigned layer = 0;   /* raw 2-bit field: 3 = I, 2 = II, 1 = III */
    unsigned length = 0;  /* frame size in bytes, including header */
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::uint32_t samples_per_frame = 0;
};

inline bool parse_mp3_frame(const std::uint8_t* h, Mp3Frame& out) {
    unsigned length = 0;
    unsigned version = 0;
    unsigned layer = 0;

    if (!mp3_frame_length(h, length, version, layer)) {
        return false;
    }

    static constexpr std::uint32_t kSampleRates[3][3] = {
        {44100u, 48000u, 32000u}, /* MPEG-1 */
        {22050u, 24000u, 16000u}, /* MPEG-2 */
        {11025u, 12000u, 8000u},  /* MPEG-2.5 */
    };

    const unsigned sample_rate_index = (h[2] >> 2) & 0x3u;
    const unsigned version_index =
        version == 3u ? 0u : (version == 2u ? 1u : 2u);
    const bool mpeg1 = version == 3u;

    out.version = version;
    out.layer = layer;
    out.length = length;
    out.sample_rate = kSampleRates[version_index][sample_rate_index];
    out.channels = static_cast<std::uint16_t>(
        (((h[3] >> 6) & 0x3u) == 3u) ? 1u : 2u
    );

    if (layer == 3u) {
        out.samples_per_frame = 384u; /* Layer I */
    } else if (layer == 2u) {
        out.samples_per_frame = 1152u; /* Layer II */
    } else {
        out.samples_per_frame = mpeg1 ? 1152u : 576u; /* Layer III */
    }

    return true;
}

inline bool same_stream(const Mp3Frame& a, const Mp3Frame& b) {
    return a.version == b.version && a.layer == b.layer &&
           a.sample_rate == b.sample_rate;
}

/* ------------------------------------------------------------------ */
/* Xing / Info / VBRI                                                 */
/* ------------------------------------------------------------------ */

inline void add_u32_custom(ContainerMetadata& md, const char* key, std::uint32_t value) {
    if (value != 0u) {
        add_custom(md, key, std::to_string(value));
    }
}

inline void parse_vbr_header(
    std::span<const std::uint8_t> data,
    const Mp3Frame& fh,
    std::size_t frame_offset,
    ContainerMetadata& md
) {
    if (fh.layer != 1u || fh.length < 4u) {
        return; /* Xing/VBRI only exist in Layer III */
    }

    const std::size_t frame_end = frame_offset + fh.length;
    if (frame_end > data.size()) {
        return;
    }

    const bool mono = fh.channels == 1u;
    const std::size_t side_info =
        fh.version == 3u ? (mono ? 17u : 32u) : (mono ? 9u : 17u);
    const std::size_t xing = frame_offset + 4u + side_info;

    if (xing <= frame_end && frame_end - xing >= 8u) {
        const std::uint8_t* p = data.data() + xing;
        const bool is_xing = std::memcmp(p, "Xing", 4) == 0;
        const bool is_info = std::memcmp(p, "Info", 4) == 0;

        if (is_xing || is_info) {
            const std::uint32_t flags = read_be32(p + 4);
            std::size_t q = xing + 8u;
            std::uint32_t frames = 0;
            std::uint32_t bytes = 0;
            std::uint32_t quality = 0;

            if ((flags & 0x01u) != 0 && frame_end - q >= 4u) {
                frames = read_be32(data.data() + q);
                q += 4;
            }
            if ((flags & 0x02u) != 0 && frame_end - q >= 4u) {
                bytes = read_be32(data.data() + q);
                q += 4;
            }
            if ((flags & 0x04u) != 0) {
                if (frame_end - q >= 100u) {
                    q += 100;
                } else {
                    q = frame_end;
                }
            }
            if ((flags & 0x08u) != 0 && frame_end - q >= 4u) {
                quality = read_be32(data.data() + q);
            }

            add_custom(md, "vbr", is_xing ? "xing" : "info");
            add_u32_custom(md, "vbr_frames", frames);
            add_u32_custom(md, "vbr_bytes", bytes);
            add_u32_custom(md, "vbr_quality", quality);

            /*
             * LAME and ffmpeg append a 9-byte encoder id 120 bytes after
             * the start of the Xing header.
             */
            if (frame_end - xing >= 120u + 9u) {
                const std::size_t encoder = xing + 120u;
                std::string name(
                    reinterpret_cast<const char*>(data.data() + encoder), 9
                );
                name = trim_text(std::move(name));
                bool printable = !name.empty();
                for (const char c : name) {
                    const auto u = static_cast<unsigned char>(c);
                    if (u < 0x20u || u > 0x7Eu) {
                        printable = false;
                        break;
                    }
                }
                if (printable &&
                    (name.rfind("LAME", 0) == 0 || name.rfind("Lavc", 0) == 0 ||
                     name.rfind("Lavf", 0) == 0 || name.rfind("GOGO", 0) == 0)) {
                    add_custom(md, "encoder", std::move(name));
                }
            }

            return;
        }
    }

    /* VBRI sits 32 bytes after the frame header. */
    const std::size_t vbri = frame_offset + 4u + 32u;
    if (vbri <= frame_end && frame_end - vbri >= 26u &&
        std::memcmp(data.data() + vbri, "VBRI", 4) == 0) {
        const std::uint32_t quality = read_be16(data.data() + vbri + 8);
        const std::uint32_t bytes = read_be32(data.data() + vbri + 10);
        const std::uint32_t frames = read_be32(data.data() + vbri + 14);

        add_custom(md, "vbr", "vbri");
        add_u32_custom(md, "vbr_frames", frames);
        add_u32_custom(md, "vbr_bytes", bytes);
        add_u32_custom(md, "vbr_quality", quality);
    }
}

}  // namespace mp3_index

inline bool build_mp3(FileSource& src, IndexBuildResult& out) {
    using namespace mp3_index;

    const auto data = src.data();
    if (data.size() < 4) {
        return false;
    }

    Id3v2Tag tag;
    if (!parse_id3v2_header(data, tag)) {
        return false;
    }

    const TailInfo tail = scan_tail(data);
    const std::size_t audio_start = tag.present ? tag.total_size : 0;

    if (audio_start > tail.audio_end || tail.audio_end - audio_start < 4) {
        return false;
    }

    /* Find the first structurally valid frame that fits in the audio area. */
    Mp3Frame first;
    std::size_t first_offset = data.size();
    for (std::size_t p = audio_start; p + 4 <= tail.audio_end; ++p) {
        Mp3Frame candidate;
        if (!parse_mp3_frame(data.data() + p, candidate)) {
            continue;
        }
        if (candidate.length > tail.audio_end - p) {
            continue;
        }
        first = candidate;
        first_offset = p;
        break;
    }

    if (first_offset == data.size()) {
        return false;
    }

    /*
     * Build everything in locals so a failure leaves `out` untouched.
     * Tags are parsed only after a real audio frame was found.
     */
    ContainerMetadata metadata;
    parse_id3v2_tag(data, tag, metadata);
    if (tail.has_id3v1) {
        parse_id3v1(data, tail.id3v1_offset, metadata);
    }
    parse_vbr_header(data, first, first_offset, metadata);

    std::vector<SampleEntry> samples;
    const std::size_t estimate =
        (tail.audio_end - first_offset) / (first.length != 0 ? first.length : 1u);
    samples.reserve(std::min<std::size_t>(estimate, 256u * 1024u));

    std::int64_t pts = 0;
    std::size_t pos = first_offset;

    while (pos + 4 <= tail.audio_end && samples.size() < kMaxSamples) {
        Mp3Frame fh;
        if (parse_mp3_frame(data.data() + pos, fh) && same_stream(first, fh)) {
            if (fh.length > tail.audio_end - pos) {
                break; /* truncated trailing frame */
            }

            SampleEntry entry;
            entry.offset = pos;
            entry.size = fh.length;
            entry.pts = pts;
            entry.dts = pts;
            entry.duration = fh.samples_per_frame;
            entry.is_key = true;
            entry.framing = NalFramingMode::RawFrame;
            samples.push_back(entry);

            pts += fh.samples_per_frame;
            pos += fh.length;
            continue;
        }

        /*
         * Resynchronise over a small gap (e.g. an encoder padding block),
         * but never scan the whole tail: that keeps tag bytes from being
         * mistaken for audio and bounds the work per frame.
         */
        const std::size_t remaining = tail.audio_end - pos;
        const std::size_t limit =
            remaining <= kMaxResync ? tail.audio_end : pos + kMaxResync;
        std::size_t next = pos + 1;
        bool found = false;

        for (; next + 4 <= limit; ++next) {
            Mp3Frame candidate;
            if (!parse_mp3_frame(data.data() + next, candidate)) {
                continue;
            }
            if (!same_stream(first, candidate)) {
                continue;
            }
            if (candidate.length > tail.audio_end - next) {
                continue;
            }
            found = true;
            break;
        }

        if (!found) {
            break;
        }
        pos = next;
    }

    if (samples.empty()) {
        return false;
    }

    TrackView view;
    view.id = 1;
    view.is_audio = true;
    view.framing = NalFramingMode::RawFrame;
    view.codec = Codec::Mp3;
    view.audio_codec = Codec::Mp3;
    view.codec_name = "mp3";
    view.sample_rate = first.sample_rate;
    view.channels = first.channels;
    view.bits_per_sample = 0;
    view.timescale = first.sample_rate;
    view.sample_count = samples.size();
    view.mmap_backed = src.mmap_backed();

    out.tracks.clear();
    out.samples.clear();
    out.param_sets.clear();
    out.metadata = std::move(metadata);
    out.tracks.push_back(std::move(view));
    out.samples.push_back(std::move(samples));
    out.param_sets.resize(out.tracks.size());
    return true;
}

}  // namespace detail
}  // namespace demux
}  // namespace bs
