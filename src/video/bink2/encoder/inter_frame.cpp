#include "bink2/encoder/encoder.hpp"

#include "core/parallel_grid.hpp"
#include "core/runtime_math.hpp"
#include "video/bink2/encoder/coefficients.hpp"
#include "video/bink2/encoder/inter_plane.hpp"
#include "video/bink2/encoder/motion.hpp"
#include "video/bink2/encoder/rate.hpp"
#include "video/bink2/encoder/sb.hpp"
#include "video/bink2/encoder/transform.hpp"
#include "video/bink2/encoder_tables.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace bink2 {

using namespace detail;
using namespace encoder_detail;

namespace {

struct InterSBData {
    BitVec stream;
    int type{1};
    int q{0};
    std::pair<int, int> q_state{16, 16};  // what predicts the next q of intra and of inter blocks
    int bits{0};
    float dist{0.0f};
    int raw[5]{};
    SBMV4 mv{};
};

struct MdctPlanePack {
    InterPlaneCand cand[5];
    uint32_t target_ctrl[5]{};
    uint8_t recon[5][1024]{};
    uint16_t info[5][16]{};
    int raw[5]{};
    int q{0};
    bool valid{false};
    int bits{0};
    float dist{0.0f};
    bool chroma_present{true};
};

struct IntraPlanePack {
    PlaneCand cand[5];
    uint32_t target_ctrl[5]{};
    uint8_t recon[5][1024]{};
    uint16_t info[5][16]{};
    int raw[5]{};
    int q{0};
    bool valid{false};
    int bits{0};
    float dist{0.0f};
};

void write_sb_recon(
    ReconPlane& dst,
    bool chroma,
    uint32_t sbx,
    uint32_t sby,
    const uint8_t* src,
    int src_stride) {
    const uint32_t qx = sbx * (chroma ? 16u : 32u);
    const uint32_t qy = sby * (chroma ? 16u : 32u);
    const uint32_t w = chroma ? 16u : 32u;
    const uint32_t rows = (qy < dst.height) ? std::min<uint32_t>(w, dst.height - qy) : 0u;
    for (uint32_t y = 0; y < rows; ++y) {
        if (qx + w <= dst.width) {
            std::memcpy(dst.row(qy + y) + qx, src + y * src_stride, w);
        } else {
            const uint32_t n = (qx < dst.width) ? std::min(w, dst.width - qx) : 0u;
            if (n) {
                std::memcpy(dst.row(qy + y) + qx, src + y * src_stride, n);
            }
        }
    }
}

}  // namespace

Expected<Bink2Encoder::FrameResult> Bink2Encoder::encode_inter_frame_impl(
    Bink2SourceFrame& source,
    double frame_lambda,
    std::vector<uint64_t>* raw_slice_lens_out) const {
    if (!state_ || !state_->have_prev) {
        return std::unexpected(
            Error{ErrorCode::InvalidState, "Inter frame requires a previous reference frame."});
    }

    const uint32_t ya_w = (width_ + 31u) & ~31u;
    const uint32_t ya_h = (height_ + 31u) & ~31u;
    const uint32_t h16 = (height_ + 15u) & ~15u;
    auto& [src_y, src_cr, src_cb, alpha, src_h] = source.planes;
    const AlphaWeights& weights = source.weights;
    const bool header_alpha = options_.encode_alpha;
    const bool constant_alpha = source.constant_alpha;
    const uint8_t alpha_value = source.alpha_value;
    const bool alpha_active = source.alpha_active;
    const bool hdr_active = source.hdr_active;

    const uint32_t actual_slices = b2_effective_slices(options_.slice_count, height_);
    const uint32_t slice_flags = b2_slice_flags(actual_slices);
    Slices slices;
    bink2_setup_slices(options_.marker, slice_flags, width_, height_, slices);

    const uint32_t sb_cols = ya_w >> 5;
    const uint32_t sb_rows_eff = (h16 + 31u) >> 5;
    const int sb_total = static_cast<int>(sb_cols * sb_rows_eff);

    const PaddedPlane& prev_y = state_->prev_y;
    const PaddedPlane& prev_cr = state_->prev_cr;
    const PaddedPlane& prev_cb = state_->prev_cb;
    const PaddedPlane& prev_a = state_->prev_a;
    const PaddedPlane& prev_h = state_->prev_h;

    // Current-frame pre-deblock reconstruction buffers and deblock info grids.
    ReconPlane cur[5];
    cur[0].allocate(ya_w, ya_h, ya_w >> 3, sb_rows_eff * 4);
    cur[1].allocate(ya_w >> 1, ya_h >> 1, ya_w >> 4, sb_rows_eff * 2);
    cur[2].allocate(ya_w >> 1, ya_h >> 1, ya_w >> 4, sb_rows_eff * 2);
    cur[3].allocate(ya_w, ya_h, ya_w >> 3, sb_rows_eff * 4);
    cur[4].allocate(ya_w, ya_h, ya_w >> 3, sb_rows_eff * 4);
    if (header_alpha && constant_alpha) {
        std::fill(cur[3].pix.begin(), cur[3].pix.end(), alpha_value);
    }

    const uint8_t* srcs[5] = {
        src_y.pixels.data(),
        src_cr.pixels.data(),
        src_cb.pixels.data(),
        alpha_active ? alpha.pixels.data() : nullptr,
        hdr_active ? src_h.pixels.data() : nullptr};
    const int src_strides[5] = {
        static_cast<int>(ya_w),
        static_cast<int>(ya_w >> 1),
        static_cast<int>(ya_w >> 1),
        static_cast<int>(ya_w),
        static_cast<int>(ya_w)};

    int mdct_plane_order[5];
    int mdct_planes = 0;
    mdct_plane_order[mdct_planes++] = 0;
    mdct_plane_order[mdct_planes++] = 1;
    mdct_plane_order[mdct_planes++] = 2;
    if (alpha_active) {
        mdct_plane_order[mdct_planes++] = 3;
    }
    if (hdr_active) {
        mdct_plane_order[mdct_planes++] = 4;
    }

    int intra_plane_order[5];
    int intra_planes = 0;
    intra_plane_order[intra_planes++] = 0;
    intra_plane_order[intra_planes++] = 1;
    intra_plane_order[intra_planes++] = 2;
    if (alpha_active) {
        intra_plane_order[intra_planes++] = 3;
    }
    if (hdr_active) {
        intra_plane_order[intra_planes++] = 4;
    }

    std::vector<InterSBData> sbs(static_cast<size_t>(sb_total));

    // What a row of superblocks hands on from left to right.
    struct RowState {
        uint8_t mtf[4]{2, 3, 1, 0};
        uint32_t ctrl_intra[5]{};
        uint32_t ctrl_inter[5]{};
    };

    std::vector<RowState> row_states(sb_rows_eff);

    // Only uses superblocks to the left, above, and above to the left in the same slice.
    const std::vector<bool> slice_tops = slice_top_rows(slices, sb_rows_eff);
    const auto encode_superblock = [&](uint32_t sby, uint32_t sbx) {
        auto& [mtf, ctrl_intra, ctrl_inter] = row_states[sby];
        const bool slice_top = slice_tops[sby];
        const size_t sb_index = static_cast<size_t>(sby) * sb_cols + sbx;
        InterSBData& sbd = sbs[sb_index];
        const bool has_left = sbx > 0;
        const bool has_up = !slice_top;
        const InterSBData* const at_left = has_left ? &sbs[sb_index - 1] : nullptr;
        const InterSBData* const above = has_up ? &sbs[sb_index - sb_cols] : nullptr;
        const InterSBData* const above_left = has_up && has_left ? above - 1 : nullptr;

        std::pair<int, int> q_pred{16, 16};
        if (above_left != nullptr) {
            q_pred.first =
                median3(at_left->q_state.first, above->q_state.first, above_left->q_state.first);
            q_pred.second =
                median3(at_left->q_state.second, above->q_state.second, above_left->q_state.second);
        } else if (has_left || has_up) {
            q_pred = (has_left ? at_left : above)->q_state;
        }

        sbd.q_state = q_pred;

        const SBMV4* mv_l = has_left ? &at_left->mv : nullptr;
        const SBMV4* mv_u = has_up ? &above->mv : nullptr;
        const SBMV4* mv_ul = above_left != nullptr ? &above_left->mv : nullptr;

        Bink2SourceFrame::Superblock& source_sb = source.superblocks[sb_index];
        const auto& pdct = source_sb.dct;
        const auto& prem = source_sb.premetric;
        const double act_factor = std::sqrt(static_cast<double>(source_sb.activity)) * 0.0009765625;
        const int vaq_mode = static_cast<int>(options_.vaq_mode & 3u);
        const double lambda_sb =
            frame_lambda / std::min(std::max(act_factor, kB2VaqMin[vaq_mode]), kB2VaqMax[vaq_mode]);

        const uint8_t edge_byte = source_sb.edge_byte;

        auto plane_lambda_x = [&](int p, int chroma_flag) -> std::pair<double, double> {
            double plane_x = lambda_sb * (chroma_flag ? 2.0 : 1.0);
            if (!(p == 3 || edge_byte != 15)) {
                plane_x *= kB2EdgeWeight;
            }
            if (!chroma_flag && p != 3 && edge_byte == 15) {
                plane_x *= kB2EdgeWeight;
            }
            if (chroma_flag && edge_byte == 15) {
                plane_x *= kB2EdgeWeight;
            }
            const double dist_scale = runtime::pow(plane_x, kB2DistB) * kB2DistA;
            return {plane_x, dist_scale};
        };

        // Predicted absolute MVs from neighbor field (non-single zero deltas).
        SBMV4 pred_mv{};
        predict_mvs_enc(pred_mv, mv_l, mv_u, mv_ul, slice_top, sbx == 0);

        // ---- SKIP candidate: a straight copy, not clamped like a zero MV ----
        uint8_t pred_skip[5][1024]{};
        copy_skip_sb(prev_y, false, sbx, sby, pred_skip[0]);
        copy_skip_sb(prev_cr, true, sbx, sby, pred_skip[1]);
        copy_skip_sb(prev_cb, true, sbx, sby, pred_skip[2]);
        if (alpha_active) {
            copy_skip_sb(prev_a, false, sbx, sby, pred_skip[3]);
        } else if (header_alpha && constant_alpha) {
            for (int i = 0; i < 1024; ++i) {
                pred_skip[3][i] = alpha_value;
            }
        }
        if (hdr_active) {
            copy_skip_sb(prev_h, false, sbx, sby, pred_skip[4]);
        }

        const SbDistortion sb_dist{
            srcs,
            src_strides,
            prem,
            edge_byte,
            sbx * 32u + 16u < width_,
            sby * 32u + 16u < height_,
            sbx,
            sby,
            weights};

        // Each plane group takes the smaller of the distortions
        // against the deblocked previous frame and the pre-deblock one
        // left in the evaluation buffer. Alpha is summed first, then
        // HDR, then colour. Measured once, against the original source.
        if (!source_sb.skip_distortion) {
            float skip_alpha = alpha_active ? sb_dist.extra(pred_skip, 3) : 0.0f;
            float skip_hdr = hdr_active ? sb_dist.extra(pred_skip, 4) : 0.0f;
            float skip_color = sb_dist.color(pred_skip);
            if (!state_->prev_search_pre_y.pixels.empty()) {
                uint8_t pre[5][1024]{};
                copy_skip_sb(state_->prev_search_pre_y, false, sbx, sby, pre[0]);
                copy_skip_sb(state_->prev_search_pre_cr, true, sbx, sby, pre[1]);
                copy_skip_sb(state_->prev_search_pre_cb, true, sbx, sby, pre[2]);
                skip_color = std::min(skip_color, sb_dist.color(pre));
                if (alpha_active) {
                    copy_skip_sb(state_->prev_search_pre_a, false, sbx, sby, pre[3]);
                    skip_alpha = std::min(skip_alpha, sb_dist.extra(pre, 3));
                }
                if (hdr_active) {
                    copy_skip_sb(state_->prev_search_pre_h, false, sbx, sby, pre[4]);
                    skip_hdr = std::min(skip_hdr, sb_dist.extra(pre, 4));
                }
            }
            source_sb.skip_distortion = (skip_alpha + skip_hdr) + skip_color;
        }

        const float dist_skip = *source_sb.skip_distortion;
        const int type1_len = mtf_type_len(mtf, 1);
        const double rd_skip = static_cast<double>(dist_skip) * lambda_sb + type1_len;

        // ---- Motion search + MO candidate ----
        const MotionPlanes motion_planes{
            {&prev_y,
             &prev_cr,
             &prev_cb,
             alpha_active ? &prev_a : nullptr,
             hdr_active ? &prev_h : nullptr},
            {&src_y,
             &src_cr,
             &src_cb,
             alpha_active ? &alpha : nullptr,
             hdr_active ? &src_h : nullptr},
            static_cast<int>(ya_w),
            static_cast<int>(h16),
            weights.active() ? weights.luma.data() : nullptr,
            weights.active() ? weights.chroma.data() : nullptr};

        // Nothing is tried once a candidate has no distortion left.
        const MotionResult motion = dist_skip == 0.0f ? MotionResult{}
                                                      : search_motion_sb(
                                                            motion_planes,
                                                            sbx,
                                                            sby,
                                                            lambda_sb,
                                                            edge_byte,
                                                            sbx > 0 ? mv_l : nullptr,
                                                            mv_u,
                                                            mv_ul);
        const SBMV4 desired_mv = motion.rel;
        BitVec mv_bits_test;
        bool single_mv = false;
        encode_mv_values(
            mv_bits_test,
            desired_mv,
            mv_l,
            mv_u,
            mv_ul,
            slice_top,
            sbx == 0,
            single_mv);
        const int mv_len = static_cast<int>(mv_bits_test.size());
        int32_t abs_mv[4][2];
        prepare_mvs_enc(desired_mv, sbx * 32, sby * 32, ya_w, h16, abs_mv);

        uint8_t pred_mo[5][1024]{};
        mocomp_pred_sb(prev_y, false, abs_mv, pred_mo[0], 32);
        mocomp_pred_sb(prev_cr, true, abs_mv, pred_mo[1], 16);
        mocomp_pred_sb(prev_cb, true, abs_mv, pred_mo[2], 16);
        if (alpha_active) {
            mocomp_pred_sb(prev_a, false, abs_mv, pred_mo[3], 32);
        } else if (header_alpha && constant_alpha) {
            for (int i = 0; i < 1024; ++i) {
                pred_mo[3][i] = alpha_value;
            }
        }
        if (hdr_active) {
            mocomp_pred_sb(prev_h, false, abs_mv, pred_mo[4], 32);
        }

        // The change outlives this pass, so it must not happen without
        // vectors, even though the prediction is not used then.
        if (weights.active() && motion.ok) {
            take_prediction_where_weightless(
                src_y,
                src_cr,
                src_cb,
                hdr_active ? &src_h : nullptr,
                weights,
                sbx,
                sby,
                pred_mo);
        }

        float dist_mo = sb_dist.color(pred_mo);
        if (alpha_active) {
            dist_mo += sb_dist.extra(pred_mo, 3);
        }
        if (hdr_active) {
            dist_mo += sb_dist.extra(pred_mo, 4);
        }

        const int type2_len = mtf_type_len(mtf, 2);
        const int bits_mo = type2_len + mv_len;
        const double rd_mo = static_cast<double>(dist_mo) * lambda_sb + bits_mo;

        int best_type = 1;
        int best_bits = type1_len;
        double best_rd = rd_skip;
        float best_dist_f = dist_skip;
        // The order of the candidates below is part of the result.

        // ---- MDCT residual candidates ----
        BlockDct residual[5][4];
        PlaneDct rdct[5];

        for (int pi = 0; motion.ok && pi < mdct_planes; ++pi) {
            const int p = mdct_plane_order[pi];
            const bool chroma = (p == 1 || p == 2);
            const int stride = chroma ? static_cast<int>(ya_w >> 1) : static_cast<int>(ya_w);
            const int pstride = chroma ? 16 : 32;
            const int pw = chroma ? 16 : 32;
            const int nq = chroma ? 1 : 4;

            for (int qi = 0; qi < nq; ++qi) {
                const uint8_t* sbase = srcs[p] + (sbx * pw) + (sby * pw) * stride;
                const uint8_t* sq = sbase + (qi & 1) * 16 + (qi >> 1) * 16 * stride;
                const uint8_t* pq = pred_mo[p] + (qi & 1) * 16 + (qi >> 1) * 16 * pstride;
                forward_dct_quadrant_resid(sq, stride, pq, pstride, residual[p][qi]);
            }
            rdct[p] = {nq, residual[p]};
        }
        const int type3_len = mtf_type_len(mtf, 3);

        // RD cost of coding the MDCT SB with chroma_present == 0
        // (chroma predicted by motion compensation only).
        const float absent_cr = sb_dist.quadrant(pred_mo[1], 1, 0);
        const float absent_cb = sb_dist.quadrant(pred_mo[2], 2, 0);
        const float chroma_absent_dist = (absent_cb + absent_cb) + (absent_cr + absent_cr);

        auto mdct_eval = [&](int q) -> MdctPlanePack {
            MdctPlanePack res;
            res.q = q;
            int bits = type3_len + mv_len + q_delta_bits(q_pred.second, q);
            float dist = 0.0f;

            auto encode_plane = [&](int p) {
                const bool chroma = (p == 1 || p == 2);
                const int stride = src_strides[p];
                const int pw = chroma ? 16 : 32;
                const uint8_t* sbase = srcs[p] + (sbx * pw) + (sby * pw) * stride;

                auto [px, ds] = plane_lambda_x(p, chroma ? 1 : 0);
                res.cand[p] = encode_inter_plane_candidate(
                    rdct[p],
                    sbase,
                    stride,
                    weights.quadrant(p, sbx, sby, 0, stride),
                    pred_mo[p],
                    pw,
                    chroma,
                    p,
                    static_cast<int>(width_),
                    static_cast<int>(height_),
                    static_cast<int>(sbx * 32),
                    static_cast<int>(sby * 32),
                    p == 3 ? uint8_t{0} : edge_byte,
                    q,
                    ctrl_inter[p],
                    lambda_sb,
                    px,
                    ds,
                    prem[p]);

                res.target_ctrl[p] = res.cand[p].pc.target_ctrl;
                res.raw[p] = res.cand[p].raw_metric;
                bits += res.cand[p].bits;
                dist += res.cand[p].dist;
                std::copy_n(res.cand[p].recon, chroma ? 256 : 1024, res.recon[p]);
            };

            encode_plane(0);
            const int luma_bits = bits;
            const float luma_dist = dist;
            ++bits;  // chroma_present
            encode_plane(1);
            encode_plane(2);

            // RAD drops the chroma residual when plain motion
            // compensation is cheaper; the inter chroma control
            // predictors then reset to 0.
            const double present_cost = static_cast<double>(dist - luma_dist) * lambda_sb
                + static_cast<double>(bits - luma_bits);
            if (present_cost > static_cast<double>(chroma_absent_dist) * lambda_sb + 1.0) {
                res.chroma_present = false;
                bits = luma_bits + 1;
                dist = chroma_absent_dist + luma_dist;
                res.target_ctrl[1] = 0;
                res.target_ctrl[2] = 0;
                std::copy_n(pred_mo[1], 256, res.recon[1]);
                std::copy_n(pred_mo[2], 256, res.recon[2]);
            }

            if (alpha_active) {
                encode_plane(3);
            }
            if (hdr_active) {
                encode_plane(4);
            }

            res.bits = bits;
            res.dist = dist;
            res.valid = true;
            return res;
        };

        auto flow_consider = [&](double rd, int type, int bits, float dist) {
            if (rd < best_rd) {
                best_rd = rd;
                best_type = type;
                best_bits = bits;
                best_dist_f = dist;
            }
        };

        MdctPlanePack best_mdct;
        auto flow_mdct = [&]() {
            double mdct_best_rd = 1.0e300;
            QSearch mdct_search(q_pred.second, lambda_sb);

            for (bool searching = true; searching;) {
                MdctPlanePack cand = mdct_eval(mdct_search.q());
                const double rd = static_cast<double>(cand.dist) * lambda_sb + cand.bits;
                searching = mdct_search.next(rd);
                if (mdct_best_rd > rd) {
                    mdct_best_rd = rd;
                    best_mdct = std::move(cand);
                }
            }

            flow_consider(mdct_best_rd, 3, best_mdct.bits, best_mdct.dist);
        };

        // ---- INTRA candidate (type 0 inside an inter frame) ----
        IntraPlanePack best_intra;
        auto flow_intra = [&]() {
            double intra_best_rd = 1.0e300;
            int nb[5][9]{};
            std::array<uint8_t, 16> tables[5];

            // When the lower half is hidden, a skipped left
            // neighbour repeats its upper predictors.
            const bool repeat_left = !sb_dist.bottom_visible && sbx > 0 && at_left->type == 1;

            for (int pi = 0; pi < intra_planes; ++pi) {
                const int p = intra_plane_order[pi];
                const bool chroma = (p == 1 || p == 2);
                int32_t left[4]{};
                int32_t up[4]{};
                int32_t up_left = 0;
                gather_intra_nb(
                    cur[p],
                    chroma,
                    static_cast<int>(sbx),
                    static_cast<int>(sby),
                    slice_top,
                    repeat_left,
                    left,
                    up,
                    up_left,
                    nb[p],
                    tables[p]);
            }

            const int type0_len = mtf_type_len(mtf, 0);
            auto intra_eval = [&](int q) -> IntraPlanePack {
                IntraPlanePack res;
                res.q = q;
                int bits = type0_len + q_delta_bits(q_pred.first, q);
                float dist = 0.0f;

                for (int pi = 0; pi < intra_planes; ++pi) {
                    const int p = intra_plane_order[pi];
                    const bool chroma = (p == 1 || p == 2);
                    const int stride = src_strides[p];
                    const int pw = chroma ? 16 : 32;
                    const uint8_t* sbase = srcs[p] + (sbx * pw) + (sby * pw) * stride;

                    auto [px, ds] = plane_lambda_x(p, chroma ? 1 : 0);
                    PlaneCand pc;
                    pc.plane = p;
                    pc.quads = chroma ? 1 : 4;
                    pc.stride = stride;
                    pc.vis_w = static_cast<int>(width_);
                    pc.vis_h = static_cast<int>(height_);
                    pc.sb_x = static_cast<int>(sbx * 32);
                    pc.sb_y = static_cast<int>(sby * 32);
                    pc.chroma = chroma;
                    pc.luma_like = !chroma;
                    pc.edge_byte = p == 3 ? uint8_t{0} : edge_byte;  // alpha is never masked
                    pc.lambda = lambda_sb * (chroma ? 2.0 : 1.0);
                    pc.plane_x = px;
                    pc.dist_scale = ds;
                    for (int qi = 0; qi < (chroma ? 1 : 4); ++qi) {
                        for (int sub = 0; sub < 4; ++sub) {
                            pc.premetric[qi][sub] = prem[p][qi][sub];
                        }
                    }

                    uint8_t mbuf0[1024]{};
                    uint8_t mbuf1[1024]{};
                    uint8_t* mbufs[2] = {mbuf0, mbuf1};
                    encode_plane_candidate(
                        pc,
                        pdct[p],
                        nb[p],
                        tables[p],
                        ctrl_intra[p],
                        q,
                        static_cast<int>(sbx * 32),
                        static_cast<int>(sby * 32),
                        static_cast<int>(width_),
                        static_cast<int>(height_),
                        sbase,
                        stride,
                        weights.quadrant(p, sbx, sby, 0, stride),
                        mbufs);

                    res.cand[p] = pc;
                    res.target_ctrl[p] = pc.target_ctrl;
                    res.raw[p] = pc.raw_metric;
                    bits += pc.plane_bits;
                    dist += pc.plane_dist;
                    build_intra_info(pc, res.info[p]);
                    std::copy_n(mbufs[pc.chosen_mode], chroma ? 256 : 1024, res.recon[p]);
                }

                res.bits = bits;
                res.dist = dist;
                res.valid = true;
                return res;
            };

            // Without neighbours (first SB of a slice) the intra
            // predictor is 16, but only q=0 is tried.
            const bool intra_single_q0 = (sbx == 0 && slice_top);
            QSearch intra_search(intra_single_q0 ? 0 : q_pred.first, lambda_sb, intra_single_q0);

            for (bool searching = true; searching;) {
                IntraPlanePack cand = intra_eval(intra_search.q());
                const double rd = static_cast<double>(cand.dist) * lambda_sb + cand.bits;
                searching = intra_search.next(rd);
                if (intra_best_rd > rd) {
                    intra_best_rd = rd;
                    best_intra = std::move(cand);
                }
            }

            flow_consider(intra_best_rd, 0, best_intra.bits, best_intra.dist);
        };

        // RAD's candidate order and early exits.
        // early_exit: 0 stops at a good enough candidate, 1 only at a perfect one,
        // 2 after the next one, 3 never.
        int early_exit = 1;
        int residual_first = 1;

        if (motion.ok) {
            flow_consider(rd_mo, 2, bits_mo, dist_mo);

            // Compares the source (pdct) with the motion residual (rdct),
            // each by the sum of its absolute AC coefficients (not the
            // VAQ sum-of-squares metric).
            const float source_ac = compute_activity_abs(pdct, alpha_active, hdr_active);
            const float residual_ac = compute_activity_abs(rdct, alpha_active, hdr_active);

            if (!(source_ac * 0.75f <= residual_ac)) {
                early_exit = 0;
            }
            if (residual_ac * 0.75f > source_ac) {
                residual_first = 0;
            }
            if (source_ac != 0.0f && (sbx > 0 || has_up)) {
                if (early_exit == 0 && residual_first == 0) {
                    residual_first = 1;
                }
            } else {
                early_exit = 3;
            }
        }

        auto flow_break = [&]() -> bool {
            return early_exit != 3
                && (best_dist_f == 0.0f || early_exit == 2
                    || (early_exit == 0 && best_bits <= 2500 && best_dist_f <= 4000.0f));
        };

        if (motion.ok && residual_first != 0 && best_dist_f != 0.0f) {
            flow_mdct();
            if (!flow_break()) {
                flow_intra();
            }
        } else if (!flow_break()) {
            flow_intra();
            if (!(residual_first != 0 || (best_bits <= 2500 && best_dist_f <= 4000.0f))) {
                early_exit = 2;
                flow_mdct();
            }
        }
        // ---- Emit the chosen SB bitstream and update state ----
        BitVec sb_bits;
        int tlen = 0;
        mtf_encode_type(sb_bits, mtf, best_type, tlen);
        mtf_update_type(mtf, best_type);

        SBMV4 chosen_mv{};
        int raw_out[5]{};

        for (int p = 0; p < 5; ++p) {
            raw_out[p] = 0;
        }

        if (best_type == 0) {
            write_q_delta(sb_bits, q_pred.first, best_intra.q);
            for (int pi = 0; pi < intra_planes; ++pi) {
                const int p = intra_plane_order[pi];
                const auto& pc = best_intra.cand[p];
                sb_bits.append(pc.header_bits);
                write_plane_ac(sb_bits, pc, pdct[p], best_intra.q);
                raw_out[p] = best_intra.raw[p];
            }

            predict_mvs_enc(chosen_mv, mv_l, mv_u, mv_ul, slice_top, sbx == 0);
            sbd.q_state.first = best_intra.q;
            for (int pi = 0; pi < intra_planes; ++pi) {
                const int p = intra_plane_order[pi];
                const bool chroma = (p == 1 || p == 2);
                ctrl_intra[p] = best_intra.target_ctrl[p];
                write_sb_recon(cur[p], chroma, sbx, sby, best_intra.recon[p], chroma ? 16 : 32);
                store_info_grid(
                    cur[p],
                    chroma,
                    static_cast<int>(sbx),
                    static_cast<int>(sby),
                    best_intra.info[p],
                    false);
            }
        } else if (best_type == 1) {
            for (int p = 0; p < 5; ++p) {
                raw_out[p] = 0;
            }
            chosen_mv = SBMV4{};

            for (int pi = 0; pi < mdct_planes; ++pi) {
                const int p = mdct_plane_order[pi];
                const bool chroma = (p == 1 || p == 2);
                write_sb_recon(cur[p], chroma, sbx, sby, pred_skip[p], chroma ? 16 : 32);
            }

            if (hdr_active) {
                write_sb_recon(cur[4], false, sbx, sby, pred_skip[4], 32);
            }
        } else if (best_type == 2) {
            encode_mv_values(
                sb_bits,
                desired_mv,
                mv_l,
                mv_u,
                mv_ul,
                slice_top,
                sbx == 0,
                single_mv);
            for (int p = 0; p < 5; ++p) {
                raw_out[p] = 0;
            }

            chosen_mv = desired_mv;
            for (int pi = 0; pi < mdct_planes; ++pi) {
                const int p = mdct_plane_order[pi];
                const bool chroma = (p == 1 || p == 2);
                write_sb_recon(cur[p], chroma, sbx, sby, pred_mo[p], chroma ? 16 : 32);
            }

            if (hdr_active) {
                write_sb_recon(cur[4], false, sbx, sby, pred_mo[4], 32);
            }
        } else {
            // Type 3: MV coords, q delta, luma, chroma-present+chroma, alpha, HDR.
            encode_mv_values(
                sb_bits,
                desired_mv,
                mv_l,
                mv_u,
                mv_ul,
                slice_top,
                sbx == 0,
                single_mv);

            write_q_delta(sb_bits, q_pred.second, best_mdct.q);
            const int qm = best_mdct.q;
            {
                const int p = 0;
                const auto& pc = best_mdct.cand[p].pc;
                sb_bits.append(pc.header_bits);
                write_plane_ac(sb_bits, pc, rdct[p], qm, &kB2WeightInter);
                raw_out[p] = best_mdct.cand[p].raw_metric;
            }
            sb_bits.put_bit(best_mdct.chroma_present);

            if (best_mdct.chroma_present) {
                for (int p = 1; p <= 2; ++p) {
                    const auto& pc = best_mdct.cand[p].pc;
                    sb_bits.append(pc.header_bits);
                    write_plane_ac(sb_bits, pc, rdct[p], qm, &kB2WeightInter);
                    raw_out[p] = best_mdct.cand[p].raw_metric;
                }
            }

            if (alpha_active) {
                const int p = 3;
                const auto& pc = best_mdct.cand[p].pc;
                sb_bits.append(pc.header_bits);
                write_plane_ac(sb_bits, pc, rdct[p], qm, &kB2WeightInter);
                raw_out[p] = best_mdct.cand[p].raw_metric;
            }

            if (hdr_active) {
                const int p = 4;
                const auto& pc = best_mdct.cand[p].pc;
                sb_bits.append(pc.header_bits);
                write_plane_ac(sb_bits, pc, rdct[p], qm, &kB2WeightInter);
                raw_out[p] = best_mdct.cand[p].raw_metric;
            }

            chosen_mv = desired_mv;
            sbd.q_state.second = qm;

            for (int pi = 0; pi < mdct_planes; ++pi) {
                const int p = mdct_plane_order[pi];
                const bool chroma = (p == 1 || p == 2);
                ctrl_inter[p] = best_mdct.target_ctrl[p];
                write_sb_recon(cur[p], chroma, sbx, sby, best_mdct.recon[p], chroma ? 16 : 32);
            }
        }

        if (best_type != 0) {
            // Decoder zeroes deblock info for skip/MO/MDCT SBs.
            store_info_grid(
                cur[0],
                false,
                static_cast<int>(sbx),
                static_cast<int>(sby),
                nullptr,
                true);
            store_info_grid(
                cur[1],
                true,
                static_cast<int>(sbx),
                static_cast<int>(sby),
                nullptr,
                true);
            store_info_grid(
                cur[2],
                true,
                static_cast<int>(sbx),
                static_cast<int>(sby),
                nullptr,
                true);
            if (alpha_active) {
                store_info_grid(
                    cur[3],
                    false,
                    static_cast<int>(sbx),
                    static_cast<int>(sby),
                    nullptr,
                    true);
            }
            if (hdr_active) {
                store_info_grid(
                    cur[4],
                    false,
                    static_cast<int>(sbx),
                    static_cast<int>(sby),
                    nullptr,
                    true);
            }
        }

        sbd.stream = std::move(sb_bits);
        sbd.type = best_type;
        sbd.q = (best_type == 0) ? best_intra.q : (best_type == 3 ? best_mdct.q : 0);
        sbd.bits = static_cast<int>(sbd.stream.size());
        sbd.dist = best_dist_f;
        sbd.mv = chosen_mv;
        for (int p = 0; p < 5; ++p) {
            sbd.raw[p] = raw_out[p];
        }
    };

    for_each_cell(
        slice_tops,
        sb_cols,
        threads_for(options_.threads, sbs.size()),
        encode_superblock);
    std::vector<uint16_t> meta_codes =
        metadata_codes(slices, sbs, sb_cols, header_alpha, hdr_active);

    // ---- Packet flags / deblock replay ----
    const uint32_t raw_flags = static_cast<uint32_t>((options_.deb_flags & 0xC000u) | 0xFFu);

    float maxdist = 0.0f;
    float sumdist = 0.0f;
    double dist_total = 0.0;

    for (const auto& s : sbs) {
        maxdist = std::max(maxdist, s.dist);
        sumdist += s.dist;
        dist_total += static_cast<double>(s.dist);
    }

    const float avgdist = sumdist / static_cast<float>(sb_total);

    uint32_t base_flags = raw_flags;

    if (frame_lambda >= 32768.0) {
        base_flags = 0xC000u;
    }
    if (avgdist < 8000.0f) {
        base_flags = (base_flags & 0xFFFFFF00u) | 24u;
    }
    if (maxdist < 3600.0f) {
        base_flags = 0xC000u;
    }

    uint32_t packet_flags;
    if (options_.encode_alpha && constant_alpha) {
        packet_flags = base_flags | (static_cast<uint32_t>(alpha_value) << 24) | 0xE2000u;
    } else {
        packet_flags = base_flags | 0x62000u;
    }

    std::vector<BitVec> raw_slice_bits(slices.slice_count);
    std::vector<uint64_t> raw_slice_len(slices.slice_count, 0);

    for (uint32_t sl = 0; sl < slices.slice_count; ++sl) {
        const uint32_t y_start = (sl == 0) ? 0u : slices.slices[sl - 1];
        const uint32_t y_end = slices.slices[sl];
        const uint32_t sb_y0 = y_start >> 5;
        const uint32_t sb_y1 = std::min<uint32_t>((y_end + 31u) >> 5, sb_rows_eff);

        for (uint32_t sby = sb_y0; sby < sb_y1; ++sby) {
            for (uint32_t sbx = 0; sbx < sb_cols; ++sbx) {
                raw_slice_bits[sl].append(sbs[sby * sb_cols + sbx].stream);
            }
        }

        raw_slice_len[sl] = raw_slice_bits[sl].size();
        raw_slice_bits[sl].align32();
    }

    if (raw_slice_lens_out) {
        *raw_slice_lens_out = raw_slice_len;
    }

    uint32_t counted_bytes = 0;
    uint32_t est_bytes = 0;
    {
        const uint32_t hdr_dwords_k = slices.slice_count > 2u ? slices.slice_count : 2u;
        counted_bytes = hdr_dwords_k * 4u;
        uint64_t raw_bits = slices.slice_count > 2u ? 32ull * slices.slice_count : 64ull;

        for (uint32_t sl = 0; sl < slices.slice_count; ++sl) {
            counted_bytes += static_cast<uint32_t>(((raw_slice_len[sl] + 31u) / 32u) * 4u);
            raw_bits += raw_slice_len[sl];
        }
        est_bytes = static_cast<uint32_t>((raw_bits + 7ull) >> 3);
    }

    const auto build_packet = [&](uint32_t flags, const std::vector<BitVec>& sbits) {
        return assemble_packet(flags, options_.reserved_header_dword, sbits);
    };

    {
        auto copy_cur = [&](int p, uint32_t pw, uint32_t ph) {
            PaddedPlane pp;
            pp.width = pw;
            pp.height = ph;

            if (pw == cur[p].width && ph == cur[p].height) {
                pp.pixels = cur[p].pix;
                return pp;
            }

            pp.pixels.assign(static_cast<size_t>(pw) * ph, 0);
            const uint32_t rows = std::min<uint32_t>(ph, cur[p].height);

            for (uint32_t y = 0; y < rows; ++y) {
                std::copy_n(
                    cur[p].row(y),
                    std::min<uint32_t>(pw, cur[p].width),
                    pp.pixels.data() + static_cast<size_t>(y) * pw);
            }

            return pp;
        };

        state_->next_search_pre_y = copy_cur(0, ya_w, ya_h);
        state_->next_search_pre_cr = copy_cur(1, ya_w >> 1, ya_h >> 1);
        state_->next_search_pre_cb = copy_cur(2, ya_w >> 1, ya_h >> 1);
        if (alpha_active || (header_alpha && constant_alpha)) {
            state_->next_search_pre_a = copy_cur(3, ya_w, ya_h);
        }
        if (hdr_active) {
            state_->next_search_pre_h = copy_cur(4, ya_w, ya_h);
        }
    }

    auto make_result = [&](std::vector<uint8_t> pkt) -> FrameResult {
        FrameResult fr;
        fr.packet = std::move(pkt);
        fr.keyframe = false;
        fr.constant_alpha = header_alpha && constant_alpha;
        fr.counted_bytes = counted_bytes;
        fr.dist_total = dist_total;
        fr.est_bytes = est_bytes;
        fr.intra_sb_count =
            static_cast<uint32_t>(std::ranges::count_if(sbs, [](const InterSBData& sb) {
                return sb.type == 0;
            }));
        fr.sb_count = static_cast<uint32_t>(sb_total);
        fr.meta_codes = std::move(meta_codes);

        return fr;
    };

    bool need_deblock = ((packet_flags & 0xC000u) != 0xC000u);
    if (!need_deblock) {
        return make_result(build_packet(packet_flags, raw_slice_bits));
    }

    const int lr_n = static_cast<int>(h16 / 8u) - 1;
    const int ud_n = static_cast<int>(ya_w / 8u) - 1;
    const uint32_t decode_flags = packet_flags & 0xFFFFFF00u;
    std::vector<uint8_t> base_pkt = build_packet(decode_flags, raw_slice_bits);

    const auto baseline = state_->decoder->decode(base_pkt, false);
    if (!baseline) {
        return std::unexpected(baseline.error());
    }

    const std::vector<uint8_t> p0 = packed_luma(**baseline);
    std::vector<uint8_t> p1(static_cast<size_t>(ya_w) * h16, 0u);

    for (uint32_t y = 0; y < h16; ++y) {
        std::copy_n(cur[0].row(y), ya_w, p1.data() + static_cast<size_t>(y) * ya_w);
    }
    const uint32_t ya_desc_w = ya_w;

    DeblockCtx dc;
    dc.p0 = p0.data();
    dc.p1 = p1.data();
    dc.p2 = src_y.pixels.data();
    dc.alpha = (alpha_active && options_.alpha_weight_mode) ? alpha.pixels.data() : nullptr;
    dc.stride = static_cast<int>(ya_w);
    dc.width = static_cast<int>(ya_desc_w);
    dc.height16 = static_cast<int>(h16);

    int lr_res = 0;
    int ud_res = 0;
    std::vector<uint8_t> lr_bits;
    std::vector<uint8_t> ud_bits;

    auto run_dir = [&](bool lr, std::vector<uint8_t>& out_bits, int& res) {
        const int n = lr ? lr_n : ud_n;

        if (n <= 0) {
            res = 0;
            return;
        }
        out_bits = lr ? deblock_mask_lr(dc, n) : deblock_mask_ud(dc, n);

        int cnt = 0;
        for (uint8_t b : out_bits) {
            cnt += (b != 0);
        }

        if (((35 * cnt) >> 5) < n) {
            res = (cnt != 0) ? 1 : 0;
        } else {
            res = lr ? 0x8000 : 0x4000;
        }
    };

    if ((packet_flags & 0x8000u) == 0) {
        run_dir(true, lr_bits, lr_res);
    } else {
        lr_res = 0;
    }

    if ((packet_flags & 0x4000u) == 0) {
        run_dir(false, ud_bits, ud_res);
    } else {
        ud_res = 0;
    }

    uint32_t out_flags = packet_flags;
    bool early_nomask = false;
    if (lr_res == 0x8000) {
        if (ud_res == 0x4000) {
            out_flags |= 0xC000u;
            early_nomask = true;
        } else if (ud_res == 0) {
            out_flags |= 0x8000u;
            early_nomask = true;
        }
    } else if (lr_res == 0) {
        if (ud_res == 0x4000) {
            out_flags |= 0x4000u;
            early_nomask = true;
        } else if (ud_res == 0) {
            early_nomask = true;
        }
    }
    if (early_nomask) {
        return make_result(build_packet(out_flags, raw_slice_bits));
    }

    uint32_t mask_flags = 0x10000u;

    if (lr_res == 0x8000) {
        mask_flags = 0x18000u;
    }
    if (ud_res == 0x4000) {
        mask_flags = (lr_res != 0x8000) ? 0x14000u : 0x1C000u;
    }
    out_flags = packet_flags | mask_flags;

    return make_result(build_packet(
        out_flags,
        add_deblock_masks(
            raw_slice_bits,
            static_cast<size_t>(raw_slice_len[0]),
            (out_flags & 0x8000u) == 0 ? &lr_bits : nullptr,
            (out_flags & 0x4000u) == 0 ? &ud_bits : nullptr)));
}

}  // namespace bink2
