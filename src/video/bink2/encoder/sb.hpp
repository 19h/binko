#pragma once

// Shared Bink 2 encoder state for superblocks, quantiser prediction, the
// deblocking pass, packet assembly and reference decoding.

#include "bink2/core/types.hpp"
#include "bink2/video/bink2/decoder.hpp"
#include "core/parallel_grid.hpp"
#include "video/bink2/encoder/coefficients.hpp"
#include "video/bink2/encoder/motion.hpp"
#include "video/bink2/encoder/transform.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace bink2::encoder_detail {

// ---------------------------------------------------------------------------
// SB structures and q search
// ---------------------------------------------------------------------------
struct SBResult {
    int q{0};
    int bits{0};
    int raw[5]{};
    uint8_t edge{0};
    float dist_float{0.0f};
    std::vector<uint8_t> bitsvec;  // actual SB bitstream bytes? store BitVec bits packed later
    BitVec stream;
    // Reconstruction buffers (32x32 luma-like, 16x16 chroma) per plane
    uint8_t recon[5][1024]{};
    int32_t dc[5][16]{};
    int dc_count[5]{};
};

struct PlaneState {
    bool active{false};
    int plane{0};
    bool chroma{false};
    int quads{4};
    int plane_stride{0};
    std::array<float, 64> weight{};
    const std::array<uint16_t, 64>* scale{nullptr};
    // spatial DC grid per SB: [sb_index][16] for luma-like, [4] for chroma
    std::vector<std::array<int32_t, 16>> dc_spatial;
    std::vector<uint32_t> ctrl;  // control target per SB for neighbor prev
};

// Build a neighbor struct from spatial DC grids. Returns predictor table index.
std::array<uint8_t, 16> build_neighbor(
    const PlaneState& ps,
    int sb_x,
    int sb_y,
    int sb_cols,
    bool has_left,
    bool has_up,
    int nb[9]);

int q_delta_bits(int prev, int target);

void write_q_delta(BitVec& bw, int prev, int target);

// Compute the plane active list from frame options.
struct PlaneStatic {
    int plane{0};
    bool chroma{false};
    bool luma_like{true};
    int quads{4};
    int nblocks{16};
    int stride{0};
    int vis_w{0};
    int vis_h{0};
    uint32_t sb_x{0};
    uint32_t sb_y{0};
    const uint8_t* src{nullptr};
    uint32_t width{0};
    uint32_t height{0};
};

struct PlaneCandPack {
    PlaneCand p[5];
    int count{0};
};

struct BestCand {
    bool valid{false};
    int q{0};
    int bits{0};
    float dist{0.0f};
    int raw[5]{};
    uint32_t target_ctrl[5]{};
    PlaneCand planes[5];
    int32_t dc_out[5][16]{};
    int dc_count[5]{};
    uint8_t recon[5][1024]{};
    std::vector<uint8_t> packed_bits;
};

struct PlaneRuntime {
    bool active{false};
    int plane{0};
    bool chroma{false};
    bool luma_like{true};
    int quads{4};
    int stride{0};
    std::array<float, 64> weight{};
    PlaneState state;
};

// ---- Deblock pass ----

struct DeblockCtx {
    const uint8_t* p0{};
    const uint8_t* p1{};
    const uint8_t* p2{};
    const uint8_t* alpha{};
    int stride{0};
    int width{0};
    int height16{0};
};

std::vector<uint8_t> deblock_mask_lr(const DeblockCtx& c, int nseams);

std::vector<uint8_t> deblock_mask_ud(const DeblockCtx& c, int nseams);

// The form of a deblocking mask that uses runs.
BitVec deblock_mask_runs(const std::vector<uint8_t>& bits);

// Puts the deblocking masks in front of the first slice, of which bits_of_first count.
// The slices fill whole words. A direction without a mask has none.
//
// RAD first moves the slices back to make room, and then tries to write a mask
// with runs. If that takes more bits than the plain mask, it writes that one over it. But
// an irregular mask can need 6 bits for 5 flags that way, so for pictures with about 12000
// pixels in one direction and little in the other the attempt goes past the room and
// leaves its last words in the first bytes of the slices. Such a frame is broken for good.
std::vector<BitVec> add_deblock_masks(
    std::vector<BitVec> slices,
    size_t bits_of_first,
    const std::vector<uint8_t>* rows,
    const std::vector<uint8_t>* columns);

// Decodes the encoder's own packets with the library decoder, one frame at a
// time, to obtain the exact pictures a player will predict from.
class ReferenceDecoder {
public:
    ReferenceDecoder(
        uint32_t width,
        uint32_t height,
        bool alpha,
        bool hdr,
        uint32_t slice_flags,
        uint32_t threads)
        : width_((width + 31u) & ~31u)
        , height_((height + 15u) & ~15u)
        , alpha_(alpha)
        , hdr_(hdr)
        , threads_(threads) {
        bink2_setup_slices(marker::kBink27n, slice_flags, width, height, slices_);

        // Block kernels may touch a few bytes past a row, never a whole one.
        const size_t luma = static_cast<size_t>(width_) * height_ + kSlack;
        const size_t chroma = static_cast<size_t>(width_ >> 1) * (height_ >> 1) + kSlack;
        const size_t frame =
            (luma * (1u + alpha + hdr) + 2u * chroma + kAlign - 1u) & ~(kAlign - 1u);

        storage_.assign(2u * frame + kAlign, 0);
        auto* base = storage_.data();
        base += (kAlign - reinterpret_cast<uintptr_t>(base) % kAlign) % kAlign;

        for (FramePlaneSet& f : frames_) {
            uint8_t* p = base;
            auto plane = [&](Plane& out, uint32_t w, uint32_t h, size_t bytes) {
                out = Plane{p, 1, w, w, h};
                p += bytes;
            };
            plane(f.y, width_, height_, luma);
            plane(f.cr, width_ >> 1, height_ >> 1, chroma);
            plane(f.cb, width_ >> 1, height_ >> 1, chroma);
            if (alpha_) {
                plane(f.alpha, width_, height_, luma);
            }
            if (hdr_) {
                plane(f.hdr, width_, height_, luma);
            }

            base += frame;
        }
    }

    ReferenceDecoder(const ReferenceDecoder&) = delete;
    ReferenceDecoder& operator=(const ReferenceDecoder&) = delete;

    // Decodes a candidate for the next frame. The result stays valid until the
    // next call; the reference only advances with accept().
    //
    // RAD doesn't notice if a slice is bad, which only happens to the frames
    // that add_deblock_masks() breaks. The slice then ends early, and the rest of it stays
    // as the last candidate left it, the same frame without masks.
    [[nodiscard]] Expected<const FramePlaneSet*> decode(
        std::span<const uint8_t> packet,
        bool keyframe) {
        packet_.assign(packet.begin(), packet.end());
        packet_.resize(packet.size() + 256u, 0);  // the bit reader looks ahead
        packet = {packet_.data(), packet.size()};

        FramePlaneSet& out = frames_[reference_ ^ 1u];
        auto r = bink2_begin_frame(context_, packet, slices_, width_, height_, alpha_, hdr_);

        if (!r) {
            return std::unexpected(r.error());
        }

        for_each_cell(
            std::vector<bool>(slices_.slice_count, true),
            1,
            threads_,
            [&](uint32_t slice, uint32_t) {
                [[maybe_unused]] const auto ignored = bink2_decode_slices(
                    context_,
                    packet,
                    slices_,
                    slice,
                    1,
                    keyframe,
                    out,
                    frames_[reference_]);
            });

        return &out;
    }

    void accept() {
        reference_ ^= 1u;
    }

private:
    static constexpr size_t kAlign = 64;
    static constexpr size_t kSlack = 64;
    uint32_t width_;
    uint32_t height_;
    bool alpha_;
    bool hdr_;
    uint32_t threads_;
    Slices slices_{};
    Bink2DecodeContext context_;
    std::vector<uint8_t> storage_;
    std::vector<uint8_t> packet_;
    FramePlaneSet frames_[2]{};
    unsigned reference_{0};
};

// Luma of a decoded candidate, tightly packed.
[[nodiscard]] std::vector<uint8_t> packed_luma(const FramePlaneSet& planes);

// A packet starts with the flags and where each slice but the first begins. It has room
// for two slices at least.
[[nodiscard]] std::vector<uint8_t> assemble_packet(
    uint32_t flags,
    uint32_t unused_offset,
    const std::vector<BitVec>& slices);

}  // namespace bink2::encoder_detail
