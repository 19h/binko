#include "support/test_harness.hpp"
#include "bink2/video/blitter.hpp"

#include <array>
#include <cstring>
#include <vector>

namespace {

struct SynthPlanes {
    std::vector<uint8_t> y;
    std::vector<uint8_t> cr;
    std::vector<uint8_t> cb;
    std::vector<uint8_t> a;
    bink2::FramePlaneSet set{};

    SynthPlanes(uint32_t w, uint32_t h) {
        const uint32_t cw = (w + 1u) >> 1;
        const uint32_t ch = (h + 1u) >> 1;

        y.resize(static_cast<size_t>(w) * h);
        a.resize(static_cast<size_t>(w) * h);
        cr.resize(static_cast<size_t>(cw) * ch);
        cb.resize(static_cast<size_t>(cw) * ch);

        for (uint32_t py = 0; py < h; ++py) {
            for (uint32_t px = 0; px < w; ++px) {
                y[py * w + px] = static_cast<uint8_t>((px * 7u + py * 13u + 19u) & 0xFFu);
                a[py * w + px] = static_cast<uint8_t>((px * 11u + py * 5u + 100u) & 0xFFu);
            }
        }

        for (uint32_t py = 0; py < ch; ++py) {
            for (uint32_t px = 0; px < cw; ++px) {
                cr[py * cw + px] = static_cast<uint8_t>(64u + ((px * 17u + py * 23u) & 0x7Fu));
                cb[py * cw + px] = static_cast<uint8_t>(64u + ((px * 29u + py * 31u) & 0x7Fu));
            }
        }

        set.y = {y.data(), 1, w, w, h};
        set.cr = {cr.data(), 1, cw, cw, ch};
        set.cb = {cb.data(), 1, cw, cw, ch};
        set.alpha = {a.data(), 1, w, w, h};
    }
};

}  // namespace

BINK2_TEST(blitter_all_8_formats_sse2_vs_scalar_bit_exact) {
    const std::array<bink2::SurfaceFormat, 8> formats = {{
        bink2::SurfaceFormat::BGRx32,
        bink2::SurfaceFormat::RGBx32,
        bink2::SurfaceFormat::BGRA32,
        bink2::SurfaceFormat::RGBA32,
        bink2::SurfaceFormat::ARGB32,
        bink2::SurfaceFormat::RGB565,
        bink2::SurfaceFormat::RGB5551,
        bink2::SurfaceFormat::RGB555,
    }};

    const uint32_t w = 37;
    const uint32_t h = 19;  // deliberately non-multiple-of-8 & odd dimensions
    SynthPlanes sp(w, h);

    for (auto fmt : formats) {
        for (uint32_t flags : {0u, bink2::blit_flags::kGrayscale, bink2::blit_flags::kSwapCrCb}) {
            bink2::Blitter blit;
            CHECK(blit.init(fmt, flags, bink2::kColorSpaceNewYCrCb).has_value());

            const uint32_t bpp = blit.bytes_per_pixel();
            const uint32_t pitch = w * bpp;

            std::vector<uint8_t> out_simd(static_cast<size_t>(pitch) * h, 0xCC);
            std::vector<uint8_t> out_scal(static_cast<size_t>(pitch) * h, 0xCC);

            bink2::Blitter::force_scalar().store(false);
            blit.blit(sp.set, w, h, out_simd.data(), static_cast<int32_t>(pitch), w, h);

            bink2::Blitter::force_scalar().store(true);
            blit.blit(sp.set, w, h, out_scal.data(), static_cast<int32_t>(pitch), w, h);
            bink2::Blitter::force_scalar().store(false);

            CHECK_EQ(std::memcmp(out_simd.data(), out_scal.data(), out_simd.size()), 0);

            // Also verify sub-rect starting at odd (src_x=3, src_y=5)
            std::vector<uint8_t> sub_simd(static_cast<size_t>(pitch) * h, 0);
            std::vector<uint8_t> sub_scal(static_cast<size_t>(pitch) * h, 0);

            bink2::Blitter::force_scalar().store(false);
            blit.blit_rect(
                sp.set,
                w,
                h,
                3,
                5,
                21,
                11,
                sub_simd.data(),
                static_cast<int32_t>(pitch),
                w,
                h,
                2,
                1);

            bink2::Blitter::force_scalar().store(true);
            blit.blit_rect(
                sp.set,
                w,
                h,
                3,
                5,
                21,
                11,
                sub_scal.data(),
                static_cast<int32_t>(pitch),
                w,
                h,
                2,
                1);
            bink2::Blitter::force_scalar().store(false);

            CHECK_EQ(std::memcmp(sub_simd.data(), sub_scal.data(), sub_simd.size()), 0);
        }
    }
}

BINK2_TEST(blitter_negative_pitch_and_invalid_colorspace_fallback) {
    const uint32_t w = 16;
    const uint32_t h = 8;
    SynthPlanes sp(w, h);

    bink2::Blitter blit;
    CHECK(blit.init(bink2::SurfaceFormat::RGBA32, 0, bink2::kColorSpaceOldBT601).has_value());

    const int32_t pitch = static_cast<int32_t>(w * 4);
    std::vector<uint8_t> top_down(static_cast<size_t>(pitch) * h, 0);
    std::vector<uint8_t> bottom_up(static_cast<size_t>(pitch) * h, 0);

    blit.blit(sp.set, w, h, top_down.data(), pitch, w, h);
    blit.blit(sp.set, w, h, bottom_up.data(), -pitch, w, h);

    for (uint32_t r = 0; r < h; ++r) {
        CHECK_EQ(
            std::memcmp(
                top_down.data() + r * pitch,
                bottom_up.data() + (h - 1 - r) * pitch,
                static_cast<size_t>(pitch)),
            0);
    }

    // Invalid colorspace -> must fall back to solid red (R=255, G=0, B=0).
    std::array<float, 16> bad_cs{};
    bad_cs[12] = 1.0f;
    bad_cs[13] = 2.0f;
    bad_cs[14] = 3.0f;  // unequal Y weights -> invalid
    CHECK(blit.init(bink2::SurfaceFormat::RGBA32, 0, bad_cs).has_value());

    std::vector<uint8_t> red(static_cast<size_t>(pitch) * h, 0);
    blit.blit(sp.set, w, h, red.data(), pitch, w, h);

    for (size_t i = 0; i < w * h; ++i) {
        CHECK_EQ(red[i * 4 + 0], uint8_t{255});
        CHECK_EQ(red[i * 4 + 1], uint8_t{0});
        CHECK_EQ(red[i * 4 + 2], uint8_t{0});
    }

    // Verify 16-bit RGB5551 alpha bit quirk (bit 15 always 0 due to A8 >> 10).
    CHECK(blit.init(bink2::SurfaceFormat::RGB5551, 0, bink2::kColorSpaceNewYCrCb).has_value());
    std::vector<uint8_t> out16(static_cast<size_t>(w) * h * 2, 0xFF);
    blit.blit(sp.set, w, h, out16.data(), static_cast<int32_t>(w * 2), w, h);

    for (size_t i = 0; i < w * h; ++i) {
        uint16_t px = 0;

        std::memcpy(&px, out16.data() + i * 2, 2);
        CHECK_EQ((px >> 15) & 1u, 0u);
    }
}
