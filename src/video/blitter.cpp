#include "bink2/video/blitter.hpp"
#include "bink2/core/cpu_features.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <vector>

#if BINK2_X86_64_SIMD
#include <emmintrin.h>
#endif

namespace bink2 {

namespace {

[[nodiscard]] inline int16_t qround(float x) noexcept {
    return static_cast<int16_t>(static_cast<int32_t>(x + (x < 0.0f ? -0.5f : 0.5f)));
}

[[nodiscard]] inline int16_t mulhi_i16(int16_t a, int16_t b) noexcept {
    return static_cast<int16_t>((static_cast<int32_t>(a) * static_cast<int32_t>(b)) >> 16);
}

[[nodiscard]] inline int16_t add16_wrap(int16_t a, int16_t b) noexcept {
    return static_cast<int16_t>(static_cast<uint16_t>(a) + static_cast<uint16_t>(b));
}

[[nodiscard]] inline int16_t sat_add_i16(int16_t a, int16_t b) noexcept {
    return clamp_i16(static_cast<int32_t>(a) + static_cast<int32_t>(b));
}

[[nodiscard]] inline uint16_t sat_sub_u16(uint16_t a, uint16_t b) noexcept {
    return (a > b) ? static_cast<uint16_t>(a - b) : uint16_t{0};
}

// ============================================================================
// 4:2:0 Edge-Clamped 3:1 Upsampling
// ============================================================================

// Computes upsampled chroma row `out_c16[0 .. count-1]` (values 0..4080) for luma row `y`
// and luma columns `[src_x .. src_x + count - 1]` of an image of full size `img_w x img_h`.
void upsample_chroma_row(
    const Plane& cplane,
    uint32_t img_w,
    uint32_t img_h,
    uint32_t y,
    uint32_t src_x,
    uint32_t count,
    uint16_t* out_c16) noexcept {
    const uint32_t cw = (img_w + 1u) >> 1;
    const uint32_t ch = (img_h + 1u) >> 1;

    if (cw == 0 || ch == 0 || cplane.buffer == nullptr) {
        std::memset(out_c16, 0, count * sizeof(uint16_t));

        return;
    }

    const uint32_t cy = std::min(y >> 1, ch - 1u);
    const uint32_t row_near = cy;
    const uint32_t row_far = ((y & 1u) == 0) ? (cy > 0 ? cy - 1u : 0u) : std::min(ch - 1u, cy + 1u);

    const uint8_t* p_near = cplane.row(row_near);
    const uint8_t* p_far = cplane.row(row_far);

    auto vert = [&](uint32_t cx) noexcept -> uint16_t {
        return static_cast<uint16_t>(3u * p_near[cx] + p_far[cx]);
    };

    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t lx = src_x + i;
        const uint32_t cx = std::min(lx >> 1, cw - 1u);
        const uint32_t cx_nbr =
            ((lx & 1u) == 0) ? (cx > 0 ? cx - 1u : 0u) : std::min(cw - 1u, cx + 1u);

        out_c16[i] = static_cast<uint16_t>(3u * vert(cx) + vert(cx_nbr));
    }
}

// ============================================================================
// Scalar Row Kernels
// ============================================================================

struct RowParams {
    int16_t c_y, c_cr_r, c_cr_g, c_cb_g, c_cb_b;
    int16_t dr0, dr1, dg0, dg1, db0, db1;  // even/odd column dither for current row
    uint8_t r_rshift, r_lshift;
    uint8_t g_rshift, g_lshift;
    uint8_t b_rshift, b_lshift;
    uint8_t a_rshift, a_lshift;
};

void row_rgba32_scalar(
    uint8_t* dst,
    const uint8_t* y_row,
    const uint16_t* cr_row,
    const uint16_t* cb_row,
    const uint8_t* a_row,
    uint32_t src_x,
    uint32_t count,
    const RowParams& p,
    bool argb_order) noexcept {
    for (uint32_t i = 0; i < count; ++i) {
        const bool odd = ((src_x + i) & 1u) != 0;
        const int16_t y_q = static_cast<int16_t>(static_cast<uint16_t>(y_row[i]) << 7);
        const int16_t cr_q = static_cast<int16_t>(cr_row[i] << 3);
        const int16_t cb_q = static_cast<int16_t>(cb_row[i] << 3);

        const int16_t yt = mulhi_i16(y_q, p.c_y);
        const int16_t r_q3 =
            add16_wrap(add16_wrap(yt, mulhi_i16(cr_q, p.c_cr_r)), odd ? p.dr1 : p.dr0);
        const int16_t g_q3 = add16_wrap(
            add16_wrap(add16_wrap(yt, mulhi_i16(cr_q, p.c_cr_g)), mulhi_i16(cb_q, p.c_cb_g)),
            odd ? p.dg1 : p.dg0);
        const int16_t b_q3 =
            add16_wrap(add16_wrap(yt, mulhi_i16(cb_q, p.c_cb_b)), odd ? p.db1 : p.db0);

        const uint8_t r = clamp_u8(r_q3 >> 3);
        const uint8_t g = clamp_u8(g_q3 >> 3);
        const uint8_t b = clamp_u8(b_q3 >> 3);
        const uint8_t a = a_row ? a_row[i] : uint8_t{0xFF};

        if (argb_order) {
            dst[4 * i + 0] = a;
            dst[4 * i + 1] = r;
            dst[4 * i + 2] = g;
            dst[4 * i + 3] = b;
        } else {
            dst[4 * i + 0] = r;
            dst[4 * i + 1] = g;
            dst[4 * i + 2] = b;
            dst[4 * i + 3] = a;
        }
    }
}

void row_any16_scalar(
    uint8_t* dst,
    const uint8_t* y_row,
    const uint16_t* cr_row,
    const uint16_t* cb_row,
    const uint8_t* a_row,
    uint32_t src_x,
    uint32_t count,
    const RowParams& p) noexcept {
    const int16_t dr_off[2] = {sat_add_i16(p.dr0, 0x7800), sat_add_i16(p.dr1, 0x7800)};
    const int16_t dg_off[2] = {sat_add_i16(p.dg0, 0x7800), sat_add_i16(p.dg1, 0x7800)};
    const int16_t db_off[2] = {sat_add_i16(p.db0, 0x7800), sat_add_i16(p.db1, 0x7800)};

    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t parity = (src_x + i) & 1u;
        const int16_t y_q = static_cast<int16_t>(static_cast<uint16_t>(y_row[i]) << 7);
        const int16_t cr_q = static_cast<int16_t>(cr_row[i] << 3);
        const int16_t cb_q = static_cast<int16_t>(cb_row[i] << 3);

        const int16_t yt = mulhi_i16(y_q, p.c_y);
        const int16_t vr = add16_wrap(yt, mulhi_i16(cr_q, p.c_cr_r));
        const int16_t vg =
            add16_wrap(add16_wrap(yt, mulhi_i16(cr_q, p.c_cr_g)), mulhi_i16(cb_q, p.c_cb_g));
        const int16_t vb = add16_wrap(yt, mulhi_i16(cb_q, p.c_cb_b));

        const uint16_t cr_c =
            sat_sub_u16(static_cast<uint16_t>(sat_add_i16(vr, dr_off[parity])), 0x7800u);
        const uint16_t cg_c =
            sat_sub_u16(static_cast<uint16_t>(sat_add_i16(vg, dg_off[parity])), 0x7800u);
        const uint16_t cb_c =
            sat_sub_u16(static_cast<uint16_t>(sat_add_i16(vb, db_off[parity])), 0x7800u);

        const uint16_t r_out = static_cast<uint16_t>((cr_c >> p.r_rshift) << p.r_lshift);
        const uint16_t g_out = static_cast<uint16_t>((cg_c >> p.g_rshift) << p.g_lshift);
        const uint16_t b_out = static_cast<uint16_t>((cb_c >> p.b_rshift) << p.b_lshift);

        // Bit-exact Bink 16-bit alpha quirk: unshifted 8-bit alpha shifted right by (11 - a_bits).
        const int16_t a8 = static_cast<int16_t>(a_row ? a_row[i] : uint8_t{0xFF});
        const uint16_t a_out =
            static_cast<uint16_t>(static_cast<uint16_t>(a8 >> p.a_rshift) << p.a_lshift);

        const uint16_t px = static_cast<uint16_t>(r_out | g_out | b_out | a_out);

        std::memcpy(dst + 2 * i, &px, sizeof(uint16_t));
    }
}

// ============================================================================
// x86-64 SSE2 Vectorized Row Kernels (100% Bit-Identical to Scalar)
// ============================================================================

#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))

__attribute__((target("sse2"))) void row_rgba32_sse2(
    uint8_t* dst,
    const uint8_t* y_row,
    const uint16_t* cr_row,
    const uint16_t* cb_row,
    const uint8_t* a_row,
    uint32_t src_x,
    uint32_t count,
    const RowParams& p,
    bool argb_order) noexcept {
    const __m128i zero = _mm_setzero_si128();
    const __m128i vcy = _mm_set1_epi16(p.c_y);
    const __m128i vcrr = _mm_set1_epi16(p.c_cr_r);
    const __m128i vcrg = _mm_set1_epi16(p.c_cr_g);
    const __m128i vcbg = _mm_set1_epi16(p.c_cb_g);
    const __m128i vcbb = _mm_set1_epi16(p.c_cb_b);

    const bool odd_start = (src_x & 1u) != 0;
    const __m128i vdr = odd_start
        ? _mm_setr_epi16(p.dr1, p.dr0, p.dr1, p.dr0, p.dr1, p.dr0, p.dr1, p.dr0)
        : _mm_setr_epi16(p.dr0, p.dr1, p.dr0, p.dr1, p.dr0, p.dr1, p.dr0, p.dr1);
    const __m128i vdg = odd_start
        ? _mm_setr_epi16(p.dg1, p.dg0, p.dg1, p.dg0, p.dg1, p.dg0, p.dg1, p.dg0)
        : _mm_setr_epi16(p.dg0, p.dg1, p.dg0, p.dg1, p.dg0, p.dg1, p.dg0, p.dg1);
    const __m128i vdb = odd_start
        ? _mm_setr_epi16(p.db1, p.db0, p.db1, p.db0, p.db1, p.db0, p.db1, p.db0)
        : _mm_setr_epi16(p.db0, p.db1, p.db0, p.db1, p.db0, p.db1, p.db0, p.db1);
    const __m128i vff = _mm_set1_epi8(static_cast<char>(0xFF));

    uint32_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m128i y8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y_row + i));
        const __m128i yq = _mm_slli_epi16(_mm_unpacklo_epi8(y8, zero), 7);
        const __m128i crq =
            _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(cr_row + i)), 3);
        const __m128i cbq =
            _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(cb_row + i)), 3);

        const __m128i yt = _mm_mulhi_epi16(yq, vcy);
        const __m128i rq = _mm_add_epi16(_mm_add_epi16(yt, _mm_mulhi_epi16(crq, vcrr)), vdr);
        const __m128i gq = _mm_add_epi16(
            _mm_add_epi16(
                _mm_add_epi16(yt, _mm_mulhi_epi16(crq, vcrg)),
                _mm_mulhi_epi16(cbq, vcbg)),
            vdg);
        const __m128i bq = _mm_add_epi16(_mm_add_epi16(yt, _mm_mulhi_epi16(cbq, vcbb)), vdb);

        const __m128i r8 = _mm_packus_epi16(_mm_srai_epi16(rq, 3), zero);
        const __m128i g8 = _mm_packus_epi16(_mm_srai_epi16(gq, 3), zero);
        const __m128i b8 = _mm_packus_epi16(_mm_srai_epi16(bq, 3), zero);
        const __m128i a8 =
            a_row ? _mm_loadl_epi64(reinterpret_cast<const __m128i*>(a_row + i)) : vff;

        __m128i p0;
        __m128i p1;

        if (argb_order) {
            const __m128i ar = _mm_unpacklo_epi8(a8, r8);
            const __m128i gb = _mm_unpacklo_epi8(g8, b8);
            p0 = _mm_unpacklo_epi16(ar, gb);
            p1 = _mm_unpackhi_epi16(ar, gb);
        } else {
            const __m128i rg = _mm_unpacklo_epi8(r8, g8);
            const __m128i ba = _mm_unpacklo_epi8(b8, a8);
            p0 = _mm_unpacklo_epi16(rg, ba);
            p1 = _mm_unpackhi_epi16(rg, ba);
        }

        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 4 * i), p0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 4 * i + 16), p1);
    }

    if (i < count) {
        row_rgba32_scalar(
            dst + 4 * i,
            y_row + i,
            cr_row + i,
            cb_row + i,
            a_row ? (a_row + i) : nullptr,
            src_x + i,
            count - i,
            p,
            argb_order);
    }
}

__attribute__((target("sse2"))) void row_any16_sse2(
    uint8_t* dst,
    const uint8_t* y_row,
    const uint16_t* cr_row,
    const uint16_t* cb_row,
    const uint8_t* a_row,
    uint32_t src_x,
    uint32_t count,
    const RowParams& p) noexcept {
    const __m128i zero = _mm_setzero_si128();
    const __m128i vcy = _mm_set1_epi16(p.c_y);
    const __m128i vcrr = _mm_set1_epi16(p.c_cr_r);
    const __m128i vcrg = _mm_set1_epi16(p.c_cr_g);
    const __m128i vcbg = _mm_set1_epi16(p.c_cb_g);
    const __m128i vcbb = _mm_set1_epi16(p.c_cb_b);
    const __m128i v7800 = _mm_set1_epi16(0x7800);

    const bool odd_start = (src_x & 1u) != 0;
    const int16_t dr0 = sat_add_i16(p.dr0, 0x7800);
    const int16_t dr1 = sat_add_i16(p.dr1, 0x7800);
    const int16_t dg0 = sat_add_i16(p.dg0, 0x7800);
    const int16_t dg1 = sat_add_i16(p.dg1, 0x7800);
    const int16_t db0 = sat_add_i16(p.db0, 0x7800);
    const int16_t db1 = sat_add_i16(p.db1, 0x7800);

    const __m128i vdr = odd_start ? _mm_setr_epi16(dr1, dr0, dr1, dr0, dr1, dr0, dr1, dr0)
                                  : _mm_setr_epi16(dr0, dr1, dr0, dr1, dr0, dr1, dr0, dr1);
    const __m128i vdg = odd_start ? _mm_setr_epi16(dg1, dg0, dg1, dg0, dg1, dg0, dg1, dg0)
                                  : _mm_setr_epi16(dg0, dg1, dg0, dg1, dg0, dg1, dg0, dg1);
    const __m128i vdb = odd_start ? _mm_setr_epi16(db1, db0, db1, db0, db1, db0, db1, db0)
                                  : _mm_setr_epi16(db0, db1, db0, db1, db0, db1, db0, db1);

    const __m128i vrr = _mm_cvtsi32_si128(p.r_rshift);
    const __m128i vrl = _mm_cvtsi32_si128(p.r_lshift);
    const __m128i vgr = _mm_cvtsi32_si128(p.g_rshift);
    const __m128i vgl = _mm_cvtsi32_si128(p.g_lshift);
    const __m128i vbr = _mm_cvtsi32_si128(p.b_rshift);
    const __m128i vbl = _mm_cvtsi32_si128(p.b_lshift);
    const __m128i var = _mm_cvtsi32_si128(p.a_rshift);
    const __m128i val = _mm_cvtsi32_si128(p.a_lshift);
    const __m128i vff = _mm_set1_epi16(0x00FF);

    uint32_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m128i y8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y_row + i));
        const __m128i yq = _mm_slli_epi16(_mm_unpacklo_epi8(y8, zero), 7);
        const __m128i crq =
            _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(cr_row + i)), 3);
        const __m128i cbq =
            _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(cb_row + i)), 3);

        const __m128i yt = _mm_mulhi_epi16(yq, vcy);
        const __m128i vr = _mm_add_epi16(yt, _mm_mulhi_epi16(crq, vcrr));
        const __m128i vg = _mm_add_epi16(
            _mm_add_epi16(yt, _mm_mulhi_epi16(crq, vcrg)),
            _mm_mulhi_epi16(cbq, vcbg));
        const __m128i vb = _mm_add_epi16(yt, _mm_mulhi_epi16(cbq, vcbb));

        const __m128i rc = _mm_subs_epu16(_mm_adds_epi16(vr, vdr), v7800);
        const __m128i gc = _mm_subs_epu16(_mm_adds_epi16(vg, vdg), v7800);
        const __m128i bc = _mm_subs_epu16(_mm_adds_epi16(vb, vdb), v7800);

        const __m128i ro = _mm_sll_epi16(_mm_srl_epi16(rc, vrr), vrl);
        const __m128i go = _mm_sll_epi16(_mm_srl_epi16(gc, vgr), vgl);
        const __m128i bo = _mm_sll_epi16(_mm_srl_epi16(bc, vbr), vbl);

        const __m128i a16 = a_row
            ? _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(a_row + i)), zero)
            : vff;
        const __m128i ao = _mm_sll_epi16(_mm_sra_epi16(a16, var), val);

        const __m128i px = _mm_or_si128(_mm_or_si128(ro, go), _mm_or_si128(bo, ao));

        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 2 * i), px);
    }

    if (i < count) {
        row_any16_scalar(
            dst + 2 * i,
            y_row + i,
            cr_row + i,
            cb_row + i,
            a_row ? (a_row + i) : nullptr,
            src_x + i,
            count - i,
            p);
    }
}

#endif  // BINK2_X86_64_SIMD

}  // namespace

std::atomic<bool>& Blitter::force_scalar() noexcept {
    static std::atomic<bool> flag{false};

    return flag;
}

Expected<void> Blitter::init(
    SurfaceFormat format,
    uint32_t bflags,
    const std::array<float, 16>& colorspace) noexcept {
    uint8_t r_sh = 0;
    uint8_t r_bits = 0;
    uint8_t g_sh = 0;
    uint8_t g_bits = 0;
    uint8_t b_sh = 0;
    uint8_t b_bits = 0;
    uint8_t a_sh = 0;
    uint8_t a_bits = 0;
    uint32_t fmt_flags = 0;

    switch (format) {
        case SurfaceFormat::BGRx32:
        case SurfaceFormat::BGRA32:
            r_sh = 16;
            r_bits = 8;
            g_sh = 8;
            g_bits = 8;
            b_sh = 0;
            b_bits = 8;
            a_sh = 24;
            a_bits = 8;

            bpp_ = 4;
            kernel_ = Kernel::Rgba32;
            fmt_flags = 0x4u;
            has_alpha_fmt_ = (format == SurfaceFormat::BGRA32);
            break;
        case SurfaceFormat::RGBx32:
        case SurfaceFormat::RGBA32:
            r_sh = 0;
            r_bits = 8;
            g_sh = 8;
            g_bits = 8;
            b_sh = 16;
            b_bits = 8;
            a_sh = 24;
            a_bits = 8;

            bpp_ = 4;
            kernel_ = Kernel::Rgba32;
            fmt_flags = 0x0u;
            has_alpha_fmt_ = (format == SurfaceFormat::RGBA32);
            break;
        case SurfaceFormat::ARGB32:
            r_sh = 16;
            r_bits = 8;
            g_sh = 8;
            g_bits = 8;
            b_sh = 0;
            b_bits = 8;
            a_sh = 24;
            a_bits = 8;

            bpp_ = 4;
            kernel_ = Kernel::Argb32;
            fmt_flags = 0x0u;
            has_alpha_fmt_ = true;
            break;
        case SurfaceFormat::RGB565:
            r_sh = 11;
            r_bits = 5;
            g_sh = 5;
            g_bits = 6;
            b_sh = 0;
            b_bits = 5;
            a_sh = 0;
            a_bits = 0;

            bpp_ = 2;
            kernel_ = Kernel::Any16;
            fmt_flags = 0x0u;
            has_alpha_fmt_ = false;
            break;
        case SurfaceFormat::RGB5551:
        case SurfaceFormat::RGB555:
            r_sh = 10;
            r_bits = 5;
            g_sh = 5;
            g_bits = 5;
            b_sh = 0;
            b_bits = 5;
            a_sh = 15;
            a_bits = 1;

            bpp_ = 2;
            kernel_ = Kernel::Any16;
            fmt_flags = 0x0u;
            has_alpha_fmt_ = (format == SurfaceFormat::RGB5551);
            break;
        default:
            bpp_ = 0;

            return std::unexpected(
                Error{ErrorCode::UnsupportedFeature, "Unsupported Bink surface format."});
    }

    format_ = format;
    grayscale_ = (bflags & blit_flags::kGrayscale) != 0;

    // Validate & transform colorspace matrix (`setup_blit_colorspace`).
    float cs[16];

    std::memcpy(cs, colorspace.data(), sizeof(cs));

    bool swap_crcb = false;
    bool is_valid = true;
    const bool y_eq = (cs[13] == cs[12] && cs[14] == cs[12]);

    if (y_eq && cs[2] == 0.0f && cs[4] == 0.0f) {
        swap_crcb = false;
    } else if (y_eq && cs[0] == 0.0f && cs[6] == 0.0f) {
        swap_crcb = true;
        std::swap(cs[0], cs[4]);
        std::swap(cs[1], cs[5]);
        std::swap(cs[2], cs[6]);
    } else {
        is_valid = false;
    }

    // Apply explicit Cr/Cb source swap if requested.
    if ((bflags & blit_flags::kSwapCrCb) != 0) {
        swap_crcb = !swap_crcb;
    }

    // Apply R/B output swap (format BGRA XOR user flag).
    if (((fmt_flags ^ bflags) & blit_flags::kSwapRB) != 0) {
        std::swap(cs[0], cs[6]);   // Cr->R <-> Cb->B
        std::swap(cs[1], cs[5]);   // Cr->G <-> Cb->G
        std::swap(cs[8], cs[10]);  // bias_R <-> bias_B
        swap_crcb = !swap_crcb;
    }

    float y_c = cs[12];
    float cr_r = cs[0];
    float cr_g = cs[1];
    float cb_g = cs[5];
    float cb_b = cs[6];
    float b_r = cs[8];
    float b_g = cs[9];
    float b_b = cs[10];

    if (grayscale_) {
        const float neutral = std::bit_cast<float>(0x3f008081u);  // 128.0f / 255.0f

        b_r += cr_r * neutral;
        b_g += (cr_g + cb_g) * neutral;
        b_b += cb_b * neutral;
        cr_r = cr_g = cb_g = cb_b = 0.0f;
    }

    // An invalid matrix gives a solid colour. RAD sets it after the swap of
    // red and blue, so that it is red in RGBA and blue in BGRA.
    if (!is_valid) {
        y_c = cr_r = cr_g = cb_g = cb_b = b_g = b_b = 0.0f;
        b_r = 1.0f;
    }

    swap_crcb_ = swap_crcb;

    c_y_ = qround(y_c * 4096.0f);
    c_cr_r_ = qround(cr_r * 4096.0f);
    c_cr_g_ = qround(cr_g * 4096.0f);
    c_cb_g_ = qround(cb_g * 4096.0f);
    c_cb_b_ = qround(cb_b * 4096.0f);

    const int16_t br_q = qround(b_r * 2048.0f);
    const int16_t bg_q = qround(b_g * 2048.0f);
    const int16_t bb_q = qround(b_b * 2048.0f);

    // 2x2 ordered Bayer dithering: [[0, 2], [3, 1]] << (9 - bits).
    static constexpr int16_t kBayer[2][2] = {{0, 2}, {3, 1}};
    const int sr = 9 - r_bits;
    const int sg = 9 - g_bits;
    const int sb = 9 - b_bits;

    for (int ry = 0; ry < 2; ++ry) {
        for (int rx = 0; rx < 2; ++rx) {
            dither_r_[ry][rx] = static_cast<int16_t>(br_q + (kBayer[ry][rx] << sr));
            dither_g_[ry][rx] = static_cast<int16_t>(bg_q + (kBayer[ry][rx] << sg));
            dither_b_[ry][rx] = static_cast<int16_t>(bb_q + (kBayer[ry][rx] << sb));
        }
    }

    r_rshift_ = static_cast<uint8_t>(11 - r_bits);
    r_lshift_ = r_sh;
    g_rshift_ = static_cast<uint8_t>(11 - g_bits);
    g_lshift_ = g_sh;
    b_rshift_ = static_cast<uint8_t>(11 - b_bits);
    b_lshift_ = b_sh;
    a_rshift_ = static_cast<uint8_t>(11 - a_bits);
    a_lshift_ = a_sh;

    return {};
}

void Blitter::blit_rect(
    const FramePlaneSet& src,
    uint32_t img_w,
    uint32_t img_h,
    uint32_t src_x,
    uint32_t src_y,
    uint32_t src_w,
    uint32_t src_h,
    uint8_t* dst,
    int32_t dst_pitch,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_x,
    uint32_t dst_y) const noexcept {
    if (!is_initialized() || dst == nullptr || src.y.buffer == nullptr) {
        return;
    }
    if (src_x >= img_w || src_y >= img_h || dst_x >= dst_w || dst_y >= dst_h) {
        return;
    }

    const uint32_t copy_w = std::min({src_w, img_w - src_x, dst_w - dst_x});
    const uint32_t copy_h = std::min({src_h, img_h - src_y, dst_h - dst_y});

    if (copy_w == 0 || copy_h == 0) {
        return;
    }

    // Handle negative pitch (bottom-up DIB flip matching BinkCopyToBufferRect).
    uint8_t* dst_base = dst;
    uint32_t eff_dst_y = dst_y;

    if (dst_pitch < 0) {
        const int64_t adj = static_cast<int64_t>(eff_dst_y) - static_cast<int64_t>(dst_h) + 1;
        dst_base = dst + adj * static_cast<int64_t>(dst_pitch);
        eff_dst_y = 0;
    }

    const Plane& plane_cr = grayscale_ ? src.y : (swap_crcb_ ? src.cb : src.cr);
    const Plane& plane_cb = grayscale_ ? src.y : (swap_crcb_ ? src.cr : src.cb);
    const bool use_alpha = has_alpha_fmt_ && (src.alpha.buffer != nullptr);

    std::vector<uint16_t> cr_up(copy_w);
    std::vector<uint16_t> cb_up(copy_w);

    RowParams rp{};
    rp.c_y = c_y_;
    rp.c_cr_r = c_cr_r_;
    rp.c_cr_g = c_cr_g_;
    rp.c_cb_g = c_cb_g_;
    rp.c_cb_b = c_cb_b_;
    rp.r_rshift = r_rshift_;
    rp.r_lshift = r_lshift_;
    rp.g_rshift = g_rshift_;
    rp.g_lshift = g_lshift_;
    rp.b_rshift = b_rshift_;
    rp.b_lshift = b_lshift_;
    rp.a_rshift = a_rshift_;
    rp.a_lshift = a_lshift_;

#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
    const bool use_sse2 = !force_scalar().load(std::memory_order_relaxed) && cpu_features().sse2;
#endif

    for (uint32_t row = 0; row < copy_h; ++row) {
        const uint32_t sy = src_y + row;
        const uint32_t dy = eff_dst_y + row;
        const uint32_t ypar = sy & 1u;

        rp.dr0 = dither_r_[ypar][0];
        rp.dr1 = dither_r_[ypar][1];
        rp.dg0 = dither_g_[ypar][0];
        rp.dg1 = dither_g_[ypar][1];
        rp.db0 = dither_b_[ypar][0];
        rp.db1 = dither_b_[ypar][1];

        if (grayscale_) {
            std::fill(cr_up.begin(), cr_up.end(), uint16_t{0});
            std::fill(cb_up.begin(), cb_up.end(), uint16_t{0});
        } else {
            upsample_chroma_row(plane_cr, img_w, img_h, sy, src_x, copy_w, cr_up.data());
            upsample_chroma_row(plane_cb, img_w, img_h, sy, src_x, copy_w, cb_up.data());
        }

        const uint8_t* y_ptr = src.y.row(sy) + src_x;
        const uint8_t* a_ptr = use_alpha ? (src.alpha.row(sy) + src_x) : nullptr;
        uint8_t* out_row = dst_base + static_cast<ptrdiff_t>(dy) * dst_pitch
            + static_cast<ptrdiff_t>(dst_x) * bpp_;

        if (kernel_ == Kernel::Any16) {
#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
            if (use_sse2) {
                row_any16_sse2(
                    out_row,
                    y_ptr,
                    cr_up.data(),
                    cb_up.data(),
                    a_ptr,
                    src_x,
                    copy_w,
                    rp);
                continue;
            }
#endif
            row_any16_scalar(out_row, y_ptr, cr_up.data(), cb_up.data(), a_ptr, src_x, copy_w, rp);
        } else {
            const bool argb = (kernel_ == Kernel::Argb32);
#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
            if (use_sse2) {
                row_rgba32_sse2(
                    out_row,
                    y_ptr,
                    cr_up.data(),
                    cb_up.data(),
                    a_ptr,
                    src_x,
                    copy_w,
                    rp,
                    argb);
                continue;
            }
#endif
            row_rgba32_scalar(
                out_row,
                y_ptr,
                cr_up.data(),
                cb_up.data(),
                a_ptr,
                src_x,
                copy_w,
                rp,
                argb);
        }
    }
}

}  // namespace bink2
