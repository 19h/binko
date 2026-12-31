#include "support/test_harness.hpp"
#include "video/bink1/decoder_tables.hpp"
#include "bink2/video/bink1/decoder.hpp"
#include "bink2/video/decoder.hpp"

#include <bit>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

// Helper to write a Bink 1 plane using tree_idx = 0 (identity 4-bit Huffman) for all 23 trees.
struct Bink1PlaneBuilder {
    bink2_test::BitWriter bw;
    uint32_t w{0};
    uint32_t h{0};
    bool is_binkk{false};

    void begin_plane(uint32_t pw, uint32_t ph, bool binkk) {
        w = pw;
        h = ph;
        is_binkk = binkk;

        if (is_binkk) {
            bw.write_bit(0);  // non-constant leading bit
        }

        // 23 Huffman tables all using tree_idx = 0 (4 bits each -> identity syms 0..15)
        for (int i = 0; i < 23; ++i) {
            bw.write_bits(0, 4);
        }
    }

    void write_bundle_count(uint32_t expr, uint32_t count, bool xor_bb = false) {
        const uint32_t lb = static_cast<uint32_t>(std::bit_width(expr));

        bw.write_bits(xor_bb ? (count ^ 0xBBu) : count, lb);
    }

    // Emits one complete row of blocks where all bundles are refilled at y == 0.
    // Specifically fills the whole plane with uniform Fill blocks (type=6) of color `val`,
    // or a mix of Fill(6), Pattern(8), Intra DCT(5), Skip(0), Scaled Fill(1->6).
    std::vector<uint8_t> build_uniform_fill_plane(
        uint32_t pw,
        uint32_t ph,
        uint8_t color,
        bool binkk) {
        begin_plane(pw, ph, binkk);

        const uint32_t bw_blk = pw >> 3;
        const uint32_t bh_blk = ph >> 3;
        const uint32_t nblk = bw_blk * bh_blk;

        // 0: type (const 6 = FILL)
        write_bundle_count(bw_blk + 511u, nblk, binkk);
        bw.write_bit(1);
        bw.write_bits(6, 4);

        // 1: type16 (1 dummy const 0)
        write_bundle_count((pw >> 4) + 511u, 1, binkk);
        bw.write_bit(1);
        bw.write_bits(0, 4);

        // 2: color (const `color`: hi nibble then lo nibble)
        write_bundle_count((bw_blk << 6) + 511u, nblk);
        bw.write_bit(1);
        bw.write_bits(color >> 4, 4);
        bw.write_bits(color & 0xFu, 4);

        // 3: bits2 (1 dummy pair)
        write_bundle_count(8u * bw_blk + 511u, 1);
        bw.write_bits(0, 8);

        // 4: motionX (1 dummy const 0)
        write_bundle_count(bw_blk + 511u, 1);
        bw.write_bit(1);
        bw.write_bits(0, 4);

        // 5: motionY (1 dummy const 0)
        write_bundle_count(bw_blk + 511u, 1);
        bw.write_bit(1);
        bw.write_bits(0, 4);

        // 6: dct (1 dummy unsigned 11-bit 0)
        write_bundle_count(bw_blk + 511u, 1);
        bw.write_bits(0, 11);

        // 7: mdct (1 dummy signed 10-bit 0)
        write_bundle_count(bw_blk + 511u, 1);
        bw.write_bits(0, 10);

        // 8: pat (1 dummy const 0)
        write_bundle_count(48u * bw_blk + 511u, 1);
        bw.write_bit(1);
        bw.write_bits(0, 4);

        return bw.finish();
    }
};

// Helper to wrap raw Bink 1 frames into a complete valid `.bik` container.
std::vector<uint8_t> build_bink1_container(
    uint32_t marker,
    uint32_t w,
    uint32_t h,
    uint32_t flags,
    const std::vector<std::vector<uint8_t>>& frame_payloads,
    const std::vector<bool>& keyframes) {
    std::vector<uint8_t> file;
    uint32_t largest = 0;

    for (const auto& f : frame_payloads) {
        largest = std::max<uint32_t>(largest, static_cast<uint32_t>(f.size()));
    }

    const bool has_ext = bink2::is_binkv11_or_later_but_not_v2(marker);
    const size_t ext_bytes = has_ext ? 4u : 0u;
    const size_t nframes = frame_payloads.size();
    const size_t header_end = 44u + ext_bytes + (nframes + 1u) * 4u;

    size_t total_size = header_end;
    for (const auto& f : frame_payloads) {
        total_size += f.size();
    }

    bink2_test::append_le32(file, marker);
    bink2_test::append_le32(file, static_cast<uint32_t>(total_size - 8u));
    bink2_test::append_le32(file, static_cast<uint32_t>(nframes));
    bink2_test::append_le32(file, largest);
    bink2_test::append_le32(file, static_cast<uint32_t>(nframes));
    bink2_test::append_le32(file, w);
    bink2_test::append_le32(file, h);
    bink2_test::append_le32(file, 30);
    bink2_test::append_le32(file, 1);
    bink2_test::append_le32(file, flags);
    bink2_test::append_le32(file, 0);  // 0 audio tracks

    if (has_ext) {
        bink2_test::append_le32(file, 0);
    }

    uint32_t cur_off = static_cast<uint32_t>(header_end);
    for (size_t i = 0; i < nframes; ++i) {
        bink2_test::append_le32(file, cur_off | (keyframes[i] ? 1u : 0u));
        cur_off += static_cast<uint32_t>(frame_payloads[i].size());
    }
    bink2_test::append_le32(file, cur_off);

    for (const auto& f : frame_payloads) {
        file.insert(file.end(), f.begin(), f.end());
    }

    return file;
}

}  // namespace

BINK2_TEST(bink1_quant_tables_match_analytical_aan_formula) {
    static constexpr double kPi = 3.14159265358979323846;
    static constexpr uint8_t kIntraBase[64] = {
        16, 16, 16, 19, 16, 19, 22, 22, 22, 22, 26, 24, 26, 22, 22, 27, 27, 27, 26, 26, 26, 29,
        29, 29, 27, 27, 27, 26, 34, 34, 34, 29, 29, 29, 27, 27, 37, 34, 34, 32, 32, 29, 29, 38,
        37, 35, 35, 34, 35, 40, 40, 40, 38, 38, 48, 48, 46, 46, 58, 56, 56, 69, 69, 83,
    };
    static constexpr uint8_t kInterBase[64] = {
        16, 17, 17, 18, 18, 18, 19, 19, 19, 19, 20, 20, 20, 20, 20, 21, 21, 21, 21, 21, 21, 22,
        22, 22, 22, 22, 22, 22, 23, 23, 23, 23, 23, 23, 23, 23, 24, 24, 24, 25, 24, 24, 24, 25,
        26, 26, 26, 26, 25, 27, 27, 27, 27, 27, 28, 28, 28, 28, 30, 30, 30, 31, 31, 33,
    };
    static constexpr int kScales[16] =
        {6, 8, 10, 12, 16, 21, 24, 30, 36, 48, 72, 102, 132, 168, 204, 264};

    double aan[8];
    aan[0] = 1.0;
    for (int k = 1; k < 8; ++k) {
        aan[k] = std::sqrt(2.0) * std::cos(k * kPi / 16.0);
    }

    for (int q = 0; q < 16; ++q) {
        for (int r = 0; r < 8; ++r) {
            for (int c = 0; c < 8; ++c) {
                const int idx = r * 8 + c;
                const float fi = static_cast<float>(
                    kIntraBase[idx] * 4096.0 * aan[r] * aan[c] * (kScales[q] / 6.0));
                const uint32_t ei = static_cast<uint32_t>(static_cast<double>(fi) + 0.5);
                CHECK_EQ(bink2::detail::kBink1IntraQuant8[q][idx], ei);

                const float fm = static_cast<float>(
                    kInterBase[idx] * 4096.0 * aan[r] * aan[c] * (kScales[q] / 6.0));
                const uint32_t em = static_cast<uint32_t>(static_cast<double>(fm) + 0.5);
                CHECK_EQ(bink2::detail::kBink1InterQuant8[q][idx], em);
            }
        }
    }
}

BINK2_TEST(bink1_aan_idct_dc_and_wrapping_motion) {
    // Pure DC coefficient: q=0 -> ifiquant[0][0] = 65536 -> (65536 * dc) >> 11 = 32 * dc.
    // Pass 1 & 2 leave DC unchanged; output = ((32 * dc) + 127) >> 8.
    // For dc = 1000: (32000 + 127) >> 8 = 125!
    int16_t coeffs[64]{};
    coeffs[0] = 1000;

    uint8_t block[64]{};
    bink2::bink1_detail::fast_idct_8x8(block, 8, coeffs, 0);
    for (int i = 0; i < 64; ++i) {
        CHECK_EQ(block[i], uint8_t{125});
    }

    // Scaled 16x16 must replicate 125 across all 256 pixels.
    uint8_t scaled[256]{};
    bink2::bink1_detail::fast_idct_8x8_scaled(scaled, 16, coeffs, 0);
    for (int i = 0; i < 256; ++i) {
        CHECK_EQ(scaled[i], uint8_t{125});
    }

    // WithMotion wrapping 8-bit add (NO clamping): 200 + 125 = 325 -> uint8_t(69)!
    uint8_t ref[64];
    std::memset(ref, 200, 64);

    uint8_t mblock[64]{};
    bink2::bink1_detail::fast_idct_8x8_with_motion(mblock, 8, coeffs, 0, ref, 8);
    for (int i = 0; i < 64; ++i) {
        CHECK_EQ(mblock[i], uint8_t{69});
    }
}

BINK2_TEST(bink1_biki_and_bikk_constant_alpha_end_to_end) {
    // Test BIKk (1.1) with constant-fill Alpha (leading bit 1, fill=0xA5),
    // Y=180, Cr=140, Cb=110, AND BIKk's `count ^= 0xBB` RLE count!
    const uint32_t w = 32;
    const uint32_t h = 16;

    std::vector<uint8_t> frame0;

    // 1. Alpha plane (4-byte size including header + 4-byte constant alpha dword: bit0=1,
    // bits1..8=0xA5)
    bink2_test::append_le32(frame0, 8u);
    bink2_test::append_le32(frame0, 1u | (0xA5u << 1));

    // 2. Y plane (4-byte size including header + plane bitstream)
    Bink1PlaneBuilder yb;
    auto y_bs = yb.build_uniform_fill_plane(w, h, 180, true);

    bink2_test::append_le32(frame0, static_cast<uint32_t>(y_bs.size() + 4u));
    frame0.insert(frame0.end(), y_bs.begin(), y_bs.end());

    // 3. Cr and Cb planes (no 4-byte size prefix; 16x8 each)
    Bink1PlaneBuilder crb;
    Bink1PlaneBuilder cbb;
    auto cr_bs = crb.build_uniform_fill_plane(w / 2, h / 2, 140, true);
    auto cb_bs = cbb.build_uniform_fill_plane(w / 2, h / 2, 110, true);

    frame0.insert(frame0.end(), cr_bs.begin(), cr_bs.end());
    frame0.insert(frame0.end(), cb_bs.begin(), cb_bs.end());

    // Frame 1: test mixed block types on BIKk: SKIP(0) on all blocks!
    auto build_skip_plane = [&](uint32_t pw, uint32_t ph) {
        Bink1PlaneBuilder pb;
        pb.begin_plane(pw, ph, true);

        const uint32_t bw_blk = pw >> 3;
        const uint32_t nblk = bw_blk * (ph >> 3);

        pb.write_bundle_count(bw_blk + 511u, nblk, true);
        pb.bw.write_bit(1);
        pb.bw.write_bits(0, 4);  // const 0 = SKIP

        pb.write_bundle_count((pw >> 4) + 511u, 1, true);
        pb.bw.write_bit(1);
        pb.bw.write_bits(0, 4);

        pb.write_bundle_count((bw_blk << 6) + 511u, 1);
        pb.bw.write_bit(1);
        pb.bw.write_bits(0, 8);

        pb.write_bundle_count(8u * bw_blk + 511u, 1);
        pb.bw.write_bits(0, 8);

        pb.write_bundle_count(bw_blk + 511u, 1);
        pb.bw.write_bit(1);
        pb.bw.write_bits(0, 4);

        pb.write_bundle_count(bw_blk + 511u, 1);
        pb.bw.write_bit(1);
        pb.bw.write_bits(0, 4);

        pb.write_bundle_count(bw_blk + 511u, 1);
        pb.bw.write_bits(0, 11);

        pb.write_bundle_count(bw_blk + 511u, 1);
        pb.bw.write_bits(0, 10);

        pb.write_bundle_count(48u * bw_blk + 511u, 1);
        pb.bw.write_bit(1);
        pb.bw.write_bits(0, 4);

        return pb.bw.finish();
    };

    std::vector<uint8_t> frame1;
    bink2_test::append_le32(frame1, 8u);
    bink2_test::append_le32(frame1, 1u | (0x5Au << 1));  // change constant alpha to 0x5A

    auto y1 = build_skip_plane(w, h);
    bink2_test::append_le32(frame1, static_cast<uint32_t>(y1.size() + 4u));
    frame1.insert(frame1.end(), y1.begin(), y1.end());

    auto cr1 = build_skip_plane(w / 2, h / 2);
    auto cb1 = build_skip_plane(w / 2, h / 2);
    frame1.insert(frame1.end(), cr1.begin(), cr1.end());
    frame1.insert(frame1.end(), cb1.begin(), cb1.end());

    auto file = build_bink1_container(
        bink2::marker::kBink1k,
        w,
        h,
        static_cast<uint32_t>(bink2::OpenFlags::Alpha | bink2::OpenFlags::YCrCbNew),
        {frame0, frame1},
        {true, false});

    bink2::OpenOptions opts{};
    opts.open_flags = bink2::OpenFlags::Alpha;

    auto dec_r = bink2::BinkDecoder::open_from_memory(file, opts);
    CHECK(dec_r.has_value());
    auto& dec = **dec_r;

    CHECK(!dec.is_bink2());
    CHECK(dec.has_alpha());
    CHECK_EQ(dec.width(), w);
    CHECK_EQ(dec.height(), h);

    // Frame 1 decode
    CHECK(dec.do_frame().has_value());
    const auto& fp0 = dec.active_frame_planes();

    for (uint32_t py = 0; py < h; ++py) {
        for (uint32_t px = 0; px < w; ++px) {
            CHECK_EQ(fp0.y.row(py)[px], uint8_t{180});
            CHECK_EQ(fp0.alpha.row(py)[px], uint8_t{0xA5});
        }
    }

    for (uint32_t py = 0; py < h / 2; ++py) {
        for (uint32_t px = 0; px < w / 2; ++px) {
            CHECK_EQ(fp0.cr.row(py)[px], uint8_t{140});
            CHECK_EQ(fp0.cb.row(py)[px], uint8_t{110});
        }
    }

    // Blit to RGBA32 and confirm alpha channel = 0xA5
    std::vector<uint8_t> rgba(w * h * 4, 0);

    auto br = dec.copy_to_buffer(
        rgba.data(),
        static_cast<int32_t>(w * 4),
        h,
        0,
        0,
        bink2::SurfaceFormat::RGBA32);
    CHECK(br.has_value() && !*br);
    CHECK_EQ(rgba[3], uint8_t{0xA5});

    // Frame 2 decode (all SKIP -> preserves Y=180, Cr=140, Cb=110 from Frame 1, updates Alpha=0x5A)
    dec.next_frame();
    CHECK(dec.do_frame().has_value());
    const auto& fp1 = dec.active_frame_planes();

    CHECK_EQ(fp1.y.row(0)[0], uint8_t{180});
    CHECK_EQ(fp1.cr.row(0)[0], uint8_t{140});
    CHECK_EQ(fp1.cb.row(0)[0], uint8_t{110});
    CHECK_EQ(fp1.alpha.row(0)[0], uint8_t{0x5A});
}

BINK2_TEST(bink1_all_block_types_bikf_old_format_and_huff_trees) {
    // Test BIKi exercising Scaled Fill(1->6), Pattern(8), Intra DCT(5), Run(3), Raw(9),
    // PLUS non-trivial ReadHuffTable modes (direct list + merge-sort depth 3)!
    const uint32_t w = 32;
    const uint32_t h = 16;  // 4x2 blocks

    const uint32_t bwb = w >> 3;  // 4

    // Row 0: [x=0: SCALED FILL (type 1 -> sub 6, covers 16x16), x=16: PATTERN (8),
    // x=24: INTRA DCT (5)]
    // Row 1: [x=0: SCALED bottom half (1, auto-skipped), x=16: RUN (3), x=24: RAW (9)]
    bink2_test::BitWriter bw2;

    // Table 0 (type): tree_idx=1, mode=1 (direct list), n_m1=0, sym0=0 -> syms[0..15] = 0..15
    bw2.write_bits(1, 4);
    bw2.write_bit(1);
    bw2.write_bits(0, 3);
    bw2.write_bits(0, 4);

    // Table 1 (type16): tree_idx=2, mode=0 (merge-sort), depth=3 -> identity permutation
    bw2.write_bits(2, 4);
    bw2.write_bit(0);
    bw2.write_bits(3, 2);
    for (int i = 0; i < 8; ++i) {
        bw2.write_bit(0);
    }
    for (int g = 0; g < 4; ++g) {
        bw2.write_bit(0);
        bw2.write_bit(0);
    }
    for (int g = 0; g < 2; ++g) {
        for (int k = 0; k < 4; ++k) {
            bw2.write_bit(0);
        }
    }
    for (int k = 0; k < 8; ++k) {
        bw2.write_bit(0);
    }

    for (int i = 2; i < 23; ++i) {
        bw2.write_bits(0, 4);
    }

    auto wcnt2 = [&](uint32_t expr, uint32_t cnt) {
        bw2.write_bits(cnt, static_cast<uint32_t>(std::bit_width(expr)));
    };

    // Bundle 0 (type): 6 symbols across both rows using tree 1
    wcnt2(bwb + 511u, 6);
    bw2.write_bit(0);
    bw2.write_bits(1, 4);
    bw2.write_bits(15, 5);
    bw2.write_bits(9, 5);
    bw2.write_bits(1, 4);
    bw2.write_bits(5, 5);
    bw2.write_bits(19, 5);

    // Give type16, bits2, dct an extra element so they stay non-empty across the row y=8
    // refill check!
    wcnt2((w >> 4) + 511u, 2);
    bw2.write_bit(1);
    bw2.write_bits(6, 4);

    wcnt2((bwb << 6) + 511u, 71);
    bw2.write_bit(0);

    auto wcol2 = [&](uint8_t c) {
        bw2.write_bits(c >> 4, 4);
        bw2.write_bits(c & 0xFu, 4);
    };

    wcol2(42);
    wcol2(10);
    wcol2(200);
    wcol2(99);
    wcol2(99);
    wcol2(99);
    wcol2(99);
    for (int i = 0; i < 64; ++i) {
        wcol2(static_cast<uint8_t>(128 + i));
    }

    wcnt2(8u * bwb + 511u, 9);
    for (int i = 0; i < 9; ++i) {
        bw2.write_bits(0xAu, 4);
        bw2.write_bits(0xAu, 4);
    }

    wcnt2(bwb + 511u, 1);
    bw2.write_bit(1);
    bw2.write_bits(0, 4);

    wcnt2(bwb + 511u, 1);
    bw2.write_bit(1);
    bw2.write_bits(0, 4);

    wcnt2(bwb + 511u, 2);
    bw2.write_bits(1000, 11);
    bw2.write_bits(0, 4);  // 2 x DC=1000 (dbits=0 repeats acc)

    wcnt2(bwb + 511u, 1);
    bw2.write_bits(0, 10);

    wcnt2(48u * bwb + 511u, 4);
    bw2.write_bit(1);
    bw2.write_bits(15, 4);

    // Inline: INTRA DCT (n_bits=0, q=0) on row 0, then RUN (scan_idx=0, 4 x is_rle=1) on row 1
    bw2.write_bits(0, 4);
    bw2.write_bits(0, 4);
    bw2.write_bits(0, 4);

    for (int i = 0; i < 4; ++i) {
        bw2.write_bit(1);
    }

    auto y_bs = bw2.finish();

    Bink1PlaneBuilder crb;
    Bink1PlaneBuilder cbb;
    auto cr_bs = crb.build_uniform_fill_plane(w / 2, h / 2, 128, false);
    auto cb_bs = cbb.build_uniform_fill_plane(w / 2, h / 2, 128, false);

    // Assemble BIKi frame (4-byte Y length prefix + Y + Cr + Cb)
    std::vector<uint8_t> frame0;
    bink2_test::append_le32(frame0, static_cast<uint32_t>(y_bs.size() + 4u));
    frame0.insert(frame0.end(), y_bs.begin(), y_bs.end());
    frame0.insert(frame0.end(), cr_bs.begin(), cr_bs.end());
    frame0.insert(frame0.end(), cb_bs.begin(), cb_bs.end());

    auto file = build_bink1_container(bink2::marker::kBink1i, w, h, 0, {frame0}, {true});
    auto dec_r = bink2::BinkDecoder::open_from_memory(file);
    CHECK(dec_r.has_value());
    auto& dec = **dec_r;
    CHECK(dec.do_frame().has_value());

    const auto& fp = dec.active_frame_planes();
    // Scaled Fill 16x16 at (0,0) = 42
    CHECK_EQ(fp.y.row(0)[0], uint8_t{42});
    CHECK_EQ(fp.y.row(15)[15], uint8_t{42});
    // Pattern at (16,0): bit 0 = 0 -> 10, bit 1 = 1 -> 200
    CHECK_EQ(fp.y.row(0)[16], uint8_t{10});
    CHECK_EQ(fp.y.row(0)[17], uint8_t{200});
    // Intra DCT at (24,0): DC=1000, q=0 -> 125
    CHECK_EQ(fp.y.row(0)[24], uint8_t{125});
    CHECK_EQ(fp.y.row(7)[31], uint8_t{125});
    // Run at (16,8): 99
    CHECK_EQ(fp.y.row(8)[16], uint8_t{99});
    CHECK_EQ(fp.y.row(15)[23], uint8_t{99});
    // Raw at (24,8): 128 + i
    CHECK_EQ(fp.y.row(8)[24], uint8_t{128});
    CHECK_EQ(fp.y.row(15)[31], uint8_t{128 + 63});
}
