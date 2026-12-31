#include "support/test_harness.hpp"
#include "bink2/video/input_normalize.hpp"

#include "video/input_normalize/helpers.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace bink2::input_normalize_test;

BINK2_TEST(input_exr_parse_float_alpha_and_chroma) {
    const float chroma[8] = {0.64f, 0.33f, 0.30f, 0.60f, 0.15f, 0.06f, 0.3127f, 0.329f};
    std::vector<float> rgba(2 * 2 * 4);

    for (int i = 0; i < 4; ++i) {
        rgba[i * 4 + 0] = 0.25f * (i + 1);
        rgba[i * 4 + 1] = 0.5f;
        rgba[i * 4 + 2] = 1.0f;
        rgba[i * 4 + 3] = 0.1f * (i + 1);
    }

    const auto exr = make_test_exr(2, 2, {"A", "B", "G", "R"}, rgba, true, chroma, 2, 0, 0);
    bink2::RadExrImage img;
    std::string err;

    CHECK(bink2::rad_parse_exr(exr.data(), exr.size(), img, &err));
    CHECK_EQ(img.width, 2u);
    CHECK_EQ(img.height, 2u);
    CHECK(img.has_alpha);
    CHECK(img.has_chromaticities);

    for (int i = 0; i < 8; ++i) {
        CHECK(std::fabs(img.chromaticities[i] - chroma[i]) < 1e-7f);
    }

    for (int i = 0; i < 4; ++i) {
        for (int c = 0; c < 4; ++c) {
            CHECK(std::fabs(img.rgba[i * 4 + c] - rgba[i * 4 + c]) < 1e-7f);
        }
    }

    // Missing alpha channel: defaults to 1.0, and nonzero dataWindow origin.
    const auto rgb_exr = make_test_exr(2, 2, {"B", "G", "R"}, rgba, false, nullptr, 2, 5, 7);
    bink2::RadExrImage img2;

    CHECK(bink2::rad_parse_exr(rgb_exr.data(), rgb_exr.size(), img2, &err));
    CHECK(!img2.has_alpha);
    CHECK(!img2.has_chromaticities);

    for (int i = 0; i < 4; ++i) {
        CHECK_EQ(img2.rgba[i * 4 + 3], 1.0f);
    }

    // HALF channel parsing.
    std::vector<float> half_rgba(1 * 1 * 4, 1.0f);
    half_rgba[0] = 0.5f;
    half_rgba[1] = 1.0f;
    half_rgba[2] = 0.25f;
    half_rgba[3] = 0.75f;
    const auto half_exr =
        make_test_exr(1, 1, {"A", "B", "G", "R"}, half_rgba, true, nullptr, 1, 0, 0);
    bink2::RadExrImage imgh;

    CHECK(bink2::rad_parse_exr(half_exr.data(), half_exr.size(), imgh, &err));
    CHECK_EQ(imgh.rgba[0], 0.5f);
    CHECK_EQ(imgh.rgba[1], 1.0f);
    CHECK_EQ(imgh.rgba[2], 0.25f);
    CHECK_EQ(imgh.rgba[3], 0.75f);
}

BINK2_TEST(input_exr_parse_errors) {
    const std::vector<float> rgba(16, 1.0f);
    const auto good = make_test_exr(2, 2, {"B", "G", "R"}, rgba, false, nullptr, 2, 0, 0);
    bink2::RadExrImage img;
    std::string err;

    CHECK(bink2::rad_parse_exr(good.data(), good.size(), img, &err));

    auto bad_magic = good;
    bad_magic[0] ^= 1u;
    CHECK(!bink2::rad_parse_exr(bad_magic.data(), bad_magic.size(), img, &err));

    // Compression byte patched to 5 (unknown): unsupported by this reader.
    auto bad_comp = good;
    const char* comp = "compression";
    size_t name_pos = 0;
    for (size_t i = 8; i + 12 < bad_comp.size(); ++i) {
        if (std::memcmp(bad_comp.data() + i, comp, 11) == 0) {
            name_pos = i;
            break;
        }
    }
    CHECK(name_pos != 0);

    // name(12)+type(12)+size(4) = 28 bytes from the name start to the value.
    bad_comp[name_pos + 28] = 5;
    CHECK(!bink2::rad_parse_exr(bad_comp.data(), bad_comp.size(), img, &err));

    // Missing B channel falls back to RAD's black image (it still parses).
    const auto no_b = make_test_exr(2, 2, {"G", "R"}, rgba, false, nullptr, 2, 0, 0);
    CHECK(bink2::rad_parse_exr(no_b.data(), no_b.size(), img, &err));
    CHECK_EQ(img.width, 2u);
    CHECK_EQ(img.height, 2u);
    CHECK(!img.has_alpha);

    for (float v : img.rgba) {
        CHECK_EQ(v, 0.0f);
    }
    CHECK(!img.is_loaded);

    // The flag for tiles without the attribute that says how large they are: RAD takes the
    // header, but it can't load the picture.
    auto tiled = good;
    tiled[5] |= 0x02;
    CHECK(bink2::rad_parse_exr(tiled.data(), tiled.size(), img, &err));
    CHECK(!img.is_loaded);
    CHECK(!err.empty());
    CHECK(!bink2::rad_parse_exr(good.data(), 4, img, &err));
}

BINK2_TEST(input_exr_to_hdr_end_to_end) {
    const float chroma[8] = {0.64f, 0.33f, 0.30f, 0.60f, 0.15f, 0.06f, 0.3127f, 0.329f};
    const std::vector<float> rgba = {
        0.5f,
        0.25f,
        0.1f,
        0.25f,
        0.5f,
        0.25f,
        0.1f,
        0.25f,
        0.5f,
        0.25f,
        0.1f,
        0.25f,
        0.5f,
        0.25f,
        0.1f,
        0.25f,
    };

    const auto exr = make_test_exr(2, 2, {"A", "B", "G", "R"}, rgba, true, chroma, 2, 0, 0);
    bink2::RadExrImage img;

    CHECK(bink2::rad_parse_exr(exr.data(), exr.size(), img, nullptr));
    CHECK(img.has_chromaticities && img.has_alpha);

    std::vector<uint8_t> y(4);
    std::vector<uint8_t> h(4);
    std::vector<uint8_t> cr(1);
    std::vector<uint8_t> cb(1);
    std::vector<uint8_t> a(4);
    bink2::RadHdrConvertOptions o;
    o.nits = 1000;
    o.has_alpha = true;
    o.alpha_weight = true;
    o.use_chromaticities = img.has_chromaticities;
    for (int i = 0; i < 8; ++i) {
        o.chromaticities[i] = img.chromaticities[i];
    }

    bink2::rad_normalize_float_to_hdr(
        img.rgba.data(),
        2,
        2,
        8,
        y.data(),
        cr.data(),
        cb.data(),
        a.data(),
        h.data(),
        2,
        1,
        o);

    for (int i = 0; i < 4; ++i) {
        CHECK_EQ(a[i], 64);
    }

    // Alpha weighted chroma on a flat block is unaffected; verify that the
    // Rec.709 chromaticities actually changed the RGB conversion relative to
    // the no-chromaticity (Rec.2020) assumption.
    std::vector<uint8_t> y2(4);
    std::vector<uint8_t> h2(4);
    std::vector<uint8_t> cr2(1);
    std::vector<uint8_t> cb2(1);
    std::vector<uint8_t> a2(4);
    bink2::RadHdrConvertOptions o2 = o;
    o2.use_chromaticities = false;

    bink2::rad_normalize_float_to_hdr(
        img.rgba.data(),
        2,
        2,
        8,
        y2.data(),
        cr2.data(),
        cb2.data(),
        a2.data(),
        h2.data(),
        2,
        1,
        o2);

    CHECK(y[0] != y2[0] || cr[0] != cr2[0] || cb[0] != cb2[0]);

    // ForceRec709 overrides the header chromaticities.
    std::vector<uint8_t> y3(4);
    std::vector<uint8_t> h3(4);
    std::vector<uint8_t> cr3(1);
    std::vector<uint8_t> cb3(1);
    std::vector<uint8_t> a3(4);
    bink2::RadHdrConvertOptions o3 = o;
    o3.force_rec709 = true;

    bink2::rad_normalize_float_to_hdr(
        img.rgba.data(),
        2,
        2,
        8,
        y3.data(),
        cr3.data(),
        cb3.data(),
        a3.data(),
        h3.data(),
        2,
        1,
        o3);

    CHECK(y3[0] == y[0] && cr3[0] == cr[0] && cb3[0] == cb[0]);
}

// ---------------------------------------------------------------------------
// Extended EXR reader / non-HDR SDR conversion tests
// ---------------------------------------------------------------------------

namespace {
// 16x8 HALF B,G,R PIZ-compressed EXR (OpenEXR writer). Half bit patterns are
// (B,G,R) = ((x+y)%4+1, (x+2y)%4+1, (x+3y)%4+1), i.e. half subnormals.
const char* kTestPizExrHex = "762f3101020000006368616e6e656c730063686c69737400370000004200010000000"
                             "0000000010000000100000047000100"
                             "000000000000010000000100000052000100000000000000010000000100000000636"
                             "f6d7072657373696f6e00636f6d7072"
                             "657373696f6e0001000000046461746157696e646f7700626f7832690010000000000"
                             "00000000000000f0000000700000064"
                             "6973706c617957696e646f7700626f783269001000000000000000000000000f00000"
                             "0070000006c696e654f72646572006c"
                             "696e654f72646572000100000000706978656c417370656374526174696f00666c6f6"
                             "17400040000000000803f7363726565"
                             "6e57696e646f7743656e7465720076326600080000000000000000000000736372656"
                             "56e57696e646f77576964746800666c"
                             "6f617400040000000000803f7479706500737472696e67000d0000007363616e6c696"
                             "e65696d616765005e01000000000000"
                             "000000004f020000000000001e460200000000000000000100bf01000096030000000"
                             "0000008217fffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
                             "fffffffffffffffffffffffffffffff"
                             "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffc304003085b"
                             "676b676d8761d876163b1d8ec78761d"
                             "8761d76767676d8761d876163b1d8ec78761d8761d06eee0dddca04a04a04a05ddddd"
                             "ddca04a04a04a05dddddddca04a04a0"
                             "4a05dddddddca04a04a04a069d9e9d9f19c6719c65cce67339a719c6719c59d9d9d9f"
                             "19c6719c65cce67339a719c6719c4";
}  // namespace

BINK2_TEST(input_exr_rle_zips_zip_scanline) {
    const float rf = std::bit_cast<float>(0x3f3f3f3fu);
    const float gf = std::bit_cast<float>(0x3e3e3e3eu);
    const float bf = std::bit_cast<float>(0x3d3d3d3du);
    std::vector<float> rgba(16 * 8 * 4);

    for (size_t i = 0; i < 16 * 8; ++i) {
        rgba[i * 4 + 0] = rf;
        rgba[i * 4 + 1] = gf;
        rgba[i * 4 + 2] = bf;
        rgba[i * 4 + 3] = 1.0f;
    }

    for (int comp : {0, 1, 2, 3}) {
        TestExrBuildOptions opt;
        opt.compression = comp;
        opt.x0 = 3;
        opt.y0 = 5;

        const auto exr = make_test_exr_ex(16, 8, {"B", "G", "R"}, rgba, false, 2, nullptr, opt);
        if (comp != 0) {
            CHECK(exr.size() < 16u * 8u * 12u);
        }

        bink2::RadExrImage img;
        std::string err;

        CHECK(bink2::rad_parse_exr(exr.data(), exr.size(), img, &err));
        CHECK_EQ(img.width, 16u);
        CHECK_EQ(img.height, 8u);
        CHECK(!img.has_alpha);

        for (size_t i = 0; i < 16 * 8; ++i) {
            CHECK_EQ(img.rgba[i * 4 + 0], rf);
            CHECK_EQ(img.rgba[i * 4 + 1], gf);
            CHECK_EQ(img.rgba[i * 4 + 2], bf);
            CHECK_EQ(img.rgba[i * 4 + 3], 1.0f);
        }
    }

    // HALF channel stored in a ZIP chunk.
    std::vector<float> half_rgba(8 * 4 * 4);
    for (size_t i = 0; i < 8 * 4; ++i) {
        half_rgba[i * 4 + 0] = 0.5f;
        half_rgba[i * 4 + 1] = 0.25f;
        half_rgba[i * 4 + 2] = 0.125f;
        half_rgba[i * 4 + 3] = 1.0f;
    }

    TestExrBuildOptions hopt;
    hopt.compression = 3;

    const auto hexr = make_test_exr_ex(8, 4, {"B", "G", "R"}, half_rgba, false, 1, nullptr, hopt);
    bink2::RadExrImage himg;

    CHECK(bink2::rad_parse_exr(hexr.data(), hexr.size(), himg, nullptr));
    CHECK_EQ(himg.rgba[0], 0.5f);
    CHECK_EQ(himg.rgba[1], 0.25f);
    CHECK_EQ(himg.rgba[2], 0.125f);
    CHECK_EQ(himg.rgba[3], 1.0f);

    // UINT channel with ZIPS compression.
    std::vector<float> uint_rgba(8 * 4 * 4);
    for (size_t i = 0; i < 8 * 4; ++i) {
        uint_rgba[i * 4 + 0] = 3.0f;
        uint_rgba[i * 4 + 1] = 7.0f;
        uint_rgba[i * 4 + 2] = 11.0f;
        uint_rgba[i * 4 + 3] = 1.0f;
    }

    TestExrBuildOptions uopt;
    uopt.compression = 2;

    const auto uexr = make_test_exr_ex(8, 4, {"B", "G", "R"}, uint_rgba, false, 0, nullptr, uopt);
    bink2::RadExrImage uimg;

    CHECK(bink2::rad_parse_exr(uexr.data(), uexr.size(), uimg, nullptr));
    // RAD takes the bits of whole numbers for those of floats.
    CHECK(uimg.is_loaded);
    CHECK_EQ(uimg.rgba[0], std::bit_cast<float>(3u));
    CHECK_EQ(uimg.rgba[1], std::bit_cast<float>(7u));
    CHECK_EQ(uimg.rgba[2], std::bit_cast<float>(11u));
}

BINK2_TEST(input_exr_piz_decode) {
    const auto bytes = test_hex_decode(kTestPizExrHex);
    bink2::RadExrImage img;
    std::string err;

    CHECK(bink2::rad_parse_exr(bytes.data(), bytes.size(), img, &err));
    CHECK_EQ(img.width, 16u);
    CHECK_EQ(img.height, 8u);
    CHECK(!img.has_alpha);

    for (uint32_t y = 0; y < 8; ++y) {
        for (uint32_t x = 0; x < 16; ++x) {
            const float er = std::ldexp(static_cast<float>((x + 3u * y) % 4u + 1u), -24);
            const float eg = std::ldexp(static_cast<float>((x + 2u * y) % 4u + 1u), -24);
            const float eb = std::ldexp(static_cast<float>((x + y) % 4u + 1u), -24);
            const size_t idx = (static_cast<size_t>(y) * 16u + x) * 4u;

            CHECK(std::fabs(img.rgba[idx + 0] - er) < 1e-20f);
            CHECK(std::fabs(img.rgba[idx + 1] - eg) < 1e-20f);
            CHECK(std::fabs(img.rgba[idx + 2] - eb) < 1e-20f);
            CHECK_EQ(img.rgba[idx + 3], 1.0f);
        }
    }
}

BINK2_TEST(input_exr_tiled_none_and_compressed) {
    // Non-multiple dimensions exercise clipped right/bottom edge tiles.
    std::vector<float> rgba(7 * 5 * 4);

    for (uint32_t y = 0; y < 5; ++y) {
        for (uint32_t x = 0; x < 7; ++x) {
            const size_t i = (static_cast<size_t>(y) * 7 + x) * 4u;

            rgba[i + 0] = 0.05f * static_cast<float>(x + 1);
            rgba[i + 1] = 0.1f * static_cast<float>(y + 1);
            rgba[i + 2] = 0.2f + 0.03f * static_cast<float>(x * 5 + y);
            rgba[i + 3] = 1.0f;
        }
    }

    TestExrBuildOptions popt;
    popt.tiled = true;
    popt.tile_w = 4;
    popt.tile_h = 4;
    popt.x0 = 2;
    popt.y0 = 3;

    const auto partial = make_test_exr_ex(7, 5, {"B", "G", "R"}, rgba, false, 2, nullptr, popt);
    bink2::RadExrImage pimg;

    CHECK(bink2::rad_parse_exr(partial.data(), partial.size(), pimg, nullptr));
    CHECK_EQ(pimg.width, 7u);
    CHECK_EQ(pimg.height, 5u);

    // RAD's loader falls back to black for tiled files (one-level/MIP/RIP).
    for (size_t i = 0; i < 7 * 5; ++i) {
        for (int c = 0; c < 4; ++c) {
            CHECK_EQ(pimg.rgba[i * 4 + c], 0.0f);
        }
    }

    // Full tiles with every compression family (float constant-byte rows).
    const float rf = std::bit_cast<float>(0x3f3f3f3fu);
    const float gf = std::bit_cast<float>(0x3e3e3e3eu);
    const float bf = std::bit_cast<float>(0x3d3d3d3du);
    std::vector<float> trgba(8 * 8 * 4);

    for (size_t i = 0; i < 8 * 8; ++i) {
        trgba[i * 4 + 0] = rf;
        trgba[i * 4 + 1] = gf;
        trgba[i * 4 + 2] = bf;
        trgba[i * 4 + 3] = 0.75f;
    }

    for (int comp : {0, 1, 2, 3}) {
        TestExrBuildOptions opt;
        opt.tiled = true;
        opt.tile_w = 4;
        opt.tile_h = 4;
        opt.compression = comp;

        const auto exr = make_test_exr_ex(8, 8, {"A", "B", "G", "R"}, trgba, true, 2, nullptr, opt);
        bink2::RadExrImage img;
        std::string err;

        CHECK(bink2::rad_parse_exr(exr.data(), exr.size(), img, &err));
        CHECK_EQ(img.width, 8u);
        CHECK_EQ(img.height, 8u);
        CHECK(img.has_alpha);

        for (size_t i = 0; i < 8 * 8; ++i) {
            for (int c = 0; c < 4; ++c) {
                CHECK_EQ(img.rgba[i * 4 + c], 0.0f);
            }
        }
    }
}

BINK2_TEST(input_exr_fixed_channel_order_env) {
    std::vector<float> rgba(4 * 4);

    for (int i = 0; i < 4; ++i) {
        rgba[i * 4 + 0] = 1.0f;   // R
        rgba[i * 4 + 1] = 0.5f;   // G
        rgba[i * 4 + 2] = 0.25f;  // B
        rgba[i * 4 + 3] = 0.75f;  // A
    }

    TestExrBuildOptions opt;
    const auto exr = make_test_exr_ex(2, 2, {"R", "G", "B", "A"}, rgba, true, 2, nullptr, opt);
    const auto bgr_exr = make_test_exr_ex(2, 2, {"B", "G", "R"}, rgba, false, 2, nullptr, opt);
    const char* old = std::getenv("RAD_USE_FIXED_EXR_ORDER");
    const std::string old_val = old != nullptr ? old : "";
    const bool had_old = old != nullptr;

    unsetenv("RAD_USE_FIXED_EXR_ORDER");
    bink2::RadExrImage img;

    CHECK(bink2::rad_parse_exr(exr.data(), exr.size(), img, nullptr));
    CHECK_EQ(img.rgba[0], 1.0f);
    CHECK_EQ(img.rgba[1], 0.5f);
    CHECK_EQ(img.rgba[2], 0.25f);
    CHECK_EQ(img.rgba[3], 0.75f);

    // RAD fixed order "1;2;3;0" on header order R,G,B,A:
    // B=ch[1]=G(0.5), G=ch[2]=B(0.25), R=ch[3]=A(0.75), A=ch[0]=R(1.0).
    setenv("RAD_USE_FIXED_EXR_ORDER", "1", 1);
    CHECK(bink2::rad_parse_exr(exr.data(), exr.size(), img, nullptr));
    CHECK_EQ(img.rgba[0], 0.75f);
    CHECK_EQ(img.rgba[1], 0.25f);
    CHECK_EQ(img.rgba[2], 0.5f);
    CHECK_EQ(img.rgba[3], 1.0f);

    // Three-channel file cannot supply channel[3] for R in fixed mode.
    CHECK(bink2::rad_parse_exr(bgr_exr.data(), bgr_exr.size(), img, nullptr));
    CHECK(!img.is_loaded);

    // Empty environment value selects the default B;G;R;A name mapping.
    setenv("RAD_USE_FIXED_EXR_ORDER", "", 1);
    bink2::RadExrImage bimg;

    CHECK(bink2::rad_parse_exr(bgr_exr.data(), bgr_exr.size(), bimg, nullptr));
    CHECK_EQ(bimg.rgba[0], 1.0f);
    CHECK_EQ(bimg.rgba[1], 0.5f);
    CHECK_EQ(bimg.rgba[2], 0.25f);

    if (had_old) {
        setenv("RAD_USE_FIXED_EXR_ORDER", old_val.c_str(), 1);
    } else {
        unsetenv("RAD_USE_FIXED_EXR_ORDER");
    }
}
