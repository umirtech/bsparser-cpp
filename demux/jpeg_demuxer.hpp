// SPDX-FileCopyrightText: 2026 Mohd Umeer
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "file_source.hpp"
#include "index_types.hpp"

namespace bs {
namespace demux {
namespace detail {

inline bool build_jpeg(FileSource& src, IndexBuildResult& out) {
    (void)src;
    (void)out;
    return false;
}

}  // namespace detail
}  // namespace demux
}  // namespace bs
