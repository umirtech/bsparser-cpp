// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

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
namespace png_index {

/*
 * PNG chunk layout (all integers big-endian):
 *
 *   u32 length, 4-byte type, length bytes of payload, u32 CRC
 *
 * Lengths are attacker-controlled, so every addition is checked against
 * the file size before the payload is exposed as a span.  CRCs are not
 * verified (the demuxer only needs the chunk boundaries) but the four
 * CRC bytes are always accounted for when advancing.
 */

inline constexpr std::size_t kMaxMetaLen = 64u * 1024u;
inline constexpr std::size_t kMaxKeyLen = 256u;
inline constexpr std::size_t kMaxMetaEntries = 4096u;

[[nodiscard]]
inline std::uint16_t read_be16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(p[0]) << 8) | static_cast<std::uint16_t>(p[1])
    );
}

[[nodiscard]]
inline std::uint32_t read_be32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

/*
 * Copy a chunk payload into a bounded string.  Metadata is allowed to be
 * truncated; a huge tEXt/iTXt chunk must not force an equally huge copy.
 */
[[nodiscard]]
inline std::string bounded_string(std::span<const std::uint8_t> d, std::size_t cap) {
    if (d.empty() || cap == 0u) {
        return {};
    }
    const std::size_t n = std::min(d.size(), cap);
    return std::string(reinterpret_cast<const char*>(d.data()), n);
}

[[nodiscard]]
inline std::size_t find_nul(std::span<const std::uint8_t> d, std::size_t from) {
    for (std::size_t i = from; i < d.size(); ++i) {
        if (d[i] == 0u) {
            return i;
        }
    }
    return d.size();
}

inline void add_custom(
    ContainerMetadata& m, const std::string& key, std::string value
) {
    if (key.empty() || m.custom.size() >= kMaxMetaEntries) {
        return;
    }
    m.custom.emplace_back(key, std::move(value));
}

/* Map the standard PNG text keywords onto the generic tag fields. */
inline void store_text(
    ContainerMetadata& m, const std::string& key, std::string value
) {
    if (key == "Title") {
        m.title = std::move(value);
    } else if (key == "Author") {
        m.artist = std::move(value);
    } else if (key == "Description" || key == "Comment") {
        m.comment = std::move(value);
    } else if (key == "Copyright") {
        m.copyright = std::move(value);
    } else {
        add_custom(m, key, std::move(value));
    }
}

/* tEXt: keyword \0 text.  Both halves are Latin-1. */
inline void parse_text(std::span<const std::uint8_t> d, ContainerMetadata& out) {
    const std::size_t nul = find_nul(d, 0);
    if (nul == d.size()) {
        return;
    }

    const std::string key = bounded_string(d.subspan(0, nul), kMaxKeyLen);
    if (key.empty()) {
        return;
    }

    store_text(out, key, bounded_string(d.subspan(nul + 1), kMaxMetaLen));
}

/*
 * iTXt: keyword \0 compression_flag compression_method language \0
 *       translated_keyword \0 text
 *
 * Uncompressed text follows the same keyword mapping as tEXt.  Compressed
 * text needs zlib, which this header-only demuxer deliberately does not
 * depend on, so it is kept as an opaque custom value.
 */
inline void parse_itxt(std::span<const std::uint8_t> d, ContainerMetadata& out) {
    const std::size_t key_end = find_nul(d, 0);
    if (key_end == d.size()) {
        return;
    }

    const std::string key = bounded_string(d.subspan(0, key_end), kMaxKeyLen);
    if (key.empty()) {
        return;
    }

    std::size_t p = key_end + 1;
    if (d.size() - p < 2u) {
        return;
    }
    const std::uint8_t compressed = d[p];
    const std::uint8_t method = d[p + 1];
    p += 2;

    const std::size_t lang_end = find_nul(d, p);
    if (lang_end == d.size()) {
        return;
    }
    p = lang_end + 1;

    const std::size_t translated_end = find_nul(d, p);
    if (translated_end == d.size()) {
        return;
    }
    p = translated_end + 1;

    std::string text = bounded_string(d.subspan(p), kMaxMetaLen);
    if (compressed == 0u) {
        store_text(out, key, std::move(text));
    } else {
        std::string opaque_key = "itxt_compressed_" + key;
        if (method != 0u) {
            opaque_key += "_method";
            opaque_key += std::to_string(method);
        }
        add_custom(out, opaque_key, std::move(text));
    }
}

/*
 * Minimal TIFF/Exif reader: locate IFD0 and read tag 0x0112 (Orientation).
 * Only the IFD0 directory is walked; malformed offsets simply stop the
 * search and leave orientation unset.
 */
[[nodiscard]]
inline bool exif_orientation(
    std::span<const std::uint8_t> d, std::uint16_t& orientation
) {
    if (d.size() < 8u) {
        return false;
    }

    bool little = false;
    if (d[0] == 'I' && d[1] == 'I') {
        little = true;
    } else if (d[0] == 'M' && d[1] == 'M') {
        little = false;
    } else {
        return false;
    }

    auto u16 = [&](std::size_t off) {
        return little ? static_cast<std::uint16_t>(
                            static_cast<std::uint16_t>(d[off + 1]) << 8 |
                            static_cast<std::uint16_t>(d[off])
                        )
                      : read_be16(d.data() + off);
    };
    auto u32 = [&](std::size_t off) {
        return little ? static_cast<std::uint32_t>(d[off + 3]) << 24 |
                            static_cast<std::uint32_t>(d[off + 2]) << 16 |
                            static_cast<std::uint32_t>(d[off + 1]) << 8 |
                            static_cast<std::uint32_t>(d[off])
                      : read_be32(d.data() + off);
    };

    if (u16(2) != 42u) {
        return false;
    }

    const std::uint32_t ifd = u32(4);
    if (ifd > d.size() || d.size() - ifd < 2u) {
        return false;
    }

    const std::uint16_t count = u16(ifd);
    std::size_t entry = ifd + 2u;
    for (std::uint16_t i = 0; i < count; ++i) {
        if (entry > d.size() || d.size() - entry < 12u) {
            return false;
        }

        const std::uint16_t tag = u16(entry);
        const std::uint16_t type = u16(entry + 2);
        const std::uint32_t n = u32(entry + 4);
        if (tag == 0x0112u && type == 3u && n >= 1u) {
            orientation = u16(entry + 8);
            return orientation >= 1u && orientation <= 8u;
        }

        entry += 12u;
    }

    return false;
}

inline void parse_exif(std::span<const std::uint8_t> d, ContainerMetadata& out) {
    add_custom(out, "exif_present", "1");

    std::uint16_t orientation = 0;
    if (exif_orientation(d, orientation)) {
        add_custom(out, "exif_orientation", std::to_string(orientation));
    }
}

[[nodiscard]]
inline std::string two_digits(unsigned v) {
    std::string s;
    if (v < 10u) {
        s.push_back('0');
    }
    s += std::to_string(v);
    return s;
}

/* tIME: u16 year, u8 month/day/hour/minute/second (all UTC). */
inline void parse_time(std::span<const std::uint8_t> d, ContainerMetadata& out) {
    if (d.size() < 7u) {
        return;
    }

    const unsigned year = read_be16(d.data());
    const unsigned month = d[2];
    const unsigned day = d[3];
    const unsigned hour = d[4];
    const unsigned minute = d[5];
    const unsigned second = d[6];

    std::string text = std::to_string(year);
    text += '-';
    text += two_digits(month);
    text += '-';
    text += two_digits(day);
    text += ' ';
    text += two_digits(hour);
    text += ':';
    text += two_digits(minute);
    text += ':';
    text += two_digits(second);
    text += " UTC";

    add_custom(out, "creation_time_utc", std::move(text));
}

/* pHYs: u32 pixels-per-unit X/Y, u8 unit (0 unknown, 1 metre). */
inline void parse_phys(std::span<const std::uint8_t> d, ContainerMetadata& out) {
    if (d.size() < 9u) {
        return;
    }

    add_custom(out, "pixels_per_unit_x", std::to_string(read_be32(d.data())));
    add_custom(out, "pixels_per_unit_y", std::to_string(read_be32(d.data() + 4)));
    add_custom(out, "pixel_unit", d[8] == 1u ? std::string("meter")
                                               : std::string("unknown"));
}

[[nodiscard]]
inline std::string join_be32(
    std::span<const std::uint8_t> d, std::size_t count
) {
    std::string out;
    for (std::size_t i = 0; i < count; ++i) {
        if (i != 0u) {
            out.push_back(',');
        }
        out += std::to_string(read_be32(d.data() + i * 4u));
    }
    return out;
}

/* Color/HDR ancillary chunks.  None of these can make the image invalid. */
inline void parse_color_chunk(
    std::span<const std::uint8_t> type,
    std::span<const std::uint8_t> d,
    ContainerMetadata& out
) {
    const auto is = [&](const char* name) {
        return type.size() == 4u &&
               std::memcmp(type.data(), name, 4) == 0;
    };

    if (is("sRGB")) {
        if (!d.empty()) {
            add_custom(out, "srgb_intent", std::to_string(d[0]));
        }
    } else if (is("gAMA")) {
        if (d.size() >= 4u) {
            add_custom(out, "gamma_x100000", std::to_string(read_be32(d.data())));
        }
    } else if (is("cHRM")) {
        if (d.size() >= 32u) {
            add_custom(out, "chrm", join_be32(d, 8u));
        }
    } else if (is("cICP")) {
        if (d.size() >= 4u) {
            std::string values;
            for (std::size_t i = 0; i < 4u; ++i) {
                if (i != 0u) {
                    values.push_back(',');
                }
                values += std::to_string(d[i]);
            }
            add_custom(out, "cicp", std::move(values));
        }
    } else if (is("mDCv")) {
        if (d.size() >= 24u) {
            add_custom(out, "mdcv_present", "1");
        }
    } else if (is("cLLi")) {
        if (d.size() >= 8u) {
            add_custom(out, "clli", join_be32(d, 2u));
        }
    }
}

inline void parse_iccp(std::span<const std::uint8_t> d, ContainerMetadata& out) {
    add_custom(out, "icc_profile_present", "1");

    const std::size_t nul = find_nul(d, 0);
    if (nul != d.size() && nul != 0u) {
        add_custom(out, "icc_profile_name", bounded_string(d.subspan(0, nul), kMaxKeyLen));
    }
}

/* acTL: u32 frame count, u32 play count (0 = infinite). */
inline void parse_actl(std::span<const std::uint8_t> d, ImageInfo& image) {
    if (d.size() < 8u) {
        return;
    }

    image.animated = true;
    const std::uint32_t plays = read_be32(d.data() + 4);
    image.loop_count = static_cast<std::uint16_t>(
        std::min<std::uint32_t>(plays, 0xFFFFu)
    );
    image.has_loop_count = true;
}

[[nodiscard]]
inline bool valid_depth_color(std::uint8_t depth, std::uint8_t color) {
    switch (color) {
        case 0: /* grayscale */
            return depth == 1u || depth == 2u || depth == 4u ||
                   depth == 8u || depth == 16u;
        case 2: /* truecolor */
            return depth == 8u || depth == 16u;
        case 3: /* indexed */
            return depth == 1u || depth == 2u || depth == 4u || depth == 8u;
        case 4: /* grayscale + alpha */
            return depth == 8u || depth == 16u;
        case 6: /* truecolor + alpha */
            return depth == 8u || depth == 16u;
        default:
            return false;
    }
}

[[nodiscard]]
inline std::uint8_t components_for_color(std::uint8_t color) {
    switch (color) {
        case 0: return 1u;
        case 2: return 3u;
        case 3: return 1u;
        case 4: return 2u;
        case 6: return 4u;
        default: return 0u;
    }
}

}  // namespace png_index

/*
 * -----------------------------------------------------------
 * PNG
 * -----------------------------------------------------------
 *
 * Local still images (and APNG files, exposed as their default
 * image) are one whole-file sample.  The sample is the complete PNG
 * so consumers can hand it to a PNG decoder unchanged.
 */
inline bool build_png(FileSource& src, IndexBuildResult& out) {
    out = IndexBuildResult{};
    const auto data = src.data();

    static constexpr std::uint8_t kSignature[8] = {
        0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au
    };

    if (data.size() < 8u || std::memcmp(data.data(), kSignature, 8u) != 0) {
        return false;
    }

    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t bit_depth = 0;
    std::uint8_t color_type = 0;
    bool interlaced = false;
    bool ihdr_seen = false;

    ImageInfo image{};
    ContainerMetadata metadata{};

    std::size_t p = 8u;
    bool first_chunk = true;

    while (p < data.size()) {
        /* Need the 8-byte header plus the 4-byte CRC. */
        if (data.size() - p < 12u) {
            out = IndexBuildResult{};
            return false;
        }

        const std::uint32_t length = png_index::read_be32(data.data() + p);
        /* length <= remaining - header - CRC; no overflow can occur here
         * because the subtraction is only evaluated after the size check. */
        if (static_cast<std::size_t>(length) > data.size() - p - 12u) {
            out = IndexBuildResult{};
            return false;
        }

        const std::uint8_t* type = data.data() + p + 4;
        const auto payload =
            data.subspan(p + 8u, static_cast<std::size_t>(length));

        const bool is_ihdr = std::memcmp(type, "IHDR", 4u) == 0;

        /* The PNG specification requires IHDR to be the very first chunk. */
        if (first_chunk && !is_ihdr) {
            out = IndexBuildResult{};
            return false;
        }
        first_chunk = false;

        if (is_ihdr) {
            if (ihdr_seen || length != 13u) {
                out = IndexBuildResult{};
                return false;
            }

            width = png_index::read_be32(payload.data());
            height = png_index::read_be32(payload.data() + 4);
            bit_depth = payload[8];
            color_type = payload[9];
            const std::uint8_t compression = payload[10];
            const std::uint8_t filter = payload[11];
            const std::uint8_t interlace = payload[12];

            if (width == 0u || height == 0u || compression != 0u ||
                filter != 0u || interlace > 1u ||
                !png_index::valid_depth_color(bit_depth, color_type)) {
                out = IndexBuildResult{};
                return false;
            }

            interlaced = interlace != 0u;
            image.canvas_width = width;
            image.canvas_height = height;
            image.bit_depth = bit_depth;
            image.color_type = color_type;
            image.components = png_index::components_for_color(color_type);
            image.interlaced = interlaced;
            ihdr_seen = true;
        } else if (std::memcmp(type, "IEND", 4u) == 0) {
            p += static_cast<std::size_t>(length) + 12u;
            break;
        } else if (std::memcmp(type, "tEXt", 4u) == 0) {
            png_index::parse_text(payload, metadata);
        } else if (std::memcmp(type, "iTXt", 4u) == 0) {
            png_index::parse_itxt(payload, metadata);
        } else if (std::memcmp(type, "eXIf", 4u) == 0) {
            png_index::parse_exif(payload, metadata);
        } else if (std::memcmp(type, "tIME", 4u) == 0) {
            png_index::parse_time(payload, metadata);
        } else if (std::memcmp(type, "pHYs", 4u) == 0) {
            png_index::parse_phys(payload, metadata);
        } else if (std::memcmp(type, "iCCP", 4u) == 0) {
            png_index::parse_iccp(payload, metadata);
        } else if (std::memcmp(type, "acTL", 4u) == 0) {
            png_index::parse_actl(payload, image);
        } else if (std::memcmp(type, "PLTE", 4u) == 0) {
            image.global_palette = payload;
        } else if (std::memcmp(type, "sRGB", 4u) == 0 ||
                   std::memcmp(type, "gAMA", 4u) == 0 ||
                   std::memcmp(type, "cHRM", 4u) == 0 ||
                   std::memcmp(type, "cICP", 4u) == 0 ||
                   std::memcmp(type, "mDCv", 4u) == 0 ||
                   std::memcmp(type, "cLLi", 4u) == 0) {
            png_index::parse_color_chunk(
                std::span<const std::uint8_t>(type, 4u), payload, metadata
            );
        }
        /* fcTL / fdAT / IDAT and unknown ancillary chunks need no indexing:
         * a non-APNG PNG is still one whole-file sample, and APNG keeps its
         * default image as that same sample. */

        p += static_cast<std::size_t>(length) + 12u;
    }

    if (!ihdr_seen) {
        out = IndexBuildResult{};
        return false;
    }

    TrackView view;
    view.id = 1u;
    view.codec = Codec::Png;
    view.framing = NalFramingMode::RawFrame;
    view.codec_name = "png";
    view.width = width;
    view.height = height;
    view.timescale = 1u;
    view.is_image = true;
    view.sample_count = 1u;
    view.mmap_backed = src.mmap_backed();
    view.image = image;

    SampleEntry sample;
    sample.offset = 0u;
    sample.size = data.size();
    sample.pts = 0;
    sample.dts = 0;
    sample.duration = 1;
    sample.is_key = true;
    sample.framing = NalFramingMode::RawFrame;

    out.metadata = std::move(metadata);
    out.tracks.push_back(std::move(view));
    out.param_sets.resize(1);
    out.samples.emplace_back();
    out.samples.back().push_back(sample);
    return true;
}

}  // namespace detail
}  // namespace demux
}  // namespace bs
