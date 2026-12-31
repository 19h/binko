#pragma once

// Shared Bink 2 encoder helpers for inter residual planes, intra neighbour
// prediction, deblock information and the block type move-to-front code.

#include "video/bink2/encoder/coefficients.hpp"
#include "video/bink2/encoder/motion.hpp"
#include "video/bink2/encoder/transform.hpp"

#include <array>
#include <cstdint>

namespace bink2::encoder_detail {

struct InterPlaneCand {
    PlaneCand pc;
    uint8_t recon[1024]{};
    uint16_t info[16]{};
    int raw_metric{0};
    int bits{0};
    float dist{0.0f};
};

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
    const int32_t prem[4][4]);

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
    std::array<uint8_t, 16>& table);

void build_intra_info(const PlaneCand& pc, uint16_t info[16]);

void store_info_grid(
    ReconPlane& plane,
    bool chroma,
    int sb_x,
    int sb_y,
    const uint16_t info[16],
    bool zero);

// Simple inter-plane distortion for MO/SKIP candidates.
// Distortion of a whole-superblock prediction. RAD keeps these totals in single
// precision, so the order of the additions is part of the bitstream contract.
struct SbDistortion {
    const uint8_t* const* srcs;
    const int* strides;
    const int32_t (*prem)[4][4];
    uint8_t edge_byte;
    bool right_visible;
    bool bottom_visible;
    uint32_t sbx;
    uint32_t sby;
    const AlphaWeights& weights;

    [[nodiscard]] float quadrant(const uint8_t* pred, int plane, int qi) const {
        const bool chroma = plane == 1 || plane == 2;
        const size_t size = chroma ? 16u : 32u;
        const int stride = strides[plane];
        DistParams dp;
        dp.plane = plane;
        dp.quadrant = qi;
        dp.edge_byte = edge_byte;
        dp.src_stride = stride;
        dp.src_quad = srcs[plane] + sbx * size + sby * size * static_cast<size_t>(stride)
            + static_cast<size_t>(16 * (qi & 1)) + static_cast<size_t>(16 * (qi >> 1)) * stride;
        dp.src_premetric = prem[plane][qi];
        dp.weight = weights.quadrant(plane, sbx, sby, qi, stride);

        const int pred_stride = chroma ? 16 : 32;

        return calc_distortion(
            pred + 16 * (qi & 1) + 16 * (qi >> 1) * pred_stride,
            pred_stride,
            dp);
    }

    [[nodiscard]] bool visible(int qi) const {
        return ((qi & 1) == 0 || right_visible) && ((qi & 2) == 0 || bottom_visible);
    }

    // Y, then doubled Cr and Cb.
    [[nodiscard]] float color(const uint8_t pred[5][1024]) const {
        float total = 0.0f;

        for (int qi = 0; qi < 4; ++qi) {
            if (visible(qi) && !(edge_byte & (1u << qi))) {
                total += quadrant(pred[0], 0, qi);
            }
        }

        if (edge_byte != 15) {
            for (int plane = 1; plane <= 2; ++plane) {
                const float d = quadrant(pred[plane], plane, 0);
                total += d + d;
            }
        }

        return total;
    }

    // Alpha or HDR, visible quadrants only.
    [[nodiscard]] float extra(const uint8_t pred[5][1024], int plane) const {
        float total = quadrant(pred[plane], plane, 0);

        for (int qi = 1; qi < 4; ++qi) {
            if (visible(qi)) {
                total += quadrant(pred[plane], plane, qi);
            }
        }

        return total;
    }
};

void mtf_encode_type(BitVec& bw, const uint8_t mtf[4], int type, int& len_out);

void mtf_update_type(uint8_t mtf[4], int type);

int mtf_type_len(const uint8_t mtf[4], int type);

}  // namespace bink2::encoder_detail
