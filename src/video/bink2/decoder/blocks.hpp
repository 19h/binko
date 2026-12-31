#pragma once

#include "bink2/core/bitstream.hpp"
#include "bink2/video/frame_buffer.hpp"
#include "video/bink2/decoder/detail.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace bink2::decoder_detail {

// ============================================================================
// Coefficient Lists (what the bits of a superblock row say, before anything is drawn)
// ============================================================================

// Room for one superblock of a plane: a word, 8 bytes for each block, and all coefficients.
inline constexpr uint32_t kSuperblockBytes[kMaxPlanes] = {2180, 548, 548, 2180, 2180};
inline constexpr uint32_t kSuperblockBlocks[kMaxPlanes] = {16, 4, 4, 16, 16};

[[nodiscard]] uint8_t* read_coefficients(
    uint8_t* out,
    uint32_t control,
    uint32_t block_count,
    BitReader& br,
    uint8_t q,
    const std::array<std::array<uint16_t, 64>, 4>& scales,
    uint16_t* info) noexcept;

// Goes through the blocks that read_coefficients() wrote.
class CoefficientReader {
public:
    CoefficientReader() = default;  // no block has any

    explicit CoefficientReader(const uint8_t* list) noexcept;

    [[nodiscard]] bool has_any() const noexcept {
        return blocks_ != 0;
    }

    // Writes the next block: its pixels, or how they differ from the moved ones.
    void draw(int32_t dc, int16_t* out, size_t pitch) noexcept;

private:
    uint32_t blocks_{0};
    const uint8_t* positions_{nullptr};
    const uint8_t* coefficients_{nullptr};
};

// ============================================================================
// Plane Block Helpers (Store/Read Info Grid, Intra & Inter Plane Decoders)
// ============================================================================

void zero_sb_info_luma(
    std::vector<uint16_t>& grid,
    uint32_t blocks_w,
    uint32_t sb_x,
    uint32_t sb_y) noexcept;

void zero_sb_info_chroma(
    std::vector<uint16_t>& grid,
    uint32_t c_blocks_w,
    uint32_t sb_x,
    uint32_t sb_y) noexcept;

void dec_dct_luma(
    Plane& dst,
    std::vector<uint16_t>& info_grid,
    uint32_t blocks_w,
    uint32_t sb_x,
    uint32_t sb_y,
    bool is_slice_top,
    const uint8_t* off_q3,
    uint16_t info[16],
    CoefficientReader coefficients) noexcept;

void dec_dct_chroma(
    Plane& dst,
    std::vector<uint16_t>& info_grid,
    uint32_t c_blocks_w,
    uint32_t sb_x,
    uint32_t sb_y,
    bool is_slice_top,
    const uint8_t* off_q23,
    uint16_t info[4],
    CoefficientReader coefficients) noexcept;

void mocomp_luma_sb(
    Plane& dst,
    const Plane& prev,
    uint32_t sb_x,
    uint32_t sb_y,
    const AbsMVs& abs_mv,
    uint8_t* off_q3) noexcept;

void mocomp_chroma_sb(
    Plane& dst,
    const Plane& prev,
    uint32_t sb_x,
    uint32_t sb_y,
    const AbsMVs& abs_mv,
    uint8_t* off_q23) noexcept;

void dec_mdct_luma(
    Plane& dst,
    const Plane& prev,
    uint32_t sb_x,
    uint32_t sb_y,
    uint32_t packet_flags,
    const AbsMVs& abs_mv,
    const uint16_t inter_info[16],
    CoefficientReader coefficients,
    uint8_t* off_q3) noexcept;

void dec_mdct_chroma(
    Plane& dst,
    const Plane& prev,
    uint32_t sb_x,
    uint32_t sb_y,
    uint32_t packet_flags,
    const AbsMVs& abs_mv,
    const uint16_t inter_info[4],
    CoefficientReader coefficients,
    uint8_t* off_q23) noexcept;

void copy_sb_plane(
    Plane& dst,
    const Plane& prev,
    uint32_t px,
    uint32_t py,
    uint32_t w,
    uint32_t h,
    uint8_t* off_scratch) noexcept;

}  // namespace bink2::decoder_detail
