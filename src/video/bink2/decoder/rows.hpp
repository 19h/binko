#pragma once

#include "bink2/core/bitstream.hpp"
#include "bink2/video/bink2/decoder.hpp"
#include "bink2/video/frame_buffer.hpp"
#include "video/bink2/decoder/detail.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace bink2::decoder_detail {

void read_deblock_masks(
    BitReader& br,
    uint32_t flags,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& lr,
    std::vector<uint8_t>& ud);

[[nodiscard]] Expected<BitReader> go_to_slice(
    std::span<const uint8_t> packet,
    const Slices& slices,
    uint32_t slice,
    uint32_t flags,
    uint32_t width,
    uint32_t height);

// Where the coefficients of a plane go.
struct CoefficientList {
    uint8_t* base{nullptr};     // the starts count from here
    uint32_t* starts{nullptr};  // of the superblocks in the row, in words. 0: it has no list
    uint8_t* next{nullptr};
    uint8_t* limit{nullptr};  // see Bink2DecodeContext::row_limits. Null: the GPU's lists have none
    bool is_full{false};
};

using CoefficientLists = std::array<CoefficientList, kMaxPlanes>;

struct Superblock {
    enum Type : uint8_t {
        kPixels,
        kSame,
        kMoved,
        kChanged
    };  // the last one: moved and changed

    uint8_t type{kPixels};
    SBMV motion;
    uint16_t info[kMaxPlanes][16]{};
};

// What a thread has to know about the row above.
struct RowState {
    explicit RowState(uint32_t columns)
        : q(columns)
        , q_above(columns)
        , motion(columns)
        , motion_above(columns) {
    }

    struct Q {
        uint8_t intra{16};
        uint8_t inter{16};
    };

    std::vector<Q> q;
    std::vector<Q> q_above;

    std::vector<SBMV> motion;
    std::vector<SBMV> motion_above;
};

// What the header of a frame says about reading its superblocks.
struct FrameTraits {
    uint32_t flags;
    bool is_keyframe;
    bool has_alpha;  // in the superblocks
    bool has_hdr;
};

[[nodiscard]] bool read_row(
    BitReader& br,
    const FrameTraits& frame,
    bool is_slice_top,
    RowState& state,
    std::span<Superblock> row,
    CoefficientLists& lists) noexcept;

void draw_row(
    Bink2DecodeContext& ctx,
    uint32_t sb_y,
    bool is_slice_top,
    std::span<Superblock> row,
    const CoefficientLists& lists,
    FramePlaneSet& dst,
    const FramePlaneSet& prev) noexcept;

}  // namespace bink2::decoder_detail
