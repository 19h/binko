#pragma once

#include "bink2/video/frame_buffer.hpp"
#include "bink2/core/types.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace bink2 {

// Per-frame Bink 2 decoder workspace holding cross-slice deblocking metadata
// so multi-threaded slice decoding is 100% race-free and bit-identical to single-threaded.
struct Bink2DecodeContext {
    uint32_t width{0};           // YABufferWidth  (multiple of 32)
    uint32_t height{0};          // YABufferHeight (multiple of 16)
    uint32_t sb_cols{0};         // width >> 5
    uint32_t sb_rows{0};         // (height + 31) >> 5
    uint32_t blocks_w{0};        // width >> 3
    uint32_t blocks_h_pad{0};    // sb_rows * 4 (includes off-screen bottom blocks on 720p!)
    uint32_t c_blocks_w{0};      // width >> 4
    uint32_t c_blocks_h_pad{0};  // sb_rows * 2

    // Frame header flags from the current video packet.
    uint32_t packet_flags{0};
    bool has_alpha{false};
    bool has_hdr{false};
    bool constant_alpha{false};

    // Deblock suppression bitmasks decoded from slice 0 (bit k = seam 8*(k+1); 1 = suppressed).
    std::vector<uint8_t> lr_mask;
    std::vector<uint8_t> ud_mask;

    // Frame-wide per-8x8-block deblock info words (disjoint rows per slice -> zero races).
    // Planes: 0=Y, 1=Cr, 2=Cb, 3=A, 4=H.
    std::vector<uint16_t> info_y;
    std::vector<uint16_t> info_cr;
    std::vector<uint16_t> info_cb;
    std::vector<uint16_t> info_a;
    std::vector<uint16_t> info_h;

    // Frame-wide per-16x16-quadrant relative MVs (2*sb_cols x 2*sb_rows). RAD keeps 16 bits.
    struct MV {
        MV() = default;

        MV(int32_t vx, int32_t vy) noexcept
            : x(static_cast<int16_t>(vx))
            , y(static_cast<int16_t>(vy)) {
        }

        int16_t x{0};
        int16_t y{0};
    };

    std::vector<MV> mvs;

    // How many bytes the coefficients of a superblock row may take, for each plane and
    // slice. The file header can tell. RAD's decoder draws garbage from the first
    // superblock on that goes past this, and reports an error after the frame.
    std::array<std::array<uint32_t, kMaxSlices>, kMaxPlanes> row_limits = no_row_limits();

    // The coefficients of the superblock row that is being drawn. The garbage can
    // include what is left from other rows and frames.
    std::array<std::array<std::vector<uint8_t>, kMaxSlices>, kMaxPlanes> coefficients;

    [[nodiscard]] static constexpr std::array<std::array<uint32_t, kMaxSlices>, kMaxPlanes>
    no_row_limits() noexcept {
        std::array<std::array<uint32_t, kMaxSlices>, kMaxPlanes> limits{};

        for (auto& plane : limits) {
            plane.fill(~0u);
        }

        return limits;
    }

    // Several seams between slices are deblocked together if a slice between them is thin.
    // For each seam, the first one of its group; and for these, how many of the slices
    // next to them are still missing.
    std::array<uint32_t, kMaxSlices> seam_groups{};
    std::array<uint32_t, kMaxSlices> slices_to_draw{};

    void prepare(uint32_t ya_w, uint32_t ya_h, bool alpha, bool hdr);
};

// Slice layout utilities: bounding the slices, claiming a range for a worker, and clearing a seam.
void bink2_setup_slices(
    uint32_t marker,
    uint32_t open_flags,
    uint32_t width,
    uint32_t height,
    Slices& slices) noexcept;

// Atomically claims a slice range for a worker thread (returns 0 if exhausted;
// otherwise low 4 bits = start_slice, bits [4..] = slice_count).
[[nodiscard]] uint32_t bink2_get_slice_range(Slices& slices, uint32_t num, uint32_t denom) noexcept;

// Finds the row limits in what follows the colors in the extended header.
[[nodiscard]] std::array<std::array<uint32_t, kMaxSlices>, kMaxPlanes> bink2_read_row_limits(
    std::span<const uint8_t> extra_header,
    uint32_t slice_count,
    bool has_alpha,
    bool has_hdr) noexcept;

// Clears the inter-slice seam buffer headers.
void bink2_clear_seam(const Slices& slices, std::span<uint8_t> seam_buf) noexcept;

// Parses the Bink 2 video packet header & deblock suppression masks into `ctx`
// (must be called once per frame before dispatching parallel slices).
[[nodiscard]] Expected<void> bink2_begin_frame(
    Bink2DecodeContext& ctx,
    std::span<const uint8_t> video_packet,
    const Slices& slices,
    uint32_t ya_w,
    uint32_t ya_h,
    bool has_alpha,
    bool has_hdr);

// Decodes slices `[first_slice, first_slice + slice_count)` into `dst` (using `prev` for inter).
// Thread-safe across disjoint slice ranges of the same frame after `bink2_begin_frame`.
// Each slice deblocks what doesn't touch other slices, and the last one to finish at a
// seam deblocks it, so that the threads don't change the picture. Stops at bad data.
[[nodiscard]] Expected<void> bink2_decode_slices(
    Bink2DecodeContext& ctx,
    std::span<const uint8_t> video_packet,
    const Slices& slices,
    uint32_t first_slice,
    uint32_t slice_count,
    bool is_keyframe,
    FramePlaneSet& dst,
    const FramePlaneSet& prev);

// Convenience full-frame single-threaded Bink 2 CPU decode. It splits the frame into the
// parts that `rad_threads` threads of RAD's decoder would get, see OpenOptions.
[[nodiscard]] Expected<void> bink2_decode_frame(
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
    uint32_t rad_threads = 1);

// Bink 2 GPU decode path (`doplanes_gpu`): populates `GPUDataBuffers` for slices
// `[first_slice, first_slice + slice_count)` (or full frame if
// `first_slice == 0 && slice_count == slices.slice_count`).
// Safe to call concurrently for disjoint slice ranges after `bink2_gpu_begin_frame`.
[[nodiscard]] Expected<void> bink2_gpu_begin_frame(
    GPUDataBuffers& gpu,
    std::span<const uint8_t> video_packet,
    const Slices& slices,
    bool has_alpha,
    bool has_hdr);

[[nodiscard]] Expected<void> bink2_gpu_decode_slices(
    GPUDataBuffers& gpu,
    std::span<const uint8_t> video_packet,
    const Slices& slices,
    uint32_t first_slice,
    uint32_t slice_count,
    bool is_keyframe,
    bool has_alpha,
    bool has_hdr);

}  // namespace bink2
