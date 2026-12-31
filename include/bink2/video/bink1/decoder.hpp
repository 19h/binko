#pragma once

#include "bink2/video/frame_buffer.hpp"
#include "bink2/core/types.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace bink2 {

// Reusable scratch memory of a decoder.
struct Bink1DecodeContext {
    // What RAD's decoder keeps on its stack. Bad data can bring back old contents.
    struct Scratch {
        // Bink 1's 9 entropy bundles. Their order is RAD's, where a block that
        // reads too far gets the start of the bundle before its own.
        std::vector<uint8_t> bundles;
        std::array<size_t, 9> bundle_offsets{};
        std::array<uint8_t, 64> run_pixels{};  // the last run block

        [[nodiscard]] uint8_t* bundle(size_t i) noexcept {
            return bundles.data() + bundle_offsets[i];
        }
    };

    Scratch scratch;
    Scratch luma_scratch;  // only used if split_planes is set
    uint32_t allocated_aligned_w{0};
    bool split_planes{false};  // decode as RAD's decoder does with several threads,
                               // see OpenOptions::rad_threads

    // Allocates the bundles for planes of up to `width` pixels.
    void prepare(uint32_t width);
};

// Decodes a complete Bink 1 video frame (`BIKf`, `BIKg`, `BIKh`, `BIKi`, `BIKk`)
// from `video_packet` into `dst` (using `prev` as motion/skip reference).
// Returns the number of unchanged 8x8 blocks across decoded planes (for dirty-rect / skip stats).
// Like RAD's decoder, it doesn't report bad data: it decodes what it can. For exactly
// the picture that RAD gets, the `bytes_behind` bytes after the packet must be there too.
uint32_t bink1_decode_frame(
    Bink1DecodeContext& ctx,
    std::span<const uint8_t> video_packet,
    uint32_t marker,
    uint32_t bink_type_flags,
    uint32_t open_flags,
    FramePlaneSet& dst,
    const FramePlaneSet& prev,
    size_t bytes_behind = 0);

// Low-level Bink 1 primitives exposed for unit testing and diagnostics.
namespace bink1_detail {

void fast_idct_8x8(uint8_t* dst, ptrdiff_t pitch, const int16_t coeffs[64], uint32_t q) noexcept;
void fast_idct_8x8_scaled(
    uint8_t* dst,
    ptrdiff_t pitch,
    const int16_t coeffs[64],
    uint32_t q) noexcept;
void fast_idct_8x8_with_motion(
    uint8_t* dst,
    ptrdiff_t dst_pitch,
    const int16_t coeffs[64],
    uint32_t q,
    const uint8_t* ref,
    ptrdiff_t ref_pitch) noexcept;

}  // namespace bink1_detail

}  // namespace bink2
