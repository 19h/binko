#pragma once

#include "bink2/core/bitstream.hpp"
#include "bink2/core/types.hpp"
#include "video/bink2/decoder/detail.hpp"
#include "video/bink2/decoder_tables.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace bink2::decoder_detail {

// ============================================================================
// Slice Layout Helpers
// ============================================================================

inline void split_rows(uint32_t cur_y, uint32_t total_h, uint32_t rem, uint32_t* out) noexcept {
    while (rem != 1) {
        const uint32_t step = (32u * rem - cur_y + total_h - 1u) / rem;
        cur_y += step & ~31u;
        *out++ = cur_y;
        --rem;
    }

    *out = total_h;
}

[[nodiscard]] inline uint32_t slice_start_y(const Slices& s, uint32_t idx) noexcept {
    return (idx == 0) ? 0u : s.slices[idx - 1];
}

[[nodiscard]] inline uint32_t slice_end_y(const Slices& s, uint32_t idx) noexcept {
    return s.slices[idx];
}

// ============================================================================
// Entropy Decoders (Block Type, Q, Control Masks, DCs, MVs, ACs)
// ============================================================================

[[nodiscard]] inline uint8_t dec_block_type(BitReader& br, uint8_t mtf[4]) noexcept {
    if (br.read_bit()) {
        return mtf[0];
    }
    if (br.read_bit()) {
        std::swap(mtf[0], mtf[1]);
        return mtf[0];
    }
    if (br.read_bit() == 0) {
        std::swap(mtf[1], mtf[2]);
        return mtf[1];
    }

    std::swap(mtf[2], mtf[3]);

    return mtf[2];
}

[[nodiscard]] inline uint8_t decode_q(BitReader& br, uint8_t prev_q) noexcept {
    uint32_t mag = 0;

    if (br.read_bit()) {
        mag = 0;
    } else if (br.read_bit()) {
        mag = 1;
    } else if (br.read_bit()) {
        mag = 2;
    } else if (br.read_bit()) {
        mag = 3u + br.read_bit();
    } else {
        mag = 5u + br.read_bits(5);
    }

    if (mag == 0) {
        return prev_q;
    }

    const int32_t delta = br.read_bit() ? -static_cast<int32_t>(mag) : static_cast<int32_t>(mag);

    return static_cast<uint8_t>(static_cast<int32_t>(prev_q) + delta);
}

[[nodiscard]] inline uint32_t dec_1_control(BitReader& br, uint32_t prev) noexcept {
    const uint32_t pred = (prev & 0xF0000u) | (std::popcount(prev & 0xFu) >= 2 ? 0xFu : 0u);

    if (br.read_bit()) {
        return pred;
    }

    const uint32_t m = br.read_bits(4);

    return br.read_bit() ? (m | (m << 16)) : m;
}

[[nodiscard]] inline uint32_t dec_4_control(
    BitReader& br,
    uint32_t prev,
    uint32_t packet_flags) noexcept {
    const uint32_t lo = prev & 0xFFFFu;
    int cnt = std::popcount(lo);
    const uint32_t xor_mask = (cnt >= 8) ? 0xFFFFu : 0u;

    if (cnt >= 8) {
        cnt = 16 - cnt;
    }

    uint32_t val = 0;

    if (!br.read_bit()) {
        if (cnt > 3) {
            val = br.read_bits(16);
        } else {
            for (int i = 0; i < 4; ++i) {
                if (!br.read_bit()) {
                    val |= br.read_bits(4) << (4 * i);
                }
            }
        }
    }

    const uint32_t m = val ^ xor_mask;
    // Bink 2.5+ omits the table-select bit when m == 0.
    if ((packet_flags & 0x40000u) == 0 || m != 0) {
        if (br.read_bit()) {
            return m | (m << 16);
        }
    }

    return m;
}

// Counts the ones in front of a zero. There are at most 11, whatever follows them.
[[nodiscard]] inline uint32_t read_ones(BitReader& br) noexcept {
    const uint32_t ones = static_cast<uint32_t>(std::countr_zero(~br.peek_bits(12) | 0x800u));
    br.skip_bits(ones + 1u);

    return ones;
}

// Decodes N raw DC deltas (N = 16 or 4). Returns true if any DCs were present.
template<size_t N>
[[nodiscard]] bool bit_decode_dcs(int32_t out[N], uint8_t q, BitReader& br) noexcept {
    std::fill_n(out, N, 0);

    if (br.read_bit() == 0) {
        return false;
    }

    const uint32_t q_idx = std::min<uint32_t>(std::max<uint32_t>(q, 8u), 39u);
    const int32_t scale = static_cast<int32_t>(detail::kBink2Fix10DcDequant[q_idx]);

    for (size_t i = 0; i < N; ++i) {
        const uint32_t k = read_ones(br);

        if (k > 0) {
            const uint32_t mag = (k >= 4) ? (br.read_bits(k - 3u) + (1u << (k - 3u)) + 2u) : k;
            const int32_t deq =
                static_cast<int32_t>((static_cast<int64_t>(scale) * mag + 512) >> 10);

            out[i] = br.read_bit() ? -deq : deq;
        }
    }

    return true;
}

void predict_intra_dcs16(
    int32_t dc[16],
    const int32_t left[4],
    const int32_t up[4],
    int32_t up_left,
    bool has_left,
    bool has_up) noexcept;

void predict_intra_dcs4(
    int32_t dc[4],
    const int32_t left[2],
    const int32_t up[2],
    int32_t up_left,
    bool has_left,
    bool has_up) noexcept;

void predict_inter_dcs16(int32_t dc[16], int32_t lim) noexcept;

void predict_inter_dcs4(int32_t dc[4], int32_t lim) noexcept;

void decode_mv_deltas(
    BitReader& br,
    SBMV& cur,
    const SBMV* left,
    const SBMV* up,
    const SBMV* up_left,
    bool is_slice_top,
    bool is_x0) noexcept;

void predict_mvs(
    SBMV& cur,
    const SBMV* left,
    const SBMV* up,
    const SBMV* up_left,
    bool is_slice_top,
    bool is_x0) noexcept;

void prepare_mvs(
    const SBMV& rel,
    uint32_t sb_x_px,
    uint32_t sb_y_px,
    uint32_t ya_w,
    uint32_t ya_h,
    bool new_clamp,
    AbsMVs& out) noexcept;

}  // namespace bink2::decoder_detail
