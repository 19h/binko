#include "video/bink2/decoder/entropy.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>

namespace bink2::decoder_detail {

namespace {

// Paeth / LOCO-style gradient DC predictor.
[[nodiscard]] inline int32_t dc_pred(int32_t left, int32_t up, int32_t up_left) noexcept {
    const int32_t lo = std::min({left, up, up_left});
    const int32_t hi = std::max({left, up, up_left});

    return std::clamp(left + up - up_left, lo, hi);
}

// Decodes a signed Exp-Golomb-0 motion-vector delta.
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

void apply_mv_prediction(
    SBMV& cur,
    const SBMV* left,
    const SBMV* up,
    const SBMV* up_left,
    bool is_slice_top,
    bool is_x0,
    bool single_mv,
    const int32_t deltas[2][4]) noexcept {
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
            int32_t q0;
            int32_t q1;
            int32_t q2;
            int32_t q3;

            if (is_slice_top && is_x0) {
                q0 = d0;
                q1 = q0 + d1;
                q2 = q0 + d2;
                q3 = median3(q0, q1, q2) + d3;
            } else if (is_slice_top && !is_x0) {
                // Exact Bink 2 order: Q2 computed before Q1!
                q0 = median3(left->q[1][c], left->q[0][c], left->q[3][c]) + d0;
                q2 = median3(left->q[1][c], q0, left->q[3][c]) + d2;
                q1 = median3(q0, q2, left->q[1][c]) + d1;
                q3 = median3(q0, q1, q2) + d3;
            } else if (!is_slice_top && is_x0) {
                q0 = median3(up->q[2][c], up->q[0][c], up->q[3][c]) + d0;
                q1 = median3(up->q[2][c], q0, up->q[3][c]) + d1;
                q2 = median3(q0, q1, up->q[2][c]) + d2;
                q3 = median3(q0, q1, q2) + d3;
            } else {
                q0 = median3(up->q[2][c], left->q[1][c], up_left->q[3][c]) + d0;
                q1 = median3(up->q[2][c], q0, up->q[3][c]) + d1;
                q2 = median3(left->q[1][c], q0, left->q[3][c]) + d2;
                q3 = median3(q0, q1, q2) + d3;
            }

            cur.q[0][c] = q0;
            cur.q[1][c] = q1;
            cur.q[2][c] = q2;
            cur.q[3][c] = q3;
        }
    }
}

// Clamps an absolute half-pel motion-vector coordinate (both the new and the old clamp).
[[nodiscard]] inline int32_t clamp_abs_mv(int32_t v, int32_t lim_2x, bool new_clamp) noexcept {
    const bool odd = (v & 1) != 0;

    // A plane of 16 pixels has no room for the filter of a half-pel vector. Only
    // damaged files have one there.
    if (odd && lim_2x < 48) {
        return 0;
    }

    if (new_clamp) {
        const int32_t lo = odd ? 5 : 0;
        const int32_t hi = lim_2x - (odd ? 37 : 32);

        return std::clamp(v, lo, hi);
    } else {
        // Unsigned comparison as in the older clamp.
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

}  // namespace

// Intra 16-block DC prediction + clamping to [0, 2047].
void predict_intra_dcs16(
    int32_t dc[16],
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
                if (r == 0 && c == 0) {
                    pred = 1024;
                } else if (r == 0) {
                    pred = dc[dc16_idx(0, c - 1)];
                } else if (c == 0) {
                    pred = dc[dc16_idx(r - 1, 0)];
                } else {
                    pred = dc_pred(
                        dc[dc16_idx(r, c - 1)],
                        dc[dc16_idx(r - 1, c)],
                        dc[dc16_idx(r - 1, c - 1)]);
                }
            } else if (!has_up && has_left) {
                if (r == 0 && c == 0) {
                    pred = left[0];
                } else if (r == 0) {
                    pred = dc[dc16_idx(0, c - 1)];
                } else if (c == 0) {
                    pred = dc_pred(left[r], dc[dc16_idx(r - 1, 0)], left[r - 1]);
                } else {
                    pred = dc_pred(
                        dc[dc16_idx(r, c - 1)],
                        dc[dc16_idx(r - 1, c)],
                        dc[dc16_idx(r - 1, c - 1)]);
                }
            } else if (has_up && !has_left) {
                if (r == 0 && c == 0) {
                    pred = up[0];
                } else if (c == 0) {
                    pred = dc[dc16_idx(r - 1, 0)];
                } else if (r == 0) {
                    pred = dc_pred(dc[dc16_idx(0, c - 1)], up[c], up[c - 1]);
                } else {
                    pred = dc_pred(
                        dc[dc16_idx(r, c - 1)],
                        dc[dc16_idx(r - 1, c)],
                        dc[dc16_idx(r - 1, c - 1)]);
                }
            } else {
                const int32_t L = (c == 0) ? left[r] : dc[dc16_idx(r, c - 1)];
                const int32_t U = (r == 0) ? up[c] : dc[dc16_idx(r - 1, c)];
                const int32_t UL = (r == 0 && c == 0) ? up_left
                    : (r == 0)                        ? up[c - 1]
                    : (c == 0)                        ? left[r - 1]
                                                      : dc[dc16_idx(r - 1, c - 1)];

                pred = dc_pred(L, U, UL);
            }

            dc[idx] = std::clamp(pred + dc[idx], 0, 2047);
        }
    }
}

// Intra 4-block DC prediction + clamping to [0, 2047].
void predict_intra_dcs4(
    int32_t dc[4],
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
                if (r == 0 && c == 0) {
                    pred = 1024;
                } else if (r == 0) {
                    pred = dc[0];
                } else if (c == 0) {
                    pred = dc[0];
                } else {
                    pred = dc_pred(dc[2], dc[1], dc[0]);
                }
            } else if (!has_up && has_left) {
                if (r == 0 && c == 0) {
                    pred = left[0];
                } else if (r == 0) {
                    pred = dc[0];
                } else if (c == 0) {
                    pred = dc_pred(left[1], dc[0], left[0]);
                } else {
                    pred = dc_pred(dc[2], dc[1], dc[0]);
                }
            } else if (has_up && !has_left) {
                if (r == 0 && c == 0) {
                    pred = up[0];
                } else if (c == 0) {
                    pred = dc[0];
                } else if (r == 0) {
                    pred = dc_pred(dc[0], up[1], up[0]);
                } else {
                    pred = dc_pred(dc[2], dc[1], dc[0]);
                }
            } else {
                const int32_t L = (c == 0) ? left[r] : dc[r * 2 + c - 1];
                const int32_t U = (r == 0) ? up[c] : dc[(r - 1) * 2 + c];
                const int32_t UL = (r == 0 && c == 0) ? up_left
                    : (r == 0)                        ? up[c - 1]
                    : (c == 0)                        ? left[r - 1]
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

            if (r == 0 && c == 0) {
                pred = 0;
            } else if (r == 0) {
                pred = dc[dc16_idx(0, c - 1)];
            } else if (c == 0) {
                pred = dc[dc16_idx(r - 1, 0)];
            } else {
                pred = dc_pred(
                    dc[dc16_idx(r, c - 1)],
                    dc[dc16_idx(r - 1, c)],
                    dc[dc16_idx(r - 1, c - 1)]);
            }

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

void decode_mv_deltas(
    BitReader& br,
    SBMV& cur,
    const SBMV* left,
    const SBMV* up,
    const SBMV* up_left,
    bool is_slice_top,
    bool is_x0) noexcept {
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

void predict_mvs(
    SBMV& cur,
    const SBMV* left,
    const SBMV* up,
    const SBMV* up_left,
    bool is_slice_top,
    bool is_x0) noexcept {
    static constexpr int32_t kZero[2][4]{};

    apply_mv_prediction(cur, left, up, up_left, is_slice_top, is_x0, false, kZero);
}

void prepare_mvs(
    const SBMV& rel,
    uint32_t sb_x_px,
    uint32_t sb_y_px,
    uint32_t ya_w,
    uint32_t ya_h,
    bool new_clamp,
    AbsMVs& out) noexcept {
    const int32_t lim_x = static_cast<int32_t>(2u * ya_w);
    const int32_t lim_y = static_cast<int32_t>(2u * ya_h);

    for (int q = 0; q < 4; ++q) {
        const int32_t base_x = static_cast<int32_t>(2u * sb_x_px + 32u * (q & 1));
        const int32_t base_y = static_cast<int32_t>(2u * sb_y_px + 32u * (q >> 1));

        // Predictions use all bits, and drawing only 16.
        out.q[q][0] = clamp_abs_mv(base_x + static_cast<int16_t>(rel.q[q][0]), lim_x, new_clamp);
        out.q[q][1] = clamp_abs_mv(base_y + static_cast<int16_t>(rel.q[q][1]), lim_y, new_clamp);
    }
}

}  // namespace bink2::decoder_detail
