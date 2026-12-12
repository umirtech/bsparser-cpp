// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "file_source.hpp"
#include "index_types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bs {
namespace demux {
namespace detail {
namespace gif_index {

inline constexpr std::size_t kMaxFrames = 1000000u;
inline constexpr std::size_t kMaxCommentBytes = 64u * 1024u;
inline constexpr std::size_t kMaxCustomEntries = 64u;

struct FrameRecord {
    ImageFrameInfo info;
    SampleEntry entry;
};

struct ParseResult {
    ImageInfo image;
    ContainerMetadata metadata;
    std::vector<FrameRecord> frames;
};

[[nodiscard]]
inline std::uint16_t read_u16le(std::span<const std::uint8_t> data, std::size_t pos) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(data[pos]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[pos + 1]) << 8)
    );
}

/* Colour-table size in bytes for the 3-bit size field of a GIF packed byte. */
[[nodiscard]]
inline std::size_t palette_bytes(std::uint8_t packed) noexcept {
    return std::size_t{3} << ((packed & 0x07u) + 1u);
}

/*
 * The shared SampleEntry model currently has no per-sample ImageFrameInfo
 * member.  Attach the frame info when that member appears, so this demuxer
 * picks up the plumbing without a follow-up edit (the public Track::next()
 * path will still need its matching copy).
 */
template <typename Entry>
inline void attach_image_info(Entry& entry, const ImageFrameInfo& info) {
    if constexpr (requires { entry.image = info; }) {
        entry.image = info;
    }
}

class Parser {
   public:
    Parser(std::span<const std::uint8_t> data, std::size_t max_frames)
        : data_(data), max_frames_(max_frames) {}

    bool run() {
        if (data_.size() < 13 || !signature_ok()) {
            return false;
        }
        if (!parse_screen()) {
            return false;
        }

        for (;;) {
            if (pos_ >= data_.size()) {
                /*
                 * Many GIFs in the wild are truncated right after the last
                 * frame.  Accept EOF once at least one complete frame exists;
                 * a missing trailer is not treated as corruption.
                 */
                return !result_.frames.empty();
            }

            const std::uint8_t tag = data_[pos_++];
            if (tag == 0x3Bu) { /* trailer */
                return !result_.frames.empty();
            }
            if (tag == 0x2Cu) { /* image descriptor */
                if (!parse_image()) {
                    return false;
                }
            } else if (tag == 0x21u) { /* extension introducer */
                if (!parse_extension()) {
                    return false;
                }
            } else if (tag != 0x00u) { /* 0x00 = stray padding */
                return false;
            }
        }
    }

    [[nodiscard]]
    ParseResult take() {
        return std::move(result_);
    }

   private:
    struct PendingControl {
        bool valid = false;
        std::uint8_t dispose = 0;
        std::uint16_t delay = 0;
        std::int16_t transparent_index = -1;
    };

    [[nodiscard]]
    bool has(std::size_t n) const noexcept {
        return n <= data_.size() - pos_;
    }

    [[nodiscard]]
    bool signature_ok() const noexcept {
        const std::string_view sig(
            reinterpret_cast<const char*>(data_.data()), 6
        );
        return sig == "GIF87a" || sig == "GIF89a";
    }

    bool parse_screen() {
        pos_ = 6;

        const std::uint32_t width = read_u16le(data_, pos_);
        const std::uint32_t height = read_u16le(data_, pos_ + 2);
        const std::uint8_t packed = data_[pos_ + 4];
        const std::uint8_t background = data_[pos_ + 5];
        const std::uint8_t aspect = data_[pos_ + 6];
        pos_ += 7;

        if (width == 0 || height == 0) {
            return false;
        }

        result_.image.canvas_width = width;
        result_.image.canvas_height = height;
        result_.image.background_index = background;
        result_.image.pixel_aspect_ratio = aspect;
        result_.image.interlaced = false;

        if ((packed & 0x80u) != 0u) {
            const std::size_t bytes = palette_bytes(packed);
            if (!has(bytes)) {
                return false;
            }
            result_.image.global_palette = data_.subspan(pos_, bytes);
            pos_ += bytes;
        }

        return true;
    }

    bool parse_extension() {
        if (!has(1)) {
            return false;
        }

        const std::uint8_t label = data_[pos_++];
        switch (label) {
            case 0xF9u: /* graphic control */
                return parse_graphic_control();
            case 0xFEu: /* comment */
                return parse_comment();
            case 0xFFu: /* application */
                return parse_application();
            default:
                break;
        }

        if (label == 0x01u) { /* plain text: fixed header then text blocks */
            if (!has(1)) {
                return false;
            }
            const std::size_t header = data_[pos_++];
            if (!has(header)) {
                return false;
            }
            pos_ += header;
        }

        return skip_subblocks();
    }

    bool parse_graphic_control() {
        if (!has(1) || data_[pos_++] != 4u) {
            return false;
        }
        if (!has(5)) { /* 4 payload bytes + block terminator */
            return false;
        }

        const std::uint8_t packed = data_[pos_];
        const std::uint16_t delay = read_u16le(data_, pos_ + 1);
        const std::uint8_t transparent = data_[pos_ + 3];
        pos_ += 4;

        if (data_[pos_++] != 0u) {
            return false;
        }

        pending_.valid = true;
        pending_.dispose = static_cast<std::uint8_t>((packed >> 2) & 0x07u);
        pending_.delay = delay;
        pending_.transparent_index =
            (packed & 0x01u) != 0u ? static_cast<std::int16_t>(transparent) : -1;
        return true;
    }

    bool parse_comment() {
        for (;;) {
            if (!has(1)) {
                return false;
            }
            const std::size_t len = data_[pos_++];
            if (len == 0u) {
                return true;
            }
            if (!has(len)) {
                return false;
            }

            if (result_.metadata.comment.size() < kMaxCommentBytes) {
                const std::size_t room =
                    kMaxCommentBytes - result_.metadata.comment.size();
                const std::size_t n = std::min(len, room);
                result_.metadata.comment.append(
                    reinterpret_cast<const char*>(data_.data() + pos_), n
                );
            }
            pos_ += len;
        }
    }

    bool parse_application() {
        if (!has(1) || data_[pos_++] != 11u) {
            return false;
        }
        if (!has(11)) {
            return false;
        }

        const std::string id(reinterpret_cast<const char*>(data_.data() + pos_), 11);
        pos_ += 11;

        if (result_.metadata.custom.size() < kMaxCustomEntries) {
            result_.metadata.custom.emplace_back("gif:application", id);
        }

        const bool loop_app = id == "NETSCAPE2.0" || id == "ANIMEXTS1.0";

        for (;;) {
            if (!has(1)) {
                return false;
            }
            const std::size_t len = data_[pos_++];
            if (len == 0u) {
                return true;
            }
            if (!has(len)) {
                return false;
            }

            if (loop_app && len >= 3u && data_[pos_] == 0x01u) {
                result_.image.loop_count = read_u16le(data_, pos_ + 1);
                result_.image.has_loop_count = true;
            }
            pos_ += len;
        }
    }

    bool skip_subblocks() {
        for (;;) {
            if (!has(1)) {
                return false;
            }
            const std::size_t len = data_[pos_++];
            if (len == 0u) {
                return true;
            }
            if (!has(len)) {
                return false;
            }
            pos_ += len;
        }
    }

    bool parse_image() {
        if (result_.frames.size() >= max_frames_) {
            return false;
        }
        if (!has(9)) {
            return false;
        }

        const std::uint32_t left = read_u16le(data_, pos_);
        const std::uint32_t top = read_u16le(data_, pos_ + 2);
        const std::uint32_t width = read_u16le(data_, pos_ + 4);
        const std::uint32_t height = read_u16le(data_, pos_ + 6);
        const std::uint8_t packed = data_[pos_ + 8];
        pos_ += 9;

        if (width == 0u || height == 0u) {
            return false;
        }
        if (left + width > result_.image.canvas_width ||
            top + height > result_.image.canvas_height) {
            return false;
        }

        std::span<const std::uint8_t> local_palette{};
        bool has_local_palette = false;
        if ((packed & 0x80u) != 0u) {
            const std::size_t bytes = palette_bytes(packed);
            if (!has(bytes)) {
                return false;
            }
            local_palette = data_.subspan(pos_, bytes);
            pos_ += bytes;
            has_local_palette = true;
        }

        if (!has(1)) {
            return false;
        }

        /*
         * The sample payload is the unmodified LZW stream: the minimum code
         * size byte followed by the complete sub-block chain, terminators
         * included.  It stays a span into the file; nothing is decompressed.
         */
        const std::size_t sample_offset = pos_;
        ++pos_; /* LZW minimum code size */
        if (!skip_subblocks()) {
            return false;
        }
        const std::size_t sample_size = pos_ - sample_offset;

        FrameRecord frame;
        frame.info.x = left;
        frame.info.y = top;
        frame.info.width = width;
        frame.info.height = height;
        frame.info.delay_num = pending_.valid ? pending_.delay : 0;
        frame.info.delay_den = 100;
        frame.info.dispose = pending_.valid ? pending_.dispose : 0;
        frame.info.blend = 0;
        frame.info.transparent_index =
            pending_.valid ? pending_.transparent_index : -1;
        frame.info.interlaced = (packed & 0x40u) != 0u;
        frame.info.has_local_palette = has_local_palette;
        frame.info.local_palette = local_palette;
        frame.info.is_default_image = result_.frames.empty();

        frame.entry.offset = sample_offset;
        frame.entry.size = sample_size;
        frame.entry.pts = next_pts_;
        frame.entry.dts = next_pts_;
        frame.entry.duration = frame.info.delay_num;
        frame.entry.is_key = true;
        frame.entry.framing = NalFramingMode::RawFrame;
        attach_image_info(frame.entry, frame.info);

        next_pts_ += frame.entry.duration;
        result_.frames.push_back(std::move(frame));

        pending_ = PendingControl{};
        return true;
    }

    std::span<const std::uint8_t> data_{};
    std::size_t pos_ = 0;
    std::size_t max_frames_ = kMaxFrames;
    std::int64_t next_pts_ = 0;
    PendingControl pending_{};
    ParseResult result_{};
};

/*
 * Parse a GIF into track image info plus one record per frame.  Exposed at
 * detail scope so tests can validate the per-frame ImageFrameInfo that the
 * shared SampleEntry model cannot carry yet.
 */
inline bool parse_gif(
    FileSource& src, ParseResult& out, std::size_t max_frames = kMaxFrames
) {
    out = ParseResult{};

    if (max_frames == 0u || src.data().empty()) {
        return false;
    }

    Parser parser(src.data(), max_frames);
    if (!parser.run()) {
        out = ParseResult{};
        return false;
    }

    out = parser.take();
    out.image.animated = out.frames.size() > 1u;

    if (out.image.has_loop_count &&
        out.metadata.custom.size() < kMaxCustomEntries) {
        out.metadata.custom.emplace_back(
            "gif:loop_count", std::to_string(out.image.loop_count)
        );
    }

    return true;
}

}  // namespace gif_index

inline bool build_gif(FileSource& src, IndexBuildResult& out) {
    gif_index::ParseResult parsed;
    if (!gif_index::parse_gif(src, parsed)) {
        out = IndexBuildResult{};
        return false;
    }

    TrackView track;
    track.id = 1;
    track.codec = Codec::Gif;
    track.codec_name = "gif";
    track.framing = NalFramingMode::RawFrame;
    track.width = parsed.image.canvas_width;
    track.height = parsed.image.canvas_height;
    track.timescale = 100; /* GIF delays are centiseconds */
    track.is_image = true;
    track.mmap_backed = src.mmap_backed();
    track.image = parsed.image;
    track.sample_count = parsed.frames.size();

    std::vector<SampleEntry> samples;
    samples.reserve(parsed.frames.size());
    for (auto& frame : parsed.frames) {
        samples.push_back(std::move(frame.entry));
    }

    out.tracks.clear();
    out.samples.clear();
    out.param_sets.clear();
    out.metadata = std::move(parsed.metadata);
    out.tracks.push_back(std::move(track));
    out.samples.push_back(std::move(samples));
    out.param_sets.resize(1);
    return true;
}

}  // namespace detail
}  // namespace demux
}  // namespace bs
