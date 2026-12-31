#pragma once

// Shared Bink 2 encoder helpers for inter-frame reconstruction, motion vectors,
// motion compensation and motion search.

#include "video/bink2/encoder/transform.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace bink2::encoder_detail {

// ---------------------------------------------------------------------------
// Inter-frame helpers: reconstruction, motion compensation, motion search
// ---------------------------------------------------------------------------
struct ReconPlane {
    uint32_t width{0};
    uint32_t height{0};
    uint32_t stride{0};
    uint32_t blocks_w{0};
    std::vector<uint8_t> pix;
    std::vector<uint16_t> info;  // per 8x8 block, luma grid (4x4 per SB)

    void allocate(uint32_t w, uint32_t h, uint32_t blocks_w_pad, uint32_t blocks_h_pad) {
        width = w;
        height = h;
        stride = w;
        blocks_w = blocks_w_pad;
        pix.assign(static_cast<size_t>(w) * h, 0);
        info.assign(static_cast<size_t>(blocks_w_pad) * blocks_h_pad, 0);
    }

    [[nodiscard]] uint8_t* row(uint32_t y) noexcept {
        return pix.data() + static_cast<size_t>(y) * stride;
    }

    [[nodiscard]] const uint8_t* row(uint32_t y) const noexcept {
        return pix.data() + static_cast<size_t>(y) * stride;
    }
};

struct SBMV4 {
    int32_t q[4][2]{};
};

void prepare_mvs_enc(
    const SBMV4& rel,
    uint32_t sb_x_px,
    uint32_t sb_y_px,
    uint32_t ya_w,
    uint32_t ya_h,
    int32_t abs_mv[4][2]) noexcept;

void predict_mvs_enc(
    SBMV4& cur,
    const SBMV4* left,
    const SBMV4* up,
    const SBMV4* up_left,
    bool is_slice_top,
    bool is_x0) noexcept;

void encode_mv_values(
    BitVec& bw,
    const SBMV4& desired,
    const SBMV4* left,
    const SBMV4* up,
    const SBMV4* up_left,
    bool is_slice_top,
    bool is_x0,
    bool& single_out);

// Motion-compensated prediction of one 32x32 (luma-like) or 16x16 (chroma) SB
// from `prev`, written into `out` with stride 32 / 16.
void mocomp_pred_sb(
    const PaddedPlane& prev,
    bool chroma,
    const int32_t abs_mv[4][2],
    uint8_t* out,
    int out_stride) noexcept;

void copy_skip_sb(
    const PaddedPlane& prev,
    bool chroma,
    uint32_t sbx,
    uint32_t sby,
    uint8_t* out) noexcept;

struct MotionResult {
    SBMV4 rel{};
    bool ok{false};
};

// Planes a superblock is matched against. RAD searches the deblocked previous
// frame; its luma-like planes use the codec's half-pel filter, chroma bilinear.
struct MotionPlanes {
    const PaddedPlane* prev[5]{};
    const PaddedPlane* src[5]{};
    int width{0};                         // 32-aligned luma width
    int height{0};                        // 16-aligned luma height
    const uint8_t* luma_weight{nullptr};  // alpha weights, or null
    const uint8_t* chroma_weight{nullptr};
};

// Four quadrant searches, then one shared vector if that is cheaper.
MotionResult search_motion_sb(
    const MotionPlanes& planes,
    uint32_t sbx,
    uint32_t sby,
    double lambda_sb,
    uint8_t edge_byte,
    const SBMV4* mv_left,
    const SBMV4* mv_up,
    const SBMV4* mv_ul);

}  // namespace bink2::encoder_detail
