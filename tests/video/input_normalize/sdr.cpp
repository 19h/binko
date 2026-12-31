#include "support/test_harness.hpp"
#include "bink2/video/input_normalize.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

const float kTestSdrRec2020To709[9] = {
    1.660491f,
    -0.58764118f,
    -0.07284983f,
    -0.12455053f,
    1.1329f,
    -0.0083494345f,
    -0.018150765f,
    -0.10057883f,
    1.1187296f,
};

}  // namespace

BINK2_TEST(input_sdr_float_matrix_and_bgra) {
    const float f1[4] = {0.5f, 0.25f, 0.1f, 1.0f};
    const float f4[4] = {0.05f, 0.9f, 0.3f, 1.0f};
    uint8_t bgra[4];

    bink2::rad_convert_float_rgb_to_bgra8(f1, 1, 1, 4, bgra, 4);
    CHECK_EQ(bgra[0], 79u);   // B
    CHECK_EQ(bgra[1], 129u);  // G
    CHECK_EQ(bgra[2], 215u);  // R
    CHECK_EQ(bgra[3], 255u);

    bink2::RadSdrFloatConvertOptions o;
    o.force_rec709 = true;

    bink2::rad_convert_float_rgb_to_bgra8(f1, 1, 1, 4, bgra, 4, o);
    CHECK_EQ(bgra[0], 89u);
    CHECK_EQ(bgra[1], 137u);
    CHECK_EQ(bgra[2], 188u);
    CHECK_EQ(bgra[3], 255u);

    bink2::rad_convert_float_rgb_to_bgra8(f4, 1, 1, 4, bgra, 4);
    CHECK_EQ(bgra[0], 135u);
    CHECK_EQ(bgra[1], 255u);
    CHECK_EQ(bgra[2], 0u);
    CHECK_EQ(bgra[3], 255u);

    bink2::rad_convert_float_rgb_to_bgra8(f4, 1, 1, 4, bgra, 4, o);
    CHECK_EQ(bgra[0], 149u);
    CHECK_EQ(bgra[1], 243u);
    CHECK_EQ(bgra[2], 63u);
    CHECK_EQ(bgra[3], 255u);

    float m[9];

    // ForceRec709 -> Rec.709 target is identity.
    CHECK(
        !bink2::rad_exr_color_matrix_to(true, false, nullptr, bink2::kRadRec709Chromaticities, m));
    CHECK_EQ(m[0], 1.0f);
    CHECK_EQ(m[8], 1.0f);

    // Default float source Rec.2020 -> Rec.709 target applies the matrix.
    CHECK(
        bink2::rad_exr_color_matrix_to(false, false, nullptr, bink2::kRadRec709Chromaticities, m));

    for (int i = 0; i < 9; ++i) {
        CHECK(std::fabs(m[i] - kTestSdrRec2020To709[i]) < 2e-6f);
    }

    // Rec.709 chromaticities match the SDR target (identity).
    CHECK(!bink2::rad_exr_color_matrix_to(
        false,
        true,
        bink2::kRadRec709Chromaticities,
        bink2::kRadRec709Chromaticities,
        m));

    // Rec.2020 chromaticities match the default source.
    CHECK(
        bink2::rad_exr_color_matrix_to(
            false,
            true,
            bink2::kRadRec2020Chromaticities,
            bink2::kRadRec709Chromaticities,
            m));

    for (int i = 0; i < 9; ++i) {
        CHECK(std::fabs(m[i] - kTestSdrRec2020To709[i]) < 2e-6f);
    }

    // P3 differs from Rec.709 and produces another non-identity matrix.
    const float p3[8] = {0.68f, 0.32f, 0.265f, 0.69f, 0.15f, 0.06f, 0.3127f, 0.329f};
    CHECK(bink2::rad_exr_color_matrix_to(false, true, p3, bink2::kRadRec709Chromaticities, m));
    CHECK(std::fabs(m[0] - kTestSdrRec2020To709[0]) > 1e-4f);

    // Invalid chromaticities fall back to Rec.2020 -> Rec.709.
    const float bad[8] = {10.0f, 0.33f, 0.30f, 0.60f, 0.15f, 0.06f, 0.3127f, 0.329f};
    CHECK(bink2::rad_exr_color_matrix_to(false, true, bad, bink2::kRadRec709Chromaticities, m));

    for (int i = 0; i < 9; ++i) {
        CHECK(std::fabs(m[i] - kTestSdrRec2020To709[i]) < 2e-6f);
    }

    // HDR matrix API remains Rec.2020-targeted.
    CHECK(bink2::rad_exr_color_matrix(true, false, nullptr, m));
    CHECK(std::fabs(m[0] - 0.627403915f) < 2e-6f);
}

BINK2_TEST(input_sdr_float_planes_and_alpha_golden) {
    auto run = [](const float* rgba,
                  uint32_t w,
                  uint32_t h,
                  const bink2::RadSdrFloatConvertOptions& o,
                  std::vector<uint8_t>& y,
                  std::vector<uint8_t>& cr,
                  std::vector<uint8_t>& cb,
                  std::vector<uint8_t>& a) {
        const uint32_t cw = (w + 1) / 2;
        const uint32_t ch = (h + 1) / 2;

        y.assign(w * h, 0);
        a.assign(w * h, 0);
        cr.assign(cw * ch, 0);
        cb.assign(cw * ch, 0);

        bink2::rad_normalize_float_to_sdr(
            rgba,
            w,
            h,
            w * 4,
            y.data(),
            cr.data(),
            cb.data(),
            a.data(),
            w,
            cw,
            o);
    };

    std::vector<uint8_t> y;
    std::vector<uint8_t> cr;
    std::vector<uint8_t> cb;
    std::vector<uint8_t> a;
    const float f1[4] = {0.5f, 0.25f, 0.1f, 1.0f};
    bink2::RadSdrFloatConvertOptions o;

    run(f1, 1, 1, o, y, cr, cb, a);
    CHECK_EQ(y[0], 149u);
    CHECK_EQ(cr[0], 175u);
    CHECK_EQ(cb[0], 88u);
    CHECK_EQ(a[0], 255u);

    const float f4[4] = {0.05f, 0.9f, 0.3f, 1.0f};
    run(f4, 1, 1, o, y, cr, cb, a);
    CHECK_EQ(y[0], 165u);
    CHECK_EQ(cr[0], 10u);
    CHECK_EQ(cb[0], 111u);

    o.force_rec709 = true;
    run(f1, 1, 1, o, y, cr, cb, a);
    CHECK_EQ(y[0], 147u);
    CHECK_EQ(cr[0], 157u);
    CHECK_EQ(cb[0], 95u);

    run(f4, 1, 1, o, y, cr, cb, a);
    CHECK_EQ(y[0], 178u);
    CHECK_EQ(cr[0], 46u);
    CHECK_EQ(cb[0], 111u);

    // Rec.709 chromaticities on the EXR path also skip the matrix.
    bink2::RadSdrFloatConvertOptions och;
    och.use_chromaticities = true;
    std::memcpy(och.chromaticities, bink2::kRadRec709Chromaticities, 32);

    run(f1, 1, 1, och, y, cr, cb, a);
    CHECK_EQ(y[0], 147u);
    CHECK_EQ(cr[0], 157u);
    CHECK_EQ(cb[0], 95u);

    // 2x2 straight block: (0.5,0.1,0.1) alpha 1 and (0.1,0.1,0.5) alpha .25.
    const float pat[16] = {
        0.5f,
        0.1f,
        0.1f,
        1.0f,
        0.1f,
        0.1f,
        0.5f,
        0.25f,
        0.1f,
        0.1f,
        0.5f,
        0.25f,
        0.1f,
        0.1f,
        0.5f,
        0.25f,
    };
    bink2::RadSdrFloatConvertOptions po;
    po.has_alpha = true;
    po.alpha_weight = true;

    run(pat, 2, 2, po, y, cr, cb, a);
    CHECK_EQ(y[0], 114u);
    CHECK_EQ(y[1], 96u);
    CHECK_EQ(y[2], 96u);
    CHECK_EQ(y[3], 96u);

    CHECK_EQ(cr[0], 167u);
    CHECK_EQ(cb[0], 143u);

    CHECK_EQ(a[0], 255u);
    CHECK_EQ(a[1], 64u);
    CHECK_EQ(a[2], 64u);
    CHECK_EQ(a[3], 64u);

    // /NoAlphaWeight disables the 2x2 alpha weighting.
    po.alpha_weight = false;

    run(pat, 2, 2, po, y, cr, cb, a);
    CHECK_EQ(y[0], 114u);
    CHECK_EQ(cr[0], 137u);
    CHECK_EQ(cb[0], 166u);

    // /AlphaPremulOut multiplies RGB by alpha in float and disables weighting.
    po.alpha_weight = true;
    po.premul_out = true;

    run(pat, 2, 2, po, y, cr, cb, a);
    CHECK_EQ(y[0], 114u);
    CHECK_EQ(y[1], 48u);
    CHECK_EQ(cr[0], 142u);
    CHECK_EQ(cb[0], 147u);
    CHECK_EQ(a[0], 255u);
    CHECK_EQ(a[1], 64u);

    // /AlphaPremulIn unpremultiplies a premultiplied input in float.
    const float pat_pin[16] = {
        0.5f,
        0.1f,
        0.1f,
        1.0f,
        0.025f,
        0.025f,
        0.125f,
        0.25f,
        0.025f,
        0.025f,
        0.125f,
        0.25f,
        0.025f,
        0.025f,
        0.125f,
        0.25f,
    };
    bink2::RadSdrFloatConvertOptions pin;
    pin.has_alpha = true;
    pin.alpha_weight = true;
    pin.premul_in = true;

    run(pat_pin, 2, 2, pin, y, cr, cb, a);
    CHECK_EQ(y[0], 114u);
    CHECK_EQ(y[1], 96u);
    CHECK_EQ(cr[0], 167u);
    CHECK_EQ(cb[0], 143u);
    CHECK_EQ(a[0], 255u);
    CHECK_EQ(a[1], 64u);

    // Both premultiply switches cancel the RGB transform; RAD disables alpha
    // weighting whenever /AlphaPremulOut is present.
    bink2::RadSdrFloatConvertOptions both;
    both.has_alpha = true;
    both.alpha_weight = true;
    both.premul_in = true;
    both.premul_out = true;

    run(pat, 2, 2, both, y, cr, cb, a);
    CHECK_EQ(y[0], 114u);
    CHECK_EQ(y[1], 96u);
    CHECK_EQ(cr[0], 137u);
    CHECK_EQ(cb[0], 166u);
    CHECK_EQ(a[0], 255u);
    CHECK_EQ(a[1], 64u);
}

BINK2_TEST(input_hdr_float_filter_pq_domain) {
    // RAD's "Filter float" path runs on linear
    // float pixels. For EXR/float input the HDR flag selects the PQ table
    // (125-nit scale) even when the output profile is SDR.
    const float f1[4] = {0.5f, 0.25f, 0.1f, 1.0f};
    std::vector<float> rgba(4 * 4);

    for (int i = 0; i < 4; ++i) {
        std::memcpy(rgba.data() + i * 4, f1, 16);
    }

    auto run = [&](bink2::RadColorFilterKind kind,
                   float value,
                   bool hp,
                   std::vector<uint8_t>& y,
                   std::vector<uint8_t>& h,
                   std::vector<uint8_t>& cr,
                   std::vector<uint8_t>& cb) {
        std::vector<float> tmp = rgba;
        int32_t st = bink2::rad_initial_alpha_state(false, {});

        bink2::rad_apply_color_filter_float(tmp.data(), 2, 2, 8, kind, value, false, st, hp);

        y.assign(4, 0);
        h.assign(4, 0);
        cr.assign(1, 0);
        cb.assign(1, 0);

        bink2::RadHdrConvertOptions o;
        o.nits = 80;

        bink2::rad_normalize_float_to_hdr(
            tmp.data(),
            2,
            2,
            8,
            y.data(),
            cr.data(),
            cb.data(),
            nullptr,
            h.data(),
            2,
            1,
            o);
    };

    std::vector<uint8_t> y;
    std::vector<uint8_t> h;
    std::vector<uint8_t> cr;
    std::vector<uint8_t> cb;

    // Exact RAD /Bink2HDR /Nits80 /Gamma0.5 and /Brightness1.5 planes for
    // the flat (0.5,0.25,0.1) EXR probe.
    run(bink2::RadColorFilterKind::kGamma, 0.5f, true, y, h, cr, cb);
    CHECK_EQ(y[0], 150u);
    CHECK_EQ(h[0], 0u);
    CHECK_EQ(cr[0], 125u);
    CHECK_EQ(cb[0], 125u);

    run(bink2::RadColorFilterKind::kBrightness, 1.5f, true, y, h, cr, cb);
    CHECK_EQ(y[0], 255u);
    CHECK_EQ(h[0], 255u);
    CHECK_EQ(cr[0], 98u);
    CHECK_EQ(cb[0], 157u);

    run(bink2::RadColorFilterKind::kSaturation, 1.5f, true, y, h, cr, cb);
    CHECK_EQ(y[0], 255u);
    CHECK_EQ(h[0], 139u);
    CHECK_EQ(cr[0], 61u);
    CHECK_EQ(cb[0], 160u);

    run(bink2::RadColorFilterKind::kContrast, 0.2f, true, y, h, cr, cb);
    CHECK_EQ(y[0], 255u);
    CHECK_EQ(h[0], 60u);
    CHECK_EQ(cr[0], 97u);
    CHECK_EQ(cb[0], 163u);

    // SDR sRGB table (used for 8-bit inputs) takes a different path.
    run(bink2::RadColorFilterKind::kGamma, 0.5f, false, y, h, cr, cb);
    CHECK_EQ(y[0], 255u);
    CHECK_EQ(h[0], 52u);
    CHECK_EQ(cr[0], 106u);
    CHECK_EQ(cb[0], 162u);
}

BINK2_TEST(input_sdr_exr_matrix_before_filters) {
    // RAD applies the primaries matrix right after EXR load
    // and runs float filters afterwards. Flat (0.5,0.25,0.1) EXR under
    // /Bink2 /Nits-agnostic SDR: Rec.2020 -> Rec.709 matrix first, then PQ
    // float gamma/brightness, then SDR conversion without a second matrix.
    const float f1[4] = {0.5f, 0.25f, 0.1f, 1.0f};
    std::vector<float> rgba(4 * 4);

    for (int i = 0; i < 4; ++i) {
        std::memcpy(rgba.data() + i * 4, f1, 16);
    }

    bool matrix_ok = true;
    auto run = [&](bink2::RadColorFilterKind kind, float value) -> std::array<uint8_t, 3> {
        std::vector<float> tmp = rgba;
        matrix_ok = matrix_ok
            && bink2::rad_apply_exr_color_matrix_float(
                        tmp.data(),
                        2,
                        2,
                        8,
                        false,
                        false,
                        nullptr,
                        true);
        int32_t st = bink2::rad_initial_alpha_state(false, {});
        bink2::rad_apply_color_filter_float(tmp.data(), 2, 2, 8, kind, value, false, st, true);

        bink2::RadSdrFloatConvertOptions o;
        o.skip_color_matrix = true;

        std::vector<uint8_t> y(4);
        std::vector<uint8_t> cr(1);
        std::vector<uint8_t> cb(1);
        std::vector<uint8_t> a(4);

        bink2::rad_normalize_float_to_sdr(
            tmp.data(),
            2,
            2,
            8,
            y.data(),
            cr.data(),
            cb.data(),
            a.data(),
            2,
            1,
            o);

        return std::array<uint8_t, 3>{y[0], cr[0], cb[0]};
    };

    auto g = run(bink2::RadColorFilterKind::kGamma, 0.5f);
    CHECK_EQ(g[0], 26u);
    CHECK_EQ(g[1], 144u);
    CHECK_EQ(g[2], 116u);

    auto br = run(bink2::RadColorFilterKind::kBrightness, 1.5f);
    CHECK_EQ(br[0], 245u);
    CHECK_EQ(br[1], 135u);
    CHECK_EQ(br[2], 84u);

    CHECK(matrix_ok);
}
