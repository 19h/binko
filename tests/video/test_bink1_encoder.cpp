#include "support/test_harness.hpp"
#include "bink2/container/container_writer.hpp"
#include "bink2/video/decoder.hpp"
#include "bink2/encoder/encoder.hpp"
#include "bink2/video/input_normalize.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

struct Image {
    uint32_t w{0};
    uint32_t h{0};
    uint32_t cw{0};
    uint32_t ch{0};
    std::vector<uint8_t> y;
    std::vector<uint8_t> cr;
    std::vector<uint8_t> cb;
    std::vector<uint8_t> a;

    bink2::VideoFrameView view() const {
        bink2::VideoFrameView v;
        v.y = {y.data(), w, h, w};
        v.cr = {cr.data(), cw, ch, cw};
        v.cb = {cb.data(), cw, ch, cw};

        if (!a.empty()) {
            v.alpha = {a.data(), w, h, w};
        }

        return v;
    }
};

Image make_image(uint32_t w, uint32_t h, bool alpha, uint32_t seed, bool constant) {
    Image im;
    im.w = w;
    im.h = h;
    im.cw = (w + 1u) >> 1;
    im.ch = (h + 1u) >> 1;
    im.y.resize(static_cast<size_t>(w) * h);
    im.cr.resize(static_cast<size_t>(im.cw) * im.ch);
    im.cb.resize(static_cast<size_t>(im.cw) * im.ch);
    if (alpha) {
        im.a.resize(static_cast<size_t>(w) * h);
    }

    uint32_t state = seed;
    auto next = [&]() noexcept {
        state = state * 1664525u + 1013904223u;
        return static_cast<uint8_t>(state >> 24);
    };
    auto fill =
        [&](std::vector<uint8_t>& plane, uint32_t pw, uint32_t ph, uint8_t base, uint8_t step) {
            for (uint32_t y = 0; y < ph; ++y) {
                for (uint32_t x = 0; x < pw; ++x) {
                    if (constant) {
                        plane[static_cast<size_t>(y) * pw + x] = base;
                    } else {
                        plane[static_cast<size_t>(y) * pw + x] = static_cast<uint8_t>(
                            base + step * static_cast<uint8_t>(x + y) + (next() & 15u));
                    }
                }
            }
        };

    fill(im.y, w, h, 61, 3);
    fill(im.cr, im.cw, im.ch, 120, 5);
    fill(im.cb, im.cw, im.ch, 100, 2);
    if (alpha) {
        fill(im.a, w, h, constant ? 0xA5 : 40, constant ? 0 : 7);
    }

    // Force one non-uniform block and one uniform block in every plane test.
    if (!constant && w >= 16 && h >= 16) {
        for (uint32_t y = 0; y < 8; ++y) {
            for (uint32_t x = 8; x < 16; ++x) {
                im.y[static_cast<size_t>(y) * w + x] = 9;
            }
        }
    }

    return im;
}

bink2::ContainerOptions container_options(uint32_t w, uint32_t h, bool alpha) {
    bink2::ContainerOptions o;
    o.marker = bink2::marker::kBink1k;
    o.width = w;
    o.height = h;
    o.frame_rate = 30;
    o.frame_rate_div = 1;
    o.flags = static_cast<uint32_t>(bink2::OpenFlags::YCrCbNew)
        | (alpha ? static_cast<uint32_t>(bink2::OpenFlags::Alpha) : 0u);
    o.extended_header = {0, 0, 0, 0};

    return o;
}

void check_roundtrip(uint32_t w, uint32_t h, bool alpha, bool constant) {
    const Image im = make_image(w, h, alpha, w * 97u + h * 13u, constant);

    bink2::Bink1EncoderOptions eo;
    eo.encode_alpha = alpha;
    auto enc = bink2::Bink1Encoder::create(eo, w, h);
    CHECK(enc.has_value());
    // The standalone default rate draft deliberately reproduces RAD's lossy
    // automatic budgeting for small odd-sized frames. Request the lossless
    // budget directly so this round-trip test exercises exact odd-dimension
    // and alpha block coding rather than rate-control quantization.
    bink2::Bink1FrameParams params{};
    params.keyframe = true;
    params.target_bytes = 1u << 20;
    const auto packet = enc->encode_frame(im.view(), params);
    CHECK(packet.has_value());

    bink2::ContainerFrame cf;
    cf.keyframe = true;
    cf.video_packet = *packet;
    const auto file =
        bink2::build_bink_container(container_options(w, h, alpha), std::span(&cf, 1));
    CHECK(file.has_value());

    bink2::OpenOptions open_options;
    if (alpha) {
        open_options.open_flags = bink2::OpenFlags::Alpha;
    }
    auto dec = bink2::BinkDecoder::open_from_memory(*file, open_options);
    CHECK(dec.has_value());
    CHECK_EQ((*dec)->width(), w);
    CHECK_EQ((*dec)->height(), h);
    CHECK_EQ((*dec)->has_alpha(), alpha);
    CHECK((*dec)->do_frame().has_value());

    const auto& planes = (*dec)->active_frame_planes();
    auto compare_plane =
        [&](const std::vector<uint8_t>& src, uint32_t pw, uint32_t ph, const bink2::Plane& dst) {
            uint64_t total = 0;
            int max_diff = 0;
            for (uint32_t y = 0; y < ph; ++y) {
                const uint8_t* row = dst.row(y);
                for (uint32_t x = 0; x < pw; ++x) {
                    const int raw_diff =
                        std::abs(static_cast<int>(row[x]) - static_cast<int>(src[y * pw + x]));
                    const int diff = std::min(raw_diff, 256 - raw_diff);
                    total += static_cast<uint64_t>(diff);
                    max_diff = std::max(max_diff, diff);
                }
            }

            CHECK_EQ(max_diff, 0);
            CHECK_EQ(total, 0u);
            (void)constant;
        };

    compare_plane(im.y, w, h, planes.y);

    const uint32_t cw = (w + 1u) >> 1;
    const uint32_t ch = (h + 1u) >> 1;
    compare_plane(im.cr, cw, ch, planes.cr);
    compare_plane(im.cb, cw, ch, planes.cb);

    if (alpha) {
        compare_plane(im.a, w, h, planes.alpha);
    }
}

// RAD's reference video packets (container stripped) for two
// consecutive 64x64 constant frames (Y=200, Cb=Cr=128).
// BIKk default: frame 0 key, frame 1 all-skip inter.
static constexpr uint8_t kRadBikkK0[] = {
    0x28, 0x00, 0x00, 0x00, 0x22, 0x22, 0xc2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x22, 0x18,
    0x00, 0x22, 0x10, 0x00, 0x60, 0x13, 0x7a, 0xcf, 0x58, 0x85, 0x0e, 0x08, 0x32, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xd8, 0x05, 0x00, 0x00, 0x00, 0x22, 0x22, 0xc2, 0x00, 0x00,
    0x00, 0x00, 0x22, 0x10, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x60, 0x16, 0x32, 0x7e, 0x01,
    0x04, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x0b, 0x00, 0x22, 0x22, 0xc2,
    0x00, 0x00, 0x00, 0x00, 0x22, 0x10, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x60, 0x16, 0x32,
    0x7e, 0x01, 0x04, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x0b, 0x00,
};
static constexpr uint8_t kRadBikkK1Skip[] = {
    0x20, 0x00, 0x00, 0x00, 0x70, 0x80, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xf6, 0x09, 0xbb, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x60,
    0x95, 0xb0, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x60, 0x95, 0xb0,
    0x0b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
// BIKi legacy marker: frame 0 key (no BIKk leading plane bit), frame 1 skip.
static constexpr uint8_t kRadBikiK0[] = {
    0x28, 0x00, 0x00, 0x00, 0x11, 0x11, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0xb1, 0x00,
    0x00, 0x11, 0x0c, 0x00, 0x00, 0x02, 0xbd, 0x67, 0x40, 0x40, 0x07, 0x04, 0x17, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x11, 0x61, 0x00, 0x00,
    0x00, 0x00, 0x11, 0x08, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x80, 0x00, 0x19, 0x04, 0x00,
    0x02, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x11, 0x61,
    0x00, 0x00, 0x00, 0x00, 0x11, 0x08, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x80, 0x00, 0x19,
    0x04, 0x00, 0x02, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static constexpr uint8_t kRadBikiK1Skip[] = {
    0x20, 0x00, 0x00, 0x00, 0x38, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x40, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x41, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

Image make_constant_64() {
    Image im;
    im.w = 64;
    im.h = 64;
    im.cw = 32;
    im.ch = 32;
    im.y.assign(64u * 64u, 200);
    im.cr.assign(32u * 32u, 128);
    im.cb.assign(32u * 32u, 128);

    return im;
}

void expect_packet(const std::vector<uint8_t>& packet, const uint8_t* ref, size_t size) {
    CHECK_EQ(packet.size(), size);
    CHECK(std::equal(packet.begin(), packet.end(), ref));
}

}  // namespace

bink2::ContainerOptions container_options_for_marker(
    uint32_t marker,
    uint32_t w,
    uint32_t h,
    bool alpha) {
    bink2::ContainerOptions o;
    o.marker = marker;
    o.width = w;
    o.height = h;
    o.frame_rate = 30;
    o.frame_rate_div = 1;

    if (marker == bink2::marker::kBink1k) {
        o.flags = static_cast<uint32_t>(bink2::OpenFlags::YCrCbNew)
            | (alpha ? static_cast<uint32_t>(bink2::OpenFlags::Alpha) : 0u);
        o.extended_header = {0, 0, 0, 0};
    } else {
        o.flags = alpha ? static_cast<uint32_t>(bink2::OpenFlags::Alpha) : 0u;
    }

    return o;
}

void check_constant_roundtrip_marker(uint32_t marker, bool alpha) {
    Image im;
    im.w = 32;
    im.h = 32;
    im.cw = 16;
    im.ch = 16;
    im.y.assign(32u * 32u, 200);
    im.cr.assign(16u * 16u, 120);
    im.cb.assign(16u * 16u, 100);
    if (alpha) {
        im.a.assign(32u * 32u, 77);
    }

    bink2::Bink1EncoderOptions eo;
    eo.marker = marker;
    eo.encode_alpha = alpha;
    auto enc = bink2::Bink1Encoder::create(eo, 32, 32);
    CHECK(enc.has_value());
    const auto packet = enc->encode_frame(im.view());
    CHECK(packet.has_value());

    bink2::ContainerFrame cf;
    cf.keyframe = true;
    cf.video_packet = *packet;
    const auto file = bink2::build_bink_container(
        container_options_for_marker(marker, 32, 32, alpha),
        std::span(&cf, 1));
    CHECK(file.has_value());

    bink2::OpenOptions open_options;
    if (alpha) {
        open_options.open_flags = bink2::OpenFlags::Alpha;
    }
    auto dec = bink2::BinkDecoder::open_from_memory(*file, open_options);
    CHECK(dec.has_value());
    CHECK_EQ((*dec)->has_alpha(), alpha);
    CHECK((*dec)->do_frame().has_value());

    const auto& planes = (*dec)->active_frame_planes();
    const bool flipped = bink2::is_binkv1_flipped_rb_chroma(marker);
    const std::vector<uint8_t>& exp_cr = flipped ? im.cb : im.cr;
    const std::vector<uint8_t>& exp_cb = flipped ? im.cr : im.cb;
    auto expect_plane =
        [&](const std::vector<uint8_t>& src, uint32_t pw, uint32_t ph, const bink2::Plane& dst) {
            for (uint32_t y = 0; y < ph; ++y) {
                for (uint32_t x = 0; x < pw; ++x) {
                    CHECK_EQ(
                        static_cast<int>(dst.row(y)[x]),
                        static_cast<int>(src[static_cast<size_t>(y) * pw + x]));
                }
            }
        };

    expect_plane(im.y, 32, 32, planes.y);
    expect_plane(exp_cr, 16, 16, planes.cr);
    expect_plane(exp_cb, 16, 16, planes.cb);

    if (alpha) {
        expect_plane(im.a, 32, 32, planes.alpha);
    }
}

BINK2_TEST(bink1_encoder_fill_and_dct_aligned_frame) {
    check_roundtrip(32, 32, false, false);
}

BINK2_TEST(bink1_encoder_constant_planes_and_alpha) {
    check_roundtrip(64, 48, true, true);
}

BINK2_TEST(bink1_encoder_varying_alpha_and_odd_dimensions) {
    check_roundtrip(17, 11, true, false);
    check_roundtrip(33, 25, false, false);
}

BINK2_TEST(bink1_encoder_constant_64x64_matches_rad_reference_packet) {
    Image im;
    im.w = 64;
    im.h = 64;
    im.cw = 32;
    im.ch = 32;
    im.y.assign(64u * 64u, 200);
    im.cr.assign(32u * 32u, 128);
    im.cb.assign(32u * 32u, 128);

    auto enc = bink2::Bink1Encoder::create({}, 64, 64);
    CHECK(enc.has_value());
    const auto packet = enc->encode_frame(im.view());
    CHECK(packet.has_value());

    static constexpr uint8_t kReference[] = {
        0x28, 0x00, 0x00, 0x00, 0x22, 0x22, 0xc2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x22, 0x18,
        0x00, 0x22, 0x10, 0x00, 0x60, 0x13, 0x7a, 0xcf, 0x58, 0x85, 0x0e, 0x08, 0x32, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0xd8, 0x05, 0x00, 0x00, 0x00, 0x22, 0x22, 0xc2, 0x00, 0x00,
        0x00, 0x00, 0x22, 0x10, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x60, 0x16, 0x32, 0x7e, 0x01,
        0x04, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x0b, 0x00, 0x22, 0x22, 0xc2,
        0x00, 0x00, 0x00, 0x00, 0x22, 0x10, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x60, 0x16, 0x32,
        0x7e, 0x01, 0x04, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x0b, 0x00,
    };
    CHECK_EQ(packet->size(), sizeof(kReference));
    CHECK(std::equal(packet->begin(), packet->end(), std::begin(kReference)));
}

BINK2_TEST(bink1_encoder_gradient_64x64_matches_rad_reference_packet) {
    Image im;
    im.w = 64;
    im.h = 64;
    im.cw = 32;
    im.ch = 32;
    im.y.resize(64u * 64u);

    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            im.y[y * 64u + x] = static_cast<uint8_t>(std::min(255u, 40u + 3u * x + 2u * y));
        }
    }

    im.cr.assign(32u * 32u, 128);
    im.cb.assign(32u * 32u, 128);

    auto enc = bink2::Bink1Encoder::create({}, 64, 64);
    CHECK(enc.has_value());
    const auto packet = enc->encode_frame(im.view());
    CHECK(packet.has_value());

    uint64_t h = 0xcbf29ce484222325ull;
    for (uint8_t b : *packet) {
        h ^= b;
        h *= 0x100000001b3ull;
    }

    CHECK_EQ(packet->size(), 852u);
    CHECK_EQ(h, 0x2b56c110b480f210ull);
}

BINK2_TEST(bink1_encoder_legacy_markers_constant_roundtrip) {
    for (uint32_t m :
         {bink2::marker::kBink1f,
          bink2::marker::kBink1g,
          bink2::marker::kBink1h,
          bink2::marker::kBink1i,
          bink2::marker::kBink1k}) {
        check_constant_roundtrip_marker(m, false);
        check_constant_roundtrip_marker(m, true);
    }
}

BINK2_TEST(bink1_encoder_constant_inter_skip_matches_rad_reference) {
    const Image im = make_constant_64();
    auto enc = bink2::Bink1Encoder::create({}, 64, 64);
    CHECK(enc.has_value());

    auto packet0 = enc->encode_frame(im.view());
    CHECK(enc->last_frame_keyframe());
    auto packet1 = enc->encode_frame(im.view());
    CHECK(!enc->last_frame_keyframe());

    CHECK(packet0.has_value());
    CHECK(packet1.has_value());
    expect_packet(*packet0, kRadBikkK0, sizeof(kRadBikkK0));
    expect_packet(*packet1, kRadBikkK1Skip, sizeof(kRadBikkK1Skip));
}

BINK2_TEST(bink1_encoder_constant_keyframe_every_frame_matches_rad_reference) {
    const Image im = make_constant_64();
    auto enc = bink2::Bink1Encoder::create({}, 64, 64);
    CHECK(enc.has_value());

    bink2::Bink1FrameParams fp{};
    fp.keyframe = true;
    fp.target_bytes = 1u << 20;
    auto packet0 = enc->encode_frame(im.view(), fp);
    auto packet1 = enc->encode_frame(im.view(), fp);

    CHECK(packet0.has_value());
    CHECK(packet1.has_value());
    // Both frames are intra key frames in RAD /KeyFrameEvery1 output.
    expect_packet(*packet0, kRadBikkK0, sizeof(kRadBikkK0));
    expect_packet(*packet1, kRadBikkK0, sizeof(kRadBikkK0));
}

BINK2_TEST(bink1_encoder_biki_constant_sequence_matches_rad_reference) {
    // /Bink1Old uses RAD's older limited-range Y/Cr/Cb normalization, which
    // maps YUV Y=190 to normalized Y=188 with neutral chroma.
    Image im = make_constant_64();
    im.y.assign(64u * 64u, 188);

    bink2::Bink1EncoderOptions eo;
    eo.marker = bink2::marker::kBink1i;
    auto enc = bink2::Bink1Encoder::create(eo, 64, 64);
    CHECK(enc.has_value());

    auto packet0 = enc->encode_frame(im.view());
    auto packet1 = enc->encode_frame(im.view());

    CHECK(packet0.has_value());
    CHECK(packet1.has_value());
    expect_packet(*packet0, kRadBikiK0, sizeof(kRadBikiK0));
    expect_packet(*packet1, kRadBikiK1Skip, sizeof(kRadBikiK1Skip));
}

BINK2_TEST(bink1_encoder_constant_alpha_marker_formats) {
    Image im;
    im.w = 32;
    im.h = 32;
    im.cw = 16;
    im.ch = 16;
    im.y.assign(32u * 32u, 200);
    im.cr.assign(16u * 16u, 120);
    im.cb.assign(16u * 16u, 100);
    im.a.assign(32u * 32u, 77);

    for (uint32_t m :
         {bink2::marker::kBink1k,
          bink2::marker::kBink1i,
          bink2::marker::kBink1f,
          bink2::marker::kBink1g,
          bink2::marker::kBink1h}) {
        bink2::Bink1EncoderOptions eo;
        eo.marker = m;
        eo.encode_alpha = true;
        auto enc = bink2::Bink1Encoder::create(eo, 32, 32);
        CHECK(enc.has_value());
        const auto packet = enc->encode_frame(im.view());
        CHECK(packet.has_value());
        CHECK(packet->size() >= 8u);

        const uint32_t alpha_size = static_cast<uint32_t>((*packet)[0])
            | (static_cast<uint32_t>((*packet)[1]) << 8)
            | (static_cast<uint32_t>((*packet)[2]) << 16)
            | (static_cast<uint32_t>((*packet)[3]) << 24);
        if (m == bink2::marker::kBink1k) {
            // BIKk has the 8-byte constant-alpha shorthand: size=8, word
            // 1 | (alpha << 1).
            const uint32_t word = static_cast<uint32_t>((*packet)[4])
                | (static_cast<uint32_t>((*packet)[5]) << 8)
                | (static_cast<uint32_t>((*packet)[6]) << 16)
                | (static_cast<uint32_t>((*packet)[7]) << 24);
            CHECK_EQ(alpha_size, 8u);
            CHECK_EQ(word, 1u | (77u << 1));
        } else {
            // BIKi/BIKf/BIKg/BIKh have no constant-alpha container form and
            // encode a normal plane instead.
            CHECK(alpha_size != 8u);
        }
    }
}

namespace {

uint64_t fnv1a(const std::vector<uint8_t>& data) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint8_t b : data) {
        h ^= b;
        h *= 0x100000001b3ull;
    }

    return h;
}

// Deterministic RGB->YUV source that has non-trivial chroma on every row, used
// to exercise RAD's partial-height chroma high-plane rate decisions.  The
// planes are run through the same RAD input normalization as the CLI path so
// the packet bytes can be compared with RAD's output.
Image make_partial_height_image() {
    const uint32_t w = 32;
    const uint32_t h = 24;
    const uint32_t cw = 16;
    const uint32_t ch = 12;

    Image im;
    im.w = w;
    im.h = h;
    im.cw = cw;
    im.ch = ch;

    std::vector<uint8_t> y(w * h);
    std::vector<uint8_t> u(cw * ch);
    std::vector<uint8_t> v(cw * ch);

    for (uint32_t yy = 0; yy < h; ++yy) {
        for (uint32_t xx = 0; xx < w; ++xx) {
            y[yy * w + xx] =
                static_cast<uint8_t>((40u + 7u * xx + 5u * yy + ((xx * yy) % 17u)) & 255u);
        }
    }

    for (uint32_t yy = 0; yy < ch; ++yy) {
        for (uint32_t xx = 0; xx < cw; ++xx) {
            u[yy * cw + xx] =
                static_cast<uint8_t>((60u + 13u * xx + 11u * yy + ((xx * yy) % 7u)) & 255u);
            v[yy * cw + xx] =
                static_cast<uint8_t>((170u + 9u * xx + 3u * yy + ((xx * yy) % 5u)) & 255u);
        }
    }

    im.y.resize(w * h);
    im.cr.resize(cw * ch);
    im.cb.resize(cw * ch);
    bink2::normalize_i420_to_rad(
        y.data(),
        u.data(),
        v.data(),
        w,
        h,
        w,
        cw,
        im.y.data(),
        im.cr.data(),
        im.cb.data(),
        w,
        cw);

    return im;
}

Image make_lcg_image(uint32_t w, uint32_t h, uint32_t seed, bool old_format) {
    const uint32_t cw = (w + 1u) >> 1;
    const uint32_t ch = (h + 1u) >> 1;

    Image im;
    im.w = w;
    im.h = h;
    im.cw = cw;
    im.ch = ch;

    std::vector<uint8_t> y(w * h);
    std::vector<uint8_t> u(cw * ch);
    std::vector<uint8_t> v(cw * ch);

    uint32_t x = seed;
    auto next = [&]() noexcept {
        x = x * 1664525u + 1013904223u;
        return static_cast<uint8_t>(x >> 28);
    };

    for (uint32_t r = 0; r < h; ++r) {
        for (uint32_t c = 0; c < w; ++c) {
            y[r * w + c] =
                static_cast<uint8_t>((40u + 7u * c + 5u * r + ((c * r) % 13u) + next()) & 255u);
        }
    }

    for (uint32_t r = 0; r < ch; ++r) {
        for (uint32_t c = 0; c < cw; ++c) {
            u[r * cw + c] =
                static_cast<uint8_t>((60u + 13u * c + 11u * r + ((c * r) % 7u) + next()) & 255u);
            v[r * cw + c] =
                static_cast<uint8_t>((150u + 9u * c + 3u * r + ((c * r) % 5u) + next()) & 255u);
        }
    }

    im.y.resize(w * h);
    im.cr.resize(cw * ch);
    im.cb.resize(cw * ch);
    if (old_format) {
        bink2::normalize_i420_to_rad_old(
            y.data(),
            u.data(),
            v.data(),
            w,
            h,
            w,
            cw,
            im.y.data(),
            im.cr.data(),
            im.cb.data(),
            w,
            cw);
    } else {
        bink2::normalize_i420_to_rad(
            y.data(),
            u.data(),
            v.data(),
            w,
            h,
            w,
            cw,
            im.y.data(),
            im.cr.data(),
            im.cb.data(),
            w,
            cw);
    }

    return im;
}

bink2::Bink1FrameParams keyed_quality_params(double quality) {
    bink2::Bink1FrameParams fp{};
    fp.keyframe = true;
    fp.quality_mode = true;

    const double q = static_cast<double>(static_cast<float>(quality));
    fp.quality_threshold = 0.004 / (q * q);

    return fp;
}

}  // namespace

// RAD's high-plane merge continues one block further after a partial
// bottom low-block strip, so 32x24 (chroma padded 16x16) high
// aggregates intentionally include shifted low entries. Before matching that
// behavior the frame differed from RAD in chroma high-plane mode selection.
BINK2_TEST(bink1_encoder_partial_height_high_plane_matches_rad_keyframe) {
    const Image im = make_partial_height_image();
    auto enc = bink2::Bink1Encoder::create({}, im.w, im.h);
    CHECK(enc.has_value());

    const auto packet = enc->encode_frame(im.view(), keyed_quality_params(0.02));
    CHECK(packet.has_value());

    CHECK_EQ(packet->size(), 148u);
    CHECK_EQ(fnv1a(*packet), 0x7743bc37298acc74ull);
}

// Budget mode additionally uses the partial bottom-strip cost accounting
// (deduction) reproduced from RAD's high-plane merge.
BINK2_TEST(bink1_encoder_partial_height_budget_matches_rad_keyframe) {
    const Image im = make_partial_height_image();
    auto enc = bink2::Bink1Encoder::create({}, im.w, im.h);
    CHECK(enc.has_value());

    bink2::Bink1FrameParams fp{};
    fp.keyframe = true;
    fp.target_bytes = 333;
    const auto packet = enc->encode_frame(im.view(), fp);
    CHECK(packet.has_value());

    CHECK_EQ(packet->size(), 416u);
    CHECK_EQ(fnv1a(*packet), 0x1c2343fb2bb0bad4ull);
}

BINK2_TEST(bink1_encoder_odd_dimensions_match_rad_reference) {
    const Image im = make_lcg_image(33, 25, 777, false);
    auto enc = bink2::Bink1Encoder::create({}, im.w, im.h);
    CHECK(enc.has_value());

    const auto packet = enc->encode_frame(im.view(), keyed_quality_params(0.02));
    CHECK(packet.has_value());

    CHECK_EQ(packet->size(), 152u);
    CHECK_EQ(fnv1a(*packet), 0x1593c9d756ff0347ull);
}

BINK2_TEST(bink1_encoder_biki_legacy_matches_rad_reference) {
    const Image im = make_lcg_image(32, 24, 888, true);
    bink2::Bink1EncoderOptions eo;
    eo.marker = bink2::marker::kBink1i;
    auto enc = bink2::Bink1Encoder::create(eo, im.w, im.h);
    CHECK(enc.has_value());

    const auto packet = enc->encode_frame(im.view(), keyed_quality_params(0.02));
    CHECK(packet.has_value());

    CHECK_EQ(packet->size(), 136u);
    CHECK_EQ(fnv1a(*packet), 0x9057f85c7ed22ff4ull);
}

// Forward column DCT intermediates are 32-bit ints in RAD.
// This 12x8 high-contrast alpha block overflows an intermediate on columns
// 2, changing coefficients 10 and 58 relative to 64-bit arithmetic.  The
// full 240-byte packet is the RAD /DataRateByQuality1 /Alpha reference output
// for the stored a12x8.png probe.
BINK2_TEST(bink1_encoder_dct_int32_overflow_matches_rad_reference) {
    static constexpr uint8_t kAlpha[96] = {
        0x00, 0x0d, 0x61, 0xb3, 0xff, 0xd7, 0x2f, 0x06, 0x5d, 0xac, 0xf1, 0xff, 0x00, 0x10,
        0x5f, 0xaf, 0xff, 0xd6, 0x33, 0x0b, 0x5c, 0xa8, 0xee, 0xff, 0x0a, 0x22, 0x57, 0x9a,
        0xea, 0xd0, 0x4c, 0x24, 0x58, 0x96, 0xdd, 0xfd, 0x44, 0x45, 0x47, 0x70, 0xc0, 0xc5,
        0x7d, 0x56, 0x50, 0x72, 0xba, 0xdc, 0x89, 0x6e, 0x35, 0x40, 0x8f, 0xb7, 0xb7, 0x92,
        0x47, 0x47, 0x91, 0xb4, 0xc3, 0x91, 0x25, 0x16, 0x65, 0xab, 0xe8, 0xc4, 0x3f, 0x23,
        0x6f, 0x93, 0xe1, 0xa3, 0x1d, 0x01, 0x50, 0xa5, 0xff, 0xdd, 0x3b, 0x10, 0x5e, 0x82,
        0xe6, 0xa6, 0x1b, 0x00, 0x4c, 0xa4, 0xff, 0xe2, 0x3a, 0x0d, 0x5a, 0x7e};

    Image im;
    im.w = 12;
    im.h = 8;
    im.cw = 6;
    im.ch = 4;
    im.y.resize(12u * 8u);
    im.cr.resize(6u * 4u);
    im.cb.resize(6u * 4u);
    im.a.assign(kAlpha, kAlpha + 96);

    std::vector<uint8_t> bgra(12u * 8u * 4u);
    for (size_t i = 0; i < 96; ++i) {
        bgra[i * 4 + 0] = 100;
        bgra[i * 4 + 1] = 100;
        bgra[i * 4 + 2] = 100;
        bgra[i * 4 + 3] = kAlpha[i];
    }

    bink2::normalize_bgra_to_rad(
        bgra.data(),
        12,
        8,
        12u * 4u,
        im.y.data(),
        im.cr.data(),
        im.cb.data(),
        12,
        6);

    bink2::Bink1EncoderOptions eo;
    eo.encode_alpha = true;
    auto enc = bink2::Bink1Encoder::create(eo, im.w, im.h);
    CHECK(enc.has_value());

    const auto packet = enc->encode_frame(im.view(), keyed_quality_params(1.0));
    CHECK(packet.has_value());

    CHECK_EQ(packet->size(), 240u);
    CHECK_EQ(fnv1a(*packet), 0x692706b614a1c9f9ull);
}

BINK2_TEST(bink1_encoder_legacy_markers_varying_odd_roundtrip) {
    Image base = make_lcg_image(33, 25, 12345, false);
    // The old-format color bundles cannot represent value 0 (it decodes as 1).
    auto avoid_zero = [](std::vector<uint8_t>& v) {
        for (uint8_t& x : v) {
            if (x == 0) {
                x = 1;
            }
        }
    };

    avoid_zero(base.y);
    avoid_zero(base.cr);
    avoid_zero(base.cb);
    base.a.resize(33u * 25u);
    for (uint32_t y = 0; y < 25; ++y) {
        for (uint32_t x = 0; x < 33; ++x) {
            base.a[y * 33u + x] = static_cast<uint8_t>(1u + ((x * 3u + y * 5u) % 254u));
        }
    }

    for (uint32_t m :
         {bink2::marker::kBink1f,
          bink2::marker::kBink1g,
          bink2::marker::kBink1h,
          bink2::marker::kBink1i,
          bink2::marker::kBink1k}) {
        bink2::Bink1EncoderOptions eo;
        eo.marker = m;
        eo.encode_alpha = true;
        auto enc = bink2::Bink1Encoder::create(eo, base.w, base.h);
        CHECK(enc.has_value());

        bink2::Bink1FrameParams fp{};
        fp.keyframe = true;
        fp.target_bytes = 1u << 20;
        const auto packet = enc->encode_frame(base.view(), fp);
        CHECK(packet.has_value());

        bink2::ContainerFrame cf;
        cf.keyframe = true;
        cf.video_packet = *packet;
        const auto file = bink2::build_bink_container(
            container_options_for_marker(m, base.w, base.h, true),
            std::span(&cf, 1));
        CHECK(file.has_value());

        bink2::OpenOptions oo;
        oo.open_flags = bink2::OpenFlags::Alpha;
        auto dec = bink2::BinkDecoder::open_from_memory(*file, oo);
        CHECK(dec.has_value());
        CHECK((*dec)->do_frame().has_value());

        const auto& planes = (*dec)->active_frame_planes();
        const bool flipped = bink2::is_binkv1_flipped_rb_chroma(m);
        const std::vector<uint8_t>& exp_cr = flipped ? base.cb : base.cr;
        const std::vector<uint8_t>& exp_cb = flipped ? base.cr : base.cb;
        auto expect = [&](const std::vector<uint8_t>& src,
                          uint32_t pw,
                          uint32_t ph,
                          const bink2::Plane& dst) {
            for (uint32_t y = 0; y < ph; ++y) {
                for (uint32_t x = 0; x < pw; ++x) {
                    CHECK_EQ(
                        static_cast<int>(dst.row(y)[x]),
                        static_cast<int>(src[static_cast<size_t>(y) * pw + x]));
                }
            }
        };

        expect(base.y, base.w, base.h, planes.y);
        expect(exp_cr, base.cw, base.ch, planes.cr);
        expect(exp_cb, base.cw, base.ch, planes.cb);
        expect(base.a, base.w, base.h, planes.alpha);
    }
}

BINK2_TEST(bink1_encoder_rejects_bad_inputs) {
    auto enc = bink2::Bink1Encoder::create({}, 16, 16);
    CHECK(enc.has_value());
    Image im = make_image(16, 16, false, 1, false);
    auto view = im.view();
    view.cr.stride = 1;
    const auto packet = enc->encode_frame(view);
    CHECK(!packet.has_value());

    auto bad_dims = bink2::Bink1Encoder::create({}, 0, 16);
    CHECK(!bad_dims.has_value());
}
