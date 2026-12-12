// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "stream.hpp"

#include <cstdint>
#include <vector>

namespace bs {
namespace demux {
namespace detail {

/*
 * Result of indexing a container: track metadata plus one sample
 * index per track.  Sample payloads are not copied; SampleEntry
 * stores file offsets and sizes.
 */
struct IndexBuildResult {
    std::vector<TrackView> tracks;
    std::vector<std::vector<SampleEntry>> samples;

    /*
     * Small parameter-set blobs extracted from codec-config boxes.
     * They are copied once (they are tiny) so the parser can consume
     * them without reconstructing an Annex-B stream.
     */
    std::vector<std::vector<std::uint8_t>> param_sets;

    /* File-level tags (MP4 udta/meta/ilst, MKV Info + Tags). */
    ContainerMetadata metadata;
};

}  // namespace detail
}  // namespace demux
}  // namespace bs
