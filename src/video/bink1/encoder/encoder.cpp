#include "bink2/encoder/encoder.hpp"
#include "bink2/core/bit_writer.hpp"
#include "bink2/video/frame_buffer.hpp"
#include "video/bink1/encoder/detail.hpp"
#include "video/encoder_plane.hpp"
#include "core/parallel_grid.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <queue>
#include <string>
#include <vector>

namespace bink2::bink1_encoder_detail {

struct Bink1ProfileState {
    std::array<std::array<int, 83>, 4> p{};
    bool initialized = false;

    void ensure_init() {
        if (initialized) {
            return;
        }

        p[0] = bink1_raw_profile_template(0);
        p[1] = bink1_raw_profile_template(1);
        p[2] = bink1_raw_profile_template(1);
        p[3] = bink1_raw_profile_template(2);
        initialized = true;
    }
};

namespace {

struct Bink1AllocNode {
    double ratio;
    uint64_t seq;
    uint32_t idx;
};

struct Bink1AllocLess {
    bool operator()(const Bink1AllocNode& a, const Bink1AllocNode& b) const noexcept {
        if (a.ratio != b.ratio) {
            return a.ratio < b.ratio;
        }
        return a.seq < b.seq;
    }
};

void bink1_finish_alloc(std::vector<ExactBlock>& blocks) noexcept {
    for (auto& b : blocks) {
        const auto& r = b.recs[static_cast<size_t>(b.chosen)];

        b.cc = r.cost;
        b.ce = r.err;
        b.cv = r.val;
        b.cm = r.mode;
    }
}

void bink1_alloc_quality(std::vector<ExactBlock>& blocks, double threshold) noexcept {
    std::priority_queue<Bink1AllocNode, std::vector<Bink1AllocNode>, Bink1AllocLess> pq;
    uint64_t seq = 0;

    for (size_t i = 0; i < blocks.size(); ++i) {
        auto& b = blocks[i];
        b.chosen = 0;
        if (b.recs.size() > 1) {
            const uint32_t den = static_cast<uint32_t>(b.recs[1].cost - b.recs[0].cost);
            const double r =
                static_cast<double>(b.recs[0].err - b.recs[1].err) / static_cast<double>(den);
            pq.push(Bink1AllocNode{r, seq++, static_cast<uint32_t>(i)});
        }
    }

    while (!pq.empty()) {
        const Bink1AllocNode node = pq.top();
        pq.pop();
        if (threshold > 0.0 && threshold > node.ratio) {
            break;
        }

        auto& b = blocks[node.idx];
        const int ch = b.chosen;
        b.chosen = ch + 1;
        if (static_cast<size_t>(ch + 2) < b.recs.size()) {
            const uint32_t den = static_cast<uint32_t>(
                b.recs[static_cast<size_t>(ch + 2)].cost
                - b.recs[static_cast<size_t>(ch + 1)].cost);
            const double r = static_cast<double>(
                                 b.recs[static_cast<size_t>(ch + 1)].err
                                 - b.recs[static_cast<size_t>(ch + 2)].err)
                / static_cast<double>(den);
            pq.push(Bink1AllocNode{r, seq++, node.idx});
        }
    }

    bink1_finish_alloc(blocks);
}

// Exact budget allocator, for frames with a target size.
void bink1_alloc_budget(std::vector<ExactBlock>& blocks, uint32_t target_bytes) noexcept {
    const uint32_t shifted = target_bytes << 11;
    int32_t budget;
    int32_t slack;

    if (shifted < target_bytes || (target_bytes & 0x100000u) != 0u) {
        budget = 0x7FFFFFFF;
        slack = 0x7FFFFFFF;
    } else {
        budget = static_cast<int32_t>(shifted);
        slack = budget / 10;
    }

    // Wraps around in RAD as well, when large pictures need more than 2^31 at least.
    const auto spend = [&](int32_t cost) {
        budget = static_cast<int32_t>(static_cast<uint32_t>(budget) - static_cast<uint32_t>(cost));
    };
    std::vector<int32_t> next_delta(blocks.size(), 0);
    std::priority_queue<Bink1AllocNode, std::vector<Bink1AllocNode>, Bink1AllocLess> pq;
    uint64_t seq = 0;

    for (size_t i = 0; i < blocks.size(); ++i) {
        auto& b = blocks[i];
        b.chosen = 0;
        spend(b.recs[0].cost);
        if (b.recs.size() > 1) {
            const int32_t den = b.recs[1].cost - b.recs[0].cost;
            next_delta[i] = den;
            const double r =
                static_cast<double>(b.recs[0].err - b.recs[1].err) / static_cast<double>(den);
            pq.push(Bink1AllocNode{r, seq++, static_cast<uint32_t>(i)});
        }
    }

    while (budget > 0 || static_cast<int32_t>(0u - static_cast<uint32_t>(budget)) < slack) {
        if (pq.empty()) {
            break;
        }

        const Bink1AllocNode node = pq.top();
        pq.pop();
        auto& b = blocks[node.idx];
        const int ch = b.chosen;
        const int32_t errdiff =
            b.recs[static_cast<size_t>(ch)].err - b.recs[static_cast<size_t>(ch + 1)].err;
        if (budget <= 0 && errdiff < 4096) {
            break;
        }

        spend(next_delta[node.idx]);
        b.chosen = ch + 1;
        if (static_cast<size_t>(ch + 2) < b.recs.size()) {
            const int32_t den =
                b.recs[static_cast<size_t>(ch + 2)].cost - b.recs[static_cast<size_t>(ch + 1)].cost;
            next_delta[node.idx] = den;
            const double r = static_cast<double>(
                                 b.recs[static_cast<size_t>(ch + 1)].err
                                 - b.recs[static_cast<size_t>(ch + 2)].err)
                / static_cast<double>(den);
            pq.push(Bink1AllocNode{r, seq++, node.idx});
        }
    }

    bink1_finish_alloc(blocks);
}

struct Bink1ExactPlaneCtx {
    const PaddedPlane* plane{nullptr};
    bool luma{false};

    uint32_t w{0};
    uint32_t h{0};
    uint32_t bw{0};
    uint32_t rows{0};
    uint32_t cw{0};
    uint32_t ch{0};
    size_t low_base{0};
    size_t high_base{0};

    std::array<int, 83> profile{};
};

void bink1_profile_tail(
    std::array<int, 83>& p,
    const Bink1PlaneStats& st,
    uint32_t plane_width) noexcept {
    if (st.count[0] > 10u) {
        p[10] = static_cast<int>(st.bits[0]);
        p[14] = static_cast<int>(st.count[0]) + 1;
    }

    if (st.count[1] > 10u) {
        p[20] = static_cast<int>(st.bits[1]);
        p[24] = static_cast<int>(st.count[1]) + 1;
    }

    if (st.count[2] > 10u) {
        p[30] = static_cast<int>(st.bits[2]);
        p[32] = static_cast<int>(st.count[2]) + 1;
    }

    const uint32_t b2 = st.count[3] >> 3;

    if (b2 > 10u) {
        p[35] = static_cast<int>(st.bits[3]);
        p[39] = static_cast<int>(b2) + 1;
    }

    int motion_add = static_cast<int>(plane_width);

    if (st.count[4] > 10u) {
        motion_add = static_cast<int>(st.bits[4]);
        p[49] = static_cast<int>(st.count[4]) + 1;
    }
    if (st.count[5] > 10u) {
        p[45] = static_cast<int>(st.bits[5]);
    }
    p[45] += motion_add;

    if (st.count[6] > 10u) {
        p[55] = static_cast<int>(st.bits[6]);
        p[59] = static_cast<int>(st.count[6]) + 1;
    }

    if (st.count[7] > 10u) {
        p[65] = static_cast<int>(st.bits[7]);
        p[69] = static_cast<int>(st.count[7]) + 1;
    }

    if (st.count[8] > 10u) {
        p[75] = static_cast<int>(st.bits[8]);
        p[79] = static_cast<int>(st.count[8]) + 1;
    }
}

void bink1_profile_finish(std::array<int, 83>& p) noexcept {
    // 32 bits as well.
    p[30] = static_cast<int>(
        static_cast<uint32_t>(p[31])
        + (static_cast<uint32_t>(p[30]) << 8) / static_cast<uint32_t>(p[32])
        - static_cast<uint32_t>(p[2]));
}

}  // namespace

// A constant alpha plane takes no part in the allocation and gets no data here,
// but still updates its entropy profile and the reference of the next frame.
[[nodiscard]] std::array<std::vector<uint8_t>, 4> encode_binkk_frame_exact(
    const PaddedPlane& y_plane,
    const PaddedPlane& cr_plane,
    const PaddedPlane& cb_plane,
    const PaddedPlane* alpha_plane,
    bool alpha_is_constant,
    uint32_t target_bytes,
    bool quality_mode,
    double quality_threshold,
    bool keyframe,
    Bink1ProfileState& prof_state,
    std::array<PaddedPlane, 4>* recon_planes,
    const std::array<PaddedPlane, 4>* prev_planes,
    bool modern_format,
    bool legacy_color,
    uint32_t wanted_threads) {
    const PaddedPlane* planes[4] = {&y_plane, &cr_plane, &cb_plane, alpha_plane};
    const int nplanes = alpha_plane != nullptr && !alpha_is_constant ? 4 : 3;
    Bink1ExactPlaneCtx ctx[4];
    std::vector<ExactBlock> low_all;
    std::vector<ExactBlock> high_all;
    prof_state.ensure_init();

    for (int p = 0; p < (alpha_plane != nullptr ? 4 : 3); ++p) {
        const PaddedPlane* prev = (!keyframe && prev_planes != nullptr)
            ? &(*prev_planes)[static_cast<size_t>(p)]
            : nullptr;
        auto& prof = prof_state.p[static_cast<size_t>(p)];

        bink1_update_entropy_profile(
            prof,
            planes[p]->pixels.data(),
            prev != nullptr ? prev->pixels.data() : nullptr,
            planes[p]->pixels.size());
    }
    for (int k = 0; k < 4; ++k) {
        bink1_rotate_profile(prof_state.p[static_cast<size_t>(k)]);
    }

    for (int p = 0; p < nplanes; ++p) {
        auto& c = ctx[p];
        const PaddedPlane* prev = (!keyframe && prev_planes != nullptr)
            ? &(*prev_planes)[static_cast<size_t>(p)]
            : nullptr;

        c.plane = planes[p];
        c.luma = (p == 0);
        c.w = c.plane->width;
        c.h = c.plane->height;
        c.bw = c.w >> 3;
        c.rows = c.h >> 3;
        c.cw = c.w >> 4;
        c.ch = c.h >> 4;
        c.low_base = low_all.size();
        c.high_base = high_all.size();
        c.profile = prof_state.p[static_cast<size_t>(p)];

        // The candidates of a block don't depend on those of others.
        const uint32_t threads =
            threads_for(wanted_threads, static_cast<size_t>(c.bw) * c.rows / 16);
        low_all.resize(c.low_base + static_cast<size_t>(c.bw) * c.rows);
        for_each_cell(std::vector<bool>(c.rows, true), 1, threads, [&](uint32_t row, uint32_t) {
            for (uint32_t col = 0; col < c.bw; ++col) {
                uint8_t src[64];
                for (uint32_t r = 0; r < 8; ++r) {
                    const uint8_t* ptr =
                        c.plane->pixels.data() + static_cast<size_t>(row * 8 + r) * c.w + col * 8;
                    for (uint32_t k = 0; k < 8; ++k) {
                        src[r * 8 + k] = ptr[k];
                    }
                }

                auto& low_block = low_all[c.low_base + static_cast<size_t>(row) * c.bw + col];
                std::vector<ExactRec> recs;
                if (keyframe || prev == nullptr) {
                    recs = bink1_make_low_candidates(src, c.profile);
                } else {
                    int dx = 0;
                    int dy = 0;
                    bink1_motion_search(*c.plane, *prev, col * 8u, row * 8u, dx, dy);
                    low_block.dx = dx;
                    low_block.dy = dy;

                    uint8_t prev_same[64];
                    uint8_t prev_mv[64];
                    for (uint32_t r = 0; r < 8; ++r) {
                        const uint8_t* ps = prev->pixels.data()
                            + static_cast<size_t>(row * 8 + r) * prev->width + col * 8;
                        const uint8_t* pm = prev->pixels.data()
                            + static_cast<size_t>(static_cast<int>(row * 8) + dy + r) * prev->width
                            + static_cast<int>(col * 8) + dx;
                        for (uint32_t k = 0; k < 8; ++k) {
                            prev_same[r * 8 + k] = ps[k];
                            prev_mv[r * 8 + k] = pm[k];
                        }
                    }
                    recs = bink1_make_low_candidates_inter(src, prev_same, prev_mv, c.profile);
                }

                bink1_trunc_even(recs, 32);
                for (auto& r : recs) {
                    r.cost += c.profile[0];
                }
                low_block.recs = std::move(recs);
            }
        });

        high_all.resize(c.high_base + static_cast<size_t>(c.cw) * c.ch);
        for_each_cell(std::vector<bool>(c.ch, true), 1, threads, [&](uint32_t cy, uint32_t) {
            for (uint32_t cx = 0; cx < c.cw; ++cx) {
                uint8_t src16[256];
                for (uint32_t r = 0; r < 16; ++r) {
                    const uint8_t* ptr =
                        c.plane->pixels.data() + static_cast<size_t>(cy * 16 + r) * c.w + cx * 16;
                    for (uint32_t k = 0; k < 16; ++k) {
                        src16[r * 16 + k] = ptr[k];
                    }
                }

                uint8_t prev16[256];
                if (!keyframe && prev != nullptr) {
                    for (uint32_t r = 0; r < 16; ++r) {
                        const uint8_t* ptr = prev->pixels.data()
                            + static_cast<size_t>(cy * 16 + r) * prev->width + cx * 16;
                        for (uint32_t k = 0; k < 16; ++k) {
                            prev16[r * 16 + k] = ptr[k];
                        }
                    }
                }

                high_all[c.high_base + static_cast<size_t>(cy) * c.cw + cx].recs =
                    bink1_make_high_candidates(
                        src16,
                        c.profile,
                        (!keyframe && prev != nullptr) ? prev16 : nullptr,
                        keyframe);
            }
        });
    }

    // RAD allocates all Y/Cr/Cb low blocks from one shared budget.
    if (quality_mode) {
        bink1_alloc_quality(low_all, quality_threshold);
    } else {
        bink1_alloc_budget(low_all, target_bytes);
    }

    // Merge level: append each cell's mode-15 aggregate of chosen 8x8 blocks,
    // apply the RAD slope Pareto hull, then run the shared high-block allocator.
    // RAD keeps one running position through the low blocks: the
    // bottom-strip accounting advances by only `bottom_advance(bw)` blocks,
    // which is not always a whole row, so the high-cell aggregates of later
    // planes include shifted entries. The scatter pass afterwards uses the
    // correct position.
    auto low_cost_at = [&](size_t idx) -> int32_t {
        return idx < low_all.size() ? low_all[idx].cc : 0;
    };
    auto low_err_at = [&](size_t idx) -> int32_t {
        return idx < low_all.size() ? low_all[idx].ce : 0;
    };
    uint32_t uncovered_cc = 0;
    size_t rad_low_pos = 0;

    for (int p = 0; p < nplanes; ++p) {
        auto& c = ctx[p];
        const uint32_t bw = c.bw;
        const uint32_t rows = c.rows;
        const uint32_t cw = c.cw;
        const uint32_t ch = c.ch;

        for (uint32_t cy = 0; cy < ch; ++cy) {
            for (uint32_t cx = 0; cx < cw; ++cx) {
                const size_t hi_idx = c.high_base + static_cast<size_t>(cy) * cw + cx;
                const size_t base = rad_low_pos + 2u * cx;
                const int32_t sum_c = low_cost_at(base) + low_cost_at(base + 1u)
                    + low_cost_at(base + bw) + low_cost_at(base + bw + 1u);
                const int32_t sum_e = low_err_at(base) + low_err_at(base + 1u)
                    + low_err_at(base + bw) + low_err_at(base + bw + 1u);

                auto& hr = high_all[hi_idx].recs;
                hr.push_back(ExactRec{sum_c, sum_e, 0, 15});
                int cnt = 0;
                bink1_pareto_slope(hr, cnt);
                (void)cnt;
            }

            rad_low_pos += 2u * cw;
            if (2u * cw != bw && bw != 0) {
                uncovered_cc += static_cast<uint32_t>(low_cost_at(rad_low_pos));
                uncovered_cc += static_cast<uint32_t>(low_cost_at(rad_low_pos + bw));
            }
            rad_low_pos += 2u * (bw - cw);
        }

        if (rows != 2u * ch && bw != 0) {
            if (bw + 7u < 16u) {
                uncovered_cc += static_cast<uint32_t>(low_cost_at(rad_low_pos));
                rad_low_pos += 1;
            } else {
                uint32_t ecx = 0;
                const uint32_t eax = bw - 8u;
                uint32_t edx = 0;
                uint32_t r8d = 0;

                do {
                    edx += static_cast<uint32_t>(low_cost_at(rad_low_pos));
                    r8d += static_cast<uint32_t>(low_cost_at(rad_low_pos + 1u));
                    rad_low_pos += 2;
                    ecx += 16u;
                } while (ecx < eax);

                if (ecx < bw) {
                    uncovered_cc += static_cast<uint32_t>(low_cost_at(rad_low_pos));
                    rad_low_pos += 1;
                }
                uncovered_cc += edx + r8d;
            }
        }
    }

    const uint32_t deduction = static_cast<uint32_t>(uncovered_cc >> 11);
    const uint32_t high_target = target_bytes > deduction ? target_bytes - deduction : 0u;

    if (quality_mode) {
        bink1_alloc_quality(high_all, quality_threshold);
    } else {
        bink1_alloc_budget(high_all, high_target);
    }

    // Scatter selected scaled-block decisions back into the four 8x8 blocks.
    for (int p = 0; p < nplanes; ++p) {
        auto& c = ctx[p];
        for (uint32_t cy = 0; cy < c.ch; ++cy) {
            for (uint32_t cx = 0; cx < c.cw; ++cx) {
                const auto& hb = high_all[c.high_base + static_cast<size_t>(cy) * c.cw + cx];
                if (hb.cm == 15 || hb.cm == 0) {
                    continue;
                }

                const size_t tl = c.low_base + static_cast<size_t>(2 * cy) * c.bw + 2 * cx;
                const size_t tr = tl + 1;
                const size_t bl = tl + c.bw;
                const size_t br = bl + 1;

                low_all[tl].cm = 1;
                low_all[tl].cv = hb.cv;
                low_all[tl].cc = hb.cc;
                low_all[tl].ce = hb.ce;
                low_all[tl].dx = hb.dx;
                low_all[tl].dy = hb.dy;
                low_all[tr].cm = hb.cm;
                low_all[bl].cm = 1;
                low_all[bl].cc = 0;
                low_all[br].cm = 1;
            }
        }
    }

    std::array<std::vector<uint8_t>, 4> out;

    for (int p = 0; p < nplanes; ++p) {
        const PaddedPlane* prev = (!keyframe && prev_planes != nullptr)
            ? &(*prev_planes)[static_cast<size_t>(p)]
            : nullptr;
        PaddedPlane* recon =
            recon_planes != nullptr ? &(*recon_planes)[static_cast<size_t>(p)] : nullptr;
        Bink1PlaneStats stats;

        out[static_cast<size_t>(p)] = bink1_serialize_exact_plane(
            *ctx[p].plane,
            low_all,
            ctx[p].low_base,
            prev,
            recon,
            &stats,
            modern_format,
            legacy_color);

        auto& prof = prof_state.p[static_cast<size_t>(p)];
        bink1_profile_tail(prof, stats, ctx[p].w);
        bink1_profile_finish(prof);
    }

    return out;
}

}  // namespace bink2::bink1_encoder_detail

namespace bink2 {

using bink1_encoder_detail::Bink1ProfileState;
using bink1_encoder_detail::encode_binkk_frame_exact;
using encoder_detail::pad_plane;
using encoder_detail::PaddedPlane;
using encoder_detail::plane_is_constant;
using encoder_detail::validate_plane;

namespace {

constexpr uint32_t kMaxDimension = 32767u;

[[nodiscard]] constexpr uint32_t align_up_8(uint32_t v) noexcept {
    return (v + 7u) & ~7u;
}

}  // namespace

struct Bink1EncoderState {
    Bink1ProfileState profiles;
    std::array<PaddedPlane, 4> prev_planes;

    bool have_prev = false;
    uint64_t frame_index = 0;
    bool last_keyframe = true;
};

Expected<Bink1Encoder> Bink1Encoder::create(
    Bink1EncoderOptions options,
    uint32_t width,
    uint32_t height) {
    if (!is_binkv1(options.marker)) {
        return std::unexpected(
            Error{ErrorCode::UnsupportedVersion, "This marker is not a Bink 1 profile."});
    }

    if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "Invalid Bink 1 video dimensions."});
    }

    Bink1Encoder enc;
    enc.options_ = options;
    enc.width_ = width;
    enc.height_ = height;
    enc.state_ = std::make_shared<Bink1EncoderState>();

    return enc;
}

bool Bink1Encoder::last_frame_keyframe() const noexcept {
    return state_ ? state_->last_keyframe : true;
}

Expected<std::vector<uint8_t>> Bink1Encoder::encode_frame(const VideoFrameView& frame) const {
    // Rate-control draft used for the standalone API. The CLI drives the exact
    // RAD two-pass controller and calls encode_frame(frame, params) directly.
    const uint32_t cw = (width_ + 1u) >> 1;
    const uint32_t ch = (height_ + 1u) >> 1;
    const uint32_t raw_pixels_y = width_ * height_;
    const uint32_t raw_pixels_c = cw * ch;
    const uint32_t raw_frame_bytes = raw_pixels_y + 2u * raw_pixels_c;
    uint32_t frame_budget = (raw_frame_bytes < 2048u) ? raw_frame_bytes : (raw_frame_bytes / 5u);
    uint32_t frame_target = frame_budget;

    if (frame_target > 1024u) {
        frame_target -= 256u;
    }

    const uint32_t chroma_min = ((raw_pixels_c >> 8) + (raw_pixels_c >> 6));
    const uint32_t y_floor = ((raw_pixels_y >> 6) + (raw_pixels_y >> 8));
    const uint32_t rate_floor = (4u * chroma_min + 3u * y_floor) >> 3;
    frame_target = std::max(frame_target, frame_budget / 10u);
    frame_target = std::max(frame_target, rate_floor);

    const uint32_t peak_cap = (raw_frame_bytes * 3u) / 5u;
    frame_target = std::min(frame_target, peak_cap);

    if (!state_) {
        state_ = std::make_shared<Bink1EncoderState>();
    }

    Bink1FrameParams params{};
    params.keyframe = state_->frame_index == 0;
    params.target_bytes = frame_target;
    params.quality_threshold = bink1_quality_threshold(options_.quality_override);
    params.quality_mode = params.quality_threshold > 0.0;

    return encode_frame(frame, params);
}

double bink1_quality_threshold(double quality) noexcept {
    const float q = static_cast<float>(quality);

    if (!(q > 0.000001f)) {
        return 0.0;
    }

    const double limited = q > 1.0f ? 1.0 : static_cast<double>(q);

    return 0.004 / (limited * limited);
}

Expected<std::vector<uint8_t>> Bink1Encoder::encode_frame(
    const VideoFrameView& frame,
    const Bink1FrameParams& params) const {
    if (width_ == 0 || height_ == 0) {
        return std::unexpected(Error{ErrorCode::InvalidState, "Encoder was not initialized."});
    }

    if (auto v = validate_plane(frame.y, width_, height_, "Y"); !v) {
        return std::unexpected(v.error());
    }

    const uint32_t cw = (width_ + 1u) >> 1;
    const uint32_t ch = (height_ + 1u) >> 1;

    if (auto v = validate_plane(frame.cr, cw, ch, "Cr"); !v) {
        return std::unexpected(v.error());
    }
    if (auto v = validate_plane(frame.cb, cw, ch, "Cb"); !v) {
        return std::unexpected(v.error());
    }

    const PaddedPlane y_plane = pad_plane(frame.y, align_up_8(width_), align_up_8(height_));
    const PaddedPlane cr_plane = pad_plane(frame.cr, align_up_8(cw), align_up_8(ch));
    const PaddedPlane cb_plane = pad_plane(frame.cb, align_up_8(cw), align_up_8(ch));

    std::vector<uint8_t> packet;

    bool alpha_constant = false;
    uint8_t alpha_constant_value = 0;
    PaddedPlane a_plane{};

    if (options_.encode_alpha) {
        if (auto v = validate_plane(frame.alpha, width_, height_, "A"); !v) {
            return std::unexpected(v.error());
        }
        a_plane = pad_plane(frame.alpha, align_up_8(width_), align_up_8(height_));

        Plane alpha_plane{};
        alpha_plane.buffer = const_cast<uint8_t*>(a_plane.pixels.data());
        alpha_plane.pitch = a_plane.width;
        alpha_plane.width = a_plane.width;
        alpha_plane.height = a_plane.height;

        if (options_.marker == marker::kBink1k && plane_is_constant(alpha_plane)) {
            alpha_constant = true;
            alpha_constant_value = a_plane.pixels[0];
            // BIKk constant-alpha representation: size=8, then a word whose
            // bit 0 marks the constant form and bits 1..8 hold the value.
            const uint32_t alpha_word = 1u | (static_cast<uint32_t>(alpha_constant_value) << 1);
            const uint32_t alpha_size = 8u;
            const size_t pos = packet.size();
            packet.resize(pos + 8u);

            for (int i = 0; i < 4; ++i) {
                packet[pos + static_cast<size_t>(i)] = static_cast<uint8_t>(alpha_size >> (8 * i));
                packet[pos + 4 + static_cast<size_t>(i)] =
                    static_cast<uint8_t>(alpha_word >> (8 * i));
            }
        }
    }

    if (!state_) {
        state_ = std::make_shared<Bink1EncoderState>();
    }

    const bool keyframe = params.keyframe;
    std::array<PaddedPlane, 4> recon{};
    const bool flip_chroma = is_binkv1_flipped_rb_chroma(options_.marker);
    const bool legacy_old_frame = is_binkv1_old_format(options_.marker);
    const bool plane_k_format = options_.marker == marker::kBink1k;

    const auto frame_data = encode_binkk_frame_exact(
        y_plane,
        flip_chroma ? cb_plane : cr_plane,
        flip_chroma ? cr_plane : cb_plane,
        options_.encode_alpha ? &a_plane : nullptr,
        alpha_constant,
        params.target_bytes,
        params.quality_mode,
        params.quality_threshold,
        keyframe,
        state_->profiles,
        &recon,
        keyframe ? nullptr : &state_->prev_planes,
        plane_k_format,
        legacy_old_frame,
        options_.threads);
    if (alpha_constant) {
        recon[3] = a_plane;
    }

    state_->prev_planes = std::move(recon);
    state_->have_prev = true;
    state_->last_keyframe = keyframe;
    ++state_->frame_index;

    const auto& y_data = frame_data[0];
    const auto& cr_data = frame_data[1];
    const auto& cb_data = frame_data[2];

    if (options_.encode_alpha && !alpha_constant) {
        const auto& alpha_data = frame_data[3];
        if (alpha_data.size() > std::numeric_limits<uint32_t>::max() - 4u) {
            return std::unexpected(
                Error{ErrorCode::OutOfRange, "Bink 1 alpha plane is larger than 4 GiB."});
        }

        const uint32_t alpha_size = static_cast<uint32_t>(4u + alpha_data.size());
        const size_t apos = packet.size();
        packet.resize(apos + alpha_size);
        for (int i = 0; i < 4; ++i) {
            packet[apos + static_cast<size_t>(i)] = static_cast<uint8_t>(alpha_size >> (8 * i));
        }
        std::copy(
            alpha_data.begin(),
            alpha_data.end(),
            packet.begin() + static_cast<ptrdiff_t>(apos + 4u));
    }

    if (y_data.size() > std::numeric_limits<uint32_t>::max() - 4u) {
        return std::unexpected(Error{ErrorCode::OutOfRange, "Bink 1 plane is larger than 4 GiB."});
    }

    if (legacy_old_frame) {
        // BIKf/g/h have no Y size prefix; chroma planes are located by the
        // Y plane's 32-bit-aligned consumption (already reflected in y_data).
        packet.reserve(packet.size() + y_data.size() + cr_data.size() + cb_data.size());
        packet.insert(packet.end(), y_data.begin(), y_data.end());
    } else {
        const uint32_t y_size = static_cast<uint32_t>(4u + y_data.size());
        packet.reserve(packet.size() + y_size + cr_data.size() + cb_data.size());
        const size_t pos = packet.size();
        packet.resize(pos + 4u);
        for (int i = 0; i < 4; ++i) {
            packet[pos + static_cast<size_t>(i)] = static_cast<uint8_t>(y_size >> (8 * i));
        }
        packet.insert(packet.end(), y_data.begin(), y_data.end());
    }

    packet.insert(packet.end(), cr_data.begin(), cr_data.end());
    packet.insert(packet.end(), cb_data.begin(), cb_data.end());

    return packet;
}

}  // namespace bink2
