#pragma once

#include "bink2/video/bink2/decoder.hpp"

#include <cstdint>

namespace bink2::decoder_detail {

void group_seams(Bink2DecodeContext& ctx, const Slices& slices) noexcept;

void deblock_above(
    const Bink2DecodeContext& ctx,
    const Slices& slices,
    FramePlaneSet& dst,
    uint32_t slice,
    uint32_t row);

void finish_slice(
    Bink2DecodeContext& ctx,
    const Slices& slices,
    FramePlaneSet& dst,
    uint32_t slice);

}  // namespace bink2::decoder_detail
