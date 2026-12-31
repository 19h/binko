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

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace bink2 {
using namespace input_normalize_detail;

namespace {

// 3x3 double helpers in RAD's order of operations.
bool hdr_mat3_inverse(const double m[9], double out[9]) noexcept {
    // Cofactors of the first row of m.
    const double cofactor00 = m[8] * m[4] - m[7] * m[5];
    const double cofactor01 = m[6] * m[5] - m[8] * m[3];
    const double cofactor02 = m[7] * m[3] - m[6] * m[4];

    const double det = (cofactor01 * m[1] + cofactor00 * m[0]) + cofactor02 * m[2];
    if (det > -1.0e-12 && det < 1.0e-12) {
        return false;
    }
    const double inv = 1.0 / det;

    out[0] = inv * cofactor00;
    out[1] = (m[7] * m[2] - m[8] * m[1]) * inv;
    out[2] = (m[5] * m[1] - m[4] * m[2]) * inv;
    out[3] = inv * cofactor01;
    out[4] = (m[8] * m[0] - m[6] * m[2]) * inv;
    out[5] = (m[3] * m[2] - m[5] * m[0]) * inv;
    out[6] = inv * cofactor02;
    out[7] = (m[6] * m[1] - m[7] * m[0]) * inv;
    out[8] = (m[4] * m[0] - m[3] * m[1]) * inv;

    return true;
}

void hdr_mat3_mul(double out[9], const double a[9], const double b[9]) noexcept {
    for (int i = 0; i < 3; ++i) {
        const int ri = i * 3;

        for (int j = 0; j < 3; ++j) {
            out[ri + j] = (a[ri + 1] * b[3 + j] + a[ri] * b[j]) + a[ri + 2] * b[6 + j];
        }
    }
}

bool hdr_rgb_to_xyz_matrix(const float c[8], double out[9]) noexcept {
    for (int i = 0; i < 8; ++i) {
        if (c[i] <= -4.0f || c[i] >= 4.0f) {
            return false;
        }
    }
    if (c[7] < 0.001f) {
        return false;
    }

    const double rx = c[0];
    const double ry = c[1];
    const double gx = c[2];
    const double gy = c[3];
    const double bx = c[4];
    const double by = c[5];
    const double wx = c[6];
    const double wy = c[7];
    double prim[9];

    prim[0] = rx;
    prim[3] = ry;
    prim[6] = 1.0 - rx - ry;
    prim[1] = gx;
    prim[4] = gy;
    prim[7] = 1.0 - gx - gy;
    prim[2] = bx;
    prim[5] = by;
    prim[8] = 1.0 - bx - by;
    double inv[9];

    if (!hdr_mat3_inverse(prim, inv)) {
        return false;
    }
    const double wxr = wx / wy;
    const double wxb = (1.0 - wx - wy) / wy;
    const double s0 = (wxr * inv[0] + inv[1]) + wxb * inv[2];
    const double s1 = (wxr * inv[3] + inv[4]) + wxb * inv[5];
    const double s2 = (wxr * inv[6] + inv[7]) + inv[8] * wxb;

    out[0] = rx * s0;
    out[1] = gx * s1;
    out[2] = bx * s2;
    out[3] = ry * s0;
    out[4] = gy * s1;
    out[5] = by * s2;
    out[6] = (1.0 - rx - ry) * s0;
    out[7] = (1.0 - gx - gy) * s1;
    out[8] = (1.0 - bx - by) * s2;

    return true;
}

constexpr double kHdrBradford[9] = {
    0.8951,
    0.2664,
    -0.1614,
    -0.7502,
    1.7135,
    0.0367,
    0.0389,
    -0.0685,
    1.0296,
};

// RAD float alpha transform (used by the plain SDR float path).
inline void sdr_apply_alpha_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    bool has_alpha,
    bool premul_in,
    bool premul_out) noexcept {
    if (rgba == nullptr || !has_alpha) {
        return;
    }

    const bool unpremul = premul_in && !premul_out;
    const bool premul = premul_out && !premul_in;

    if (!unpremul && !premul) {
        return;
    }

    for (uint32_t y = 0; y < height; ++y) {
        float* row = rgba + static_cast<size_t>(y) * stride_floats;

        for (uint32_t x = 0; x < width; ++x) {
            float* p = row + static_cast<size_t>(x) * 4u;
            const float a = p[3];
            float factor;

            if (unpremul) {
                factor = (a != 0.0f) ? (1.0f / a) : 1.0f;
            } else {
                factor = a;
            }
            for (int c = 0; c < 3; ++c) {
                volatile float v = p[c] * factor;
                p[c] = (v >= kRadMinLinear) ? static_cast<float>(v) : 0.0f;
            }
        }
    }
}

// RAD alpha byte rule (0..1 clamp, +0.5, truncate). Not a number gives 0.
inline uint8_t sdr_alpha_byte(float a) noexcept {
    if (a >= 1.0f) {
        return 255u;
    }
    if (!(a > 0.0f)) {
        return 0u;
    }
    volatile float x = a * 255.0f;
    x = static_cast<float>(x) + 0.5f;

    return static_cast<uint8_t>(static_cast<int32_t>(x));
}

}  // namespace

namespace input_normalize_detail {

void sdr_apply_matrix_rgba(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    const float m[9]) noexcept {
    for (uint32_t y = 0; y < height; ++y) {
        float* row = rgba + static_cast<size_t>(y) * stride_floats;

        for (uint32_t x = 0; x < width; ++x) {
            float* p = row + static_cast<size_t>(x) * 4u;
            const float r = p[0];
            const float g = p[1];
            const float b = p[2];
            const float nr = sdr_matrix_component(r, g, b, m, 0);
            const float ng = sdr_matrix_component(r, g, b, m, 1);
            const float nb = sdr_matrix_component(r, g, b, m, 2);

            p[0] = nr;
            p[1] = ng;
            p[2] = nb;
        }
    }
}

}  // namespace input_normalize_detail

bool rad_chromaticity_matrix(
    const float src_chroma[8],
    const float dst_chroma[8],
    float out_matrix[9]) {
    if (src_chroma == nullptr || dst_chroma == nullptr || out_matrix == nullptr) {
        return false;
    }
    double msrc[9];
    double mdst[9];
    double inv_dst[9];
    double inv_brad[9];
    double adapted[9];

    if (!hdr_rgb_to_xyz_matrix(src_chroma, msrc)) {
        return false;
    }
    if (!hdr_rgb_to_xyz_matrix(dst_chroma, mdst)) {
        return false;
    }
    if (!hdr_mat3_inverse(mdst, inv_dst)) {
        return false;
    }
    if (!hdr_mat3_inverse(kHdrBradford, inv_brad)) {
        return false;
    }

    const double swx = src_chroma[6];
    const double swy = src_chroma[7];
    const double dwx = dst_chroma[6];
    const double dwy = dst_chroma[7];
    const double swr = swx / swy;
    const double swb = (1.0 - swx - swy) / swy;
    const double dwr = dwx / dwy;
    const double dwb = (1.0 - dwx - dwy) / dwy;

    for (int i = 0; i < 3; ++i) {
        const double a = kHdrBradford[i * 3];
        const double b = kHdrBradford[i * 3 + 1];
        const double c = kHdrBradford[i * 3 + 2];
        const double sc = (b + a * swr) + c * swb;
        const double dc = (b + a * dwr) + c * dwb;

        if (sc == 0.0) {
            return false;
        }
        const double ratio = dc / sc;

        adapted[i * 3] = a * ratio;
        adapted[i * 3 + 1] = b * ratio;
        adapted[i * 3 + 2] = c * ratio;
    }

    double a_mat[9];
    double b_mat[9];
    double result[9];
    hdr_mat3_mul(a_mat, inv_brad, adapted);
    hdr_mat3_mul(b_mat, a_mat, msrc);
    hdr_mat3_mul(result, inv_dst, b_mat);

    for (int i = 0; i < 9; ++i) {
        out_matrix[i] = static_cast<float>(result[i]);
    }

    return true;
}

bool rad_exr_color_matrix_to(
    bool force_rec709,
    bool use_chromaticities,
    const float chromaticities[8],
    const float target_chromaticities[8],
    float out_matrix[9]) {
    if (out_matrix == nullptr || target_chromaticities == nullptr) {
        return false;
    }
    // RAD's default source primaries for float input are Rec.2020.
    const float* src = force_rec709
        ? kRadRec709Chromaticities
        : (use_chromaticities && chromaticities != nullptr ? chromaticities
                                                           : kRadRec2020Chromaticities);
    const float* dst = target_chromaticities;
    auto set_identity = [out_matrix]() {
        for (int i = 0; i < 9; ++i) {
            out_matrix[i] = (i % 4 == 0) ? 1.0f : 0.0f;
        }
    };
    bool differs = false;

    for (int i = 0; i < 8; ++i) {
        volatile float diff = src[i] - dst[i];

        if (diff <= -0.0002f || diff >= 0.0002f) {
            differs = true;
            break;
        }
    }

    if (!differs) {
        set_identity();
        return false;
    }
    if (rad_chromaticity_matrix(src, dst, out_matrix)) {
        return true;
    }
    // Fallback when the source chromaticities cannot form a matrix: RAD
    // retries with its default float source (Rec.2020) for SDR output; for
    // the HDR Rec.2020 target the historical fallback is Rec.709 -> Rec.2020.
    const float* fallback =
        (dst == kRadRec2020Chromaticities) ? kRadRec709Chromaticities : kRadRec2020Chromaticities;

    if (rad_chromaticity_matrix(fallback, dst, out_matrix)) {
        return true;
    }
    set_identity();

    return false;
}

bool rad_exr_color_matrix(
    bool force_rec709,
    bool use_chromaticities,
    const float chromaticities[8],
    float out_matrix[9]) {
    return rad_exr_color_matrix_to(
        force_rec709,
        use_chromaticities,
        chromaticities,
        kRadRec2020Chromaticities,
        out_matrix);
}

bool rad_apply_exr_color_matrix_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    bool force_rec709,
    bool use_chromaticities,
    const float chromaticities[8],
    bool target_rec709) {
    if (rgba == nullptr || width == 0 || height == 0) {
        return false;
    }
    float matrix[9];
    const float* target = target_rec709 ? kRadRec709Chromaticities : kRadRec2020Chromaticities;

    if (!rad_exr_color_matrix_to(
            force_rec709,
            use_chromaticities,
            chromaticities,
            target,
            matrix)) {
        return false;
    }
    sdr_apply_matrix_rgba(rgba, width, height, stride_floats, matrix);

    return true;
}

void rad_apply_hdr_alpha_float(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    const RadHdrConvertOptions& options) {
    if (rgba == nullptr || !options.has_alpha) {
        return;
    }

    // RAD only runs this stage when exactly one of the two
    // premultiply switches is set; the default path leaves RGB untouched.
    const bool unpremul = options.premul_in && !options.premul_out;
    const bool premul = options.premul_out && !options.premul_in;

    if (!unpremul && !premul) {
        return;
    }

    for (uint32_t y = 0; y < height; ++y) {
        float* row = rgba + static_cast<size_t>(y) * stride_floats;

        for (uint32_t x = 0; x < width; ++x) {
            float* p = row + static_cast<size_t>(x) * 4u;
            const float a = p[3];
            float factor;

            if (unpremul) {
                factor = (a != 0.0f) ? (1.0f / a) : 1.0f;
            } else {
                factor = a;
            }
            for (int c = 0; c < 3; ++c) {
                volatile float v = p[c] * factor;
                p[c] = (v >= kRadMinLinear) ? static_cast<float>(v) : 0.0f;
            }
        }
    }
}

void rad_apply_hdr_alpha_bgra8(
    uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    const RadHdrConvertOptions& options) {
    if (bgra == nullptr || !options.has_alpha) {
        return;
    }

    const bool unpremul = options.premul_in && !options.premul_out;
    const bool premul = options.premul_out && !options.premul_in;

    if (!unpremul && !premul) {
        return;
    }

    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = bgra + static_cast<size_t>(y) * bgra_stride;

        for (uint32_t x = 0; x < width; ++x) {
            uint8_t* p = row + static_cast<size_t>(x) * 4u;
            const float af = rad_inv255(p[3]);
            float factor;

            if (unpremul) {
                factor = (af != 0.0f) ? (1.0f / af) : 1.0f;
            } else {
                factor = af;
            }
            for (int c = 0; c < 3; ++c) {
                const float lin = rad_srgb_decode_bits(p[c]);
                volatile float v = lin * factor;

                if (!(v >= kRadMinLinear)) {
                    v = 0.0f;
                }
                p[c] = rad_srgb_encode_float(v);
            }
        }
    }
}

void rad_convert_float_rgb_to_bgra8(
    const float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    uint8_t* out_bgra,
    uint32_t out_bgra_stride,
    const RadSdrFloatConvertOptions& options) {
    if (rgba == nullptr || out_bgra == nullptr) {
        return;
    }

    // Copy into a packed scratch only when a color/alpha transform is needed;
    // otherwise encode directly from the caller's interleaved buffer.
    float matrix[9];
    const bool apply_matrix = !options.skip_color_matrix
        && rad_exr_color_matrix_to(
            options.force_rec709,
            options.use_chromaticities,
            options.chromaticities,
            kRadRec709Chromaticities,
            matrix);
    const bool apply_alpha = options.has_alpha && (options.premul_in != options.premul_out);
    std::vector<float> tmp;
    const float* src = rgba;
    uint32_t src_stride = stride_floats;

    if (apply_matrix || apply_alpha) {
        tmp.resize(static_cast<size_t>(width) * height * 4u);

        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(
                tmp.data() + static_cast<size_t>(y) * width * 4u,
                rgba + static_cast<size_t>(y) * stride_floats,
                static_cast<size_t>(width) * 4u * sizeof(float));
        }
        if (apply_matrix) {
            sdr_apply_matrix_rgba(tmp.data(), width, height, width * 4u, matrix);
        }
        if (apply_alpha) {
            sdr_apply_alpha_float(
                tmp.data(),
                width,
                height,
                width * 4u,
                options.has_alpha,
                options.premul_in,
                options.premul_out);
        }
        src = tmp.data();
        src_stride = width * 4u;
    }

    for (uint32_t y = 0; y < height; ++y) {
        const float* srow = src + static_cast<size_t>(y) * src_stride;
        uint8_t* drow = out_bgra + static_cast<size_t>(y) * out_bgra_stride;

        for (uint32_t x = 0; x < width; ++x) {
            const float* p = srow + static_cast<size_t>(x) * 4u;
            uint8_t* q = drow + static_cast<size_t>(x) * 4u;

            q[0] = rad_srgb_encode_float(p[2]);  // B
            q[1] = rad_srgb_encode_float(p[1]);  // G
            q[2] = rad_srgb_encode_float(p[0]);  // R
            q[3] = sdr_alpha_byte(p[3]);         // A
        }
    }
}

void rad_convert_bgra8_to_float_rgb(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint32_t bgra_stride,
    float* out_rgba,
    uint32_t out_stride_floats) {
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* from = bgra + static_cast<size_t>(y) * bgra_stride;
        float* to = out_rgba + static_cast<size_t>(y) * out_stride_floats;

        for (uint32_t x = 0; x < width; ++x, from += 4, to += 4) {
            for (int c = 0; c < 3; ++c) {
                to[c] = rad_srgb_decode_bits(from[2 - c]);
            }
            to[3] = rad_inv255(from[3]);
        }
    }
}

void rad_convert_rec709_to_rec2020(
    float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats) {
    sdr_apply_matrix_rgba(rgba, width, height, stride_floats, kRec709ToRec2020);
}

void rad_normalize_float_to_sdr(
    const float* rgba,
    uint32_t width,
    uint32_t height,
    uint32_t stride_floats,
    uint8_t* out_y,
    uint8_t* out_cr,
    uint8_t* out_cb,
    uint8_t* out_alpha,
    uint32_t out_y_stride,
    uint32_t out_c_stride,
    const RadSdrFloatConvertOptions& options) {
    if (rgba == nullptr || out_y == nullptr || out_cr == nullptr || out_cb == nullptr || width == 0
        || height == 0) {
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
        && rad_exr_color_matrix_to(
            options.force_rec709,
            options.use_chromaticities,
            options.chromaticities,
            kRadRec709Chromaticities,
            matrix)) {
        sdr_apply_matrix_rgba(tmp.data(), width, height, width * 4u, matrix);
    }
    sdr_apply_alpha_float(
        tmp.data(),
        width,
        height,
        width * 4u,
        options.has_alpha,
        options.premul_in,
        options.premul_out);

    if (options.old_format) {
        // RAD hands the B,G,R,A floats to the 8-bit /Bink1Old conversion as they
        // are, so every float is read as one pixel and only the left quarter of
        // the picture is used.
        for (size_t i = 0; i < tmp.size(); i += 4u) {
            std::swap(tmp[i], tmp[i + 2u]);
        }
        const auto* const pixels = reinterpret_cast<const uint8_t*>(tmp.data());
        const uint32_t pitch = width * 16u;

        if (out_alpha != nullptr) {
            for (uint32_t y = 0; y < height; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    out_alpha[static_cast<size_t>(y) * out_y_stride + x] =
                        pixels[static_cast<size_t>(y) * pitch + x * 4u + 3u];
                }
            }
        }

        normalize_bgra_to_rad_core(
            pixels,
            width,
            height,
            pitch,
            true,
            false,
            out_y,
            out_cr,
            out_cb,
            out_y_stride,
            out_c_stride);

        return;
    }
    std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4u);

    for (uint32_t y = 0; y < height; ++y) {
        const float* srow = tmp.data() + static_cast<size_t>(y) * width * 4u;
        uint8_t* drow = bgra.data() + static_cast<size_t>(y) * width * 4u;

        for (uint32_t x = 0; x < width; ++x) {
            const float* p = srow + static_cast<size_t>(x) * 4u;
            uint8_t* q = drow + static_cast<size_t>(x) * 4u;

            q[0] = rad_srgb_encode_float(p[2]);
            q[1] = rad_srgb_encode_float(p[1]);
            q[2] = rad_srgb_encode_float(p[0]);
            const uint8_t ab = sdr_alpha_byte(p[3]);
            q[3] = ab;

            if (out_alpha != nullptr) {
                out_alpha[static_cast<size_t>(y) * out_y_stride + x] = ab;
            }
        }
    }
    const bool alpha_weight = options.has_alpha && options.alpha_weight && !options.premul_out;

    // RAD's chroma weighting uses the alpha bytes only when they vary
    // inside a 2x2 block, as normalize_bgra_to_rad_core does.
    normalize_bgra_to_rad_core(
        bgra.data(),
        width,
        height,
        width * 4u,
        false,
        alpha_weight,
        out_y,
        out_cr,
        out_cb,
        out_y_stride,
        out_c_stride);
}

}  // namespace bink2
