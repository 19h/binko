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
#include "video/input_normalize/hdr_tables.hpp"

#include "core/float_to_int.hpp"
#include "core/runtime_math.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace bink2 {
using namespace input_normalize_detail;

namespace {

inline float hdr_f32(uint32_t bits) noexcept {
    return std::bit_cast<float>(bits);
}

inline uint8_t hdr_round_byte(float v) noexcept {
    volatile float scaled = v * 255.0f;
    volatile float x = scaled + 0.5f;

    // Values that do not fit in 32 bits become the lowest number, thus 0 and not 255.
    return static_cast<uint8_t>(std::clamp(to_int32(double{x}), 0, 255));
}

// PQ(nits/10000) in float32.
inline float hdr_pq_nits_float(uint32_t nits) noexcept {
    volatile float y = static_cast<float>(nits) * hdr_f32(0x38d1b717u);  // 0.0001f
    volatile float p =
        runtime::powf(static_cast<float>(y), hdr_f32(0x3e232000u));      // 0.1593017578125f
    volatile float n0 = static_cast<float>(p) * hdr_f32(0x4196d000u);    // 18.8515625f
    volatile float num = static_cast<float>(n0) + hdr_f32(0x3f560000u);  // 0.8359375f
    volatile float d0 = static_cast<float>(p) * hdr_f32(0x41958000u);    // 18.6875f
    volatile float den = static_cast<float>(d0) + 1.0f;
    volatile float base = static_cast<float>(num) / static_cast<float>(den);
    volatile float q = runtime::powf(static_cast<float>(base), hdr_f32(0x429db000u));  // 78.84375f

    return static_cast<float>(q);
}

inline float hdr_pq_lookup_impl(float v) noexcept {
    float x = std::fminf(std::fmaxf(v, hdr_f32(0x2e800000u)), 1.0f);
    const uint32_t bits = std::bit_cast<uint32_t>(x);
    const uint32_t idx = (bits >> 18) - 2976u;
    const float lo = hdr_f32(kRadHdrPqTableBits[idx]);
    const float hi = hdr_f32(kRadHdrPqTableBits[idx + 1u]);
    volatile float frac = static_cast<float>(bits & 0x3FFFFu) * hdr_f32(0x36800000u);
    volatile float diff = hi - lo;
    volatile float prod = diff * frac;

    return static_cast<float>(prod + lo);
}

// Does the RAD 2x2 chroma averaging and writes one Cr/Cb sample. The four
// samples are ordered (x0,y0), (x1,y0), (x0,y1), (x1,y1); edge blocks
// duplicate the last row/column.
struct HdrLmsPq {
    float l;
    float m;
    float s;
};

inline void hdr_chroma_block(
    const HdrLmsPq& p0,
    const HdrLmsPq& p1,
    const HdrLmsPq& p2,
    const HdrLmsPq& p3,
    uint8_t a0,
    uint8_t a1,
    uint8_t a2,
    uint8_t a3,
    bool alpha_weight,
    float a_quarter,
    float c_off,
    float b_quarter,
    float d_off,
    uint8_t& out_cr,
    uint8_t& out_cb) noexcept {
    float lsum;
    float msum;
    float ssum;
    const int32_t sum_a = static_cast<int32_t>(a0) + a1 + a2 + a3;

    if (alpha_weight && sum_a > 0 && !(a0 == a1 && a0 == a2 && a0 == a3)) {
        const float w0 = static_cast<float>(a0);
        const float w1 = static_cast<float>(a1);
        const float w2 = static_cast<float>(a2);
        const float w3 = static_cast<float>(a3);

        volatile float l0 = w1 * p1.l;
        volatile float l1 = w0 * p0.l;
        volatile float l2 = w2 * p2.l;
        volatile float l3 = w3 * p3.l;
        volatile float ls = static_cast<float>(l0 + l1);
        ls = static_cast<float>(ls + l2);
        ls = static_cast<float>(ls + l3);

        volatile float m0 = w1 * p1.m;
        volatile float m1 = w0 * p0.m;
        volatile float m2 = w2 * p2.m;
        volatile float m3 = w3 * p3.m;
        volatile float ms = static_cast<float>(m0 + m1);
        ms = static_cast<float>(ms + m2);
        ms = static_cast<float>(ms + m3);

        volatile float s0 = w1 * p1.s;
        volatile float s1 = w0 * p0.s;
        volatile float s2 = w2 * p2.s;
        volatile float s3 = w3 * p3.s;
        volatile float ss = static_cast<float>(s0 + s1);
        ss = static_cast<float>(ss + s2);
        ss = static_cast<float>(ss + s3);

        volatile float scale = 4.0f / static_cast<float>(sum_a);
        lsum = static_cast<float>(ls * scale);
        msum = static_cast<float>(ms * scale);
        ssum = static_cast<float>(ss * scale);
    } else {
        volatile float ls = p1.l + p0.l;
        ls = static_cast<float>(ls + p2.l);
        ls = static_cast<float>(ls + p3.l);

        volatile float ms = p1.m + p0.m;
        ms = static_cast<float>(ms + p2.m);
        ms = static_cast<float>(ms + p3.m);

        volatile float ss = p1.s + p0.s;
        ss = static_cast<float>(ss + p2.s);
        ss = static_cast<float>(ss + p3.s);

        lsum = ls;
        msum = ms;
        ssum = ss;
    }

    volatile float ct0 = lsum * 1.6137695f;
    volatile float ct1 = msum * 3.3234863f;
    volatile float ct2 = ct0 - ct1;
    volatile float ct3 = ssum * 1.7097168f;
    volatile float ct = static_cast<float>(ct2 + ct3);

    volatile float cp0 = lsum * 4.378174f;
    volatile float cp1 = msum * 4.2456055f;
    volatile float cp2 = cp0 - cp1;
    volatile float cp3 = ssum * 0.13256836f;
    volatile float cp = static_cast<float>(cp2 - cp3);

    volatile float cr = static_cast<float>(ct * a_quarter) + c_off;
    volatile float cb = static_cast<float>(cp * b_quarter) + d_off;

    out_cr = hdr_round_byte(cr);
    out_cb = hdr_round_byte(cb);
}

template<typename PixelFn>
void hdr_convert_planes_impl(
    uint32_t width,
    uint32_t height,
    PixelFn pixel,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint8_t* out_alpha,
    uint8_t* out_h,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadHdrConvertOptions& options) {
    if (width == 0 || height == 0) {
        return;
    }

    const RadHdrCalibration cal = rad_hdr_calibration(options.nits);
    const float a_quarter = cal.a * 0.25f;
    const float b_quarter = cal.b * 0.25f;
    const size_t count = static_cast<size_t>(width) * height;
    std::vector<HdrLmsPq> pq(count);
    std::vector<uint8_t> alpha_bytes(count, 0u);

    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            float r;
            float g;
            float b;
            float a;

            pixel(x, y, r, g, b, a);

            if (r < 0.0f) {
                r = 0.0f;
            }
            if (g < 0.0f) {
                g = 0.0f;
            }
            if (b < 0.0f) {
                b = 0.0f;
            }

            volatile float l0 = r * 0.003296875f;
            volatile float l1 = g * 0.004191406f;
            volatile float l2 = b * 0.00051171874f;
            volatile float lv = static_cast<float>(static_cast<float>(l0 + l1) + l2);

            volatile float m0 = g * 0.005763672f;
            volatile float m1 = r * 0.0013339844f;
            volatile float m2 = b * 0.0009023438f;
            volatile float mv = static_cast<float>(static_cast<float>(m0 + m1) + m2);

            volatile float s0 = g * 0.0006035156f;
            volatile float s1 = r * 0.00019335937f;
            volatile float s2 = b * 0.007203125f;
            volatile float sv = static_cast<float>(static_cast<float>(s0 + s1) + s2);

            const HdrLmsPq vp{
                hdr_pq_lookup_impl(lv),
                hdr_pq_lookup_impl(mv),
                hdr_pq_lookup_impl(sv)};
            const size_t idx = static_cast<size_t>(y) * width + x;
            pq[idx] = vp;
            volatile float yf = (vp.m + vp.l) * cal.inv_pq;

            out_y[static_cast<size_t>(y) * out_y_stride + x] = hdr_round_byte(yf);

            if (out_h != nullptr) {
                volatile float hf = yf - 1.0f;
                out_h[static_cast<size_t>(y) * out_y_stride + x] = hdr_round_byte(hf);
            }
            if (options.has_alpha) {
                alpha_bytes[idx] = hdr_round_byte(a);

                if (out_alpha != nullptr) {
                    out_alpha[static_cast<size_t>(y) * out_y_stride + x] = alpha_bytes[idx];
                }
            }
        }
    }

    const uint32_t cw = (width + 1u) >> 1;
    const uint32_t ch = (height + 1u) >> 1;

    for (uint32_t cy = 0; cy < ch; ++cy) {
        const uint32_t y0 = cy * 2u;
        const uint32_t y1 = (y0 + 1u < height) ? (y0 + 1u) : y0;
        uint8_t* cr_row = out_cr + static_cast<size_t>(cy) * out_c_stride;
        uint8_t* cb_row = out_cb + static_cast<size_t>(cy) * out_c_stride;

        for (uint32_t cx = 0; cx < cw; ++cx) {
            const uint32_t x0 = cx * 2u;
            const uint32_t x1 = (x0 + 1u < width) ? (x0 + 1u) : x0;
            const size_t i0 = static_cast<size_t>(y0) * width + x0;
            const size_t i1 = static_cast<size_t>(y0) * width + x1;
            const size_t i2 = static_cast<size_t>(y1) * width + x0;
            const size_t i3 = static_cast<size_t>(y1) * width + x1;

            hdr_chroma_block(
                pq[i0],
                pq[i1],
                pq[i2],
                pq[i3],
                alpha_bytes[i0],
                alpha_bytes[i1],
                alpha_bytes[i2],
                alpha_bytes[i3],
                options.has_alpha && options.alpha_weight,
                a_quarter,
                cal.c,
                b_quarter,
                cal.d,
                cr_row[cx],
                cb_row[cx]);
        }
    }
}

}  // namespace

uint32_t rad_clamp_hdr_nits(uint32_t nits) {
    if (nits < 80u) {
        return 80u;
    }
    if (nits > 10000u) {
        return 10000u;
    }

    return nits;
}

RadHdrCalibration rad_hdr_calibration(uint32_t nits) {
    const uint32_t clamped = rad_clamp_hdr_nits(nits);
    const uint32_t row = clamped / 10u - 8u;
    const uint32_t* t = kRadHdrCalibrationBits + static_cast<size_t>(row) * 4u;
    RadHdrCalibration cal;

    cal.nits = clamped;
    cal.a = hdr_f32(t[0]);
    cal.b = hdr_f32(t[1]);
    cal.c = hdr_f32(t[2]);
    cal.d = hdr_f32(t[3]);
    cal.inv_pq = 1.0f / hdr_pq_nits_float(clamped);

    return cal;
}

RadHdrMetadata rad_hdr_metadata(uint32_t nits) {
    const RadHdrCalibration cal = rad_hdr_calibration(nits);
    RadHdrMetadata md{};
    volatile float pq = hdr_pq_nits_float(cal.nits);
    volatile float h0a = pq * 0.5f;
    volatile float h0b = h0a * 32767.0f;
    volatile float h0c = h0b + 0.5f;
    int h0 = static_cast<int>(h0c);

    if (h0 > 32767) {
        h0 = 32767;
    }

    volatile float inv_a = 1.0f / cal.a;
    volatile float inv_b = 1.0f / cal.b;
    volatile float h1f = inv_a * 32767.0f;
    volatile float h1r = h1f + 0.5f;
    int h1 = static_cast<int>(h1r);

    if (h1 > 32767) {
        h1 = 32767;
    }

    volatile float h2f = inv_b * 32767.0f;
    volatile float h2r = h2f + 0.5f;
    int h2 = static_cast<int>(h2r);

    if (h2 > 32767) {
        h2 = 32767;
    }

    volatile float h3a = cal.c * inv_a;
    volatile float h3b = h3a * 32767.0f;
    volatile float h3r = h3b + 0.5f;
    int h3 = static_cast<int>(h3r);

    if (h3 > 32767) {
        h3 = 32767;
    }

    volatile float h4a = cal.d * inv_b;
    volatile float h4b = h4a * 32767.0f;
    volatile float h4r = h4b + 0.5f;
    int h4 = static_cast<int>(h4r);

    if (h4 > 32767) {
        h4 = 32767;
    }

    md.values[0] = static_cast<int16_t>(h0);
    md.values[1] = static_cast<int16_t>(h1);
    md.values[2] = static_cast<int16_t>(h2);
    md.values[3] = static_cast<int16_t>(-h3);
    md.values[4] = static_cast<int16_t>(-h4);
    md.values[5] = static_cast<int16_t>(cal.nits);

    return md;
}

float rad_hdr_pq_oetf(float linear_scaled) {
    return rad_pq_oetf(linear_scaled);
}

float rad_hdr_pq_eotf(float pq) {
    return rad_pq_eotf(pq);
}

float rad_hdr_pq_lookup(float linear_scaled) {
    return hdr_pq_lookup_impl(linear_scaled);
}

float rad_hdr_bink_curve(uint32_t i) {
    // RAD's curve agrees with this mix of precisions for all 4,096 inputs.
    static const std::vector<float> table = [] {
        constexpr float kInverseM1 = 6.2773948f;
        constexpr float kInverseM2 = 0.012683313f;
        std::vector<float> t(4096);

        for (size_t k = 0; k < t.size(); ++k) {
            const float p = static_cast<float>(
                runtime::pow(static_cast<double>(k) / 4096.0, double{kInverseM2}));
            const float below = static_cast<float>(18.8515625 - 18.6875 * p);

            t[k] = static_cast<float>(
                runtime::pow(std::max(double{p} - 0.8359375, 0.0) / below, double{kInverseM1}));
        }

        return t;
    }();

    return table[i];
}

std::vector<float> rad_hdr_bink_to_float(
    const FramePlaneSet& planes,
    uint32_t width,
    uint32_t height,
    std::span<const float, 5> calibration) {
    constexpr float kByte = 0.003921569f;
    const auto linear = [](float x) {
        const int i = static_cast<int>(std::max(0.0f, x) * 4096.0f + 0.5f);

        return rad_hdr_bink_curve(static_cast<uint32_t>(std::min(i, 4095))) * 125.0f;
    };
    std::vector<float> rgba(size_t{width} * height * 4u);
    float* out = rgba.data();

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* const luma = planes.y.row(y);
        const uint8_t* const extra = planes.hdr.row(y);
        const uint8_t* const cr = planes.cr.row(y / 2u);
        const uint8_t* const cb = planes.cb.row(y / 2u);
        const uint8_t* const alpha = planes.alpha.buffer != nullptr ? planes.alpha.row(y) : nullptr;

        for (uint32_t x = 0; x < width; ++x, out += 4) {
            const float i =
                (static_cast<float>(extra[x]) * kByte + static_cast<float>(luma[x]) * kByte)
                * calibration[0];
            const float t =
                static_cast<float>(cr[x / 2u]) * kByte * calibration[1] + calibration[3];
            const float p =
                static_cast<float>(cb[x / 2u]) * kByte * calibration[2] + calibration[4];

            const float l = linear((t * 0.008609037f + i) + p * 0.111029625f);
            const float m = linear((i - t * 0.008609037f) - p * 0.111029625f);
            const float s = linear((t * 0.56003135f + i) - p * 0.32062718f);

            out[0] = (l * 3.4366066f - m * 2.506452f) + s * 0.06984542f;
            out[1] = (m * 1.9836005f - l * 0.79132956f) - s * 0.19227089f;
            out[2] = (l * -0.0259499f - m * 0.098913714f) + s * 1.1248636f;
            out[3] = alpha != nullptr ? static_cast<float>(alpha[x]) * kByte : 1.0f;
        }
    }

    return rgba;
}

uint32_t rad_hdr_auto_nits(float max_linear_component) {
    if (!(max_linear_component != 0.0f)) {
        return 0u;
    }
    volatile float m80 = max_linear_component * hdr_f32(0x42a00000u);  // 80.0f

    if (!(m80 > hdr_f32(0x42a1999au))) {
        return 80u;  // > 80.8f
    }
    volatile float capped = std::fminf(hdr_f32(0x461c4000u), static_cast<float>(m80));
    volatile float a = static_cast<float>(capped) * hdr_f32(0x3f7d7721u);  // 0.990099
    volatile float b = static_cast<float>(a) + hdr_f32(0x43f9ffdfu);       // 499.999
    volatile float c = static_cast<float>(b) * hdr_f32(0x3b03126fu);       // 0.002
    int n = static_cast<int>(c) * 500;

    if (n < 1000) {
        n = 1000;
    }
    if (n > 10000) {
        n = 10000;
    }

    return static_cast<uint32_t>(n);
}

float rad_hdr_max_linear(
    const float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats) {
    float maxv = 0.0f;

    if (rgba == nullptr) {
        return maxv;
    }
    for (uint32_t y = 0; y < height; ++y) {
        const float* row = rgba + static_cast<size_t>(y) * stride_floats;

        for (uint32_t x = 0; x < width; ++x) {
            const float* p = row + static_cast<size_t>(x) * 4u;

            if (p[0] > maxv) {
                maxv = p[0];
            }
            if (p[1] > maxv) {
                maxv = p[1];
            }
            if (p[2] > maxv) {
                maxv = p[2];
            }
        }
    }

    return maxv;
}

void rad_convert_float_rgb_to_hdr(
    const float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint8_t* out_alpha,
    uint8_t* out_h,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadHdrConvertOptions& options) {
    if (rgba == nullptr || out_y == nullptr || out_cr == nullptr || out_cb == nullptr) {
        return;
    }

    auto pixel = [rgba,
                  stride_floats](uint32_t x, uint32_t y, float& r, float& g, float& b, float& a) {
        const float* p =
            rgba + static_cast<size_t>(y) * stride_floats + static_cast<size_t>(x) * 4u;

        r = p[0];
        g = p[1];
        b = p[2];
        a = p[3];
    };

    hdr_convert_planes_impl(
        width,
        height,
        pixel,
        out_y,
        out_cr,
        out_cb,
        out_alpha,
        out_h,
        out_y_stride,
        out_c_stride,
        options);
}

void rad_normalize_float_to_hdr(
    const float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint8_t* out_alpha,
    uint8_t* out_h,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadHdrConvertOptions& options) {
    if (rgba == nullptr || width == 0 || height == 0) {
        return;
    }

    std::vector<float> tmp(static_cast<size_t>(width) * height * 4u);

    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(
            tmp.data() + static_cast<size_t>(y) * width * 4u,
            rgba + static_cast<size_t>(y) * stride_floats,
            static_cast<size_t>(width) * 4u * sizeof(float));
    }
    float matrix[9];

    if (!options.skip_color_matrix
        && rad_exr_color_matrix(
            options.force_rec709,
            options.use_chromaticities,
            options.chromaticities,
            matrix)) {
        sdr_apply_matrix_rgba(tmp.data(), width, height, width * 4u, matrix);
    }
    rad_apply_hdr_alpha_float(tmp.data(), width, height, width * 4u, options);

    if (options.max_linear != nullptr) {
        *options.max_linear = std::max(
            *options.max_linear,
            rad_hdr_max_linear(tmp.data(), width, height, width * 4u));
    }

    rad_convert_float_rgb_to_hdr(
        tmp.data(),
        width,
        height,
        width * 4u,
        out_y,
        out_cr,
        out_cb,
        out_alpha,
        out_h,
        out_y_stride,
        out_c_stride,
        options);
}

void rad_convert_bgra8_to_hdr(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint8_t* out_alpha,
    uint8_t* out_h,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadHdrConvertOptions& options) {
    if (bgra == nullptr || out_y == nullptr || out_cr == nullptr || out_cb == nullptr) {
        return;
    }

    std::vector<uint8_t> tmp;
    const uint8_t* src = bgra;
    uint32_t stride = bgra_stride;

    if (options.has_alpha
        && ((options.premul_in && !options.premul_out)
            || (options.premul_out && !options.premul_in))) {
        tmp.resize(static_cast<size_t>(width) * height * 4u);

        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(
                tmp.data() + static_cast<size_t>(y) * width * 4u,
                bgra + static_cast<size_t>(y) * bgra_stride,
                static_cast<size_t>(width) * 4u);
        }
        rad_apply_hdr_alpha_bgra8(tmp.data(), width, height, width * 4u, options);
        src = tmp.data();
        stride = width * 4u;
    }

    auto pixel = [src, stride](uint32_t x, uint32_t y, float& r, float& g, float& b, float& a) {
        const uint8_t* p = src + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4u;
        const float bl = rad_srgb_decode_bits(p[0]);
        const float gl = rad_srgb_decode_bits(p[1]);
        const float rl = rad_srgb_decode_bits(p[2]);

        r = sdr_matrix_component(rl, gl, bl, kRec709ToRec2020, 0);
        g = sdr_matrix_component(rl, gl, bl, kRec709ToRec2020, 1);
        b = sdr_matrix_component(rl, gl, bl, kRec709ToRec2020, 2);
        a = static_cast<float>(p[3]) * 0.003921569f;
    };

    hdr_convert_planes_impl(
        width,
        height,
        pixel,
        out_y,
        out_cr,
        out_cb,
        out_alpha,
        out_h,
        out_y_stride,
        out_c_stride,
        options);
}

}  // namespace bink2
