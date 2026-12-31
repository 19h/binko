#pragma once

// High-performance Bink 2 transform, motion compensation, average, and deblocking kernels.
// Provides portable bit-exact scalar implementations AND runtime-dispatched x86-64 SSE2/SSSE3
// implementations with the same results.

#include "bink2/core/cpu_features.hpp"
#include "bink2/core/types.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>

#if BINK2_X86_64_SIMD
#include <emmintrin.h>
#include <tmmintrin.h>
#endif

namespace bink2::simd {

// Diagnostic/test switch: when true, forces scalar paths for bit-exact SIMD cross-validation.
inline std::atomic<bool>& force_scalar_bink2() noexcept {
    static std::atomic<bool> flag{false};

    return flag;
}

// ============================================================================
// Portable Scalar Reference Kernels (100% Bit-Exact)
// ============================================================================

inline void idct1d_scalar(const int16_t x[8], int16_t y[8]) noexcept {
    // Exact wrapping 16-bit signed arithmetic matching SSE2 int_idct.
    auto add16 = [](int16_t a, int16_t b) noexcept -> int16_t {
        return static_cast<int16_t>(static_cast<uint16_t>(a) + static_cast<uint16_t>(b));
    };
    auto sub16 = [](int16_t a, int16_t b) noexcept -> int16_t {
        return static_cast<int16_t>(static_cast<uint16_t>(a) - static_cast<uint16_t>(b));
    };
    auto sra16 = [](int16_t a, int s) noexcept -> int16_t {
        return static_cast<int16_t>(a >> s);
    };

    const int16_t a0 = add16(x[0], x[4]);
    const int16_t a1 = sub16(x[0], x[4]);
    const int16_t b0 = add16(add16(sra16(x[2], 2), x[2]), sra16(x[6], 1));
    const int16_t b1 = sub16(sra16(x[2], 1), add16(sra16(x[6], 2), x[6]));
    const int16_t e0 = add16(a0, b0);
    const int16_t e3 = sub16(a0, b0);
    const int16_t e1 = add16(a1, b1);
    const int16_t e2 = sub16(a1, b1);

    const int16_t c0 = add16(x[3], x[5]);
    const int16_t c1 = sub16(x[3], x[5]);
    const int16_t d0 = add16(c0, x[1]);
    const int16_t d1 = sub16(x[1], c0);
    const int16_t d2 = add16(c1, x[7]);
    const int16_t d3 = sub16(c1, x[7]);

    const int16_t o0 = add16(sub16(add16(sra16(d0, 2), d0), sra16(d0, 4)), sra16(d2, 2));
    const int16_t o3 = sub16(sra16(d0, 2), sub16(add16(sra16(d2, 2), d2), sra16(d2, 4)));
    const int16_t o1 = add16(sub16(sub16(d3, sra16(d3, 2)), sra16(d3, 4)), d1);
    const int16_t o2 = sub16(sub16(sub16(d1, sra16(d1, 2)), sra16(d1, 4)), d3);

    y[0] = add16(e0, o0);
    y[1] = add16(e1, o1);
    y[2] = add16(e2, o2);
    y[3] = add16(e3, o3);
    y[4] = sub16(e3, o3);
    y[5] = sub16(e2, o2);
    y[6] = sub16(e1, o1);
    y[7] = sub16(e0, o0);
}

// Transposed input `in[u * 8 + v]` (horizontal freq u, vertical freq v) ->
// raster output `out[y * stride + x]` with final `>> 6`.
inline void int_idct_scalar(const int16_t in[64], int16_t* out, ptrdiff_t out_stride) noexcept {
    int16_t tmp[8][8];

    for (int v = 0; v < 8; ++v) {
        int16_t col[8];

        for (int u = 0; u < 8; ++u) {
            col[u] = in[u * 8 + v];
        }

        int16_t res[8];
        idct1d_scalar(col, res);

        for (int x = 0; x < 8; ++x) {
            tmp[x][v] = res[x];
        }
    }

    for (int x = 0; x < 8; ++x) {
        int16_t res[8];

        idct1d_scalar(tmp[x], res);

        for (int y = 0; y < 8; ++y) {
            out[y * out_stride + x] = static_cast<int16_t>(res[y] >> 6);
        }
    }
}

// Sparse 4x4 top-left integer IDCT (mathematically bit-identical to int_idct when
// last_nz_zig <= 9).
inline void int_idct_sparse_scalar(
    const int16_t in[64],
    int16_t* out,
    ptrdiff_t out_stride) noexcept {
    auto add16 = [](int16_t a, int16_t b) noexcept -> int16_t {
        return static_cast<int16_t>(static_cast<uint16_t>(a) + static_cast<uint16_t>(b));
    };
    auto sub16 = [](int16_t a, int16_t b) noexcept -> int16_t {
        return static_cast<int16_t>(static_cast<uint16_t>(a) - static_cast<uint16_t>(b));
    };
    auto sra16 = [](int16_t a, int s) noexcept -> int16_t {
        return static_cast<int16_t>(a >> s);
    };

    int16_t tmp[8][4];

    for (int v = 0; v < 4; ++v) {
        const int16_t x0 = in[0 * 8 + v];
        const int16_t x1 = in[1 * 8 + v];
        const int16_t x2 = in[2 * 8 + v];
        const int16_t x3 = in[3 * 8 + v];

        const int16_t b0 = add16(sra16(x2, 2), x2);
        const int16_t b1 = sra16(x2, 1);
        const int16_t e0 = add16(x0, b0);
        const int16_t e3 = sub16(x0, b0);
        const int16_t e1 = add16(x0, b1);
        const int16_t e2 = sub16(x0, b1);

        const int16_t d0 = add16(x3, x1);
        const int16_t d1 = sub16(x1, x3);
        const int16_t d2 = x3;
        const int16_t d3 = x3;

        const int16_t o0 = add16(sub16(add16(sra16(d0, 2), d0), sra16(d0, 4)), sra16(d2, 2));
        const int16_t o3 = sub16(sra16(d0, 2), sub16(add16(sra16(d2, 2), d2), sra16(d2, 4)));
        const int16_t o1 = add16(sub16(sub16(d3, sra16(d3, 2)), sra16(d3, 4)), d1);
        const int16_t o2 = sub16(sub16(sub16(d1, sra16(d1, 2)), sra16(d1, 4)), d3);

        tmp[0][v] = add16(e0, o0);
        tmp[1][v] = add16(e1, o1);
        tmp[2][v] = add16(e2, o2);
        tmp[3][v] = add16(e3, o3);
        tmp[4][v] = sub16(e3, o3);
        tmp[5][v] = sub16(e2, o2);
        tmp[6][v] = sub16(e1, o1);
        tmp[7][v] = sub16(e0, o0);
    }

    for (int x = 0; x < 8; ++x) {
        const int16_t x0 = tmp[x][0];
        const int16_t x1 = tmp[x][1];
        const int16_t x2 = tmp[x][2];
        const int16_t x3 = tmp[x][3];

        const int16_t b0 = add16(sra16(x2, 2), x2);
        const int16_t b1 = sra16(x2, 1);
        const int16_t e0 = add16(x0, b0);
        const int16_t e3 = sub16(x0, b0);
        const int16_t e1 = add16(x0, b1);
        const int16_t e2 = sub16(x0, b1);

        const int16_t d0 = add16(x3, x1);
        const int16_t d1 = sub16(x1, x3);
        const int16_t d2 = x3;
        const int16_t d3 = x3;

        const int16_t o0 = add16(sub16(add16(sra16(d0, 2), d0), sra16(d0, 4)), sra16(d2, 2));
        const int16_t o3 = sub16(sra16(d0, 2), sub16(add16(sra16(d2, 2), d2), sra16(d2, 4)));
        const int16_t o1 = add16(sub16(sub16(d3, sra16(d3, 2)), sra16(d3, 4)), d1);
        const int16_t o2 = sub16(sub16(sub16(d1, sra16(d1, 2)), sra16(d1, 4)), d3);

        out[0 * out_stride + x] = sra16(add16(e0, o0), 6);
        out[1 * out_stride + x] = sra16(add16(e1, o1), 6);
        out[2 * out_stride + x] = sra16(add16(e2, o2), 6);
        out[3 * out_stride + x] = sra16(add16(e3, o3), 6);
        out[4 * out_stride + x] = sra16(sub16(e3, o3), 6);
        out[5 * out_stride + x] = sra16(sub16(e2, o2), 6);
        out[6 * out_stride + x] = sra16(sub16(e1, o1), 6);
        out[7 * out_stride + x] = sra16(sub16(e0, o0), 6);
    }
}

// Muratori 6-tap half-pel filter: [+1, -4, +19, +19, -4, +1] / 32 with intermediate >> 1.
[[nodiscard]] inline int16_t muratori6(
    int16_t p_m2,
    int16_t p_m1,
    int16_t p0,
    int16_t p1,
    int16_t p2,
    int16_t p3) noexcept {
    const int32_t t0 = (static_cast<int32_t>(p_m2) + static_cast<int32_t>(p3)) >> 1;
    const int32_t t1 = (19 * (static_cast<int32_t>(p0) + static_cast<int32_t>(p1))) >> 1;
    const int32_t t2 = 2 * (static_cast<int32_t>(p_m1) + static_cast<int32_t>(p2));

    return static_cast<int16_t>((t0 + t1 - t2 + 8) >> 4);
}

inline void muratori_16x16_scalar(
    const uint8_t* src,
    ptrdiff_t src_pitch,
    uint8_t* dst,
    ptrdiff_t dst_pitch,
    int hx,
    int hy) noexcept {
    if (hx == 0 && hy == 0) {
        for (int r = 0; r < 16; ++r) {
            std::memcpy(dst + r * dst_pitch, src + r * src_pitch, 16);
        }
    } else if (hx == 1 && hy == 0) {
        for (int r = 0; r < 16; ++r) {
            const uint8_t* s = src + r * src_pitch;
            uint8_t* d = dst + r * dst_pitch;

            for (int c = 0; c < 16; ++c) {
                d[c] = clamp_u8(muratori6(s[c - 2], s[c - 1], s[c], s[c + 1], s[c + 2], s[c + 3]));
            }
        }
    } else if (hx == 0 && hy == 1) {
        for (int r = 0; r < 16; ++r) {
            const uint8_t* sm2 = src + (r - 2) * src_pitch;
            const uint8_t* sm1 = src + (r - 1) * src_pitch;
            const uint8_t* s0 = src + (r + 0) * src_pitch;
            const uint8_t* s1 = src + (r + 1) * src_pitch;
            const uint8_t* s2 = src + (r + 2) * src_pitch;
            const uint8_t* s3 = src + (r + 3) * src_pitch;
            uint8_t* d = dst + r * dst_pitch;

            for (int c = 0; c < 16; ++c) {
                d[c] = clamp_u8(muratori6(sm2[c], sm1[c], s0[c], s1[c], s2[c], s3[c]));
            }
        }
    } else {
        // Horizontal pass over 21 rows into unclamped signed int16_t, then a 16-row vertical pass.
        alignas(16) int16_t hbuf[21][16];

        for (int r = 0; r < 21; ++r) {
            const uint8_t* s = src + (r - 2) * src_pitch;

            for (int c = 0; c < 16; ++c) {
                hbuf[r][c] = muratori6(s[c - 2], s[c - 1], s[c], s[c + 1], s[c + 2], s[c + 3]);
            }
        }

        for (int r = 0; r < 16; ++r) {
            uint8_t* d = dst + r * dst_pitch;

            for (int c = 0; c < 16; ++c) {
                d[c] = clamp_u8(muratori6(
                    hbuf[r][c],
                    hbuf[r + 1][c],
                    hbuf[r + 2][c],
                    hbuf[r + 3][c],
                    hbuf[r + 4][c],
                    hbuf[r + 5][c]));
            }
        }
    }
}

// 8x8 quarter-pel bilinear filter for Cr/Cb (all 16 phases).
inline void bilinear_8x8_scalar(
    const uint8_t* src,
    ptrdiff_t src_pitch,
    uint8_t* dst,
    ptrdiff_t dst_pitch,
    int fx,
    int fy) noexcept {
    if (fx == 0 && fy == 0) {
        for (int r = 0; r < 8; ++r) {
            std::memcpy(dst + r * dst_pitch, src + r * src_pitch, 8);
        }

        return;
    }

    const int w00 = (4 - fx) * (4 - fy);
    const int w10 = fx * (4 - fy);
    const int w01 = (4 - fx) * fy;
    const int w11 = fx * fy;

    for (int r = 0; r < 8; ++r) {
        const uint8_t* s0 = src + r * src_pitch;
        const uint8_t* s1 = (fy != 0) ? (src + (r + 1) * src_pitch) : s0;
        uint8_t* d = dst + r * dst_pitch;

        for (int c = 0; c < 8; ++c) {
            const int p00 = s0[c];
            const int p10 = (fx != 0) ? s0[c + 1] : p00;
            const int p01 = s1[c];
            const int p11 = (fx != 0) ? s1[c + 1] : p01;

            d[c] = static_cast<uint8_t>((w00 * p00 + w10 * p10 + w01 * p01 + w11 * p11 + 8) >> 4);
        }
    }
}

// Exact 3-level pavgb vertical average + horizontal sum matching calc_average8_u8.
[[nodiscard]] inline int32_t calc_average8_u8_scalar(const uint8_t* src, ptrdiff_t pitch) noexcept {
    auto pavgb = [](uint8_t a, uint8_t b) noexcept -> uint8_t {
        return static_cast<uint8_t>(
            (static_cast<uint32_t>(a) + static_cast<uint32_t>(b) + 1u) >> 1);
    };

    const uint8_t* r0 = src;
    const uint8_t* r1 = src + pitch;
    const uint8_t* r2 = src + 2 * pitch;
    const uint8_t* r3 = src + 3 * pitch;
    const uint8_t* r4 = src + 4 * pitch;
    const uint8_t* r5 = src + 5 * pitch;
    const uint8_t* r6 = src + 6 * pitch;
    const uint8_t* r7 = src + 7 * pitch;

    int32_t sum = 0;

    for (int c = 0; c < 8; ++c) {
        const uint8_t a01 = pavgb(r0[c], r1[c]);
        const uint8_t a23 = pavgb(r2[c], r3[c]);
        const uint8_t a45 = pavgb(r4[c], r5[c]);
        const uint8_t a67 = pavgb(r6[c], r7[c]);
        const uint8_t a03 = pavgb(a01, a23);
        const uint8_t a47 = pavgb(a45, a67);

        sum += pavgb(a03, a47);
    }

    return sum;
}

// Intra DC-only 2D blur, bit-exact.
inline void dc_blur_scalar(
    uint8_t* dst,
    ptrdiff_t pitch,
    const uint16_t g[3][3],
    int16_t thresh) noexcept {
    const int16_t C_w = static_cast<int16_t>(g[1][1]);
    const int16_t C = static_cast<int16_t>(C_w & 0x1FFF);

    auto filt = [&](uint16_t nbr_w, int16_t fallback) noexcept -> int16_t {
        const int16_t diff =
            static_cast<int16_t>(static_cast<uint16_t>(nbr_w) - static_cast<uint16_t>(C_w));
        const int16_t neg = static_cast<int16_t>(-static_cast<int32_t>(diff));
        const int16_t adiff = (diff >= neg) ? diff : neg;

        return (adiff < thresh) ? static_cast<int16_t>(nbr_w & 0x1FFF) : fallback;
    };

    const int16_t W = filt(g[1][0], C);
    const int16_t E = filt(g[1][2], C);
    const int16_t N = filt(g[0][1], C);
    const int16_t S = filt(g[2][1], C);
    // Rejected diagonals fall back to horizontal cardinal W / E (NOT C!).
    const int16_t NW = filt(g[0][0], W);
    const int16_t NE = filt(g[0][2], E);
    const int16_t SW = filt(g[2][0], W);
    const int16_t SE = filt(g[2][2], E);

    auto mulhi = [](int16_t a, int16_t b) noexcept -> int16_t {
        return static_cast<int16_t>((static_cast<int32_t>(a) * static_cast<int32_t>(b)) >> 16);
    };
    auto blur1d = [&](int16_t l, int16_t c, int16_t r, int16_t bias, int16_t out[8]) noexcept {
        const int16_t b = static_cast<int16_t>(c + bias);
        const int16_t dl = static_cast<int16_t>(l - c);
        const int16_t dr = static_cast<int16_t>(r - c);

        out[0] = static_cast<int16_t>(b + mulhi(0x6800, dl));
        out[1] = static_cast<int16_t>(b + mulhi(0x4800, dl) + (dr >> 7));
        out[2] = static_cast<int16_t>(b + mulhi(0x3000, dl) + (dr >> 5));
        out[3] = static_cast<int16_t>(b + mulhi(0x1C00, dl) + (dr >> 4));
        out[4] = static_cast<int16_t>(b + mulhi(0x1C00, dr) + (dl >> 4));
        out[5] = static_cast<int16_t>(b + mulhi(0x3000, dr) + (dl >> 5));
        out[6] = static_cast<int16_t>(b + mulhi(0x4800, dr) + (dl >> 7));
        out[7] = static_cast<int16_t>(b + mulhi(0x6800, dr));
    };

    int16_t rT[8];
    int16_t rM[8];
    int16_t rB[8];

    blur1d(NW, N, NE, 4, rT);
    blur1d(W, C, E, 4, rM);
    blur1d(SW, S, SE, 4, rB);

    for (int x = 0; x < 8; ++x) {
        int16_t col[8];

        blur1d(rT[x], rM[x], rB[x], 0, col);

        for (int y = 0; y < 8; ++y) {
            dst[y * pitch + x] = clamp_u8(col[y] >> 3);
        }
    }
}

// Vertical 8x8 seam filter (UandD: horizontal 4-pixel tap across column x, for 8 rows).
// `seam` points to pixel `(x, y)` (so pixels touched are `seam[-2], seam[-1], seam[0], seam[1]`).
inline void mublock_uandd_scalar(uint8_t* seam, ptrdiff_t pitch, uint8_t mask_id) noexcept {
    if (mask_id == 0) {
        return;
    }

    const uint8_t lo = mask_id & 3u;
    const uint8_t hi = (mask_id >> 2) & 3u;
    const bool m0 = lo >= 2;
    const bool m1 = lo >= 1;
    const bool m2 = hi >= 1;
    const bool m3 = hi >= 2;

    for (int r = 0; r < 8; ++r) {
        uint8_t* p = seam + r * pitch;
        const int16_t d =
            static_cast<int16_t>(static_cast<int16_t>(p[0]) - static_cast<int16_t>(p[-1]));
        const int16_t d_in = static_cast<int16_t>((d + 2) >> 2);
        const int16_t d_out = static_cast<int16_t>((d + 4) >> 3);

        if (m0) {
            p[-2] = clamp_u8(static_cast<int32_t>(p[-2]) + d_out);
        }
        if (m1) {
            p[-1] = clamp_u8(static_cast<int32_t>(p[-1]) + d_in);
        }
        if (m2) {
            p[0] = clamp_u8(static_cast<int32_t>(p[0]) - d_in);
        }
        if (m3) {
            p[1] = clamp_u8(static_cast<int32_t>(p[1]) - d_out);
        }
    }
}

// Horizontal 8x8 seam filter (LtoR: vertical 4-pixel tap across row y, for 8 columns).
// `seam` points to pixel `(x, y)` (so rows touched are `y-2, y-1, y, y+1`).
inline void mublock_ltor_scalar(uint8_t* seam, ptrdiff_t pitch, uint8_t mask_id) noexcept {
    if (mask_id == 0) {
        return;
    }

    const uint8_t lo = mask_id & 3u;
    const uint8_t hi = (mask_id >> 2) & 3u;
    const bool m0 = lo >= 2;
    const bool m1 = lo >= 1;
    const bool m2 = hi >= 1;
    const bool m3 = hi >= 2;
    uint8_t* r0 = seam - 2 * pitch;
    uint8_t* r1 = seam - 1 * pitch;
    uint8_t* r2 = seam;
    uint8_t* r3 = seam + 1 * pitch;

    for (int c = 0; c < 8; ++c) {
        const int16_t d =
            static_cast<int16_t>(static_cast<int16_t>(r2[c]) - static_cast<int16_t>(r1[c]));
        const int16_t d_in = static_cast<int16_t>((d + 2) >> 2);
        const int16_t d_out = static_cast<int16_t>((d + 4) >> 3);

        if (m0) {
            r0[c] = clamp_u8(static_cast<int32_t>(r0[c]) + d_out);
        }
        if (m1) {
            r1[c] = clamp_u8(static_cast<int32_t>(r1[c]) + d_in);
        }
        if (m2) {
            r2[c] = clamp_u8(static_cast<int32_t>(r2[c]) - d_in);
        }
        if (m3) {
            r3[c] = clamp_u8(static_cast<int32_t>(r3[c]) - d_out);
        }
    }
}

// Pre-Bink 2.5 signed-16 inter residual blur across vertical seam (cols x-2..x+1, 8 rows).
inline void blur16_v_scalar(
    int16_t* seam,
    ptrdiff_t stride,
    uint16_t info_a,
    uint16_t info_b) noexcept {
    const uint32_t spA = (info_a >> 13) & 3u;
    const uint32_t spB = (info_b >> 13) & 3u;

    if ((spA | spB) == 0) {
        return;
    }

    if (spA == 3 && spB == 3) {
        const int32_t dcA = static_cast<int16_t>(info_a << 3) >> 3;
        const int32_t dcB = static_cast<int16_t>(info_b << 3) >> 3;

        if (std::abs(dcA - dcB) <= 32) {
            return;
        }
    }

    const bool m0 = spA >= 2;
    const bool m1 = spA >= 1;
    const bool m2 = spB >= 1;
    const bool m3 = spB >= 2;

    for (int r = 0; r < 8; ++r) {
        int16_t* p = seam + r * stride;
        const int16_t d = static_cast<int16_t>(p[0] - p[-1]);
        const int16_t d_in = static_cast<int16_t>((d + 2) >> 2);
        const int16_t d_out = static_cast<int16_t>((d + 4) >> 3);

        if (m0) {
            p[-2] = static_cast<int16_t>(p[-2] + d_out);
        }
        if (m1) {
            p[-1] = static_cast<int16_t>(p[-1] + d_in);
        }
        if (m2) {
            p[0] = static_cast<int16_t>(p[0] - d_in);
        }
        if (m3) {
            p[1] = static_cast<int16_t>(p[1] - d_out);
        }
    }
}

// Pre-Bink 2.5 signed-16 inter residual blur across horizontal seam (rows y-2..y+1, 8 cols).
inline void blur16_h_scalar(
    int16_t* seam,
    ptrdiff_t stride,
    uint16_t info_a,
    uint16_t info_b) noexcept {
    const uint32_t spA = (info_a >> 13) & 3u;
    const uint32_t spB = (info_b >> 13) & 3u;

    if ((spA | spB) == 0) {
        return;
    }

    if (spA == 3 && spB == 3) {
        const int32_t dcA = static_cast<int16_t>(info_a << 3) >> 3;
        const int32_t dcB = static_cast<int16_t>(info_b << 3) >> 3;

        if (std::abs(dcA - dcB) <= 32) {
            return;
        }
    }

    const bool m0 = spA >= 2;
    const bool m1 = spA >= 1;
    const bool m2 = spB >= 1;
    const bool m3 = spB >= 2;
    int16_t* r0 = seam - 2 * stride;
    int16_t* r1 = seam - 1 * stride;
    int16_t* r2 = seam;
    int16_t* r3 = seam + 1 * stride;

    for (int c = 0; c < 8; ++c) {
        const int16_t d = static_cast<int16_t>(r2[c] - r1[c]);
        const int16_t d_in = static_cast<int16_t>((d + 2) >> 2);
        const int16_t d_out = static_cast<int16_t>((d + 4) >> 3);

        if (m0) {
            r0[c] = static_cast<int16_t>(r0[c] + d_out);
        }
        if (m1) {
            r1[c] = static_cast<int16_t>(r1[c] + d_in);
        }
        if (m2) {
            r2[c] = static_cast<int16_t>(r2[c] - d_in);
        }
        if (m3) {
            r3[c] = static_cast<int16_t>(r3[c] - d_out);
        }
    }
}

// ============================================================================
// x86-64 SSE2 / SSSE3 Accelerated Kernels (Runtime Dispatched)
// ============================================================================

#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))

__attribute__((target("sse2"))) inline void transpose_8x8_epi16_sse2(
    __m128i& r0,
    __m128i& r1,
    __m128i& r2,
    __m128i& r3,
    __m128i& r4,
    __m128i& r5,
    __m128i& r6,
    __m128i& r7) noexcept {
    __m128i t0 = _mm_unpacklo_epi16(r0, r1);
    __m128i t1 = _mm_unpackhi_epi16(r0, r1);
    __m128i t2 = _mm_unpacklo_epi16(r2, r3);
    __m128i t3 = _mm_unpackhi_epi16(r2, r3);
    __m128i t4 = _mm_unpacklo_epi16(r4, r5);
    __m128i t5 = _mm_unpackhi_epi16(r4, r5);
    __m128i t6 = _mm_unpacklo_epi16(r6, r7);
    __m128i t7 = _mm_unpackhi_epi16(r6, r7);

    __m128i u0 = _mm_unpacklo_epi32(t0, t2);
    __m128i u1 = _mm_unpackhi_epi32(t0, t2);
    __m128i u2 = _mm_unpacklo_epi32(t1, t3);
    __m128i u3 = _mm_unpackhi_epi32(t1, t3);
    __m128i u4 = _mm_unpacklo_epi32(t4, t6);
    __m128i u5 = _mm_unpackhi_epi32(t4, t6);
    __m128i u6 = _mm_unpacklo_epi32(t5, t7);
    __m128i u7 = _mm_unpackhi_epi32(t5, t7);

    r0 = _mm_unpacklo_epi64(u0, u4);
    r1 = _mm_unpackhi_epi64(u0, u4);
    r2 = _mm_unpacklo_epi64(u1, u5);
    r3 = _mm_unpackhi_epi64(u1, u5);
    r4 = _mm_unpacklo_epi64(u2, u6);
    r5 = _mm_unpackhi_epi64(u2, u6);
    r6 = _mm_unpacklo_epi64(u3, u7);
    r7 = _mm_unpackhi_epi64(u3, u7);
}

__attribute__((target("sse2"))) inline void idct1d_8vec_sse2(
    __m128i& x0,
    __m128i& x1,
    __m128i& x2,
    __m128i& x3,
    __m128i& x4,
    __m128i& x5,
    __m128i& x6,
    __m128i& x7) noexcept {
    const __m128i a0 = _mm_add_epi16(x0, x4);
    const __m128i a1 = _mm_sub_epi16(x0, x4);
    const __m128i b0 =
        _mm_add_epi16(_mm_add_epi16(_mm_srai_epi16(x2, 2), x2), _mm_srai_epi16(x6, 1));
    const __m128i b1 =
        _mm_sub_epi16(_mm_srai_epi16(x2, 1), _mm_add_epi16(_mm_srai_epi16(x6, 2), x6));
    const __m128i e0 = _mm_add_epi16(a0, b0);
    const __m128i e3 = _mm_sub_epi16(a0, b0);
    const __m128i e1 = _mm_add_epi16(a1, b1);
    const __m128i e2 = _mm_sub_epi16(a1, b1);

    const __m128i c0 = _mm_add_epi16(x3, x5);
    const __m128i c1 = _mm_sub_epi16(x3, x5);
    const __m128i d0 = _mm_add_epi16(c0, x1);
    const __m128i d1 = _mm_sub_epi16(x1, c0);
    const __m128i d2 = _mm_add_epi16(c1, x7);
    const __m128i d3 = _mm_sub_epi16(c1, x7);

    const __m128i o0 = _mm_add_epi16(
        _mm_sub_epi16(_mm_add_epi16(_mm_srai_epi16(d0, 2), d0), _mm_srai_epi16(d0, 4)),
        _mm_srai_epi16(d2, 2));
    const __m128i o3 = _mm_sub_epi16(
        _mm_srai_epi16(d0, 2),
        _mm_sub_epi16(_mm_add_epi16(_mm_srai_epi16(d2, 2), d2), _mm_srai_epi16(d2, 4)));
    const __m128i o1 = _mm_add_epi16(
        _mm_sub_epi16(_mm_sub_epi16(d3, _mm_srai_epi16(d3, 2)), _mm_srai_epi16(d3, 4)),
        d1);
    const __m128i o2 = _mm_sub_epi16(
        _mm_sub_epi16(_mm_sub_epi16(d1, _mm_srai_epi16(d1, 2)), _mm_srai_epi16(d1, 4)),
        d3);

    x0 = _mm_add_epi16(e0, o0);
    x1 = _mm_add_epi16(e1, o1);
    x2 = _mm_add_epi16(e2, o2);
    x3 = _mm_add_epi16(e3, o3);
    x4 = _mm_sub_epi16(e3, o3);
    x5 = _mm_sub_epi16(e2, o2);
    x6 = _mm_sub_epi16(e1, o1);
    x7 = _mm_sub_epi16(e0, o0);
}

__attribute__((target("sse2"))) inline void int_idct_sse2(
    const int16_t in[64],
    int16_t* out,
    ptrdiff_t out_stride) noexcept {
    // Load transposed rows r[u] = {in[u][0..7]} -> pass 1 transforms across u=0..7 in
    // parallel for all v!
    __m128i r0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + 0));
    __m128i r1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + 8));
    __m128i r2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + 16));
    __m128i r3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + 24));
    __m128i r4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + 32));
    __m128i r5 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + 40));
    __m128i r6 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + 48));
    __m128i r7 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + 56));

    // Pass 1 (horizontal): outputs r[x] = {tmp[x][0..7]}
    idct1d_8vec_sse2(r0, r1, r2, r3, r4, r5, r6, r7);
    // Transpose -> r[v] = {tmp[0..7][v]}
    transpose_8x8_epi16_sse2(r0, r1, r2, r3, r4, r5, r6, r7);
    // Pass 2 (vertical): outputs r[y] = {out[y][0..7]}
    idct1d_8vec_sse2(r0, r1, r2, r3, r4, r5, r6, r7);

    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 0 * out_stride), _mm_srai_epi16(r0, 6));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 1 * out_stride), _mm_srai_epi16(r1, 6));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 2 * out_stride), _mm_srai_epi16(r2, 6));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 3 * out_stride), _mm_srai_epi16(r3, 6));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 4 * out_stride), _mm_srai_epi16(r4, 6));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 5 * out_stride), _mm_srai_epi16(r5, 6));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 6 * out_stride), _mm_srai_epi16(r6, 6));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 7 * out_stride), _mm_srai_epi16(r7, 6));
}

__attribute__((target("sse2"))) inline __m128i muratori6_8x16_sse2(
    __m128i pm2,
    __m128i pm1,
    __m128i p0,
    __m128i p1,
    __m128i p2,
    __m128i p3) noexcept {
    const __m128i c19 = _mm_set1_epi16(19);
    const __m128i c8 = _mm_set1_epi16(8);
    __m128i t0 = _mm_srai_epi16(_mm_add_epi16(pm2, p3), 1);
    __m128i t1 = _mm_srai_epi16(_mm_mullo_epi16(_mm_add_epi16(p0, p1), c19), 1);
    __m128i t2 = _mm_slli_epi16(_mm_add_epi16(pm1, p2), 1);

    return _mm_srai_epi16(_mm_add_epi16(_mm_sub_epi16(_mm_add_epi16(t0, t1), t2), c8), 4);
}

__attribute__((target("sse2"))) inline void muratori_16x16_sse2(
    const uint8_t* src,
    ptrdiff_t src_pitch,
    uint8_t* dst,
    ptrdiff_t dst_pitch,
    int hx,
    int hy) noexcept {
    const __m128i zero = _mm_setzero_si128();

    if (hx == 0 && hy == 0) {
        for (int r = 0; r < 16; ++r) {
            _mm_storeu_si128(
                reinterpret_cast<__m128i*>(dst + r * dst_pitch),
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + r * src_pitch)));
        }
    } else if (hx == 1 && hy == 0) {
        for (int r = 0; r < 16; ++r) {
            const uint8_t* s = src + r * src_pitch;
            __m128i tap_m2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s - 2));
            __m128i tap_m1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s - 1));
            __m128i tap0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 0));
            __m128i tap1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 1));
            __m128i tap2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 2));
            __m128i tap3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 3));

            __m128i lo = muratori6_8x16_sse2(
                _mm_unpacklo_epi8(tap_m2, zero),
                _mm_unpacklo_epi8(tap_m1, zero),
                _mm_unpacklo_epi8(tap0, zero),
                _mm_unpacklo_epi8(tap1, zero),
                _mm_unpacklo_epi8(tap2, zero),
                _mm_unpacklo_epi8(tap3, zero));
            __m128i hi = muratori6_8x16_sse2(
                _mm_unpackhi_epi8(tap_m2, zero),
                _mm_unpackhi_epi8(tap_m1, zero),
                _mm_unpackhi_epi8(tap0, zero),
                _mm_unpackhi_epi8(tap1, zero),
                _mm_unpackhi_epi8(tap2, zero),
                _mm_unpackhi_epi8(tap3, zero));
            _mm_storeu_si128(
                reinterpret_cast<__m128i*>(dst + r * dst_pitch),
                _mm_packus_epi16(lo, hi));
        }
    } else if (hx == 0 && hy == 1) {
        for (int r = 0; r < 16; ++r) {
            __m128i tap_m2 =
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (r - 2) * src_pitch));
            __m128i tap_m1 =
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (r - 1) * src_pitch));
            __m128i tap0 =
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (r + 0) * src_pitch));
            __m128i tap1 =
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (r + 1) * src_pitch));
            __m128i tap2 =
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (r + 2) * src_pitch));
            __m128i tap3 =
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + (r + 3) * src_pitch));

            __m128i lo = muratori6_8x16_sse2(
                _mm_unpacklo_epi8(tap_m2, zero),
                _mm_unpacklo_epi8(tap_m1, zero),
                _mm_unpacklo_epi8(tap0, zero),
                _mm_unpacklo_epi8(tap1, zero),
                _mm_unpacklo_epi8(tap2, zero),
                _mm_unpacklo_epi8(tap3, zero));
            __m128i hi = muratori6_8x16_sse2(
                _mm_unpackhi_epi8(tap_m2, zero),
                _mm_unpackhi_epi8(tap_m1, zero),
                _mm_unpackhi_epi8(tap0, zero),
                _mm_unpackhi_epi8(tap1, zero),
                _mm_unpackhi_epi8(tap2, zero),
                _mm_unpackhi_epi8(tap3, zero));
            _mm_storeu_si128(
                reinterpret_cast<__m128i*>(dst + r * dst_pitch),
                _mm_packus_epi16(lo, hi));
        }
    } else {
        alignas(16) __m128i hlo[21];
        alignas(16) __m128i hhi[21];

        for (int r = 0; r < 21; ++r) {
            const uint8_t* s = src + (r - 2) * src_pitch;
            __m128i tap_m2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s - 2));
            __m128i tap_m1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s - 1));
            __m128i tap0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 0));
            __m128i tap1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 1));
            __m128i tap2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 2));
            __m128i tap3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 3));

            hlo[r] = muratori6_8x16_sse2(
                _mm_unpacklo_epi8(tap_m2, zero),
                _mm_unpacklo_epi8(tap_m1, zero),
                _mm_unpacklo_epi8(tap0, zero),
                _mm_unpacklo_epi8(tap1, zero),
                _mm_unpacklo_epi8(tap2, zero),
                _mm_unpacklo_epi8(tap3, zero));
            hhi[r] = muratori6_8x16_sse2(
                _mm_unpackhi_epi8(tap_m2, zero),
                _mm_unpackhi_epi8(tap_m1, zero),
                _mm_unpackhi_epi8(tap0, zero),
                _mm_unpackhi_epi8(tap1, zero),
                _mm_unpackhi_epi8(tap2, zero),
                _mm_unpackhi_epi8(tap3, zero));
        }

        for (int r = 0; r < 16; ++r) {
            __m128i lo = muratori6_8x16_sse2(
                hlo[r],
                hlo[r + 1],
                hlo[r + 2],
                hlo[r + 3],
                hlo[r + 4],
                hlo[r + 5]);
            __m128i hi = muratori6_8x16_sse2(
                hhi[r],
                hhi[r + 1],
                hhi[r + 2],
                hhi[r + 3],
                hhi[r + 4],
                hhi[r + 5]);
            _mm_storeu_si128(
                reinterpret_cast<__m128i*>(dst + r * dst_pitch),
                _mm_packus_epi16(lo, hi));
        }
    }
}

__attribute__((target("sse2"))) inline void bilinear_8x8_sse2(
    const uint8_t* src,
    ptrdiff_t src_pitch,
    uint8_t* dst,
    ptrdiff_t dst_pitch,
    int fx,
    int fy) noexcept {
    if (fx == 0 && fy == 0) {
        for (int r = 0; r < 8; ++r) {
            std::memcpy(dst + r * dst_pitch, src + r * src_pitch, 8);
        }

        return;
    }

    const __m128i zero = _mm_setzero_si128();
    const __m128i w00 = _mm_set1_epi16(static_cast<int16_t>((4 - fx) * (4 - fy)));
    const __m128i w10 = _mm_set1_epi16(static_cast<int16_t>(fx * (4 - fy)));
    const __m128i w01 = _mm_set1_epi16(static_cast<int16_t>((4 - fx) * fy));
    const __m128i w11 = _mm_set1_epi16(static_cast<int16_t>(fx * fy));
    const __m128i c8 = _mm_set1_epi16(8);

    for (int r = 0; r < 8; ++r) {
        const uint8_t* s0 = src + r * src_pitch;
        const uint8_t* s1 = (fy != 0) ? (src + (r + 1) * src_pitch) : s0;
        __m128i p00 =
            _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(s0)), zero);
        __m128i p10 = (fx != 0)
            ? _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(s0 + 1)), zero)
            : p00;
        __m128i p01 =
            _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(s1)), zero);
        __m128i p11 = (fx != 0)
            ? _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(s1 + 1)), zero)
            : p01;

        __m128i acc = _mm_add_epi16(_mm_mullo_epi16(p00, w00), _mm_mullo_epi16(p10, w10));
        acc = _mm_add_epi16(acc, _mm_mullo_epi16(p01, w01));
        acc = _mm_add_epi16(acc, _mm_mullo_epi16(p11, w11));
        acc = _mm_srli_epi16(_mm_add_epi16(acc, c8), 4);
        __m128i packed = _mm_packus_epi16(acc, zero);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(dst + r * dst_pitch), packed);
    }
}

__attribute__((target("sse2"))) inline int32_t calc_average8_u8_sse2(
    const uint8_t* src,
    ptrdiff_t pitch) noexcept {
    const __m128i avg_row0 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + 0 * pitch));
    const __m128i avg_row1 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + 1 * pitch));
    const __m128i avg_row2 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + 2 * pitch));
    const __m128i avg_row3 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + 3 * pitch));
    const __m128i avg_row4 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + 4 * pitch));
    const __m128i avg_row5 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + 5 * pitch));
    const __m128i avg_row6 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + 6 * pitch));
    const __m128i avg_row7 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + 7 * pitch));

    const __m128i avg = _mm_avg_epu8(
        _mm_avg_epu8(_mm_avg_epu8(avg_row0, avg_row1), _mm_avg_epu8(avg_row2, avg_row3)),
        _mm_avg_epu8(_mm_avg_epu8(avg_row4, avg_row5), _mm_avg_epu8(avg_row6, avg_row7)));
    __m128i sad = _mm_sad_epu8(avg, _mm_setzero_si128());

    return _mm_cvtsi128_si32(sad);
}

__attribute__((target("sse2"))) inline void pack_s16_16x8_to_u8_sse2(
    const int16_t* src,
    ptrdiff_t src_stride,
    uint8_t* dst,
    ptrdiff_t dst_pitch) noexcept {
    for (int r = 0; r < 8; ++r) {
        __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + r * src_stride));
        __m128i hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + r * src_stride + 8));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + r * dst_pitch), _mm_packus_epi16(lo, hi));
    }
}

__attribute__((target("sse2"))) inline void pack_s16_16x8_add_u8_sse2(
    const int16_t* res,
    ptrdiff_t res_stride,
    uint8_t* mc_dst,
    ptrdiff_t dst_pitch) noexcept {
    const __m128i zero = _mm_setzero_si128();

    for (int r = 0; r < 8; ++r) {
        __m128i mc = _mm_loadu_si128(reinterpret_cast<const __m128i*>(mc_dst + r * dst_pitch));
        __m128i rlo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(res + r * res_stride));
        __m128i rhi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(res + r * res_stride + 8));
        __m128i lo = _mm_add_epi16(_mm_unpacklo_epi8(mc, zero), rlo);
        __m128i hi = _mm_add_epi16(_mm_unpackhi_epi8(mc, zero), rhi);
        _mm_storeu_si128(
            reinterpret_cast<__m128i*>(mc_dst + r * dst_pitch),
            _mm_packus_epi16(lo, hi));
    }
}

#endif  // BINK2_X86_64_SIMD

// ============================================================================
// Runtime-Dispatched Wrappers
// ============================================================================

inline void int_idct(
    const int16_t in[64],
    int16_t* out,
    ptrdiff_t out_stride,
    int last_nz_zig) noexcept {
    if (last_nz_zig == 0) {
        const int16_t dc = static_cast<int16_t>(in[0] >> 6);

        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                out[y * out_stride + x] = dc;
            }
        }

        return;
    }
#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
    if (!force_scalar_bink2().load(std::memory_order_relaxed) && cpu_features().sse2) {
        int_idct_sse2(in, out, out_stride);

        return;
    }
#endif

    if (last_nz_zig <= 9) {
        int_idct_sparse_scalar(in, out, out_stride);
    } else {
        int_idct_scalar(in, out, out_stride);
    }
}

inline void muratori_16x16(
    const uint8_t* src,
    ptrdiff_t src_pitch,
    uint8_t* dst,
    ptrdiff_t dst_pitch,
    int hx,
    int hy) noexcept {
#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
    if (!force_scalar_bink2().load(std::memory_order_relaxed) && cpu_features().sse2) {
        muratori_16x16_sse2(src, src_pitch, dst, dst_pitch, hx, hy);

        return;
    }
#endif

    muratori_16x16_scalar(src, src_pitch, dst, dst_pitch, hx, hy);
}

inline void bilinear_8x8(
    const uint8_t* src,
    ptrdiff_t src_pitch,
    uint8_t* dst,
    ptrdiff_t dst_pitch,
    int fx,
    int fy) noexcept {
#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
    if (!force_scalar_bink2().load(std::memory_order_relaxed) && cpu_features().sse2) {
        bilinear_8x8_sse2(src, src_pitch, dst, dst_pitch, fx, fy);

        return;
    }
#endif

    bilinear_8x8_scalar(src, src_pitch, dst, dst_pitch, fx, fy);
}

[[nodiscard]] inline int32_t calc_average8_u8(const uint8_t* src, ptrdiff_t pitch) noexcept {
#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
    if (!force_scalar_bink2().load(std::memory_order_relaxed) && cpu_features().sse2) {
        return calc_average8_u8_sse2(src, pitch);
    }
#endif

    return calc_average8_u8_scalar(src, pitch);
}

inline void pack_s16_16x8_to_u8(
    const int16_t* src,
    ptrdiff_t src_stride,
    uint8_t* dst,
    ptrdiff_t dst_pitch) noexcept {
#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
    if (!force_scalar_bink2().load(std::memory_order_relaxed) && cpu_features().sse2) {
        pack_s16_16x8_to_u8_sse2(src, src_stride, dst, dst_pitch);

        return;
    }
#endif

    for (int r = 0; r < 8; ++r) {
        for (int c = 0; c < 16; ++c) {
            dst[r * dst_pitch + c] = clamp_u8(src[r * src_stride + c]);
        }
    }
}

inline void pack_s16_16x8_add_u8(
    const int16_t* res,
    ptrdiff_t res_stride,
    uint8_t* mc_dst,
    ptrdiff_t dst_pitch) noexcept {
#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
    if (!force_scalar_bink2().load(std::memory_order_relaxed) && cpu_features().sse2) {
        pack_s16_16x8_add_u8_sse2(res, res_stride, mc_dst, dst_pitch);

        return;
    }
#endif

    for (int r = 0; r < 8; ++r) {
        for (int c = 0; c < 16; ++c) {
            mc_dst[r * dst_pitch + c] = clamp_u8(
                static_cast<int32_t>(mc_dst[r * dst_pitch + c])
                + static_cast<int32_t>(res[r * res_stride + c]));
        }
    }
}

}  // namespace bink2::simd
