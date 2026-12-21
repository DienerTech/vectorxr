#pragma once

#include <algorithm>
#include <cstdint>

#include "depthxr/framegen_plan.h"

namespace depthxr {

// Input is the active half-resolution match. Source is the full-resolution
// backing image extent (or {} when unknown). Caps the 512-texel DRS bucket at
// align8(ceil(source / 2)) so fixed-resolution stereo never pays a 512-px
// allocation cliff while DRS still reuses every sub-rectangle within a bucket.
inline FrameGenExtent FrameGenFlowCapacity(FrameGenExtent input, FrameGenExtent source = {}) {
    constexpr std::uint32_t kMax = 8192;
    if (input.width > kMax || input.height > kMax) return input;
    const auto axis = [](std::uint32_t active, std::uint32_t floor, std::uint32_t pixels) {
        const auto bucket = active <= floor ? floor : ((active + 511u) / 512u) * 512u;
        const auto clamped_bucket = bucket < kMax ? bucket : kMax;
        // Preserve every possible subrect in this bucket, while avoiding
        // padding beyond the backing image. Divide with ceiling for odd sizes.
        const auto limit = pixels / 2u + pixels % 2u;
        if (limit < active || limit >= clamped_bucket || pixels == 0) return clamped_bucket;
        return (std::max)(floor, (limit + 7u) & ~7u);
    };
    return {axis(input.width, 768u, source.width), axis(input.height, 512u, source.height)};
}

} // namespace depthxr
