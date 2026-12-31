#pragma once

// The pixel loops of the Bink 2 encoder. Each has a portable version, and one for SSE2
// (which every x86-64 processor has) with the same results.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#if BINK2_X86_64_SIMD
#include <emmintrin.h>
#endif

namespace bink2::simd {

// Pixels with a pitch.
struct Pixels {
    const uint8_t* data{nullptr};
    ptrdiff_t pitch{0};

    [[nodiscard]] const uint8_t* row(int y) const noexcept {
        return data + y * pitch;
    }
};

// Matching against a partly transparent source counts a pixel's difference in
// proportion to its weight.
[[nodiscard]] inline int weighted_source(int src, int ref, int weight) noexcept {
    return std::clamp(ref + (((src - ref) * ((weight + 1) >> 1) + 64) >> 7), 0, 255);
}

struct Differences {
    int32_t sum{0};
    int32_t largest{0};

    bool operator==(const Differences&) const = default;
};

// ----------------------------------------------------------------------------
// Portable versions
// ----------------------------------------------------------------------------

[[nodiscard]] inline int residual_scalar(
    Pixels ref,
    Pixels cur,
    Pixels weight,
    int y,
    int x) noexcept {
    const int r = ref.row(y)[x];
    const int c = cur.row(y)[x];

    return r - (weight.data != nullptr ? weighted_source(c, r, weight.row(y)[x]) : c);
}

// Sum of absolute differences of a size x size block. `weight` may be empty.
template<int size>
[[nodiscard]] int32_t sad_scalar(Pixels ref, Pixels cur, Pixels weight) noexcept {
    int32_t sum = 0;

    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            sum += std::abs(residual_scalar(ref, cur, weight, y, x));
        }
    }

    return sum;
}

// Sum of the magnitudes of an 8x8 Walsh-Hadamard transform that isn't normalised.
[[nodiscard]] inline int32_t hadamard_sum_scalar(int32_t (&t)[8][8]) noexcept {
    for (int h = 1; h < 8; h <<= 1) {
        for (int i = 0; i < 8; ++i) {
            if (i & h) {
                continue;
            }
            for (int k = 0; k < 8; ++k) {
                const int32_t a = t[k][i];
                const int32_t b = t[k][i + h];

                t[k][i] = a + b;
                t[k][i + h] = a - b;
            }
        }
    }

    for (int h = 1; h < 8; h <<= 1) {
        for (int i = 0; i < 8; ++i) {
            if (i & h) {
                continue;
            }
            for (int k = 0; k < 8; ++k) {
                const int32_t a = t[i][k];
                const int32_t b = t[i + h][k];

                t[i][k] = a + b;
                t[i + h][k] = a - b;
            }
        }
    }

    int32_t sum = 0;

    for (const auto& row : t) {
        for (int32_t v : row) {
            sum += std::abs(v);
        }
    }

    return sum;
}

// The Hadamard sums of the four 8x8 blocks of a 16x16 residual.
[[nodiscard]] inline int32_t hadamard_16x16_scalar(Pixels ref, Pixels cur, Pixels weight) noexcept {
    int32_t sum = 0;

    for (int by = 0; by < 16; by += 8) {
        for (int bx = 0; bx < 16; bx += 8) {
            int32_t t[8][8];

            for (int y = 0; y < 8; ++y) {
                for (int x = 0; x < 8; ++x) {
                    t[y][x] = residual_scalar(ref, cur, weight, by + y, bx + x);
                }
            }

            sum += hadamard_sum_scalar(t);
        }
    }

    return sum;
}

// The Hadamard sum of 8x8 pixels without the DC coefficient, which is their sum.
[[nodiscard]] inline int32_t texture_8x8_scalar(Pixels p) noexcept {
    int32_t t[8][8];
    int32_t dc = 0;

    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            dc += t[y][x] = p.row(y)[x];
        }
    }

    return hadamard_sum_scalar(t) - dc;
}

// Differences of 16x16 pixels where the masks (one for the upper and one for the lower 8
// rows) are set. A difference of 1 doesn't count if at least two of the four neighbours
// are equal. With weights, the sum is one of difference times weight.
[[nodiscard]] inline Differences differences_16x16_scalar(
    Pixels src,
    Pixels rec,
    const uint8_t* mask_top,
    const uint8_t* mask_bottom,
    Pixels weight) noexcept {
    const auto is_equal = [&](int y, int x) {
        return y >= 0 && x >= 0 && y < 16 && x < 16 && src.row(y)[x] == rec.row(y)[x];
    };
    Differences out;

    for (int y = 0; y < 16; ++y) {
        const uint8_t* mask = y < 8 ? mask_top : mask_bottom;
        for (int x = 0; x < 16; ++x) {
            int d = std::abs(src.row(y)[x] - rec.row(y)[x]);
            if (d == 1
                && is_equal(y - 1, x) + is_equal(y, x - 1) + is_equal(y, x + 1) + is_equal(y + 1, x)
                    >= 2) {
                d = 0;
            }
            if (mask[x] == 0) {
                d = 0;
            }

            int w = 1;
            if (weight.data != nullptr) {
                w = weight.row(y)[x];
                if (w == 0) {
                    d = 0;
                }
            }

            out.sum += d * w;
            out.largest = std::max(out.largest, d);
        }
    }

    return out;
}

// Quantises four coefficients: level = scale * coefficient * inv, rounded, and at most the
// largest one that the syntax can hold; the code of its magnitude; bits for those not 0.
[[nodiscard]] inline uint32_t quantize_4_scalar(
    const float* coefficients,
    float scale,
    float inv,
    int32_t* levels,
    int32_t* codes) noexcept {
    uint32_t used = 0;

    for (int b = 0; b < 4; ++b) {
        const float x = std::clamp((scale * coefficients[b]) * inv, -1025.0f, 1025.0f);
        const int32_t size = static_cast<int32_t>((x < 0 ? -x : x) + 0.5f);
        levels[b] = x < 0 ? -size : size;
        codes[b] = size < 4 ? size : 31 - std::countl_zero(static_cast<uint32_t>(size - 2)) + 3;
        used |= static_cast<uint32_t>(size != 0) << b;
    }

    return used;
}

// ----------------------------------------------------------------------------
// SSE2 versions
// ----------------------------------------------------------------------------
#if BINK2_X86_64_SIMD

[[nodiscard]] inline __m128i load16(const uint8_t* p) noexcept {
    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
}

[[nodiscard]] inline __m128i load8(const uint8_t* p) noexcept {
    return _mm_loadl_epi64(reinterpret_cast<const __m128i*>(p));
}

// Eight residuals; nothing of this exceeds 16 bits.
[[nodiscard]] inline __m128i residual_sse2(
    const uint8_t* ref,
    const uint8_t* cur,
    const uint8_t* weight) noexcept {
    const __m128i zero = _mm_setzero_si128();
    const __m128i r = _mm_unpacklo_epi8(load8(ref), zero);
    const __m128i c = _mm_unpacklo_epi8(load8(cur), zero);

    if (weight == nullptr) {
        return _mm_sub_epi16(r, c);
    }

    const __m128i half = _mm_unpacklo_epi8(_mm_avg_epu8(load8(weight), zero), zero);
    const __m128i change = _mm_mullo_epi16(_mm_sub_epi16(c, r), half);

    return _mm_sub_epi16(zero, _mm_srai_epi16(_mm_add_epi16(change, _mm_set1_epi16(64)), 7));
}

[[nodiscard]] inline __m128i abs_epi16_sse2(__m128i v) noexcept {
    return _mm_max_epi16(v, _mm_sub_epi16(_mm_setzero_si128(), v));
}

[[nodiscard]] inline int32_t sum_epi32_sse2(__m128i v) noexcept {
    v = _mm_add_epi32(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(1, 0, 3, 2)));
    v = _mm_add_epi32(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(2, 3, 0, 1)));

    return _mm_cvtsi128_si32(v);
}

template<int size> [[nodiscard]] int32_t sad_sse2(Pixels ref, Pixels cur, Pixels weight) noexcept {
    static_assert(size == 8 || size == 16);
    __m128i sum = _mm_setzero_si128();

    if (weight.data != nullptr) {
        const __m128i ones = _mm_set1_epi16(1);

        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; x += 8) {
                sum = _mm_add_epi32(
                    sum,
                    _mm_madd_epi16(
                        abs_epi16_sse2(
                            residual_sse2(ref.row(y) + x, cur.row(y) + x, weight.row(y) + x)),
                        ones));
            }
        }

        return sum_epi32_sse2(sum);
    }

    for (int y = 0; y < size; ++y) {
        sum = _mm_add_epi32(
            sum,
            size == 16 ? _mm_sad_epu8(load16(ref.row(y)), load16(cur.row(y)))
                       : _mm_sad_epu8(load8(ref.row(y)), load8(cur.row(y))));
    }

    return _mm_cvtsi128_si32(sum) + _mm_cvtsi128_si32(_mm_unpackhi_epi64(sum, sum));
}

inline void butterfly_sse2(__m128i& a, __m128i& b) noexcept {
    const __m128i sum = _mm_add_epi16(a, b);
    b = _mm_sub_epi16(a, b);
    a = sum;
}

// Values up to +-255 give coefficients up to +-16320.
[[nodiscard]] inline int32_t hadamard_sum_sse2(__m128i (&r)[8]) noexcept {
    for (int h = 1; h < 8; h <<= 1) {
        for (int i = 0; i < 8; ++i) {
            if ((i & h) == 0) {
                butterfly_sse2(r[i], r[i + h]);
            }
        }
    }

    __m128i a[8];
    __m128i b[8];

    for (int i = 0; i < 4; ++i) {
        a[2 * i] = _mm_unpacklo_epi16(r[2 * i], r[2 * i + 1]);
        a[2 * i + 1] = _mm_unpackhi_epi16(r[2 * i], r[2 * i + 1]);
    }
    for (int i = 0; i < 8; i += 4) {
        for (int k = 0; k < 2; ++k) {
            b[i + 2 * k] = _mm_unpacklo_epi32(a[i + k], a[i + k + 2]);
            b[i + 2 * k + 1] = _mm_unpackhi_epi32(a[i + k], a[i + k + 2]);
        }
    }
    for (int i = 0; i < 4; ++i) {
        r[2 * i] = _mm_unpacklo_epi64(b[i], b[i + 4]);
        r[2 * i + 1] = _mm_unpackhi_epi64(b[i], b[i + 4]);
    }

    for (int h = 1; h < 4; h <<= 1) {
        for (int i = 0; i < 8; ++i) {
            if ((i & h) == 0) {
                butterfly_sse2(r[i], r[i + h]);
            }
        }
    }

    // |a + b| + |a - b| is twice the larger magnitude.
    const __m128i ones = _mm_set1_epi16(1);
    __m128i sum = _mm_setzero_si128();

    for (int i = 0; i < 4; ++i) {
        sum = _mm_add_epi32(
            sum,
            _mm_madd_epi16(_mm_max_epi16(abs_epi16_sse2(r[i]), abs_epi16_sse2(r[i + 4])), ones));
    }

    return 2 * sum_epi32_sse2(sum);
}

[[nodiscard]] inline int32_t hadamard_16x16_sse2(Pixels ref, Pixels cur, Pixels weight) noexcept {
    int32_t sum = 0;

    for (int by = 0; by < 16; by += 8) {
        for (int bx = 0; bx < 16; bx += 8) {
            __m128i r[8];

            for (int y = 0; y < 8; ++y) {
                r[y] = residual_sse2(
                    ref.row(by + y) + bx,
                    cur.row(by + y) + bx,
                    weight.data != nullptr ? weight.row(by + y) + bx : nullptr);
            }

            sum += hadamard_sum_sse2(r);
        }
    }

    return sum;
}

[[nodiscard]] inline int32_t texture_8x8_sse2(Pixels p) noexcept {
    const __m128i zero = _mm_setzero_si128();
    __m128i r[8];
    __m128i dc = zero;

    for (int y = 0; y < 8; ++y) {
        const __m128i row = load8(p.row(y));
        dc = _mm_add_epi32(dc, _mm_sad_epu8(row, zero));
        r[y] = _mm_unpacklo_epi8(row, zero);
    }

    return hadamard_sum_sse2(r) - _mm_cvtsi128_si32(dc);
}

[[nodiscard]] inline Differences differences_16x16_sse2(
    Pixels src,
    Pixels rec,
    const uint8_t* mask_top,
    const uint8_t* mask_bottom,
    Pixels weight) noexcept {
    const __m128i zero = _mm_setzero_si128();
    const __m128i one = _mm_set1_epi8(1);
    __m128i equal[18];  // with an empty row above and below
    equal[0] = equal[17] = zero;

    for (int y = 0; y < 16; ++y) {
        equal[y + 1] = _mm_cmpeq_epi8(load16(src.row(y)), load16(rec.row(y)));
    }

    __m128i sum = zero;
    __m128i largest = zero;

    for (int y = 0; y < 16; ++y) {
        const __m128i s = load16(src.row(y));
        const __m128i r = load16(rec.row(y));
        __m128i d = _mm_or_si128(_mm_subs_epu8(s, r), _mm_subs_epu8(r, s));

        const __m128i up = equal[y];
        const __m128i down = equal[y + 2];
        const __m128i left = _mm_slli_si128(equal[y + 1], 1);
        const __m128i right = _mm_srli_si128(equal[y + 1], 1);

        const __m128i two = _mm_or_si128(
            _mm_or_si128(_mm_and_si128(up, down), _mm_and_si128(left, right)),
            _mm_and_si128(_mm_or_si128(up, down), _mm_or_si128(left, right)));

        d = _mm_andnot_si128(_mm_and_si128(_mm_cmpeq_epi8(d, one), two), d);
        d = _mm_and_si128(d, load16(y < 8 ? mask_top : mask_bottom));

        if (weight.data != nullptr) {
            const __m128i w = load16(weight.row(y));

            d = _mm_andnot_si128(_mm_cmpeq_epi8(w, zero), d);

            const __m128i low =
                _mm_mullo_epi16(_mm_unpacklo_epi8(d, zero), _mm_unpacklo_epi8(w, zero));
            const __m128i high =
                _mm_mullo_epi16(_mm_unpackhi_epi8(d, zero), _mm_unpackhi_epi8(w, zero));

            for (const __m128i products : {low, high}) {
                sum = _mm_add_epi32(
                    sum,
                    _mm_add_epi32(
                        _mm_unpacklo_epi16(products, zero),
                        _mm_unpackhi_epi16(products, zero)));
            }
        } else {
            sum = _mm_add_epi32(sum, _mm_sad_epu8(d, zero));
        }

        largest = _mm_max_epu8(largest, d);
    }

    alignas(16) uint8_t lanes[16];
    _mm_store_si128(reinterpret_cast<__m128i*>(lanes), largest);

    return {sum_epi32_sse2(sum), *std::max_element(lanes, lanes + 16)};
}

[[nodiscard]] inline uint32_t quantize_4_sse2(
    const float* coefficients,
    float scale,
    float inv,
    int32_t* levels,
    int32_t* codes) noexcept {
    __m128 x =
        _mm_mul_ps(_mm_mul_ps(_mm_set1_ps(scale), _mm_loadu_ps(coefficients)), _mm_set1_ps(inv));
    x = _mm_min_ps(_mm_max_ps(x, _mm_set1_ps(-1025.0f)), _mm_set1_ps(1025.0f));

    const __m128i sign = _mm_srai_epi32(_mm_castps_si128(x), 31);
    const __m128 magnitude = _mm_andnot_ps(_mm_set1_ps(-0.0f), x);
    const __m128i size = _mm_cvttps_epi32(_mm_add_ps(magnitude, _mm_set1_ps(0.5f)));
    _mm_storeu_si128(
        reinterpret_cast<__m128i*>(levels),
        _mm_sub_epi32(_mm_xor_si128(size, sign), sign));

    // The exponent of a float is the position of the highest bit.
    const __m128 less = _mm_cvtepi32_ps(_mm_sub_epi32(size, _mm_set1_epi32(2)));
    const __m128i large =
        _mm_sub_epi32(_mm_srli_epi32(_mm_castps_si128(less), 23), _mm_set1_epi32(127 - 3));
    const __m128i is_large = _mm_cmpgt_epi32(size, _mm_set1_epi32(3));
    _mm_storeu_si128(
        reinterpret_cast<__m128i*>(codes),
        _mm_or_si128(_mm_and_si128(is_large, large), _mm_andnot_si128(is_large, size)));

    return static_cast<uint32_t>(
        _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(size, _mm_setzero_si128()))));
}

#endif  // BINK2_X86_64_SIMD

// ----------------------------------------------------------------------------
// The fastest version there is
// ----------------------------------------------------------------------------

template<int size> [[nodiscard]] int32_t sad(Pixels ref, Pixels cur, Pixels weight) noexcept {
#if BINK2_X86_64_SIMD
    return sad_sse2<size>(ref, cur, weight);
#else
    return sad_scalar<size>(ref, cur, weight);
#endif
}

[[nodiscard]] inline int32_t hadamard_16x16(Pixels ref, Pixels cur, Pixels weight) noexcept {
#if BINK2_X86_64_SIMD
    return hadamard_16x16_sse2(ref, cur, weight);
#else
    return hadamard_16x16_scalar(ref, cur, weight);
#endif
}

[[nodiscard]] inline int32_t texture_8x8(Pixels p) noexcept {
#if BINK2_X86_64_SIMD
    return texture_8x8_sse2(p);
#else
    return texture_8x8_scalar(p);
#endif
}

[[nodiscard]] inline Differences differences_16x16(
    Pixels src,
    Pixels rec,
    const uint8_t* mask_top,
    const uint8_t* mask_bottom,
    Pixels weight) noexcept {
#if BINK2_X86_64_SIMD
    return differences_16x16_sse2(src, rec, mask_top, mask_bottom, weight);
#else
    return differences_16x16_scalar(src, rec, mask_top, mask_bottom, weight);
#endif
}

[[nodiscard]] inline uint32_t quantize_4(
    const float* coefficients,
    float scale,
    float inv,
    int32_t* levels,
    int32_t* codes) noexcept {
#if BINK2_X86_64_SIMD
    return quantize_4_sse2(coefficients, scale, inv, levels, codes);
#else
    return quantize_4_scalar(coefficients, scale, inv, levels, codes);
#endif
}

}  // namespace bink2::simd
