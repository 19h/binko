#include "support/test_harness.hpp"
#include "bink2/bink2.hpp"
#include "bink2/c_api.h"
#include "video/bink2/decoder_simd.hpp"
#include "video/bink2/decoder_tables.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

namespace {

// Minimal bit-exact Bink 2 encoder helpers for constructing authentic synthetic `.bk2` frames!
void b2_write_q_zero_delta(bink2_test::BitWriter& bw) {
    bw.write_bit(1);  // mag = 0 -> keep prev_q
}

// Writes a DC-only block plane (control=0, optional DC deltas).
// `prev_ctrl` must be 0 so `dec_4_control` / `dec_1_control` single-bit shortcut produces 0!
void b2_write_zero_ctrl_luma(bink2_test::BitWriter& bw, uint32_t packet_flags) {
    bw.write_bit(1);  // val = 0, xor_mask = 0 -> m = 0
    if ((packet_flags & 0x40000u) == 0) {
        bw.write_bit(0);  // pre-2.5 table bit
    }
}

void b2_write_zero_ctrl_chroma(bink2_test::BitWriter& bw) {
    bw.write_bit(1);  // pred = 0
}

// Writes `N` quantized DC symbols (each `mag` in 0..3 with sign) matching bit_decode_dcs<N>.
void b2_write_dcs_small(bink2_test::BitWriter& bw, const int32_t* syms, size_t n) {
    bool any = false;
    for (size_t i = 0; i < n; ++i) {
        if (syms[i] != 0) {
            any = true;
        }
    }

    if (!any) {
        bw.write_bit(0);
        return;
    }

    bw.write_bit(1);
    for (size_t i = 0; i < n; ++i) {
        const int32_t v = syms[i];
        if (v == 0) {
            bw.write_bit(0);  // k = 0
        } else {
            const uint32_t mag = static_cast<uint32_t>(v < 0 ? -v : v);
            // Only supports mag 1..3 for small helper
            for (uint32_t k = 0; k < mag; ++k) {
                bw.write_bit(1);
            }
            bw.write_bit(0);
            bw.write_bit(v < 0 ? 1u : 0u);
        }
    }
}

// Writes a Bink 2 Intra SB with optional 1 nonzero AC coeff on block 0 of Y (using skips1 table).
void b2_write_intra_sb(
    bink2_test::BitWriter& bw,
    uint32_t packet_flags,
    bool has_alpha,
    bool constant_alpha,
    bool has_hdr,
    int32_t dc_y0_sym,
    int32_t dc_cr0_sym,
    int32_t dc_cb0_sym,
    bool add_ac_on_y0 = false,
    uint32_t* ctrl_intra_y = nullptr) {
    b2_write_q_zero_delta(bw);  // q = 16 -> dc_dequant[16] = 16384 -> (16384*mag+512)>>10 = 16*mag!

    // Y plane
    if (add_ac_on_y0) {
        // dec_4_control from prev=0 (cnt=0 <= 3): bit 0 (not pred), nibble 0 = bit 0 + 0b0001,
        // nibbles 1..3 = bit 1
        bw.write_bit(0);
        bw.write_bit(0);
        bw.write_bits(0b0001, 4);
        bw.write_bit(1);
        bw.write_bit(1);
        bw.write_bit(1);
        bw.write_bit(0);  // table 0 (skips1)
        if (ctrl_intra_y) {
            *ctrl_intra_y = 0x0001u;
        }
    } else {
        if (ctrl_intra_y && *ctrl_intra_y != 0) {
            // Reset from prev=1 (cnt=1 <= 3): bit 0, all 4 nibbles bit 1 -> m=0
            bw.write_bit(0);
            bw.write_bit(1);
            bw.write_bit(1);
            bw.write_bit(1);
            bw.write_bit(1);
            if ((packet_flags & 0x40000u) == 0) {
                bw.write_bit(0);
            }
            *ctrl_intra_y = 0;
        } else {
            b2_write_zero_ctrl_luma(bw, packet_flags);
        }
    }

    int32_t dcs_y[16]{};
    dcs_y[0] = dc_y0_sym;
    b2_write_dcs_small(bw, dcs_y, 16);

    if (add_ac_on_y0) {
        // skips1: sym 0 (skip=0) = 1 bit (0b1); AC level mag=2 -> k=1 (0b01), sign=0 (positive);
        // then EOB sym 12 = 2 bits (0b10)!
        bw.write_bit(1);         // sym 0 (skip=0) -> zig = 1
        bw.write_bits(0b01, 2);  // k = 1 -> mag = 2
        bw.write_bit(0);         // positive
        bw.write_bits(0b10, 2);  // sym 12 = EOB
    }

    // Cr plane
    b2_write_zero_ctrl_chroma(bw);
    int32_t dcs_cr[4]{};
    dcs_cr[0] = dc_cr0_sym;
    b2_write_dcs_small(bw, dcs_cr, 4);

    // Cb plane
    b2_write_zero_ctrl_chroma(bw);
    int32_t dcs_cb[4]{};
    dcs_cb[0] = dc_cb0_sym;
    b2_write_dcs_small(bw, dcs_cb, 4);

    // Alpha plane
    if (has_alpha && !constant_alpha) {
        b2_write_zero_ctrl_luma(bw, packet_flags);
        int32_t dcs_a[16]{};
        dcs_a[0] = 2;
        b2_write_dcs_small(bw, dcs_a, 16);
    }

    // HDR H plane
    if (has_hdr) {
        b2_write_zero_ctrl_luma(bw, packet_flags);
        int32_t dcs_h[16]{};
        dcs_h[0] = 1;
        b2_write_dcs_small(bw, dcs_h, 16);
    }
}

void b2_write_mv_delta(bink2_test::BitWriter& bw, int32_t delta) {
    // Inverse of (u >> 1) ^ -(u & 1)
    const uint32_t u = (delta < 0) ? (static_cast<uint32_t>(-delta) * 2u - 1u)
                                   : (static_cast<uint32_t>(delta) * 2u);
    if (u == 0) {
        bw.write_bit(1);
        return;
    }

    const uint32_t k = static_cast<uint32_t>(std::bit_width(u + 1u) - 1u);
    for (uint32_t i = 0; i < k; ++i) {
        bw.write_bit(0);
    }
    bw.write_bit(1);
    bw.write_bits((u + 1u) - (1u << k), k);
}

// Wraps Bink 2 frames into a complete valid `.bk2` container.
std::vector<uint8_t> build_bink2_container(
    uint32_t marker,
    uint32_t w,
    uint32_t h,
    uint32_t hdr_flags,
    const std::vector<std::vector<uint8_t>>& frame_payloads,
    const std::vector<bool>& keyframes) {
    std::vector<uint8_t> file;
    uint32_t largest = 0;

    for (const auto& f : frame_payloads) {
        largest = std::max<uint32_t>(largest, static_cast<uint32_t>(f.size()));
    }

    const bool has_ext = bink2::is_binkv23d_or_later(marker);
    size_t ext_bytes = 0;
    if (has_ext) {
        ext_bytes = 4u;
        if (hdr_flags & static_cast<uint32_t>(bink2::OpenFlags::Hdr)) {
            ext_bytes += 12u;
        } else if (hdr_flags & static_cast<uint32_t>(bink2::OpenFlags::CustomColorSpace)) {
            ext_bytes += 24u;
        }
    }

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
    bink2_test::append_le32(file, hdr_flags);
    bink2_test::append_le32(file, 0);  // 0 audio tracks

    if (has_ext) {
        if (hdr_flags & static_cast<uint32_t>(bink2::OpenFlags::Hdr)) {
            for (int i = 0; i < 5; ++i) {
                bink2_test::append_le16(file, static_cast<int16_t>(1000 * (i + 1)));
            }
            bink2_test::append_le16(file, 1000);  // max nits
        } else if (hdr_flags & static_cast<uint32_t>(bink2::OpenFlags::CustomColorSpace)) {
            // Identity-ish custom CS
            const int16_t cs[12] =
                {5743, -2925, 0, 0, -1410, 7258, -2882, 2176, -3643, 4096, 4096, 4096};
            for (int16_t v : cs) {
                bink2_test::append_le16(file, v);
            }
        }
        bink2_test::append_le32(file, 0);  // 4-byte opt trailer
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

// Encodes a complete multi-slice Bink 2 Intra keyframe for any (w, h, slices).
std::vector<uint8_t> build_bink2_intra_packet(
    uint32_t w,
    uint32_t /*h*/,
    const bink2::Slices& slices,
    uint32_t packet_flags,
    bool has_alpha,
    bool has_hdr,
    int32_t dc_bias_seed) {
    const uint32_t sb_cols = ((w + 31u) & ~31u) >> 5;
    const uint32_t hdr_dwords = (slices.slice_count > 2u) ? slices.slice_count : 2u;
    const bool constant_alpha = (packet_flags & 0x80000u) != 0;

    std::vector<std::vector<uint8_t>> slice_streams(slices.slice_count);
    for (uint32_t s = 0; s < slices.slice_count; ++s) {
        bink2_test::BitWriter bw;
        const uint32_t y0 = (s == 0) ? 0u : slices.slices[s - 1];
        const uint32_t y1 = slices.slices[s];
        const uint32_t sb_y0 = y0 >> 5;
        const uint32_t sb_y1 = (y1 + 31u) >> 5;

        for (uint32_t sb_y = sb_y0; sb_y < sb_y1; ++sb_y) {
            uint32_t ctrl_y = 0;

            for (uint32_t sb_x = 0; sb_x < sb_cols; ++sb_x) {
                const int32_t dy = ((static_cast<int32_t>(sb_x + sb_y + dc_bias_seed) % 5) - 2);
                const int32_t dcr = ((static_cast<int32_t>(sb_x * 2 + sb_y) % 3) - 1);
                const int32_t dcb = ((static_cast<int32_t>(sb_x + sb_y * 2) % 3) - 1);
                const bool ac = ((sb_x + sb_y) & 1u) == 0;

                b2_write_intra_sb(
                    bw,
                    packet_flags,
                    has_alpha,
                    constant_alpha,
                    has_hdr,
                    dy,
                    dcr,
                    dcb,
                    ac,
                    &ctrl_y);
            }
        }
        slice_streams[s] = bw.finish();
    }

    std::vector<uint8_t> pkt(hdr_dwords * 4u, 0);
    std::memcpy(pkt.data(), &packet_flags, 4);

    for (uint32_t s = 0; s < slices.slice_count; ++s) {
        if (s > 0) {
            const uint32_t off = static_cast<uint32_t>(pkt.size());
            std::memcpy(pkt.data() + s * 4u, &off, 4);
        }

        pkt.insert(pkt.end(), slice_streams[s].begin(), slice_streams[s].end());
    }

    return pkt;
}

// Encodes a P-frame exercising ALL 4 block types (0=Intra, 1=Skip, 2=Mo-Only, 3=MDCT Inter)
// across slices!
std::vector<uint8_t> build_bink2_inter_packet(
    uint32_t w,
    uint32_t /*h*/,
    const bink2::Slices& slices,
    uint32_t packet_flags,
    bool has_alpha,
    bool has_hdr) {
    const uint32_t sb_cols = ((w + 31u) & ~31u) >> 5;
    const uint32_t hdr_dwords = (slices.slice_count > 2u) ? slices.slice_count : 2u;
    const bool constant_alpha = (packet_flags & 0x80000u) != 0;

    auto write_btype = [](bink2_test::BitWriter& bw, uint8_t mtf[4], uint8_t target) {
        if (mtf[0] == target) {
            bw.write_bit(1);
        } else if (mtf[1] == target) {
            bw.write_bit(0);
            bw.write_bit(1);
            std::swap(mtf[0], mtf[1]);
        } else if (mtf[2] == target) {
            bw.write_bit(0);
            bw.write_bit(0);
            bw.write_bit(0);
            std::swap(mtf[1], mtf[2]);
        } else {
            bw.write_bit(0);
            bw.write_bit(0);
            bw.write_bit(1);
            std::swap(mtf[2], mtf[3]);
        }
    };

    std::vector<std::vector<uint8_t>> slice_streams(slices.slice_count);
    for (uint32_t s = 0; s < slices.slice_count; ++s) {
        bink2_test::BitWriter bw;
        const uint32_t y0 = (s == 0) ? 0u : slices.slices[s - 1];
        const uint32_t y1 = slices.slices[s];
        const uint32_t sb_y0 = y0 >> 5;
        const uint32_t sb_y1 = (y1 + 31u) >> 5;

        for (uint32_t sb_y = sb_y0; sb_y < sb_y1; ++sb_y) {
            uint8_t mtf[4] = {2, 3, 1, 0};
            uint32_t ctrl_intra_y = 0;

            for (uint32_t sb_x = 0; sb_x < sb_cols; ++sb_x) {
                const uint8_t btype = static_cast<uint8_t>((sb_x + sb_y) & 3u);
                write_btype(bw, mtf, btype);

                if (btype == 0) {
                    b2_write_intra_sb(
                        bw,
                        packet_flags,
                        has_alpha,
                        constant_alpha,
                        has_hdr,
                        1,
                        0,
                        -1,
                        false,
                        &ctrl_intra_y);
                } else if (btype == 1) {
                    // Skip: no payload
                } else if (btype == 2) {
                    // Motion-Only: single MV with half-pel offset (+1, -1)
                    bw.write_bit(1);  // single_mv
                    b2_write_mv_delta(bw, 1);
                    b2_write_mv_delta(bw, -1);
                } else {
                    // Inter MDCT: 4-MV with deltas + Q delta=0 + Y DC delta + has_chroma=1
                    bw.write_bit(0);  // 4 MVs
                    for (int c = 0; c < 2; ++c) {
                        for (int q = 0; q < 4; ++q) {
                            b2_write_mv_delta(bw, (q == 0) ? (c == 0 ? 2 : -2) : 0);
                        }
                    }

                    b2_write_q_zero_delta(bw);
                    b2_write_zero_ctrl_luma(bw, packet_flags);
                    int32_t dy[16]{};
                    dy[0] = 1;
                    dy[5] = -1;
                    b2_write_dcs_small(bw, dy, 16);

                    bw.write_bit(1);  // has_chroma = 1
                    b2_write_zero_ctrl_chroma(bw);
                    int32_t dc[4]{};
                    dc[0] = 1;
                    b2_write_dcs_small(bw, dc, 4);
                    b2_write_zero_ctrl_chroma(bw);
                    b2_write_dcs_small(bw, dc, 4);

                    if (has_alpha && !constant_alpha) {
                        b2_write_zero_ctrl_luma(bw, packet_flags);
                        b2_write_dcs_small(bw, dy, 16);
                    }

                    if (has_hdr) {
                        b2_write_zero_ctrl_luma(bw, packet_flags);
                        b2_write_dcs_small(bw, dy, 16);
                    }
                }
            }
        }
        slice_streams[s] = bw.finish();
    }

    std::vector<uint8_t> pkt(hdr_dwords * 4u, 0);
    std::memcpy(pkt.data(), &packet_flags, 4);

    for (uint32_t s = 0; s < slices.slice_count; ++s) {
        if (s > 0) {
            const uint32_t off = static_cast<uint32_t>(pkt.size());
            std::memcpy(pkt.data() + s * 4u, &off, 4);
        }

        pkt.insert(pkt.end(), slice_streams[s].begin(), slice_streams[s].end());
    }

    return pkt;
}

}  // namespace

BINK2_TEST(bink2_simd_idct_muratori_bilinear_average_bit_exact) {
    // 1. int_idct: SSE2 vs scalar vs sparse across 200 random blocks
    uint32_t rng = 0x12345678u;
    auto next_rng = [&]() {
        rng = rng * 1664525u + 1013904223u;
        return rng;
    };

    for (int iter = 0; iter < 200; ++iter) {
        int16_t coeffs[64]{};
        const bool sparse = (iter < 100);
        const int max_zig = sparse ? 9 : 63;

        coeffs[0] = static_cast<int16_t>((next_rng() & 0x3FFFu) - 4096);
        for (int z = 1; z <= max_zig; ++z) {
            if ((next_rng() & 3u) == 0) {
                const uint8_t pos = bink2::detail::kBink2ZigzagScanTransposed[z];
                coeffs[pos] = static_cast<int16_t>(static_cast<int32_t>(next_rng() % 2000) - 1000);
            }
        }

        int16_t out_sse2[64]{};
        int16_t out_scal[64]{};
        int16_t out_sparse[64]{};

        bink2::simd::int_idct_scalar(coeffs, out_scal, 8);
        if (sparse) {
            bink2::simd::int_idct_sparse_scalar(coeffs, out_sparse, 8);
            CHECK_EQ(std::memcmp(out_scal, out_sparse, sizeof(out_scal)), 0);
        }

        bink2::simd::force_scalar_bink2().store(false);
        bink2::simd::int_idct(coeffs, out_sse2, 8, max_zig);
        CHECK_EQ(std::memcmp(out_scal, out_sse2, sizeof(out_scal)), 0);
    }

    // 2. Muratori 16x16 half-pel: all 4 phases SSE2 vs scalar
    std::vector<uint8_t> src(64 * 64);
    for (auto& b : src) {
        b = static_cast<uint8_t>(next_rng() >> 24);
    }

    for (int hy = 0; hy < 2; ++hy) {
        for (int hx = 0; hx < 2; ++hx) {
            uint8_t dst_simd[16 * 16]{};
            uint8_t dst_scal[16 * 16]{};
            const uint8_t* sp = src.data() + 10 * 64 + 10;

            bink2::simd::muratori_16x16_scalar(sp, 64, dst_scal, 16, hx, hy);
            bink2::simd::force_scalar_bink2().store(false);
            bink2::simd::muratori_16x16(sp, 64, dst_simd, 16, hx, hy);
            CHECK_EQ(std::memcmp(dst_simd, dst_scal, sizeof(dst_simd)), 0);
        }
    }

    // 3. Bilinear 8x8 chroma: all 16 quarter-pel phases SSE2 vs scalar
    for (int fy = 0; fy < 4; ++fy) {
        for (int fx = 0; fx < 4; ++fx) {
            uint8_t dst_simd[64]{};
            uint8_t dst_scal[64]{};
            const uint8_t* sp = src.data() + 10 * 64 + 10;

            bink2::simd::bilinear_8x8_scalar(sp, 64, dst_scal, 8, fx, fy);
            bink2::simd::force_scalar_bink2().store(false);
            bink2::simd::bilinear_8x8(sp, 64, dst_simd, 8, fx, fy);
            CHECK_EQ(std::memcmp(dst_simd, dst_scal, sizeof(dst_simd)), 0);
        }
    }

    // 4. calc_average8_u8: SSE2 vs scalar
    const int32_t avg_scal = bink2::simd::calc_average8_u8_scalar(src.data() + 5 * 64 + 7, 64);
    bink2::simd::force_scalar_bink2().store(false);
    const int32_t avg_simd = bink2::simd::calc_average8_u8(src.data() + 5 * 64 + 7, 64);

    CHECK_EQ(avg_simd, avg_scal);
}

BINK2_TEST(bink2_setup_slices_geometry) {
    bink2::Slices s{};

    // 1080p KB2n with 4 slices (open_flags & 3 == 2)
    bink2::bink2_setup_slices(bink2::marker::kBink27n, 2u, 1920, 1080, s);
    CHECK_EQ(s.slice_count, 4u);
    CHECK_EQ(s.slices[3], 1088u);  // align32(1080)
    CHECK(
        s.slices[0] > 0 && s.slices[0] < s.slices[1] && s.slices[1] < s.slices[2]
        && s.slices[2] < s.slices[3]);
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK_EQ(s.slices[i] % 32u, 0u);
    }

    // 720p KB2n with 8 slices (open_flags & 3 == 3)
    bink2::bink2_setup_slices(bink2::marker::kBink27n, 3u, 1280, 720, s);
    CHECK_EQ(s.slice_count, 8u);
    CHECK_EQ(s.slices[7], 736u);  // align32(720)

    // Small height (< 128) -> 1 slice
    bink2::bink2_setup_slices(bink2::marker::kBink27n, 3u, 128, 64, s);
    CHECK_EQ(s.slice_count, 1u);
    CHECK_EQ(s.slices[0], 64u);
}

BINK2_TEST(bink2_end_to_end_sync_vs_async_multislice_and_seeking) {
    // 128x160 KB2n with 4 slices (flags & 3 == 2), Alpha, Bink 2.5+ (0x40000), NewClamp (0x20000),
    // and dc_thresh=32 -> tests multi-slice async vs single-threaded bit-exactness across
    // I + P frames!
    const uint32_t w = 128;
    const uint32_t h = 160;  // >= 128 -> 4 slices!
    const uint32_t hdr_flags =
        2u | static_cast<uint32_t>(bink2::OpenFlags::Alpha | bink2::OpenFlags::YCrCbNew);
    bink2::Slices slices{};
    bink2::bink2_setup_slices(bink2::marker::kBink27n, hdr_flags, w, h, slices);
    CHECK_EQ(slices.slice_count, 4u);

    // Frame 1: Keyframe (Bink 2.5+)
    const uint32_t pkt_flags_25 = 0x2000u | 0x20000u | 0x40000u | 32u;
    // Frame 2: Inter P-frame (pre-Bink 2.5 to also exercise s16 residual blur!)
    const uint32_t pkt_flags_23 = 0x2000u | 0x20000u | 32u;
    // Frame 3: Inter P-frame (Bink 2.5+ with constant alpha = 0x77!)
    const uint32_t pkt_flags_ca = 0x2000u | 0x20000u | 0x40000u | 0x80000u | (0x77u << 24) | 32u;

    auto f0 = build_bink2_intra_packet(w, h, slices, pkt_flags_25, true, false, 0);
    auto f1 = build_bink2_inter_packet(w, h, slices, pkt_flags_23, true, false);
    auto f2 = build_bink2_inter_packet(w, h, slices, pkt_flags_ca, true, false);

    auto bk2 = build_bink2_container(
        bink2::marker::kBink27n,
        w,
        h,
        hdr_flags,
        {f0, f1, f2},
        {true, false, false});

    // 1. Decode synchronously (single-threaded)
    bink2::OpenOptions opts{};
    opts.open_flags = bink2::OpenFlags::Alpha;
    auto dec_sync_r = bink2::BinkDecoder::open_from_memory(bk2, opts);
    CHECK(dec_sync_r.has_value());
    auto& ds = **dec_sync_r;
    CHECK(ds.is_bink2());
    CHECK(ds.has_alpha());
    CHECK_EQ(ds.slices().slice_count, 4u);

    // 2. Decode asynchronously across 4 worker threads!
    for (uint32_t t = 0; t < 4; ++t) {
        CHECK(bink2::AsyncPool::instance().start_thread(t).has_value());
    }

    const std::array<uint32_t, 4> threads = {0, 1, 2, 3};
    auto dec_async_r = bink2::BinkDecoder::open_from_memory(bk2, opts);
    CHECK(dec_async_r.has_value());
    auto& da = **dec_async_r;

    std::vector<uint8_t> frame2_sync_y(w * h);

    for (int f = 0; f < 3; ++f) {
        CHECK(ds.do_frame().has_value());
        CHECK(da.do_frame_async_multi(threads).has_value());
        auto wr = da.do_frame_async_wait(-1);
        CHECK(wr.has_value() && *wr);

        const auto& ps = ds.active_frame_planes();
        const auto& pa = da.active_frame_planes();

        for (uint32_t py = 0; py < h; ++py) {
            CHECK_EQ(std::memcmp(ps.y.row(py), pa.y.row(py), w), 0);
            CHECK_EQ(std::memcmp(ps.alpha.row(py), pa.alpha.row(py), w), 0);
            if (f == 2) {
                // Constant alpha frame must have 0x77 everywhere!
                for (uint32_t px = 0; px < w; ++px) {
                    CHECK_EQ(ps.alpha.row(py)[px], uint8_t{0x77});
                }
                std::memcpy(frame2_sync_y.data() + py * w, ps.y.row(py), w);
            }
        }

        for (uint32_t py = 0; py < h / 2; ++py) {
            CHECK_EQ(std::memcmp(ps.cr.row(py), pa.cr.row(py), w / 2), 0);
            CHECK_EQ(std::memcmp(ps.cb.row(py), pa.cb.row(py), w / 2), 0);
        }

        ds.next_frame();
        da.next_frame();
    }

    // 3. Test accurate seek (`goto_frame(3)`) reproduces Frame 3 bit-identically!
    CHECK_EQ(ds.get_key_frame(3, bink2::KeyFrameFlags::Previous), 1u);
    CHECK(ds.goto_frame(3, bink2::GotoFlags::Accurate).has_value());
    CHECK(ds.do_frame().has_value());
    const auto& p_seek = ds.active_frame_planes();

    for (uint32_t py = 0; py < h; ++py) {
        CHECK_EQ(std::memcmp(p_seek.y.row(py), frame2_sync_y.data() + py * w, w), 0);
    }

    bink2::AsyncPool::instance().stop_all();
}

BINK2_TEST(bink2_threads_do_not_change_the_pictures) {
    // Slices of one to five rows of superblocks: the thin ones have no row of blocks that
    // can be deblocked without the slices next to them.
    constexpr std::array<uint32_t, 7> all_threads = {0, 1, 2, 3, 4, 5, 6};
    for (const uint32_t t : all_threads) {
        CHECK(bink2::AsyncPool::instance().start_thread(t).has_value());
    }

    const uint32_t w = 96;
    uint32_t noise = 1;

    for (const uint32_t h : {128u, 176u, 256u, 272u, 336u, 512u, 1072u}) {
        for (const uint32_t slice_flags : {1u, 2u, 3u}) {
            const uint32_t flags = slice_flags
                | static_cast<uint32_t>(bink2::OpenFlags::Alpha | bink2::OpenFlags::YCrCbNew);
            bink2::Slices slices{};
            bink2::bink2_setup_slices(bink2::marker::kBink27n, flags, w, h, slices);

            const uint32_t packet_flags = 0x2000u | 0x20000u | 0x40000u | 32u;
            const auto key = build_bink2_intra_packet(w, h, slices, packet_flags, true, false, 0);
            const auto next = build_bink2_inter_packet(w, h, slices, packet_flags, true, false);
            // Bad data can give other pictures, since a thread that decodes several slices
            // goes on where the last one ended, and not where the header says.
            auto bad = next;
            for (size_t i = bad.size() / 2; i < bad.size(); ++i) {
                bad[i] = static_cast<uint8_t>((noise = noise * 1664525u + 1013904223u) >> 24);
            }

            const auto file = build_bink2_container(
                bink2::marker::kBink27n,
                w,
                h,
                flags,
                {key, next, next, bad},
                {true, false, false, false});

            bink2::OpenOptions options;
            options.open_flags = bink2::OpenFlags::Alpha;
            const auto alone = bink2::BinkDecoder::open_from_memory(file, options);
            CHECK(alone.has_value());
            std::vector<std::unique_ptr<bink2::BinkDecoder>> others;
            for (size_t n = 1; n <= all_threads.size(); n += 2) {
                auto other = bink2::BinkDecoder::open_from_memory(file, options);
                CHECK(other.has_value());
                others.push_back(std::move(*other));
            }

            for (int f = 0; f < 4; ++f) {
                const bool is_done = (*alone)->do_frame().has_value();
                CHECK(is_done || f == 3);
                for (size_t i = 0; i < others.size(); ++i) {
                    bink2::BinkDecoder& other = *others[i];
                    const bool is_started =
                        other.do_frame_async_multi(std::span(all_threads).first(2 * i + 1))
                            .has_value();
                    if (is_started) {
                        CHECK(other.do_frame_async_wait(-1).has_value() || f == 3);
                    }
                    CHECK(is_started || f == 3);
                    if (f == 3) {
                        continue;
                    }

                    const bink2::FramePlaneSet& a = (*alone)->active_frame_planes();
                    const bink2::FramePlaneSet& b = other.active_frame_planes();
                    for (uint32_t y = 0; y < h; ++y) {
                        CHECK_EQ(std::memcmp(a.y.row(y), b.y.row(y), w), 0);
                        CHECK_EQ(std::memcmp(a.alpha.row(y), b.alpha.row(y), w), 0);
                    }

                    for (uint32_t y = 0; y < h / 2; ++y) {
                        CHECK_EQ(std::memcmp(a.cr.row(y), b.cr.row(y), w / 2), 0);
                        CHECK_EQ(std::memcmp(a.cb.row(y), b.cb.row(y), w / 2), 0);
                    }

                    other.next_frame();
                }

                (*alone)->next_frame();
            }
        }
    }

    bink2::AsyncPool::instance().stop_all();
}

BINK2_TEST(bink2_partial_720p_height_hdr_and_gpu_export) {
    // 64x48 (48 % 32 == 16 -> partial bottom superblock just like 720p!) + HDR H-plane!
    const uint32_t w = 64;
    const uint32_t h = 48;
    const uint32_t hdr_flags = static_cast<uint32_t>(bink2::OpenFlags::Hdr);
    bink2::Slices slices{};
    bink2::bink2_setup_slices(bink2::marker::kBink27n, hdr_flags, w, h, slices);
    CHECK_EQ(slices.slice_count, 1u);

    const uint32_t pkt_flags = 0x2000u | 0x20000u | 0x40000u | 24u;
    auto f0 = build_bink2_intra_packet(w, h, slices, pkt_flags, false, true, 1);
    auto f1 = build_bink2_inter_packet(w, h, slices, pkt_flags, false, true);

    auto bk2 =
        build_bink2_container(bink2::marker::kBink27n, w, h, hdr_flags, {f0, f1}, {true, false});

    // 1. CPU decode with HDR H-plane
    auto dec_cpu_r = bink2::BinkDecoder::open_from_memory(bk2);
    CHECK(dec_cpu_r.has_value());
    auto& dc = **dec_cpu_r;
    CHECK(dc.has_hdr());
    CHECK_EQ(dc.frame_buffers().ya_height, 48u);
    CHECK(dc.do_frame().has_value());
    CHECK(dc.active_frame_planes().hdr.buffer != nullptr);

    // Blitter must refuse BINKHDR frames (returns true = skipped)
    std::vector<uint8_t> dummy(w * h * 4);
    auto br = dc.copy_to_buffer(
        dummy.data(),
        static_cast<int32_t>(w * 4),
        h,
        0,
        0,
        bink2::SurfaceFormat::RGBA32);
    CHECK(br.has_value() && *br);

    // Mutual exclusion: registering GPU buffers when CPU buffers are registered MUST fail!
    bink2::GPUDataBuffers dummy_gpu{};
    CHECK(!dc.register_gpu_data_buffers(&dummy_gpu).has_value());

    // 2. GPU data buffer export path (open with OpenFlags::NoFrameBuffers)
    bink2::OpenOptions gpu_opts{};
    gpu_opts.open_flags = bink2::OpenFlags::NoFrameBuffers;
    auto dec_gpu_r = bink2::BinkDecoder::open_from_memory(bk2, gpu_opts);
    CHECK(dec_gpu_r.has_value());
    auto& dg = **dec_gpu_r;

    auto ginfo = dg.get_gpu_data_buffers_info();
    CHECK(ginfo.has_value());
    CHECK_EQ(ginfo->buffer_width, 64u);
    CHECK_EQ(ginfo->buffer_height, 48u);
    CHECK(ginfo->ac_buf_size[4] > 0);  // H plane AC buffer allocated!

    bink2::OwnedGPUDataBuffers owned_gpu;
    owned_gpu.buffers = *ginfo;
    CHECK(owned_gpu.allocate(dg.slices().slice_count));
    CHECK(dg.register_gpu_data_buffers(&owned_gpu.buffers).has_value());

    // Decode Intra frame into GPU buffers
    CHECK(dg.do_frame().has_value());
    CHECK_EQ(owned_gpu.buffers.has_data_been_decoded, 1);
    CHECK_EQ(owned_gpu.buffers.dc_threshold, 24u * 8u);
    CHECK((owned_gpu.buffers.flags & bink2::gpu_flags::kBink25) != 0);
    CHECK((owned_gpu.buffers.flags & bink2::gpu_flags::kNewClamp) != 0);
    CHECK((owned_gpu.buffers.top_flag[0] & 1u) != 0);
    // Intra block 0 has AC coeff -> offset table entry 0 must point into AC payload!
    const uint32_t sb0_ac_off = reinterpret_cast<const uint32_t*>(owned_gpu.buffers.ac[0])[0];
    CHECK(sb0_ac_off > 0);
    CHECK(owned_gpu.buffers.ac_ranges[0][0].size > 0);

    // Decode Inter P-frame into GPU buffers
    dg.next_frame();
    CHECK(dg.do_frame().has_value());
    CHECK_EQ(owned_gpu.buffers.has_data_been_decoded, 1);
}

BINK2_TEST(c_api_end_to_end) {
    const uint32_t w = 64;
    const uint32_t h = 32;
    const uint32_t hdr_flags = static_cast<uint32_t>(bink2::OpenFlags::YCrCbNew);
    bink2::Slices slices{};
    bink2::bink2_setup_slices(bink2::marker::kBink27n, hdr_flags, w, h, slices);
    const uint32_t pkt_flags = 0x2000u | 0x20000u | 0x40000u | 16u;
    auto f0 = build_bink2_intra_packet(w, h, slices, pkt_flags, false, false, 0);

    auto bk2 = build_bink2_container(bink2::marker::kBink27n, w, h, hdr_flags, {f0}, {true});

    Bink2HBINK h_bink = bink2_open_from_memory(bk2.data(), bk2.size(), nullptr);
    CHECK(h_bink != nullptr);
    CHECK_EQ(bink2_get_width(h_bink), w);
    CHECK_EQ(bink2_get_height(h_bink), h);
    CHECK_EQ(bink2_is_bink2(h_bink), 1);
    CHECK_EQ(bink2_do_frame(h_bink), 1);

    std::vector<uint8_t> rgba(w * h * 4, 0);
    CHECK_EQ(
        bink2_copy_to_buffer(
            h_bink,
            rgba.data(),
            static_cast<int32_t>(w * 4),
            h,
            0,
            0,
            static_cast<uint32_t>(bink2::SurfaceFormat::RGBA32)),
        0);

    Bink2Summary sum{};
    bink2_get_summary(h_bink, &sum);
    CHECK_EQ(sum.total_played_frames, 1u);
    CHECK_EQ(sum.width, w);

    const char* srt = "1\n00:00:00,000 --> 00:00:02,000\nHello C API\n\n";
    CHECK_EQ(bink2_load_subtitles_memory(h_bink, srt, std::strlen(srt)), 1);
    Bink2SubtitleCue cue{};
    CHECK_EQ(bink2_current_subtitle(h_bink, nullptr, &cue), 1);
    CHECK(std::strcmp(cue.text, "Hello C API") == 0);

    CHECK(bink2_get_platform_info(0) >= 1u);
    CHECK(bink2_logo_address() != nullptr);

    bink2_close(h_bink);
}

BINK2_TEST(bink2_dc_blur_diagonal_fallback_and_disk_file_open) {
    // 1. Verify DC blur diagonal fallback to W/E (NOT C!):
    // Center C = 1000, W = 1040 (within thresh=80 -> accepted), E = 960 (accepted),
    // NW = 0x0000 (non-intra -> rejected -> MUST fall back to W=1040, NOT C=1000!),
    // N = 1000, S = 1000, NE = 0x0000 (falls back to E=960), SW = 0x0000 (W), SE = 0x0000 (E).
    uint16_t g[3][3] = {
        {0x0000u, static_cast<uint16_t>(0xE000u | 1000u), 0x0000u},
        {static_cast<uint16_t>(0xE000u | 1040u),
         static_cast<uint16_t>(0xE000u | 1000u),
         static_cast<uint16_t>(0xE000u | 960u)},
        {0x0000u, static_cast<uint16_t>(0xE000u | 1000u), 0x0000u},
    };
    uint8_t blk_diag_fallback[64]{};

    bink2::simd::dc_blur_scalar(blk_diag_fallback, 8, g, 80);

    // Compare against explicitly setting NW/SW = W and NE/SE = E: must be 100% IDENTICAL!
    uint16_t g_explicit[3][3] = {
        {static_cast<uint16_t>(0xE000u | 1040u),
         static_cast<uint16_t>(0xE000u | 1000u),
         static_cast<uint16_t>(0xE000u | 960u)},
        {static_cast<uint16_t>(0xE000u | 1040u),
         static_cast<uint16_t>(0xE000u | 1000u),
         static_cast<uint16_t>(0xE000u | 960u)},
        {static_cast<uint16_t>(0xE000u | 1040u),
         static_cast<uint16_t>(0xE000u | 1000u),
         static_cast<uint16_t>(0xE000u | 960u)},
    };
    uint8_t blk_explicit[64]{};

    bink2::simd::dc_blur_scalar(blk_explicit, 8, g_explicit, 80);
    CHECK_EQ(std::memcmp(blk_diag_fallback, blk_explicit, 64), 0);

    // Left edge (x=0) should be brighter than right edge (x=7) since W=1040 > E=960.
    CHECK(blk_diag_fallback[0] > blk_diag_fallback[7]);

    // 2. Write a synthetic .bk2 file to /tmp and open via BinkDecoder::open (FileIO ring path)!
    const uint32_t w = 64;
    const uint32_t h = 64;
    const uint32_t hdr_flags =
        static_cast<uint32_t>(bink2::OpenFlags::CustomColorSpace | bink2::OpenFlags::WillLoop);
    bink2::Slices slices{};
    bink2::bink2_setup_slices(bink2::marker::kBink27n, hdr_flags, w, h, slices);

    const uint32_t pkt_flags = 0x2000u | 0x20000u | 0x40000u | 16u;
    auto f0 = build_bink2_intra_packet(w, h, slices, pkt_flags, false, false, 3);
    auto f1 = build_bink2_inter_packet(w, h, slices, pkt_flags, false, false);

    auto bk2 =
        build_bink2_container(bink2::marker::kBink27n, w, h, hdr_flags, {f0, f1}, {true, false});

    const std::string path = "/tmp/bink2dec_e2e_test.bk2";
    {
        std::ofstream ofs(path, std::ios::binary);
        ofs.write(
            reinterpret_cast<const char*>(bk2.data()),
            static_cast<std::streamsize>(bk2.size()));
    }

    auto dec_disk = bink2::BinkDecoder::open(path);
    auto dec_mem = bink2::BinkDecoder::open_from_memory(bk2);
    CHECK(dec_disk.has_value() && dec_mem.has_value());

    for (int f = 0; f < 2; ++f) {
        CHECK((*dec_disk)->do_frame().has_value());
        CHECK((*dec_mem)->do_frame().has_value());
        const auto& pd = (*dec_disk)->active_frame_planes();
        const auto& pm = (*dec_mem)->active_frame_planes();

        for (uint32_t py = 0; py < h; ++py) {
            CHECK_EQ(std::memcmp(pd.y.row(py), pm.y.row(py), w), 0);
        }

        (*dec_disk)->next_frame();
        (*dec_mem)->next_frame();
    }

    std::remove(path.c_str());
}
