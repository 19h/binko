#include "bink2/encoder/encoder.hpp"

#include "bink2/encoder/rate_control.hpp"
#include "core/parallel_grid.hpp"
#include "core/runtime_math.hpp"
#include "video/bink2/encoder/coefficients.hpp"
#include "video/bink2/encoder/rate.hpp"
#include "video/bink2/encoder/sb.hpp"
#include "video/bink2/encoder/transform.hpp"
#include "video/bink2/encoder_tables.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace bink2 {

using namespace detail;
using namespace encoder_detail;

namespace {

constexpr uint32_t kMaxDimension = 32767u;

}  // namespace

Expected<Bink2Encoder> Bink2Encoder::create(
    Bink2EncoderOptions options,
    uint32_t width,
    uint32_t height) {
    // The profiles RAD's current encoder writes: KB2j and KB2m are KB2n without
    // and with HDR for the older audio formats.
    if (options.marker != marker::kBink27n && options.marker != marker::kBink25
        && options.marker != marker::kBink27) {
        return std::unexpected(
            Error{
                ErrorCode::UnsupportedVersion,
                "The Bink 2 encoder emits the KB2n, KB2m and KB2j profiles only."});
    }
    if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "Invalid Bink 2 video dimensions."});
    }
    if (options.slice_count != 1 && options.slice_count != 2 && options.slice_count != 3
        && options.slice_count != 4 && options.slice_count != 8) {
        return std::unexpected(Error{ErrorCode::InvalidArgument, "Invalid Bink 2 slice count."});
    }

    const uint32_t actual_slices = b2_effective_slices(options.slice_count, height);
    const uint32_t slice_flags = b2_slice_flags(actual_slices);
    Slices slices;

    bink2_setup_slices(options.marker, slice_flags, width, height, slices);

    if (options.encode_hdr && options.hdr_nits > 10000u) {
        options.hdr_nits = 10000u;
    }

    Bink2Encoder enc;
    enc.options_ = options;
    enc.width_ = width;
    enc.height_ = height;

    auto st = std::make_shared<Bink2EncoderState>();
    st->ya_w = (width + 31u) & ~31u;
    st->ya_h = (height + 31u) & ~31u;
    st->h16 = (height + 15u) & ~15u;
    st->cw = (width + 1u) >> 1;
    st->ch = (height + 1u) >> 1;
    st->sb_cols = st->ya_w >> 5;
    st->sb_rows = (st->h16 + 31u) >> 5;

    st->decoder = std::make_unique<ReferenceDecoder>(
        width,
        height,
        options.encode_alpha,
        options.encode_hdr,
        slice_flags,
        threads_for(options.threads, size_t{st->sb_cols} * st->sb_rows));

    enc.state_ = std::move(st);

    if (options.encode_hdr) {
        enc.last_hdr_metadata_ = compute_hdr_metadata(options.hdr_nits);
    }

    return enc;
}

Expected<Bink2Encoder::FrameResult> Bink2Encoder::encode_keyframe_impl(
    const Bink2SourceFrame& source,
    double frame_lambda,
    std::vector<uint64_t>* raw_slice_lens_out) const {
    const uint32_t ya_w = (width_ + 31u) & ~31u;
    const uint32_t ya_h = (height_ + 31u) & ~31u;
    const uint32_t h16 = (height_ + 15u) & ~15u;
    const auto& [src_y, src_cr, src_cb, alpha, src_h] = source.planes;
    const AlphaWeights& weights = source.weights;
    const bool constant_alpha = source.constant_alpha;
    const uint8_t alpha_value = source.alpha_value;
    const bool alpha_active = source.alpha_active;
    const bool hdr_active = source.hdr_active;

    const uint32_t actual_slices = b2_effective_slices(options_.slice_count, height_);
    const uint32_t slice_flags = b2_slice_flags(actual_slices);
    Slices slices;
    bink2_setup_slices(options_.marker, slice_flags, width_, height_, slices);

    const uint32_t sb_cols = ya_w >> 5;
    const uint32_t sb_rows_eff = (ya_h + 31u) >> 5;
    const int sb_total = static_cast<int>(sb_cols * sb_rows_eff);

    PlaneRuntime prs[5];

    // plane 0 Y, 1 Cr, 2 Cb, 3 A, 4 HDR
    auto init_pr = [&](int plane, bool chroma, bool active) {
        auto& pr = prs[plane];
        pr.active = active;
        pr.plane = plane;
        pr.chroma = chroma;
        pr.luma_like = !chroma;
        pr.quads = chroma ? 1 : 4;
        pr.stride = chroma ? static_cast<int>(ya_w >> 1) : static_cast<int>(ya_w);
        pr.weight = chroma ? kB2WeightChroma : kB2WeightLuma;
        pr.state.chroma = chroma;
        pr.state.quads = pr.quads;
        pr.state.plane = plane;
        pr.state.plane_stride = pr.stride;
        pr.state.dc_spatial.assign(static_cast<size_t>(sb_total), {});
        pr.state.ctrl.assign(static_cast<size_t>(sb_total), 0);
    };

    init_pr(0, false, true);
    init_pr(1, true, true);
    init_pr(2, true, true);
    init_pr(3, false, alpha_active);
    init_pr(4, false, hdr_active);

    std::vector<SBResult> sbs(static_cast<size_t>(sb_total));

    const uint8_t* srcs[5] = {
        src_y.pixels.data(),
        src_cr.pixels.data(),
        src_cb.pixels.data(),
        alpha_active ? alpha.pixels.data() : nullptr,
        hdr_active ? src_h.pixels.data() : nullptr};
    int plane_order[5] = {0, 1, 2, 3, 4};
    int nplanes = 0;

    plane_order[nplanes++] = 0;
    plane_order[nplanes++] = 1;
    plane_order[nplanes++] = 2;
    if (alpha_active) {
        plane_order[nplanes++] = 3;
    }
    if (hdr_active) {
        plane_order[nplanes++] = 4;
    }

    // Only uses superblocks to the left, above, and above to the left in the same slice.
    const std::vector<bool> slice_tops = slice_top_rows(slices, sb_rows_eff);
    const auto encode_superblock = [&](uint32_t sby, uint32_t sbx) {
        const size_t sb_index = static_cast<size_t>(sby) * sb_cols + sbx;
        const bool has_left = (sbx > 0);
        const bool has_up = !slice_tops[sby];

        int qpred;
        if (!has_left && !has_up) {
            qpred = 16;
        } else if (!has_left) {
            qpred = sbs[sb_index - sb_cols].q;
        } else if (!has_up) {
            qpred = sbs[sb_index - 1].q;
        } else {
            qpred = median3(
                sbs[sb_index - 1].q,
                sbs[sb_index - sb_cols].q,
                sbs[sb_index - sb_cols - 1].q);
        }

        const bool first_sb = (!has_left && !has_up);

        const Bink2SourceFrame::Superblock& source_sb = source.superblocks[sb_index];
        const auto& pdct = source_sb.dct;
        const auto& premetric = source_sb.premetric;
        const uint8_t* pbase[5]{};

        for (int pi = 0; pi < nplanes; ++pi) {
            const int p = plane_order[pi];
            const uint32_t size = prs[p].chroma ? 16u : 32u;
            pbase[p] = srcs[p] + static_cast<size_t>(sbx * size)
                + static_cast<size_t>(sby * size) * prs[p].stride;
        }

        const double act_factor = std::sqrt(static_cast<double>(source_sb.activity)) * 0.0009765625;
        const int vaq_mode = static_cast<int>(options_.vaq_mode & 3u);
        const double vaq_lo = kB2VaqMin[vaq_mode];
        const double vaq_hi = kB2VaqMax[vaq_mode];
        const double lambda_sb = frame_lambda / std::min(std::max(act_factor, vaq_lo), vaq_hi);

        // Neighbor structures and the prediction table are the same for all planes.
        int nb[5][9]{};
        std::array<uint8_t, 16> pred_table{};
        bool have_table = false;

        for (int pi = 0; pi < nplanes; ++pi) {
            int p = plane_order[pi];
            auto t = build_neighbor(
                prs[p].state,
                static_cast<int>(sbx),
                static_cast<int>(sby),
                static_cast<int>(sb_cols),
                has_left,
                has_up,
                nb[p]);
            if (!have_table) {
                pred_table = t;
                have_table = true;
            }
        }

        const uint8_t edge_byte = source_sb.edge_byte;

        QSearch q_search(first_sb ? 0 : qpred, lambda_sb, first_sb);
        double best_rd = kInf;
        BestCand best;

        for (bool searching = true; searching;) {
            const int q = q_search.q();
            BitVec qbits;
            write_q_delta(qbits, qpred, q);
            const int qbits_n = static_cast<int>(qbits.size());

            BestCand cand;
            cand.q = q;
            cand.bits = qbits_n;
            float total_dist = 0.0f;

            for (int pi = 0; pi < nplanes; ++pi) {
                int p = plane_order[pi];
                auto& pr = prs[p];
                auto& pc = cand.planes[p];
                pc = PlaneCand{};
                pc.plane = p;
                pc.quads = pr.quads;
                pc.stride = pr.stride;
                pc.vis_w = static_cast<int>(width_);
                pc.vis_h = static_cast<int>(height_);
                pc.sb_x = static_cast<int>(sbx * 32u);
                pc.sb_y = static_cast<int>(sby * 32u);
                pc.chroma = pr.chroma;
                pc.luma_like = pr.luma_like;
                pc.edge_byte = p == 3 ? uint8_t{0} : edge_byte;  // alpha is never masked
                pc.lambda = lambda_sb * (pr.chroma ? 2.0 : 1.0);
                double plane_x = lambda_sb * (pr.chroma ? 2.0 : 1.0);
                if (p == 3 || edge_byte != 15) {
                    plane_x *= 1.0;
                } else {
                    plane_x *= kB2EdgeWeight;
                }
                // Chroma also uses regular 1 unless edge byte == 15.
                if (!pr.chroma && p != 3 && edge_byte == 15) {
                    plane_x *= kB2EdgeWeight;
                }
                if (pr.chroma && edge_byte == 15) {
                    plane_x *= kB2EdgeWeight;
                }
                pc.plane_x = plane_x;
                pc.dist_scale = runtime::pow(plane_x, kB2DistB) * kB2DistA * 1.0;

                for (int qi = 0; qi < pr.quads; ++qi) {
                    for (int sub = 0; sub < 4; ++sub) {
                        pc.premetric[qi][sub] = premetric[p][qi][sub];
                    }
                }

                uint8_t* mode_bufs[2];
                uint8_t mbuf0[1024]{};
                uint8_t mbuf1[1024]{};
                mode_bufs[0] = mbuf0;
                mode_bufs[1] = mbuf1;

                uint32_t prevc = has_left ? pr.state.ctrl[sb_index - 1] : 0u;

                // NOTE: state.ctrl stores the control of the left SB;
                // for current row it is overwritten after each SB.
                if (!has_left) {
                    prevc = 0;
                }
                encode_plane_candidate(
                    pc,
                    pdct[p],
                    nb[p],
                    pred_table,
                    prevc,
                    q,
                    static_cast<int>(sbx * 32u),
                    static_cast<int>(sby * 32u),
                    static_cast<int>(width_),
                    static_cast<int>(height_),
                    pbase[p],
                    pr.stride,
                    weights.quadrant(p, sbx, sby, 0, pr.stride),
                    mode_bufs);

                cand.bits += pc.plane_bits;
                total_dist = total_dist + pc.plane_dist;
                cand.raw[p] = pc.raw_metric;
                cand.target_ctrl[p] = pc.target_ctrl;
                cand.planes[p] = pc;
                cand.dc_out[p][0] = 0;  // filled below
                cand.dc_count[p] = pc.dc.nblocks;

                for (int i = 0; i < pc.dc.nblocks; ++i) {
                    cand.dc_out[p][i] = pc.dc.dc[i];
                }

                // Save selected recon from chosen mode buffer
                std::copy_n(
                    mode_bufs[pc.chosen_mode],
                    pr.chroma ? 16 * 16 : 32 * 32,
                    cand.recon[p]);
            }

            cand.dist = total_dist;
            const double rd =
                static_cast<double>(total_dist) * lambda_sb + static_cast<double>(cand.bits);
            searching = q_search.next(rd);
            if (best_rd > rd) {
                best_rd = rd;
                cand.valid = true;
                best = std::move(cand);
            }
        }

        // Finalize SB best: write q delta + per-plane control/DC/AC.
        BitVec sb_bits;
        write_q_delta(sb_bits, qpred, best.q);
        for (int pi = 0; pi < nplanes; ++pi) {
            int p = plane_order[pi];
            auto& pc = best.planes[p];
            sb_bits.append(pc.header_bits);
            write_plane_ac(sb_bits, pc, pdct[p], best.q);
        }
        const int actual_bits = static_cast<int>(sb_bits.size());

        // Update neighbor grids/control/q state from best.
        for (int pi = 0; pi < nplanes; ++pi) {
            int p = plane_order[pi];
            auto& pr = prs[p];
            auto& pc = best.planes[p];
            const int n = pr.chroma ? 4 : 16;
            for (int i = 0; i < n; ++i) {
                const int spatial = kB2Order[i];
                pr.state.dc_spatial[sb_index][spatial] = pc.dc.dc[i];
            }
            pr.state.ctrl[sb_index] = best.target_ctrl[p];
        }

        // Save SB result
        auto& sbr = sbs[sb_index];
        sbr.q = best.q;
        sbr.bits = actual_bits;
        for (int p = 0; p < 5; ++p) {
            sbr.raw[p] = best.raw[p];
        }
        sbr.edge = edge_byte;
        sbr.stream = std::move(sb_bits);
        sbr.dist_float = best.dist;

        for (int pi = 0; pi < nplanes; ++pi) {
            int p = plane_order[pi];
            sbr.dc_count[p] = best.dc_count[p];
            for (int i = 0; i < best.dc_count[p]; ++i) {
                sbr.dc[p][i] = best.dc_out[p][i];
            }
            const int sz = prs[p].chroma ? 256 : 1024;
            std::copy_n(best.recon[p], sz, sbr.recon[p]);
        }
    };

    for_each_cell(
        slice_tops,
        sb_cols,
        threads_for(options_.threads, sbs.size()),
        encode_superblock);
    std::vector<uint16_t> meta_codes =
        metadata_codes(slices, sbs, sb_cols, options_.encode_alpha, hdr_active);

    // Keep the pre-deblock reconstruction as a candidate search reference.
    {
        auto build_pre = [&](int p, uint32_t pw, uint32_t ph, uint32_t stride, bool chroma) {
            PaddedPlane pp;
            pp.width = stride;
            pp.height = ph;
            pp.pixels.assign(static_cast<size_t>(stride) * ph, 0);

            for (uint32_t sby = 0; sby < sb_rows_eff; ++sby) {
                for (uint32_t sbx = 0; sbx < sb_cols; ++sbx) {
                    const auto& sbr = sbs[sby * sb_cols + sbx];
                    const int blk = chroma ? 16 : 32;

                    for (int y = 0; y < blk && sby * blk + y < ph; ++y) {
                        const uint32_t dy = sby * blk + y;
                        const uint32_t dx0 = sbx * blk;

                        if (dx0 < pw) {
                            const uint32_t n = std::min<uint32_t>(blk, pw - dx0);

                            std::copy_n(
                                sbr.recon[p] + y * blk,
                                n,
                                pp.pixels.data() + static_cast<size_t>(dy) * stride + dx0);
                        }
                    }
                }
            }

            return pp;
        };

        state_->next_search_pre_y = build_pre(0, ya_w, ya_h, ya_w, false);
        state_->next_search_pre_cr = build_pre(1, ya_w >> 1, ya_h >> 1, ya_w >> 1, true);
        state_->next_search_pre_cb = build_pre(2, ya_w >> 1, ya_h >> 1, ya_w >> 1, true);
        if (alpha_active) {
            state_->next_search_pre_a = build_pre(3, ya_w, ya_h, ya_w, false);
        } else if (constant_alpha) {
            state_->next_search_pre_a = alpha;
        }
        if (hdr_active) {
            state_->next_search_pre_h = build_pre(4, ya_w, ya_h, ya_w, false);
        }
    }

    // Packet flags baseline.
    const uint32_t raw_flags = static_cast<uint32_t>((options_.deb_flags & 0xC000u) | 0xFFu);
    uint32_t packet_flags = raw_flags;

    if (frame_lambda >= 32768.0) {
        packet_flags = 0xC000u;
    }

    float maxdist = 0.0f;
    float sumdist = 0.0f;
    double dist_total = 0.0;
    for (const auto& s : sbs) {
        maxdist = std::max(maxdist, s.dist_float);
        sumdist += s.dist_float;
        dist_total += static_cast<double>(s.dist_float);
    }

    const float avgdist = sumdist / static_cast<float>(sb_total);

    if (avgdist < 8000.0f) {
        packet_flags = (packet_flags & 0xFFFFFF00u) | 24u;
    }
    if (maxdist < 3600.0f) {
        packet_flags = 0xC000u;
    }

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

    if (options_.encode_alpha && constant_alpha) {
        packet_flags = base_flags | (static_cast<uint32_t>(alpha_value) << 24) | 0xE2000u;
    } else {
        packet_flags = base_flags | 0x62000u;
    }

    // Build raw (pre-deblock) slice bitstreams.
    std::vector<BitVec> raw_slice_bits(slices.slice_count);
    std::vector<uint64_t> raw_slice_len(slices.slice_count, 0);

    for (uint32_t sl = 0; sl < slices.slice_count; ++sl) {
        const uint32_t y_start = (sl == 0) ? 0u : slices.slices[sl - 1];
        const uint32_t y_end = slices.slices[sl];
        const uint32_t sb_y0 = y_start >> 5;
        const uint32_t sb_y1 = std::min<uint32_t>((y_end + 31u) >> 5, sb_rows_eff);

        for (uint32_t sby = sb_y0; sby < sb_y1; ++sby) {
            for (uint32_t sbx = 0; sbx < sb_cols; ++sbx) {
                const auto& s = sbs[sby * sb_cols + sbx];
                raw_slice_bits[sl].append(s.stream);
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

    std::vector<uint8_t> packet;

    const uint32_t final_flags = packet_flags;
    bool need_deblock = ((final_flags & 0xC000u) != 0xC000u);

    if (!need_deblock) {
        packet = build_packet(final_flags, raw_slice_bits);

        FrameResult fr;
        fr.packet = std::move(packet);
        fr.keyframe = true;
        fr.constant_alpha = options_.encode_alpha && constant_alpha;
        fr.meta_codes = std::move(meta_codes);
        fr.counted_bytes = counted_bytes;
        fr.dist_total = dist_total;
        fr.est_bytes = est_bytes;

        return fr;
    }

    const uint32_t ya_desc_w = (width_ + 31u) & ~31u;
    const int lr_n = static_cast<int>(h16 / 8u) - 1;
    const int ud_n = static_cast<int>(ya_desc_w / 8u) - 1;

    // Baseline decode packet: low flag byte cleared.
    const uint32_t decode_flags = final_flags & 0xFFFFFF00u;
    std::vector<uint8_t> base_pkt = build_packet(decode_flags, raw_slice_bits);

    const auto baseline = state_->decoder->decode(base_pkt, true);
    if (!baseline) {
        return std::unexpected(baseline.error());
    }

    const std::vector<uint8_t> p0 = packed_luma(**baseline);
    std::vector<uint8_t> p1(static_cast<size_t>(ya_w) * sb_rows_eff * 32u, 0u);

    for (uint32_t sby = 0; sby < sb_rows_eff; ++sby) {
        for (uint32_t sbx = 0; sbx < sb_cols; ++sbx) {
            const auto& sbr = sbs[sby * sb_cols + sbx];
            for (uint32_t line = 0; line < 32; ++line) {
                std::copy_n(
                    sbr.recon[0] + line * 32,
                    32,
                    p1.data() + static_cast<size_t>(sby * 32u + line) * ya_w + sbx * 32u);
            }
        }
    }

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

    if ((final_flags & 0x8000u) == 0) {
        run_dir(true, lr_bits, lr_res);
    } else {
        lr_res = 0;
    }

    if ((final_flags & 0x4000u) == 0) {
        run_dir(false, ud_bits, ud_res);
    } else {
        ud_res = 0;
    }

    uint32_t out_flags = final_flags;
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
        packet = build_packet(out_flags, raw_slice_bits);
        FrameResult fr;
        fr.packet = std::move(packet);
        fr.keyframe = true;
        fr.constant_alpha = options_.encode_alpha && constant_alpha;
        fr.meta_codes = std::move(meta_codes);
        fr.counted_bytes = counted_bytes;
        fr.dist_total = dist_total;
        fr.est_bytes = est_bytes;
        return fr;
    }

    uint32_t mask_flags = 0x10000u;

    if (lr_res == 0x8000) {
        mask_flags = 0x18000u;
    }
    if (ud_res == 0x4000) {
        mask_flags = (lr_res != 0x8000) ? 0x14000u : 0x1C000u;
    }
    out_flags = final_flags | mask_flags;

    packet = build_packet(
        out_flags,
        add_deblock_masks(
            raw_slice_bits,
            static_cast<size_t>(raw_slice_len[0]),
            (out_flags & 0x8000u) == 0 ? &lr_bits : nullptr,
            (out_flags & 0x4000u) == 0 ? &ud_bits : nullptr));

    FrameResult fr;
    fr.packet = std::move(packet);
    fr.keyframe = true;
    fr.constant_alpha = options_.encode_alpha && constant_alpha;
    fr.meta_codes = std::move(meta_codes);
    fr.counted_bytes = counted_bytes;
    fr.dist_total = dist_total;
    fr.est_bytes = est_bytes;

    return fr;
}

std::vector<uint8_t> Bink2Encoder::build_extended_header(bool drop_alpha) const {
    std::vector<uint8_t> out;

    if (options_.encode_hdr) {
        const auto md = last_hdr_metadata_[0] || last_hdr_metadata_[5]
            ? last_hdr_metadata_
            : compute_hdr_metadata(options_.hdr_nits);

        for (int i = 0; i < 6; ++i) {
            const uint16_t v = static_cast<uint16_t>(md[i]);
            out.push_back(static_cast<uint8_t>(v));
            out.push_back(static_cast<uint8_t>(v >> 8));
        }
    }

    out.insert(out.end(), {0x00, 0x0c, 0xea, 0x87});
    const uint32_t planes =
        3u + (options_.encode_alpha ? 1u : 0u) + (options_.encode_hdr ? 1u : 0u);
    const uint32_t slices_n = b2_effective_slices(options_.slice_count, height_);
    const uint32_t slots = std::max<uint32_t>(2u, slices_n);
    drop_alpha = drop_alpha && options_.encode_alpha;
    const uint32_t kept = planes - (drop_alpha ? 1u : 0u);
    const auto block_bytes = [&](uint32_t n) {
        return (4u + 2u * n * slots + 3u) & ~3u;
    };

    out.insert(out.end(), block_bytes(planes) - block_bytes(kept), 0);
    out.push_back(0x00);
    out.push_back(static_cast<uint8_t>(slots));
    out.push_back(static_cast<uint8_t>(kept));
    out.push_back(0x05);

    const auto& codes =
        (state_ && state_->have_header_meta) ? state_->header_meta_codes : last_meta_codes_;

    for (uint32_t i = 0; i < planes * slots; ++i) {
        if (drop_alpha && i % planes == 3u) {
            continue;
        }
        const uint16_t v = i < planes * slices_n && i < codes.size() ? codes[i] : uint16_t{0};
        out.push_back(static_cast<uint8_t>(v));
        out.push_back(static_cast<uint8_t>(v >> 8));
    }

    while ((out.size() & 3u) != 0) {
        out.push_back(0);
    }

    out.push_back('A');
    out.push_back('C');
    out.push_back('M');
    out.push_back('X');

    return out;
}

Expected<Bink2Encoder::FrameResult> Bink2Encoder::encode_frame_to_target(
    const VideoFrameView& frame,
    bool keyframe,
    uint32_t target_bytes) const {
    const uint32_t luma_w = (width_ + 31u) & ~31u;
    const uint32_t luma_h = (height_ + 31u) & ~31u;
    const uint32_t sb_cols = luma_w >> 5;
    const uint32_t sb_rows = luma_h >> 5;
    const uint32_t sb_total = sb_cols * sb_rows;
    const uint32_t slices = b2_effective_slices(options_.slice_count, height_);
    const uint32_t header_bits = slices > 2u ? 32u * slices : 64u;

    RateSearch& search = state_->rate;
    if (!state_->rate_ready) {
        // Sizes of an all-skip inter frame and of a minimal keyframe.
        const uint32_t skip_bits = sb_cols <= 1u ? 3u * sb_rows
            : sb_cols <= 2u                      ? 5u * sb_rows
                                                 : sb_rows * (sb_cols + 3u);
        const uint32_t key_bits =
            7u + (options_.encode_alpha ? 2u : 0u) + (options_.encode_hdr ? 3u : 0u);

        search.init((header_bits + skip_bits) >> 3, (sb_total * key_bits + 100u * slices) >> 3);
        state_->rate_ready = true;
    }

    const float quality = static_cast<float>(options_.quality_override);
    const bool fixed_quality = quality > 0.000001f;

    int32_t target = static_cast<int32_t>(target_bytes);
    int32_t tolerance = std::max(10, target / 10);
    // A promoted keyframe may use at least this many bytes.
    int32_t key_target =
        static_cast<int32_t>((luma_w * luma_h + (luma_w >> 1) * (luma_h >> 1)) / 930u);
    int32_t key_tolerance = key_target / 10;

    if (key_target < target) {
        key_target = target;
        key_tolerance = tolerance;
    }

    // Budgets of about 2 GB wrap around, as RAD's do.
    const auto size_limit = static_cast<int32_t>(
        static_cast<uint32_t>(key_target) + static_cast<uint32_t>(key_tolerance));
    const auto is_near_target = [&target, &tolerance](int32_t size) {
        const uint32_t distance = static_cast<uint32_t>(target) - static_cast<uint32_t>(size);
        return static_cast<int32_t>(distance > INT32_MAX ? 0u - distance : distance) <= tolerance;
    };

    // An inter frame coded almost entirely as intra blocks is promoted to a
    // keyframe once its search has settled. The promotion is undone if the
    // keyframe turns out worse than the best inter trial.
    bool promoted = false;
    double best_cost = static_cast<double>(sb_total) * 9.999999616903162e35;
    int32_t best_size = std::numeric_limits<int32_t>::max();
    constexpr double kSimilarCost = 100000.0;

    auto source = Bink2SourceFrame::prepare(frame, width_, height_, options_);
    if (!source) {
        return std::unexpected(source.error());
    }

    FrameResult result;
    for (;;) {
        search.begin(keyframe, static_cast<uint32_t>(target));
        bool promote = false;
        double cost = 0.0;
        int32_t size = 0;

        for (uint32_t tries = 1;; ++tries) {
            const double lambda = fixed_quality ? static_cast<double>(quality) : search.lambda();
            std::vector<uint64_t> slice_bits;
            auto r = keyframe ? encode_keyframe_impl(*source, lambda, &slice_bits)
                              : encode_inter_frame_impl(*source, lambda, &slice_bits);
            if (!r) {
                return r;
            }
            result = std::move(*r);

            // Slice padding and deblock masks are not part of the estimate.
            uint64_t bits = header_bits;
            for (const uint64_t n : slice_bits) {
                bits += n;
            }

            size = static_cast<int32_t>((bits + 7u) >> 3);
            cost = result.dist_total;

            if (!search.add(lambda, static_cast<uint32_t>(size))) {
                break;
            }

            if (!promoted && cost < best_cost) {
                const bool better =
                    best_cost - cost >= kSimilarCost ? size <= size_limit : size < best_size;
                if (better) {
                    best_cost = cost;
                    best_size = size;
                }
            }

            // RAD compares the size with the limit here as unsigned numbers.
            if (!keyframe && !promoted
                && static_cast<uint32_t>(size) < static_cast<uint32_t>(size_limit)
                && result.sb_count != 0u && 100u * result.intra_sb_count / result.sb_count > 90u) {
                promote = true;
            }

            if (fixed_quality || tries >= 16u || is_near_target(size)) {
                break;
            }
        }

        if (promote) {
            promoted = true;
            keyframe = true;
            if (target < key_target) {
                target = key_target;
                tolerance = key_tolerance;
            }
            continue;
        }

        if (promoted && keyframe && cost > best_cost) {
            const bool revert =
                cost - best_cost < kSimilarCost ? best_size < size : best_size <= size_limit;
            if (revert) {
                keyframe = false;
                continue;
            }
        }

        break;
    }

    result.keyframe = keyframe;

    return result;
}

Expected<void> Bink2Encoder::commit_frame(const FrameResult& result) const {
    if (!state_) {
        return {};
    }
    const bool alpha = options_.encode_alpha;
    const bool hdr = options_.encode_hdr;

    const auto decoded = state_->decoder->decode(result.packet, result.keyframe);
    if (!decoded) {
        return std::unexpected(decoded.error());
    }
    state_->decoder->accept();

    // The planes cover whole superblocks. The decoder never writes the rows
    // below the 16-aligned picture height, which stay zero.
    const FramePlaneSet& ps = **decoded;
    const uint32_t ya_w = state_->ya_w;
    const uint32_t h16 = state_->h16;
    const uint32_t ya_h = state_->ya_h;

    copy_plane_owned(ps.y, ya_w, h16, ya_h, state_->prev_y);
    copy_plane_owned(ps.cr, ya_w >> 1, h16 >> 1, ya_h >> 1, state_->prev_cr);
    copy_plane_owned(ps.cb, ya_w >> 1, h16 >> 1, ya_h >> 1, state_->prev_cb);
    if (alpha) {
        copy_plane_owned(ps.alpha, ya_w, h16, ya_h, state_->prev_a);
    }
    if (hdr) {
        copy_plane_owned(ps.hdr, ya_w, h16, ya_h, state_->prev_h);
    }

    if (!result.meta_codes.empty()) {
        // RAD keeps the per-slice/per-plane maximum raw metric over all
        // frames; the extended header is written
        // from the last frame's merged maxima.
        if (!state_->have_header_meta
            || state_->header_meta_codes.size() < result.meta_codes.size()) {
            state_->header_meta_codes.resize(result.meta_codes.size(), 0);
        }
        for (size_t i = 0; i < result.meta_codes.size(); ++i) {
            state_->header_meta_codes[i] =
                std::max(state_->header_meta_codes[i], result.meta_codes[i]);
        }
        state_->have_header_meta = true;
    }

    state_->have_prev = true;

    // A plane that this frame doesn't have stays as it was.
    const auto take = [](PaddedPlane& prev, PaddedPlane& next) {
        if (next.pixels.empty()) {
            return;
        }
        std::swap(prev, next);
        next.pixels.clear();
    };

    take(state_->prev_search_pre_y, state_->next_search_pre_y);
    take(state_->prev_search_pre_cr, state_->next_search_pre_cr);
    take(state_->prev_search_pre_cb, state_->next_search_pre_cb);
    take(state_->prev_search_pre_a, state_->next_search_pre_a);
    take(state_->prev_search_pre_h, state_->next_search_pre_h);

    return {};
}

Expected<std::vector<uint8_t>> Bink2Encoder::encode_frame(const VideoFrameView& frame) const {
    Bink2FrameParams params;
    const uint32_t fps_num = options_.frame_rate != 0u ? options_.frame_rate : 1u;
    const uint32_t fps_den = options_.frame_rate_div != 0u ? options_.frame_rate_div : 1u;
    const uint64_t rate = options_.data_rate != 0u
        ? options_.data_rate
        : automatic_data_rate(true, width_, height_, fps_num, fps_den, 0, 0);

    params.target_bytes = static_cast<uint32_t>(rate * fps_den / fps_num);
    return encode_frame(frame, params);
}

Expected<std::vector<uint8_t>> Bink2Encoder::encode_frame(
    const VideoFrameView& frame,
    const Bink2FrameParams& params) const {
    if (!state_) {
        return std::unexpected(Error{ErrorCode::InvalidState, "Encoder was not initialized."});
    }
    const bool keyframe = params.keyframe || !state_->have_prev;

    auto r = encode_frame_to_target(frame, keyframe, params.target_bytes);
    if (!r) {
        return std::unexpected(r.error());
    }

    FrameResult res = std::move(*r);
    last_frame_keyframe_ = res.keyframe;
    last_constant_alpha_ = res.constant_alpha;
    last_frame_counted_bytes_ = res.counted_bytes;
    last_meta_codes_ = res.meta_codes;

    if (options_.encode_hdr) {
        last_hdr_metadata_ = compute_hdr_metadata(options_.hdr_nits);
    }

    if (auto c = commit_frame(res); !c) {
        return std::unexpected(c.error());
    }

    return res.packet;
}

uint32_t bink2_container_slice_flags(uint32_t requested, uint32_t height) noexcept {
    return b2_slice_flags(b2_effective_slices(requested, height));
}

}  // namespace bink2
