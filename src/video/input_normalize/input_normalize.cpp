// RAD evaluates its float preprocessing with
// separate scalar multiplies and adds (no fused multiply-add).  With
// -march=native GCC otherwise contracts expressions such as
// (p * 18.851562f) + 0.8359375f, changing filter-table bits.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#include "bink2/video/input_normalize.hpp"
#include "video/input_normalize/detail.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace bink2 {
using namespace input_normalize_detail;

namespace {

inline int16_t orc_splatbw(uint8_t v) noexcept {
    const uint32_t w = static_cast<uint32_t>(v) * 257u;

    return static_cast<int16_t>(w >= 32768u ? static_cast<int32_t>(w) - 65536 : w);
}

// ORC mulhsw: signed 16x16 -> high 16 bits, arithmetic shift (floor).
inline int16_t orc_mulhsw(int16_t a, int16_t b) noexcept {
    const int32_t prod = static_cast<int32_t>(a) * static_cast<int32_t>(b);

    return static_cast<int16_t>(prod >= 0 ? (prod >> 16) : -(((-prod) + 0xffff) >> 16));
}

inline int16_t wrap16(int32_t v) noexcept {
    const uint16_t u = static_cast<uint16_t>(v);

    return static_cast<int16_t>(u);
}

inline uint8_t clamp_s8_to_u8(int32_t v) noexcept {
    if (v < -128) {
        v = -128;
    }
    if (v > 127) {
        v = 127;
    }

    return static_cast<uint8_t>((v + 128) & 0xff);
}

// What GStreamer's videoconvert assumes of limited-range YCbCr that says nothing
// about its colours. All factors are in 1/256.
struct GstColors {
    int16_t cr_to_red, cb_to_blue, cb_to_green, cr_to_green;
    std::array<int, 3> luma, cb, cr;  // from blue, green and red
    bool chroma_at_left;              // on the left pixel of a pair, or else between the two
};

constexpr GstColors
    kGstBt601{409, 516, -100, -208, {25, 129, 66}, {112, -74, -38}, {-18, -94, 112}, false};
constexpr GstColors
    kGstBt709{459, 541, -55, -136, {16, 157, 47}, {112, -87, -26}, {-10, -102, 112}, true};

const GstColors& gst_colors(uint32_t height) noexcept {
    return height > 576u ? kGstBt709 : kGstBt601;
}

// The conversion to full-range RGB as in video_orc_convert_I420_BGRA.
inline void gst_yuv_pixel_to_bgra(
    const GstColors& colors,
    uint8_t y,
    uint8_t u,
    uint8_t v,
    uint8_t* bgra) noexcept {
    const int16_t wy = orc_mulhsw(orc_splatbw(static_cast<uint8_t>(y - 128)), 298);
    const int16_t wu = orc_splatbw(static_cast<uint8_t>(u - 128));
    const int16_t wv = orc_splatbw(static_cast<uint8_t>(v - 128));

    const int32_t rs = wrap16(wy + orc_mulhsw(wv, colors.cr_to_red));
    const int32_t bs = wrap16(wy + orc_mulhsw(wu, colors.cb_to_blue));
    const int32_t gs = wrap16(
        wrap16(wy + orc_mulhsw(wu, colors.cb_to_green)) + orc_mulhsw(wv, colors.cr_to_green));

    bgra[0] = clamp_s8_to_u8(bs);
    bgra[1] = clamp_s8_to_u8(gs);
    bgra[2] = clamp_s8_to_u8(rs);
    bgra[3] = 255u;
}

inline uint8_t rad_old_luma(uint8_t b, uint8_t g, uint8_t r) noexcept {
    return static_cast<uint8_t>(((67371u * r + 132120u * g + 25690u * b + 0x1FFFFu) >> 18) + 16u);
}

// C integer division truncates toward zero, as RAD's does when it divides by 0x100000.
inline int32_t trunc_div_1m(int64_t n) noexcept {
    constexpr int64_t d = 0x100000;
    const int64_t q = (n >= 0) ? (n / d) : -((-n) / d);

    return static_cast<int32_t>(q);
}

inline uint8_t rad_old_cr(int32_t sr, int32_t sg, int32_t sb) noexcept {
    const int64_t n = 115080LL * sr - 96468LL * sg - 18612LL * sb + 134742015LL;

    return static_cast<uint8_t>(trunc_div_1m(n));
}

inline uint8_t rad_old_cb(int32_t sr, int32_t sg, int32_t sb) noexcept {
    const int64_t n = -38797LL * sr - 76283LL * sg + 115080LL * sb + 134742015LL;

    return static_cast<uint8_t>(trunc_div_1m(n));
}

inline uint8_t rad_luma(uint8_t b, uint8_t g, uint8_t r) noexcept {
    return static_cast<uint8_t>((29884u * b + 153879u * g + 78381u * r + 0x20000u) >> 18);
}

inline uint8_t rad_chroma(int32_t v) noexcept {
    const uint32_t u = static_cast<uint32_t>(v);
    uint32_t out = (u - (u >> 31) + 0x08080000u) >> 20;

    if (out > 255u) {
        out = 255u;
    }

    return static_cast<uint8_t>(out);
}

inline int32_t cr_num(uint8_t b, uint8_t g, uint8_t r) noexcept {
    return (static_cast<int32_t>(r) << 17) - 21315 * static_cast<int32_t>(b)
        - 109757 * static_cast<int32_t>(g);
}

inline int32_t cb_num(uint8_t b, uint8_t g, uint8_t r) noexcept {
    return (static_cast<int32_t>(b) << 17) - 44233 * static_cast<int32_t>(r)
        - 86839 * static_cast<int32_t>(g);
}

// `div` is positive; signed integer division truncates toward zero.
inline int32_t trunc_div_pos(int64_t n, int64_t d) noexcept {
    return static_cast<int32_t>((n >= 0) ? (n / d) : -((-n) / d));
}

}  // namespace

namespace {

void normalized_bgra_impl(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    bool old_format,
    const RadInputOptions& options,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride) {
    // RAD's alpha processing works in linear float RGB:
    //  - PremulIn (straight output) decodes sRGB, unpremultiplies by
    //    float(alpha/255) using reciprocal multiply, re-encodes sRGB.
    //  - PremulOut (without PremulIn) decodes sRGB, multiplies by float(alpha/255),
    //    re-encodes sRGB.
    //  - PremulIn+PremulOut is an identity on color; NoAlphaWeight bypasses
    //    both transforms and also disables chroma alpha weighting.
    const bool transform_unpremul = !options.skip_alpha_transform && options.premul_in
        && !options.premul_out && !options.no_alpha_weight;
    const bool transform_premul = !options.skip_alpha_transform && options.premul_out
        && !options.premul_in && !options.no_alpha_weight;
    const bool alpha_weight = !old_format && !options.no_alpha_weight && !options.premul_out;
    const uint8_t* src = bgra;
    std::vector<uint8_t> tmp;

    if (transform_unpremul || transform_premul) {
        tmp.resize(static_cast<size_t>(width) * height * 4u);

        for (uint32_t yy = 0; yy < height; ++yy) {
            const uint8_t* srow = bgra + static_cast<size_t>(yy) * bgra_stride;
            uint8_t* drow = tmp.data() + static_cast<size_t>(yy) * width * 4u;

            for (uint32_t xx = 0; xx < width; ++xx) {
                const uint8_t b = srow[xx * 4u + 0u];
                const uint8_t g = srow[xx * 4u + 1u];
                const uint8_t r = srow[xx * 4u + 2u];
                const uint8_t a = srow[xx * 4u + 3u];
                const float af = rad_inv255(a);
                float factor;

                if (transform_unpremul) {
                    factor = (af != 0.0f) ? (1.0f / af) : 1.0f;
                } else {
                    factor = af;
                }
                uint8_t* dst = drow + xx * 4u;
                const uint8_t in[3] = {b, g, r};

                for (int c = 0; c < 3; ++c) {
                    float lin = rad_float_from_bits(kRadSrgbDecodeBits[in[c]]);
                    float val = lin * factor;

                    if (val < kRadMinLinear) {
                        val = 0.0f;
                    }
                    dst[c] = rad_srgb_encode_float(val);
                }
                dst[3] = a;
            }
        }
        src = tmp.data();
    }

    normalize_bgra_to_rad_core(
        src,
        width,
        height,
        (transform_unpremul || transform_premul) ? width * 4u : bgra_stride,
        old_format,
        alpha_weight,
        out_y,
        out_cr,
        out_cb,
        out_y_stride,
        out_c_stride);
}

void normalized_i420_impl(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    const uint8_t* alpha,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    bool old_format,
    const RadInputOptions& options,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride) {
    std::vector<uint8_t> bgra(size_t{4} * width * height);
    convert_i420_to_bgra_rad(y, u, v, width, height, y_stride, uv_stride, bgra.data(), width * 4u);

    if (alpha != nullptr) {
        for (uint32_t yy = 0; yy < height; ++yy) {
            const uint8_t* arow = alpha + static_cast<size_t>(yy) * width;
            uint8_t* brow = bgra.data() + static_cast<size_t>(yy) * width * 4u;

            for (uint32_t xx = 0; xx < width; ++xx) {
                brow[xx * 4u + 3u] = arow[xx];
            }
        }
    }

    normalized_bgra_impl(
        bgra.data(),
        width,
        height,
        width * 4u,
        old_format,
        options,
        out_y,
        out_cr,
        out_cb,
        out_y_stride,
        out_c_stride);
}

}  // namespace

void normalize_bgra_to_rad_core(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    bool old_format,
    bool alpha_weight_allowed,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride) {
    auto px = [&](uint32_t xx, uint32_t yy) -> const uint8_t* {
        return bgra + static_cast<size_t>(yy) * bgra_stride + static_cast<size_t>(xx) * 4u;
    };

    for (uint32_t yy = 0; yy < height; yy += 2u) {
        const uint32_t y2 = (yy + 1u < height) ? yy + 1u : yy;
        uint8_t* yrow0 = out_y + static_cast<size_t>(yy) * out_y_stride;
        uint8_t* yrow1 = out_y + static_cast<size_t>(y2) * out_y_stride;
        uint8_t* crrow = out_cr + static_cast<size_t>(yy >> 1) * out_c_stride;
        uint8_t* cbrow = out_cb + static_cast<size_t>(yy >> 1) * out_c_stride;

        for (uint32_t xx = 0; xx < width; xx += 2u) {
            const uint32_t x2 = (xx + 1u < width) ? xx + 1u : xx;
            const uint8_t* p00 = px(xx, yy);
            const uint8_t* p10 = px(x2, yy);
            const uint8_t* p01 = px(xx, y2);
            const uint8_t* p11 = px(x2, y2);

            if (old_format) {
                yrow0[xx] = rad_old_luma(p00[0], p00[1], p00[2]);
                yrow0[x2] = rad_old_luma(p10[0], p10[1], p10[2]);
                yrow1[xx] = rad_old_luma(p01[0], p01[1], p01[2]);
                yrow1[x2] = rad_old_luma(p11[0], p11[1], p11[2]);

                const int32_t s_b = p00[0] + p10[0] + p01[0] + p11[0];
                const int32_t s_g = p00[1] + p10[1] + p01[1] + p11[1];
                const int32_t s_r = p00[2] + p10[2] + p01[2] + p11[2];

                crrow[xx >> 1] = rad_old_cr(s_r, s_g, s_b);
                cbrow[xx >> 1] = rad_old_cb(s_r, s_g, s_b);

                continue;
            }
            yrow0[xx] = rad_luma(p00[0], p00[1], p00[2]);
            yrow0[x2] = rad_luma(p10[0], p10[1], p10[2]);
            yrow1[xx] = rad_luma(p01[0], p01[1], p01[2]);
            yrow1[x2] = rad_luma(p11[0], p11[1], p11[2]);

            const int32_t s_b = p00[0] + p10[0] + p01[0] + p11[0];
            const int32_t s_g = p00[1] + p10[1] + p01[1] + p11[1];
            const int32_t s_r = p00[2] + p10[2] + p01[2] + p11[2];
            const int32_t sa = p00[3] + p10[3] + p01[3] + p11[3];
            const bool alpha_weight = alpha_weight_allowed && sa != 0
                && !(p00[3] == p10[3] && p00[3] == p01[3] && p00[3] == p11[3]);

            int32_t cr = (s_r << 17) - 21315 * s_b - 109757 * s_g;
            int32_t cb = (s_b << 17) - 44233 * s_r - 86839 * s_g;

            if (alpha_weight) {
                const int64_t cr_w = 4LL
                    * (static_cast<int64_t>(p00[3]) * cr_num(p00[0], p00[1], p00[2])
                       + static_cast<int64_t>(p10[3]) * cr_num(p10[0], p10[1], p10[2])
                       + static_cast<int64_t>(p01[3]) * cr_num(p01[0], p01[1], p01[2])
                       + static_cast<int64_t>(p11[3]) * cr_num(p11[0], p11[1], p11[2]));
                const int64_t cb_w = 4LL
                    * (static_cast<int64_t>(p00[3]) * cb_num(p00[0], p00[1], p00[2])
                       + static_cast<int64_t>(p10[3]) * cb_num(p10[0], p10[1], p10[2])
                       + static_cast<int64_t>(p01[3]) * cb_num(p01[0], p01[1], p01[2])
                       + static_cast<int64_t>(p11[3]) * cb_num(p11[0], p11[1], p11[2]));

                cr = trunc_div_pos(cr_w, sa);
                cb = trunc_div_pos(cb_w, sa);
            }

            crrow[xx >> 1] = rad_chroma(cr);
            cbrow[xx >> 1] = rad_chroma(cb);
        }
    }
}

void convert_i420_to_bgra_rad(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    uint8_t* out_bgra,
    uint32_t out_stride) {
    const GstColors& colors = gst_colors(height);

    for (uint32_t yy = 0; yy < height; ++yy) {
        const uint8_t* yrow = y + static_cast<size_t>(yy) * y_stride;
        const size_t crow = static_cast<size_t>(yy >> 1) * uv_stride;
        uint8_t* dst = out_bgra + static_cast<size_t>(yy) * out_stride;

        for (uint32_t xx = 0; xx < width; ++xx, dst += 4) {
            const size_t c = crow + (xx >> 1);

            gst_yuv_pixel_to_bgra(colors, yrow[xx], u[c], v[c], dst);
        }
    }
}

namespace {

// GStreamer's interpolation of the chroma sample that two pixels share. Between
// them, it gives three parts to the sample at the pixel and one to the next other
// one. At the left pixel, the right pixel gets the average of two samples.
struct ChromaPair {
    uint32_t own, other, own_parts;

    ChromaPair(uint32_t pixel, uint32_t pixels, bool is_at_left) noexcept
        : own(pixel / 2u)
        , own_parts(is_at_left ? 2u : 3u) {
        if (pixel % 2u != 0) {
            other = std::min(own + 1u, (pixels - 1u) / 2u);
        } else {
            other = is_at_left ? own : own - std::min(own, 1u);
        }
    }

    [[nodiscard]] uint8_t mix(uint8_t own_value, uint8_t other_value) const noexcept {
        return static_cast<uint8_t>(
            (own_parts * own_value + (4u - own_parts) * other_value + 2u) >> 2);
    }
};

// GStreamer converts more than 200 lines in several slices at once, and in each of
// them it starts anew to take the lines in pairs for the chroma. This is the first
// line of the slice, if there is a processor for every slice.
uint32_t gst_slice_start(uint32_t line, uint32_t height) noexcept {
    const uint32_t slices = (height + 199u) / 200u;
    const uint32_t lines = (height + slices - 1u) / slices;

    return line - line % lines;
}

}  // namespace

void convert_packed422_to_bgra_rad(
    const uint8_t* pixels,
    uint32_t stride,
    bool chroma_first,
    uint32_t width,
    uint32_t height,
    uint8_t* out_bgra,
    uint32_t out_stride) {
    const GstColors& colors = gst_colors(height);
    const uint32_t luma = chroma_first ? 1u : 0u;
    const uint32_t chroma = 1u - luma;

    for (uint32_t yy = 0; yy < height; ++yy) {
        const uint8_t* row = pixels + static_cast<size_t>(yy) * stride;
        uint8_t* dst = out_bgra + static_cast<size_t>(yy) * out_stride;

        for (uint32_t xx = 0; xx < width; ++xx, dst += 4) {
            const ChromaPair pair(xx, width, colors.chroma_at_left);
            const uint8_t* const own = row + 4u * pair.own + chroma;
            const uint8_t* const other = row + 4u * pair.other + chroma;

            gst_yuv_pixel_to_bgra(
                colors,
                row[2u * xx + luma],
                pair.mix(own[0], other[0]),
                pair.mix(own[2], other[2]),
                dst);
        }
    }
}

void convert_yuva444_to_bgra_rad(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    const uint8_t* alpha,
    uint32_t width,
    uint32_t height,
    uint8_t* out_bgra) {
    const GstColors& colors = gst_colors(height);

    for (size_t i = 0; i < size_t{width} * height; ++i) {
        gst_yuv_pixel_to_bgra(colors, y[i], u[i], v[i], out_bgra + 4u * i);
        out_bgra[4u * i + 3u] = alpha[i];
    }
}

void pass_bgra_through_nv12_rad(std::vector<uint8_t>& bgra, uint32_t width, uint32_t height) {
    const GstColors& colors = gst_colors(height);
    const auto matrix = [](const uint8_t* p, const std::array<int, 3>& row, int offset) {
        return static_cast<uint8_t>(
            ((row[0] * p[0] + row[1] * p[1] + row[2] * p[2]) >> 8) + offset);
    };
    const auto average = [](uint8_t a, uint8_t b) {
        return static_cast<uint8_t>((a + b + 1) >> 1);
    };

    const uint32_t cw = (width + 1u) / 2u;
    const uint32_t ch = (height + 1u) / 2u;
    std::vector<uint8_t> luma(size_t{width} * height);
    std::vector<uint8_t> chroma(size_t{2} * cw * ch);  // U and V in turn

    for (size_t i = 0; i < luma.size(); ++i) {
        luma[i] = matrix(&bgra[4u * i], colors.luma, 16);
    }

    for (uint32_t cy = 0; cy < ch; ++cy) {
        const size_t top = size_t{2} * cy * width;
        const size_t bottom = std::min(2u * cy + 1u, height - 1u) * size_t{width};
        // Only the first line of a pair is filtered. The lines whose chroma counts
        // come second in a slice that starts with an odd line.
        const bool is_second = gst_slice_start(2u * cy, height) % 2u != 0;

        for (uint32_t cx = 0; cx < cw; ++cx) {
            const uint32_t x = 2u * cx;
            const auto sample = [&](const std::array<int, 3>& row) {
                if (is_second) {
                    return matrix(&bgra[4u * (top + x)], row, 128);
                }
                const auto at = [&](uint32_t column) {
                    return average(
                        matrix(&bgra[4u * (top + column)], row, 128),
                        matrix(&bgra[4u * (bottom + column)], row, 128));
                };
                const uint8_t right = at(std::min(x + 1u, width - 1u));

                if (!colors.chroma_at_left) {
                    return average(at(x), right);
                }
                // One part of either neighbour, but the last sample of a row has none on its right.
                const bool is_last = cx != 0 && x + 2u >= width;

                return static_cast<uint8_t>(
                    (at(x - std::min(x, 1u)) + 2u * at(x) + (is_last ? at(x) : right) + 2u) >> 2);
            };
            uint8_t* const out = &chroma[size_t{2} * (size_t{cy} * cw + cx)];

            out[0] = sample(colors.cb);
            out[1] = sample(colors.cr);
        }
    }

    for (uint32_t y = 0; y < height; ++y) {
        // The pairs of lines that share no sample begin with line -1 in the first
        // slice. In a later one with an even start, both lines of a pair have the same.
        ChromaPair rows(y, height, false);
        const uint32_t start = gst_slice_start(y, height);

        if (start != 0 && start % 2u == 0) {
            rows.other = rows.own;
        }
        const uint8_t* const own_row = &chroma[size_t{2} * rows.own * cw];
        const uint8_t* const other_row = &chroma[size_t{2} * rows.other * cw];

        for (uint32_t x = 0; x < width; ++x) {
            const ChromaPair columns(x, width, colors.chroma_at_left);
            const auto sample = [&](uint32_t plane) {
                const auto in_row = [&](const uint8_t* row) {
                    return columns.mix(
                        row[2u * columns.own + plane],
                        row[2u * columns.other + plane]);
                };

                return rows.mix(in_row(own_row), in_row(other_row));
            };
            const size_t pixel = size_t{y} * width + x;

            gst_yuv_pixel_to_bgra(colors, luma[pixel], sample(0), sample(1), &bgra[4u * pixel]);
        }
    }
}

void normalize_bgra_to_rad(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options) {
    normalized_bgra_impl(
        bgra,
        width,
        height,
        bgra_stride,
        false,
        options,
        out_y,
        out_cr,
        out_cb,
        out_y_stride,
        out_c_stride);
}

void normalize_bgra_to_rad_old(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options) {
    normalized_bgra_impl(
        bgra,
        width,
        height,
        bgra_stride,
        true,
        options,
        out_y,
        out_cr,
        out_cb,
        out_y_stride,
        out_c_stride);
}

void normalize_i420_to_rad(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options) {
    normalized_i420_impl(
        y,
        u,
        v,
        nullptr,
        width,
        height,
        y_stride,
        uv_stride,
        false,
        options,
        out_y,
        out_cr,
        out_cb,
        out_y_stride,
        out_c_stride);
}

void normalize_i420_to_rad_old(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options) {
    normalized_i420_impl(
        y,
        u,
        v,
        nullptr,
        width,
        height,
        y_stride,
        uv_stride,
        true,
        options,
        out_y,
        out_cr,
        out_cb,
        out_y_stride,
        out_c_stride);
}

void normalize_i420_to_rad_alpha(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    const uint8_t* alpha,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options) {
    normalized_i420_impl(
        y,
        u,
        v,
        alpha,
        width,
        height,
        y_stride,
        uv_stride,
        false,
        options,
        out_y,
        out_cr,
        out_cb,
        out_y_stride,
        out_c_stride);
}

void normalize_i420_to_rad_alpha_old(
    const uint8_t* y,
    const uint8_t* u,
    const uint8_t* v,
    const uint8_t* alpha,
    uint32_t width,
    uint32_t height,
    uint32_t y_stride,
    uint32_t uv_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadInputOptions& options) {
    normalized_i420_impl(
        y,
        u,
        v,
        alpha,
        width,
        height,
        y_stride,
        uv_stride,
        true,
        options,
        out_y,
        out_cr,
        out_cb,
        out_y_stride,
        out_c_stride);
}

}  // namespace bink2
