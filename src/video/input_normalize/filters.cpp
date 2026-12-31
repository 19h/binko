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
#include "video/input_normalize/resample.hpp"

#include "core/runtime_math.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cstdint>
#include <span>
#include <vector>

namespace bink2 {
using namespace input_normalize_detail;

namespace {

// ---------------------------------------------------------------------------
// RAD per-pixel color filters.
//
// Byte pixels are first converted to linear float RGB with the exact sRGB
// decode steps, alpha as byte * (1/255).  Gamma/Contrast/Brightness work in
// the display domain: each sample x_i is converted with the sRGB OETF,
// transformed, clamped to [0,1], and converted back with the EOTF.  RAD
// tabulates this transform at 866 points and interpolates linearly over the
// low 18 float-mantissa bits.  BlackClamp and Saturation are direct per-pixel
// operations.  Results are re-encoded with the scalar fixed-point sRGB encoder.
// ---------------------------------------------------------------------------

struct RadFilterTable {
    float max_scale = 1.0f;
    float entries[866]{};  // entries[0] = max_scale, entries[i+1] = sample i
};

// The end of a filter table. The largest input, entries[0], can lie between two
// samples (125 is halfway between 124 and 126), and the sample after it was
// taken at the limit itself. RAD moves that sample so that interpolation
// reaches the right value at the limit.
inline void rad_correct_table_end(float* entries) noexcept {
    const uint32_t step = std::bit_cast<uint32_t>(entries[0]) >> 18;
    const float below = rad_float_from_bits(step << 18);
    const float above = rad_float_from_bits((step << 18) + 0x40000u);

    if (!(entries[0] > below)) {
        return;
    }

    const float low = entries[step - 3424u + 1u];
    float& high = entries[step - 3424u + 2u];
    volatile float diff = high - low;
    volatile float scaled = diff * (above - below);
    volatile float slope = scaled / (entries[0] - below);

    high = static_cast<float>(slope) + low;
}

inline RadFilterTable rad_build_filter_table(
    RadColorFilterKind kind,
    float param,
    bool hdr_pq) noexcept {
    RadFilterTable table{};
    const float max_scale = hdr_pq ? 125.0f : 1.0f;
    const float inv_scale = 1.0f / max_scale;

    table.max_scale = max_scale;
    table.entries[0] = max_scale;

    for (uint32_t i = 0; i <= 0x360u; ++i) {
        const uint32_t bits = 0x35800000u + (i << 18);
        float x = rad_float_from_bits(bits);
        x = std::min(x, max_scale) * inv_scale;
        float y = hdr_pq ? rad_pq_oetf(x) : rad_srgb_oetf(x);

        switch (kind) {
            case RadColorFilterKind::kGamma:
                y = runtime::powf(y, param);  // param is already 1/gamma
                break;
            case RadColorFilterKind::kContrast: {
                volatile float num = y - param;
                volatile float den = 1.0f - (param + param);
                y = static_cast<float>(num / den);
                break;
            }
            case RadColorFilterKind::kBrightness:
                y = y * param;
                break;
            default:
                break;
        }
        if (!(y >= 0.0f)) {
            y = 0.0f;
        } else if (y > 1.0f) {
            y = 1.0f;
        }
        float out = hdr_pq ? rad_pq_eotf(y) : rad_srgb_eotf(y);
        table.entries[i + 1] = out * max_scale;
    }
    rad_correct_table_end(table.entries);

    return table;
}

inline float rad_lookup_filter_table(const RadFilterTable& table, float v) noexcept {
    // Negative/zero inputs become zero.
    if (!(v > 0.0f)) {
        return 0.0f;
    }
    float x = std::max(v, rad_float_from_bits(0x35800000u));  // 2^-20
    x = std::min(x, table.max_scale);

    const uint32_t bits = std::bit_cast<uint32_t>(x);
    const int32_t idx = static_cast<int32_t>((bits >> 18) - 0xd60u);
    const int32_t low = static_cast<int32_t>(bits & 0x3ffffu);
    volatile float frac = static_cast<float>(low) * rad_float_from_bits(0x36800000u);
    const float t0 = table.entries[idx + 1];
    const float t1 = table.entries[idx + 2];
    volatile float diff = t1 - t0;
    volatile float prod = frac * diff;

    return static_cast<float>(prod + t0);
}

// Unpremultiply on linear float pixel [B,G,R,A].
inline void rad_float_unpremul(float* p) noexcept {
    const float a = p[3];
    float factor = (a != 0.0f) ? (1.0f / a) : 1.0f;
    volatile float mul = factor;

    for (int c = 0; c < 3; ++c) {
        volatile float val = p[c] * mul;
        const float x = val;
        p[c] = x >= kRadMinLinear ? x : 0.0f;
    }
}

// Premultiply on linear float pixel [B,G,R,A].
inline void rad_float_premul(float* p) noexcept {
    const float a = p[3];
    volatile float mul = a;

    for (int c = 0; c < 3; ++c) {
        volatile float val = p[c] * mul;
        const float x = val;
        p[c] = x >= kRadMinLinear ? x : 0.0f;
    }
}

inline uint8_t rad_float_alpha_encode(float a) noexcept {
    return rad_alpha_round(a);
}

// Runs a filter for linear R,G,B,A floats on packed BGRA bytes.
template<typename Filter>
void filter_linear(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    Filter filter) {
    if (width == 0 || height == 0) {
        return;
    }

    std::vector<float> linear(static_cast<size_t>(width) * height * 4u);
    rad_convert_bgra8_to_float_rgb(bgra, width, height, bgra_stride, linear.data(), width * 4u);
    filter(linear.data());

    const float* p = linear.data();
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* px = bgra + static_cast<size_t>(y) * bgra_stride;

        for (uint32_t x = 0; x < width; ++x, px += 4, p += 4) {
            for (int c = 0; c < 3; ++c) {
                px[c] = rad_srgb_encode_float(p[2 - c]);
            }
            px[3] = rad_alpha_round(p[3]);
        }
    }
}

}  // namespace

void rad_apply_color_filter_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    RadColorFilterKind kind,
    float value,
    bool has_alpha,
    int32_t& alpha_state,
    bool hdr_pq) {
    if (width == 0 || height == 0) {
        return;
    }

    RadFilterTable table{};
    const bool uses_table = kind == RadColorFilterKind::kGamma
        || kind == RadColorFilterKind::kContrast || kind == RadColorFilterKind::kBrightness;

    if (uses_table) {
        float param = value;

        if (kind == RadColorFilterKind::kGamma) {
            volatile float inv = 1.0f / value;
            param = inv;
        }
        table = rad_build_filter_table(kind, param, hdr_pq);
    }
    float clamp_threshold = 0.0f;

    if (kind == RadColorFilterKind::kBlackClamp) {
        if (hdr_pq) {
            volatile float p0 = runtime::powf(value, 0.012683313f);
            float d = p0 - 0.8359375f;

            if (!(d > 0.0f)) {
                d = 0.0f;
            }
            volatile float den = 18.851562f - (p0 * 18.6875f);
            volatile float q = runtime::powf(static_cast<float>(d / den), 6.277395f);
            clamp_threshold = q * 125.0f;
        } else if (value > 0.04045f) {
            volatile float t = (value + 0.055f) * 0.94786733f;
            clamp_threshold = runtime::powf(static_cast<float>(t), 2.4f);
        } else {
            clamp_threshold = value * 0.07739938f;
        }
    }
    (void)has_alpha;

    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = bgra + static_cast<size_t>(y) * bgra_stride;

        for (uint32_t x = 0; x < width; ++x) {
            uint8_t* px = row + static_cast<size_t>(x) * 4u;
            float p[4];

            p[0] = rad_float_from_bits(kRadSrgbDecodeBits[px[0]]);
            p[1] = rad_float_from_bits(kRadSrgbDecodeBits[px[1]]);
            p[2] = rad_float_from_bits(kRadSrgbDecodeBits[px[2]]);
            p[3] = rad_inv255(px[3]);

            if (alpha_state == 2) {
                rad_float_unpremul(p);
            }

            switch (kind) {
                case RadColorFilterKind::kBlackClamp:
                    if (p[0] <= clamp_threshold && p[1] <= clamp_threshold
                        && p[2] <= clamp_threshold) {
                        p[0] = p[1] = p[2] = 0.0f;
                    }
                    break;
                case RadColorFilterKind::kSaturation: {
                    // RAD has Rec.2020 luma weights only for float pixels.
                    constexpr float wB = 0.0722000002861023f;
                    constexpr float wG = 0.7152000069618225f;
                    constexpr float wR = 0.2125999927520752f;

                    volatile float tB = p[0] * wB;
                    volatile float tG = p[1] * wG;
                    volatile float tR = p[2] * wR;
                    volatile float sum = static_cast<float>(tG) + static_cast<float>(tB);
                    volatile float luma = static_cast<float>(sum) + static_cast<float>(tR);
                    for (int c = 0; c < 3; ++c) {
                        volatile float diff = p[c] - luma;
                        volatile float scaled = diff * value;
                        volatile float res = scaled + luma;
                        p[c] = (res > 0.0f) ? res : 0.0f;
                    }
                    break;
                }
                case RadColorFilterKind::kGamma:
                case RadColorFilterKind::kContrast:
                case RadColorFilterKind::kBrightness:
                    for (int c = 0; c < 3; ++c) {
                        p[c] = rad_lookup_filter_table(table, p[c]);
                    }
                    break;
            }

            px[0] = rad_srgb_encode_float(p[0]);
            px[1] = rad_srgb_encode_float(p[1]);
            px[2] = rad_srgb_encode_float(p[2]);
            px[3] = rad_float_alpha_encode(p[3]);
        }
    }

    if (alpha_state != 0) {
        alpha_state = 1;
    }
}

void rad_apply_color_filter_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    RadColorFilterKind kind,
    float value,
    bool has_alpha,
    int32_t& alpha_state,
    bool hdr_pq) {
    rad_apply_color_filter_float(
        rgba,
        width,
        height,
        stride_floats,
        kind,
        value,
        has_alpha,
        alpha_state,
        hdr_pq,
        hdr_pq);
}

void rad_apply_color_filter_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    RadColorFilterKind kind,
    float value,
    bool has_alpha,
    int32_t& alpha_state,
    bool hdr_pq,
    bool hdr_weights) {
    if (rgba == nullptr || width == 0 || height == 0) {
        return;
    }

    RadFilterTable table{};
    const bool uses_table = kind == RadColorFilterKind::kGamma
        || kind == RadColorFilterKind::kContrast || kind == RadColorFilterKind::kBrightness;

    if (uses_table) {
        float param = value;

        if (kind == RadColorFilterKind::kGamma) {
            volatile float inv = 1.0f / value;
            param = inv;
        }
        table = rad_build_filter_table(kind, param, hdr_pq);
    }
    float clamp_threshold = 0.0f;

    if (kind == RadColorFilterKind::kBlackClamp) {
        if (hdr_pq) {
            volatile float p0 = runtime::powf(value, 0.012683313f);
            float d = p0 - 0.8359375f;

            if (!(d > 0.0f)) {
                d = 0.0f;
            }
            volatile float den = 18.851562f - (p0 * 18.6875f);
            volatile float q = runtime::powf(static_cast<float>(d / den), 6.277395f);
            clamp_threshold = static_cast<float>(q) * 125.0f;
        } else if (value > 0.04045f) {
            volatile float t = (value + 0.055f) * 0.94786733f;
            clamp_threshold = runtime::powf(static_cast<float>(t), 2.4f);
        } else {
            clamp_threshold = value * 0.07739938f;
        }
    }
    (void)has_alpha;

    for (uint32_t y = 0; y < height; ++y) {
        float* row = rgba + static_cast<size_t>(y) * stride_floats;

        for (uint32_t x = 0; x < width; ++x) {
            float* p = row + static_cast<size_t>(x) * 4u;

            if (alpha_state == 2) {
                rad_float_unpremul(p);
            }

            switch (kind) {
                case RadColorFilterKind::kBlackClamp:
                    if (p[0] <= clamp_threshold && p[1] <= clamp_threshold
                        && p[2] <= clamp_threshold) {
                        p[0] = p[1] = p[2] = 0.0f;
                    }
                    break;
                case RadColorFilterKind::kSaturation: {
                    const float wB = hdr_weights ? 0.059300001710653305f : 0.0722000002861023f;
                    const float wG = hdr_weights ? 0.6779999732971191f : 0.7152000069618225f;
                    const float wR = hdr_weights ? 0.26269999146461487f : 0.2125999927520752f;

                    // Caller buffer is R,G,B,A order (bitmap path is BGRA).
                    volatile float tB = p[2] * wB;
                    volatile float tG = p[1] * wG;
                    volatile float tR = p[0] * wR;
                    volatile float sum = static_cast<float>(tG) + static_cast<float>(tB);
                    volatile float luma = static_cast<float>(sum) + static_cast<float>(tR);
                    for (int c = 0; c < 3; ++c) {
                        volatile float diff = p[c] - luma;
                        volatile float scaled = diff * value;
                        volatile float res = scaled + luma;
                        p[c] = (res > 0.0f) ? static_cast<float>(res) : 0.0f;
                    }
                    break;
                }
                case RadColorFilterKind::kGamma:
                case RadColorFilterKind::kContrast:
                case RadColorFilterKind::kBrightness:
                    for (int c = 0; c < 3; ++c) {
                        p[c] = rad_lookup_filter_table(table, p[c]);
                    }
                    break;
            }
        }
    }

    if (alpha_state != 0) {
        alpha_state = 1;
    }
}

void rad_apply_denoise_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    float strength,
    uint32_t radius,
    bool has_alpha,
    int32_t& alpha_state,
    bool hdr_pq) {
    filter_linear(bgra, width, height, bgra_stride, [&](float* rgba) {
        rad_apply_denoise_float(
            rgba,
            width,
            height,
            width * 4u,
            strength,
            radius,
            has_alpha,
            alpha_state,
            hdr_pq);
    });
}

void rad_apply_smooth_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    float percent,
    bool has_alpha,
    int32_t& alpha_state) {
    // RAD runs /Smooth through its resampler, on linear light.
    filter_linear(bgra, width, height, bgra_stride, [&](float* rgba) {
        rad_apply_smooth_float(rgba, width, height, width * 4u, percent, has_alpha, alpha_state);
    });
}

void rad_apply_deinterlace_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    uint32_t option,
    bool has_alpha,
    int32_t& alpha_state) {
    if (width == 0 || height < 2) {
        return;
    }

    const uint32_t mode = option & 7u;
    const bool blend = (option & 8u) != 0;

    if (mode != 1u && mode != 2u) {
        return;
    }

    const int32_t pmode = alpha_state;
    const uint32_t row_bytes = width * 4u;

    auto premul_row = [&](const uint8_t* src, uint8_t* dst) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t* s = src + static_cast<size_t>(x) * 4u;
            uint8_t* d = dst + static_cast<size_t>(x) * 4u;
            const float A = rad_inv255(s[3]);

            for (int c = 0; c < 3; ++c) {
                const float lin = rad_float_from_bits(kRadSrgbDecodeBits[s[c]]);
                volatile float v = lin * A;
                float val = v;

                if (!(val >= kRadMinLinear)) {
                    val = 0.0f;
                }
                d[c] = rad_srgb_encode_float(val);
            }
            d[3] = rad_alpha_round(A);
        }
    };

    auto unpremul_row = [&](uint8_t* row) {
        for (uint32_t x = 0; x < width; ++x) {
            uint8_t* p = row + static_cast<size_t>(x) * 4u;
            const float A = rad_inv255(p[3]);
            const float factor = (A != 0.0f) ? (1.0f / A) : 1.0f;

            for (int c = 0; c < 3; ++c) {
                const float lin = rad_float_from_bits(kRadSrgbDecodeBits[p[c]]);
                volatile float v = lin * factor;
                float val = v;

                if (!(val >= kRadMinLinear)) {
                    val = 0.0f;
                }
                p[c] = rad_srgb_encode_float(val);
            }
            p[3] = rad_alpha_round(A);
        }
    };

    auto blend3_row = [&](const uint8_t* cur, const uint8_t* alt, uint8_t* dst) {
        for (uint32_t i = 0; i < row_bytes; ++i) {
            const uint32_t v = 3u * static_cast<uint32_t>(cur[i]) + static_cast<uint32_t>(alt[i]);
            dst[i] = static_cast<uint8_t>((v >> 2) & 0xffu);
        }
    };

    auto avg_row = [&](const uint8_t* a, const uint8_t* b, uint8_t* dst) {
        for (uint32_t i = 0; i < row_bytes; ++i) {
            const uint32_t v = static_cast<uint32_t>(a[i]) + static_cast<uint32_t>(b[i]);
            dst[i] = static_cast<uint8_t>((v >> 1) & 0xffu);
        }
    };

    auto in_row = [&](uint32_t y) -> const uint8_t* {
        return bgra + static_cast<size_t>(y) * bgra_stride;
    };

    auto out_row = [&](uint32_t y) -> uint8_t* {
        return bgra + static_cast<size_t>(y) * bgra_stride;
    };

    const int32_t last_row = static_cast<int32_t>(height) - (mode == 2u ? 1 : 0) - 1;
    const uint32_t nrows = static_cast<uint32_t>((last_row >> 1) + 1);
    std::vector<std::vector<uint8_t>> proc_rows(nrows);
    std::vector<uint8_t> scratch(row_bytes);
    std::vector<uint8_t> scratch2(row_bytes);

    for (uint32_t k = 0; k < nrows; ++k) {
        uint32_t pri;
        uint32_t alt;

        if (mode == 2u) {
            pri = 2u * k + 1u;
            alt = 2u * k;
        } else {
            pri = 2u * k;
            if (2u * k + 1u < height) {
                alt = 2u * k + 1u;
            } else if (2u * k != 0u) {
                alt = 2u * k - 1u;
            } else {
                alt = 0u;
            }
        }
        std::vector<uint8_t> p(row_bytes);

        if (pmode == 1) {
            premul_row(in_row(pri), p.data());
        } else {
            std::memcpy(p.data(), in_row(pri), row_bytes);
        }
        if (blend) {
            if (pmode == 1) {
                premul_row(in_row(alt), scratch2.data());
            } else {
                std::memcpy(scratch2.data(), in_row(alt), row_bytes);
            }
            blend3_row(p.data(), scratch2.data(), scratch.data());
            p.swap(scratch);
        }
        proc_rows[k] = std::move(p);
    }

    // Average odd rows from adjacent processed field rows.
    for (uint32_t k = 0; k < nrows; ++k) {
        if (k != 0u) {
            avg_row(proc_rows[k].data(), proc_rows[k - 1u].data(), scratch.data());

            if (pmode != 0) {
                unpremul_row(scratch.data());
            }
            std::memcpy(out_row(2u * k - 1u), scratch.data(), row_bytes);
        }
    }

    // Write primary rows (odd rows may be overwritten by the average above).
    for (uint32_t k = 0; k < nrows; ++k) {
        std::memcpy(scratch.data(), proc_rows[k].data(), row_bytes);

        if (pmode != 0) {
            unpremul_row(scratch.data());
        }
        const uint32_t dst_row = 2u * k;

        if (dst_row < height) {
            std::memcpy(out_row(dst_row), scratch.data(), row_bytes);
        }
    }

    if ((height & 1u) == 0u || mode == 2u) {
        const uint32_t r = static_cast<uint32_t>(last_row & ~1);

        if (r + 1u < height) {
            std::memcpy(out_row(r + 1u), out_row(r), row_bytes);
        }
        if ((height & 1u) != 0u && mode == 2u && r + 2u < height) {
            std::memcpy(out_row(r + 2u), out_row(r), row_bytes);
        }
    }
    (void)has_alpha;

    if (alpha_state != 0) {
        alpha_state = 1;
    }
}

void rad_apply_temporal_denoise_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    float strength,
    bool has_alpha,
    int32_t& alpha_state,
    RadTemporalDenoiseState& state,
    bool hdr_pq) {
    filter_linear(bgra, width, height, bgra_stride, [&](float* rgba) {
        rad_apply_temporal_denoise_float(
            rgba,
            width,
            height,
            width * 4u,
            strength,
            has_alpha,
            alpha_state,
            state,
            hdr_pq);
    });
}

void rad_apply_denoise_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    float strength,
    uint32_t radius,
    bool has_alpha,
    int32_t& alpha_state,
    bool hdr_pq) {
    if (rgba == nullptr || width == 0 || height == 0) {
        return;
    }

    int32_t R = 1;
    if (radius >= 1u) {
        R = static_cast<int32_t>(radius);
    }
    if (R > 8) {
        R = 8;
    }

    const float s_clamped = std::fmin(1.0f, std::fmax(0.001f, strength));
    volatile float scale = 64.0f / s_clamped;

    float table1[257];

    for (uint32_t i = 0; i <= 256u; ++i) {
        volatile float t = static_cast<float>(i) * 0.015625f;
        volatile float arg = (t * -0.5f) * t;
        table1[i] = runtime::expf(static_cast<float>(arg));
    }
    float table2[17];
    const float half_r = static_cast<float>(R) * 0.5f;
    volatile float sr = half_r * half_r;

    for (int32_t d = -R; d <= R; ++d) {
        const float ii = static_cast<float>(d * d);
        volatile float num = ii * -0.5f;
        volatile float arg = num / sr;
        table2[d + R] = runtime::expf(static_cast<float>(arg));
    }

    const float cap = hdr_pq ? 125.0f : 1.0f;
    volatile float factor_v = 1.0f / cap;
    const float factor = factor_v;
    float ent[866];
    ent[0] = cap;

    for (uint32_t i = 0; i <= 864u; ++i) {
        const uint32_t xb = 0x35800000u + (i << 18);
        float x = rad_float_from_bits(xb);
        x = std::min(x, cap);
        volatile float scaled = x * factor;
        x = hdr_pq ? rad_pq_oetf(scaled) : rad_srgb_oetf(scaled);
        ent[i + 1] = x;
    }
    rad_correct_table_end(ent);

    auto lookup = [&](float v) -> float {
        float x = std::fmax(v, rad_float_from_bits(0x35800000u));
        x = std::fmin(x, cap);
        const uint32_t bits = std::bit_cast<uint32_t>(x);
        const uint32_t idx = (bits >> 18) - 3424u;
        const int32_t low = static_cast<int32_t>(bits & 0x3ffffu);
        volatile float frac = static_cast<float>(low) * rad_float_from_bits(0x36800000u);
        const float t0 = ent[idx + 1];
        const float t1 = ent[idx + 2];
        volatile float diff = t1 - t0;
        volatile float prod = diff * frac;

        return static_cast<float>(prod) + t0;
    };

    const size_t n = static_cast<size_t>(width) * height;
    std::vector<float> orig(n * 4u);
    std::vector<float> P(n * 4u);

    for (uint32_t y = 0; y < height; ++y) {
        const float* row = rgba + static_cast<size_t>(y) * stride_floats;

        for (uint32_t x = 0; x < width; ++x) {
            const float* px = row + static_cast<size_t>(x) * 4u;
            float* o = orig.data() + (static_cast<size_t>(y) * width + x) * 4u;

            o[0] = px[0];
            o[1] = px[1];
            o[2] = px[2];
            o[3] = has_alpha ? px[3] : 1.0f;
        }
    }

    if (alpha_state == 1) {
        for (size_t i = 0; i < n; ++i) {
            float* o = orig.data() + i * 4u;
            const float A = o[3];

            for (int k = 0; k < 3; ++k) {
                volatile float v = o[k] * A;
                o[k] = (v >= kRadMinLinear) ? static_cast<float>(v) : 0.0f;
            }
        }
    }

    for (size_t i = 0; i < n; ++i) {
        const float* o = orig.data() + i * 4u;
        float* p = P.data() + i * 4u;

        p[0] = lookup(o[0]);
        p[1] = lookup(o[1]);
        p[2] = lookup(o[2]);
        p[3] = o[3];
    }
    // The fourth value adds up the weights. The alpha of a pixel is still in rgba when its
    // turn comes.
    for (size_t i = 0; i < n; ++i) {
        orig[i * 4u + 3u] = 1.0f;
    }

    const float difference_scale = scale;
    const auto last_x = static_cast<int32_t>(width) - 1;
    const auto last_y = static_cast<int32_t>(height) - 1;

    for (int32_t y = 0; y <= last_y; ++y) {
        float* px = rgba + static_cast<size_t>(y) * stride_floats;
        const float* center = P.data() + size_t{4} * width * static_cast<size_t>(y);
        const int32_t y0 = std::max(0, y - R);
        const int32_t y1 = std::min(last_y, y + R);

        for (int32_t x = 0; x <= last_x; ++x, px += 4, center += 4) {
            const int32_t x0 = std::max(0, x - R);
            const int32_t x1 = std::min(last_x, x + R);
            float sums[4] = {};

            for (int32_t yy = y0; yy <= y1; ++yy) {
                const float row_weight = table2[R + (yy - y)];
                const size_t first =
                    (static_cast<size_t>(yy) * width + static_cast<size_t>(x0)) * 4u;
                const float* shade = P.data() + first;
                const float* color = orig.data() + first;

                for (int32_t xx = x0; xx <= x1; ++xx, shade += 4, color += 4) {
                    const float difference = difference_scale
                        * std::max(
                                                 {std::fabs(shade[0] - center[0]),
                                                  std::fabs(shade[1] - center[1]),
                                                  std::fabs(shade[2] - center[2])});

                    if (!(difference < 256.0f)) {
                        continue;
                    }
                    const float weight = row_weight * table2[R + (xx - x)]
                        * table1[static_cast<int32_t>(difference)];

                    for (size_t c = 0; c < 4; ++c) {
                        sums[c] = sums[c] + weight * color[c];
                    }
                }
            }

            const float inverse = 1.0f / sums[3];
            const float alpha = has_alpha ? px[3] : 1.0f;
            const float factor_out = alpha != 0.0f ? 1.0f / alpha : 1.0f;

            for (size_t c = 0; c < 3; ++c) {
                px[c] = inverse * sums[c];

                if (alpha_state == 0) {
                    continue;
                }
                const float value = px[c] * factor_out;
                px[c] = value >= kRadMinLinear ? value : 0.0f;
            }
            px[3] = alpha;
        }
    }

    if (alpha_state != 0) {
        alpha_state = 1;
    }
}

void rad_apply_smooth_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    float percent,
    bool has_alpha,
    int32_t& alpha_state) {
    if (rgba == nullptr || width == 0 || height == 0) {
        return;
    }

    volatile float s_v = static_cast<float>(static_cast<double>(percent) / 100.0);
    float s = s_v;

    if (!(s >= 0.0f)) {
        s = 0.0f;
    }
    if (s > 0.99f) {
        s = 0.99f;
    }
    auto kernel = [&](float x) -> float {
        volatile float vv = (1.0f - s) * x;
        float av = vv;

        if (av < 0.0f) {
            av = -av;
        }
        if (av >= 1.0f) {
            if (av >= 2.0f) {
                return 0.0f;
            }
            volatile float t0 = static_cast<float>(av) * 0.5f;
            t0 = static_cast<float>(t0) - 2.5f;
            volatile float t1 = static_cast<float>(t0) * av;
            t1 = static_cast<float>(t1) + 4.0f;
            volatile float t2 = static_cast<float>(t1) * av;
            volatile float r = 2.0f - static_cast<float>(t2);

            return r;
        }
        volatile float t = static_cast<float>(av) * 1.5f;
        t = 2.5f - static_cast<float>(t);
        volatile float av_squared = static_cast<float>(av) * av;
        volatile float prod = static_cast<float>(t) * static_cast<float>(av_squared);
        volatile float r = 1.0f - static_cast<float>(prod);

        return r;
    };

    // The support of the kernel is
    // |d| * (1 - s) < 2.  Raw weights are stored as floats.
    // The kernel also crosses zero inside its support, as at distance 2 for 50 %.
    int32_t R = static_cast<int32_t>(std::ceil(2.0f / (1.0f - s)));
    while (R > 0 && kernel(static_cast<float>(R)) == 0.0f) {
        --R;
    }
    const size_t raw_count = static_cast<size_t>(2 * R + 1);
    std::vector<float> raw(raw_count);

    for (int32_t d = -R; d <= R; ++d) {
        raw[static_cast<size_t>(d + R)] = kernel(static_cast<float>(d));
    }
    // RAD adds up the raw weights in double, in order, and scales every entry
    // by 1/sum in double before rounding back to float.
    double sum_d = 0.0;
    for (float w : raw) {
        sum_d += static_cast<double>(w);
    }
    const double inv_sum = 1.0 / sum_d;
    std::vector<float> wn(raw_count);

    for (size_t i = 0; i < raw_count; ++i) {
        volatile double v = static_cast<double>(raw[i]) * inv_sum;
        wn[i] = static_cast<float>(v);
    }
    // Fold clamped taps into the source range for each output coordinate.
    // RAD takes the taps from the centre outwards (0, -1, +1, -2, +2, ...) and
    // adds a duplicate weight to the one already in its bucket, in float.
    const auto build_axis = [&](uint32_t dim) {
        ResampleAxis axis;
        axis.reserve(dim);
        const auto last = static_cast<int32_t>(dim) - 1;
        std::vector<float> weights;
        std::vector<bool> is_set;

        for (int32_t x = 0; x <= last; ++x) {
            const int32_t first = std::max(x - R, 0);
            weights.assign(static_cast<size_t>(std::min(x + R, last) - first) + 1u, 0.0f);
            is_set.assign(weights.size(), false);

            const auto put = [&](int32_t d) {
                const auto i = static_cast<size_t>(std::clamp(x + d, 0, last) - first);
                const float weight = wn[static_cast<size_t>(d + R)];
                weights[i] = is_set[i] ? weight + weights[i] : weight;
                is_set[i] = true;
            };
            put(0);

            for (int32_t d = 1; d <= R; ++d) {
                put(-d);
                put(d);
            }
            // RAD leaves out weights of zero at both ends.
            size_t begin = 0;
            size_t end = weights.size();

            while (end > 1 && weights[end - 1] == 0.0f) {
                --end;
            }
            while (begin + 1 < end && weights[begin] == 0.0f) {
                ++begin;
            }
            axis.add(
                first + static_cast<int32_t>(begin),
                std::span(weights).subspan(begin, end - begin));
        }

        return axis;
    };

    resample(
        width,
        build_axis(width),
        build_axis(height),
        true,
        float_rows(rgba, width, stride_floats, has_alpha && alpha_state == 1),
        [&](size_t y, const float* row) {
            std::copy_n(row, size_t{4} * width, rgba + y * stride_floats);
        });

    if (alpha_state != 0) {
        alpha_state = 2;
    }
}

void rad_apply_temporal_denoise_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    float strength,
    bool has_alpha,
    int32_t& alpha_state,
    RadTemporalDenoiseState& state,
    bool hdr_pq) {
    if (rgba == nullptr || width == 0 || height == 0) {
        return;
    }

    const int32_t pmode = alpha_state;
    volatile float sv = strength;
    float s = sv;

    if (!(s > 0.001f)) {
        s = 0.001f;
    }
    if (s > 1.0f) {
        s = 1.0f;
    }
    volatile float scale_v = 64.0f / s;
    const float scale = scale_v;

    float gauss[257];

    for (uint32_t i = 0; i <= 256u; ++i) {
        volatile float t = static_cast<float>(i) * 0.015625f;
        volatile float arg = (t * -0.5f) * t;
        gauss[i] = runtime::expf(static_cast<float>(arg));
    }
    const float maxv = hdr_pq ? 125.0f : 1.0f;
    float L[866];
    L[0] = maxv;
    const float inv_maxv = 1.0f / maxv;

    for (uint32_t k = 0; k <= 864u; ++k) {
        const uint32_t bits = 0x35800000u + (k << 18);
        float v = rad_float_from_bits(bits);

        if (v > maxv) {
            v = maxv;
        }
        volatile float x = v * inv_maxv;
        L[k + 1] = hdr_pq ? rad_pq_oetf(x) : rad_srgb_oetf(x);
    }
    rad_correct_table_end(L);

    auto lut_lookup = [&](float v) -> float {
        // What isn't a number counts as the lowest one.
        const float lowest = rad_float_from_bits(0x35800000u);
        const float x = std::min(v > lowest ? v : lowest, maxv);
        const uint32_t bits = std::bit_cast<uint32_t>(x);
        const int32_t idx = static_cast<int32_t>(bits >> 18) - 3424 + 1;
        const int32_t low = static_cast<int32_t>(bits & 0x3ffffu);
        volatile float frac = static_cast<float>(low) * rad_float_from_bits(0x36800000u);
        volatile float d = L[idx + 1] - L[idx];
        volatile float prod = d * frac;

        return static_cast<float>(prod) + L[idx];
    };

    const size_t n = static_cast<size_t>(width) * height;
    std::vector<float> cur(n * 4u);

    for (uint32_t y = 0; y < height; ++y) {
        const float* row = rgba + static_cast<size_t>(y) * stride_floats;

        for (uint32_t x = 0; x < width; ++x) {
            const float* px = row + static_cast<size_t>(x) * 4u;
            float* o = cur.data() + (static_cast<size_t>(y) * width + x) * 4u;

            o[0] = px[0];
            o[1] = px[1];
            o[2] = px[2];
            o[3] = has_alpha ? px[3] : 1.0f;
        }
    }

    if (pmode == 1) {
        for (size_t i = 0; i < n; ++i) {
            float* o = cur.data() + i * 4u;
            const float A = o[3];

            for (int c = 0; c < 3; ++c) {
                volatile float p = o[c] * A;
                o[c] = (p >= kRadMinLinear) ? static_cast<float>(p) : 0.0f;
            }
        }
    }
    const bool have_prev =
        state.width == width && state.height == height && state.previous.size() == n * 4u;

    if (have_prev) {
        std::vector<float> out(cur);
        const float* prev = state.previous.data();

        for (size_t i = 0; i < n; ++i) {
            const float* c = cur.data() + i * 4u;
            const float* p = prev + i * 4u;
            float fc[3];
            float fp[3];

            for (int k = 0; k < 3; ++k) {
                fc[k] = lut_lookup(c[k]);
                fp[k] = lut_lookup(p[k]);
            }
            float d = 0.0f;

            for (int k = 0; k < 3; ++k) {
                volatile float diff = fc[k] - fp[k];

                if (diff < 0.0f) {
                    diff = -diff;
                }
                if (diff > d) {
                    d = diff;
                }
            }
            volatile float df = d * scale;
            const int32_t idx = static_cast<int32_t>(df);

            if (idx < 256) {
                volatile float wv = 0.5f * gauss[idx];
                const float w = wv;
                float* o = out.data() + i * 4u;

                for (int k = 0; k < 3; ++k) {
                    volatile float dp = p[k] - c[k];
                    volatile float wd = w * dp;
                    o[k] = c[k] + static_cast<float>(wd);
                }
                o[3] = c[3];
            }
        }
        cur.swap(out);
    }
    state.width = width;
    state.height = height;
    state.previous = cur;

    if (pmode != 0) {
        for (size_t i = 0; i < n; ++i) {
            float* p = cur.data() + i * 4u;
            const float A = p[3];
            const float factor = (A != 0.0f) ? (1.0f / A) : 1.0f;

            for (int c = 0; c < 3; ++c) {
                volatile float v = p[c] * factor;
                p[c] = (v >= kRadMinLinear) ? static_cast<float>(v) : 0.0f;
            }
        }
    }

    for (uint32_t y = 0; y < height; ++y) {
        float* row = rgba + static_cast<size_t>(y) * stride_floats;

        for (uint32_t x = 0; x < width; ++x) {
            const float* p = cur.data() + (static_cast<size_t>(y) * width + x) * 4u;
            float* px = row + static_cast<size_t>(x) * 4u;

            px[0] = p[0];
            px[1] = p[1];
            px[2] = p[2];
            px[3] = has_alpha ? p[3] : 1.0f;
        }
    }

    if (alpha_state != 0) {
        alpha_state = 1;
    }
}

void rad_apply_deinterlace_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    uint32_t option,
    bool has_alpha,
    int32_t& alpha_state) {
    if (rgba == nullptr || width == 0 || height < 2) {
        return;
    }

    const uint32_t mode = option & 7u;
    const bool blend = (option & 8u) != 0;

    if (mode != 1u && mode != 2u) {
        return;
    }

    const int32_t pmode = alpha_state;
    const size_t row_floats = static_cast<size_t>(width) * 4u;

    auto premul_row = [&](float* row) {
        for (uint32_t x = 0; x < width; ++x) {
            float* p = row + static_cast<size_t>(x) * 4u;
            const float A = p[3];

            for (int c = 0; c < 3; ++c) {
                volatile float v = p[c] * A;
                p[c] = (v >= kRadMinLinear) ? static_cast<float>(v) : 0.0f;
            }
        }
    };

    auto unpremul_row = [&](float* row) {
        for (uint32_t x = 0; x < width; ++x) {
            float* p = row + static_cast<size_t>(x) * 4u;
            const float A = p[3];
            const float factor = (A != 0.0f) ? (1.0f / A) : 1.0f;

            for (int c = 0; c < 3; ++c) {
                volatile float v = p[c] * factor;
                p[c] = (v >= kRadMinLinear) ? static_cast<float>(v) : 0.0f;
            }
        }
    };

    auto load_row = [&](uint32_t k, std::vector<float>& out) {
        out.resize(row_floats);
        uint32_t pri;
        uint32_t alt;

        if (mode == 2u) {
            pri = 2u * k + 1u;
            alt = 2u * k;
        } else {
            pri = 2u * k;
            if (2u * k + 1u < height) {
                alt = 2u * k + 1u;
            } else if (2u * k != 0u) {
                alt = 2u * k - 1u;
            } else {
                alt = 0u;
            }
        }
        const float* src = rgba + static_cast<size_t>(pri) * stride_floats;
        std::memcpy(out.data(), src, row_floats * sizeof(float));

        if (!has_alpha) {
            for (uint32_t x = 0; x < width; ++x) {
                out[static_cast<size_t>(x) * 4u + 3u] = 1.0f;
            }
        }
        if (pmode == 1) {
            premul_row(out.data());
        }
        if (blend) {
            std::vector<float> altrow(row_floats);
            const float* asrc = rgba + static_cast<size_t>(alt) * stride_floats;
            std::memcpy(altrow.data(), asrc, row_floats * sizeof(float));

            if (!has_alpha) {
                for (uint32_t x = 0; x < width; ++x) {
                    altrow[static_cast<size_t>(x) * 4u + 3u] = 1.0f;
                }
            }
            if (pmode == 1) {
                premul_row(altrow.data());
            }
            for (size_t i = 0; i < row_floats; ++i) {
                volatile float v = (out[i] * 3.0f + altrow[i]) * 0.25f;
                out[i] = v;
            }
        }
    };

    const int32_t last_row = static_cast<int32_t>(height) - (mode == 2u ? 1 : 0) - 1;
    const uint32_t nrows = static_cast<uint32_t>((last_row >> 1) + 1);
    std::vector<std::vector<float>> proc_rows(nrows);

    for (uint32_t k = 0; k < nrows; ++k) {
        load_row(k, proc_rows[k]);
    }
    std::vector<float> scratch(row_floats);

    // Average odd rows from adjacent processed primaries.
    for (uint32_t k = 1; k < nrows; ++k) {
        for (size_t i = 0; i < row_floats; ++i) {
            volatile float v = (proc_rows[k][i] + proc_rows[k - 1u][i]) * 0.5f;
            scratch[i] = v;
        }
        if (pmode != 0) {
            unpremul_row(scratch.data());
        }
        float* dst = rgba + static_cast<size_t>(2u * k - 1u) * stride_floats;
        std::memcpy(dst, scratch.data(), row_floats * sizeof(float));
    }

    // Write primary rows.
    for (uint32_t k = 0; k < nrows; ++k) {
        std::memcpy(scratch.data(), proc_rows[k].data(), row_floats * sizeof(float));

        if (pmode != 0) {
            unpremul_row(scratch.data());
        }
        const uint32_t dst_row = 2u * k;

        if (dst_row < height) {
            float* dst = rgba + static_cast<size_t>(dst_row) * stride_floats;
            std::memcpy(dst, scratch.data(), row_floats * sizeof(float));
        }
    }

    if ((height & 1u) == 0u || mode == 2u) {
        const uint32_t r = static_cast<uint32_t>(last_row & ~1);

        if (r + 1u < height) {
            std::memcpy(
                rgba + static_cast<size_t>(r + 1u) * stride_floats,
                rgba + static_cast<size_t>(r) * stride_floats,
                row_floats * sizeof(float));
        }
        if ((height & 1u) != 0u && mode == 2u && r + 2u < height) {
            std::memcpy(
                rgba + static_cast<size_t>(r + 2u) * stride_floats,
                rgba + static_cast<size_t>(r) * stride_floats,
                row_floats * sizeof(float));
        }
    }

    if (alpha_state != 0) {
        alpha_state = 1;
    }
}

void rad_final_alpha_stage_bgra(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    bool has_alpha,
    int32_t alpha_state,
    const RadInputOptions& options) {
    if (!has_alpha || alpha_state == 0) {
        return;
    }
    const bool run = options.premul_out ? (alpha_state != 2) : (alpha_state == 2);

    if (!run) {
        return;
    }
    const bool premul = options.premul_out;

    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = bgra + static_cast<size_t>(y) * bgra_stride;

        for (uint32_t x = 0; x < width; ++x) {
            uint8_t* px = row + static_cast<size_t>(x) * 4u;
            float p[4];

            p[0] = rad_float_from_bits(kRadSrgbDecodeBits[px[0]]);
            p[1] = rad_float_from_bits(kRadSrgbDecodeBits[px[1]]);
            p[2] = rad_float_from_bits(kRadSrgbDecodeBits[px[2]]);
            p[3] = rad_inv255(px[3]);

            if (premul) {
                rad_float_premul(p);
            } else {
                rad_float_unpremul(p);
            }

            px[0] = rad_srgb_encode_float(p[0]);
            px[1] = rad_srgb_encode_float(p[1]);
            px[2] = rad_srgb_encode_float(p[2]);
            px[3] = rad_float_alpha_encode(p[3]);
        }
    }
}

}  // namespace bink2
