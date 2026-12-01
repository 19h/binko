#include "bink2/fft.hpp"
#include "bink2/cpu_features.hpp"
#include "bink2/types.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#if BINK2_X86_64_SIMD
#include <emmintrin.h>
#include <pmmintrin.h>
#endif

namespace bink2::fft {

namespace {

constexpr double kPi = 3.141592653589793238462643383279502884;
constexpr float kSqrt2 = 1.4142135623730950488f; // matches 0x3fb504f3

struct Complex {
    float re;
    float im;
};

struct PassOp {
    uint16_t base;
    uint16_t quarter_size; // m = sz / 4
};

struct RadFFTState {
    // Twiddles:
    //   [m .. 2*m - 1] for m in {1, 2, 4, 8, 16, 32, 64, 128, 256, 512}
    //   [1024 .. 1535] for DCT n=1024 (m=1024, j=0..511)
    //   [1536 .. 2559] for DCT n=2048 (m=2048, j=0..1023)
    alignas(32) std::array<Complex, 2560> twiddles{};

    // Split-radix permutation tables: sub-table for size `sz` starts at index `sz`
    // for sz in {1, 2, 4, 8, 16, 32, 64, 128, 256, 512}.
    std::array<uint16_t, 1024> permute{};

    // Precomputed post-order pass lists for complex FFT sizes M in {8, 16, 32, 64, 128, 256, 512, 1024}.
    std::array<std::vector<PassOp>, 11> plans; // indexed by log2(M)

    void build_plan(std::vector<PassOp>& out, uint16_t base, uint16_t m_sz) {
        if (m_sz <= 4) return;
        const uint16_t q = static_cast<uint16_t>(m_sz >> 2);
        build_plan(out, base, static_cast<uint16_t>(2u * q));
        build_plan(out, static_cast<uint16_t>(base + 2u * q), q);
        build_plan(out, static_cast<uint16_t>(base + 3u * q), q);
        out.push_back(PassOp{base, q});
    }

    void initialize() noexcept {
        // Twiddles for m = 1, 2, 4, ..., 512
        for (size_t m = 1; m <= 512; m <<= 1) {
            for (size_t j = 0; j < m; ++j) {
                const double ang = (kPi * static_cast<double>(j)) / static_cast<double>(2 * m);
                twiddles[m + j] = {
                    static_cast<float>(std::cos(ang)),
                    static_cast<float>(-std::sin(ang)),
                };
            }
        }
        // Extra DCT twiddles: n = 1024 (offset 1024, m = 1024, j = 0..511)
        for (size_t j = 0; j < 512; ++j) {
            const double ang = (kPi * static_cast<double>(j)) / 2048.0;
            twiddles[1024 + j] = {
                static_cast<float>(std::cos(ang)),
                static_cast<float>(-std::sin(ang)),
            };
        }
        // Extra DCT twiddles: n = 2048 (offset 1536, m = 2048, j = 0..1023)
        for (size_t j = 0; j < 1024; ++j) {
            const double ang = (kPi * static_cast<double>(j)) / 4096.0;
            twiddles[1536 + j] = {
                static_cast<float>(std::cos(ang)),
                static_cast<float>(-std::sin(ang)),
            };
        }

        // Split-radix permutation tables (exact match to radfft_initBink)
        permute[1] = 0;
        permute[2] = 0;
        permute[3] = 4;
        for (size_t sz = 4; sz <= 512; sz <<= 1) {
            const uint16_t* prev2 = &permute[sz >> 1];
            const uint16_t* prev4 = &permute[sz >> 2];
            uint16_t* cur = &permute[sz];
            for (size_t k = 0; k < (sz >> 1); ++k) {
                cur[2 * k] = prev2[k];
            }
            for (size_t j = 0; j < (sz >> 2); ++j) {
                cur[4 * j + 1] = static_cast<uint16_t>(2 * sz + prev4[j]);
                cur[(4 * j - 1) & (sz - 1)] = static_cast<uint16_t>(3 * sz + prev4[j]);
            }
        }

        // Recursion plans
        for (size_t log_m = 3; log_m <= 10; ++log_m) {
            plans[log_m].clear();
            build_plan(plans[log_m], 0, static_cast<uint16_t>(1u << log_m));
        }
    }

    [[nodiscard]] const Complex* dct_twiddles(size_t n) const noexcept {
        if (n == 1024) return &twiddles[1024];
        if (n == 2048) return &twiddles[1536];
        return &twiddles[n];
    }
};

RadFFTState& state() noexcept {
    static RadFFTState s;
    static std::once_flag once;
    std::call_once(once, [&]() { s.initialize(); });
    return s;
}

// ============================================================================
// Core Pass Implementations (Scalar + SSE3)
// ============================================================================

void dct3_modulate_scalar(float* dst, const float* src, size_t n, const Complex* tw) noexcept {
    const size_t half = n >> 1;
    dst[0] = src[0] + src[0];
    dst[1] = src[half] * kSqrt2;
    for (size_t k = 1; k < half; ++k) {
        const float a = src[k];
        const float b = src[n - k];
        const float c = tw[k].re;
        const float s = tw[k].im; // -sin(pi*k/(2*n))
        dst[2 * k]     = c * a - s * b;
        dst[2 * k + 1] = c * b + s * a;
    }
}

void ripre_scalar(Complex* x, size_t q, const Complex* tw) noexcept {
    // q = N / 4; pairs j and (2*q - j) for j = 1 .. q - 1.
    for (size_t j = 1; j < q; ++j) {
        Complex& p = x[j];
        Complex& r = x[2 * q - j];
        const float re_dif = (p.re - r.re) * 0.5f;
        const float im_sum = (p.im + r.im) * 0.5f;
        const float re_sum = p.re - re_dif;
        const float im_dif = p.im - im_sum;
        const float c = tw[j].re;
        const float s = tw[j].im;
        const float t_re = im_sum * c + re_dif * s;
        const float t_im = re_dif * c - im_sum * s;
        p.re = re_sum - t_re;
        p.im = im_dif + t_im;
        r.re = re_sum + t_re;
        r.im = t_im - im_dif;
    }
}

void radix4_scalar(Complex* out, const Complex* p0, const Complex* p1,
                   const Complex* p2, const Complex* p3,
                   size_t i_begin, size_t i_end, const uint16_t* perm) noexcept {
    for (size_t i = i_begin; i < i_end; ++i) {
        const Complex a = p0[i];
        const Complex b = p1[i];
        const Complex c = p2[i];
        const Complex d = p3[i];

        const float ac_sum_re = a.re + c.re;
        const float ac_dif_re = a.re - c.re;
        const float ac_sum_im = a.im + c.im;
        const float ac_dif_im = a.im - c.im;

        const float bd_sum_re = b.re + d.re;
        const float db_dif_re = d.re - b.re;
        const float bd_sum_im = b.im + d.im;
        const float bd_dif_im = b.im - d.im;

        Complex* dst = out + perm[i];
        dst[0] = {ac_sum_re + bd_sum_re, ac_sum_im + bd_sum_im};
        dst[1] = {ac_dif_re + bd_dif_im, ac_dif_im + db_dif_re};
        dst[2] = {ac_sum_re - bd_sum_re, ac_sum_im - bd_sum_im};
        dst[3] = {ac_dif_re - bd_dif_im, ac_dif_im - db_dif_re};
    }
}

void two_radix2_scalar(Complex* out, const Complex* p0, const Complex* p1,
                       const Complex* p2, const Complex* p3,
                       size_t i_begin, size_t i_end, const uint16_t* perm) noexcept {
    for (size_t i = i_begin; i < i_end; ++i) {
        const Complex a = p0[i];
        const Complex b = p1[i];
        const Complex c = p2[i];
        const Complex d = p3[i];

        Complex* dst = out + perm[i];
        dst[0] = {a.re + c.re, a.im + c.im};
        dst[1] = {a.re - c.re, a.im - c.im};
        dst[2] = {b.re + d.re, b.im + d.im};
        // Exact Bink radfft conjugate-pair sign: (d - b), NOT (b - d)!
        dst[3] = {d.re - b.re, d.im - b.im};
    }
}

void cfpass_scalar(Complex* buf, const std::vector<PassOp>& ops, const Complex* tw_all) noexcept {
    for (const PassOp& op : ops) {
        const size_t m = op.quarter_size;
        Complex* x0 = buf + op.base;
        Complex* x1 = x0 + m;
        Complex* x2 = x0 + 2 * m;
        Complex* x3 = x0 + 3 * m;
        const Complex* tw = tw_all + m;

        for (size_t j = 0; j < m; ++j) {
            const float c = tw[j].re;
            const float s = tw[j].im;

            // z1 = x2 * w, z3 = x3 * conj(w)
            const float z1_re = c * x2[j].re - s * x2[j].im;
            const float z1_im = c * x2[j].im + s * x2[j].re;
            const float z3_re = c * x3[j].re + s * x3[j].im;
            const float z3_im = c * x3[j].im - s * x3[j].re;

            const float s_add_re = z1_re + z3_re;
            const float s_add_im = z1_im + z3_im;
            // s_sub = (-i) * (z1 - z3) = (z1.im - z3.im, -(z1.re - z3.re))
            const float s_sub_re = z1_im - z3_im;
            const float s_sub_im = z3_re - z1_re;

            const Complex u0 = x0[j];
            const Complex u1 = x1[j];

            x0[j] = {u0.re + s_add_re, u0.im + s_add_im};
            x2[j] = {u0.re - s_add_re, u0.im - s_add_im};
            x1[j] = {u1.re + s_sub_re, u1.im + s_sub_im};
            x3[j] = {u1.re - s_sub_re, u1.im - s_sub_im};
        }
    }
}

#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))

__attribute__((target("sse3")))
void cfpass_sse3(Complex* buf, const std::vector<PassOp>& ops, const Complex* tw_all) noexcept {
    const __m128 sign_im = _mm_set_ps(-0.0f, 0.0f, -0.0f, 0.0f);
    for (const PassOp& op : ops) {
        const size_t m = op.quarter_size;
        float* x0 = reinterpret_cast<float*>(buf + op.base);
        float* x1 = x0 + 2 * m;
        float* x2 = x0 + 4 * m;
        float* x3 = x0 + 6 * m;
        const float* tw = reinterpret_cast<const float*>(tw_all + m);

        // m >= 2 (since sz >= 8), so process 2 complex elements (4 floats) per iteration.
        for (size_t j = 0; j < m; j += 2) {
            const size_t o = 2 * j;
            const __m128 w   = _mm_loadu_ps(tw + o);
            const __m128 w_c = _mm_moveldup_ps(w); // [c0, c0, c1, c1]
            const __m128 w_s = _mm_movehdup_ps(w); // [s0, s0, s1, s1]

            const __m128 v2   = _mm_loadu_ps(x2 + o);
            const __m128 v2sw = _mm_shuffle_ps(v2, v2, 0xB1);
            const __m128 z1   = _mm_addsub_ps(_mm_mul_ps(w_c, v2), _mm_mul_ps(w_s, v2sw));

            const __m128 v3   = _mm_loadu_ps(x3 + o);
            const __m128 v3sw = _mm_shuffle_ps(v3, v3, 0xB1);
            // v36 = (c*x3.im - s*x3.re, c*x3.re + s*x3.im) = (z3.im, z3.re)
            const __m128 z3sw = _mm_addsub_ps(_mm_mul_ps(w_c, v3sw), _mm_mul_ps(w_s, v3));
            const __m128 z3   = _mm_shuffle_ps(z3sw, z3sw, 0xB1);

            const __m128 s_add = _mm_add_ps(z1, z3);
            const __m128 z1sw  = _mm_shuffle_ps(z1, z1, 0xB1);
            // dsw = (z1.im - z3.im, z1.re - z3.re)
            const __m128 dsw   = _mm_sub_ps(z1sw, z3sw);
            const __m128 s_sub = _mm_xor_ps(dsw, sign_im); // (z1.im - z3.im, -(z1.re - z3.re))

            const __m128 u0 = _mm_loadu_ps(x0 + o);
            const __m128 u1 = _mm_loadu_ps(x1 + o);

            _mm_storeu_ps(x0 + o, _mm_add_ps(u0, s_add));
            _mm_storeu_ps(x2 + o, _mm_sub_ps(u0, s_add));
            _mm_storeu_ps(x1 + o, _mm_add_ps(u1, s_sub));
            _mm_storeu_ps(x3 + o, _mm_sub_ps(u1, s_sub));
        }
    }
}

#endif // BINK2_X86_64_SIMD

[[nodiscard]] inline int16_t round_even_to_i16(float x) noexcept {
    // Round-to-nearest-even matching _mm_cvtps_epi32 + _mm_packs_epi32.
    if (x >= 32767.0f) return 32767;
    if (x <= -32768.0f) return -32768;
    const float r = std::nearbyint(x);
    return clamp_i16(static_cast<int32_t>(r));
}

void dct_merge_s16_scalar(int16_t* out, float scale, const float* in, size_t n, size_t stride) noexcept {
    const size_t half = n >> 1;
    for (size_t k = 0; k < half; ++k) {
        out[(2 * k)     * stride] = round_even_to_i16(in[k]         * scale);
        out[(2 * k + 1) * stride] = round_even_to_i16(in[n - 1 - k] * scale);
    }
}

#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))

__attribute__((target("sse2")))
void dct_merge_s16_sse2(int16_t* out, float scale, const float* in, size_t n) noexcept {
    const __m128 vscale = _mm_set1_ps(scale);
    const size_t half = n >> 1;
    for (size_t k = 0; k < half; k += 4) {
        const __m128 a = _mm_mul_ps(_mm_loadu_ps(in + k), vscale);
        const __m128 b_raw = _mm_mul_ps(_mm_loadu_ps(in + n - 4 - k), vscale);
        const __m128 b = _mm_shuffle_ps(b_raw, b_raw, _MM_SHUFFLE(0, 1, 2, 3));
        const __m128 lo = _mm_unpacklo_ps(a, b);
        const __m128 hi = _mm_unpackhi_ps(a, b);
        const __m128i ilo = _mm_cvtps_epi32(lo);
        const __m128i ihi = _mm_cvtps_epi32(hi);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 2 * k), _mm_packs_epi32(ilo, ihi));
    }
}

#endif // BINK2_X86_64_SIMD

} // namespace

void init() noexcept {
    (void)state();
}

void rifft(float* out, float* temp, size_t n) noexcept {
    auto& st = state();
    if (n < 2 || n > 2048 || (n & (n - 1)) != 0) return;

    const float a0 = temp[0];
    const float a1 = temp[1];
    temp[0] = (a0 + a1) * 0.5f;
    temp[1] = (a0 - a1) * 0.5f;

    auto* ctemp = reinterpret_cast<Complex*>(temp);
    auto* cout  = reinterpret_cast<Complex*>(out);

    const size_t n4 = n >> 2;
    if (n4 > 0) {
        ripre_scalar(ctemp, n4, &st.twiddles[n4]);
    }

    const size_t m = n >> 1; // Complex FFT size
    if (m == 1) {
        cout[0] = ctemp[0];
        return;
    }
    if (m == 2) {
        cout[0] = {ctemp[0].re + ctemp[1].re, ctemp[0].im + ctemp[1].im};
        cout[1] = {ctemp[0].re - ctemp[1].re, ctemp[0].im - ctemp[1].im};
        return;
    }

    const size_t q = m >> 2;
    const Complex* p0 = ctemp;
    const Complex* p1 = ctemp + q;
    const Complex* p2 = ctemp + 2 * q;
    const Complex* p3 = ctemp + 3 * q;
    const uint16_t* perm = &st.permute[q];

    const size_t split1 = q / 3 + 1;
    const size_t split2 = q - split1 + 1;

    radix4_scalar(cout, p0, p1, p2, p3, 0, split1, perm);
    two_radix2_scalar(cout, p0, p1, p2, p3, split1, split2, perm);
    radix4_scalar(cout, p3, p0, p1, p2, split2, q, perm);

    if (m >= 8) {
        size_t log_m = 0;
        for (size_t t = m; t > 1; t >>= 1) ++log_m;
#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
        if (cpu_features().sse3) {
            cfpass_sse3(cout, st.plans[log_m], st.twiddles.data());
            return;
        }
#endif
        cfpass_scalar(cout, st.plans[log_m], st.twiddles.data());
    }
}

void idct_to_s16(int16_t* out, float scale, float* temp, float* in, size_t n) noexcept {
    auto& st = state();
    if (n < 2 || n > 2048 || (n & (n - 1)) != 0) return;

    dct3_modulate_scalar(temp, in, n, st.dct_twiddles(n));
    rifft(in, temp, n);

#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
    if (n >= 8 && cpu_features().sse2) {
        dct_merge_s16_sse2(out, scale, in, n);
        return;
    }
#endif
    dct_merge_s16_scalar(out, scale, in, n, 1);
}

void idct_to_s16_stereo_interleave(int16_t* out, float scale, float* temp, float* in, size_t n) noexcept {
    auto& st = state();
    if (n < 2 || n > 2048 || (n & (n - 1)) != 0) return;

    dct3_modulate_scalar(temp, in, n, st.dct_twiddles(n));
    rifft(in, temp, n);
    dct_merge_s16_scalar(out, scale, in, n, 2);
}

} // namespace bink2::fft
