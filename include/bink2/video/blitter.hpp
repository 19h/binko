#pragma once

#include "bink2/video/frame_buffer.hpp"
#include "bink2/core/types.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace bink2 {

namespace blit_flags {
inline constexpr uint32_t kSwapCrCb = 1u << 1;   // Swap Cr and Cb source planes
inline constexpr uint32_t kSwapRB = 1u << 2;     // Swap R and B output channels
inline constexpr uint32_t kGrayscale = 1u << 3;  // Neutral chroma grayscale mode
}  // namespace blit_flags

// Exact Bink YCrCb(A) 4:2:0 -> RGB(A) blitter.
// Supports all 8 surface formats, custom colorspace matrices, 2x2 ordered Bayer dithering,
// 3:1 edge-clamped 4:2:0 upsampling, sub-rectangles, negative pitch, and SSE2 acceleration.
class Blitter {
public:
    Blitter() = default;

    // Initializes the blitter for a target surface format, blit flags, and 4x4 row-major
    // colorspace matrix.
    // Returns false (ErrorCode::UnsupportedFeature) for unsupported SurfaceFormat values.
    [[nodiscard]] Expected<void> init(
        SurfaceFormat format,
        uint32_t bflags,
        const std::array<float, 16>& colorspace) noexcept;

    [[nodiscard]] bool is_initialized() const noexcept {
        return bpp_ != 0;
    }

    [[nodiscard]] uint32_t bytes_per_pixel() const noexcept {
        return bpp_;
    }

    [[nodiscard]] SurfaceFormat format() const noexcept {
        return format_;
    }

    // Blits a sub-rectangle `(src_x, src_y, src_w, src_h)` from decoded 4:2:0 planes `src`
    // (full image dimensions `img_w x img_h`) to `(dst_x, dst_y)` inside a destination buffer
    // of dimensions `dst_w x dst_h` with signed row stride `dst_pitch` (negative = bottom-up).
    void blit_rect(
        const FramePlaneSet& src,
        uint32_t img_w,
        uint32_t img_h,
        uint32_t src_x,
        uint32_t src_y,
        uint32_t src_w,
        uint32_t src_h,
        uint8_t* dst,
        int32_t dst_pitch,
        uint32_t dst_w,
        uint32_t dst_h,
        uint32_t dst_x,
        uint32_t dst_y) const noexcept;

    // Convenience: blits the entire image `(0, 0, img_w, img_h)` into `(dst_x, dst_y)`.
    void blit(
        const FramePlaneSet& src,
        uint32_t img_w,
        uint32_t img_h,
        uint8_t* dst,
        int32_t dst_pitch,
        uint32_t dst_w,
        uint32_t dst_h,
        uint32_t dst_x = 0,
        uint32_t dst_y = 0) const noexcept {
        blit_rect(
            src,
            img_w,
            img_h,
            0,
            0,
            img_w,
            img_h,
            dst,
            dst_pitch,
            dst_w,
            dst_h,
            dst_x,
            dst_y);
    }

    // Diagnostic/test switch to force portable scalar blitter kernels.
    static std::atomic<bool>& force_scalar() noexcept;

private:
    enum class Kernel : uint8_t {
        Rgba32 = 0,
        Argb32 = 1,
        Any16 = 2,
    };

    SurfaceFormat format_{SurfaceFormat::BGRx32};
    Kernel kernel_{Kernel::Rgba32};
    uint32_t bpp_{0};
    bool swap_crcb_{false};
    bool grayscale_{false};
    bool has_alpha_fmt_{false};

    // Quantized Q4.12 coefficients
    int16_t c_y_{0};
    int16_t c_cr_r_{0};
    int16_t c_cr_g_{0};
    int16_t c_cb_g_{0};
    int16_t c_cb_b_{0};

    // 2x2 Bayer dithered biases [row&1][col&1] in Q5.11 (Q8.3)
    int16_t dither_r_[2][2]{};
    int16_t dither_g_[2][2]{};
    int16_t dither_b_[2][2]{};

    // 16-bit packing shifts
    uint8_t r_rshift_{0}, r_lshift_{0};
    uint8_t g_rshift_{0}, g_lshift_{0};
    uint8_t b_rshift_{0}, b_lshift_{0};
    uint8_t a_rshift_{0}, a_lshift_{0};
};

}  // namespace bink2
