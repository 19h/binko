#include "video/bink2/encoder/inter_plane.hpp"

#include "video/bink2/decoder_simd.hpp"
#include "video/bink2/decoder_tables.hpp"
#include "video/bink2/encoder_tables.hpp"

#include <algorithm>
#include <array>
#include <cstdint>

namespace bink2::encoder_detail {

using namespace detail;

// Encodes one residual plane (MDCT) for an inter SB. `rdct` is the forward DCT
// of (source - prediction); `pred_sb` holds the 32x32 / 16x16 prediction.
InterPlaneCand encode_inter_plane_candidate(
    const PlaneDct& rdct,
    const uint8_t* src_base,
    int src_stride,
    const uint8_t* weight_base,
    const uint8_t* pred_sb,
    int pred_stride,
    bool chroma,
    int plane,
    int vis_w,
    int vis_h,
    int sb_x,
    int sb_y,
    uint8_t edge_byte,
    int q,
    uint32_t prev_ctrl,
    double lambda_sb,
    double plane_x,
    double dist_scale,
    const int32_t prem[4][4]) {
    InterPlaneCand out;
    PlaneCand& pc = out.pc;
    pc.plane = plane;
    pc.quads = chroma ? 1 : 4;
    pc.chroma = chroma;
    pc.luma_like = !chroma;
    pc.edge_byte = edge_byte;
    pc.lambda = lambda_sb;
    pc.plane_x = plane_x;
    pc.dist_scale = dist_scale;

    for (int qi = 0; qi < pc.quads; ++qi) {
        for (int sub = 0; sub < 4; ++sub) {
            pc.premetric[qi][sub] = prem[qi][sub];
        }
    }

    std::array<float, 16> dc_in{};

    for (int qi = 0; qi < pc.quads; ++qi) {
        for (int b = 0; b < 4; ++b) {
            dc_in[qi * 4 + b] = rdct.q[qi].c[0][b];
        }
    }

    static const int kNoNb[9]{};
    pc.dc = encode_dc_block(
        dc_in.data(),
        pc.quads,
        kNoNb,
        kB2PredTables[0],
        q,
        dist_scale,
        edge_byte,
        /*inter=*/true);

    double mode_cost[2]{0.0, 0.0};
    uint8_t mbufs[2][1024]{};

    for (int qi = 0; qi < pc.quads; ++qi) {
        QuantQuad qq;

        quantize_quadrant(rdct.q[chroma ? 0 : qi], q, kB2WeightInter, qq);

        const uint8_t* src_q = src_base + 16 * (qi & 1) + 16 * (qi >> 1) * src_stride;
        DistParams dp;
        dp.plane = plane;
        dp.quadrant = qi;
        dp.edge_byte = edge_byte;
        dp.src_stride = src_stride;
        dp.src_quad = src_q;
        dp.src_premetric = prem[qi];
        if (weight_base != nullptr) {
            dp.weight = weight_base + (src_q - src_base);
        }

        int32_t dcq[4];
        for (int b = 0; b < 4; ++b) {
            dcq[b] = pc.dc.dc[qi * 4 + b];
        }

        const uint8_t* pred_q =
            pred_sb + (chroma ? 0 : (16 * (qi & 1) + 16 * (qi >> 1) * pred_stride));

        bool edge = false;
        double px = plane_x;
        double ds = dist_scale;

        if (!chroma) {
            if ((1u << qi) & edge_byte) {
                if (edge_byte != 15) {
                    px *= kB2EdgeWeight;
                    ds *= kB2EdgeWeight;
                }
                edge = true;
            }
        } else {
            edge = (edge_byte == 15);
        }

        const int stride = chroma ? 16 : 32;
        const int at = chroma ? 0 : (qi & 1) * 16 + (qi >> 1) * 16 * stride;
        const QuadrantInput in{
            qq,
            rdct.q[qi],
            kB2WeightInter,
            kBink2InterScaleT,
            q,
            chroma,
            edge,
            px,
            ds,
            sb_x + 16 * (qi & 1),
            sb_y + 16 * (qi >> 1),
            vis_w,
            vis_h,
            dcq,
            dp,
            pred_q,
            pred_stride};

        QuadrantResult results[2];
        choose_coefficients(in, results, {mbufs[0] + at, mbufs[1] + at}, stride);
        for (int mode = 0; mode < 2; ++mode) {
            pc.out_mode[mode][qi] = results[mode].out;
            pc.quad_bits[mode][qi] = results[mode].bits;
            pc.quad_dist[mode][qi] = results[mode].distortion;
            mode_cost[mode] += results[mode].cost_delta;
        }
    }

    const int mode = (mode_cost[0] > mode_cost[1]) ? 1 : 0;
    pc.chosen_mode = mode;
    for (int qi = 0; qi < pc.quads; ++qi) {
        pc.out[qi] = pc.out_mode[mode][qi];
    }

    uint32_t target = 0;
    for (int qi = 0; qi < pc.quads; ++qi) {
        target |= pc.out[qi].flags << (4 * qi);
    }

    pc.target_ctrl = target;
    BitVec cb;

    if (!chroma) {
        write_4ctrl(cb, prev_ctrl, target, true);
    } else {
        write_1ctrl(cb, prev_ctrl, target);
    }
    pc.control_bits = cb;
    pc.header_bits = cb;
    pc.header_bits.append(pc.dc.bits);

    int ac = 0;

    for (int qi = 0; qi < pc.quads; ++qi) {
        ac += pc.quad_bits[mode][qi];
    }
    pc.ac_bits = ac;
    pc.plane_bits = static_cast<int>(pc.header_bits.size()) + ac;

    float pd = 0.0f;

    for (int qi = 0; qi < pc.quads; ++qi) {
        pd = pd + pc.quad_dist[mode][qi];
    }
    pc.plane_dist = pd;

    int ac_metric = 4;

    for (int qi = 0; qi < pc.quads; ++qi) {
        uint32_t fl = pc.out[qi].flags;
        for (int b = 0; b < 4; ++b) {
            if (fl & (1u << b)) {
                ac_metric += 2 * std::popcount(pc.out[qi].masks[b] & ~1ULL) + 8;
            }
        }
    }

    pc.raw_metric = (ac_metric + 3) & ~3;

    out.raw_metric = pc.raw_metric;
    out.bits = pc.plane_bits;
    out.dist = pc.plane_dist;
    const int sz = chroma ? 256 : 1024;
    std::copy_n(mbufs[mode], sz, out.recon);

    // Inter blocks carry no intra deblock info (decoder zeroes the grid).

    return out;
}

// Gathers intra DC neighbor predictors for an intra SB inside an inter frame,
// exactly following the decoder's stored-DC vs calc_average8 rules.
void gather_intra_nb(
    const ReconPlane& plane,
    bool chroma,
    int sb_x,
    int sb_y,
    bool is_slice_top,
    bool repeat_left,
    int32_t left[4],
    int32_t up[4],
    int32_t& up_left,
    int nb[9],
    std::array<uint8_t, 16>& table) {
    std::fill(nb, nb + 9, 0);

    if (!chroma) {
        const uint32_t bx0 = sb_x * 4;
        const uint32_t by0 = sb_y * 4;
        const uint32_t px = sb_x * 32;
        const uint32_t py = sb_y * 32;

        if (sb_x > 0) {
            const uint16_t w0 = plane.info[by0 * plane.blocks_w + (bx0 - 1)];

            if (w0 & 0x8000u) {
                for (int r = 0; r < 4; ++r) {
                    left[r] = static_cast<int16_t>(
                                  plane.info[(by0 + r) * plane.blocks_w + (bx0 - 1)] << 4)
                        >> 4;
                }
            } else {
                for (int r = 0; r < 4; ++r) {
                    left[r] = (repeat_left && r >= 2) ? left[r - 2]
                                                      : simd::calc_average8_u8_scalar(
                                                            plane.row(py + r * 8) + (px - 8),
                                                            plane.stride);
                }
            }
        }

        if (!is_slice_top) {
            const uint16_t wu = plane.info[(by0 - 1) * plane.blocks_w + bx0];

            if (wu & 0x8000u) {
                for (int c = 0; c < 4; ++c) {
                    up[c] = static_cast<int16_t>(
                                plane.info[(by0 - 1) * plane.blocks_w + (bx0 + c)] << 4)
                        >> 4;
                }
            } else {
                for (int c = 0; c < 4; ++c) {
                    up[c] =
                        simd::calc_average8_u8_scalar(plane.row(py - 8) + px + c * 8, plane.stride);
                }
            }

            if (sb_x > 0) {
                const uint16_t wul = plane.info[(by0 - 1) * plane.blocks_w + (bx0 - 1)];
                if (wul & 0x8000u) {
                    up_left = static_cast<int16_t>(wul << 4) >> 4;
                } else {
                    up_left =
                        simd::calc_average8_u8_scalar(plane.row(py - 8) + (px - 8), plane.stride);
                }
            }
        }

        nb[0] = left[0];
        nb[1] = left[1];
        nb[2] = left[2];
        nb[3] = left[3];
        nb[4] = up[0];
        nb[5] = up[1];
        nb[6] = up[2];
        nb[7] = up[3];
        nb[8] = up_left;
        const bool hl = sb_x > 0;
        const bool hu = !is_slice_top;

        table = (!hl && !hu) ? kB2PredTables[0]
            : (!hl && hu)    ? kB2PredTables[1]
            : (hl && !hu)    ? kB2PredTables[2]
                             : kB2PredTables[3];
    } else {
        const uint32_t bx0 = sb_x * 2;
        const uint32_t by0 = sb_y * 2;
        const uint32_t px = sb_x * 16;
        const uint32_t py = sb_y * 16;

        if (sb_x > 0) {
            const uint16_t w0 = plane.info[by0 * plane.blocks_w + (bx0 - 1)];

            if (w0 & 0x8000u) {
                left[0] =
                    static_cast<int16_t>(plane.info[(by0 + 0) * plane.blocks_w + (bx0 - 1)] << 4)
                    >> 4;
                left[1] =
                    static_cast<int16_t>(plane.info[(by0 + 1) * plane.blocks_w + (bx0 - 1)] << 4)
                    >> 4;
            } else {
                left[0] = simd::calc_average8_u8_scalar(plane.row(py) + (px - 8), plane.stride);
                left[1] = repeat_left
                    ? left[0]
                    : simd::calc_average8_u8_scalar(plane.row(py + 8) + (px - 8), plane.stride);
            }
        }

        if (!is_slice_top) {
            const uint16_t wu = plane.info[(by0 - 1) * plane.blocks_w + bx0];

            if (wu & 0x8000u) {
                up[0] =
                    static_cast<int16_t>(plane.info[(by0 - 1) * plane.blocks_w + (bx0 + 0)] << 4)
                    >> 4;
                up[1] =
                    static_cast<int16_t>(plane.info[(by0 - 1) * plane.blocks_w + (bx0 + 1)] << 4)
                    >> 4;
            } else {
                up[0] = simd::calc_average8_u8_scalar(plane.row(py - 8) + px, plane.stride);
                up[1] = simd::calc_average8_u8_scalar(plane.row(py - 8) + px + 8, plane.stride);
            }

            if (sb_x > 0) {
                const uint16_t wul = plane.info[(by0 - 1) * plane.blocks_w + (bx0 - 1)];
                if (wul & 0x8000u) {
                    up_left = static_cast<int16_t>(wul << 4) >> 4;
                } else {
                    up_left =
                        simd::calc_average8_u8_scalar(plane.row(py - 8) + (px - 8), plane.stride);
                }
            }
        }

        nb[0] = left[0];
        nb[1] = left[1];
        nb[4] = up[0];
        nb[5] = up[1];
        nb[8] = up_left;
        const bool hl = sb_x > 0;
        const bool hu = !is_slice_top;

        table = (!hl && !hu) ? kB2PredTables[0]
            : (!hl && hu)    ? kB2PredTables[1]
            : (hl && !hu)    ? kB2PredTables[2]
                             : kB2PredTables[3];
    }
}

void build_intra_info(const PlaneCand& pc, uint16_t info[16]) {
    for (int qi = 0; qi < pc.quads; ++qi) {
        for (int b = 0; b < 4; ++b) {
            const int idx = qi * 4 + b;
            int nz = 0;

            if (pc.out[qi].flags & (1u << b)) {
                nz = std::popcount(pc.out[qi].masks[b] & ~1ULL);
            }

            const uint16_t sparsity =
                static_cast<uint16_t>(((nz == 0) + (nz < 4) + (nz < 8)) << 13);
            info[idx] = static_cast<uint16_t>(
                0x8000u | (static_cast<uint16_t>(pc.dc.dc[idx]) & 0x1FFFu) | sparsity);
        }
    }
}

void store_info_grid(
    ReconPlane& plane,
    bool chroma,
    int sb_x,
    int sb_y,
    const uint16_t info[16],
    bool zero) {
    if (!chroma) {
        const uint32_t bx0 = sb_x * 4;
        const uint32_t by0 = sb_y * 4;
        const uint32_t blocks_w = plane.blocks_w;

        for (int r = 0; r < 4; ++r) {
            const uint32_t grid_row = (by0 + r) * blocks_w + bx0;

            for (int c = 0; c < 4; ++c) {
                const int idx = ((r & 2) << 2) | ((c & 2) << 1) | ((r & 1) << 1) | (c & 1);
                plane.info[grid_row + c] = zero ? 0 : info[idx];
            }
        }
    } else {
        const uint32_t bx0 = sb_x * 2;
        const uint32_t by0 = sb_y * 2;
        const uint32_t blocks_w = plane.blocks_w;

        for (int b = 0; b < 4; ++b) {
            const int r = b >> 1;
            const int c = b & 1;
            plane.info[(by0 + r) * blocks_w + (bx0 + c)] = zero ? 0 : info[b];
        }
    }
}

void mtf_encode_type(BitVec& bw, const uint8_t mtf[4], int type, int& len_out) {
    int pos = 0;

    for (int i = 0; i < 4; ++i) {
        if (mtf[i] == type) {
            pos = i;
            break;
        }
    }

    if (pos == 0) {
        bw.put_bit(true);
        len_out = 1;
    } else if (pos == 1) {
        bw.put_bit(false);
        bw.put_bit(true);
        len_out = 2;
    } else if (pos == 2) {
        bw.put_bit(false);
        bw.put_bit(false);
        bw.put_bit(false);
        len_out = 3;
    } else {
        bw.put_bit(false);
        bw.put_bit(false);
        bw.put_bit(true);
        len_out = 3;
    }
}

void mtf_update_type(uint8_t mtf[4], int type) {
    int pos = 0;

    for (int i = 0; i < 4; ++i) {
        if (mtf[i] == type) {
            pos = i;
            break;
        }
    }

    if (pos == 1) {
        std::swap(mtf[0], mtf[1]);
    } else if (pos == 2) {
        std::swap(mtf[1], mtf[2]);
    } else if (pos == 3) {
        std::swap(mtf[2], mtf[3]);
    }
}

int mtf_type_len(const uint8_t mtf[4], int type) {
    for (int i = 0; i < 4; ++i) {
        if (mtf[i] == type) {
            return i == 0 ? 1 : (i == 1 ? 2 : 3);
        }
    }

    return 3;
}

}  // namespace bink2::encoder_detail
