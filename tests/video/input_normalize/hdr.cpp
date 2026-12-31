#include "support/test_harness.hpp"
#include "bink2/video/input_normalize.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

// ---------------------------------------------------------------------------
// RAD /Bink2HDR input normalization and EXR reader tests
// ---------------------------------------------------------------------------

namespace {

void check_hdr_pixel_planes(
    uint32_t width,
    uint32_t height,
    const float* rgba,
    uint32_t nits,
    bool has_alpha,
    bool alpha_weight,
    uint8_t expected_y,
    uint8_t expected_h,
    uint8_t expected_cr,
    uint8_t expected_cb) {
    std::vector<uint8_t> y(width * height);
    std::vector<uint8_t> cr(((width + 1) / 2) * ((height + 1) / 2));
    std::vector<uint8_t> cb(cr.size());
    std::vector<uint8_t> h(width * height);
    std::vector<uint8_t> a(width * height);
    bink2::RadHdrConvertOptions o;
    o.nits = nits;
    o.has_alpha = has_alpha;
    o.alpha_weight = alpha_weight;

    bink2::rad_convert_float_rgb_to_hdr(
        rgba,
        width,
        height,
        width * 4,
        y.data(),
        cr.data(),
        cb.data(),
        a.data(),
        h.data(),
        width,
        (width + 1) / 2,
        o);

    for (uint32_t i = 0; i < y.size(); ++i) {
        CHECK_EQ(y[i], expected_y);
        CHECK_EQ(h[i], expected_h);
    }

    for (size_t i = 0; i < cr.size(); ++i) {
        CHECK_EQ(cr[i], expected_cr);
        CHECK_EQ(cb[i], expected_cb);
    }
}

}  // namespace

BINK2_TEST(input_hdr_metadata_exact) {
    // Values observed in RAD /Bink2HDR output headers (H0..H5).
    const struct {
        uint32_t nits;
        std::array<int16_t, 6> expected;
    } cases[] = {
        {80u, {7960, 22018, 19003, -12553, -6971, 80}},
        {100u, {8324, 22487, 19485, -12832, -7177, 100}},
        {1000u, {12318, 26134, 23559, -15056, -9034, 1000}},
        {10000u, {16384, 26851, 24873, -15550, -9828, 10000}},
        // Arbitrary /Nits values (including non-multiples of 10): H5 is exact,
        // H1..H4 use the floor(nits/10) calibration row, H0 is float32 PQ.
        {85u, {8058, 22018, 19003, -12553, -6971, 85}},
        {1234u, {12693, 26316, 23799, -15172, -9156, 1234}},
        {4321u, {14923, 26846, 24716, -15543, -9683, 4321}},
        {9999u, {16383, 26851, 24873, -15550, -9828, 9999}},
    };

    for (const auto& c : cases) {
        const auto md = bink2::rad_hdr_metadata(c.nits);

        for (int i = 0; i < 6; ++i) {
            CHECK_EQ(md.values[i], c.expected[i]);
        }
    }
}

BINK2_TEST(input_hdr_nits_clamp_and_calibration) {
    CHECK_EQ(bink2::rad_clamp_hdr_nits(0u), 80u);
    CHECK_EQ(bink2::rad_clamp_hdr_nits(79u), 80u);
    CHECK_EQ(bink2::rad_clamp_hdr_nits(80u), 80u);
    CHECK_EQ(bink2::rad_clamp_hdr_nits(1234u), 1234u);
    CHECK_EQ(bink2::rad_clamp_hdr_nits(10001u), 10000u);

    // Non-multiple values keep H5 exact but use the floor(nits/10) row.
    const auto c85 = bink2::rad_hdr_calibration(85u);
    const auto c80 = bink2::rad_hdr_calibration(80u);

    CHECK_EQ(c85.nits, 85u);
    CHECK_EQ(c85.a, c80.a);
    CHECK_EQ(c85.b, c80.b);
    CHECK_EQ(c85.c, c80.c);
    CHECK_EQ(c85.d, c80.d);
    CHECK(c85.inv_pq != c80.inv_pq);

    const auto m85 = bink2::rad_hdr_metadata(85u);
    CHECK_EQ(m85.values[1], 22018);
    CHECK_EQ(m85.values[5], 85);
}

BINK2_TEST(input_hdr_pq_and_auto_nits) {
    CHECK_EQ(bink2::rad_hdr_pq_lookup(-1.0f), 0.0f);
    CHECK_EQ(bink2::rad_hdr_pq_lookup(0.0f), 0.0f);
    CHECK_EQ(bink2::rad_hdr_pq_lookup(2.0f), 1.0f);
    CHECK(std::fabs(bink2::rad_hdr_pq_lookup(0.1f) - 0.7518238f) < 2e-5f);

    CHECK(std::fabs(bink2::rad_hdr_pq_oetf(0.1f) - 0.7518271f) < 2e-5f);
    CHECK(std::fabs(bink2::rad_hdr_pq_eotf(bink2::rad_hdr_pq_oetf(0.1f)) - 0.1f) < 2e-5f);

    CHECK_EQ(bink2::rad_hdr_auto_nits(0.0f), 0u);
    CHECK_EQ(bink2::rad_hdr_auto_nits(1.0f), 80u);
    CHECK_EQ(bink2::rad_hdr_auto_nits(1.02f), 1000u);
    CHECK_EQ(bink2::rad_hdr_auto_nits(4.0f), 1000u);
    CHECK_EQ(bink2::rad_hdr_auto_nits(100.0f), 8000u);
    CHECK_EQ(bink2::rad_hdr_auto_nits(1000.0f), 10000u);

    const float rgba[8] = {0.1f, 0.5f, 0.2f, 1.0f, 0.7f, 0.3f, 0.9f, 1.0f};
    CHECK_EQ(bink2::rad_hdr_max_linear(rgba, 2, 1, 8), 0.9f);
}

BINK2_TEST(input_hdr_bink_curve_is_the_table_of_rad) {
    uint64_t hash = 0xcbf29ce484222325u;

    for (uint32_t i = 0; i < 4096; ++i) {
        const auto bits = std::bit_cast<uint32_t>(bink2::rad_hdr_bink_curve(i));

        for (uint32_t shift = 0; shift < 32; shift += 8) {
            hash = (hash ^ (bits >> shift & 0xff)) * 0x100000001b3u;
        }
    }

    CHECK_EQ(hash, 0xe276ffda905d52f1u);  // of RAD's table
}

BINK2_TEST(input_hdr_chromaticity_matrix) {
    float m[9] = {};

    CHECK(
        bink2::rad_chromaticity_matrix(
            bink2::kRadRec709Chromaticities,
            bink2::kRadRec2020Chromaticities,
            m));

    // RAD's fixed Rec.709 -> Rec.2020 matrix used by the 8-bit HDR path.
    const float expected[9] = {
        0.627404f,
        0.329283f,
        0.043313f,
        0.069097f,
        0.91954f,
        0.011362f,
        0.016391f,
        0.088013f,
        0.895595f,
    };

    for (int i = 0; i < 9; ++i) {
        CHECK(std::fabs(m[i] - expected[i]) < 2e-6f);
    }

    float id[9] = {};
    CHECK(!bink2::rad_exr_color_matrix(false, false, nullptr, id));
    CHECK(bink2::rad_exr_color_matrix(true, false, nullptr, id));

    for (int i = 0; i < 9; ++i) {
        CHECK(std::fabs(id[i] - expected[i]) < 2e-6f);
    }

    CHECK(!bink2::rad_exr_color_matrix(false, true, bink2::kRadRec2020Chromaticities, id));

    float m709[9] = {};
    CHECK(bink2::rad_exr_color_matrix(false, true, bink2::kRadRec709Chromaticities, m709));

    for (int i = 0; i < 9; ++i) {
        CHECK(std::fabs(m709[i] - expected[i]) < 2e-6f);
    }
}

BINK2_TEST(input_hdr_float_flat_golden) {
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    check_hdr_pixel_planes(1, 1, black, 1000, false, true, 0, 0, 147, 98);

    const float gray018[4] = {0.18f, 0.18f, 0.18f, 1.0f};
    check_hdr_pixel_planes(1, 1, gray018, 1000, false, true, 223, 0, 147, 98);

    const float white1[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    check_hdr_pixel_planes(1, 1, white1, 1000, false, true, 255, 75, 147, 98);

    const float white4[4] = {4.0f, 4.0f, 4.0f, 1.0f};
    check_hdr_pixel_planes(1, 1, white4, 1000, false, true, 255, 171, 147, 98);
}

BINK2_TEST(input_hdr_float_quad_golden) {
    // 4x4 frame: each 2x2 chroma block is a flat primary/white at 2.0;
    // plane values are the exact RAD x_hdr_quad output.
    float rgba[4 * 4 * 4];
    const float colors[4][3] = {{2, 0, 0}, {0, 2, 0}, {0, 0, 2}, {2, 2, 2}};

    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const int q = (y >= 2 ? 2 : 0) + (x >= 2 ? 1 : 0);
            float* p = rgba + (y * 4 + x) * 4;

            p[0] = colors[q][0];
            p[1] = colors[q][1];
            p[2] = colors[q][2];
            p[3] = 1.0f;
        }
    }

    std::vector<uint8_t> y(16);
    std::vector<uint8_t> h(16);
    std::vector<uint8_t> cr(4);
    std::vector<uint8_t> cb(4);
    std::vector<uint8_t> a(16);
    bink2::RadHdrConvertOptions o;
    o.nits = 1000;

    bink2::rad_convert_float_rgb_to_hdr(
        rgba,
        4,
        4,
        16,
        y.data(),
        cr.data(),
        cb.data(),
        a.data(),
        h.data(),
        4,
        2,
        o);

    const uint8_t ey[4] = {255, 255, 220, 255};
    const uint8_t eh[4] = {33, 89, 0, 122};
    const uint8_t ecr[4] = {107, 17, 230, 147};
    const uint8_t ecb[4] = {236, 58, 16, 98};

    for (int q = 0; q < 4; ++q) {
        const int cx = q & 1;
        const int cy = q >> 1;

        CHECK_EQ(cr[cy * 2 + cx], ecr[q]);
        CHECK_EQ(cb[cy * 2 + cx], ecb[q]);

        for (int dy = 0; dy < 2; ++dy) {
            for (int dx = 0; dx < 2; ++dx) {
                const int idx = (cy * 2 + dy) * 4 + cx * 2 + dx;

                CHECK_EQ(y[idx], ey[q]);
                CHECK_EQ(h[idx], eh[q]);
            }
        }
    }
}

BINK2_TEST(input_hdr_float_alpha_and_weighting) {
    // Single pixel straight (0.5,0.25,0.1), alpha 0.25.
    float px[4] = {0.5f, 0.25f, 0.1f, 0.25f};
    std::vector<uint8_t> y(1);
    std::vector<uint8_t> h(1);
    std::vector<uint8_t> cr(1);
    std::vector<uint8_t> cb(1);
    std::vector<uint8_t> a(1);
    bink2::RadHdrConvertOptions o;
    o.nits = 1000;
    o.has_alpha = true;
    o.alpha_weight = true;

    auto run_on = [&](const float* p, const bink2::RadHdrConvertOptions& opt) {
        y.assign(1, 0);
        h.assign(1, 0);
        cr.assign(1, 0);
        cb.assign(1, 0);
        a.assign(1, 0);

        bink2::rad_convert_float_rgb_to_hdr(
            p,
            1,
            1,
            4,
            y.data(),
            cr.data(),
            cb.data(),
            a.data(),
            h.data(),
            1,
            1,
            opt);
    };
    auto run = [&](const bink2::RadHdrConvertOptions& opt) {
        run_on(px, opt);
    };

    run(o);  // RAD default: no alpha RGB transform, straight input.
    CHECK_EQ(y[0], 254);
    CHECK_EQ(h[0], 0);
    CHECK_EQ(cr[0], 120);
    CHECK_EQ(cb[0], 132);
    CHECK_EQ(a[0], 64);

    px[0] = 0.125f;
    px[1] = 0.0625f;
    px[2] = 0.025f;  // stored premultiplied
    run(o);
    CHECK_EQ(y[0], 178);
    CHECK_EQ(h[0], 0);
    CHECK_EQ(cr[0], 125);
    CHECK_EQ(cb[0], 126);

    // /AlphaPremulIn unpremultiplies the premultiplied input.
    bink2::RadHdrConvertOptions pin = o;
    pin.premul_in = true;
    bink2::rad_apply_hdr_alpha_float(px, 1, 1, 4, pin);

    CHECK(std::fabs(px[0] - 0.5f) < 1e-6f);
    CHECK(std::fabs(px[1] - 0.25f) < 1e-6f);
    CHECK(std::fabs(px[2] - 0.1f) < 1e-6f);

    run(pin);
    CHECK_EQ(y[0], 254);
    CHECK_EQ(cr[0], 120);
    CHECK_EQ(cb[0], 132);

    // /AlphaPremulOut premultiplies straight input.
    float px2[4] = {0.5f, 0.25f, 0.1f, 0.25f};
    bink2::RadHdrConvertOptions pout = o;
    pout.premul_out = true;

    bink2::rad_apply_hdr_alpha_float(px2, 1, 1, 4, pout);
    run_on(px2, pout);

    CHECK_EQ(y[0], 178);
    CHECK_EQ(cr[0], 125);
    CHECK_EQ(cb[0], 126);

    // Both switches cancel (no transform); alpha weighting off for premul_out.
    float px3[4] = {0.5f, 0.25f, 0.1f, 0.25f};
    bink2::RadHdrConvertOptions both = o;
    both.premul_in = true;
    both.premul_out = true;

    bink2::rad_apply_hdr_alpha_float(px3, 1, 1, 4, both);
    CHECK_EQ(px3[0], 0.5f);

    // 2x2 chroma alpha weighting: only pixel 0 (alpha 255) carries color.
    float block[16] = {
        0.5f,
        0.25f,
        0.1f,
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
    };
    std::vector<uint8_t> by(4);
    std::vector<uint8_t> bh(4);
    std::vector<uint8_t> bcr(1);
    std::vector<uint8_t> bcb(1);
    std::vector<uint8_t> ba(4);
    bink2::RadHdrConvertOptions weighted = o;
    weighted.alpha_weight = true;

    bink2::rad_convert_float_rgb_to_hdr(
        block,
        2,
        2,
        8,
        by.data(),
        bcr.data(),
        bcb.data(),
        ba.data(),
        bh.data(),
        2,
        1,
        weighted);

    CHECK_EQ(bcr[0], 120);
    CHECK_EQ(bcb[0], 132);

    bink2::RadHdrConvertOptions unweighted = o;
    unweighted.alpha_weight = false;

    bink2::rad_convert_float_rgb_to_hdr(
        block,
        2,
        2,
        8,
        by.data(),
        bcr.data(),
        bcb.data(),
        ba.data(),
        bh.data(),
        2,
        1,
        unweighted);

    CHECK(bcr[0] != 120 || bcb[0] != 132);
}

BINK2_TEST(input_hdr_bgra8_flat_golden) {
    const struct {
        uint8_t r, g, b;
        uint8_t y, h, cr, cb;
    } cases[] = {
        {0, 0, 0, 0, 0, 145, 94},
        {255, 255, 255, 255, 255, 145, 94},
        {128, 128, 128, 255, 107, 145, 94},
        {255, 0, 0, 255, 107, 108, 204},
        {0, 255, 0, 255, 215, 47, 73},
        {0, 0, 255, 255, 39, 239, 31},
        {0, 255, 255, 255, 228, 143, 59},
        {255, 0, 255, 255, 143, 231, 143},
        {255, 255, 0, 255, 244, 57, 109},
        {200, 100, 50, 255, 107, 109, 148},
    };

    for (const auto& c : cases) {
        uint8_t bgra[8] = {c.b, c.g, c.r, 255, c.b, c.g, c.r, 255};
        uint8_t y[2];
        uint8_t h[2];
        uint8_t cr[1];
        uint8_t cb[1];
        uint8_t a[2];
        bink2::RadHdrConvertOptions o;
        o.nits = bink2::rad_sdr_hdr_nits();
        o.has_alpha = true;

        bink2::rad_convert_bgra8_to_hdr(bgra, 2, 1, 8, y, cr, cb, a, h, 2, 1, o);
        CHECK_EQ(y[0], c.y);
        CHECK_EQ(y[1], c.y);
        CHECK_EQ(h[0], c.h);
        CHECK_EQ(h[1], c.h);
        CHECK_EQ(cr[0], c.cr);
        CHECK_EQ(cb[0], c.cb);
        CHECK_EQ(a[0], 255);
        CHECK_EQ(a[1], 255);
    }

    // 8-bit alpha plane is passed through and alpha-weighted chroma is used.
    uint8_t rgba[16] = {50, 100, 200, 255, 50, 100, 200, 64, 50, 100, 200, 0, 50, 100, 200, 0};
    uint8_t y[4];
    uint8_t h[4];
    uint8_t cr[1];
    uint8_t cb[1];
    uint8_t a[4];
    bink2::RadHdrConvertOptions o;
    o.nits = 80;
    o.has_alpha = true;

    bink2::rad_convert_bgra8_to_hdr(rgba, 2, 2, 8, y, cr, cb, a, h, 2, 1, o);

    for (int i = 0; i < 4; ++i) {
        CHECK_EQ(y[i], 255);
        CHECK_EQ(h[i], 107);
    }

    CHECK_EQ(a[0], 255);
    CHECK_EQ(a[1], 64);
    CHECK_EQ(a[2], 0);
    CHECK_EQ(a[3], 0);
    CHECK_EQ(cr[0], 109);
    CHECK_EQ(cb[0], 148);
}

BINK2_TEST(input_hdr_float_normalize_color_matrix) {
    const float rgba[3 * 4] = {
        1.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        1.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        1.0f,
        1.0f,
    };
    std::vector<uint8_t> y(3);
    std::vector<uint8_t> h(3);
    std::vector<uint8_t> cr(2);
    std::vector<uint8_t> cb(2);
    std::vector<uint8_t> a(3);
    bink2::RadHdrConvertOptions o;
    o.nits = 1000;
    o.force_rec709 = true;

    bink2::rad_normalize_float_to_hdr(
        rgba,
        3,
        1,
        12,
        y.data(),
        cr.data(),
        cb.data(),
        a.data(),
        h.data(),
        3,
        2,
        o);

    // With Rec.2020 assumed, red stays pure; with /ForceRec709Input the fixed
    // 709->2020 conversion lowers the red primary's Y/H.
    float raw_y[3];
    float raw_h[3];
    {
        std::vector<uint8_t> ry(3);
        std::vector<uint8_t> rh(3);
        std::vector<uint8_t> rcr(2);
        std::vector<uint8_t> rcb(2);
        std::vector<uint8_t> ra(3);
        bink2::RadHdrConvertOptions ro;
        ro.nits = 1000;

        bink2::rad_convert_float_rgb_to_hdr(
            rgba,
            3,
            1,
            12,
            ry.data(),
            rcr.data(),
            rcb.data(),
            ra.data(),
            rh.data(),
            3,
            2,
            ro);

        for (int i = 0; i < 3; ++i) {
            raw_y[i] = ry[i];
            raw_h[i] = rh[i];
        }
    }
    CHECK(raw_y[0] != y[0]);
    (void)raw_h;

    float m[9];

    CHECK(
        bink2::rad_chromaticity_matrix(
            bink2::kRadRec709Chromaticities,
            bink2::kRadRec2020Chromaticities,
            m));

    std::vector<float> converted(rgba, rgba + 12);
    for (int x = 0; x < 3; ++x) {
        float* p = converted.data() + x * 4;
        const float r = p[0];
        const float g = p[1];
        const float b = p[2];

        p[0] = g * m[1] + r * m[0] + b * m[2];
        p[1] = g * m[4] + r * m[3] + b * m[5];
        p[2] = g * m[7] + r * m[6] + b * m[8];
    }

    std::vector<uint8_t> ey(3);
    std::vector<uint8_t> eh(3);
    std::vector<uint8_t> ecr(2);
    std::vector<uint8_t> ecb(2);
    std::vector<uint8_t> ea(3);
    bink2::RadHdrConvertOptions co;
    co.nits = 1000;

    bink2::rad_convert_float_rgb_to_hdr(
        converted.data(),
        3,
        1,
        12,
        ey.data(),
        ecr.data(),
        ecb.data(),
        ea.data(),
        eh.data(),
        3,
        2,
        co);

    // Allow tiny float ordering differences between matrix applications.
    for (int i = 0; i < 3; ++i) {
        CHECK(std::abs(static_cast<int>(y[i]) - static_cast<int>(ey[i])) <= 1);
        CHECK(std::abs(static_cast<int>(h[i]) - static_cast<int>(eh[i])) <= 1);
    }
}

BINK2_TEST(input_hdr_bgra8_alpha_premul_golden) {
    auto run = [](uint8_t a,
                  bool pin,
                  bool pout,
                  bool weight,
                  uint8_t& y,
                  uint8_t& h,
                  uint8_t& cr,
                  uint8_t& cb,
                  uint8_t& ao) {
        uint8_t bgra[16] = {50, 100, 200, a, 50, 100, 200, a, 50, 100, 200, a, 50, 100, 200, a};
        uint8_t yy[4];
        uint8_t hh[4];
        uint8_t aa[4];
        uint8_t crr[1];
        uint8_t cbb[1];
        bink2::RadHdrConvertOptions o;
        o.nits = 80;
        o.has_alpha = true;
        o.alpha_weight = weight;
        o.premul_in = pin;
        o.premul_out = pout;

        bink2::rad_convert_bgra8_to_hdr(bgra, 2, 2, 8, yy, crr, cbb, aa, hh, 2, 1, o);

        y = yy[0];
        h = hh[0];
        cr = crr[0];
        cb = cbb[0];
        ao = aa[0];
    };
    uint8_t y;
    uint8_t h;
    uint8_t cr;
    uint8_t cb;
    uint8_t a;

    // Default: straight color bytes are converted untouched.
    run(64, false, false, true, y, h, cr, cb, a);
    CHECK_EQ(y, 255);
    CHECK_EQ(h, 107);
    CHECK_EQ(cr, 109);
    CHECK_EQ(cb, 148);
    CHECK_EQ(a, 64);

    // /AlphaPremulIn: unpremultiplies in linear sRGB (matches RAD output).
    run(64, true, false, true, y, h, cr, cb, a);
    CHECK_EQ(y, 255);
    CHECK_EQ(h, 200);
    CHECK_EQ(cr, 101);
    CHECK_EQ(cb, 124);
    CHECK_EQ(a, 64);

    // /AlphaPremulOut: premultiplies in linear sRGB, no alpha weighting.
    run(64, false, true, false, y, h, cr, cb, a);
    CHECK_EQ(y, 250);
    CHECK_EQ(h, 0);
    CHECK_EQ(cr, 117);
    CHECK_EQ(cb, 137);
    CHECK_EQ(a, 64);

    // Both switches cancel.
    run(64, true, true, false, y, h, cr, cb, a);
    CHECK_EQ(y, 255);
    CHECK_EQ(h, 107);
    CHECK_EQ(cr, 109);
    CHECK_EQ(cb, 148);
    CHECK_EQ(a, 64);

    // Alpha 255 is identical under all premultiply variants.
    run(255, true, false, true, y, h, cr, cb, a);
    CHECK_EQ(y, 255);
    CHECK_EQ(h, 107);
    CHECK_EQ(cr, 109);
    CHECK_EQ(cb, 148);
    CHECK_EQ(a, 255);

    // Alpha 0: /AlphaPremulIn leaves RGB unchanged (factor 1 for alpha 0),
    // while /AlphaPremulOut produces black (neutral HDR chroma 145/94).
    run(0, true, false, true, y, h, cr, cb, a);
    CHECK_EQ(y, 255);
    CHECK_EQ(h, 107);
    CHECK_EQ(cr, 109);
    CHECK_EQ(cb, 148);
    CHECK_EQ(a, 0);

    run(0, false, true, false, y, h, cr, cb, a);
    CHECK_EQ(y, 0);
    CHECK_EQ(h, 0);
    CHECK_EQ(cr, 145);
    CHECK_EQ(cb, 94);
    CHECK_EQ(a, 0);
}

BINK2_TEST(input_hdr_float_odd_dimensions_and_threshold) {
    // 3x3 neutral pixel field: chroma plane is 2x2 with duplicated edges and
    // stays at RAD's neutral HDR bias.
    float rgba[3 * 3 * 4];

    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            float* p = rgba + (y * 3 + x) * 4;

            p[0] = 0.18f;
            p[1] = 0.18f;
            p[2] = 0.18f;
            p[3] = 1.0f;
        }
    }

    uint8_t y[9];
    uint8_t h[9];
    uint8_t cr[4];
    uint8_t cb[4];
    uint8_t a[9];
    bink2::RadHdrConvertOptions o;
    o.nits = 1000;
    o.has_alpha = true;

    bink2::rad_convert_float_rgb_to_hdr(rgba, 3, 3, 12, y, cr, cb, a, h, 3, 2, o);

    for (int i = 0; i < 9; ++i) {
        CHECK_EQ(y[i], 223);
        CHECK_EQ(h[i], 0);
    }

    for (int i = 0; i < 4; ++i) {
        CHECK_EQ(cr[i], 147);
        CHECK_EQ(cb[i], 98);
    }

    // Unpremultiply at alpha 0 uses factor 1, then RAD's 1e-5 linear floor.
    float p[4] = {0.000001f, 0.5f, 0.25f, 0.0f};
    bink2::RadHdrConvertOptions pin;
    pin.has_alpha = true;
    pin.premul_in = true;

    bink2::rad_apply_hdr_alpha_float(p, 1, 1, 4, pin);

    CHECK_EQ(p[0], 0.0f);  // below 1e-5 -> 0
    CHECK_EQ(p[1], 0.5f);
    CHECK_EQ(p[2], 0.25f);
    CHECK_EQ(p[3], 0.0f);
}

BINK2_TEST(input_hdr_exr_chromaticity_golden) {
    const float p3[8] = {0.68f, 0.32f, 0.265f, 0.69f, 0.15f, 0.06f, 0.3127f, 0.329f};
    const float src[4][3] = {
        {0.4f, 0.2f, 0.1f},
        {0.1f, 0.5f, 0.2f},
        {0.2f, 0.1f, 0.6f},
        {0.8f, 0.0f, 0.0f},
    };
    float rgba[4 * 4 * 4];

    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const int q = (y >= 2 ? 2 : 0) + (x >= 2 ? 1 : 0);
            float* p = rgba + (y * 4 + x) * 4;

            p[0] = src[q][0];
            p[1] = src[q][1];
            p[2] = src[q][2];
            p[3] = 1.0f;
        }
    }

    auto run = [&](bool force709,
                   std::vector<uint8_t>& y,
                   std::vector<uint8_t>& h,
                   std::vector<uint8_t>& cr,
                   std::vector<uint8_t>& cb) {
        y.assign(16, 0);
        h.assign(16, 0);
        cr.assign(4, 0);
        cb.assign(4, 0);

        bink2::RadHdrConvertOptions o;
        o.nits = 1000;
        o.has_alpha = false;
        o.use_chromaticities = true;
        std::memcpy(o.chromaticities, p3, sizeof(p3));
        o.force_rec709 = force709;

        bink2::rad_normalize_float_to_hdr(
            rgba,
            4,
            4,
            16,
            y.data(),
            cr.data(),
            cb.data(),
            nullptr,
            h.data(),
            4,
            2,
            o);
    };

    std::vector<uint8_t> y;
    std::vector<uint8_t> h;
    std::vector<uint8_t> cr;
    std::vector<uint8_t> cb;

    run(false, y, h, cr, cb);

    const uint8_t p3_y[4] = {239, 255, 223, 225};
    const uint8_t p3_h[4] = {0, 10, 0, 0};
    const uint8_t p3_cr[4] = {126, 112, 200, 106};
    const uint8_t p3_cb[4] = {122, 78, 92, 200};

    for (int q = 0; q < 4; ++q) {
        const int cx = q & 1;
        const int cy = q >> 1;

        CHECK_EQ(y[(cy * 2) * 4 + cx * 2], p3_y[q]);
        CHECK_EQ(h[(cy * 2) * 4 + cx * 2], p3_h[q]);
        CHECK_EQ(cr[cy * 2 + cx], p3_cr[q]);
        CHECK_EQ(cb[cy * 2 + cx], p3_cb[q]);
    }

    // /ForceRec709Input ignores the EXR chromaticities and uses Rec.709.
    run(true, y, h, cr, cb);

    const uint8_t r709_y[4] = {239, 255, 221, 221};
    const uint8_t r709_h[4] = {0, 12, 0, 0};
    const uint8_t r709_cr[4] = {128, 117, 198, 117};
    const uint8_t r709_cb[4] = {118, 83, 91, 184};

    for (int q = 0; q < 4; ++q) {
        const int cx = q & 1;
        const int cy = q >> 1;

        CHECK_EQ(y[(cy * 2) * 4 + cx * 2], r709_y[q]);
        CHECK_EQ(h[(cy * 2) * 4 + cx * 2], r709_h[q]);
        CHECK_EQ(cr[cy * 2 + cx], r709_cr[q]);
        CHECK_EQ(cb[cy * 2 + cx], r709_cb[q]);
    }
}

BINK2_TEST(input_hdr_float_quad_nits1234_golden) {
    float rgba[4 * 4 * 4];
    const float colors[4][3] = {{2, 0, 0}, {0, 2, 0}, {0, 0, 2}, {2, 2, 2}};

    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const int q = (y >= 2 ? 2 : 0) + (x >= 2 ? 1 : 0);
            float* p = rgba + (y * 4 + x) * 4;

            p[0] = colors[q][0];
            p[1] = colors[q][1];
            p[2] = colors[q][2];
            p[3] = 1.0f;
        }
    }

    std::vector<uint8_t> y(16);
    std::vector<uint8_t> h(16);
    std::vector<uint8_t> cr(4);
    std::vector<uint8_t> cb(4);
    std::vector<uint8_t> a(16);
    bink2::RadHdrConvertOptions o;
    o.nits = 1234;

    bink2::rad_convert_float_rgb_to_hdr(
        rgba,
        4,
        4,
        16,
        y.data(),
        cr.data(),
        cb.data(),
        a.data(),
        h.data(),
        4,
        2,
        o);

    // Exact RAD /Nits1234 x_hdr_quad planes: row floor(1234/10)=1230 and
    // inv_pq from 1234 itself.
    const uint8_t ey[4] = {255, 255, 214, 255};
    const uint8_t eh[4] = {25, 78, 0, 111};
    const uint8_t ecr[4] = {108, 18, 230, 147};
    const uint8_t ecb[4] = {235, 59, 17, 98};

    for (int q = 0; q < 4; ++q) {
        const int cx = q & 1;
        const int cy = q >> 1;

        CHECK_EQ(cr[cy * 2 + cx], ecr[q]);
        CHECK_EQ(cb[cy * 2 + cx], ecb[q]);

        for (int dy = 0; dy < 2; ++dy) {
            for (int dx = 0; dx < 2; ++dx) {
                const int idx = (cy * 2 + dy) * 4 + cx * 2 + dx;

                CHECK_EQ(y[idx], ey[q]);
                CHECK_EQ(h[idx], eh[q]);
            }
        }
    }
}
