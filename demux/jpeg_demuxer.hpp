// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "file_source.hpp"
#include "index_types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

namespace bs {
namespace demux {
namespace detail {
namespace jpeg_detail {

/* JPEG markers are two-byte big-endian fields. */
inline std::uint16_t jpeg_be16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(p[0]) << 8) | static_cast<std::uint16_t>(p[1])
    );
}

inline bool jpeg_is_sof(std::uint8_t marker) {
    switch (marker) {
        case 0xC0: /* baseline */
        case 0xC1: /* extended sequential */
        case 0xC2: /* progressive */
        case 0xC3: /* lossless */
        case 0xC5: /* differential sequential */
        case 0xC6: /* differential progressive */
        case 0xC7: /* differential lossless */
        case 0xC9: /* arithmetic sequential */
        case 0xCA: /* arithmetic progressive */
        case 0xCB: /* arithmetic lossless */
        case 0xCD: /* differential arithmetic sequential */
        case 0xCE: /* differential arithmetic progressive */
        case 0xCF: /* differential arithmetic lossless */
            return true;
        default:
            return false;
    }
}

inline bool jpeg_is_progressive_sof(std::uint8_t marker) {
    return marker == 0xC2 || marker == 0xC6 || marker == 0xCA || marker == 0xCE;
}

/* Keep metadata bounded: malformed files must not inflate strings/tables. */
inline constexpr std::size_t kJpegMaxCustomEntries = 64;
inline constexpr std::size_t kJpegMaxCustomValue = 1024;
inline constexpr std::size_t kJpegMaxExifString = 512;

inline void jpeg_add_custom(ContainerMetadata& meta, const char* key, std::string value) {
    if (value.empty() || meta.custom.size() >= kJpegMaxCustomEntries) {
        return;
    }
    for (const auto& entry : meta.custom) {
        if (entry.first == key) {
            return; /* first occurrence wins */
        }
    }
    if (value.size() > kJpegMaxCustomValue) {
        value.resize(kJpegMaxCustomValue);
    }
    meta.custom.emplace_back(key, std::move(value));
}

/* ---------------------------------------------------------------
 * APP0 / JFIF
 * --------------------------------------------------------------- */
inline void jpeg_parse_jfif(
    const std::uint8_t* p, std::size_t n, ContainerMetadata& meta
) {
    static constexpr char kId[] = "JFIF\0";
    constexpr std::size_t kIdLen = sizeof(kId) - 1u;
    constexpr std::size_t kMinPayload = kIdLen + 2u + 1u + 2u + 2u;

    if (n < kMinPayload || std::memcmp(p, kId, kIdLen) != 0) {
        return;
    }

    const unsigned major = p[5];
    const unsigned minor = p[6];
    const unsigned units = p[7];
    const std::uint16_t x_density = jpeg_be16(p + 8);
    const std::uint16_t y_density = jpeg_be16(p + 10);

    jpeg_add_custom(
        meta, "jfif_version", std::to_string(major) + "." + std::to_string(minor)
    );
    jpeg_add_custom(meta, "jfif_density_units", std::to_string(units));
    jpeg_add_custom(meta, "jfif_x_density", std::to_string(x_density));
    jpeg_add_custom(meta, "jfif_y_density", std::to_string(y_density));
}

/* ---------------------------------------------------------------
 * APP1 / Exif
 * --------------------------------------------------------------- */
struct JpegTiffReader {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    bool little_endian = true;

    bool u16(std::size_t off, std::uint16_t& value) const {
        if (data == nullptr || off > size || size - off < 2u) {
            return false;
        }
        const std::uint16_t a = data[off];
        const std::uint16_t b = data[off + 1u];
        value = little_endian
                    ? static_cast<std::uint16_t>(a | (b << 8))
                    : static_cast<std::uint16_t>((a << 8) | b);
        return true;
    }

    bool u32(std::size_t off, std::uint32_t& value) const {
        if (data == nullptr || off > size || size - off < 4u) {
            return false;
        }
        if (little_endian) {
            value = static_cast<std::uint32_t>(data[off]) |
                    (static_cast<std::uint32_t>(data[off + 1u]) << 8) |
                    (static_cast<std::uint32_t>(data[off + 2u]) << 16) |
                    (static_cast<std::uint32_t>(data[off + 3u]) << 24);
        } else {
            value = (static_cast<std::uint32_t>(data[off]) << 24) |
                    (static_cast<std::uint32_t>(data[off + 1u]) << 16) |
                    (static_cast<std::uint32_t>(data[off + 2u]) << 8) |
                    static_cast<std::uint32_t>(data[off + 3u]);
        }
        return true;
    }
};

inline std::string jpeg_tiff_ascii(
    const JpegTiffReader& tiff,
    std::uint32_t count,
    std::size_t value_field,
    std::uint32_t offset
) {
    if (count == 0) {
        return {};
    }

    const std::uint8_t* p = nullptr;
    std::size_t n = 0;

    if (count <= 4u) {
        /* Inline value: the four value-field bytes are already bounds-checked
         * by the IFD table walk. */
        p = tiff.data + value_field;
        n = count;
    } else {
        if (offset > tiff.size || count > tiff.size - offset) {
            return {};
        }
        p = tiff.data + offset;
        n = std::min<std::size_t>(count, kJpegMaxExifString);
    }

    std::string value(reinterpret_cast<const char*>(p), n);
    while (!value.empty() &&
           (value.back() == '\0' || value.back() == ' ' || value.back() == '\r' ||
            value.back() == '\n')) {
        value.pop_back();
    }
    while (!value.empty() &&
           (value.front() == ' ' || value.front() == '\r' || value.front() == '\n')) {
        value.erase(value.begin());
    }
    return value;
}

inline bool jpeg_tiff_uint(
    const JpegTiffReader& tiff,
    std::uint16_t type,
    std::uint32_t count,
    std::size_t value_field,
    std::uint32_t& value
) {
    if (count == 0) {
        return false;
    }
    if (type == 3u) { /* SHORT */
        std::uint16_t short_value = 0;
        if (!tiff.u16(value_field, short_value)) {
            return false;
        }
        value = short_value;
        return true;
    }
    if (type == 4u) { /* LONG */
        return tiff.u32(value_field, value);
    }
    return false;
}

inline void jpeg_parse_tiff_ifd(
    const JpegTiffReader& tiff,
    std::size_t ifd_offset,
    bool exif_ifd,
    ContainerMetadata& meta
) {
    std::uint16_t entry_count = 0;
    if (!tiff.u16(ifd_offset, entry_count)) {
        return;
    }

    const std::size_t entries = ifd_offset + 2u;
    if (entries > tiff.size ||
        static_cast<std::size_t>(entry_count) > (tiff.size - entries) / 12u) {
        return; /* truncated or absurd entry table */
    }

    std::uint32_t exif_ifd_offset = 0;
    bool has_exif_ifd = false;

    for (std::size_t i = 0; i < entry_count; ++i) {
        const std::size_t entry = entries + i * 12u;
        std::uint16_t tag = 0;
        std::uint16_t type = 0;
        std::uint32_t count = 0;
        std::uint32_t offset = 0;
        if (!tiff.u16(entry, tag) || !tiff.u16(entry + 2u, type) ||
            !tiff.u32(entry + 4u, count) || !tiff.u32(entry + 8u, offset)) {
            return;
        }

        const std::size_t value_field = entry + 8u;

        if (exif_ifd) {
            if (tag == 0x9003u && type == 2u) { /* DateTimeOriginal */
                jpeg_add_custom(
                    meta, "exif_datetime_original",
                    jpeg_tiff_ascii(tiff, count, value_field, offset)
                );
            } else if (tag == 0xA002u) { /* PixelXDimension */
                std::uint32_t value = 0;
                if (jpeg_tiff_uint(tiff, type, count, value_field, value)) {
                    jpeg_add_custom(meta, "exif_pixel_x_dimension", std::to_string(value));
                }
            } else if (tag == 0xA003u) { /* PixelYDimension */
                std::uint32_t value = 0;
                if (jpeg_tiff_uint(tiff, type, count, value_field, value)) {
                    jpeg_add_custom(meta, "exif_pixel_y_dimension", std::to_string(value));
                }
            }
            continue;
        }

        if (tag == 0x0112u) { /* Orientation */
            std::uint32_t value = 0;
            if (jpeg_tiff_uint(tiff, type, count, value_field, value)) {
                jpeg_add_custom(meta, "exif_orientation", std::to_string(value));
            }
        } else if (tag == 0x010Fu && type == 2u) { /* Make */
            jpeg_add_custom(
                meta, "exif_make", jpeg_tiff_ascii(tiff, count, value_field, offset)
            );
        } else if (tag == 0x0110u && type == 2u) { /* Model */
            jpeg_add_custom(
                meta, "exif_model", jpeg_tiff_ascii(tiff, count, value_field, offset)
            );
        } else if (tag == 0x8769u) { /* Exif IFD pointer */
            std::uint32_t value = 0;
            if (jpeg_tiff_uint(tiff, type, count, value_field, value)) {
                exif_ifd_offset = value;
                has_exif_ifd = true;
            }
        }
    }

    if (!exif_ifd && has_exif_ifd && exif_ifd_offset >= 8u &&
        exif_ifd_offset < tiff.size) {
        jpeg_parse_tiff_ifd(tiff, exif_ifd_offset, true, meta);
    }
}

inline void jpeg_parse_exif(
    const std::uint8_t* p, std::size_t n, ContainerMetadata& meta
) {
    static constexpr char kId[] = "Exif\0\0";
    constexpr std::size_t kIdLen = sizeof(kId) - 1u; /* 6 */

    if (n < kIdLen + 8u || std::memcmp(p, kId, kIdLen) != 0) {
        return;
    }

    JpegTiffReader tiff;
    tiff.data = p + kIdLen;
    tiff.size = n - kIdLen;

    if (tiff.data[0] == 'I' && tiff.data[1] == 'I') {
        tiff.little_endian = true;
    } else if (tiff.data[0] == 'M' && tiff.data[1] == 'M') {
        tiff.little_endian = false;
    } else {
        return;
    }

    std::uint16_t magic = 0;
    if (!tiff.u16(2u, magic) || magic != 42u) {
        return;
    }

    std::uint32_t ifd0_offset = 0;
    if (!tiff.u32(4u, ifd0_offset) || ifd0_offset < 8u || ifd0_offset >= tiff.size) {
        return;
    }

    jpeg_parse_tiff_ifd(tiff, ifd0_offset, false, meta);
}

/* ---------------------------------------------------------------
 * APP1 / XMP, APP2 / ICC
 * --------------------------------------------------------------- */
inline void jpeg_parse_xmp(
    const std::uint8_t* p, std::size_t n, ContainerMetadata& meta
) {
    static constexpr char kId[] = "http://ns.adobe.com/xap/1.0/\0";
    constexpr std::size_t kIdLen = sizeof(kId) - 1u;

    if (n >= kIdLen && std::memcmp(p, kId, kIdLen) == 0) {
        jpeg_add_custom(meta, "xmp_present", "1");
    }
}

inline void jpeg_parse_icc(
    const std::uint8_t* p, std::size_t n, ContainerMetadata& meta
) {
    static constexpr char kId[] = "ICC_PROFILE\0";
    constexpr std::size_t kIdLen = sizeof(kId) - 1u; /* 12 */

    if (n < kIdLen || std::memcmp(p, kId, kIdLen) != 0) {
        return;
    }

    jpeg_add_custom(meta, "icc_profile_present", "1");
    if (n >= kIdLen + 2u) {
        const unsigned chunk_count = p[kIdLen + 1u];
        if (chunk_count != 0) {
            jpeg_add_custom(meta, "icc_profile_chunks", std::to_string(chunk_count));
        }
    }
}

}  // namespace jpeg_detail

inline bool build_jpeg(FileSource& src, IndexBuildResult& out) {
    using namespace jpeg_detail;

    const std::span<const std::uint8_t> data = src.data();
    if (data.size() < 4u || data[0] != 0xFFu || data[1] != 0xD8u) {
        return false;
    }

    IndexBuildResult built;

    bool have_sof = false;
    bool progressive = false;
    bool terminated = false;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t precision = 0;
    std::uint8_t components = 0;

    std::size_t pos = 2u;
    while (pos < data.size()) {
        if (data[pos] != 0xFFu) {
            return false; /* stray byte in the marker stream */
        }

        /* Any number of 0xFF fill bytes may precede a marker code. */
        while (pos < data.size() && data[pos] == 0xFFu) {
            ++pos;
        }
        if (pos >= data.size()) {
            return false;
        }

        const std::uint8_t marker = data[pos++];
        if (marker == 0x00u) {
            return false; /* stuffed byte outside entropy-coded data */
        }

        /* Standalone markers carry no length field. */
        if (marker == 0xD9u) { /* EOI */
            terminated = true;
            break;
        }
        if (marker == 0xD8u || marker == 0x01u ||
            (marker >= 0xD0u && marker <= 0xD7u)) { /* SOI, TEM, RSTn */
            continue;
        }

        /* Every other marker is followed by a two-byte big-endian length
         * that includes the length field itself. */
        if (data.size() - pos < 2u) {
            return false;
        }
        const std::uint16_t segment_length = jpeg_be16(data.data() + pos);
        if (segment_length < 2u ||
            static_cast<std::size_t>(segment_length) > data.size() - pos) {
            return false;
        }

        const std::size_t segment_end = pos + segment_length;
        const std::uint8_t* payload = data.data() + pos + 2u;
        const std::size_t payload_size = static_cast<std::size_t>(segment_length) - 2u;

        if (marker == 0xDAu) { /* SOS: header ends here, entropy follows. */
            if (!have_sof) {
                return false;
            }
            terminated = true;
            break;
        }

        if (jpeg_is_sof(marker)) {
            /* precision (1), height (2), width (2), components (1) */
            if (payload_size < 6u) {
                return false;
            }
            const std::uint8_t sof_precision = payload[0];
            const std::uint32_t sof_height = jpeg_be16(payload + 1u);
            const std::uint32_t sof_width = jpeg_be16(payload + 3u);
            const std::uint8_t sof_components = payload[5];

            if (sof_precision == 0 || sof_width == 0 || sof_height == 0 ||
                sof_components == 0) {
                return false;
            }
            if (payload_size < 6u + 3u * static_cast<std::size_t>(sof_components)) {
                return false;
            }

            if (!have_sof) {
                width = sof_width;
                height = sof_height;
                precision = sof_precision;
                components = sof_components;
                progressive = jpeg_is_progressive_sof(marker);
                have_sof = true;
            }
        } else if (marker == 0xE0u) { /* APP0 */
            jpeg_parse_jfif(payload, payload_size, built.metadata);
        } else if (marker == 0xE1u) { /* APP1 */
            jpeg_parse_exif(payload, payload_size, built.metadata);
            jpeg_parse_xmp(payload, payload_size, built.metadata);
        } else if (marker == 0xE2u) { /* APP2 */
            jpeg_parse_icc(payload, payload_size, built.metadata);
        }

        pos = segment_end;
    }

    if (!terminated || !have_sof || width == 0 || height == 0) {
        return false;
    }

    TrackView track;
    track.id = 1;
    track.codec = Codec::Jpeg;
    track.framing = NalFramingMode::RawFrame;
    track.codec_name = "jpeg";
    track.width = width;
    track.height = height;
    track.timescale = 1;
    track.is_image = true;
    track.sample_count = 1;
    track.mmap_backed = src.mmap_backed();

    track.image.animated = false;
    track.image.canvas_width = width;
    track.image.canvas_height = height;
    track.image.bit_depth = precision;
    track.image.components = components;
    track.image.progressive = progressive;

    SampleEntry sample;
    sample.offset = 0;
    sample.size = data.size();
    sample.pts = 0;
    sample.dts = 0;
    sample.duration = 1;
    sample.is_key = true;
    sample.framing = NalFramingMode::RawFrame;

    built.tracks.push_back(std::move(track));
    built.samples.push_back({sample});
    out = std::move(built);
    return true;
}

}  // namespace detail
}  // namespace demux
}  // namespace bs
