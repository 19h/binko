#include "video/bink2/decoder/deblock.hpp"
#include "video/bink2/decoder/detail.hpp"
#include "video/bink2/decoder/entropy.hpp"
#include "video/bink2/decoder_simd.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace bink2::decoder_detail {

namespace {

// ============================================================================
// Post-Decode Deblocking Passes (Pass 1 DC blur, Pass 2 UandD, Pass 3 LtoR)
// ============================================================================

void run_dc_blur_rows(
    Plane& plane,
    const std::vector<uint16_t>& info_grid,
    uint32_t blocks_w,
    uint32_t visible_blocks_h,
    uint32_t padded_blocks_h,
    uint32_t by_begin,
    uint32_t by_end,
    int16_t thresh) noexcept {
    if (plane.buffer == nullptr) {
        return;
    }

    by_end = std::min(by_end, visible_blocks_h);

    for (uint32_t by = by_begin; by < by_end; ++by) {
        const uint32_t by_up = (by == 0) ? 0u : (by - 1u);
        // CRITICAL 720p EDGE CASE: if padded_blocks_h > visible_blocks_h, the bottom visible row
        // uses decoded off-screen row `by + 1` instead of clamping to `by`!
        const uint32_t by_dn = (by + 1u < padded_blocks_h) ? (by + 1u) : by;

        for (uint32_t bx = 0; bx < blocks_w; ++bx) {
            const uint16_t center = info_grid[by * blocks_w + bx];

            if ((center & 0xE000u) != 0xE000u) {
                continue;
            }

            uint16_t g[3][3];
            const uint32_t rows[3] = {by_up, by, by_dn};

            for (int rr = 0; rr < 3; ++rr) {
                g[rr][0] = (bx > 0) ? info_grid[rows[rr] * blocks_w + (bx - 1)] : 0u;
                g[rr][1] = info_grid[rows[rr] * blocks_w + bx];
                g[rr][2] = (bx + 1 < blocks_w) ? info_grid[rows[rr] * blocks_w + (bx + 1)] : 0u;
            }

            simd::dc_blur_scalar(plane.row(by * 8) + bx * 8, plane.pitch, g, thresh);
        }
    }
}

[[nodiscard]] inline uint8_t compute_seam_mask(
    uint16_t info_a,
    uint16_t info_b,
    bool on_mv_boundary,
    const Bink2DecodeContext::MV& mv_a,
    const Bink2DecodeContext::MV& mv_b) noexcept {
    if (((info_a | info_b) & 0x8000u) != 0) {
        const uint8_t idx =
            static_cast<uint8_t>(((info_a >> 13) & 3u) | (((info_b >> 13) & 3u) << 2));

        return (idx == 15) ? 0u : idx;
    }

    if (on_mv_boundary) {
        if (std::abs(mv_a.x - mv_b.x) >= 2 || std::abs(mv_a.y - mv_b.y) >= 2) {
            return 10u;  // [m0=1, m1=1, m2=1, m3=1]
        }
    }

    return 0u;
}

void run_uandd_rows(
    const Bink2DecodeContext& ctx,
    Plane& plane,
    const std::vector<uint16_t>& info_grid,
    uint32_t blocks_w,
    uint32_t visible_blocks_h,
    uint32_t by_begin,
    uint32_t by_end,
    bool is_chroma) noexcept {
    if (plane.buffer == nullptr || (ctx.packet_flags & 0x4000u) != 0) {
        return;
    }

    by_end = std::min(by_end, visible_blocks_h);
    const uint32_t mv_cols = ctx.sb_cols * 2;

    for (uint32_t by = by_begin; by < by_end; ++by) {
        const uint32_t qy = is_chroma ? by : (by >> 1);

        for (uint32_t bx = 1; bx < blocks_w; ++bx) {
            const uint32_t mask_bit = is_chroma ? (2u * bx - 1u) : (bx - 1u);

            if (get_bit(ctx.ud_mask, mask_bit)) {
                continue;
            }

            const uint16_t info_a = info_grid[by * blocks_w + (bx - 1)];
            const uint16_t info_b = info_grid[by * blocks_w + bx];
            const bool on_mv_bnd = is_chroma || ((bx & 1u) == 0);
            Bink2DecodeContext::MV mva{};
            Bink2DecodeContext::MV mvb{};

            if (on_mv_bnd) {
                const uint32_t qx_b = is_chroma ? bx : (bx >> 1);
                mva = ctx.mvs[qy * mv_cols + (qx_b - 1)];
                mvb = ctx.mvs[qy * mv_cols + qx_b];
            }

            const uint8_t mask_id = compute_seam_mask(info_a, info_b, on_mv_bnd, mva, mvb);

            if (mask_id != 0) {
                simd::mublock_uandd_scalar(plane.row(by * 8) + bx * 8, plane.pitch, mask_id);
            }
        }
    }
}

void run_ltor_seams(
    const Bink2DecodeContext& ctx,
    Plane& plane,
    const std::vector<uint16_t>& info_grid,
    uint32_t blocks_w,
    uint32_t visible_blocks_h,
    uint32_t by_begin,
    uint32_t by_end,
    bool is_chroma) noexcept {
    if (plane.buffer == nullptr || (ctx.packet_flags & 0x8000u) != 0) {
        return;
    }

    by_begin = std::max<uint32_t>(by_begin, 1u);
    by_end = std::min(by_end, visible_blocks_h);
    const uint32_t mv_cols = ctx.sb_cols * 2;

    for (uint32_t by = by_begin; by < by_end; ++by) {
        const uint32_t mask_bit = is_chroma ? (2u * by - 1u) : (by - 1u);

        if (get_bit(ctx.lr_mask, mask_bit)) {
            continue;
        }

        const bool on_mv_bnd = is_chroma || ((by & 1u) == 0);
        const uint32_t qy_b = is_chroma ? by : (by >> 1);

        for (uint32_t bx = 0; bx < blocks_w; ++bx) {
            const uint16_t info_a = info_grid[(by - 1) * blocks_w + bx];
            const uint16_t info_b = info_grid[by * blocks_w + bx];
            Bink2DecodeContext::MV mva{};
            Bink2DecodeContext::MV mvb{};

            if (on_mv_bnd) {
                const uint32_t qx = is_chroma ? bx : (bx >> 1);
                mva = ctx.mvs[(qy_b - 1) * mv_cols + qx];
                mvb = ctx.mvs[qy_b * mv_cols + qx];
            }

            const uint8_t mask_id = compute_seam_mask(info_a, info_b, on_mv_bnd, mva, mvb);

            if (mask_id != 0) {
                simd::mublock_ltor_scalar(plane.row(by * 8) + bx * 8, plane.pitch, mask_id);
            }
        }
    }
}

// ============================================================================
// Order of Deblocking
// ============================================================================
//
// RAD deblocks a superblock row once it has drawn the next one. The blocks
// next to another slice wait for both slices, which other threads may draw. The order
// shows in the pictures if a frame has bad data, or if there is only one frame buffer.

struct DeblockedPlane {
    Plane& plane;
    const std::vector<uint16_t>& info;
    bool is_chroma;
    bool has_seams;  // only smooth areas are filtered in alpha and HDR
};

template<typename F>
void for_each_deblocked_plane(const Bink2DecodeContext& ctx, FramePlaneSet& dst, F&& f) {
    f(DeblockedPlane{dst.y, ctx.info_y, false, true});
    f(DeblockedPlane{dst.cr, ctx.info_cr, true, true});
    f(DeblockedPlane{dst.cb, ctx.info_cb, true, true});

    if (ctx.has_alpha && !ctx.constant_alpha) {
        f(DeblockedPlane{dst.alpha, ctx.info_a, false, false});
    }
    if (ctx.has_hdr) {
        f(DeblockedPlane{dst.hdr, ctx.info_h, false, false});
    }
}

// The blocks in some rows, and the seams between the columns.
void deblock_rows(
    const Bink2DecodeContext& ctx,
    const DeblockedPlane& p,
    uint32_t first,
    uint32_t end) noexcept {
    const uint32_t width = p.is_chroma ? ctx.c_blocks_w : ctx.blocks_w;
    const uint32_t height = ctx.height >> (p.is_chroma ? 4 : 3);
    const auto threshold = static_cast<int16_t>(8u * (ctx.packet_flags & 0xFFu));

    run_dc_blur_rows(
        p.plane,
        p.info,
        width,
        height,
        p.is_chroma ? ctx.c_blocks_h_pad : ctx.blocks_h_pad,
        first,
        end,
        threshold);

    if (p.has_seams) {
        run_uandd_rows(ctx, p.plane, p.info, width, height, first, end, p.is_chroma);
    }
}

// The seams above some rows.
void deblock_seams(
    const Bink2DecodeContext& ctx,
    const DeblockedPlane& p,
    uint32_t first,
    uint32_t end) noexcept {
    if (!p.has_seams) {
        return;
    }

    run_ltor_seams(
        ctx,
        p.plane,
        p.info,
        p.is_chroma ? ctx.c_blocks_w : ctx.blocks_w,
        ctx.height >> (p.is_chroma ? 4 : 3),
        first,
        end,
        p.is_chroma);
}

struct BlockRows {
    uint32_t first;
    uint32_t end;
};

// The rows of blocks that don't have to wait for another slice.
[[nodiscard]] BlockRows inner_rows(
    const Bink2DecodeContext& ctx,
    const Slices& slices,
    uint32_t slice,
    bool is_chroma) noexcept {
    const uint32_t blocks = is_chroma ? 2 : 4;  // per superblock
    const uint32_t height = ctx.height >> (is_chroma ? 4 : 3);
    const uint32_t start = slice_start_y(slices, slice) >> 5;
    const uint32_t stop = std::min((slice_end_y(slices, slice) + 31u) >> 5, ctx.sb_rows);
    const uint32_t first = std::min(start != 0 ? blocks * start + 1u : 0u, height);
    uint32_t end = height;

    if (slice + 1u < slices.slice_count) {
        const uint32_t last_row = blocks * (std::max(stop, 1u) - 1u);
        end = std::min(last_row != 0 ? last_row - 1u : 0u, height);
    }

    return {first, std::max(first, end)};
}

}  // namespace

// If a slice has no such rows, the seams at its two ends belong together.
void group_seams(Bink2DecodeContext& ctx, const Slices& slices) noexcept {
    for (uint32_t s = 0; s + 1u < slices.slice_count; ++s) {
        bool is_thin = false;

        for (const bool is_chroma : {false, true}) {
            const BlockRows inner = inner_rows(ctx, slices, s, is_chroma);
            is_thin |= inner.first == inner.end;
        }

        const uint32_t group = s != 0 && is_thin ? ctx.seam_groups[s - 1u] : s;
        ctx.seam_groups[s] = group;

        if (group == s) {
            ctx.slices_to_draw[s] = 1;
        }
        ++ctx.slices_to_draw[group];
    }
}

// What can be deblocked above a superblock row when it has been drawn, or when it's the
// end of the slice.
void deblock_above(
    const Bink2DecodeContext& ctx,
    const Slices& slices,
    FramePlaneSet& dst,
    uint32_t slice,
    uint32_t row) {
    for_each_deblocked_plane(ctx, dst, [&](const DeblockedPlane& p) {
        const uint32_t blocks = p.is_chroma ? 2 : 4;
        const BlockRows inner = inner_rows(ctx, slices, slice, p.is_chroma);
        const uint32_t first = std::max(blocks * (row - 1u), inner.first);
        const uint32_t end = std::min(blocks * row, inner.end);

        if (first >= end) {
            return;
        }

        deblock_rows(ctx, p, first, end);
        deblock_seams(ctx, p, std::max(first, inner.first + 1u), end);
    });
}

// Deblocks what has waited for this slice, unless it also waits for another one.
void finish_slice(
    Bink2DecodeContext& ctx,
    const Slices& slices,
    FramePlaneSet& dst,
    uint32_t slice) {
    const auto finish_group = [&](uint32_t group) {
        if (std::atomic_ref<uint32_t>(ctx.slices_to_draw[group])
                .fetch_sub(1, std::memory_order_acq_rel)
            != 1) {
            return;
        }

        uint32_t next = group + 1u;  // the slice after the last seam
        while (next + 1u < slices.slice_count && ctx.seam_groups[next] == group) {
            ++next;
        }

        for_each_deblocked_plane(ctx, dst, [&](const DeblockedPlane& p) {
            const auto is_done = [&](uint32_t row, uint32_t count) {
                for (uint32_t s = group + 1u; s < next; ++s) {
                    const BlockRows inner = inner_rows(ctx, slices, s, p.is_chroma);
                    if (inner.first <= row && row + count <= inner.end) {
                        return true;
                    }
                }

                return false;
            };

            const uint32_t first = inner_rows(ctx, slices, group, p.is_chroma).end;
            const uint32_t end = inner_rows(ctx, slices, next, p.is_chroma).first;

            for (uint32_t row = first; row < end; ++row) {
                if (!is_done(row, 1)) {
                    deblock_rows(ctx, p, row, row + 1u);
                }
            }

            for (uint32_t row = std::max(first, 1u); row <= end; ++row) {
                if (!is_done(row - 1u, 2)) {
                    deblock_seams(ctx, p, row, row + 1u);
                }
            }
        });
    };

    if (slice != 0) {
        finish_group(ctx.seam_groups[slice - 1u]);
    }

    if (slice + 1u < slices.slice_count
        && (slice == 0 || ctx.seam_groups[slice] != ctx.seam_groups[slice - 1u])) {
        finish_group(ctx.seam_groups[slice]);
    }
}

}  // namespace bink2::decoder_detail
