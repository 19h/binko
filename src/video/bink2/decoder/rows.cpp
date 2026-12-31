#include "video/bink2/decoder/rows.hpp"
#include "video/bink2/decoder/blocks.hpp"
#include "video/bink2/decoder/detail.hpp"
#include "video/bink2/decoder/entropy.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <cstdint>
#include <span>
#include <vector>

namespace bink2::decoder_detail {

namespace {

constexpr uint8_t kMaxQ = 36;

}  // namespace

// ============================================================================
// Superblock Rows (shared by the decoder and the GPU buffers)
// ============================================================================

// Reads which seams the frame doesn't deblock; that comes before the first slice.
void read_deblock_masks(
    BitReader& br,
    uint32_t flags,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& lr,
    std::vector<uint8_t>& ud) {
    const uint32_t lr_bits = std::max(height >> 3, 1u) - 1u;
    const uint32_t ud_bits = std::max(width >> 3, 1u) - 1u;

    lr.assign((lr_bits + 7u) >> 3, 0);
    ud.assign((ud_bits + 7u) >> 3, 0);

    if ((flags & 0x10000u) == 0) {
        return;
    }
    if ((flags & 0x8000u) == 0) {
        rle_bit_decode(lr.data(), 0, br, lr_bits);
    }
    if ((flags & 0x4000u) == 0) {
        rle_bit_decode(ud.data(), 0, br, ud_bits);
    }
}

[[nodiscard]] Expected<BitReader> go_to_slice(
    std::span<const uint8_t> packet,
    const Slices& slices,
    uint32_t slice,
    uint32_t flags,
    uint32_t width,
    uint32_t height) {
    uint32_t offset = std::max(slices.slice_count, 2u) * 4u;

    if (slice != 0) {
        std::memcpy(&offset, packet.data() + size_t{slice} * 4u, sizeof(offset));
    }

    if (offset > packet.size()) {
        return bad_data();
    }

    BitReader br(packet.subspan(offset));

    if (slice == 0) {
        std::vector<uint8_t> lr;
        std::vector<uint8_t> ud;

        read_deblock_masks(br, flags, width, height, lr, ud);
    }

    return br;
}

// Reads a row of superblocks. Returns false if the data is bad.
bool read_row(
    BitReader& br,
    const FrameTraits& frame,
    bool is_slice_top,
    RowState& state,
    std::span<Superblock> row,
    CoefficientLists& lists) noexcept {
    std::swap(state.q, state.q_above);
    std::swap(state.motion, state.motion_above);
    const int32_t dc_limit = (frame.flags & 0x40000u) != 0 ? 2047 : 1023;
    uint8_t mtf[4] = {2, 3, 1, 0};
    uint32_t controls[2][kMaxPlanes]{};  // of the last superblock without and with motion

    for (uint32_t x = 0; x < row.size(); ++x) {
        Superblock& block = row[x];
        RowState::Q& q = state.q[x];

        if (x == 0) {
            q = is_slice_top ? RowState::Q{} : state.q_above[0];
        } else if (is_slice_top) {
            q = state.q[x - 1];
        } else {
            const RowState::Q left = state.q[x - 1];
            const RowState::Q up = state.q_above[x];
            const RowState::Q up_left = state.q_above[x - 1];

            q.intra = static_cast<uint8_t>(median3(left.intra, up.intra, up_left.intra));
            q.inter = static_cast<uint8_t>(median3(left.inter, up.inter, up_left.inter));
        }

        block.type = frame.is_keyframe ? uint8_t{Superblock::kPixels} : dec_block_type(br, mtf);
        std::memset(block.info, 0, sizeof(block.info));
        for (CoefficientList& list : lists) {
            if (list.starts != nullptr) {
                list.starts[x] = 0;
            }
        }

        SBMV& motion = state.motion[x];
        const SBMV* left = x > 0 ? &state.motion[x - 1] : nullptr;
        const SBMV* up = !is_slice_top ? &state.motion_above[x] : nullptr;
        const SBMV* up_left = !is_slice_top && x > 0 ? &state.motion_above[x - 1] : nullptr;

        if (block.type >= Superblock::kMoved) {
            decode_mv_deltas(br, motion, left, up, up_left, is_slice_top, x == 0);
        } else if (block.type == Superblock::kPixels && !frame.is_keyframe) {
            predict_mvs(
                motion,
                left,
                up,
                up_left,
                is_slice_top,
                x == 0);  // only for the next predictions
        } else {
            motion = {};
        }
        block.motion = block.type == Superblock::kPixels ? SBMV{} : motion;

        if (block.type == Superblock::kPixels || block.type == Superblock::kChanged) {
            const bool is_inter = block.type == Superblock::kChanged;
            uint8_t& plane_q = is_inter ? q.inter : q.intra;

            plane_q = decode_q(br, plane_q);
            if (plane_q > kMaxQ) {
                return false;
            }

            const auto read_plane = [&](uint32_t p) {
                const bool is_chroma = kSuperblockBlocks[p] == 4;
                uint32_t& control = controls[is_inter][p];

                control = is_chroma ? dec_1_control(br, control)
                                    : dec_4_control(br, control, frame.flags);

                int32_t dcs[16];
                const bool has_dcs = is_chroma ? bit_decode_dcs<4>(dcs, plane_q, br)
                                               : bit_decode_dcs<16>(dcs, plane_q, br);

                if (is_inter && has_dcs) {
                    is_chroma ? predict_inter_dcs4(dcs, dc_limit)
                              : predict_inter_dcs16(dcs, dc_limit);
                }

                const uint16_t flags =
                    is_inter ? kNoCoefficients : uint16_t{kIntra | kNoCoefficients};
                for (uint32_t b = 0; b < kSuperblockBlocks[p]; ++b) {
                    block.info[p][b] = info_word(dcs[b], flags);
                }

                CoefficientList& list = lists[p];
                uint8_t unused[2180];

                if (list.starts != nullptr) {
                    list.starts[x] = static_cast<uint32_t>(list.next - list.base) / 4u;
                }

                const auto& scales = is_inter ? detail::kBink2InterScaleT
                    : is_chroma               ? detail::kBink2IntraChromaScaleT
                                              : detail::kBink2IntraLumaScaleT;
                uint8_t* end = read_coefficients(
                    list.next != nullptr ? list.next : unused,
                    control,
                    kSuperblockBlocks[p],
                    br,
                    plane_q,
                    scales,
                    block.info[p]);
                if (list.next == nullptr) {
                    return;
                }

                if (((end - list.next) & 2) != 0) {
                    if (list.limit == nullptr) {
                        std::memset(end, 0, 2);
                    }
                    end += 2;
                }
                list.next = end;
                if (list.limit != nullptr && end > list.limit) {
                    list.next = list.limit, list.is_full = true;
                }
            };
            read_plane(0);
            if (!is_inter || br.read_bit() != 0) {
                read_plane(1);
                read_plane(2);
            } else {
                controls[1][1] = controls[1][2] = 0;
            }
            if (frame.has_alpha) {
                read_plane(3);
            }
            if (frame.has_hdr) {
                read_plane(4);
            }
        }

        if (br.is_past_end()) {
            return false;
        }
    }

    return true;
}

void draw_row(
    Bink2DecodeContext& ctx,
    uint32_t sb_y,
    bool is_slice_top,
    std::span<Superblock> row,
    const CoefficientLists& lists,
    FramePlaneSet& dst,
    const FramePlaneSet& prev) noexcept {
    struct {
        Plane& to;
        const Plane& from;
        std::vector<uint16_t>& info;
        bool is_used;
        // What a superblock has below the picture (height % 32 == 16). The one to the
        // right of it can need that for its prediction.
        alignas(16) uint8_t below[16 * 16]{};
    } planes[kMaxPlanes] = {
        {dst.y, prev.y, ctx.info_y, true},
        {dst.cr, prev.cr, ctx.info_cr, true},
        {dst.cb, prev.cb, ctx.info_cb, true},
        {dst.alpha, prev.alpha, ctx.info_a, ctx.has_alpha && !ctx.constant_alpha},
        {dst.hdr, prev.hdr, ctx.info_h, ctx.has_hdr},
    };

    const bool new_clamp = (ctx.packet_flags & 0x20000u) != 0;

    for (uint32_t x = 0; x < row.size(); ++x) {
        Superblock& block = row[x];
        AbsMVs motion;

        if (block.type >= Superblock::kMoved) {
            prepare_mvs(block.motion, x * 32, sb_y * 32, ctx.width, ctx.height, new_clamp, motion);
        }

        for (uint32_t p = 0; p < kMaxPlanes; ++p) {
            auto& [to, from, info, is_used, below] = planes[p];

            if (!is_used) {
                continue;
            }

            const bool is_chroma = kSuperblockBlocks[p] == 4;
            const uint32_t start = lists[p].starts[x];
            const CoefficientReader coefficients = start != 0
                ? CoefficientReader(lists[p].base + size_t{start} * 4u)
                : CoefficientReader();

            if (block.type == Superblock::kPixels) {
                if (is_chroma) {
                    dec_dct_chroma(
                        to,
                        info,
                        ctx.c_blocks_w,
                        x,
                        sb_y,
                        is_slice_top,
                        below,
                        block.info[p],
                        coefficients);
                } else {
                    dec_dct_luma(
                        to,
                        info,
                        ctx.blocks_w,
                        x,
                        sb_y,
                        is_slice_top,
                        below,
                        block.info[p],
                        coefficients);
                }
                continue;
            }

            const uint32_t size = is_chroma ? 16 : 32;
            bool is_changed = coefficients.has_any();

            for (uint32_t b = 0; b < kSuperblockBlocks[p]; ++b) {
                is_changed |= info_dc(block.info[p][b]) != 0;
            }

            if (block.type == Superblock::kSame) {
                copy_sb_plane(to, from, x * size, sb_y * size, size, size, below);
            } else if (!is_changed && is_chroma) {
                mocomp_chroma_sb(to, from, x, sb_y, motion, below);
            } else if (!is_changed) {
                mocomp_luma_sb(to, from, x, sb_y, motion, below);
            } else if (is_chroma) {
                dec_mdct_chroma(
                    to,
                    from,
                    x,
                    sb_y,
                    ctx.packet_flags,
                    motion,
                    block.info[p],
                    coefficients,
                    below);
            } else {
                dec_mdct_luma(
                    to,
                    from,
                    x,
                    sb_y,
                    ctx.packet_flags,
                    motion,
                    block.info[p],
                    coefficients,
                    below);
            }

            if (is_chroma) {
                zero_sb_info_chroma(info, ctx.c_blocks_w, x, sb_y);
            } else {
                zero_sb_info_luma(info, ctx.blocks_w, x, sb_y);
            }
        }

        const uint32_t columns = ctx.sb_cols * 2u;

        for (uint32_t i = 0; i < 4; ++i) {
            ctx.mvs[(sb_y * 2u + i / 2u) * columns + x * 2u + i % 2u] = {
                block.motion.q[i][0],
                block.motion.q[i][1]};
        }
    }
}

}  // namespace bink2::decoder_detail
