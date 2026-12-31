#include "support/test_harness.hpp"
#include "bink2/video/input_normalize.hpp"

#include <array>
#include <cstdint>

namespace {

using Frame16 = std::array<uint8_t, 16>;
constexpr Frame16 kBaseFrame = {
    10,
    20,
    30,
    0,
    128,
    128,
    128,
    255,
    200,
    100,
    50,
    17,
    250,
    240,
    230,
    128,
};

void check_filter(
    bink2::RadColorFilterKind kind,
    float value,
    bool premul_in,
    bool premul_out,
    const Frame16& expected) {
    Frame16 buf = kBaseFrame;
    bink2::RadInputOptions o;
    o.premul_in = premul_in;
    o.premul_out = premul_out;

    int32_t state = bink2::rad_initial_alpha_state(true, o);
    bink2::rad_apply_color_filter_bgra(buf.data(), 2, 2, 8, kind, value, true, state);
    bink2::rad_final_alpha_stage_bgra(buf.data(), 2, 2, 8, true, state, o);

    CHECK(buf == expected);
}

}  // namespace

BINK2_TEST(input_alpha_initial_state) {
    bink2::RadInputOptions o;

    CHECK_EQ(bink2::rad_initial_alpha_state(false, o), 0);
    CHECK_EQ(bink2::rad_initial_alpha_state(true, o), 1);

    o.no_alpha_weight = true;
    CHECK_EQ(bink2::rad_initial_alpha_state(true, o), 0);

    o.no_alpha_weight = false;
    o.premul_in = true;
    CHECK_EQ(bink2::rad_initial_alpha_state(true, o), 2);
}

BINK2_TEST(input_color_filter_gamma_exact) {
    check_filter(
        bink2::RadColorFilterKind::kGamma,
        0.5f,
        false,
        false,
        {0, 2, 4, 0, 64, 64, 64, 255, 157, 39, 10, 17, 245, 226, 207, 128});
}

BINK2_TEST(input_color_filter_black_clamp_premul_in) {
    check_filter(
        bink2::RadColorFilterKind::kBlackClamp,
        0.3f,
        true,
        false,
        {0, 0, 0, 0, 128, 128, 128, 255, 255, 255, 184, 17, 255, 255, 255, 128});
}

BINK2_TEST(input_color_filter_contrast_premul_out) {
    check_filter(
        bink2::RadColorFilterKind::kContrast,
        0.2f,
        false,
        true,
        {0, 0, 0, 0, 128, 128, 128, 255, 71, 17, 0, 17, 188, 188, 188, 128});
}

BINK2_TEST(input_color_filter_brightness_both_premul) {
    check_filter(
        bink2::RadColorFilterKind::kBrightness,
        1.5f,
        true,
        true,
        {0, 0, 0, 0, 192, 192, 192, 255, 73, 73, 73, 17, 188, 188, 188, 128});
}

BINK2_TEST(input_color_filter_saturation_premul_in) {
    check_filter(
        bink2::RadColorFilterKind::kSaturation,
        1.7f,
        true,
        false,
        {0, 19, 35, 0, 128, 128, 128, 255, 255, 255, 0, 17, 255, 255, 255, 128});
}

BINK2_TEST(input_resize_point_scale_nearest) {
    const std::array<uint8_t, 16> src = {
        1,
        2,
        3,
        255,
        4,
        5,
        6,
        255,
        7,
        8,
        9,
        255,
        10,
        11,
        12,
        255,
    };
    std::array<uint8_t, 16> dst{};
    bink2::RadResizeOptions o;
    o.mode = bink2::RadResizeMode::kPointScale;
    o.has_alpha = true;

    bink2::rad_resize_bgra(src.data(), 2, 2, 8, dst.data(), 2, 2, 8, o);
    CHECK(dst == src);
}
