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

#include "video/input_normalize/resample.hpp"

#include "bink2/video/input_normalize.hpp"
#include "video/input_normalize/detail.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

namespace bink2 {
using namespace input_normalize_detail;

namespace {

// ---------------------------------------------------------------------------
// RAD geometry resampler: the converter and pre/post stages for the 32-bit
// RGBA byte path, with or without alpha, including the alpha
// premultiply/unpremultiply switches and their quantization boundaries.
// ---------------------------------------------------------------------------

// The kernels (Catmull-Rom and Mitchell) match RAD's
// operation order and constants exactly; the
// algebraically equivalent Horner forms differ by ULPs.
inline double rad_catmull_rom(double x) noexcept {
    x = std::fabs(x);

    if (x < 1.0) {
        return 1.0 - (2.5 - x * 1.5) * (x * x);
    }
    if (x >= 2.0) {
        return 0.0;
    }

    return 2.0 - ((x * 0.5 - 2.5) * x + 4.0) * x;
}

inline double rad_mitchell(double x) noexcept {
    x = std::fabs(x);

    if (x < 1.0) {
        return ((x * 7.0 - 12.0) * (x * x) + 5.333333333333333) / 6.0;
    }
    if (x >= 2.0) {
        return 0.0;
    }

    return (((12.0 - x * 2.3333333333333335) * x - 20.0) * x + 10.666666666666666) / 6.0;
}

// Destination converter rounding: float * scale + 0.5 truncated, clamped to
// [0,255], for normalized and for raw 0..255 values. Keep the multiply and add as
// separate float32 operations so compiler contraction cannot change a rounding
// boundary.
inline uint8_t rad_dest_round(float v, float scale) noexcept {
    volatile float scaled = v * scale;
    const float x = scaled + 0.5f;

    if (!(x > 0.0f)) {
        return 0u;
    }
    if (x >= 255.0f) {
        return 255u;
    }

    return static_cast<uint8_t>(static_cast<int32_t>(x));
}

// Unpremultiply: decode the byte RGB via
// sRGB, divide by float(alpha/255) (or by 1 when alpha is zero), zero values
// below RAD's minimum-linear threshold, and re-encode sRGB.  Alpha is
// preserved.
inline uint8_t rad_unpremul_byte(uint8_t byte, float factor) noexcept {
    const float lin = rad_float_from_bits(kRadSrgbDecodeBits[byte]);
    volatile float v = lin * factor;
    float val = v;

    if (val < kRadMinLinear) {
        val = 0.0f;
    }

    return rad_srgb_encode_float(val);
}

}  // namespace

namespace input_normalize_detail {

// Adds up the even and the odd weighted columns apart, as the SSE code does. A pixel
// has four values.
void resample_columns(const float* row, const ResampleAxis& axis, float* to) {
    for (size_t x = 0; x < axis.size(); ++x, to += 4) {
        const float* from = row + 4u * axis.first(x);
        const std::span<const float> weights = axis.weights(x);
        float sums[2][4];

        for (size_t c = 0; c < 4; ++c) {
            sums[0][c] = from[c] * weights[0];
        }
        if (weights.size() == 1) {
            std::copy_n(sums[0], 4, to);
            continue;
        }

        for (size_t c = 0; c < 4; ++c) {
            sums[1][c] = from[4 + c] * weights[1];
        }
        for (size_t k = 2; k < weights.size(); ++k) {
            float* const sum = sums[k & 1u];
            for (size_t c = 0; c < 4; ++c) {
                sum[c] = from[4 * k + c] * weights[k] + sum[c];
            }
        }

        for (size_t c = 0; c < 4; ++c) {
            to[c] = sums[0][c] + sums[1][c];
        }
    }
}

// Which direction stb_image_resize2 takes for the cheaper one to
// filter first. That decides how the floats are rounded.
bool resamples_height_first(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
    // Costs for four channels by the number of weights per column: up to 4, 5-6, 7-8,
    // 9-12, 13-17 and more. The second set is for columns that share their weights.
    static constexpr float kCosts[2][6] = {
        {3.583f, 2.95f, 3.583f, 4.154f, 4.192f, 4.861f},
        {2.452f, 2.354f, 2.766f, 2.715f, 3.327f, 4.684f}};
    const auto weight_count = [](uint32_t from, uint32_t to) {
        return to >= from ? int64_t{4} : static_cast<int64_t>(std::ceil(4.0 * from / to));
    };

    const int64_t columns = weight_count(sw, dw);
    const size_t bucket = columns <= 4 ? 0
        : columns <= 6                 ? 1
        : columns <= 8                 ? 2
        : columns <= 12                ? 3
        : columns <= 17                ? 4
                                       : 5;
    // Only a whole reduction has the same weights everywhere, and only between the
    // borders: 17 columns are always outside of that part, or 16 from a third on.
    const bool shares_weights = sw > dw && sw % dw == 0 && dw >= (sw / dw == 2 ? 18u : 17u);
    const auto cost = static_cast<int64_t>(kCosts[shares_weights ? 1 : 0][bucket] * 1000.0f + 0.5f);

    return dh * (weight_count(sh, dh) + 1) * 1000 * (int64_t{sw} - dw)
        <= (int64_t{sw} + dw) * cost * (int64_t{sh} - dh);
}

// The nearest input pixel for each output pixel.
ResampleAxis point_axis(uint32_t from, uint32_t to) {
    static constexpr float kWeight[] = {1.0f};
    ResampleAxis axis;
    axis.reserve(to);

    for (uint32_t x = 0; x < to; ++x) {
        const double center =
            (static_cast<double>(x) + 0.5) * static_cast<double>(from) / static_cast<double>(to);
        axis.add(std::min(static_cast<int32_t>(from) - 1, static_cast<int32_t>(center)), kWeight);
    }

    return axis;
}

ResampleAxis scale_axis(uint32_t from, uint32_t to) {
    // RAD builds the kernel argument from an exact integer numerator
    // ((2*x+1)*from - (2*i+1)*to) and multiplies by 0.5/max, avoiding the rounding
    // error of forming the center first. When it makes a picture smaller, it also
    // multiplies the weights by to/from.
    constexpr double kKernelEps = 1.4901161193847656e-8;
    const bool is_larger = to >= from;
    const double scale = static_cast<double>(from) / static_cast<double>(to);
    const double radius = 2.0 * std::max(1.0, scale);
    const double coord_factor = 0.5 / static_cast<double>(std::max(from, to));
    const double weight_factor =
        is_larger ? 1.0 : static_cast<double>(to) / static_cast<double>(from);
    const auto last = static_cast<int32_t>(from) - 1;

    ResampleAxis axis;
    axis.reserve(to);
    std::vector<std::pair<int32_t, float>> raw;
    std::vector<float> weights;

    for (uint32_t x = 0; x < to; ++x) {
        const double center = (static_cast<double>(x) + 0.5) * scale - 0.5;
        const auto begin = static_cast<int32_t>(std::floor(center - radius));
        const auto end = static_cast<int32_t>(std::ceil(center + radius));

        raw.clear();
        for (int32_t i = begin; i <= end; ++i) {
            const int64_t distance = static_cast<int64_t>(2 * x + 1) * static_cast<int64_t>(from)
                - static_cast<int64_t>(2 * i + 1) * static_cast<int64_t>(to);
            const double t = static_cast<double>(distance) * coord_factor;
            const double weight = is_larger ? rad_catmull_rom(t) : rad_mitchell(t);

            if (weight >= -kKernelEps && weight <= kKernelEps) {
                continue;
            }
            raw.emplace_back(i, static_cast<float>(weight * weight_factor));
        }
        // RAD leaves the weights as they are if their sum is close enough to 1.
        double sum = 0.0;
        for (const auto& [i, weight] : raw) {
            sum += static_cast<double>(weight);
        }
        if (!(sum >= 0.9999999850988388 && sum <= 1.0000000149011612)) {
            const double factor = sum != 0.0 ? 1.0 / sum : 0.0;
            for (auto& [i, weight] : raw) {
                weight = static_cast<float>(static_cast<double>(weight) * factor);
            }
        }
        if (raw.empty()) {
            static constexpr float kNothing[] = {0.0f};
            axis.add(0, kNothing);
            continue;
        }
        // What lies outside of the picture goes to its first or last pixel, from the
        // nearest to the farthest.
        const int32_t first = std::clamp(raw.front().first, 0, last);
        weights.assign(
            static_cast<size_t>(std::clamp(raw.back().first, 0, last) - first) + 1u,
            0.0f);
        bool has_first = false;
        bool has_last = false;

        for (const auto& [i, weight] : raw) {
            if (i < 0 || i > last) {
                continue;
            }
            weights[static_cast<size_t>(i - first)] = weight;
            has_first |= i == 0;
            has_last |= i == last;
        }
        for (auto it = raw.rbegin(); it != raw.rend(); ++it) {
            if (it->first >= 0) {
                continue;
            }
            weights.front() = has_first ? it->second + weights.front() : it->second;
            has_first = true;
            has_last |= last == 0;
        }
        for (const auto& [i, weight] : raw) {
            if (i <= last) {
                continue;
            }
            weights.back() = has_last ? weight + weights.back() : weight;
            has_last = true;
        }
        while (weights.size() > 1 && weights.back() == 0.0f) {
            weights.pop_back();
        }

        axis.add(first, weights);
    }

    return axis;
}

}  // namespace input_normalize_detail

void rad_resize_bgra(
    const uint8_t* src,
    uint32_t sw,
    uint32_t sh,
    uint32_t src_stride,
    uint8_t* dst,
    uint32_t dw,
    uint32_t dh,
    uint32_t dst_stride,
    const RadResizeOptions& options) {
    if (sw == 0 || sh == 0 || dw == 0 || dh == 0) {
        return;
    }

    const bool has_alpha = options.has_alpha;
    const RadInputOptions& o = options.alpha;
    const bool point = options.mode == RadResizeMode::kPointScale;

    // See rad_initial_alpha_state.
    int32_t alpha_state;
    if (options.alpha_state_in >= 0) {
        alpha_state = options.alpha_state_in;
    } else if (!has_alpha || o.no_alpha_weight) {
        alpha_state = 0;
    } else {
        alpha_state = o.premul_in ? 2 : 1;
    }

    // Only straight alpha gets its colors multiplied by alpha before scaling.
    const bool multiplies_by_alpha = has_alpha && alpha_state == 1;
    const bool keeps_size = dw == sw && dh == sh;

    if (point && !multiplies_by_alpha) {
        // RAD turns the bytes into floats and back, which changes nothing.
        const ResampleAxis columns = point_axis(sw, dw);
        const ResampleAxis rows = point_axis(sh, dh);

        for (size_t y = 0; y < dh; ++y) {
            const uint8_t* const from = src + rows.first(y) * src_stride;
            uint8_t* const to = dst + y * dst_stride;

            for (size_t x = 0; x < dw; ++x) {
                std::memcpy(to + 4u * x, from + 4u * columns.first(x), 4);
            }
        }
    } else {
        // The bytes are sRGB, but when both axes use the kernel of /PointScale, RAD
        // takes them as they are.
        std::array<float, 256> decoded;
        std::array<float, 256> from_alpha;

        for (uint32_t v = 0; v < 256u; ++v) {
            from_alpha[v] = rad_inv255(static_cast<uint8_t>(v));
            decoded[v] = point ? from_alpha[v] : rad_float_from_bits(kRadSrgbDecodeBits[v]);
        }
        const auto load = [&](size_t y, float* row) {
            const uint8_t* p = src + y * src_stride;

            for (uint32_t x = 0; x < sw; ++x, p += 4, row += 4) {
                row[0] = decoded[p[2]];
                row[1] = decoded[p[1]];
                row[2] = decoded[p[0]];
                row[3] = from_alpha[p[3]];

                if (multiplies_by_alpha) {
                    for (size_t c = 0; c < 3; ++c) {
                        row[c] *= row[3];
                    }
                }
            }
        };
        // Back to sRGB, or only rounded for /PointScale.
        const auto store = [&](size_t y, const float* row) {
            uint8_t* p = dst + y * dst_stride;

            for (uint32_t x = 0; x < dw; ++x, p += 4, row += 4) {
                for (size_t c = 0; c < 3; ++c) {
                    p[2 - c] =
                        point ? rad_dest_round(row[c], 255.0f) : rad_srgb_encode_float(row[c]);
                }
                p[3] = rad_alpha_round(row[3]);
            }
        };

        if (keeps_size) {
            std::vector<float> row(size_t{4} * sw);

            for (size_t y = 0; y < sh; ++y) {
                load(y, row.data());
                store(y, row.data());
            }
        } else {
            const auto axis = point ? point_axis : scale_axis;

            resample(
                sw,
                axis(sw, dw),
                axis(sh, dh),
                resamples_height_first(sw, sh, dw, dh),
                load,
                store);
        }
    }

    // The final alpha stage: scaling leaves premultiplied colors behind if there
    // was any alpha state. Without /AlphaPremulOut, they are divided by alpha
    // again, after the resampler has already rounded them.
    if (!options.skip_final_stage && has_alpha && alpha_state != 0 && !o.premul_out) {
        float factors[256];

        for (uint32_t a = 0; a < 256u; ++a) {
            const float af = rad_inv255(static_cast<uint8_t>(a));
            factors[a] = (af != 0.0f) ? (1.0f / af) : 1.0f;
        }

        for (uint32_t y = 0; y < dh; ++y) {
            uint8_t* row = dst + static_cast<size_t>(y) * dst_stride;

            for (uint32_t x = 0; x < dw; ++x) {
                uint8_t* p = row + static_cast<size_t>(x) * 4u;
                const float factor = factors[p[3]];

                p[2] = rad_unpremul_byte(p[2], factor);
                p[1] = rad_unpremul_byte(p[1], factor);
                p[0] = rad_unpremul_byte(p[0], factor);
            }
        }
    }
}

int32_t rad_initial_alpha_state(bool has_alpha, const RadInputOptions& options) {
    if (!has_alpha || options.no_alpha_weight) {
        return 0;
    }

    return options.premul_in ? 2 : 1;
}

void rad_resize_float(
    const float* src,
    uint32_t sw,
    uint32_t sh,
    uint32_t src_stride_floats,
    float* dst,
    uint32_t dw,
    uint32_t dh,
    uint32_t dst_stride_floats,
    bool point_scale,
    bool has_alpha,
    int32_t& alpha_state) {
    if (src == nullptr || dst == nullptr || sw == 0 || sh == 0 || dw == 0 || dh == 0) {
        return;
    }
    const auto axis = point_scale ? point_axis : scale_axis;

    resample(
        sw,
        axis(sw, dw),
        axis(sh, dh),
        resamples_height_first(sw, sh, dw, dh),
        float_rows(src, sw, src_stride_floats, has_alpha && alpha_state == 1),
        [&](size_t y, const float* row) {
            std::copy_n(row, size_t{4} * dw, dst + y * dst_stride_floats);
        });

    if (alpha_state != 0) {
        alpha_state = 2;
    }
}

}  // namespace bink2
