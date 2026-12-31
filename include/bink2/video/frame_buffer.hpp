#pragma once

#include "bink2/core/memory.hpp"
#include "bink2/core/types.hpp"

#include <array>
#include <cstdint>

namespace bink2 {

struct Plane {
    uint8_t* buffer{nullptr};
    int32_t allocate{0};
    uint32_t pitch{0};
    uint32_t width{0};
    uint32_t height{0};

    [[nodiscard]] uint8_t* row(uint32_t y) noexcept {
        return buffer + static_cast<size_t>(y) * pitch;
    }

    [[nodiscard]] const uint8_t* row(uint32_t y) const noexcept {
        return buffer + static_cast<size_t>(y) * pitch;
    }
};

struct FramePlaneSet {
    Plane y{};
    Plane cr{};
    Plane cb{};
    Plane alpha{};
    Plane hdr{};
};

struct FrameBuffers {
    int32_t total_frames{0};
    uint32_t ya_width{0};
    uint32_t ya_height{0};
    uint32_t crcb_width{0};
    uint32_t crcb_height{0};
    uint32_t frame_num{0};  // Current completed frame index: 0 .. total_frames-1
    std::array<FramePlaneSet, kMaxFrameBuffers> frames{};

    [[nodiscard]] FramePlaneSet& active_frame() noexcept {
        return frames[frame_num < kMaxFrameBuffers ? frame_num : 0u];
    }

    [[nodiscard]] const FramePlaneSet& active_frame() const noexcept {
        return frames[frame_num < kMaxFrameBuffers ? frame_num : 0u];
    }
};

// ---------------------------------------------------------------------------
// BinkGPU Data Buffers (matching bink.h BINKGPUDATABUFFERS)
// ---------------------------------------------------------------------------
namespace gpu_flags {
inline constexpr uint32_t kDeblockUD = 0x0001u;
inline constexpr uint32_t kDeblockLR = 0x0002u;
inline constexpr uint32_t kNewClamp = 0x0004u;
inline constexpr uint32_t kBink25 = 0x0008u;
inline constexpr uint32_t kConstantA = 0x0010u;
}  // namespace gpu_flags

enum class GPUPlane : uint32_t {
    Y = 0,
    Cr = 1,
    Cb = 2,
    A = 3,
    H = 4,
};

struct GPUMotionVec {
    int16_t rel_x{0};
    int16_t rel_y{0};
};

struct GPURange {
    uint32_t offset{0};  // in bytes
    uint32_t size{0};    // in bytes
};

struct GPUDataBuffers {
    // Populated by get_gpu_data_buffers_info():
    const uint8_t* scan_order_table{nullptr};

    // Provided by caller (or owned helper) before decode:
    std::array<uint16_t*, kMaxPlanes> dc{};
    std::array<uint8_t*, kMaxPlanes> ac{};
    std::array<GPURange*, kMaxPlanes> ac_ranges{};  // slice_count entries per active plane
    GPUMotionVec* motion{nullptr};                  // 4 * n_sb entries
    uint8_t* top_flag{nullptr};                     // (sb_rows + 7) >> 3 bytes
    uint8_t* deblock_ud_flag{nullptr};              // (buffer_width/8 + 7) >> 3 bytes
    uint8_t* deblock_lr_flag{nullptr};              // (buffer_height/8 + 7) >> 3 bytes

    std::array<uint32_t, kMaxPlanes> ac_buf_size{};

    uint32_t buffer_width{0};
    uint32_t buffer_height{0};

    // Filled out by decode:
    uint32_t dc_threshold{0};
    uint32_t flags{0};
    uint32_t fill_alpha_value{0};

    std::array<int32_t, 4> motion_x_clamp{};
    std::array<int32_t, 4> motion_y_clamp{};
    int32_t has_data_been_decoded{0};
};

// RAII owning wrapper around GPUDataBuffers for convenient C++23 use.
struct OwnedGPUDataBuffers {
    GPUDataBuffers buffers{};
    std::unique_ptr<uint8_t, AlignedDeleter> storage{};

    [[nodiscard]] bool allocate(uint32_t slice_count) noexcept {
        const uint32_t sb_cols = buffers.buffer_width >> 5;
        const uint32_t sb_rows = (buffers.buffer_height + 31u) >> 5;
        const uint32_t n_sb = sb_cols * sb_rows;

        if (n_sb == 0 || slice_count == 0) {
            return false;
        }

        BatchAllocator batch(24);
        for (uint32_t p = 0; p < kMaxPlanes; ++p) {
            if (buffers.ac_buf_size[p] != 0) {
                const uint32_t dc_cnt = (p == 1 || p == 2) ? (4u * n_sb) : (16u * n_sb);
                batch.push(reinterpret_cast<void**>(&buffers.dc[p]), dc_cnt * sizeof(uint16_t));
                batch.push(reinterpret_cast<void**>(&buffers.ac[p]), buffers.ac_buf_size[p]);
                batch.push(
                    reinterpret_cast<void**>(&buffers.ac_ranges[p]),
                    slice_count * sizeof(GPURange));
            } else {
                buffers.dc[p] = nullptr;
                buffers.ac[p] = nullptr;
                buffers.ac_ranges[p] = nullptr;
            }
        }

        batch.push(reinterpret_cast<void**>(&buffers.motion), 4ull * n_sb * sizeof(GPUMotionVec));
        batch.push(reinterpret_cast<void**>(&buffers.top_flag), (sb_rows + 7u) >> 3);
        batch.push(
            reinterpret_cast<void**>(&buffers.deblock_ud_flag),
            ((buffers.buffer_width >> 3) + 7u) >> 3);
        batch.push(
            reinterpret_cast<void**>(&buffers.deblock_lr_flag),
            ((buffers.buffer_height >> 3) + 7u) >> 3);

        storage = batch.commit(0);
        return storage != nullptr;
    }
};

}  // namespace bink2
