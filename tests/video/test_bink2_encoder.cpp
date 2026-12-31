#include "support/test_harness.hpp"
#include "bink2/container/container_writer.hpp"
#include "bink2/video/decoder.hpp"
#include "bink2/encoder/encoder.hpp"
#include "bink2/encoder/rate_control.hpp"
#include "bink2/container/sequence_encoder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <vector>

namespace {

struct B2Image {
    uint32_t w{0};
    uint32_t h{0};
    std::vector<uint8_t> y, cr, cb, a, hd;

    bink2::VideoFrameView view() const {
        bink2::VideoFrameView v;

        v.y = {y.data(), w, h, w};
        v.cr = {cr.data(), (w + 1u) >> 1, (h + 1u) >> 1, (w + 1u) >> 1};
        v.cb = {cb.data(), (w + 1u) >> 1, (h + 1u) >> 1, (w + 1u) >> 1};

        if (!a.empty()) {
            v.alpha = {a.data(), w, h, w};
        }
        if (!hd.empty()) {
            v.hdr = {hd.data(), w, h, w};
        }

        return v;
    }
};

B2Image constant_image(
    uint32_t w,
    uint32_t h,
    uint8_t yv,
    uint8_t crv,
    uint8_t cbv,
    bool alpha,
    uint8_t av) {
    B2Image im;
    im.w = w;
    im.h = h;
    im.y.assign(static_cast<size_t>(w) * h, yv);

    const uint32_t cw = (w + 1u) >> 1;
    const uint32_t ch = (h + 1u) >> 1;
    im.cr.assign(static_cast<size_t>(cw) * ch, crv);
    im.cb.assign(static_cast<size_t>(cw) * ch, cbv);

    if (alpha) {
        im.a.assign(static_cast<size_t>(w) * h, av);
    }

    return im;
}

bink2::ContainerOptions container_options(uint32_t w, uint32_t h, bool alpha) {
    bink2::ContainerOptions o;
    o.marker = bink2::marker::kBink27n;
    o.width = w;
    o.height = h;
    o.frame_rate = 15;
    o.frame_rate_div = 1;
    o.flags = 0x00040010u;

    if (alpha) {
        o.flags |= static_cast<uint32_t>(bink2::OpenFlags::Alpha);
    }
    o.extended_header = {0, 0, 0, 0};

    return o;
}

}  // namespace

BINK2_TEST(bink2_encoder_constant_frame_matches_reference_packet) {
    const auto im = constant_image(64, 64, 128, 128, 128, false, 0);
    auto enc = bink2::Bink2Encoder::create({}, 64, 64);
    CHECK(enc.has_value());
    const auto packet = enc->encode_frame(im.view());
    CHECK(packet.has_value());

    // Exact RAD encoder slice for a 64x64 constant gray frame (flags + header + slice).
    static constexpr uint8_t kExpected[] = {
        0x00,
        0xe0,
        0x06,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0xb0,
        0x0e,
        0x00,
        0x30,
        0x0c,
        0xab,
        0xd5,
        0x0a,
    };
    CHECK_EQ(packet->size(), sizeof(kExpected));
    CHECK(std::equal(packet->begin(), packet->end(), std::begin(kExpected)));

    // Exact RAD extended header for the same constant frame (probe3/c64.BK2).
    static constexpr uint8_t kExpectedExt[] = {
        0x00, 0x0c, 0xea, 0x87, 0x00, 0x02, 0x03, 0x05, 0x01, 0x00, 0x01, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x43, 0x4d, 0x58,
    };
    const auto ext = enc->build_extended_header();
    CHECK_EQ(ext.size(), sizeof(kExpectedExt));
    CHECK(std::equal(ext.begin(), ext.end(), std::begin(kExpectedExt)));

    bink2::ContainerFrame cf;
    cf.keyframe = true;
    cf.video_packet = *packet;
    const auto file =
        bink2::build_bink_container(container_options(64, 64, false), std::span(&cf, 1));
    CHECK(file.has_value());

    auto dec = bink2::BinkDecoder::open_from_memory(*file);
    CHECK(dec.has_value());
    CHECK((*dec)->do_frame().has_value());
    const auto& planes = (*dec)->active_frame_planes();
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            CHECK_EQ(planes.y.row(y)[x], uint8_t{128});
        }
    }
}

BINK2_TEST(bink2_encoder_roundtrips_constant_alpha_and_slices) {
    const auto im = constant_image(128, 128, 100, 90, 80, true, 0xA5);
    bink2::Bink2EncoderOptions eo;
    eo.encode_alpha = true;
    eo.slice_count = 2;
    auto enc = bink2::Bink2Encoder::create(eo, 128, 128);
    CHECK(enc.has_value());
    const auto packet = enc->encode_frame(im.view());
    CHECK(packet.has_value());

    bink2::ContainerFrame cf;
    cf.keyframe = true;
    cf.video_packet = *packet;
    auto copts = container_options(128, 128, true);
    const auto file = bink2::build_bink_container(copts, std::span(&cf, 1));
    CHECK(file.has_value());

    bink2::OpenOptions oo;
    oo.open_flags = bink2::OpenFlags::Alpha;
    auto dec = bink2::BinkDecoder::open_from_memory(*file, oo);
    CHECK(dec.has_value());
    CHECK_EQ((*dec)->slices().slice_count, 2u);
    CHECK((*dec)->do_frame().has_value());
    const auto& planes = (*dec)->active_frame_planes();
    for (uint32_t y = 0; y < 128; ++y) {
        for (uint32_t x = 0; x < 128; ++x) {
            CHECK_EQ(planes.y.row(y)[x], uint8_t{100});
            CHECK_EQ(planes.alpha.row(y)[x], uint8_t{0xA5});
        }
    }
}

BINK2_TEST(bink2_encoder_slice_count_clamping_and_slices) {
    // RAD clamps requested slice counts by height: 64 -> 1 slice, 128 -> 2.
    auto im = constant_image(64, 64, 100, 128, 128, false, 0);
    bink2::Bink2EncoderOptions eo;
    eo.slice_count = 4;
    auto enc = bink2::Bink2Encoder::create(eo, 64, 64);
    CHECK(enc.has_value());
    const auto packet = enc->encode_frame(im.view());
    CHECK(packet.has_value());
    CHECK(packet->size() >= 16u);

    auto im128 = constant_image(128, 128, 100, 128, 128, false, 0);
    auto enc128 = bink2::Bink2Encoder::create(eo, 128, 128);
    CHECK(enc128.has_value());
    const auto packet128 = enc128->encode_frame(im128.view());
    CHECK(packet128.has_value());

    bink2::ContainerFrame cf;
    cf.keyframe = true;
    cf.video_packet = *packet128;
    auto copts = container_options(128, 128, false);
    const auto file = bink2::build_bink_container(copts, std::span(&cf, 1));
    CHECK(file.has_value());

    auto dec = bink2::BinkDecoder::open_from_memory(*file);
    CHECK(dec.has_value());
    CHECK_EQ((*dec)->slices().slice_count, 2u);
    CHECK((*dec)->do_frame().has_value());
}

BINK2_TEST(bink2_encoder_nonconstant_alpha_roundtrip_and_metadata) {
    B2Image im;
    im.w = 64;
    im.h = 72;
    im.y.resize(64 * 72);
    im.a.resize(64 * 72);
    im.cr.assign(32 * 36, 128);
    im.cb.assign(32 * 36, 128);
    for (uint32_t y = 0; y < 72; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            im.y[y * 64 + x] = static_cast<uint8_t>(30 + 3 * x + y);
            im.a[y * 64 + x] = static_cast<uint8_t>((x * 4 + (y & 15)) & 0xFF);
        }
    }

    bink2::Bink2EncoderOptions eo;
    eo.quality_override = 0.5;
    eo.encode_alpha = true;
    auto enc = bink2::Bink2Encoder::create(eo, 64, 72);
    CHECK(enc.has_value());
    const auto packet = enc->encode_frame(im.view());
    CHECK(packet.has_value());
    CHECK_EQ(enc->last_meta_codes().size(), size_t{4});  // Y, Cr, Cb, A
    CHECK(((*packet)[2] & 0x08u) == 0);                  // constA flag clear

    bink2::ContainerFrame cf;
    cf.keyframe = true;
    cf.video_packet = *packet;
    auto copts = container_options(64, 72, true);
    copts.flags |= 0x00100000u;
    const auto file = bink2::build_bink_container(copts, std::span(&cf, 1));
    CHECK(file.has_value());

    bink2::OpenOptions oo;
    oo.open_flags = bink2::OpenFlags::Alpha;
    auto dec = bink2::BinkDecoder::open_from_memory(*file, oo);
    CHECK(dec.has_value());
    CHECK((*dec)->do_frame().has_value());
    const auto& planes = (*dec)->active_frame_planes();

    uint64_t sum_a = 0;
    for (uint32_t y = 0; y < 72; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            sum_a += static_cast<uint64_t>(std::abs(
                static_cast<int>(planes.alpha.row(y)[x]) - static_cast<int>(im.a[y * 64 + x])));
        }
    }
    CHECK(sum_a / (64u * 72u) < 4u);
}

BINK2_TEST(bink2_encoder_rate_control_modes) {
    B2Image im;
    im.w = 64;
    im.h = 64;
    im.y.resize(64 * 64);
    im.cr.assign(32 * 32, 128);
    im.cb.assign(32 * 32, 128);
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            im.y[y * 64 + x] = static_cast<uint8_t>((x * 37 + y * 91 + ((x ^ y) * 13)) & 0xFF);
        }
    }

    bink2::Bink2EncoderOptions eo;
    eo.data_rate = 5000;
    auto enc = bink2::Bink2Encoder::create(eo, 64, 64);
    CHECK(enc.has_value());
    const auto p5000 = enc->encode_frame(im.view());
    CHECK(p5000.has_value());

    eo.data_rate = 15000;
    auto enc2 = bink2::Bink2Encoder::create(eo, 64, 64);
    CHECK(enc2.has_value());
    const auto p15000 = enc2->encode_frame(im.view());
    CHECK(p15000.has_value());
    CHECK(p5000->size() > 8u);
    CHECK(p15000->size() > 8u);

    bink2::ContainerFrame cf;
    cf.keyframe = true;
    cf.video_packet = *p5000;
    const auto file =
        bink2::build_bink_container(container_options(64, 64, false), std::span(&cf, 1));
    CHECK(file.has_value());

    auto dec = bink2::BinkDecoder::open_from_memory(*file);
    CHECK(dec.has_value());
    CHECK((*dec)->do_frame().has_value());
}

BINK2_TEST(bink2_encoder_dct_ac_roundtrip) {
    B2Image im;
    im.w = 64;
    im.h = 64;
    im.y.resize(64 * 64);
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            im.y[y * 64 + x] = static_cast<uint8_t>(static_cast<int>(40.0 + 2.4 * x + 1.1 * y));
        }
    }
    im.cr.resize(32 * 32);
    im.cb.resize(32 * 32);
    for (uint32_t y = 0; y < 32; ++y) {
        for (uint32_t x = 0; x < 32; ++x) {
            im.cr[y * 32 + x] =
                static_cast<uint8_t>(128 + 2 * static_cast<int>(x) - static_cast<int>(y));
            im.cb[y * 32 + x] =
                static_cast<uint8_t>(128 - static_cast<int>(x) + 2 * static_cast<int>(y));
        }
    }

    auto enc = bink2::Bink2Encoder::create({}, 64, 64);
    CHECK(enc.has_value());
    const auto packet = enc->encode_frame(im.view());
    CHECK(packet.has_value());

    bink2::ContainerFrame cf;
    cf.keyframe = true;
    cf.video_packet = *packet;
    const auto file =
        bink2::build_bink_container(container_options(64, 64, false), std::span(&cf, 1));
    CHECK(file.has_value());

    auto dec = bink2::BinkDecoder::open_from_memory(*file);
    CHECK(dec.has_value());
    CHECK((*dec)->do_frame().has_value());
    const auto& planes = (*dec)->active_frame_planes();

    uint64_t sum_y = 0;
    for (uint32_t y = 0; y < 64; ++y) {
        const uint8_t* row = planes.y.row(y);
        for (uint32_t x = 0; x < 64; ++x) {
            const int target = static_cast<int>(40.0 + 2.4 * x + 1.1 * y);
            sum_y += static_cast<uint64_t>(std::abs(static_cast<int>(row[x]) - target));
        }
    }
    CHECK(sum_y / (64u * 64u) < 4u);
}

BINK2_TEST(bink2_encoder_odd_and_partial_dimensions) {
    for (const auto& [w, h] : {std::pair{17u, 13u}, std::pair{33u, 47u}, std::pair{64u, 48u}}) {
        auto im = constant_image(w, h, 110, 120, 130, false, 0);
        auto enc = bink2::Bink2Encoder::create({}, w, h);
        CHECK(enc.has_value());
        const auto packet = enc->encode_frame(im.view());
        CHECK(packet.has_value());

        bink2::ContainerFrame cf;
        cf.keyframe = true;
        cf.video_packet = *packet;
        auto copts = container_options(w, h, false);
        const auto file = bink2::build_bink_container(copts, std::span(&cf, 1));
        CHECK(file.has_value());

        auto dec = bink2::BinkDecoder::open_from_memory(*file);
        CHECK(dec.has_value());
        CHECK((*dec)->do_frame().has_value());
        const auto& planes = (*dec)->active_frame_planes();
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                CHECK_EQ(planes.y.row(y)[x], uint8_t{110});
            }
        }
    }
}

namespace {

B2Image image_from_planes(
    const bink2::FramePlaneSet& ps,
    uint32_t w,
    uint32_t h,
    bool alpha,
    bool hdr) {
    B2Image im;
    im.w = w;
    im.h = h;
    im.y.resize(static_cast<size_t>(w) * h);
    for (uint32_t y = 0; y < h; ++y) {
        std::copy_n(ps.y.row(y), w, im.y.data() + y * w);
    }

    const uint32_t cw = (w + 1u) >> 1;
    const uint32_t ch = (h + 1u) >> 1;
    im.cr.resize(static_cast<size_t>(cw) * ch);
    im.cb.resize(static_cast<size_t>(cw) * ch);
    for (uint32_t y = 0; y < ch; ++y) {
        std::copy_n(ps.cr.row(y), cw, im.cr.data() + y * cw);
        std::copy_n(ps.cb.row(y), cw, im.cb.data() + y * cw);
    }

    if (alpha && ps.alpha.buffer) {
        im.a.resize(static_cast<size_t>(w) * h);
        for (uint32_t y = 0; y < h; ++y) {
            std::copy_n(ps.alpha.row(y), w, im.a.data() + y * w);
        }
    }
    if (hdr && ps.hdr.buffer) {
        im.hd.resize(static_cast<size_t>(w) * h);
        for (uint32_t y = 0; y < h; ++y) {
            std::copy_n(ps.hdr.row(y), w, im.hd.data() + y * w);
        }
    }

    return im;
}

double mae_planes(const B2Image& a, const B2Image& b) {
    uint64_t sum = 0;
    for (size_t i = 0; i < a.y.size(); ++i) {
        sum += static_cast<uint64_t>(std::abs(static_cast<int>(a.y[i]) - static_cast<int>(b.y[i])));
    }

    return static_cast<double>(sum) / static_cast<double>(a.y.size());
}

B2Image moving_frame(uint32_t w, uint32_t h, int frame) {
    B2Image im;
    im.w = w;
    im.h = h;
    im.y.resize(static_cast<size_t>(w) * h);

    const uint32_t cw = (w + 1u) >> 1;
    const uint32_t ch = (h + 1u) >> 1;
    im.cr.resize(static_cast<size_t>(cw) * ch);
    im.cb.resize(static_cast<size_t>(cw) * ch);

    auto coarse = [](int cx, int cy) -> int {
        uint64_t z = static_cast<uint64_t>(cx + 40) * 0x9E3779B97F4A7C15ull
            ^ static_cast<uint64_t>(cy + 40) * 0xBF58476D1CE4E5B9ull;
        z ^= z >> 30;
        z *= 0xBF58476D1CE4E5B9ull;
        z ^= z >> 27;
        z *= 0x94D049BB133111EBull;
        z ^= z >> 31;

        return static_cast<int>(z & 255u);
    };
    auto field = [&](int fx, int fy) -> int {
        const int cx = fx >> 4;
        const int cy = fy >> 4;
        const int tx = fx & 15;
        const int ty = fy & 15;
        const int a = coarse(cx, cy);
        const int b = coarse(cx + 1, cy);
        const int c = coarse(cx, cy + 1);
        const int d = coarse(cx + 1, cy + 1);

        const int top = a * (16 - tx) + b * tx;
        const int bot = c * (16 - tx) + d * tx;

        return (top * (16 - ty) + bot * ty) >> 8;
    };

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            im.y[y * w + x] = static_cast<uint8_t>(std::clamp(
                field(static_cast<int>(x) + frame * 2, static_cast<int>(y) + frame),
                0,
                255));
        }
    }
    for (uint32_t y = 0; y < ch; ++y) {
        for (uint32_t x = 0; x < cw; ++x) {
            im.cr[y * cw + x] = static_cast<uint8_t>(std::clamp(
                field(static_cast<int>(x) + frame, static_cast<int>(y) + frame) / 2 + 64,
                0,
                255));
            im.cb[y * cw + x] = static_cast<uint8_t>(std::clamp(
                192 - field(static_cast<int>(x) + frame, static_cast<int>(y) + frame) / 2,
                0,
                255));
        }
    }

    return im;
}
}  // namespace

BINK2_TEST(bink2_encoder_inter_all_skip_matches_rad_layout) {
    // Encode a keyframe, decode it, then feed the decoded frame back as an
    // inter frame with an identical source. RAD emits a 12-byte all-skip
    // packet whose slice payload is the canonical 10 skip bits.
    B2Image src;
    src.w = 64;
    src.h = 64;
    src.y.resize(64 * 64);
    src.cr.assign(32 * 32, 0);
    src.cb.assign(32 * 32, 0);
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            src.y[y * 64 + x] = static_cast<uint8_t>(48 + x * 2 + y * 3 + ((x ^ y) & 7));
        }
    }
    for (uint32_t y = 0; y < 32; ++y) {
        for (uint32_t x = 0; x < 32; ++x) {
            src.cr[y * 32 + x] = static_cast<uint8_t>(128 + x);
            src.cb[y * 32 + x] = static_cast<uint8_t>(128 - y);
        }
    }

    bink2::Bink2EncoderOptions eo;
    eo.quality_override = 0.5;
    auto enc = bink2::Bink2Encoder::create(eo, 64, 64);
    CHECK(enc.has_value());
    const auto p0 = enc->encode_frame(src.view());
    CHECK(p0.has_value());
    CHECK(enc->last_frame_keyframe());

    bink2::ContainerFrame cf0;
    cf0.keyframe = true;
    cf0.video_packet = *p0;
    const auto file0 =
        bink2::build_bink_container(container_options(64, 64, false), std::span(&cf0, 1));
    CHECK(file0.has_value());

    auto dec0 = bink2::BinkDecoder::open_from_memory(*file0);
    CHECK(dec0.has_value());
    CHECK((*dec0)->do_frame().has_value());
    const B2Image ref = image_from_planes((*dec0)->active_frame_planes(), 64, 64, false, false);

    bink2::Bink2FrameParams fp;
    fp.keyframe = false;
    const auto p1 = enc->encode_frame(ref.view(), fp);
    CHECK(p1.has_value());
    CHECK(!enc->last_frame_keyframe());
    CHECK_EQ(p1->size(), size_t{12});

    static constexpr uint8_t kSkipPacket[] = {
        0x00,
        0xe0,
        0x06,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x10,
        0x02,
        0x00,
        0x00,
    };
    CHECK(std::equal(p1->begin(), p1->end(), std::begin(kSkipPacket)));

    bink2::ContainerFrame cf1;
    cf1.keyframe = false;
    cf1.video_packet = *p1;
    std::array<bink2::ContainerFrame, 2> frames{cf0, cf1};
    const auto file2 = bink2::build_bink_container(container_options(64, 64, false), frames);
    CHECK(file2.has_value());

    auto dec2 = bink2::BinkDecoder::open_from_memory(*file2);
    CHECK(dec2.has_value());
    CHECK((*dec2)->goto_frame(2, bink2::GotoFlags::Accurate).has_value());
    CHECK((*dec2)->do_frame().has_value());
    const auto& pl = (*dec2)->active_frame_planes();
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            CHECK_EQ(pl.y.row(y)[x], ref.y[y * 64 + x]);
        }
    }
}

BINK2_TEST(bink2_encoder_inter_motion_residual_and_multislice_roundtrip) {
    // 128x128 uses two slices by default (RAD clamps requested=4 to 2).
    bink2::Bink2EncoderOptions eo;
    eo.slice_count = 2;
    eo.quality_override = 0.5;
    auto enc = bink2::Bink2Encoder::create(eo, 128, 128);
    CHECK(enc.has_value());

    std::vector<bink2::ContainerFrame> frames;
    std::vector<B2Image> sources;
    for (int i = 0; i < 3; ++i) {
        B2Image im = moving_frame(128, 128, i);
        sources.push_back(im);

        bink2::Bink2FrameParams fp;
        fp.keyframe = (i == 0);
        const auto pkt = enc->encode_frame(im.view(), fp);
        CHECK(pkt.has_value());
        CHECK_EQ(enc->last_frame_keyframe(), i == 0);
        CHECK_EQ(enc->last_meta_codes().size(), size_t{6});

        bink2::ContainerFrame cf;
        cf.keyframe = enc->last_frame_keyframe();
        cf.video_packet = *pkt;
        frames.push_back(std::move(cf));
    }

    auto copts = container_options(128, 128, false);
    const auto file = bink2::build_bink_container(copts, frames);
    CHECK(file.has_value());

    auto dec = bink2::BinkDecoder::open_from_memory(*file);
    CHECK(dec.has_value());
    const auto slices = (*dec)->slices();
    CHECK_EQ(slices.slice_count, 2u);
    for (int i = 0; i < 3; ++i) {
        CHECK((*dec)
                  ->goto_frame(static_cast<uint32_t>(i + 1), bink2::GotoFlags::Accurate)
                  .has_value());
        CHECK((*dec)->do_frame().has_value());
        const B2Image got =
            image_from_planes((*dec)->active_frame_planes(), 128, 128, false, false);
        CHECK(mae_planes(got, sources[i]) < 8.0);
    }

    // Partial-height inter frame must also roundtrip.
    bink2::Bink2EncoderOptions eo2;
    eo2.quality_override = 0.5;
    auto enc2 = bink2::Bink2Encoder::create(eo2, 64, 48);
    CHECK(enc2.has_value());

    std::vector<bink2::ContainerFrame> f2;
    for (int i = 0; i < 2; ++i) {
        B2Image im = moving_frame(64, 48, i);

        bink2::Bink2FrameParams fp;
        fp.keyframe = (i == 0);
        const auto pkt = enc2->encode_frame(im.view(), fp);
        CHECK(pkt.has_value());

        bink2::ContainerFrame cf;
        cf.keyframe = enc2->last_frame_keyframe();
        cf.video_packet = *pkt;
        f2.push_back(std::move(cf));
    }

    const auto file2 = bink2::build_bink_container(container_options(64, 48, false), f2);
    CHECK(file2.has_value());

    auto dec2 = bink2::BinkDecoder::open_from_memory(*file2);
    CHECK(dec2.has_value());
    CHECK((*dec2)->goto_frame(2, bink2::GotoFlags::Accurate).has_value());
    CHECK((*dec2)->do_frame().has_value());
    const B2Image got2 = image_from_planes((*dec2)->active_frame_planes(), 64, 48, false, false);
    CHECK(mae_planes(got2, moving_frame(64, 48, 1)) < 10.0);
}

BINK2_TEST(bink2_encoder_inter_alpha_constant_fill_and_varying_roundtrip) {
    auto make = [](int frame) {
        B2Image im = moving_frame(64, 64, frame);
        im.a.resize(64 * 64);
        for (uint32_t y = 0; y < 64; ++y) {
            for (uint32_t x = 0; x < 64; ++x) {
                uint8_t v = 0;
                if (frame == 0) {
                    v = 77;
                } else if (frame == 1) {
                    v = 200;
                } else {
                    v = (((x / 8 + y / 8) & 1) ? 250 : 5);
                }
                im.a[y * 64 + x] = v;
            }
        }

        return im;
    };

    bink2::Bink2EncoderOptions eo;
    eo.encode_alpha = true;
    eo.quality_override = 0.5;
    auto enc = bink2::Bink2Encoder::create(eo, 64, 64);
    CHECK(enc.has_value());

    std::vector<bink2::ContainerFrame> frames;
    std::vector<B2Image> sources;
    for (int i = 0; i < 3; ++i) {
        B2Image im = make(i);
        sources.push_back(im);

        bink2::Bink2FrameParams fp;
        fp.keyframe = (i == 0);
        const auto pkt = enc->encode_frame(im.view(), fp);
        CHECK(pkt.has_value());
        CHECK_EQ(enc->last_meta_codes().size(), size_t{4});
        CHECK_EQ(enc->last_frame_constant_alpha(), i < 2);

        bink2::ContainerFrame cf;
        cf.keyframe = enc->last_frame_keyframe();
        cf.video_packet = *pkt;
        frames.push_back(std::move(cf));
    }

    const auto ext = enc->build_extended_header();
    CHECK_EQ(ext.size(), size_t{28});  // trailer + version + 4*2 u16 metadata + ACMX
    static constexpr uint8_t kAlphaExtPrefix[] = {
        0x00,
        0x0c,
        0xea,
        0x87,
        0x00,
        0x02,
        0x04,
        0x05,
    };
    CHECK(std::equal(std::begin(kAlphaExtPrefix), std::end(kAlphaExtPrefix), ext.begin()));
    CHECK_EQ(ext[ext.size() - 4], uint8_t{'A'});
    CHECK_EQ(ext[ext.size() - 1], uint8_t{'X'});

    auto copts = container_options(64, 64, true);
    const auto file = bink2::build_bink_container(copts, frames);
    CHECK(file.has_value());

    bink2::OpenOptions oo;
    oo.open_flags = bink2::OpenFlags::Alpha;
    auto dec = bink2::BinkDecoder::open_from_memory(*file, oo);
    CHECK(dec.has_value());
    for (int i = 0; i < 3; ++i) {
        CHECK((*dec)
                  ->goto_frame(static_cast<uint32_t>(i + 1), bink2::GotoFlags::Accurate)
                  .has_value());
        CHECK((*dec)->do_frame().has_value());
        const B2Image got = image_from_planes((*dec)->active_frame_planes(), 64, 64, true, false);
        CHECK_EQ(got.a.size(), size_t{64 * 64});
        if (i < 2) {
            const uint8_t fill = i == 0 ? 77 : 200;
            for (uint8_t v : got.a) {
                CHECK_EQ(v, fill);
            }
        } else {
            uint64_t sum = 0;
            for (size_t k = 0; k < got.a.size(); ++k) {
                sum += static_cast<uint64_t>(
                    std::abs(static_cast<int>(got.a[k]) - static_cast<int>(sources[i].a[k])));
            }
            CHECK(sum / got.a.size() < 4u);
        }
    }
}

BINK2_TEST(bink2_encoder_hdr_metadata_pq_and_roundtrip) {
    struct Expect {
        uint32_t nits;
        std::array<int16_t, 6> md;
    };

    static constexpr Expect kExpect[] = {
        {80u, {7960, 22018, 19003, -12553, -6971, 80}},
        {100u, {8324, 22487, 19485, -12832, -7177, 100}},
        {1000u, {12318, 26134, 23559, -15056, -9034, 1000}},
        {10000u, {16384, 26851, 24873, -15550, -9828, 10000}},
    };
    for (const auto& e : kExpect) {
        bink2::Bink2EncoderOptions eo;
        eo.encode_hdr = true;
        eo.hdr_nits = e.nits;
        auto enc = bink2::Bink2Encoder::create(eo, 64, 64);
        CHECK(enc.has_value());
        CHECK(enc->last_hdr_metadata() == e.md);
    }

    // Encode HDR (Y/Cr/Cb/H) with RAD's Nits=1000 metadata and check the
    // extended-header layout against RAD's EXR probe bytes.
    B2Image im = moving_frame(64, 64, 0);
    im.hd.resize(64 * 64);
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            im.hd[y * 64 + x] = static_cast<uint8_t>((x * 2 + y * 3) & 255);
        }
    }

    bink2::Bink2EncoderOptions eo;
    eo.encode_hdr = true;
    eo.hdr_nits = 1000;
    eo.quality_override = 0.5;
    auto enc = bink2::Bink2Encoder::create(eo, 64, 64);
    CHECK(enc.has_value());
    const auto pkt = enc->encode_frame(im.view());
    CHECK(pkt.has_value());
    CHECK_EQ(enc->last_meta_codes().size(), size_t{4});

    const auto ext = enc->build_extended_header();
    CHECK_EQ(ext.size(), size_t{40});
    static constexpr uint8_t kHdrPrefix[] = {
        0x1e, 0x30, 0x16, 0x66, 0x07, 0x5c, 0x30, 0xc5, 0xb6, 0xdc,
        0xe8, 0x03, 0x00, 0x0c, 0xea, 0x87, 0x00, 0x02, 0x04, 0x05,
    };
    CHECK(std::equal(std::begin(kHdrPrefix), std::end(kHdrPrefix), ext.begin()));
    CHECK_EQ(ext[ext.size() - 4], uint8_t{'A'});
    CHECK_EQ(ext[ext.size() - 3], uint8_t{'C'});
    CHECK_EQ(ext[ext.size() - 2], uint8_t{'M'});
    CHECK_EQ(ext[ext.size() - 1], uint8_t{'X'});

    auto copts = container_options(64, 64, false);
    copts.flags |= 0x00000004u;
    copts.extended_header = ext;
    bink2::ContainerFrame cf;
    cf.keyframe = true;
    cf.video_packet = *pkt;
    const auto file = bink2::build_bink_container(copts, std::span(&cf, 1));
    CHECK(file.has_value());

    bink2::OpenOptions oo;
    oo.open_flags = bink2::OpenFlags::Hdr;
    auto dec = bink2::BinkDecoder::open_from_memory(*file, oo);
    CHECK(dec.has_value());
    CHECK((*dec)->do_frame().has_value());
    const B2Image got = image_from_planes((*dec)->active_frame_planes(), 64, 64, false, true);
    CHECK_EQ(got.hd.size(), size_t{64 * 64});

    uint64_t sum = 0;
    for (size_t k = 0; k < got.hd.size(); ++k) {
        sum += static_cast<uint64_t>(
            std::abs(static_cast<int>(got.hd[k]) - static_cast<int>(im.hd[k])));
    }
    CHECK(sum / got.hd.size() < 8u);

    // Exact RAD extended header for a constant HDR black 64x64 frame
    // (probe x_hdr_black.bk2): all four plane metadata codes are 1.
    {
        B2Image black;
        black.w = 64;
        black.h = 64;
        black.y.assign(64 * 64, 0);
        black.cr.assign(32 * 32, 147);
        black.cb.assign(32 * 32, 98);
        black.hd.assign(64 * 64, 0);

        bink2::Bink2EncoderOptions beo;
        beo.encode_hdr = true;
        beo.hdr_nits = 1000;
        beo.quality_override = 0.5;
        auto benc = bink2::Bink2Encoder::create(beo, 64, 64);
        CHECK(benc.has_value());
        CHECK(benc->encode_frame(black.view()).has_value());

        static constexpr uint8_t kBlackHdrExt[] = {
            0x1e, 0x30, 0x16, 0x66, 0x07, 0x5c, 0x30, 0xc5, 0xb6, 0xdc, 0xe8, 0x03, 0x00, 0x0c,
            0xea, 0x87, 0x00, 0x02, 0x04, 0x05, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x43, 0x4d, 0x58,
        };
        const auto bext = benc->build_extended_header();
        CHECK_EQ(bext.size(), sizeof(kBlackHdrExt));
        CHECK(std::equal(bext.begin(), bext.end(), std::begin(kBlackHdrExt)));
    }

    // HDR + alpha extended header carries P=5 metadata and the 12-byte HDR
    // colorspace block (44 bytes total for one slice).
    B2Image im2 = im;
    im2.a.assign(64 * 64, 180);

    bink2::Bink2EncoderOptions eo2;
    eo2.encode_hdr = true;
    eo2.encode_alpha = true;
    eo2.hdr_nits = 1000;
    eo2.quality_override = 0.5;
    auto enc2 = bink2::Bink2Encoder::create(eo2, 64, 64);
    CHECK(enc2.has_value());
    const auto pkt2 = enc2->encode_frame(im2.view());
    CHECK(pkt2.has_value());
    CHECK_EQ(enc2->last_meta_codes().size(), size_t{5});

    const auto ext2 = enc2->build_extended_header();
    CHECK_EQ(ext2.size(), size_t{44});
    CHECK_EQ(ext2[18], uint8_t{5});  // P = 5 (Y, Cr, Cb, A, H)
    // Metadata starts at byte 20; alpha is the fourth plane -> byte 26.
    CHECK_EQ(ext2[26], uint8_t{0});  // constant alpha metadata code = 0
    CHECK_EQ(ext2[27], uint8_t{0});
}

BINK2_TEST(bink2_encoder_inter_mo_type_roundtrip) {
    // A frame shifted by exactly 16 pixels from the decoded reference lets
    // motion-only (type 2) SBs win without any residual bits.
    B2Image src;
    src.w = 64;
    src.h = 64;
    src.y.resize(64 * 64);
    src.cr.assign(32 * 32, 0);
    src.cb.assign(32 * 32, 0);
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            src.y[y * 64 + x] = static_cast<uint8_t>(48 + x * 2 + y * 3 + ((x ^ y) & 7));
        }
    }
    for (uint32_t y = 0; y < 32; ++y) {
        for (uint32_t x = 0; x < 32; ++x) {
            src.cr[y * 32 + x] = static_cast<uint8_t>(128 + x);
            src.cb[y * 32 + x] = static_cast<uint8_t>(128 - y);
        }
    }

    bink2::Bink2EncoderOptions eo;
    eo.quality_override = 0.5;
    auto enc = bink2::Bink2Encoder::create(eo, 64, 64);
    CHECK(enc.has_value());
    const auto p0 = enc->encode_frame(src.view());
    CHECK(p0.has_value());

    bink2::ContainerFrame f0;
    f0.keyframe = true;
    f0.video_packet = *p0;
    const auto file0 =
        bink2::build_bink_container(container_options(64, 64, false), std::span(&f0, 1));
    CHECK(file0.has_value());

    auto dec0 = bink2::BinkDecoder::open_from_memory(*file0);
    CHECK(dec0.has_value());
    CHECK((*dec0)->do_frame().has_value());
    const B2Image ref = image_from_planes((*dec0)->active_frame_planes(), 64, 64, false, false);

    B2Image shifted = ref;
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            shifted.y[y * 64 + x] = ref.y[y * 64 + (x + 16 < 64 ? x + 16 : 63)];
        }
    }
    for (uint32_t y = 0; y < 32; ++y) {
        for (uint32_t x = 0; x < 32; ++x) {
            shifted.cr[y * 32 + x] = ref.cr[y * 32 + (x + 8 < 32 ? x + 8 : 31)];
            shifted.cb[y * 32 + x] = ref.cb[y * 32 + (x + 8 < 32 ? x + 8 : 31)];
        }
    }

    bink2::Bink2FrameParams fp;
    fp.keyframe = false;
    const auto p1 = enc->encode_frame(shifted.view(), fp);
    CHECK(p1.has_value());
    CHECK(!enc->last_frame_keyframe());
    CHECK(p1->size() > 8u);
    CHECK(((*p1)[8] & 1u) != 0u);  // first SB uses the 1-bit type-2 (MO) MTF code

    bink2::ContainerFrame f1;
    f1.keyframe = false;
    f1.video_packet = *p1;
    std::array<bink2::ContainerFrame, 2> frames{f0, f1};
    const auto file = bink2::build_bink_container(container_options(64, 64, false), frames);
    CHECK(file.has_value());

    auto dec = bink2::BinkDecoder::open_from_memory(*file);
    CHECK(dec.has_value());
    CHECK((*dec)->goto_frame(2, bink2::GotoFlags::Accurate).has_value());
    CHECK((*dec)->do_frame().has_value());
    const B2Image got = image_from_planes((*dec)->active_frame_planes(), 64, 64, false, false);
    CHECK(mae_planes(got, shifted) < 6.0);
}

namespace {

std::vector<std::vector<uint8_t>> encode_constant_sequence(
    const bink2::Bink2EncoderOptions& eo,
    uint32_t w,
    uint32_t h,
    uint8_t yv,
    uint8_t crv,
    uint8_t cbv,
    int frames) {
    auto im = constant_image(w, h, yv, crv, cbv, false, 0);
    auto enc = bink2::Bink2Encoder::create(eo, w, h);
    if (!enc) {
        ++bink2_test::failures();
        return {};
    }

    std::vector<std::vector<uint8_t>> out;
    for (int i = 0; i < frames; ++i) {
        auto p = enc->encode_frame(im.view());
        if (!p) {
            ++bink2_test::failures();
            return {};
        }
        out.push_back(std::move(*p));
    }

    return out;
}
}  // namespace

BINK2_TEST(bink2_encoder_pass1_constant_sequence_matches_rad) {
    // RAD /DataRateByQuality0.2 on 64x64 Y=126 (Cr=Cb=128), 15 frames:
    // frame0 20 bytes, frame1 16 bytes (chroma_present=0), frames2+ 12-byte
    // skip packets. This is the analysis pass RAD's automatic mode uses.
    bink2::Bink2EncoderOptions eo;
    eo.quality_override = 0.2;
    auto pkts = encode_constant_sequence(eo, 64, 64, 126, 128, 128, 15);

    static constexpr uint8_t kF0[] = {
        0x00, 0xe0, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x7e,
        0x01, 0x00, 0xc3, 0xb0, 0x5a, 0xad, 0x00, 0x00, 0x00, 0x00,
    };
    static constexpr uint8_t kF1[] = {
        0x00,
        0xe0,
        0x06,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x1e,
        0xbf,
        0x00,
        0x00,
        0x5c,
        0x71,
        0x85,
        0x15,
    };
    static constexpr uint8_t kSkip[] = {
        0x00,
        0xe0,
        0x06,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x10,
        0x02,
        0x00,
        0x00,
    };
    CHECK(pkts.size() == 15u);
    CHECK_EQ(pkts[0].size(), sizeof(kF0));
    CHECK(std::equal(pkts[0].begin(), pkts[0].end(), std::begin(kF0)));
    CHECK_EQ(pkts[1].size(), sizeof(kF1));
    CHECK(std::equal(pkts[1].begin(), pkts[1].end(), std::begin(kF1)));
    for (int i = 2; i < 15; ++i) {
        CHECK_EQ(pkts[i].size(), sizeof(kSkip));
        CHECK(std::equal(pkts[i].begin(), pkts[i].end(), std::begin(kSkip)));
    }
}

BINK2_TEST(bink2_sequence_two_pass_audio_matches_rad) {
    // RAD's automatic mode runs a fixed-quality pass, subtracts the audio from
    // the budget and redistributes the rest. Reference packets: 15 frames of
    // constant 64x64 Y=126 with different audio tracks. A nonzero dword 1 is
    // memory RAD leaves uninitialised, so the test supplies it.
    const auto encode = [](const std::vector<uint32_t>& chunks, uint32_t leak) {
        const auto im = constant_image(64, 64, 126, 128, 128, false, 0);
        const std::vector<bink2::VideoFrameView> views(15, im.view());

        bink2::Bink2SequenceOptions so;
        const uint32_t rate = bink2::automatic_data_rate(true, 64, 64, 15, 1, 15, 0);
        so.targets.assign(15, rate / 15u);
        so.peaks.assign(15, 3u * rate / 15u);
        so.video.reserved_header_dword = leak;
        // 4 bytes per frame and track, plus the chunks.
        if (!chunks.empty()) {
            so.analysis_audio_bytes =
                4u * views.size() + std::accumulate(chunks.begin(), chunks.end(), 0u);
        }

        std::vector<std::vector<uint8_t>> packets(15);
        const auto seq =
            bink2::encode_bink2_sequence(so, 64, 64, views.size(), bink2::read_from(views));
        if (!seq || seq->frames.size() != packets.size()) {
            ++bink2_test::failures();
            return packets;
        }
        for (size_t i = 0; i < packets.size(); ++i) {
            packets[i] = seq->frames[i].video_packet;
            if (seq->frames[i].keyframe != (i == 0)) {
                ++bink2_test::failures();
            }
        }

        return packets;
    };

    // /NoSound reference frame 0 + 14 skip frames.
    {
        auto pkts = encode({}, 0u);
        static constexpr uint8_t kF0[] = {
            0x00, 0xe0, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0xfe,
            0x04, 0x00, 0x0c, 0xc3, 0x6a, 0xb5, 0x02, 0x00, 0x00, 0x00,
        };
        static constexpr uint8_t kSkip[] = {
            0x00,
            0xe0,
            0x06,
            0x00,
            0x00,
            0x00,
            0x00,
            0x00,
            0x10,
            0x02,
            0x00,
            0x00,
        };
        CHECK_EQ(pkts[0].size(), sizeof(kF0));
        CHECK(std::equal(pkts[0].begin(), pkts[0].end(), std::begin(kF0)));
        for (int i = 1; i < 15; ++i) {
            CHECK(std::equal(pkts[i].begin(), pkts[i].end(), std::begin(kSkip)));
        }
    }

    // 44.1 kHz stereo + audio: the text that RAD leaves in dword1 is 4064.0f
    // (0x457e0000) for the normal probe, target floor -> b07e Y DC.
    {
        auto pkts = encode({6080, 328, 696, 316, 416}, 0x457e0000u);
        static constexpr uint8_t kF0[] = {
            0x00, 0xe0, 0x06, 0x00, 0x00, 0x00, 0x7e, 0x45, 0xb0, 0x7e,
            0x01, 0x00, 0xc3, 0xb0, 0x5a, 0xad, 0x00, 0x00, 0x00, 0x00,
        };
        static constexpr uint8_t kSkip[] = {
            0x00,
            0xe0,
            0x06,
            0x00,
            0x00,
            0x00,
            0x7e,
            0x45,
            0x10,
            0x02,
            0x00,
            0x00,
        };
        CHECK_EQ(pkts[0].size(), sizeof(kF0));
        CHECK(std::equal(pkts[0].begin(), pkts[0].end(), std::begin(kF0)));
        for (int i = 1; i < 15; ++i) {
            CHECK(std::equal(pkts[i].begin(), pkts[i].end(), std::begin(kSkip)));
        }
    }

    // Same video with 44.1 kHz stereo ramp2 audio: dword1 holds 18576.0f.
    {
        auto pkts = encode({6612, 612, 960, 152, 888}, 0x46912000u);
        static constexpr uint8_t kF0[] = {
            0x00, 0xe0, 0x06, 0x00, 0x00, 0x20, 0x91, 0x46, 0xb0, 0x7e,
            0x01, 0x00, 0xc3, 0xb0, 0x5a, 0xad, 0x00, 0x00, 0x00, 0x00,
        };
        CHECK_EQ(pkts[0].size(), sizeof(kF0));
        CHECK(std::equal(pkts[0].begin(), pkts[0].end(), std::begin(kF0)));
    }

    // 48 kHz stereo (leak still index 15192), 22.05 kHz stereo, 44.1 kHz mono.
    {
        auto p48 = encode({6860, 924, 628, 144, 972}, 0x46912000u);
        auto p22 = encode({3524, 120, 964, 120, 748}, 0u);
        auto pmo = encode({4324, 408, 484, 84, 404}, 0u);
        static constexpr uint8_t kF0Leak[] = {
            0x00, 0xe0, 0x06, 0x00, 0x00, 0x20, 0x91, 0x46, 0xb0, 0x7e,
            0x01, 0x00, 0xc3, 0xb0, 0x5a, 0xad, 0x00, 0x00, 0x00, 0x00,
        };
        static constexpr uint8_t kF0NoLeak[] = {
            0x00, 0xe0, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x7e,
            0x01, 0x00, 0xc3, 0xb0, 0x5a, 0xad, 0x00, 0x00, 0x00, 0x00,
        };
        CHECK(std::equal(p48[0].begin(), p48[0].end(), std::begin(kF0Leak)));
        CHECK(std::equal(p22[0].begin(), p22[0].end(), std::begin(kF0NoLeak)));
        CHECK(std::equal(pmo[0].begin(), pmo[0].end(), std::begin(kF0NoLeak)));
    }

    // 11.025 kHz stereo audio leaves enough automatic budget for b0fe.
    {
        auto pkts = encode({1796, 84, 300, 84, 360}, 0u);
        static constexpr uint8_t kF0[] = {
            0x00, 0xe0, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0xfe,
            0x04, 0x00, 0x0c, 0xc3, 0x6a, 0xb5, 0x02, 0x00, 0x00, 0x00,
        };
        CHECK_EQ(pkts[0].size(), sizeof(kF0));
        CHECK(std::equal(pkts[0].begin(), pkts[0].end(), std::begin(kF0)));
    }
}

BINK2_TEST(bink2_encoder_reserved_header_dword_only_for_one_slice) {
    // 64x64 effective slices = 1, so dword1 carries the reserved value.
    bink2::Bink2EncoderOptions eo;
    eo.quality_override = 0.5;
    eo.reserved_header_dword = 0x12345678u;
    auto p64 = encode_constant_sequence(eo, 64, 64, 126, 128, 128, 1);
    CHECK(p64[0].size() >= 8u);
    CHECK_EQ(
        static_cast<uint32_t>(p64[0][4]) | (static_cast<uint32_t>(p64[0][5]) << 8)
            | (static_cast<uint32_t>(p64[0][6]) << 16) | (static_cast<uint32_t>(p64[0][7]) << 24),
        0x12345678u);

    // 128x128 effective slices = 2: dword1 is slice 1's byte offset.
    eo.slice_count = 2;
    auto p128 = encode_constant_sequence(eo, 128, 128, 126, 128, 128, 1);
    CHECK(p128[0].size() >= 16u);
    const uint32_t d1 = static_cast<uint32_t>(p128[0][4]) | (static_cast<uint32_t>(p128[0][5]) << 8)
        | (static_cast<uint32_t>(p128[0][6]) << 16) | (static_cast<uint32_t>(p128[0][7]) << 24);
    CHECK(d1 != 0x12345678u);
    CHECK(d1 >= 12u);
    CHECK(d1 < p128[0].size());
}

BINK2_TEST(bink2_encoder_extended_header_slice_count_byte) {
    // RAD writes max(2, effective_slices) in extended-header byte 5.
    // Example: slices_s3.bk2 (64x192, /Slices3) begins
    //   00 0c ea 87 00 03 03 05  ...  (planes=3, slices=3).
    auto im = constant_image(64, 192, 128, 128, 128, false, 0);
    bink2::Bink2EncoderOptions eo;
    eo.slice_count = 3;
    eo.quality_override = 0.2;
    auto enc = bink2::Bink2Encoder::create(eo, 64, 192);
    CHECK(enc.has_value());
    CHECK(enc->encode_frame(im.view()).has_value());

    const auto ext = enc->build_extended_header();
    CHECK(ext.size() >= 8u);
    CHECK_EQ(ext[0], uint8_t{0x00});
    CHECK_EQ(ext[1], uint8_t{0x0c});
    CHECK_EQ(ext[2], uint8_t{0xea});
    CHECK_EQ(ext[3], uint8_t{0x87});
    CHECK_EQ(ext[4], uint8_t{0x00});
    CHECK_EQ(ext[5], uint8_t{0x03});  // effective slices = 3
    CHECK_EQ(ext[6], uint8_t{0x03});  // planes = Y/Cr/Cb
    CHECK_EQ(ext[7], uint8_t{0x05});
}

BINK2_TEST(bink2_encoder_fixed_quality_intra_promotion) {
    // The intra-to-keyframe promotion also runs in fixed-quality mode.
    // Example: RAD's cut.lst at /DataRateByQuality0.2 encodes frame 1 as an
    // all-intra inter frame (86 bytes) and re-encodes it as a keyframe
    // (84 bytes, keyframe bit set); frame 2 is promoted similarly (20 -> 18).
    B2Image f0 = constant_image(64, 64, 0, 128, 128, false, 0);
    B2Image f1 = constant_image(64, 64, 0, 128, 128, false, 0);
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            f0.y[y * 64 + x] = static_cast<uint8_t>(y * 4);
            f1.y[y * 64 + x] = static_cast<uint8_t>(x * 4);
        }
    }
    f1.cb.assign(f1.cb.size(), 90);

    bink2::Bink2EncoderOptions eo;
    eo.quality_override = 0.2;
    auto enc = bink2::Bink2Encoder::create(eo, 64, 64);
    CHECK(enc.has_value());
    CHECK(enc->encode_frame(f0.view()).has_value());
    CHECK(enc->last_frame_keyframe());
    const auto p1 = enc->encode_frame(f1.view());
    CHECK(p1.has_value());
    CHECK(enc->last_frame_keyframe());
}
