#pragma once

#include "bink2/frame_buffer.hpp"
#include "bink2/types.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace bink2 {

// Per-decoder reusable scratch buffers for Bink 1's 9 entropy bundles (ExpandBundleSizes).
struct Bink1DecodeContext {
    std::array<std::vector<uint8_t>, 9> bundles;
    uint32_t allocated_aligned_w{0};

    // Allocates / resizes the 9 bundle buffers matching ExpandBundleSizes((width + 15) & ~15).
    void prepare(uint32_t video_width);
};

// Decodes a complete Bink 1 video frame (`BIKf`, `BIKg`, `BIKh`, `BIKi`, `BIKk`)
// from `video_packet` into `dst` (using `prev` as motion/skip reference).
// Returns the number of unchanged 8x8 blocks across decoded planes (for dirty-rect / skip stats).
[[nodiscard]] Expected<uint32_t> bink1_decode_frame(Bink1DecodeContext& ctx,
                                                    std::span<const uint8_t> video_packet,
                                                    uint32_t marker,
                                                    uint32_t bink_type_flags,
                                                    uint32_t open_flags,
                                                    FramePlaneSet& dst,
                                                    const FramePlaneSet& prev);

// Low-level Bink 1 primitives exposed for unit testing and diagnostics.
namespace bink1_detail {

void fast_idct_8x8(uint8_t* dst, ptrdiff_t pitch, const int16_t coeffs[64], uint32_t q) noexcept;
void fast_idct_8x8_scaled(uint8_t* dst, ptrdiff_t pitch, const int16_t coeffs[64], uint32_t q) noexcept;
void fast_idct_8x8_with_motion(uint8_t* dst, ptrdiff_t dst_pitch, const int16_t coeffs[64],
                               uint32_t q, const uint8_t* ref, ptrdiff_t ref_pitch) noexcept;

} // namespace bink1_detail

} // namespace bink2
