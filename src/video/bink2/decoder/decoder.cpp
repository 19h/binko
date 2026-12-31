#include "bink2/video/bink2/decoder.hpp"
#include "bink2/core/bitstream.hpp"
#include "video/bink2/decoder/blocks.hpp"
#include "video/bink2/decoder/deblock.hpp"
#include "video/bink2/decoder/detail.hpp"
#include "video/bink2/decoder/entropy.hpp"
#include "video/bink2/decoder/rows.hpp"
#include "video/bink2/decoder_tables.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>

namespace bink2 {

using namespace decoder_detail;

// ============================================================================
// Public Bink 2 API Implementation
// ============================================================================

void Bink2DecodeContext::prepare(uint32_t ya_w, uint32_t ya_h, bool alpha, bool hdr) {
    width = ya_w;
    height = ya_h;
    sb_cols = ya_w >> 5;
    sb_rows = (ya_h + 31u) >> 5;
    blocks_w = ya_w >> 3;
    blocks_h_pad = sb_rows * 4u;
    c_blocks_w = ya_w >> 4;
    c_blocks_h_pad = sb_rows * 2u;
    has_alpha = alpha;
    has_hdr = hdr;

    const size_t luma_blocks = static_cast<size_t>(blocks_w) * blocks_h_pad;
    const size_t chroma_blocks = static_cast<size_t>(c_blocks_w) * c_blocks_h_pad;

    if (info_y.size() < luma_blocks) {
        info_y.resize(luma_blocks);
    }
    if (info_cr.size() < chroma_blocks) {
        info_cr.resize(chroma_blocks);
    }
    if (info_cb.size() < chroma_blocks) {
        info_cb.resize(chroma_blocks);
    }
    if (alpha && info_a.size() < luma_blocks) {
        info_a.resize(luma_blocks);
    }
    if (hdr && info_h.size() < luma_blocks) {
        info_h.resize(luma_blocks);
    }

    const size_t mv_count = static_cast<size_t>(sb_cols * 2u) * (sb_rows * 2u);

    if (mvs.size() < mv_count) {
        mvs.resize(mv_count);
    }
}

void bink2_setup_slices(
    uint32_t marker,
    uint32_t open_flags,
    uint32_t width,
    uint32_t height,
    Slices& slices) noexcept {
    slices.slice_inc = 0;
    slices.slice_pitch = 4u * ((width + 31u) >> 5) + 4u;
    slices.slices.fill(0);

    if (marker == marker::kBink20) {
        const uint32_t mid = ((height + 32u) >> 1) & ~31u;

        slices.slice_count = 2;
        slices.slices[0] = mid;
        if (mid != height) {
            slices.slices[1] = height;
        }

        return;
    }

    const uint32_t ah = (height + 31u) & ~31u;

    if (ah < 128u) {
        slices.slice_count = 1;
        slices.slices[0] = ah;
    } else if (marker == marker::kBink22) {
        slices.slice_count = 2;
        slices.slices[0] = (ah >> 1) & ~31u;
        slices.slices[1] = ah;
    } else {
        static constexpr uint8_t kCount[4] = {2, 3, 4, 8};
        const uint32_t n = kCount[open_flags & 3u];

        slices.slice_count = n;
        slices.slices[0] = ((32u * n + ah - 1u) / n) & ~31u;
        split_rows(slices.slices[0], ah, n - 1u, &slices.slices[1]);
    }
}

std::array<std::array<uint32_t, kMaxSlices>, kMaxPlanes> bink2_read_row_limits(
    std::span<const uint8_t> extra_header,
    uint32_t slice_count,
    bool has_alpha,
    bool has_hdr) noexcept {
    auto limits = Bink2DecodeContext::no_row_limits();
    const uint32_t planes = 3u + (has_alpha ? 1u : 0u) + (has_hdr ? 1u : 0u);
    const size_t size =
        ((slice_count * planes * 2u + 3u) & ~3u) + 8u;  // with what comes before and after

    if (extra_header.size() < size + 4u) {
        return limits;
    }

    const auto word = [&](size_t at) {
        uint32_t v = 0;
        std::memcpy(&v, extra_header.data() + at, sizeof(v));

        return v;
    };

    size_t at = extra_header.size() - size;

    if (word(extra_header.size() - 4u) != 0x584D4341u) {
        return limits;  // "ACMX"
    }
    if (word(at) != ((0x500u | planes) << 16 | slice_count << 8)) {
        return limits;
    }

    at += 4;

    for (uint32_t s = 0; s < slice_count; ++s) {
        for (uint32_t p = 0; p < kMaxPlanes; ++p) {
            if ((p == 3 && !has_alpha) || (p == 4 && !has_hdr)) {
                continue;
            }

            uint16_t code = 0;
            std::memcpy(&code, extra_header.data() + at, sizeof(code));
            at += sizeof(code);

            if (code != 0xFFFFu) {
                limits[p][s] = 32u * code;
            }
        }
    }

    return limits;
}

uint32_t bink2_get_slice_range(Slices& slices, uint32_t num, uint32_t denom) noexcept {
    if (slices.slice_count == 0 || denom == 0) {
        return 0;
    }

    const uint32_t cnt = std::max<uint32_t>(1u, (slices.slice_count * num + denom - 1u) / denom);
    const uint32_t start =
        std::atomic_ref<uint32_t>(slices.slice_inc).fetch_add(cnt, std::memory_order_acq_rel);

    if (start >= slices.slice_count) {
        return 0;
    }

    const uint32_t actual = std::min(cnt, slices.slice_count - start);

    return (start & 0xFu) | (actual << 4);
}

void bink2_clear_seam(const Slices& slices, std::span<uint8_t> seam_buf) noexcept {
    if (slices.slice_count <= 1 || slices.slice_pitch == 0) {
        return;
    }

    for (uint32_t i = 0; i + 1 < slices.slice_count; ++i) {
        const size_t off = static_cast<size_t>(i) * slices.slice_pitch;

        if (off + sizeof(uint32_t) <= seam_buf.size()) {
            const uint32_t zero = 0;
            std::memcpy(seam_buf.data() + off, &zero, sizeof(uint32_t));
        }
    }
}

Expected<void> bink2_begin_frame(
    Bink2DecodeContext& ctx,
    std::span<const uint8_t> video_packet,
    const Slices& slices,
    uint32_t ya_w,
    uint32_t ya_h,
    bool has_alpha,
    bool has_hdr) {
    const uint32_t hdr_dwords = (slices.slice_count > 2u) ? slices.slice_count : 2u;

    if (video_packet.size() < static_cast<size_t>(hdr_dwords) * 4u) {
        return std::unexpected(
            Error{
                ErrorCode::CorruptBitstream,
                "Bink 2 video packet truncated before slice header."});
    }

    uint32_t flags = 0;
    std::memcpy(&flags, video_packet.data(), sizeof(uint32_t));
    if ((flags & 0x2000u) == 0) {
        return std::unexpected(
            Error{
                ErrorCode::UnsupportedFeature,
                "Bink 2.0 (pre-2.2) bitstream missing bit 13 flag."});
    }

    ctx.prepare(ya_w, ya_h, has_alpha, has_hdr);
    ctx.packet_flags = flags;
    ctx.constant_alpha = (flags & 0x80000u) != 0;

    BitReader br(video_packet.subspan(static_cast<size_t>(hdr_dwords) * 4u));
    read_deblock_masks(br, flags, ya_w, ya_h, ctx.lr_mask, ctx.ud_mask);
    if (br.is_past_end()) {
        return bad_data();
    }

    group_seams(ctx, slices);

    return {};
}

Expected<void> bink2_decode_slices(
    Bink2DecodeContext& ctx,
    std::span<const uint8_t> video_packet,
    const Slices& slices,
    uint32_t first_slice,
    uint32_t slice_count,
    bool is_keyframe,
    FramePlaneSet& dst,
    const FramePlaneSet& prev) {
    if (slice_count == 0 || first_slice >= slices.slice_count) {
        return {};
    }

    const uint32_t last_slice = std::min(first_slice + slice_count, slices.slice_count);
    const uint32_t flags = ctx.packet_flags;
    const FrameTraits frame{flags, is_keyframe, ctx.has_alpha && !ctx.constant_alpha, ctx.has_hdr};

    auto br = go_to_slice(video_packet, slices, first_slice, flags, ctx.width, ctx.height);
    if (!br) {
        return std::unexpected(br.error());
    }

    // All of this belongs to one thread.
    RowState state(ctx.sb_cols);
    std::vector<Superblock> row(ctx.sb_cols);
    std::vector<uint32_t> starts(size_t{ctx.sb_cols} * kMaxPlanes);
    bool is_full = false;

    for (uint32_t s = first_slice; s < last_slice; ++s) {
        // The offset in the header is only for threads that start with this slice.
        if (s > first_slice) {
            br->align32();
        }

        const uint32_t y_start = slice_start_y(slices, s);
        const uint32_t y_end = slice_end_y(slices, s);
        const uint32_t sb_y0 = y_start >> 5;
        const uint32_t sb_y1 = std::min<uint32_t>((y_end + 31u) >> 5, ctx.sb_rows);

        CoefficientLists lists;
        constexpr uint32_t kListStart = 4;  // so that no superblock starts at 0

        for (uint32_t p = 0; p < kMaxPlanes; ++p) {
            if ((p == 3 && !frame.has_alpha) || (p == 4 && !frame.has_hdr)) {
                continue;
            }

            const uint32_t limit =
                std::min(ctx.row_limits[p][s], kSuperblockBytes[p] * ctx.sb_cols);
            std::vector<uint8_t>& buffer = ctx.coefficients[p][s];
            buffer.resize(kListStart + limit + kSuperblockBytes[p]);
            lists[p] = {
                .base = buffer.data(),
                .starts = starts.data() + size_t{p} * ctx.sb_cols,
                .limit = buffer.data() + kListStart + limit};
        }

        for (uint32_t sb_y = sb_y0; sb_y < sb_y1; ++sb_y) {
            for (CoefficientList& list : lists) {
                if (list.base != nullptr) {
                    list.next = list.base + kListStart;
                }
            }

            if (!read_row(*br, frame, sb_y == sb_y0, state, row, lists)) {
                return bad_data();
            }
            if (ctx.has_alpha && ctx.constant_alpha && dst.alpha.buffer != nullptr) {
                for (uint32_t y = sb_y * 32u; y < std::min(sb_y * 32u + 32u, dst.alpha.height);
                     ++y) {
                    std::memset(
                        dst.alpha.row(y),
                        static_cast<uint8_t>(flags >> 24),
                        dst.alpha.width);
                }
            }

            draw_row(ctx, sb_y, sb_y == sb_y0, row, lists, dst, prev);
            if (sb_y > sb_y0) {
                deblock_above(ctx, slices, dst, s, sb_y);
            }
        }

        if (sb_y1 > sb_y0) {
            deblock_above(ctx, slices, dst, s, sb_y1);
        }
        finish_slice(ctx, slices, dst, s);
        for (const CoefficientList& list : lists) {
            is_full |= list.is_full;
        }
    }

    // RAD tells only now.
    if (is_full) {
        return std::unexpected(
            Error{
                ErrorCode::CorruptBitstream,
                "The frame has more data than the file header allows."});
    }

    return {};
}

Expected<void> bink2_decode_frame(
    Bink2DecodeContext& ctx,
    std::span<const uint8_t> video_packet,
    const Slices& slices,
    bool is_keyframe,
    uint32_t ya_w,
    uint32_t ya_h,
    bool has_alpha,
    bool has_hdr,
    FramePlaneSet& dst,
    const FramePlaneSet& prev,
    uint32_t rad_threads) {
    auto result = bink2_begin_frame(ctx, video_packet, slices, ya_w, ya_h, has_alpha, has_hdr);
    if (!result) {
        return result;
    }

    // The first thread to find bad data keeps the others from starting, but
    // they have started long before that.
    const uint32_t count = std::max((slices.slice_count + rad_threads - 1u) / rad_threads, 1u);

    for (uint32_t first = 0; first < slices.slice_count; first += count) {
        auto part =
            bink2_decode_slices(ctx, video_packet, slices, first, count, is_keyframe, dst, prev);
        if (!part) {
            result = part;
        }
    }

    return result;
}

// ============================================================================
// Bink 2 GPU Decode Path (`doplanes_gpu`)
// ============================================================================

Expected<void> bink2_gpu_begin_frame(
    GPUDataBuffers& gpu,
    std::span<const uint8_t> video_packet,
    const Slices& slices,
    bool /*has_alpha*/,
    bool /*has_hdr*/) {
    const uint32_t hdr_dwords = (slices.slice_count > 2u) ? slices.slice_count : 2u;

    if (video_packet.size() < static_cast<size_t>(hdr_dwords) * 4u) {
        return std::unexpected(Error{ErrorCode::CorruptBitstream, "Bink 2 GPU packet truncated."});
    }

    uint32_t flags = 0;
    std::memcpy(&flags, video_packet.data(), sizeof(uint32_t));
    if ((flags & 0x2000u) == 0) {
        return std::unexpected(
            Error{ErrorCode::UnsupportedFeature, "BinkGPU requires Bink 2.2+ bitstream (bit 13)."});
    }

    gpu.scan_order_table = detail::kBink2ZigzagScan.data();
    gpu.dc_threshold = 8u * (flags & 0xFFu);
    gpu.fill_alpha_value = (flags & 0x80000u) ? (flags >> 24) : 0u;
    gpu.flags = 0;
    if ((flags & 0x4000u) == 0) {
        gpu.flags |= gpu_flags::kDeblockUD;
    }
    if ((flags & 0x8000u) == 0) {
        gpu.flags |= gpu_flags::kDeblockLR;
    }
    if ((flags & 0x20000u) != 0) {
        gpu.flags |= gpu_flags::kNewClamp;
    }
    if ((flags & 0x40000u) != 0) {
        gpu.flags |= gpu_flags::kBink25;
    }
    if ((flags & 0x80000u) != 0) {
        gpu.flags |= gpu_flags::kConstantA;
    }

    const bool new_clamp = (flags & 0x20000u) != 0;
    gpu.motion_x_clamp = {
        0,
        static_cast<int32_t>(2u * gpu.buffer_width - 32u),
        new_clamp ? 5 : 4,
        static_cast<int32_t>(2u * gpu.buffer_width - (new_clamp ? 37u : 42u)),
    };
    gpu.motion_y_clamp = {
        0,
        static_cast<int32_t>(2u * gpu.buffer_height - 32u),
        new_clamp ? 5 : 4,
        static_cast<int32_t>(2u * gpu.buffer_height - (new_clamp ? 37u : 42u)),
    };

    const uint32_t sb_rows = (gpu.buffer_height + 31u) >> 5;

    if (gpu.top_flag != nullptr) {
        std::memset(gpu.top_flag, 0, (sb_rows + 7u) >> 3);
        gpu.top_flag[0] |= 1u;
        for (uint32_t i = 0; i < slices.slice_count; ++i) {
            const uint32_t row = slices.slices[i] >> 5;

            if (row < sb_rows) {
                gpu.top_flag[row >> 3] |= static_cast<uint8_t>(1u << (row & 7u));
            }
        }
    }

    const uint32_t lr_bits = (gpu.buffer_height >> 3) > 0 ? ((gpu.buffer_height >> 3) - 1u) : 0u;
    const uint32_t ud_bits = (gpu.buffer_width >> 3) > 0 ? ((gpu.buffer_width >> 3) - 1u) : 0u;

    if (gpu.deblock_lr_flag != nullptr) {
        std::memset(gpu.deblock_lr_flag, 0, ((gpu.buffer_height >> 3) + 7u) >> 3);
    }
    if (gpu.deblock_ud_flag != nullptr) {
        std::memset(gpu.deblock_ud_flag, 0, ((gpu.buffer_width >> 3) + 7u) >> 3);
    }

    if ((flags & 0x10000u) != 0) {
        BitReader br(video_packet.subspan(static_cast<size_t>(hdr_dwords) * 4u));

        if ((flags & 0x8000u) == 0 && lr_bits > 0 && gpu.deblock_lr_flag != nullptr) {
            rle_bit_decode(gpu.deblock_lr_flag, 0, br, lr_bits);
        }
        if ((flags & 0x4000u) == 0 && ud_bits > 0 && gpu.deblock_ud_flag != nullptr) {
            rle_bit_decode(gpu.deblock_ud_flag, 0, br, ud_bits);
        }
    }

    gpu.has_data_been_decoded = 0;

    return {};
}

Expected<void> bink2_gpu_decode_slices(
    GPUDataBuffers& gpu,
    std::span<const uint8_t> video_packet,
    const Slices& slices,
    uint32_t first_slice,
    uint32_t slice_count,
    bool is_keyframe,
    bool has_alpha,
    bool has_hdr) {
    if (slice_count == 0 || first_slice >= slices.slice_count) {
        return {};
    }

    const uint32_t last_slice = std::min(first_slice + slice_count, slices.slice_count);

    uint32_t flags = 0;
    std::memcpy(&flags, video_packet.data(), sizeof(uint32_t));
    const FrameTraits frame{flags, is_keyframe, has_alpha && (flags & 0x80000u) == 0, has_hdr};

    const uint32_t sb_cols = gpu.buffer_width >> 5;
    const uint32_t sb_rows = (gpu.buffer_height + 31u) >> 5;
    const uint32_t n_sb = sb_cols * sb_rows;

    auto br =
        go_to_slice(video_packet, slices, first_slice, flags, gpu.buffer_width, gpu.buffer_height);
    if (!br) {
        return std::unexpected(br.error());
    }

    RowState state(sb_cols);
    std::vector<Superblock> row(sb_cols);

    for (uint32_t s = first_slice; s < last_slice; ++s) {
        if (s > first_slice) {
            br->align32();
        }

        const uint32_t sb_y0 = slice_start_y(slices, s) >> 5;
        const uint32_t sb_y1 = std::min<uint32_t>((slice_end_y(slices, s) + 31u) >> 5, sb_rows);

        // The starts of all superblocks, and then room for the lists of each.
        CoefficientLists lists;
        const auto list_start = [&](uint32_t p) {
            return 4u * n_sb + kSuperblockBytes[p] * sb_y0 * sb_cols;
        };

        for (uint32_t p = 0; p < kMaxPlanes; ++p) {
            if (gpu.ac[p] != nullptr) {
                lists[p] = {.base = gpu.ac[p], .next = gpu.ac[p] + list_start(p)};
            }
        }

        for (uint32_t sb_y = sb_y0; sb_y < sb_y1; ++sb_y) {
            const size_t first = size_t{sb_y} * sb_cols;

            for (CoefficientList& list : lists) {
                if (list.base != nullptr) {
                    list.starts = reinterpret_cast<uint32_t*>(list.base) + first;
                }
            }

            if (!read_row(*br, frame, sb_y == sb_y0, state, row, lists)) {
                return bad_data();
            }

            for (uint32_t x = 0; x < sb_cols; ++x) {
                for (uint32_t p = 0; p < kMaxPlanes; ++p) {
                    const size_t n = kSuperblockBlocks[p];

                    if (gpu.dc[p] != nullptr) {
                        std::memcpy(
                            gpu.dc[p] + (first + x) * n,
                            row[x].info[p],
                            n * sizeof(uint16_t));
                    }
                }

                if (gpu.motion == nullptr) {
                    continue;
                }

                for (size_t i = 0; i < 4; ++i) {
                    const auto& v = row[x].motion.q[i];
                    gpu.motion[(first + x) * 4 + i] = {
                        static_cast<int16_t>(v[0]),
                        static_cast<int16_t>(v[1])};
                }
            }
        }

        for (uint32_t p = 0; p < kMaxPlanes; ++p) {
            if (gpu.ac_ranges[p] == nullptr) {
                continue;
            }

            const uint32_t start = s == 0 ? 0u : list_start(p);
            gpu.ac_ranges[p][s] = lists[p].base == nullptr
                ? GPURange{}
                : GPURange{start, static_cast<uint32_t>(lists[p].next - lists[p].base) - start};
        }
    }

    gpu.has_data_been_decoded = 1;

    return {};
}

}  // namespace bink2
