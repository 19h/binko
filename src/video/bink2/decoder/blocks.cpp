#include "video/bink2/decoder/blocks.hpp"
#include "video/bink2/decoder/entropy.hpp"
#include "video/bink2/decoder_simd.hpp"
#include "video/bink2/decoder_tables.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace bink2::decoder_detail {

namespace {

inline void store_sb_info_luma(
    std::vector<uint16_t>& grid,
    uint32_t blocks_w,
    uint32_t sb_x,
    uint32_t sb_y,
    const uint16_t info[16]) noexcept {
    const uint32_t bx0 = sb_x * 4;
    const uint32_t by0 = sb_y * 4;

    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            grid[(by0 + r) * blocks_w + (bx0 + c)] = info[dc16_idx(r, c)];
        }
    }
}

inline void store_sb_info_chroma(
    std::vector<uint16_t>& grid,
    uint32_t c_blocks_w,
    uint32_t sb_x,
    uint32_t sb_y,
    const uint16_t info[4]) noexcept {
    const uint32_t bx0 = sb_x * 2;
    const uint32_t by0 = sb_y * 2;

    grid[(by0 + 0) * c_blocks_w + (bx0 + 0)] = info[0];
    grid[(by0 + 0) * c_blocks_w + (bx0 + 1)] = info[1];
    grid[(by0 + 1) * c_blocks_w + (bx0 + 0)] = info[2];
    grid[(by0 + 1) * c_blocks_w + (bx0 + 1)] = info[3];
}

// Compute external intra DC predictors (left[4], up[4], up_left) for a 32x32 luma/A/H SB,
// with the decoder's rules: the stored DC if the neighbor SB was Intra, else the rounded average
// of the 8x8 block.
void gather_luma_intra_dc_preds(
    const Plane& dst_plane,
    const std::vector<uint16_t>& info_grid,
    uint32_t blocks_w,
    uint32_t sb_x,
    uint32_t sb_y,
    bool is_slice_top,
    const uint8_t* off_q3,
    int32_t left[4],
    int32_t up[4],
    int32_t& up_left) noexcept {
    const uint32_t bx0 = sb_x * 4;
    const uint32_t by0 = sb_y * 4;
    const uint32_t px = sb_x * 32;
    const uint32_t py = sb_y * 32;

    if (sb_x > 0) {
        const uint16_t w0 = info_grid[by0 * blocks_w + (bx0 - 1)];
        if ((w0 & 0x8000u) != 0) {
            for (int r = 0; r < 4; ++r) {
                left[r] =
                    static_cast<int16_t>(info_grid[(by0 + r) * blocks_w + (bx0 - 1)] << 4) >> 4;
            }
        } else {
            for (int r = 0; r < 4; ++r) {
                const uint32_t ry = py + r * 8;
                if (ry + 8 <= dst_plane.height) {
                    left[r] = simd::calc_average8_u8(dst_plane.row(ry) + (px - 8), dst_plane.pitch);
                } else if (off_q3 != nullptr && r >= 2) {
                    // Partial bottom superblock: average off-screen Q3 rightmost 8 columns from
                    // left inter SB.
                    left[r] = simd::calc_average8_u8(
                        off_q3 + static_cast<size_t>(r - 2) * 8u * 16u + 8u,
                        16u);
                } else if (r > 0) {
                    left[r] = left[r - 1];
                }
            }
        }
    }

    if (!is_slice_top) {
        const uint16_t wu = info_grid[(by0 - 1) * blocks_w + bx0];
        if ((wu & 0x8000u) != 0) {
            for (int c = 0; c < 4; ++c) {
                up[c] = static_cast<int16_t>(info_grid[(by0 - 1) * blocks_w + (bx0 + c)] << 4) >> 4;
            }
        } else {
            for (int c = 0; c < 4; ++c) {
                up[c] = simd::calc_average8_u8(dst_plane.row(py - 8) + px + c * 8, dst_plane.pitch);
            }
        }

        if (sb_x > 0) {
            const uint16_t wul = info_grid[(by0 - 1) * blocks_w + (bx0 - 1)];
            if ((wul & 0x8000u) != 0) {
                up_left = static_cast<int16_t>(wul << 4) >> 4;
            } else {
                up_left = simd::calc_average8_u8(dst_plane.row(py - 8) + (px - 8), dst_plane.pitch);
            }
        }
    }
}

void gather_chroma_intra_dc_preds(
    const Plane& dst_plane,
    const std::vector<uint16_t>& info_grid,
    uint32_t c_blocks_w,
    uint32_t sb_x,
    uint32_t sb_y,
    bool is_slice_top,
    const uint8_t* off_q23,
    int32_t left[2],
    int32_t up[2],
    int32_t& up_left) noexcept {
    const uint32_t bx0 = sb_x * 2;
    const uint32_t by0 = sb_y * 2;
    const uint32_t px = sb_x * 16;
    const uint32_t py = sb_y * 16;

    if (sb_x > 0) {
        const uint16_t w0 = info_grid[by0 * c_blocks_w + (bx0 - 1)];
        if ((w0 & 0x8000u) != 0) {
            left[0] = static_cast<int16_t>(info_grid[(by0 + 0) * c_blocks_w + (bx0 - 1)] << 4) >> 4;
            left[1] = static_cast<int16_t>(info_grid[(by0 + 1) * c_blocks_w + (bx0 - 1)] << 4) >> 4;
        } else {
            left[0] = simd::calc_average8_u8(dst_plane.row(py) + (px - 8), dst_plane.pitch);
            if (py + 16 <= dst_plane.height) {
                left[1] = simd::calc_average8_u8(dst_plane.row(py + 8) + (px - 8), dst_plane.pitch);
            } else if (off_q23 != nullptr) {
                // Partial bottom superblock: average off-screen Q3 8x8 (at +8, pitch 16) from
                // left inter SB.
                left[1] = simd::calc_average8_u8(off_q23 + 8u, 16u);
            } else {
                left[1] = left[0];
            }
        }
    }

    if (!is_slice_top) {
        const uint16_t wu = info_grid[(by0 - 1) * c_blocks_w + bx0];
        if ((wu & 0x8000u) != 0) {
            up[0] = static_cast<int16_t>(info_grid[(by0 - 1) * c_blocks_w + (bx0 + 0)] << 4) >> 4;
            up[1] = static_cast<int16_t>(info_grid[(by0 - 1) * c_blocks_w + (bx0 + 1)] << 4) >> 4;
        } else {
            up[0] = simd::calc_average8_u8(dst_plane.row(py - 8) + px, dst_plane.pitch);
            up[1] = simd::calc_average8_u8(dst_plane.row(py - 8) + px + 8, dst_plane.pitch);
        }

        if (sb_x > 0) {
            const uint16_t wul = info_grid[(by0 - 1) * c_blocks_w + (bx0 - 1)];
            if ((wul & 0x8000u) != 0) {
                up_left = static_cast<int16_t>(wul << 4) >> 4;
            } else {
                up_left = simd::calc_average8_u8(dst_plane.row(py - 8) + (px - 8), dst_plane.pitch);
            }
        }
    }
}

}  // namespace

// Reads the coefficients of a superblock's plane and writes them as RAD's decoder and
// GPU buffers have them: a word that tells which blocks have any, 64 bits
// for each such block with the zigzag positions, and then the coefficients. Updates the
// blocks' info words, and returns the end.
uint8_t* read_coefficients(
    uint8_t* out,
    uint32_t control,
    uint32_t block_count,
    BitReader& br,
    uint8_t q,
    const std::array<std::array<uint16_t, 64>, 4>& scales,
    uint16_t* info) noexcept {
    const uint32_t blocks = control & ((1u << block_count) - 1u);
    std::memcpy(out, &blocks, sizeof(blocks));
    uint8_t* positions = out + sizeof(blocks);
    uint8_t* next = positions + static_cast<size_t>(std::popcount(blocks)) * sizeof(uint64_t);
    const bool use_skips2 = (control & 0xFFFF0000u) != 0;
    const uint32_t shift = q >> 2;
    const auto& scale = scales[q & 3u];

    for (uint32_t rest = blocks; rest != 0; rest &= rest - 1u) {
        uint64_t mask = 0;
        uint32_t zig = 1;
        uint32_t run = 1;
        uint32_t count = 0;

        while (zig < 64) {
            if (--run == 0) {
                const uint8_t entry = use_skips2 ? detail::kBink2CoeffSkips2[br.peek_bits(8)]
                                                 : detail::kBink2CoeffSkips1[br.peek_bits(9)];
                br.skip_bits(entry & 0xFu);
                const uint32_t symbol = entry >> 4;
                run = symbol == 13 ? 7 : 1;
                zig += symbol == 11 ? br.read_bits(6) : detail::kBink2SkipLut[symbol];
                if (zig >= 64) {
                    break;
                }
            }

            uint32_t magnitude = read_ones(br) + 1u;
            if (magnitude >= 4u) {
                const uint32_t bits = magnitude - 3u;
                magnitude = br.read_bits(bits) + (1u << bits) + 2u;
            }
            const uint32_t level = br.read_bit() ? 0u - magnitude : magnitude;
            const uint32_t product = scale[detail::kBink2ZigzagScanTransposed[zig]] * level;
            const auto coefficient =
                static_cast<int16_t>(static_cast<int32_t>((product << shift) + 64u) >> 7);

            std::memcpy(next, &coefficient, sizeof(coefficient));
            next += sizeof(coefficient);
            mask |= uint64_t{1} << zig++;
            ++count;
        }

        std::memcpy(positions, &mask, sizeof(mask));
        positions += sizeof(mask);
        uint16_t& word = info[std::countr_zero(rest)];
        word = static_cast<uint16_t>(
            (word & ~kNoCoefficients) | ((count == 0) + (count < 4) + (count < 8)) << 13);
    }

    return next;
}

CoefficientReader::CoefficientReader(const uint8_t* list) noexcept
    : positions_(list + sizeof(blocks_)) {
    std::memcpy(&blocks_, list, sizeof(blocks_));
    coefficients_ =
        positions_ + static_cast<size_t>(std::popcount(blocks_ & 0xFFFFu)) * sizeof(uint64_t);
}

void CoefficientReader::draw(int32_t dc, int16_t* out, size_t pitch) noexcept {
    alignas(32) int16_t block[64];
    int last = 0;

    if ((blocks_ & 1u) != 0) {
        std::memset(block, 0, sizeof(block));
        uint64_t mask = 0;
        std::memcpy(&mask, positions_, sizeof(mask));
        positions_ += sizeof(mask);

        if (mask != 0) {
            last = 63 - std::countl_zero(mask);
        }

        for (; mask != 0; mask &= mask - 1u) {
            std::memcpy(
                &block[detail::kBink2ZigzagScanTransposed[std::countr_zero(mask)]],
                coefficients_,
                sizeof(int16_t));
            coefficients_ += sizeof(int16_t);
        }
    }

    blocks_ >>= 1;
    block[0] = static_cast<int16_t>(8 * (dc + 4));
    simd::int_idct(block, out, pitch, last);
}

void zero_sb_info_luma(
    std::vector<uint16_t>& grid,
    uint32_t blocks_w,
    uint32_t sb_x,
    uint32_t sb_y) noexcept {
    const uint32_t bx0 = sb_x * 4;
    const uint32_t by0 = sb_y * 4;

    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            grid[(by0 + r) * blocks_w + (bx0 + c)] = 0;
        }
    }
}

void zero_sb_info_chroma(
    std::vector<uint16_t>& grid,
    uint32_t c_blocks_w,
    uint32_t sb_x,
    uint32_t sb_y) noexcept {
    const uint32_t bx0 = sb_x * 2;
    const uint32_t by0 = sb_y * 2;

    grid[(by0 + 0) * c_blocks_w + (bx0 + 0)] = 0;
    grid[(by0 + 0) * c_blocks_w + (bx0 + 1)] = 0;
    grid[(by0 + 1) * c_blocks_w + (bx0 + 0)] = 0;
    grid[(by0 + 1) * c_blocks_w + (bx0 + 1)] = 0;
}

void dec_dct_luma(
    Plane& dst,
    std::vector<uint16_t>& info_grid,
    uint32_t blocks_w,
    uint32_t sb_x,
    uint32_t sb_y,
    bool is_slice_top,
    const uint8_t* off_q3,
    uint16_t info[16],
    CoefficientReader coefficients) noexcept {
    int32_t dcs[16];

    for (int i = 0; i < 16; ++i) {
        dcs[i] = info_dc(info[i]);
    }

    int32_t left[4]{};
    int32_t up[4]{};
    int32_t up_left = 0;

    gather_luma_intra_dc_preds(
        dst,
        info_grid,
        blocks_w,
        sb_x,
        sb_y,
        is_slice_top,
        off_q3,
        left,
        up,
        up_left);
    predict_intra_dcs16(dcs, left, up, up_left, sb_x > 0, !is_slice_top);

    for (int i = 0; i < 16; ++i) {
        info[i] = info_word(dcs[i], info[i] & 0xE000u);
    }

    const uint32_t px = sb_x * 32;
    const uint32_t py = sb_y * 32;

    for (int qi = 0; qi < 4; ++qi) {
        const uint32_t qx = px + 16u * (qi & 1);
        const uint32_t qy = py + 16u * (qi >> 1);

        if (dst.buffer != nullptr && qy + 16 <= dst.height) {
            alignas(16) int16_t spatial[16 * 16];

            for (int b = 0; b < 4; ++b) {
                coefficients.draw(dcs[qi * 4 + b], spatial + (b >> 1) * 8 * 16 + (b & 1) * 8, 16);
            }

            simd::pack_s16_16x8_to_u8(spatial, 16, dst.row(qy) + qx, dst.pitch);
            simd::pack_s16_16x8_to_u8(spatial + 8 * 16, 16, dst.row(qy + 8) + qx, dst.pitch);
        }
    }

    store_sb_info_luma(info_grid, blocks_w, sb_x, sb_y, info);
}

void dec_dct_chroma(
    Plane& dst,
    std::vector<uint16_t>& info_grid,
    uint32_t c_blocks_w,
    uint32_t sb_x,
    uint32_t sb_y,
    bool is_slice_top,
    const uint8_t* off_q23,
    uint16_t info[4],
    CoefficientReader coefficients) noexcept {
    int32_t dcs[4];

    for (int i = 0; i < 4; ++i) {
        dcs[i] = info_dc(info[i]);
    }

    int32_t left[2]{};
    int32_t up[2]{};
    int32_t up_left = 0;

    gather_chroma_intra_dc_preds(
        dst,
        info_grid,
        c_blocks_w,
        sb_x,
        sb_y,
        is_slice_top,
        off_q23,
        left,
        up,
        up_left);
    predict_intra_dcs4(dcs, left, up, up_left, sb_x > 0, !is_slice_top);

    for (int i = 0; i < 4; ++i) {
        info[i] = info_word(dcs[i], info[i] & 0xE000u);
    }

    const uint32_t px = sb_x * 16;
    const uint32_t py = sb_y * 16;

    if (dst.buffer != nullptr) {
        alignas(16) int16_t spatial[16 * 16];

        for (int b = 0; b < 4; ++b) {
            coefficients.draw(dcs[b], spatial + (b >> 1) * 8 * 16 + (b & 1) * 8, 16);
        }

        if (py + 8 <= dst.height) {
            simd::pack_s16_16x8_to_u8(spatial, 16, dst.row(py) + px, dst.pitch);
        }
        if (py + 16 <= dst.height) {
            simd::pack_s16_16x8_to_u8(spatial + 8 * 16, 16, dst.row(py + 8) + px, dst.pitch);
        }
    }

    store_sb_info_chroma(info_grid, c_blocks_w, sb_x, sb_y, info);
}

void mocomp_luma_sb(
    Plane& dst,
    const Plane& prev,
    uint32_t sb_x,
    uint32_t sb_y,
    const AbsMVs& abs_mv,
    uint8_t* off_q3) noexcept {
    if (dst.buffer == nullptr || prev.buffer == nullptr) {
        return;
    }

    const uint32_t px = sb_x * 32;
    const uint32_t py = sb_y * 32;

    for (int qi = 0; qi < 4; ++qi) {
        const uint32_t qx = px + 16u * (qi & 1);
        const uint32_t qy = py + 16u * (qi >> 1);
        const int32_t ax = abs_mv.q[qi][0];
        const int32_t ay = abs_mv.q[qi][1];
        const uint8_t* src = prev.row(static_cast<uint32_t>(ay >> 1)) + (ax >> 1);

        if (qy + 16 <= dst.height) {
            simd::muratori_16x16(src, prev.pitch, dst.row(qy) + qx, dst.pitch, ax & 1, ay & 1);
        } else if (qi == 3 && off_q3 != nullptr) {
            simd::muratori_16x16(src, prev.pitch, off_q3, 16u, ax & 1, ay & 1);
        }
    }
}

void mocomp_chroma_sb(
    Plane& dst,
    const Plane& prev,
    uint32_t sb_x,
    uint32_t sb_y,
    const AbsMVs& abs_mv,
    uint8_t* off_q23) noexcept {
    if (dst.buffer == nullptr || prev.buffer == nullptr) {
        return;
    }

    const uint32_t px = sb_x * 16;
    const uint32_t py = sb_y * 16;

    for (int qi = 0; qi < 4; ++qi) {
        const uint32_t qx = px + 8u * (qi & 1);
        const uint32_t qy = py + 8u * (qi >> 1);
        const int32_t ax = abs_mv.q[qi][0];
        const int32_t ay = abs_mv.q[qi][1];
        const uint8_t* src = prev.row(static_cast<uint32_t>(ay >> 2)) + (ax >> 2);

        if (qy + 8 <= dst.height) {
            simd::bilinear_8x8(src, prev.pitch, dst.row(qy) + qx, dst.pitch, ax & 3, ay & 3);
        } else if (qi == 3 && off_q23 != nullptr) {
            simd::bilinear_8x8(src, prev.pitch, off_q23 + 8u, 16u, ax & 3, ay & 3);
        }
    }
}

void dec_mdct_luma(
    Plane& dst,
    const Plane& prev,
    uint32_t sb_x,
    uint32_t sb_y,
    uint32_t packet_flags,
    const AbsMVs& abs_mv,
    const uint16_t inter_info[16],
    CoefficientReader coefficients,
    uint8_t* off_q3) noexcept {
    alignas(16) int16_t residual[32 * 32];

    for (int i = 0; i < 16; ++i) {
        const int row = (i >> 3) * 2 + ((i >> 1) & 1);
        const int column = ((i >> 2) & 1) * 2 + (i & 1);

        coefficients.draw(info_dc(inter_info[i]), residual + (row * 32 + column) * 8, 32);
    }

    // Pre-Bink 2.5 signed-16 internal residual blur before adding motion compensation.
    if ((packet_flags & 0x40000u) == 0) {
        if ((packet_flags & 0x4000u) == 0) {
            for (int r = 0; r < 4; ++r) {
                for (int c = 1; c < 4; ++c) {
                    simd::blur16_v_scalar(
                        residual + r * 8 * 32 + c * 8,
                        32,
                        inter_info[dc16_idx(r, c - 1)],
                        inter_info[dc16_idx(r, c)]);
                }
            }
        }
        if ((packet_flags & 0x8000u) == 0) {
            for (int r = 1; r < 4; ++r) {
                for (int c = 0; c < 4; ++c) {
                    simd::blur16_h_scalar(
                        residual + r * 8 * 32 + c * 8,
                        32,
                        inter_info[dc16_idx(r - 1, c)],
                        inter_info[dc16_idx(r, c)]);
                }
            }
        }
    }

    // RAD writes nothing before it has read all, which shows if there is only one frame
    // buffer.
    if (dst.buffer == nullptr || prev.buffer == nullptr) {
        return;
    }

    alignas(16) uint8_t moved[32 * 32];

    for (int qi = 0; qi < 4; ++qi) {
        const int32_t ax = abs_mv.q[qi][0];
        const int32_t ay = abs_mv.q[qi][1];
        const int at = (qi >> 1) * 16 * 32 + (qi & 1) * 16;

        simd::muratori_16x16(
            prev.row(static_cast<uint32_t>(ay >> 1)) + (ax >> 1),
            prev.pitch,
            moved + at,
            32,
            ax & 1,
            ay & 1);
        simd::pack_s16_16x8_add_u8(residual + at, 32, moved + at, 32);
        simd::pack_s16_16x8_add_u8(residual + at + 8 * 32, 32, moved + at + 8 * 32, 32);
    }

    const uint32_t px = sb_x * 32;
    const uint32_t py = sb_y * 32;
    const uint32_t rows = py < dst.height ? std::min(32u, dst.height - py) : 0u;

    for (uint32_t r = 0; r < rows; ++r) {
        std::memcpy(dst.row(py + r) + px, moved + r * 32u, 32);
    }

    if (rows < 32u && off_q3 != nullptr) {
        for (uint32_t r = 0; r < 16u; ++r) {
            std::memcpy(off_q3 + r * 16u, moved + (16u + r) * 32u + 16u, 16);
        }
    }
}

void dec_mdct_chroma(
    Plane& dst,
    const Plane& prev,
    uint32_t sb_x,
    uint32_t sb_y,
    uint32_t packet_flags,
    const AbsMVs& abs_mv,
    const uint16_t inter_info[4],
    CoefficientReader coefficients,
    uint8_t* off_q23) noexcept {
    alignas(16) int16_t residual[16 * 16];

    for (int b = 0; b < 4; ++b) {
        coefficients.draw(info_dc(inter_info[b]), residual + (b >> 1) * 8 * 16 + (b & 1) * 8, 16);
    }

    // Pre-Bink 2.5 signed-16 residual blur on chroma internal 8x8 seams.
    if ((packet_flags & 0x40000u) == 0) {
        if ((packet_flags & 0x4000u) == 0) {
            simd::blur16_v_scalar(residual + 0 * 16 + 8, 16, inter_info[0], inter_info[1]);
            simd::blur16_v_scalar(residual + 8 * 16 + 8, 16, inter_info[2], inter_info[3]);
        }
        if ((packet_flags & 0x8000u) == 0) {
            simd::blur16_h_scalar(residual + 8 * 16 + 0, 16, inter_info[0], inter_info[2]);
            simd::blur16_h_scalar(residual + 8 * 16 + 8, 16, inter_info[1], inter_info[3]);
        }
    }

    if (dst.buffer == nullptr || prev.buffer == nullptr) {
        return;
    }

    alignas(16) uint8_t moved[16 * 16];

    for (int qi = 0; qi < 4; ++qi) {
        const int32_t ax = abs_mv.q[qi][0];
        const int32_t ay = abs_mv.q[qi][1];

        simd::bilinear_8x8(
            prev.row(static_cast<uint32_t>(ay >> 2)) + (ax >> 2),
            prev.pitch,
            moved + (qi >> 1) * 8 * 16 + (qi & 1) * 8,
            16,
            ax & 3,
            ay & 3);
    }

    simd::pack_s16_16x8_add_u8(residual, 16, moved, 16);
    simd::pack_s16_16x8_add_u8(residual + 8 * 16, 16, moved + 8 * 16, 16);

    const uint32_t px = sb_x * 16;
    const uint32_t py = sb_y * 16;
    const uint32_t rows = py < dst.height ? std::min(16u, dst.height - py) : 0u;

    for (uint32_t r = 0; r < rows; ++r) {
        std::memcpy(dst.row(py + r) + px, moved + r * 16u, 16);
    }

    if (rows < 16u && off_q23 != nullptr) {
        std::memcpy(off_q23, moved + 8 * 16, 8 * 16);
    }
}

void copy_sb_plane(
    Plane& dst,
    const Plane& prev,
    uint32_t px,
    uint32_t py,
    uint32_t w,
    uint32_t h,
    uint8_t* off_scratch) noexcept {
    if (dst.buffer == nullptr || prev.buffer == nullptr) {
        return;
    }

    const uint32_t rows = (py < dst.height) ? std::min(h, dst.height - py) : 0u;

    for (uint32_t r = 0; r < rows; ++r) {
        std::memcpy(dst.row(py + r) + px, prev.row(py + r) + px, w);
    }

    if (py + h > dst.height && off_scratch != nullptr) {
        if (w == 32u && py + 16u <= prev.height) {
            // Luma/Alpha/HDR partial bottom SB skip: mirror top-right 16x16 into off_q3 (pitch 16).
            for (uint32_t r = 0; r < 16u; ++r) {
                std::memcpy(off_scratch + r * 16u, prev.row(py + r) + px + 16u, 16u);
            }
        } else if (w == 16u && py + 8u <= prev.height) {
            // Chroma partial bottom SB skip: mirror top 16x8 into off_q23 (pitch 16).
            for (uint32_t r = 0; r < 8u; ++r) {
                std::memcpy(off_scratch + r * 16u, prev.row(py + r) + px, 16u);
            }
        }
    }
}

}  // namespace bink2::decoder_detail
