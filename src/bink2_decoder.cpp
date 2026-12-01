#include "bink2/bink2_decoder.hpp"
#include "bink2/bitstream.hpp"
#include "bink2_simd.hpp"
#include "bink2_tables.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>

namespace bink2 {

namespace {

// ============================================================================
// Slice Layout Helpers
// ============================================================================

void layslice(uint32_t cur_y, uint32_t total_h, uint32_t rem, uint32_t* out) noexcept {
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

// Returns bit `k` from a packed LSB-first bit array (returns 0 if out of range / empty).
[[nodiscard]] inline bool get_bit(const std::vector<uint8_t>& bits, uint32_t k) noexcept {
    const size_t byte_idx = k >> 3;
    if (byte_idx >= bits.size()) return false;
    return ((bits[byte_idx] >> (k & 7u)) & 1u) != 0;
}

// ============================================================================
// Entropy Decoders (Block Type, Q, Control Masks, DCs, MVs, ACs)
// ============================================================================

[[nodiscard]] inline uint8_t dec_block_type(BitReader& br, uint8_t mtf[4]) noexcept {
    if (br.read_bit()) return mtf[0];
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
    if      (br.read_bit()) mag = 0;
    else if (br.read_bit()) mag = 1;
    else if (br.read_bit()) mag = 2;
    else if (br.read_bit()) mag = 3u + br.read_bit();
    else                    mag = 5u + br.read_bits(5);
    if (mag == 0) return prev_q;
    const int32_t delta = br.read_bit() ? -static_cast<int32_t>(mag) : static_cast<int32_t>(mag);
    return static_cast<uint8_t>(static_cast<int32_t>(prev_q) + delta);
}

[[nodiscard]] inline uint32_t dec_1_control(BitReader& br, uint32_t prev) noexcept {
    const uint32_t pred = (prev & 0xF0000u) | (std::popcount(prev & 0xFu) >= 2 ? 0xFu : 0u);
    if (br.read_bit()) return pred;
    const uint32_t m = br.read_bits(4);
    return br.read_bit() ? (m | (m << 16)) : m;
}

[[nodiscard]] inline uint32_t dec_4_control(BitReader& br, uint32_t prev, uint32_t packet_flags) noexcept {
    const uint32_t lo = prev & 0xFFFFu;
    int cnt = std::popcount(lo);
    const uint32_t xor_mask = (cnt >= 8) ? 0xFFFFu : 0u;
    if (cnt >= 8) cnt = 16 - cnt;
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
        if (br.read_bit()) return m | (m << 16);
    }
    return m;
}

// Paeth / LOCO-style gradient DC predictor.
[[nodiscard]] inline int32_t dc_pred(int32_t left, int32_t up, int32_t up_left) noexcept {
    const int32_t lo = std::min({left, up, up_left});
    const int32_t hi = std::max({left, up, up_left});
    return std::clamp(left + up - up_left, lo, hi);
}

// Decodes N raw DC deltas (N = 16 or 4). Returns true if any DCs were present.
template <size_t N>
[[nodiscard]] bool bit_decode_dcs(int32_t out[N], uint8_t q, BitReader& br) noexcept {
    std::fill_n(out, N, 0);
    if (br.read_bit() == 0) return false;
    const uint32_t q_idx = std::min<uint32_t>(std::max<uint32_t>(q, 8u), 39u);
    const int32_t scale = static_cast<int32_t>(detail::kBink2Fix10DcDequant[q_idx]);
    for (size_t i = 0; i < N; ++i) {
        const uint32_t peek = br.peek_bits(11) & 0x7FFu;
        const uint32_t k = static_cast<uint32_t>(std::countr_zero(~peek));
        if (k < 11) {
            br.skip_bits(k + 1u);
        } else {
            br.skip_bits(11u);
            // Defensive: if more than 11 ones appear in malformed input, skip terminating 0.
            if (br.read_bit() != 0) {
                // Consume until 0 or EOF
                while (!br.eof() && br.read_bit() != 0) {}
            }
        }
        if (k > 0) {
            const uint32_t mag = (k >= 4)
                ? (br.read_bits(k - 3u) + (1u << (k - 3u)) + 2u)
                : k;
            const int32_t deq = static_cast<int32_t>((static_cast<int64_t>(scale) * mag + 512) >> 10);
            out[i] = br.read_bit() ? -deq : deq;
        }
    }
    return true;
}

// Map 4x4 grid (r, c) to Bink 2 quadrant-raster block index (0..15).
[[nodiscard]] constexpr int dc16_idx(int r, int c) noexcept {
    return ((r & 2) << 2) | ((c & 2) << 1) | ((r & 1) << 1) | (c & 1);
}

// Intra 16-block DC prediction + clamping to [0, 2047].
void predict_intra_dcs16(int32_t dc[16],
                         const int32_t left[4],
                         const int32_t up[4],
                         int32_t up_left,
                         bool has_left,
                         bool has_up) noexcept {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            const int idx = dc16_idx(r, c);
            int32_t pred = 0;
            if (!has_up && !has_left) {
                if (r == 0 && c == 0)      pred = 1024;
                else if (r == 0)           pred = dc[dc16_idx(0, c - 1)];
                else if (c == 0)           pred = dc[dc16_idx(r - 1, 0)];
                else                       pred = dc_pred(dc[dc16_idx(r, c - 1)], dc[dc16_idx(r - 1, c)], dc[dc16_idx(r - 1, c - 1)]);
            } else if (!has_up && has_left) {
                if (r == 0 && c == 0)      pred = left[0];
                else if (r == 0)           pred = dc[dc16_idx(0, c - 1)];
                else if (c == 0)           pred = dc_pred(left[r], dc[dc16_idx(r - 1, 0)], left[r - 1]);
                else                       pred = dc_pred(dc[dc16_idx(r, c - 1)], dc[dc16_idx(r - 1, c)], dc[dc16_idx(r - 1, c - 1)]);
            } else if (has_up && !has_left) {
                if (r == 0 && c == 0)      pred = up[0];
                else if (c == 0)           pred = dc[dc16_idx(r - 1, 0)];
                else if (r == 0)           pred = dc_pred(dc[dc16_idx(0, c - 1)], up[c], up[c - 1]);
                else                       pred = dc_pred(dc[dc16_idx(r, c - 1)], dc[dc16_idx(r - 1, c)], dc[dc16_idx(r - 1, c - 1)]);
            } else {
                const int32_t L  = (c == 0) ? left[r] : dc[dc16_idx(r, c - 1)];
                const int32_t U  = (r == 0) ? up[c]   : dc[dc16_idx(r - 1, c)];
                const int32_t UL = (r == 0 && c == 0) ? up_left
                                 : (r == 0)           ? up[c - 1]
                                 : (c == 0)           ? left[r - 1]
                                                      : dc[dc16_idx(r - 1, c - 1)];
                pred = dc_pred(L, U, UL);
            }
            dc[idx] = std::clamp(pred + dc[idx], 0, 2047);
        }
    }
}

// Intra 4-block DC prediction + clamping to [0, 2047].
void predict_intra_dcs4(int32_t dc[4],
                        const int32_t left[2],
                        const int32_t up[2],
                        int32_t up_left,
                        bool has_left,
                        bool has_up) noexcept {
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 2; ++c) {
            const int idx = r * 2 + c;
            int32_t pred = 0;
            if (!has_up && !has_left) {
                if (r == 0 && c == 0)      pred = 1024;
                else if (r == 0)           pred = dc[0];
                else if (c == 0)           pred = dc[0];
                else                       pred = dc_pred(dc[2], dc[1], dc[0]);
            } else if (!has_up && has_left) {
                if (r == 0 && c == 0)      pred = left[0];
                else if (r == 0)           pred = dc[0];
                else if (c == 0)           pred = dc_pred(left[1], dc[0], left[0]);
                else                       pred = dc_pred(dc[2], dc[1], dc[0]);
            } else if (has_up && !has_left) {
                if (r == 0 && c == 0)      pred = up[0];
                else if (c == 0)           pred = dc[0];
                else if (r == 0)           pred = dc_pred(dc[0], up[1], up[0]);
                else                       pred = dc_pred(dc[2], dc[1], dc[0]);
            } else {
                const int32_t L  = (c == 0) ? left[r] : dc[r * 2 + c - 1];
                const int32_t U  = (r == 0) ? up[c]   : dc[(r - 1) * 2 + c];
                const int32_t UL = (r == 0 && c == 0) ? up_left
                                 : (r == 0)           ? up[c - 1]
                                 : (c == 0)           ? left[r - 1]
                                                      : dc[(r - 1) * 2 + c - 1];
                pred = dc_pred(L, U, UL);
            }
            dc[idx] = std::clamp(pred + dc[idx], 0, 2047);
        }
    }
}

// Inter 16-block DC prediction + clamping to [-lim, +lim].
void predict_inter_dcs16(int32_t dc[16], int32_t lim) noexcept {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            const int idx = dc16_idx(r, c);
            int32_t pred = 0;
            if (r == 0 && c == 0)      pred = 0;
            else if (r == 0)           pred = dc[dc16_idx(0, c - 1)];
            else if (c == 0)           pred = dc[dc16_idx(r - 1, 0)];
            else                       pred = dc_pred(dc[dc16_idx(r, c - 1)], dc[dc16_idx(r - 1, c)], dc[dc16_idx(r - 1, c - 1)]);
            dc[idx] = std::clamp(pred + dc[idx], -lim, lim);
        }
    }
}

// Inter 4-block DC prediction + clamping to [-lim, +lim].
void predict_inter_dcs4(int32_t dc[4], int32_t lim) noexcept {
    dc[0] = std::clamp(dc[0], -lim, lim);
    dc[1] = std::clamp(dc[0] + dc[1], -lim, lim);
    dc[2] = std::clamp(dc[0] + dc[2], -lim, lim);
    dc[3] = std::clamp(dc_pred(dc[2], dc[1], dc[0]) + dc[3], -lim, lim);
}

// Decodes signed Exp-Golomb-0 MV delta (exact match to decode_mo_coords).
[[nodiscard]] inline int32_t dec_mv_delta(BitReader& br) noexcept {
    const uint32_t peek = br.peek_bits(16) & 0xFFFFu;
    uint32_t u = 0;
    if (peek == 0) {
        br.skip_bits(16);
        u = br.read_bits(16) + 0xFFFFu;
    } else {
        const uint32_t k = static_cast<uint32_t>(std::countr_zero(peek));
        br.skip_bits(k + 1u);
        u = (k == 0) ? 0u : (br.read_bits(k) + (1u << k) - 1u);
    }
    return static_cast<int32_t>((u >> 1) ^ -static_cast<int32_t>(u & 1u));
}

// Exact 4-case MV predictor shared by decode_mo_coords and predict_mos.
struct SBMV {
    int32_t q[4][2]{}; // q[0..3][0=x, 1=y]
};

void apply_mv_prediction(SBMV& cur, const SBMV* left, const SBMV* up, const SBMV* up_left,
                         bool is_slice_top, bool is_x0,
                         bool single_mv, const int32_t deltas[2][4]) noexcept {
    for (int c = 0; c < 2; ++c) {
        if (single_mv) {
            int32_t pred = 0;
            if (is_slice_top) {
                pred = is_x0 ? 0 : median3(left->q[3][c], left->q[1][c], left->q[0][c]);
            } else if (is_x0) {
                pred = median3(up->q[3][c], up->q[2][c], up->q[0][c]);
            } else {
                pred = median3(up_left->q[3][c], up->q[2][c], left->q[1][c]);
            }
            const int32_t v = pred + deltas[c][0];
            cur.q[0][c] = v;
            cur.q[1][c] = v;
            cur.q[2][c] = v;
            cur.q[3][c] = v;
        } else {
            const int32_t d0 = deltas[c][0];
            const int32_t d1 = deltas[c][1];
            const int32_t d2 = deltas[c][2];
            const int32_t d3 = deltas[c][3];
            int32_t q0, q1, q2, q3;
            if (is_slice_top && is_x0) {
                q0 = d0;
                q1 = q0 + d1;
                q2 = q0 + d2;
                q3 = median3(q0, q1, q2) + d3;
            } else if (is_slice_top && !is_x0) {
                // Exact Bink 2 order: Q2 computed before Q1!
                q0 = median3(left->q[1][c], left->q[0][c], left->q[3][c]) + d0;
                q2 = median3(left->q[1][c], q0,            left->q[3][c]) + d2;
                q1 = median3(q0,            q2,            left->q[1][c]) + d1;
                q3 = median3(q0,            q1,            q2)            + d3;
            } else if (!is_slice_top && is_x0) {
                q0 = median3(up->q[2][c], up->q[0][c], up->q[3][c]) + d0;
                q1 = median3(up->q[2][c], q0,          up->q[3][c]) + d1;
                q2 = median3(q0,          q1,          up->q[2][c]) + d2;
                q3 = median3(q0,          q1,          q2)          + d3;
            } else {
                q0 = median3(up->q[2][c],   left->q[1][c], up_left->q[3][c]) + d0;
                q1 = median3(up->q[2][c],   q0,            up->q[3][c])      + d1;
                q2 = median3(left->q[1][c], q0,            left->q[3][c])    + d2;
                q3 = median3(q0,            q1,            q2)               + d3;
            }
            cur.q[0][c] = q0;
            cur.q[1][c] = q1;
            cur.q[2][c] = q2;
            cur.q[3][c] = q3;
        }
    }
}

void decode_mo_coords(BitReader& br, SBMV& cur, const SBMV* left, const SBMV* up, const SBMV* up_left,
                      bool is_slice_top, bool is_x0) noexcept {
    const bool single_mv = (br.read_bit() != 0);
    const int count = single_mv ? 1 : 4;
    int32_t deltas[2][4]{};
    for (int c = 0; c < 2; ++c) {
        for (int i = 0; i < count; ++i) {
            deltas[c][i] = dec_mv_delta(br);
        }
    }
    apply_mv_prediction(cur, left, up, up_left, is_slice_top, is_x0, single_mv, deltas);
}

void predict_mos(SBMV& cur, const SBMV* left, const SBMV* up, const SBMV* up_left,
                 bool is_slice_top, bool is_x0) noexcept {
    static constexpr int32_t kZero[2][4]{};
    apply_mv_prediction(cur, left, up, up_left, is_slice_top, is_x0, false, kZero);
}

// Clamps absolute half-pel MV coordinate matching prepare_mos (both new and old clamp).
[[nodiscard]] inline int32_t clamp_abs_mv(int32_t v, int32_t lim_2x, bool new_clamp) noexcept {
    const bool odd = (v & 1) != 0;
    if (new_clamp) {
        const int32_t lo = odd ? 5 : 0;
        const int32_t hi = lim_2x - (odd ? 37 : 32);
        return std::clamp(v, lo, hi);
    } else {
        // Exact unsigned clamp behavior from pre-newclamp prepare_mos.
        const int32_t lo = odd ? 4 : 0;
        const int32_t hi = lim_2x - (odd ? 42 : 32);
        const uint32_t uv = static_cast<uint32_t>(v);
        const uint32_t ulo = static_cast<uint32_t>(lo);
        const uint32_t uhi = static_cast<uint32_t>(hi);
        if (static_cast<uint32_t>(uv - ulo) > uhi) {
            return (uv < ulo) ? lo : hi;
        }
        return v;
    }
}

struct AbsMVs {
    int32_t q[4][2]{};
};

void prepare_mos(const SBMV& rel, uint32_t sb_x_px, uint32_t sb_y_px,
                 uint32_t ya_w, uint32_t ya_h, bool new_clamp, AbsMVs& out) noexcept {
    const int32_t lim_x = static_cast<int32_t>(2u * ya_w);
    const int32_t lim_y = static_cast<int32_t>(2u * ya_h);
    for (int q = 0; q < 4; ++q) {
        const int32_t base_x = static_cast<int32_t>(2u * sb_x_px + 32u * (q & 1));
        const int32_t base_y = static_cast<int32_t>(2u * sb_y_px + 32u * (q >> 1));
        out.q[q][0] = clamp_abs_mv(base_x + rel.q[q][0], lim_x, new_clamp);
        out.q[q][1] = clamp_abs_mv(base_y + rel.q[q][1], lim_y, new_clamp);
    }
}

// Decodes 4 blocks (1 quadrant of Y/A/H, or all 4 blocks of Cr/Cb) into transposed 8x8 blocks.
// Returns packed 4 bytes of `last_nz_zig` (byte b = block b).
[[nodiscard]] uint32_t dec_coeffs(uint32_t control,
                                  int16_t blocks[4][64],
                                  BitReader& br,
                                  uint8_t q,
                                  const std::array<std::array<uint16_t, 64>, 4>& scaleT,
                                  const int32_t dcs[4],
                                  uint16_t info_out[4],
                                  uint16_t intra_flag) noexcept {
    const uint32_t mask4 = control & 0xFu;
    if (mask4 == 0) {
        for (int b = 0; b < 4; ++b) {
            blocks[b][0] = static_cast<int16_t>(8 * (dcs[b] + 4));
            info_out[b] = static_cast<uint16_t>(intra_flag | (static_cast<uint16_t>(dcs[b]) & 0x1FFFu) | 0x6000u);
        }
        return 0;
    }

    const bool use_skips2 = (control & 0xFFFF0000u) != 0;
    const uint32_t q_lo = q & 3u;
    const uint32_t q_sh = q >> 2;
    const auto& sc = scaleT[q_lo];

    uint32_t packed_last_nz = 0;
    for (int b = 0; b < 4; ++b) {
        int nz = 0;
        int last_nz_zig = 0;
        if (((mask4 >> b) & 1u) != 0) {
            std::memset(blocks[b], 0, 64 * sizeof(int16_t));
            int zig = 1;
            int run_rem = 0;
            while (zig < 64) {
                if (--run_rem <= 0) {
                    uint8_t entry;
                    if (use_skips2) {
                        entry = detail::kBink2CoeffSkips2[br.peek_bits(8) & 0xFFu];
                    } else {
                        entry = detail::kBink2CoeffSkips1[br.peek_bits(9) & 0x1FFu];
                    }
                    br.skip_bits(entry & 0xFu);
                    const uint32_t sym = entry >> 4;
                    run_rem = (sym == 13) ? 7 : 0;
                    uint32_t skip = detail::kBink2SkipLut[sym];
                    if (sym == 11) {
                        skip = br.read_bits(6);
                    }
                    zig += static_cast<int>(skip);
                    if (zig >= 64) break;
                }

                // Decode nonzero AC level
                const uint32_t peek = br.peek_bits(11) & 0x7FFu;
                const uint32_t k = static_cast<uint32_t>(std::countr_zero(~peek));
                if (k < 11) {
                    br.skip_bits(k + 1u);
                } else {
                    br.skip_bits(11u);
                    while (!br.eof() && br.read_bit() != 0) {}
                }
                uint32_t mag = k + 1u;
                if (mag >= 4u) {
                    const uint32_t nb = mag - 3u;
                    mag = br.read_bits(nb) + (1u << nb) + 2u;
                }
                const int32_t slevel = br.read_bit() ? -static_cast<int32_t>(mag) : static_cast<int32_t>(mag);

                const uint8_t pos = detail::kBink2ZigzagScanTransposed[zig];
                const int32_t prod = static_cast<int32_t>(sc[pos]) * slevel;
                const int16_t coeff = static_cast<int16_t>(((prod << q_sh) + 64) >> 7);
                blocks[b][pos] = coeff;
                ++nz;
                last_nz_zig = zig++;
            }
        }
        blocks[b][0] = static_cast<int16_t>(8 * (dcs[b] + 4));
        const uint16_t sparsity = static_cast<uint16_t>(((nz == 0) + (nz < 4) + (nz < 8)) << 13);
        info_out[b] = static_cast<uint16_t>(intra_flag | (static_cast<uint16_t>(dcs[b]) & 0x1FFFu) | sparsity);
        packed_last_nz |= static_cast<uint32_t>(last_nz_zig & 0xFF) << (8 * b);
    }
    return packed_last_nz;
}

// ============================================================================
// Plane Block Helpers (Store/Read Info Grid, Intra & Inter Plane Decoders)
// ============================================================================

inline void store_sb_info_luma(std::vector<uint16_t>& grid, uint32_t blocks_w,
                               uint32_t sb_x, uint32_t sb_y, const uint16_t info[16]) noexcept {
    const uint32_t bx0 = sb_x * 4;
    const uint32_t by0 = sb_y * 4;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            grid[(by0 + r) * blocks_w + (bx0 + c)] = info[dc16_idx(r, c)];
        }
    }
}

inline void store_sb_info_chroma(std::vector<uint16_t>& grid, uint32_t c_blocks_w,
                                 uint32_t sb_x, uint32_t sb_y, const uint16_t info[4]) noexcept {
    const uint32_t bx0 = sb_x * 2;
    const uint32_t by0 = sb_y * 2;
    grid[(by0 + 0) * c_blocks_w + (bx0 + 0)] = info[0];
    grid[(by0 + 0) * c_blocks_w + (bx0 + 1)] = info[1];
    grid[(by0 + 1) * c_blocks_w + (bx0 + 0)] = info[2];
    grid[(by0 + 1) * c_blocks_w + (bx0 + 1)] = info[3];
}

inline void zero_sb_info_luma(std::vector<uint16_t>& grid, uint32_t blocks_w,
                              uint32_t sb_x, uint32_t sb_y) noexcept {
    const uint32_t bx0 = sb_x * 4;
    const uint32_t by0 = sb_y * 4;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            grid[(by0 + r) * blocks_w + (bx0 + c)] = 0;
        }
    }
}

inline void zero_sb_info_chroma(std::vector<uint16_t>& grid, uint32_t c_blocks_w,
                                uint32_t sb_x, uint32_t sb_y) noexcept {
    const uint32_t bx0 = sb_x * 2;
    const uint32_t by0 = sb_y * 2;
    grid[(by0 + 0) * c_blocks_w + (bx0 + 0)] = 0;
    grid[(by0 + 0) * c_blocks_w + (bx0 + 1)] = 0;
    grid[(by0 + 1) * c_blocks_w + (bx0 + 0)] = 0;
    grid[(by0 + 1) * c_blocks_w + (bx0 + 1)] = 0;
}

// Compute external intra DC predictors (left[4], up[4], up_left) for a 32x32 luma/A/H SB,
// using exact calcprevdcs/calc_average8_u8 rules (stored DC if neighbor SB was Intra, else pavgb average).
void gather_luma_intra_dc_preds(const Plane& dst_plane,
                                const std::vector<uint16_t>& info_grid,
                                uint32_t blocks_w,
                                uint32_t sb_x, uint32_t sb_y,
                                bool is_slice_top,
                                const uint8_t* off_q3,
                                int32_t left[4], int32_t up[4], int32_t& up_left) noexcept {
    const uint32_t bx0 = sb_x * 4;
    const uint32_t by0 = sb_y * 4;
    const uint32_t px = sb_x * 32;
    const uint32_t py = sb_y * 32;

    if (sb_x > 0) {
        const uint16_t w0 = info_grid[by0 * blocks_w + (bx0 - 1)];
        if ((w0 & 0x8000u) != 0) {
            for (int r = 0; r < 4; ++r) {
                left[r] = static_cast<int16_t>(info_grid[(by0 + r) * blocks_w + (bx0 - 1)] << 4) >> 4;
            }
        } else {
            for (int r = 0; r < 4; ++r) {
                const uint32_t ry = py + r * 8;
                if (ry + 8 <= dst_plane.height) {
                    left[r] = simd::calc_average8_u8(dst_plane.row(ry) + (px - 8), dst_plane.pitch);
                } else if (off_q3 != nullptr && r >= 2) {
                    // Partial bottom superblock: average off-screen Q3 rightmost 8 columns from left inter SB.
                    left[r] = simd::calc_average8_u8(off_q3 + static_cast<size_t>(r - 2) * 8u * 16u + 8u, 16u);
                } else {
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

void gather_chroma_intra_dc_preds(const Plane& dst_plane,
                                  const std::vector<uint16_t>& info_grid,
                                  uint32_t c_blocks_w,
                                  uint32_t sb_x, uint32_t sb_y,
                                  bool is_slice_top,
                                  const uint8_t* off_q23,
                                  int32_t left[2], int32_t up[2], int32_t& up_left) noexcept {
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
                // Partial bottom superblock: average off-screen Q3 8x8 (at +8, pitch 16) from left inter SB.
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
            up[0] = simd::calc_average8_u8(dst_plane.row(py - 8) + px,     dst_plane.pitch);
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

void dec_dct_luma(Plane& dst, std::vector<uint16_t>& info_grid, uint32_t blocks_w,
                  uint32_t sb_x, uint32_t sb_y, bool is_slice_top,
                  const uint8_t* off_q3,
                  BitReader& br, uint32_t packet_flags, uint8_t q, uint32_t& ctrl_pred) noexcept {
    uint32_t ctrl = dec_4_control(br, ctrl_pred, packet_flags);
    ctrl_pred = ctrl;

    int32_t dcs[16];
    (void)bit_decode_dcs<16>(dcs, q, br);

    int32_t left[4]{}, up[4]{}, up_left = 0;
    gather_luma_intra_dc_preds(dst, info_grid, blocks_w, sb_x, sb_y, is_slice_top, off_q3, left, up, up_left);
    predict_intra_dcs16(dcs, left, up, up_left, sb_x > 0, !is_slice_top);

    uint16_t info[16];
    const uint32_t px = sb_x * 32;
    const uint32_t py = sb_y * 32;

    for (int qi = 0; qi < 4; ++qi) {
        alignas(16) int16_t blocks[4][64];
        const uint32_t packed_nz = dec_coeffs(ctrl, blocks, br, q, detail::kBink2IntraLumaScaleT,
                                              &dcs[qi * 4], &info[qi * 4], 0x8000u);
        ctrl >>= 4;

        const uint32_t qx = px + 16u * (qi & 1);
        const uint32_t qy = py + 16u * (qi >> 1);
        if (dst.buffer != nullptr && qy + 16 <= dst.height) {
            alignas(16) int16_t spatial[16 * 16];
            for (int b = 0; b < 4; ++b) {
                const int last_nz = static_cast<int>((packed_nz >> (8 * b)) & 0xFFu);
                int16_t* bdst = spatial + (b >> 1) * 8 * 16 + (b & 1) * 8;
                simd::int_idct(blocks[b], bdst, 16, last_nz);
            }
            simd::pack_s16_16x8_to_u8(spatial,          16, dst.row(qy)     + qx, dst.pitch);
            simd::pack_s16_16x8_to_u8(spatial + 8 * 16, 16, dst.row(qy + 8) + qx, dst.pitch);
        }
    }

    store_sb_info_luma(info_grid, blocks_w, sb_x, sb_y, info);
}

void dec_dct_chroma(Plane& dst, std::vector<uint16_t>& info_grid, uint32_t c_blocks_w,
                    uint32_t sb_x, uint32_t sb_y, bool is_slice_top,
                    const uint8_t* off_q23,
                    BitReader& br, uint8_t q, uint32_t& ctrl_pred) noexcept {
    const uint32_t ctrl = dec_1_control(br, ctrl_pred);
    ctrl_pred = ctrl;

    int32_t dcs[4];
    (void)bit_decode_dcs<4>(dcs, q, br);

    int32_t left[2]{}, up[2]{}, up_left = 0;
    gather_chroma_intra_dc_preds(dst, info_grid, c_blocks_w, sb_x, sb_y, is_slice_top, off_q23, left, up, up_left);
    predict_intra_dcs4(dcs, left, up, up_left, sb_x > 0, !is_slice_top);

    alignas(16) int16_t blocks[4][64];
    uint16_t info[4];
    const uint32_t packed_nz = dec_coeffs(ctrl, blocks, br, q, detail::kBink2IntraChromaScaleT,
                                          dcs, info, 0x8000u);

    const uint32_t px = sb_x * 16;
    const uint32_t py = sb_y * 16;
    if (dst.buffer != nullptr) {
        alignas(16) int16_t spatial[16 * 16];
        for (int b = 0; b < 4; ++b) {
            const int last_nz = static_cast<int>((packed_nz >> (8 * b)) & 0xFFu);
            int16_t* bdst = spatial + (b >> 1) * 8 * 16 + (b & 1) * 8;
            simd::int_idct(blocks[b], bdst, 16, last_nz);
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

void mocomp_luma_sb(Plane& dst, const Plane& prev, uint32_t sb_x, uint32_t sb_y,
                    const AbsMVs& abs_mv, uint8_t* off_q3) noexcept {
    if (dst.buffer == nullptr || prev.buffer == nullptr) return;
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

void mocomp_chroma_sb(Plane& dst, const Plane& prev, uint32_t sb_x, uint32_t sb_y,
                      const AbsMVs& abs_mv, uint8_t* off_q23) noexcept {
    if (dst.buffer == nullptr || prev.buffer == nullptr) return;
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

void dec_mdct_luma(Plane& dst, const Plane& prev,
                   uint32_t sb_x, uint32_t sb_y,
                   BitReader& br, uint32_t packet_flags,
                   const AbsMVs& abs_mv, uint8_t q, uint32_t& ctrl_pred,
                   uint8_t* off_q3) noexcept {
    uint32_t ctrl = dec_4_control(br, ctrl_pred, packet_flags);
    ctrl_pred = ctrl;

    int32_t dcs[16];
    const int32_t dc_lim = (packet_flags & 0x40000u) ? 2047 : 1023;
    if (bit_decode_dcs<16>(dcs, q, br)) {
        predict_inter_dcs16(dcs, dc_lim);
    }

    alignas(16) int16_t residual[32 * 32];
    uint16_t inter_info[16];
    for (int qi = 0; qi < 4; ++qi) {
        alignas(16) int16_t blocks[4][64];
        const uint32_t packed_nz = dec_coeffs(ctrl, blocks, br, q, detail::kBink2InterScaleT,
                                              &dcs[qi * 4], &inter_info[qi * 4], 0u);
        ctrl >>= 4;

        const int qx = 16 * (qi & 1);
        const int qy = 16 * (qi >> 1);
        for (int b = 0; b < 4; ++b) {
            const int last_nz = static_cast<int>((packed_nz >> (8 * b)) & 0xFFu);
            int16_t* bdst = residual + (qy + (b >> 1) * 8) * 32 + (qx + (b & 1) * 8);
            simd::int_idct(blocks[b], bdst, 32, last_nz);
        }
    }

    // Pre-Bink 2.5 signed-16 internal residual blur before adding motion compensation.
    if ((packet_flags & 0x40000u) == 0) {
        if ((packet_flags & 0x4000u) == 0) {
            for (int r = 0; r < 4; ++r) {
                for (int c = 1; c < 4; ++c) {
                    simd::mublock16_s16_v_scalar(
                        residual + r * 8 * 32 + c * 8, 32,
                        inter_info[dc16_idx(r, c - 1)], inter_info[dc16_idx(r, c)]);
                }
            }
        }
        if ((packet_flags & 0x8000u) == 0) {
            for (int r = 1; r < 4; ++r) {
                for (int c = 0; c < 4; ++c) {
                    simd::mublock16_s16_h_scalar(
                        residual + r * 8 * 32 + c * 8, 32,
                        inter_info[dc16_idx(r - 1, c)], inter_info[dc16_idx(r, c)]);
                }
            }
        }
    }

    if (dst.buffer == nullptr || prev.buffer == nullptr) return;
    const uint32_t px = sb_x * 32;
    const uint32_t py = sb_y * 32;
    for (int qi = 0; qi < 4; ++qi) {
        const uint32_t qx = px + 16u * (qi & 1);
        const uint32_t qy = py + 16u * (qi >> 1);
        const int32_t ax = abs_mv.q[qi][0];
        const int32_t ay = abs_mv.q[qi][1];
        const uint8_t* src = prev.row(static_cast<uint32_t>(ay >> 1)) + (ax >> 1);
        const int16_t* rptr = residual + (qi >> 1) * 16 * 32 + (qi & 1) * 16;
        if (qy + 16 <= dst.height) {
            simd::muratori_16x16(src, prev.pitch, dst.row(qy) + qx, dst.pitch, ax & 1, ay & 1);
            simd::pack_s16_16x8_add_u8(rptr,          32, dst.row(qy)     + qx, dst.pitch);
            simd::pack_s16_16x8_add_u8(rptr + 8 * 32, 32, dst.row(qy + 8) + qx, dst.pitch);
        } else if (qi == 3 && off_q3 != nullptr) {
            simd::muratori_16x16(src, prev.pitch, off_q3, 16u, ax & 1, ay & 1);
            simd::pack_s16_16x8_add_u8(rptr,          32, off_q3,          16u);
            simd::pack_s16_16x8_add_u8(rptr + 8 * 32, 32, off_q3 + 8 * 16, 16u);
        }
    }
}

void dec_mdct_chroma(Plane& dst, const Plane& prev,
                     uint32_t sb_x, uint32_t sb_y,
                     BitReader& br, uint32_t packet_flags,
                     const AbsMVs& abs_mv, uint8_t q, uint32_t& ctrl_pred,
                     uint8_t* off_q23) noexcept {
    const uint32_t ctrl = dec_1_control(br, ctrl_pred);
    ctrl_pred = ctrl;

    int32_t dcs[4];
    const int32_t dc_lim = (packet_flags & 0x40000u) ? 2047 : 1023;
    if (bit_decode_dcs<4>(dcs, q, br)) {
        predict_inter_dcs4(dcs, dc_lim);
    }

    alignas(16) int16_t blocks[4][64];
    uint16_t inter_info[4];
    const uint32_t packed_nz = dec_coeffs(ctrl, blocks, br, q, detail::kBink2InterScaleT,
                                          dcs, inter_info, 0u);

    alignas(16) int16_t residual[16 * 16];
    for (int b = 0; b < 4; ++b) {
        const int last_nz = static_cast<int>((packed_nz >> (8 * b)) & 0xFFu);
        int16_t* bdst = residual + (b >> 1) * 8 * 16 + (b & 1) * 8;
        simd::int_idct(blocks[b], bdst, 16, last_nz);
    }

    // Pre-Bink 2.5 signed-16 residual blur on chroma internal 8x8 seams.
    if ((packet_flags & 0x40000u) == 0) {
        if ((packet_flags & 0x4000u) == 0) {
            simd::mublock16_s16_v_scalar(residual + 0 * 16 + 8, 16, inter_info[0], inter_info[1]);
            simd::mublock16_s16_v_scalar(residual + 8 * 16 + 8, 16, inter_info[2], inter_info[3]);
        }
        if ((packet_flags & 0x8000u) == 0) {
            simd::mublock16_s16_h_scalar(residual + 8 * 16 + 0, 16, inter_info[0], inter_info[2]);
            simd::mublock16_s16_h_scalar(residual + 8 * 16 + 8, 16, inter_info[1], inter_info[3]);
        }
    }

    if (dst.buffer == nullptr || prev.buffer == nullptr) return;
    mocomp_chroma_sb(dst, prev, sb_x, sb_y, abs_mv, off_q23);
    const uint32_t px = sb_x * 16;
    const uint32_t py = sb_y * 16;
    if (py + 8 <= dst.height) {
        simd::pack_s16_16x8_add_u8(residual, 16, dst.row(py) + px, dst.pitch);
    }
    if (py + 16 <= dst.height) {
        simd::pack_s16_16x8_add_u8(residual + 8 * 16, 16, dst.row(py + 8) + px, dst.pitch);
    } else if (off_q23 != nullptr) {
        simd::pack_s16_16x8_add_u8(residual + 8 * 16, 16, off_q23, 16u);
    }
}

void copy_sb_plane(Plane& dst, const Plane& prev, uint32_t px, uint32_t py,
                   uint32_t w, uint32_t h, uint8_t* off_scratch) noexcept {
    if (dst.buffer == nullptr || prev.buffer == nullptr) return;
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

// ============================================================================
// Post-Decode Deblocking Passes (Pass 1 new_dc_blur, Pass 2 UandD, Pass 3 LtoR)
// ============================================================================

void run_dc_blur_rows(Plane& plane, const std::vector<uint16_t>& info_grid,
                      uint32_t blocks_w, uint32_t visible_blocks_h, uint32_t padded_blocks_h,
                      uint32_t by_begin, uint32_t by_end, int16_t thresh) noexcept {
    if (plane.buffer == nullptr) return;
    by_end = std::min(by_end, visible_blocks_h);
    for (uint32_t by = by_begin; by < by_end; ++by) {
        const uint32_t by_up = (by == 0) ? 0u : (by - 1u);
        // CRITICAL 720p EDGE CASE: if padded_blocks_h > visible_blocks_h, the bottom visible row
        // uses decoded off-screen row `by + 1` instead of clamping to `by`!
        const uint32_t by_dn = (by + 1u < padded_blocks_h) ? (by + 1u) : by;
        for (uint32_t bx = 0; bx < blocks_w; ++bx) {
            const uint16_t center = info_grid[by * blocks_w + bx];
            if ((center & 0xE000u) != 0xE000u) continue;
            uint16_t g[3][3];
            const uint32_t rows[3] = {by_up, by, by_dn};
            for (int rr = 0; rr < 3; ++rr) {
                g[rr][0] = (bx > 0)            ? info_grid[rows[rr] * blocks_w + (bx - 1)] : 0u;
                g[rr][1] =                       info_grid[rows[rr] * blocks_w + bx];
                g[rr][2] = (bx + 1 < blocks_w) ? info_grid[rows[rr] * blocks_w + (bx + 1)] : 0u;
            }
            simd::new_dc_blur_scalar(plane.row(by * 8) + bx * 8, plane.pitch, g, thresh);
        }
    }
}

[[nodiscard]] inline uint8_t compute_seam_mask(uint16_t info_a, uint16_t info_b,
                                               bool on_mv_boundary,
                                               const Bink2DecodeContext::MV& mv_a,
                                               const Bink2DecodeContext::MV& mv_b) noexcept {
    if (((info_a | info_b) & 0x8000u) != 0) {
        const uint8_t idx = static_cast<uint8_t>(((info_a >> 13) & 3u) | (((info_b >> 13) & 3u) << 2));
        return (idx == 15) ? 0u : idx;
    }
    if (on_mv_boundary) {
        if (std::abs(mv_a.x - mv_b.x) >= 2 || std::abs(mv_a.y - mv_b.y) >= 2) {
            return 10u; // [m0=1, m1=1, m2=1, m3=1]
        }
    }
    return 0u;
}

void run_uandd_rows(const Bink2DecodeContext& ctx, Plane& plane,
                    const std::vector<uint16_t>& info_grid,
                    uint32_t blocks_w, uint32_t visible_blocks_h,
                    uint32_t by_begin, uint32_t by_end, bool is_chroma) noexcept {
    if (plane.buffer == nullptr || (ctx.packet_flags & 0x4000u) != 0) return;
    by_end = std::min(by_end, visible_blocks_h);
    const uint32_t mv_cols = ctx.sb_cols * 2;
    for (uint32_t by = by_begin; by < by_end; ++by) {
        const uint32_t qy = is_chroma ? by : (by >> 1);
        for (uint32_t bx = 1; bx < blocks_w; ++bx) {
            const uint32_t mask_bit = is_chroma ? (2u * bx - 1u) : (bx - 1u);
            if (get_bit(ctx.ud_mask, mask_bit)) continue;
            const uint16_t info_a = info_grid[by * blocks_w + (bx - 1)];
            const uint16_t info_b = info_grid[by * blocks_w + bx];
            const bool on_mv_bnd = is_chroma || ((bx & 1u) == 0);
            Bink2DecodeContext::MV mva{}, mvb{};
            if (on_mv_bnd) {
                const uint32_t qx_b = is_chroma ? bx : (bx >> 1);
                mva = ctx.mvs[qy * mv_cols + (qx_b - 1)];
                mvb = ctx.mvs[qy * mv_cols + qx_b];
            }
            const uint8_t mask_id = compute_seam_mask(info_a, info_b, on_mv_bnd, mva, mvb);
            if (mask_id != 0) {
                simd::mublock_uandd_scalar(plane.row(by * 8) + bx * 8, plane.pitch, mask_id);
            }
        }
    }
}

void run_ltor_seams(const Bink2DecodeContext& ctx, Plane& plane,
                    const std::vector<uint16_t>& info_grid,
                    uint32_t blocks_w, uint32_t visible_blocks_h,
                    uint32_t by_begin, uint32_t by_end, bool is_chroma) noexcept {
    if (plane.buffer == nullptr || (ctx.packet_flags & 0x8000u) != 0) return;
    by_begin = std::max<uint32_t>(by_begin, 1u);
    by_end = std::min(by_end, visible_blocks_h);
    const uint32_t mv_cols = ctx.sb_cols * 2;
    for (uint32_t by = by_begin; by < by_end; ++by) {
        const uint32_t mask_bit = is_chroma ? (2u * by - 1u) : (by - 1u);
        if (get_bit(ctx.lr_mask, mask_bit)) continue;
        const bool on_mv_bnd = is_chroma || ((by & 1u) == 0);
        const uint32_t qy_b = is_chroma ? by : (by >> 1);
        for (uint32_t bx = 0; bx < blocks_w; ++bx) {
            const uint16_t info_a = info_grid[(by - 1) * blocks_w + bx];
            const uint16_t info_b = info_grid[by * blocks_w + bx];
            Bink2DecodeContext::MV mva{}, mvb{};
            if (on_mv_bnd) {
                const uint32_t qx = is_chroma ? bx : (bx >> 1);
                mva = ctx.mvs[(qy_b - 1) * mv_cols + qx];
                mvb = ctx.mvs[qy_b * mv_cols + qx];
            }
            const uint8_t mask_id = compute_seam_mask(info_a, info_b, on_mv_bnd, mva, mvb);
            if (mask_id != 0) {
                simd::mublock_ltor_scalar(plane.row(by * 8) + bx * 8, plane.pitch, mask_id);
            }
        }
    }
}

void deblock_luma_range(const Bink2DecodeContext& ctx, FramePlaneSet& dst,
                        uint32_t by_begin, uint32_t by_end,
                        uint32_t ltor_begin, uint32_t ltor_end) noexcept {
    const int16_t thresh = static_cast<int16_t>(8u * (ctx.packet_flags & 0xFFu));
    const uint32_t vis_h = ctx.height >> 3;
    const uint32_t vis_ch = ctx.height >> 4;
    const uint32_t c_begin = by_begin >> 1;
    const uint32_t c_end   = by_end >> 1;
    const uint32_t cl_begin = ltor_begin >> 1;
    const uint32_t cl_end   = ltor_end >> 1;

    // Pass 1: new_dc_blur on ALL planes (Y, Cr, Cb, A if !constant, H if present).
    run_dc_blur_rows(dst.y,  ctx.info_y,  ctx.blocks_w,   vis_h,  ctx.blocks_h_pad,   by_begin, by_end, thresh);
    run_dc_blur_rows(dst.cr, ctx.info_cr, ctx.c_blocks_w, vis_ch, ctx.c_blocks_h_pad, c_begin,  c_end,  thresh);
    run_dc_blur_rows(dst.cb, ctx.info_cb, ctx.c_blocks_w, vis_ch, ctx.c_blocks_h_pad, c_begin,  c_end,  thresh);
    if (ctx.has_alpha && !ctx.constant_alpha) {
        run_dc_blur_rows(dst.alpha, ctx.info_a, ctx.blocks_w, vis_h, ctx.blocks_h_pad, by_begin, by_end, thresh);
    }
    if (ctx.has_hdr) {
        run_dc_blur_rows(dst.hdr, ctx.info_h, ctx.blocks_w, vis_h, ctx.blocks_h_pad, by_begin, by_end, thresh);
    }

    // Pass 2 (UandD) & Pass 3 (LtoR): Y, Cr, Cb ONLY!
    run_uandd_rows(ctx, dst.y,  ctx.info_y,  ctx.blocks_w,   vis_h,  by_begin, by_end, false);
    run_uandd_rows(ctx, dst.cr, ctx.info_cr, ctx.c_blocks_w, vis_ch, c_begin,  c_end,  true);
    run_uandd_rows(ctx, dst.cb, ctx.info_cb, ctx.c_blocks_w, vis_ch, c_begin,  c_end,  true);

    run_ltor_seams(ctx, dst.y,  ctx.info_y,  ctx.blocks_w,   vis_h,  ltor_begin, ltor_end, false);
    run_ltor_seams(ctx, dst.cr, ctx.info_cr, ctx.c_blocks_w, vis_ch, cl_begin,   cl_end,   true);
    run_ltor_seams(ctx, dst.cb, ctx.info_cb, ctx.c_blocks_w, vis_ch, cl_begin,   cl_end,   true);
}

// ============================================================================
// GPU Coefficient Writer (`gpu_dec_coeffs`)
// ============================================================================

struct GpuPlaneCursor {
    uint16_t* dc_base{nullptr};
    uint8_t*  ac_base{nullptr};
    uint8_t*  ac_cur{nullptr};
    uint32_t* ac_offsets{nullptr};
};

void gpu_dec_coeffs(GpuPlaneCursor& cur, uint32_t sb_idx,
                    uint32_t control, uint32_t num_blocks,
                    BitReader& br, uint8_t q,
                    const std::array<std::array<uint16_t, 64>, 4>& scaleT,
                    const int32_t* dcs, uint16_t intra_flag) noexcept {
    uint16_t* dc_out = cur.dc_base ? (cur.dc_base + static_cast<size_t>(sb_idx) * num_blocks) : nullptr;
    if (dc_out != nullptr) {
        for (uint32_t b = 0; b < num_blocks; ++b) {
            dc_out[b] = static_cast<uint16_t>(intra_flag | (static_cast<uint16_t>(dcs[b]) & 0x1FFFu) | 0x6000u);
        }
    }

    const uint32_t block_mask = control & ((1u << num_blocks) - 1u);
    if (cur.ac_offsets != nullptr && cur.ac_base != nullptr) {
        cur.ac_offsets[sb_idx] = static_cast<uint32_t>(cur.ac_cur - cur.ac_base) >> 2;
        std::memcpy(cur.ac_cur, &block_mask, sizeof(uint32_t));
        cur.ac_cur += sizeof(uint32_t);
    }

    if (block_mask == 0) return;

    const bool use_skips2 = (control & 0xFFFF0000u) != 0;
    const uint32_t q_lo = q & 3u;
    const uint32_t q_sh = q >> 2;
    const auto& sc = scaleT[q_lo];

    const uint32_t active_count = static_cast<uint32_t>(std::popcount(block_mask));
    uint64_t* mask_ptr = cur.ac_cur ? reinterpret_cast<uint64_t*>(cur.ac_cur) : nullptr;
    int16_t* coeff_ptr = cur.ac_cur ? reinterpret_cast<int16_t*>(cur.ac_cur + active_count * sizeof(uint64_t)) : nullptr;

    uint32_t rem_mask = block_mask;
    while (rem_mask != 0) {
        const uint32_t b = static_cast<uint32_t>(std::countr_zero(rem_mask));
        rem_mask &= (rem_mask - 1u);

        uint64_t coeff_mask = 0;
        uint32_t nz = 0;
        int zig = 1;
        int run_rem = 0;
        while (zig < 64) {
            if (--run_rem <= 0) {
                const uint8_t entry = use_skips2
                    ? detail::kBink2CoeffSkips2[br.peek_bits(8) & 0xFFu]
                    : detail::kBink2CoeffSkips1[br.peek_bits(9) & 0x1FFu];
                br.skip_bits(entry & 0xFu);
                const uint32_t sym = entry >> 4;
                run_rem = (sym == 13) ? 7 : 0;
                uint32_t skip = detail::kBink2SkipLut[sym];
                if (sym == 11) skip = br.read_bits(6);
                zig += static_cast<int>(skip);
                if (zig >= 64) break;
            }
            const uint32_t peek = br.peek_bits(11) & 0x7FFu;
            const uint32_t k = static_cast<uint32_t>(std::countr_zero(~peek));
            if (k < 11) {
                br.skip_bits(k + 1u);
            } else {
                br.skip_bits(11u);
                while (!br.eof() && br.read_bit() != 0) {}
            }
            uint32_t mag = k + 1u;
            if (mag >= 4u) {
                const uint32_t nb = mag - 3u;
                mag = br.read_bits(nb) + (1u << nb) + 2u;
            }
            const int32_t slevel = br.read_bit() ? -static_cast<int32_t>(mag) : static_cast<int32_t>(mag);
            const uint8_t pos = detail::kBink2ZigzagScanTransposed[zig];
            const int32_t prod = static_cast<int32_t>(sc[pos]) * slevel;
            const int16_t coeff = static_cast<int16_t>(((prod << q_sh) + 64) >> 7);
            coeff_mask |= (1ull << zig);
            if (coeff_ptr != nullptr) *coeff_ptr++ = coeff;
            ++nz;
            ++zig;
        }

        if (dc_out != nullptr) {
            const uint16_t sparsity = static_cast<uint16_t>(((nz == 0) + (nz < 4) + (nz < 8)) << 13);
            dc_out[b] = static_cast<uint16_t>(intra_flag | (static_cast<uint16_t>(dcs[b]) & 0x1FFFu) | sparsity);
        }
        if (mask_ptr != nullptr) {
            std::memcpy(mask_ptr, &coeff_mask, sizeof(uint64_t));
            ++mask_ptr;
        }
    }

    if (cur.ac_cur != nullptr && coeff_ptr != nullptr) {
        const size_t end_off = static_cast<size_t>(reinterpret_cast<uint8_t*>(coeff_ptr) - cur.ac_base);
        const size_t aligned = (end_off + 3u) & ~size_t{3};
        // Zero any 2-byte alignment padding for deterministic GPU uploads.
        if (aligned > end_off) {
            std::memset(cur.ac_base + end_off, 0, aligned - end_off);
        }
        cur.ac_cur = cur.ac_base + aligned;
    }
}

} // namespace

// ============================================================================
// Public Bink 2 API Implementation
// ============================================================================

void Bink2DecodeContext::prepare(uint32_t ya_w, uint32_t ya_h, bool alpha, bool hdr) {
    width          = ya_w;
    height         = ya_h;
    sb_cols        = ya_w >> 5;
    sb_rows        = (ya_h + 31u) >> 5;
    blocks_w       = ya_w >> 3;
    blocks_h_pad   = sb_rows * 4u;
    c_blocks_w     = ya_w >> 4;
    c_blocks_h_pad = sb_rows * 2u;
    has_alpha      = alpha;
    has_hdr        = hdr;

    const size_t luma_blocks   = static_cast<size_t>(blocks_w) * blocks_h_pad;
    const size_t chroma_blocks = static_cast<size_t>(c_blocks_w) * c_blocks_h_pad;
    if (info_y.size()  < luma_blocks)   info_y.resize(luma_blocks);
    if (info_cr.size() < chroma_blocks) info_cr.resize(chroma_blocks);
    if (info_cb.size() < chroma_blocks) info_cb.resize(chroma_blocks);
    if (alpha && info_a.size() < luma_blocks) info_a.resize(luma_blocks);
    if (hdr   && info_h.size() < luma_blocks) info_h.resize(luma_blocks);

    const size_t mv_count = static_cast<size_t>(sb_cols * 2u) * (sb_rows * 2u);
    if (mvs.size() < mv_count) mvs.resize(mv_count);
}

void bink2_setup_slices(uint32_t marker, uint32_t open_flags,
                        uint32_t width, uint32_t height, Slices& slices) noexcept {
    slices.slice_inc   = 0;
    slices.slice_pitch = 4u * ((width + 31u) >> 5) + 4u;
    slices.slices.fill(0);

    if (marker == marker::kBink20) {
        const uint32_t mid = ((height + 32u) >> 1) & ~31u;
        slices.slice_count = 2;
        slices.slices[0] = mid;
        if (mid != height) slices.slices[1] = height;
        return;
    }

    const uint32_t ah = (height + 31u) & ~31u;
    if (ah < 128u) {
        slices.slice_count = 1;
        slices.slices[0] = ah;
    } else if (marker == marker::kBink22) {
        slices.slice_count = 2;
        slices.slices[0] = (ah >> 1) & ~31u;
        slices.slices[1] = ah;
    } else {
        static constexpr uint8_t kCount[4] = {2, 3, 4, 8};
        const uint32_t n = kCount[open_flags & 3u];
        slices.slice_count = n;
        slices.slices[0] = ((32u * n + ah - 1u) / n) & ~31u;
        layslice(slices.slices[0], ah, n - 1u, &slices.slices[1]);
    }
}

uint32_t bink2_get_slice_range(Slices& slices, uint32_t num, uint32_t denom) noexcept {
    if (slices.slice_count == 0 || denom == 0) return 0;
    const uint32_t cnt = std::max<uint32_t>(1u, (slices.slice_count * num + denom - 1u) / denom);
    const uint32_t start = std::atomic_ref<uint32_t>(slices.slice_inc).fetch_add(cnt, std::memory_order_acq_rel);
    if (start >= slices.slice_count) return 0;
    const uint32_t actual = std::min(cnt, slices.slice_count - start);
    return (start & 0xFu) | (actual << 4);
}

void bink2_clear_seam(const Slices& slices, std::span<uint8_t> seam_buf) noexcept {
    if (slices.slice_count <= 1 || slices.slice_pitch == 0) return;
    for (uint32_t i = 0; i + 1 < slices.slice_count; ++i) {
        const size_t off = static_cast<size_t>(i) * slices.slice_pitch;
        if (off + sizeof(uint32_t) <= seam_buf.size()) {
            const uint32_t zero = 0;
            std::memcpy(seam_buf.data() + off, &zero, sizeof(uint32_t));
        }
    }
}

Expected<void> bink2_begin_frame(Bink2DecodeContext& ctx,
                                 std::span<const uint8_t> video_packet,
                                 const Slices& slices,
                                 uint32_t ya_w, uint32_t ya_h,
                                 bool has_alpha, bool has_hdr) {
    const uint32_t hdr_dwords = (slices.slice_count > 2u) ? slices.slice_count : 2u;
    if (video_packet.size() < static_cast<size_t>(hdr_dwords) * 4u) {
        return std::unexpected(Error{ErrorCode::CorruptBitstream, "Bink 2 video packet truncated before slice header."});
    }

    uint32_t flags = 0;
    std::memcpy(&flags, video_packet.data(), sizeof(uint32_t));
    if ((flags & 0x2000u) == 0) {
        return std::unexpected(Error{ErrorCode::UnsupportedFeature, "Bink 2.0 (pre-2.2) bitstream missing bit 13 flag."});
    }

    ctx.prepare(ya_w, ya_h, has_alpha, has_hdr);
    ctx.packet_flags   = flags;
    ctx.constant_alpha = (flags & 0x80000u) != 0;

    const uint32_t lr_bits = (ya_h >> 3) > 0 ? ((ya_h >> 3) - 1u) : 0u;
    const uint32_t ud_bits = (ya_w >> 3) > 0 ? ((ya_w >> 3) - 1u) : 0u;
    ctx.lr_mask.assign((lr_bits + 7u) >> 3, 0);
    ctx.ud_mask.assign((ud_bits + 7u) >> 3, 0);

    if ((flags & 0x10000u) != 0) {
        BitReader br(video_packet.subspan(static_cast<size_t>(hdr_dwords) * 4u));
        if ((flags & 0x8000u) == 0 && lr_bits > 0) {
            rle_bit_decode(ctx.lr_mask.data(), 0, br, lr_bits);
        }
        if ((flags & 0x4000u) == 0 && ud_bits > 0) {
            rle_bit_decode(ctx.ud_mask.data(), 0, br, ud_bits);
        }
    }

    return {};
}

Expected<void> bink2_decode_slices(Bink2DecodeContext& ctx,
                                   std::span<const uint8_t> video_packet,
                                   const Slices& slices,
                                   uint32_t first_slice,
                                   uint32_t slice_count,
                                   bool is_keyframe,
                                   bool is_split,
                                   FramePlaneSet& dst,
                                   const FramePlaneSet& prev) {
    if (slice_count == 0 || first_slice >= slices.slice_count) return {};
    const uint32_t last_slice = std::min(first_slice + slice_count, slices.slice_count);
    const uint32_t hdr_dwords = (slices.slice_count > 2u) ? slices.slice_count : 2u;
    const uint32_t flags = ctx.packet_flags;
    const bool new_clamp = (flags & 0x20000u) != 0;

    // Constant alpha fill for the rows belonging to this slice range.
    if (ctx.has_alpha && ctx.constant_alpha && dst.alpha.buffer != nullptr) {
        const uint8_t fill_val = static_cast<uint8_t>(flags >> 24);
        const uint32_t y0 = slice_start_y(slices, first_slice);
        const uint32_t y1 = std::min(slice_end_y(slices, last_slice - 1), dst.alpha.height);
        for (uint32_t y = y0; y < y1; ++y) {
            std::memset(dst.alpha.row(y), fill_val, dst.alpha.width);
        }
    }

    // Per-worker Q and MV double-buffered row state (zero shared mutable state across workers).
    struct QPair { uint8_t intra{16}; uint8_t inter{16}; };
    std::vector<QPair> q_prev(ctx.sb_cols), q_cur(ctx.sb_cols);
    std::vector<SBMV> mv_prev(ctx.sb_cols), mv_cur(ctx.sb_cols);

    // Position BitReader at `first_slice`.
    size_t start_off = 0;
    if (first_slice == 0) {
        start_off = static_cast<size_t>(hdr_dwords) * 4u;
    } else {
        uint32_t off32 = 0;
        std::memcpy(&off32, video_packet.data() + static_cast<size_t>(first_slice) * 4u, sizeof(uint32_t));
        start_off = off32;
    }
    if (start_off > video_packet.size()) {
        return std::unexpected(Error{ErrorCode::CorruptBitstream, "Bink 2 slice offset exceeds packet size."});
    }

    BitReader br(video_packet.subspan(start_off));
    // Slice 0 begins with optional deblock suppression bitmasks (already parsed into ctx, skip past them).
    if (first_slice == 0 && (flags & 0x10000u) != 0) {
        const uint32_t lr_bits = (ctx.height >> 3) > 0 ? ((ctx.height >> 3) - 1u) : 0u;
        const uint32_t ud_bits = (ctx.width  >> 3) > 0 ? ((ctx.width  >> 3) - 1u) : 0u;
        std::vector<uint8_t> tmp;
        if ((flags & 0x8000u) == 0 && lr_bits > 0) {
            tmp.assign((lr_bits + 7u) >> 3, 0);
            rle_bit_decode(tmp.data(), 0, br, lr_bits);
        }
        if ((flags & 0x4000u) == 0 && ud_bits > 0) {
            tmp.assign((ud_bits + 7u) >> 3, 0);
            rle_bit_decode(tmp.data(), 0, br, ud_bits);
        }
    }

    const uint32_t mv_cols = ctx.sb_cols * 2u;

    for (uint32_t s = first_slice; s < last_slice; ++s) {
        if (s > first_slice) {
            // Re-sync to exact slice start offset if provided in header, else align32.
            uint32_t off32 = 0;
            std::memcpy(&off32, video_packet.data() + static_cast<size_t>(s) * 4u, sizeof(uint32_t));
            if (off32 != 0 && off32 <= video_packet.size()) {
                br = BitReader(video_packet.subspan(off32));
            } else {
                br.align32();
            }
        }

        const uint32_t y_start = slice_start_y(slices, s);
        const uint32_t y_end   = slice_end_y(slices, s);
        const uint32_t sb_y0   = y_start >> 5;
        const uint32_t sb_y1   = std::min<uint32_t>((y_end + 31u) >> 5, ctx.sb_rows);

        for (uint32_t sb_y = sb_y0; sb_y < sb_y1; ++sb_y) {
            const bool is_slice_top = (sb_y == sb_y0);

            uint8_t mtf[4] = {2, 3, 1, 0};
            // 10 separate control-mask predictors (5 intra + 5 inter) reset at x == 0.
            uint32_t ctrl_intra[5] = {0, 0, 0, 0, 0};
            uint32_t ctrl_inter[5] = {0, 0, 0, 0, 0};

            // Off-screen bottom-right quadrant scratch buffers for partial bottom superblocks
            // (height % 32 == 16): inter SBs populate these so a following intra SB computes
            // exact off-screen left DC averages matching RAD's stack scratch (v419..v426).
            alignas(16) uint8_t off_y[16 * 16]{};
            alignas(16) uint8_t off_a[16 * 16]{};
            alignas(16) uint8_t off_h[16 * 16]{};
            alignas(16) uint8_t off_cr[8 * 16]{};
            alignas(16) uint8_t off_cb[8 * 16]{};

            for (uint32_t sb_x = 0; sb_x < ctx.sb_cols; ++sb_x) {
                // Q predictor for this SB
                QPair q_pred;
                if (sb_x == 0) {
                    q_pred = is_slice_top ? QPair{16, 16} : q_prev[0];
                } else if (is_slice_top) {
                    q_pred = q_cur[sb_x - 1];
                } else {
                    q_pred.intra = static_cast<uint8_t>(median3(
                        q_cur[sb_x - 1].intra, q_prev[sb_x].intra, q_prev[sb_x - 1].intra));
                    q_pred.inter = static_cast<uint8_t>(median3(
                        q_cur[sb_x - 1].inter, q_prev[sb_x].inter, q_prev[sb_x - 1].inter));
                }
                q_cur[sb_x] = q_pred;

                const uint8_t btype = is_keyframe ? uint8_t{0} : dec_block_type(br, mtf);
                const SBMV* mv_l  = (sb_x > 0) ? &mv_cur[sb_x - 1] : nullptr;
                const SBMV* mv_u  = !is_slice_top ? &mv_prev[sb_x] : nullptr;
                const SBMV* mv_ul = (!is_slice_top && sb_x > 0) ? &mv_prev[sb_x - 1] : nullptr;

                if (btype == 0) {
                    // Type 0: Intra DCT
                    const uint8_t q_i = decode_q(br, q_pred.intra);
                    q_cur[sb_x].intra = q_i;

                    dec_dct_luma(dst.y, ctx.info_y, ctx.blocks_w, sb_x, sb_y, is_slice_top,
                                 off_y, br, flags, q_i, ctrl_intra[0]);
                    dec_dct_chroma(dst.cr, ctx.info_cr, ctx.c_blocks_w, sb_x, sb_y, is_slice_top,
                                   off_cr, br, q_i, ctrl_intra[1]);
                    dec_dct_chroma(dst.cb, ctx.info_cb, ctx.c_blocks_w, sb_x, sb_y, is_slice_top,
                                   off_cb, br, q_i, ctrl_intra[2]);
                    if (ctx.has_alpha && !ctx.constant_alpha) {
                        dec_dct_luma(dst.alpha, ctx.info_a, ctx.blocks_w, sb_x, sb_y, is_slice_top,
                                     off_a, br, flags, q_i, ctrl_intra[3]);
                    }
                    if (ctx.has_hdr) {
                        dec_dct_luma(dst.hdr, ctx.info_h, ctx.blocks_w, sb_x, sb_y, is_slice_top,
                                     off_h, br, flags, q_i, ctrl_intra[4]);
                    }

                    if (!is_keyframe) {
                        predict_mos(mv_cur[sb_x], mv_l, mv_u, mv_ul, is_slice_top, sb_x == 0);
                    } else {
                        mv_cur[sb_x] = SBMV{};
                    }
                } else if (btype == 1) {
                    // Type 1: Skip (Zero-MV Copy)
                    copy_sb_plane(dst.y,  prev.y,  sb_x * 32, sb_y * 32, 32, 32, off_y);
                    copy_sb_plane(dst.cr, prev.cr, sb_x * 16, sb_y * 16, 16, 16, off_cr);
                    copy_sb_plane(dst.cb, prev.cb, sb_x * 16, sb_y * 16, 16, 16, off_cb);
                    if (ctx.has_alpha && !ctx.constant_alpha) {
                        copy_sb_plane(dst.alpha, prev.alpha, sb_x * 32, sb_y * 32, 32, 32, off_a);
                    }
                    if (ctx.has_hdr) {
                        copy_sb_plane(dst.hdr, prev.hdr, sb_x * 32, sb_y * 32, 32, 32, off_h);
                    }
                    mv_cur[sb_x] = SBMV{};
                    zero_sb_info_luma(ctx.info_y, ctx.blocks_w, sb_x, sb_y);
                    zero_sb_info_chroma(ctx.info_cr, ctx.c_blocks_w, sb_x, sb_y);
                    zero_sb_info_chroma(ctx.info_cb, ctx.c_blocks_w, sb_x, sb_y);
                    if (ctx.has_alpha && !ctx.constant_alpha) zero_sb_info_luma(ctx.info_a, ctx.blocks_w, sb_x, sb_y);
                    if (ctx.has_hdr) zero_sb_info_luma(ctx.info_h, ctx.blocks_w, sb_x, sb_y);
                } else if (btype == 2) {
                    // Type 2: Motion-Only Inter
                    decode_mo_coords(br, mv_cur[sb_x], mv_l, mv_u, mv_ul, is_slice_top, sb_x == 0);
                    AbsMVs abs_mv;
                    prepare_mos(mv_cur[sb_x], sb_x * 32, sb_y * 32, ctx.width, ctx.height, new_clamp, abs_mv);
                    mocomp_luma_sb(dst.y, prev.y, sb_x, sb_y, abs_mv, off_y);
                    mocomp_chroma_sb(dst.cr, prev.cr, sb_x, sb_y, abs_mv, off_cr);
                    mocomp_chroma_sb(dst.cb, prev.cb, sb_x, sb_y, abs_mv, off_cb);
                    if (ctx.has_alpha && !ctx.constant_alpha) mocomp_luma_sb(dst.alpha, prev.alpha, sb_x, sb_y, abs_mv, off_a);
                    if (ctx.has_hdr) mocomp_luma_sb(dst.hdr, prev.hdr, sb_x, sb_y, abs_mv, off_h);

                    zero_sb_info_luma(ctx.info_y, ctx.blocks_w, sb_x, sb_y);
                    zero_sb_info_chroma(ctx.info_cr, ctx.c_blocks_w, sb_x, sb_y);
                    zero_sb_info_chroma(ctx.info_cb, ctx.c_blocks_w, sb_x, sb_y);
                    if (ctx.has_alpha && !ctx.constant_alpha) zero_sb_info_luma(ctx.info_a, ctx.blocks_w, sb_x, sb_y);
                    if (ctx.has_hdr) zero_sb_info_luma(ctx.info_h, ctx.blocks_w, sb_x, sb_y);
                } else {
                    // Type 3: Motion + Residual Inter (MDCT)
                    decode_mo_coords(br, mv_cur[sb_x], mv_l, mv_u, mv_ul, is_slice_top, sb_x == 0);
                    AbsMVs abs_mv;
                    prepare_mos(mv_cur[sb_x], sb_x * 32, sb_y * 32, ctx.width, ctx.height, new_clamp, abs_mv);

                    const uint8_t q_m = decode_q(br, q_pred.inter);
                    q_cur[sb_x].inter = q_m;

                    dec_mdct_luma(dst.y, prev.y, sb_x, sb_y, br, flags, abs_mv, q_m, ctrl_inter[0], off_y);
                    if (br.read_bit() != 0) {
                        dec_mdct_chroma(dst.cr, prev.cr, sb_x, sb_y, br, flags, abs_mv, q_m, ctrl_inter[1], off_cr);
                        dec_mdct_chroma(dst.cb, prev.cb, sb_x, sb_y, br, flags, abs_mv, q_m, ctrl_inter[2], off_cb);
                    } else {
                        ctrl_inter[1] = 0;
                        ctrl_inter[2] = 0;
                        mocomp_chroma_sb(dst.cr, prev.cr, sb_x, sb_y, abs_mv, off_cr);
                        mocomp_chroma_sb(dst.cb, prev.cb, sb_x, sb_y, abs_mv, off_cb);
                    }
                    if (ctx.has_alpha && !ctx.constant_alpha) {
                        dec_mdct_luma(dst.alpha, prev.alpha, sb_x, sb_y, br, flags, abs_mv, q_m, ctrl_inter[3], off_a);
                    }
                    if (ctx.has_hdr) {
                        dec_mdct_luma(dst.hdr, prev.hdr, sb_x, sb_y, br, flags, abs_mv, q_m, ctrl_inter[4], off_h);
                    }

                    zero_sb_info_luma(ctx.info_y, ctx.blocks_w, sb_x, sb_y);
                    zero_sb_info_chroma(ctx.info_cr, ctx.c_blocks_w, sb_x, sb_y);
                    zero_sb_info_chroma(ctx.info_cb, ctx.c_blocks_w, sb_x, sb_y);
                    if (ctx.has_alpha && !ctx.constant_alpha) zero_sb_info_luma(ctx.info_a, ctx.blocks_w, sb_x, sb_y);
                    if (ctx.has_hdr) zero_sb_info_luma(ctx.info_h, ctx.blocks_w, sb_x, sb_y);
                }

                // Store this SB's 4 quadrant MVs into the frame-wide MV grid (disjoint per slice).
                const uint32_t qx0 = sb_x * 2u;
                const uint32_t qy0 = sb_y * 2u;
                ctx.mvs[(qy0 + 0) * mv_cols + (qx0 + 0)] = {mv_cur[sb_x].q[0][0], mv_cur[sb_x].q[0][1]};
                ctx.mvs[(qy0 + 0) * mv_cols + (qx0 + 1)] = {mv_cur[sb_x].q[1][0], mv_cur[sb_x].q[1][1]};
                ctx.mvs[(qy0 + 1) * mv_cols + (qx0 + 0)] = {mv_cur[sb_x].q[2][0], mv_cur[sb_x].q[2][1]};
                ctx.mvs[(qy0 + 1) * mv_cols + (qx0 + 1)] = {mv_cur[sb_x].q[3][0], mv_cur[sb_x].q[3][1]};
            }

            std::swap(q_prev, q_cur);
            std::swap(mv_prev, mv_cur);
        }
    }

    // Deblocking:
    const uint32_t vis_h  = ctx.height >> 3;
    const uint32_t vis_ch = ctx.height >> 4;
    if (!is_split) {
        // Full-frame decode: deblock all visible rows at once.
        deblock_luma_range(ctx, dst, 0, vis_h, 1, vis_h);
    } else {
        // Multi-slice parallel decode: deblock strictly interior rows of EACH individual slice `s`
        // so that even if one worker decodes multiple consecutive slices, internal seams are NEVER
        // double-deblocked and EVERY seam band is completed exactly once by `bink2_finish_split`.
        const int16_t thresh = static_cast<int16_t>(8u * (ctx.packet_flags & 0xFFu));
        for (uint32_t s = first_slice; s < last_slice; ++s) {
            const uint32_t s_by0 = slice_start_y(slices, s) >> 3;
            const uint32_t s_by1 = std::min<uint32_t>(slice_end_y(slices, s) >> 3, vis_h);
            if (s_by0 >= s_by1) continue;
            const bool is_first = (s == 0);
            const bool is_last  = (s + 1 == slices.slice_count) || (s_by1 >= vis_h);

            // Luma / Alpha / HDR interior rows (defer {seam - 1, seam} for every internal seam)
            const uint32_t in_y0 = is_first ? 0u : (s_by0 + 1u);
            const uint32_t in_y1 = is_last  ? vis_h : (s_by1 > 1u ? s_by1 - 1u : 0u);
            if (in_y0 < in_y1) {
                run_dc_blur_rows(dst.y, ctx.info_y, ctx.blocks_w, vis_h, ctx.blocks_h_pad, in_y0, in_y1, thresh);
                if (ctx.has_alpha && !ctx.constant_alpha) {
                    run_dc_blur_rows(dst.alpha, ctx.info_a, ctx.blocks_w, vis_h, ctx.blocks_h_pad, in_y0, in_y1, thresh);
                }
                if (ctx.has_hdr) {
                    run_dc_blur_rows(dst.hdr, ctx.info_h, ctx.blocks_w, vis_h, ctx.blocks_h_pad, in_y0, in_y1, thresh);
                }
                run_uandd_rows(ctx, dst.y, ctx.info_y, ctx.blocks_w, vis_h, in_y0, in_y1, false);
            }
            const uint32_t lt_y0 = is_first ? 1u : (s_by0 + 2u);
            const uint32_t lt_y1 = is_last  ? vis_h : (s_by1 > 1u ? s_by1 - 1u : 0u);
            if (lt_y0 < lt_y1) {
                run_ltor_seams(ctx, dst.y, ctx.info_y, ctx.blocks_w, vis_h, lt_y0, lt_y1, false);
            }

            // Chroma interior rows (defer {c_seam - 1, c_seam} for every internal seam)
            const uint32_t s_cy0 = s_by0 >> 1;
            const uint32_t s_cy1 = std::min<uint32_t>(s_by1 >> 1, vis_ch);
            const uint32_t in_c0 = is_first ? 0u : (s_cy0 + 1u);
            const uint32_t in_c1 = is_last  ? vis_ch : (s_cy1 > 1u ? s_cy1 - 1u : 0u);
            if (in_c0 < in_c1) {
                run_dc_blur_rows(dst.cr, ctx.info_cr, ctx.c_blocks_w, vis_ch, ctx.c_blocks_h_pad, in_c0, in_c1, thresh);
                run_dc_blur_rows(dst.cb, ctx.info_cb, ctx.c_blocks_w, vis_ch, ctx.c_blocks_h_pad, in_c0, in_c1, thresh);
                run_uandd_rows(ctx, dst.cr, ctx.info_cr, ctx.c_blocks_w, vis_ch, in_c0, in_c1, true);
                run_uandd_rows(ctx, dst.cb, ctx.info_cb, ctx.c_blocks_w, vis_ch, in_c0, in_c1, true);
            }
            const uint32_t lt_c0 = is_first ? 1u : (s_cy0 + 2u);
            const uint32_t lt_c1 = is_last  ? vis_ch : (s_cy1 > 1u ? s_cy1 - 1u : 0u);
            if (lt_c0 < lt_c1) {
                run_ltor_seams(ctx, dst.cr, ctx.info_cr, ctx.c_blocks_w, vis_ch, lt_c0, lt_c1, true);
                run_ltor_seams(ctx, dst.cb, ctx.info_cb, ctx.c_blocks_w, vis_ch, lt_c0, lt_c1, true);
            }
        }
    }

    return {};
}

void bink2_finish_split(const Bink2DecodeContext& ctx,
                        const Slices& slices,
                        FramePlaneSet& dst) {
    if (slices.slice_count <= 1) return;
    const uint32_t vis_h  = ctx.height >> 3;
    const uint32_t vis_ch = ctx.height >> 4;
    const int16_t thresh  = static_cast<int16_t>(8u * (ctx.packet_flags & 0xFFu));

    // Pass 1 (new_dc_blur) + Pass 2 (UandD) on exact deferred boundary rows across all internal seams:
    //   Luma/Alpha/HDR: [seam_by - 1, seam_by + 1)
    //   Chroma:         [c_seam - 1,  c_seam + 1)
    // All seam bands are strictly disjoint even for 1-SB (32px) slices!
    for (uint32_t s = 0; s + 1 < slices.slice_count; ++s) {
        const uint32_t seam_by = slices.slices[s] >> 3;
        if (seam_by == 0 || seam_by >= vis_h) continue;
        const uint32_t b0 = seam_by - 1u;
        const uint32_t b1 = std::min(seam_by + 1u, vis_h);

        run_dc_blur_rows(dst.y, ctx.info_y, ctx.blocks_w, vis_h, ctx.blocks_h_pad, b0, b1, thresh);
        if (ctx.has_alpha && !ctx.constant_alpha) {
            run_dc_blur_rows(dst.alpha, ctx.info_a, ctx.blocks_w, vis_h, ctx.blocks_h_pad, b0, b1, thresh);
        }
        if (ctx.has_hdr) {
            run_dc_blur_rows(dst.hdr, ctx.info_h, ctx.blocks_w, vis_h, ctx.blocks_h_pad, b0, b1, thresh);
        }
        run_uandd_rows(ctx, dst.y, ctx.info_y, ctx.blocks_w, vis_h, b0, b1, false);

        const uint32_t c_seam = seam_by >> 1;
        if (c_seam > 0 && c_seam < vis_ch) {
            const uint32_t c0 = c_seam - 1u;
            const uint32_t c1 = std::min(c_seam + 1u, vis_ch);
            run_dc_blur_rows(dst.cr, ctx.info_cr, ctx.c_blocks_w, vis_ch, ctx.c_blocks_h_pad, c0, c1, thresh);
            run_dc_blur_rows(dst.cb, ctx.info_cb, ctx.c_blocks_w, vis_ch, ctx.c_blocks_h_pad, c0, c1, thresh);
            run_uandd_rows(ctx, dst.cr, ctx.info_cr, ctx.c_blocks_w, vis_ch, c0, c1, true);
            run_uandd_rows(ctx, dst.cb, ctx.info_cb, ctx.c_blocks_w, vis_ch, c0, c1, true);
        }
    }

    // Pass 3 (LtoR) on exact deferred horizontal seams:
    //   Luma:   [seam_by - 1, seam_by + 2)
    //   Chroma: [c_seam - 1,  c_seam + 2) with monotonic watermark preventing overlap on 1-SB slices.
    uint32_t prev_ly1 = 1u;
    uint32_t prev_cy1 = 1u;
    for (uint32_t s = 0; s + 1 < slices.slice_count; ++s) {
        const uint32_t seam_by = slices.slices[s] >> 3;
        if (seam_by == 0 || seam_by >= vis_h) continue;

        const uint32_t l0 = std::max(seam_by - 1u, prev_ly1);
        const uint32_t l1 = std::min(seam_by + 2u, vis_h);
        if (l0 < l1) {
            run_ltor_seams(ctx, dst.y, ctx.info_y, ctx.blocks_w, vis_h, l0, l1, false);
            prev_ly1 = l1;
        }

        const uint32_t c_seam = seam_by >> 1;
        if (c_seam > 0 && c_seam < vis_ch) {
            const uint32_t cl0 = std::max(c_seam - 1u, prev_cy1);
            const uint32_t cl1 = std::min(c_seam + 2u, vis_ch);
            if (cl0 < cl1) {
                run_ltor_seams(ctx, dst.cr, ctx.info_cr, ctx.c_blocks_w, vis_ch, cl0, cl1, true);
                run_ltor_seams(ctx, dst.cb, ctx.info_cb, ctx.c_blocks_w, vis_ch, cl0, cl1, true);
                prev_cy1 = cl1;
            }
        }
    }
}

Expected<void> bink2_decode_frame(Bink2DecodeContext& ctx,
                                  std::span<const uint8_t> video_packet,
                                  const Slices& slices,
                                  bool is_keyframe,
                                  uint32_t ya_w, uint32_t ya_h,
                                  bool has_alpha, bool has_hdr,
                                  FramePlaneSet& dst,
                                  const FramePlaneSet& prev) {
    auto beg = bink2_begin_frame(ctx, video_packet, slices, ya_w, ya_h, has_alpha, has_hdr);
    if (!beg) return beg;
    return bink2_decode_slices(ctx, video_packet, slices, 0, slices.slice_count,
                               is_keyframe, false, dst, prev);
}

// ============================================================================
// Bink 2 GPU Decode Path (`doplanes_gpu`)
// ============================================================================

Expected<void> bink2_gpu_begin_frame(GPUDataBuffers& gpu,
                                     std::span<const uint8_t> video_packet,
                                     const Slices& slices,
                                     bool /*has_alpha*/, bool /*has_hdr*/) {
    const uint32_t hdr_dwords = (slices.slice_count > 2u) ? slices.slice_count : 2u;
    if (video_packet.size() < static_cast<size_t>(hdr_dwords) * 4u) {
        return std::unexpected(Error{ErrorCode::CorruptBitstream, "Bink 2 GPU packet truncated."});
    }

    uint32_t flags = 0;
    std::memcpy(&flags, video_packet.data(), sizeof(uint32_t));
    if ((flags & 0x2000u) == 0) {
        return std::unexpected(Error{ErrorCode::UnsupportedFeature, "BinkGPU requires Bink 2.2+ bitstream (bit 13)."});
    }

    gpu.scan_order_table = detail::kBink2ZigzagScan.data();
    gpu.dc_threshold     = 8u * (flags & 0xFFu);
    gpu.fill_alpha_value = (flags & 0x80000u) ? (flags >> 24) : 0u;
    gpu.flags = 0;
    if ((flags & 0x4000u)  == 0) gpu.flags |= gpu_flags::kDeblockUD;
    if ((flags & 0x8000u)  == 0) gpu.flags |= gpu_flags::kDeblockLR;
    if ((flags & 0x20000u) != 0) gpu.flags |= gpu_flags::kNewClamp;
    if ((flags & 0x40000u) != 0) gpu.flags |= gpu_flags::kBink25;
    if ((flags & 0x80000u) != 0) gpu.flags |= gpu_flags::kConstantA;

    const bool new_clamp = (flags & 0x20000u) != 0;
    gpu.motion_x_clamp = {
        0,
        static_cast<int32_t>(2u * gpu.buffer_width - 32u),
        new_clamp ? 5 : 4,
        static_cast<int32_t>(2u * gpu.buffer_width - (new_clamp ? 37u : 42u)),
    };
    gpu.motion_y_clamp = {
        0,
        static_cast<int32_t>(2u * gpu.buffer_height - 32u),
        new_clamp ? 5 : 4,
        static_cast<int32_t>(2u * gpu.buffer_height - (new_clamp ? 37u : 42u)),
    };

    const uint32_t sb_rows = (gpu.buffer_height + 31u) >> 5;
    if (gpu.top_flag != nullptr) {
        std::memset(gpu.top_flag, 0, (sb_rows + 7u) >> 3);
        gpu.top_flag[0] |= 1u;
        for (uint32_t i = 0; i < slices.slice_count; ++i) {
            const uint32_t row = slices.slices[i] >> 5;
            if (row < sb_rows) {
                gpu.top_flag[row >> 3] |= static_cast<uint8_t>(1u << (row & 7u));
            }
        }
    }

    const uint32_t lr_bits = (gpu.buffer_height >> 3) > 0 ? ((gpu.buffer_height >> 3) - 1u) : 0u;
    const uint32_t ud_bits = (gpu.buffer_width  >> 3) > 0 ? ((gpu.buffer_width  >> 3) - 1u) : 0u;
    if (gpu.deblock_lr_flag != nullptr) std::memset(gpu.deblock_lr_flag, 0, ((gpu.buffer_height >> 3) + 7u) >> 3);
    if (gpu.deblock_ud_flag != nullptr) std::memset(gpu.deblock_ud_flag, 0, ((gpu.buffer_width  >> 3) + 7u) >> 3);

    if ((flags & 0x10000u) != 0) {
        BitReader br(video_packet.subspan(static_cast<size_t>(hdr_dwords) * 4u));
        if ((flags & 0x8000u) == 0 && lr_bits > 0 && gpu.deblock_lr_flag != nullptr) {
            rle_bit_decode(gpu.deblock_lr_flag, 0, br, lr_bits);
        }
        if ((flags & 0x4000u) == 0 && ud_bits > 0 && gpu.deblock_ud_flag != nullptr) {
            rle_bit_decode(gpu.deblock_ud_flag, 0, br, ud_bits);
        }
    }

    gpu.has_data_been_decoded = 0;
    return {};
}

Expected<void> bink2_gpu_decode_slices(GPUDataBuffers& gpu,
                                       std::span<const uint8_t> video_packet,
                                       const Slices& slices,
                                       uint32_t first_slice,
                                       uint32_t slice_count,
                                       bool is_keyframe,
                                       bool has_alpha, bool has_hdr) {
    if (slice_count == 0 || first_slice >= slices.slice_count) return {};
    const uint32_t last_slice = std::min(first_slice + slice_count, slices.slice_count);
    const uint32_t hdr_dwords = (slices.slice_count > 2u) ? slices.slice_count : 2u;

    uint32_t flags = 0;
    std::memcpy(&flags, video_packet.data(), sizeof(uint32_t));
    const bool constant_alpha = (flags & 0x80000u) != 0;
    const int32_t dc_lim = (flags & 0x40000u) ? 2047 : 1023;

    const uint32_t sb_cols = gpu.buffer_width >> 5;
    const uint32_t sb_rows = (gpu.buffer_height + 31u) >> 5;
    const uint32_t n_sb    = sb_cols * sb_rows;

    size_t start_off = 0;
    if (first_slice == 0) {
        start_off = static_cast<size_t>(hdr_dwords) * 4u;
    } else {
        uint32_t off32 = 0;
        std::memcpy(&off32, video_packet.data() + static_cast<size_t>(first_slice) * 4u, sizeof(uint32_t));
        start_off = off32;
    }
    if (start_off > video_packet.size()) {
        return std::unexpected(Error{ErrorCode::CorruptBitstream, "Bink 2 GPU slice offset out of bounds."});
    }

    BitReader br(video_packet.subspan(start_off));
    if (first_slice == 0 && (flags & 0x10000u) != 0) {
        const uint32_t lr_bits = (gpu.buffer_height >> 3) > 0 ? ((gpu.buffer_height >> 3) - 1u) : 0u;
        const uint32_t ud_bits = (gpu.buffer_width  >> 3) > 0 ? ((gpu.buffer_width  >> 3) - 1u) : 0u;
        std::vector<uint8_t> tmp;
        if ((flags & 0x8000u) == 0 && lr_bits > 0) {
            tmp.assign((lr_bits + 7u) >> 3, 0);
            rle_bit_decode(tmp.data(), 0, br, lr_bits);
        }
        if ((flags & 0x4000u) == 0 && ud_bits > 0) {
            tmp.assign((ud_bits + 7u) >> 3, 0);
            rle_bit_decode(tmp.data(), 0, br, ud_bits);
        }
    }

    struct QPair { uint8_t intra{16}; uint8_t inter{16}; };
    std::vector<QPair> q_prev(sb_cols), q_cur(sb_cols);
    std::vector<SBMV> mv_prev(sb_cols), mv_cur(sb_cols);

    for (uint32_t s = first_slice; s < last_slice; ++s) {
        if (s > first_slice) {
            uint32_t off32 = 0;
            std::memcpy(&off32, video_packet.data() + static_cast<size_t>(s) * 4u, sizeof(uint32_t));
            if (off32 != 0 && off32 <= video_packet.size()) {
                br = BitReader(video_packet.subspan(off32));
            } else {
                br.align32();
            }
        }

        const uint32_t y_start  = slice_start_y(slices, s);
        const uint32_t y_end    = slice_end_y(slices, s);
        const uint32_t sb_y0    = y_start >> 5;
        const uint32_t sb_y1    = std::min<uint32_t>((y_end + 31u) >> 5, sb_rows);
        const uint32_t start_sb = sb_y0 * sb_cols;

        static constexpr uint32_t kAcStride[5] = {2180u, 548u, 548u, 2180u, 2180u};
        GpuPlaneCursor cursors[5];
        for (int p = 0; p < 5; ++p) {
            cursors[p].dc_base = gpu.dc[p];
            cursors[p].ac_base = gpu.ac[p];
            if (gpu.ac[p] != nullptr) {
                cursors[p].ac_offsets = reinterpret_cast<uint32_t*>(gpu.ac[p]);
                cursors[p].ac_cur     = gpu.ac[p] + static_cast<size_t>(4u * n_sb) + static_cast<size_t>(kAcStride[p]) * start_sb;
            }
        }

        for (uint32_t sb_y = sb_y0; sb_y < sb_y1; ++sb_y) {
            const bool is_slice_top = (sb_y == sb_y0);
            uint8_t mtf[4] = {2, 3, 1, 0};
            uint32_t ctrl_intra[5] = {0, 0, 0, 0, 0};
            uint32_t ctrl_inter[5] = {0, 0, 0, 0, 0};

            for (uint32_t sb_x = 0; sb_x < sb_cols; ++sb_x) {
                const uint32_t sb_idx = sb_y * sb_cols + sb_x;

                QPair q_pred;
                if (sb_x == 0) {
                    q_pred = is_slice_top ? QPair{16, 16} : q_prev[0];
                } else if (is_slice_top) {
                    q_pred = q_cur[sb_x - 1];
                } else {
                    q_pred.intra = static_cast<uint8_t>(median3(
                        q_cur[sb_x - 1].intra, q_prev[sb_x].intra, q_prev[sb_x - 1].intra));
                    q_pred.inter = static_cast<uint8_t>(median3(
                        q_cur[sb_x - 1].inter, q_prev[sb_x].inter, q_prev[sb_x - 1].inter));
                }
                q_cur[sb_x] = q_pred;

                const uint8_t btype = is_keyframe ? uint8_t{0} : dec_block_type(br, mtf);
                const SBMV* mv_l  = (sb_x > 0) ? &mv_cur[sb_x - 1] : nullptr;
                const SBMV* mv_u  = !is_slice_top ? &mv_prev[sb_x] : nullptr;
                const SBMV* mv_ul = (!is_slice_top && sb_x > 0) ? &mv_prev[sb_x - 1] : nullptr;

                auto zero_dc_ac = [&](int p, uint32_t nb) {
                    if (cursors[p].dc_base != nullptr) {
                        std::memset(cursors[p].dc_base + static_cast<size_t>(sb_idx) * nb, 0, nb * sizeof(uint16_t));
                    }
                    if (cursors[p].ac_offsets != nullptr) {
                        cursors[p].ac_offsets[sb_idx] = 0;
                    }
                };

                if (btype == 0) {
                    // Intra: GPU stores RAW unpredicted DC deltas!
                    const uint8_t q_i = decode_q(br, q_pred.intra);
                    q_cur[sb_x].intra = q_i;

                    int32_t dcs16[16], dcs4[4];
                    ctrl_intra[0] = dec_4_control(br, ctrl_intra[0], flags);
                    (void)bit_decode_dcs<16>(dcs16, q_i, br);
                    gpu_dec_coeffs(cursors[0], sb_idx, ctrl_intra[0], 16, br, q_i,
                                   detail::kBink2IntraLumaScaleT, dcs16, 0x8000u);

                    ctrl_intra[1] = dec_1_control(br, ctrl_intra[1]);
                    (void)bit_decode_dcs<4>(dcs4, q_i, br);
                    gpu_dec_coeffs(cursors[1], sb_idx, ctrl_intra[1], 4, br, q_i,
                                   detail::kBink2IntraChromaScaleT, dcs4, 0x8000u);

                    ctrl_intra[2] = dec_1_control(br, ctrl_intra[2]);
                    (void)bit_decode_dcs<4>(dcs4, q_i, br);
                    gpu_dec_coeffs(cursors[2], sb_idx, ctrl_intra[2], 4, br, q_i,
                                   detail::kBink2IntraChromaScaleT, dcs4, 0x8000u);

                    if (has_alpha && !constant_alpha) {
                        ctrl_intra[3] = dec_4_control(br, ctrl_intra[3], flags);
                        (void)bit_decode_dcs<16>(dcs16, q_i, br);
                        gpu_dec_coeffs(cursors[3], sb_idx, ctrl_intra[3], 16, br, q_i,
                                       detail::kBink2IntraLumaScaleT, dcs16, 0x8000u);
                    }
                    if (has_hdr) {
                        ctrl_intra[4] = dec_4_control(br, ctrl_intra[4], flags);
                        (void)bit_decode_dcs<16>(dcs16, q_i, br);
                        gpu_dec_coeffs(cursors[4], sb_idx, ctrl_intra[4], 16, br, q_i,
                                       detail::kBink2IntraLumaScaleT, dcs16, 0x8000u);
                    }

                    // Internal predictor row runs predict_mos, while GPU Motion buffer gets {0, 0}.
                    if (!is_keyframe) {
                        predict_mos(mv_cur[sb_x], mv_l, mv_u, mv_ul, is_slice_top, sb_x == 0);
                    } else {
                        mv_cur[sb_x] = SBMV{};
                    }
                    if (gpu.motion != nullptr) {
                        for (int qi = 0; qi < 4; ++qi) gpu.motion[sb_idx * 4 + qi] = {0, 0};
                    }
                } else if (btype == 1) {
                    mv_cur[sb_x] = SBMV{};
                    if (gpu.motion != nullptr) {
                        for (int qi = 0; qi < 4; ++qi) gpu.motion[sb_idx * 4 + qi] = {0, 0};
                    }
                    zero_dc_ac(0, 16);
                    zero_dc_ac(1, 4);
                    zero_dc_ac(2, 4);
                    if (has_alpha && !constant_alpha) zero_dc_ac(3, 16);
                    if (has_hdr) zero_dc_ac(4, 16);
                } else if (btype == 2) {
                    decode_mo_coords(br, mv_cur[sb_x], mv_l, mv_u, mv_ul, is_slice_top, sb_x == 0);
                    if (gpu.motion != nullptr) {
                        for (int qi = 0; qi < 4; ++qi) {
                            gpu.motion[sb_idx * 4 + qi] = {
                                static_cast<int16_t>(mv_cur[sb_x].q[qi][0]),
                                static_cast<int16_t>(mv_cur[sb_x].q[qi][1]),
                            };
                        }
                    }
                    zero_dc_ac(0, 16);
                    zero_dc_ac(1, 4);
                    zero_dc_ac(2, 4);
                    if (has_alpha && !constant_alpha) zero_dc_ac(3, 16);
                    if (has_hdr) zero_dc_ac(4, 16);
                } else {
                    // Type 3: Inter MDCT (DCs ARE predicted & clamped on CPU for GPU!)
                    decode_mo_coords(br, mv_cur[sb_x], mv_l, mv_u, mv_ul, is_slice_top, sb_x == 0);
                    if (gpu.motion != nullptr) {
                        for (int qi = 0; qi < 4; ++qi) {
                            gpu.motion[sb_idx * 4 + qi] = {
                                static_cast<int16_t>(mv_cur[sb_x].q[qi][0]),
                                static_cast<int16_t>(mv_cur[sb_x].q[qi][1]),
                            };
                        }
                    }
                    const uint8_t q_m = decode_q(br, q_pred.inter);
                    q_cur[sb_x].inter = q_m;

                    int32_t dcs16[16], dcs4[4];
                    ctrl_inter[0] = dec_4_control(br, ctrl_inter[0], flags);
                    if (bit_decode_dcs<16>(dcs16, q_m, br)) predict_inter_dcs16(dcs16, dc_lim);
                    gpu_dec_coeffs(cursors[0], sb_idx, ctrl_inter[0], 16, br, q_m,
                                   detail::kBink2InterScaleT, dcs16, 0u);

                    if (br.read_bit() != 0) {
                        ctrl_inter[1] = dec_1_control(br, ctrl_inter[1]);
                        if (bit_decode_dcs<4>(dcs4, q_m, br)) predict_inter_dcs4(dcs4, dc_lim);
                        gpu_dec_coeffs(cursors[1], sb_idx, ctrl_inter[1], 4, br, q_m,
                                       detail::kBink2InterScaleT, dcs4, 0u);

                        ctrl_inter[2] = dec_1_control(br, ctrl_inter[2]);
                        if (bit_decode_dcs<4>(dcs4, q_m, br)) predict_inter_dcs4(dcs4, dc_lim);
                        gpu_dec_coeffs(cursors[2], sb_idx, ctrl_inter[2], 4, br, q_m,
                                       detail::kBink2InterScaleT, dcs4, 0u);
                    } else {
                        ctrl_inter[1] = 0;
                        ctrl_inter[2] = 0;
                        zero_dc_ac(1, 4);
                        zero_dc_ac(2, 4);
                    }

                    if (has_alpha && !constant_alpha) {
                        ctrl_inter[3] = dec_4_control(br, ctrl_inter[3], flags);
                        if (bit_decode_dcs<16>(dcs16, q_m, br)) predict_inter_dcs16(dcs16, dc_lim);
                        gpu_dec_coeffs(cursors[3], sb_idx, ctrl_inter[3], 16, br, q_m,
                                       detail::kBink2InterScaleT, dcs16, 0u);
                    }
                    if (has_hdr) {
                        ctrl_inter[4] = dec_4_control(br, ctrl_inter[4], flags);
                        if (bit_decode_dcs<16>(dcs16, q_m, br)) predict_inter_dcs16(dcs16, dc_lim);
                        gpu_dec_coeffs(cursors[4], sb_idx, ctrl_inter[4], 16, br, q_m,
                                       detail::kBink2InterScaleT, dcs16, 0u);
                    }
                }
            }

            std::swap(q_prev, q_cur);
            std::swap(mv_prev, mv_cur);
        }

        // Populate AcRanges for this slice.
        for (int p = 0; p < 5; ++p) {
            if (gpu.ac_ranges[p] == nullptr) continue;
            if (cursors[p].ac_base == nullptr) {
                gpu.ac_ranges[p][s] = {0, 0};
                continue;
            }
            const uint32_t range_off = (s == 0) ? 0u : (4u * n_sb + kAcStride[p] * start_sb);
            const uint32_t end_off   = static_cast<uint32_t>(cursors[p].ac_cur - cursors[p].ac_base);
            gpu.ac_ranges[p][s] = {range_off, (end_off >= range_off) ? (end_off - range_off) : 0u};
        }
    }

    gpu.has_data_been_decoded = 1;
    return {};
}

} // namespace bink2
