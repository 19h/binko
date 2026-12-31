#pragma once

// The codecs that RAD's own QuickTime reader knows.

#include <cstdint>
#include <optional>
#include <span>

namespace bink2::mov {

using Bytes = std::span<const uint8_t>;

constexpr uint32_t fourcc(const char (&name)[5]) noexcept {
    return static_cast<uint32_t>(static_cast<uint8_t>(name[0])) << 24
        | static_cast<uint32_t>(static_cast<uint8_t>(name[1])) << 16
        | static_cast<uint32_t>(static_cast<uint8_t>(name[2])) << 8 | static_cast<uint8_t>(name[3]);
}

// How the values of a file with more than 8 bits stand for light.
struct Light {
    enum class Curve : uint8_t {
        kSrgb,
        kPq,
        kHlg
    } curve{Curve::kSrgb};
    uint32_t primaries{0};  // as in the file: 1 is Rec.709, 9 Rec.2020, 11 and 12 are P3
};

class PictureCodec {
public:
    struct Format {
        uint32_t tag{0};
        uint32_t depth{0};
        uint32_t width{0};
        uint32_t height{0};

        bool is_rec709{false};
        bool is_full_range{false};
        bool has_prores_alpha{false};
    };

    // nullopt for codecs that RAD doesn't know.
    [[nodiscard]] static std::optional<PictureCodec> find(const Format& format);

    [[nodiscard]] bool has_alpha() const noexcept {
        return has_alpha_;
    }

    [[nodiscard]] bool is_wide() const noexcept {
        return layout_ >= Layout::kV210;
    }  // more than 8 bits

    [[nodiscard]] bool needs_previous() const noexcept {
        return layout_ == Layout::kRunLengths;
    }

    // Decodes a frame over the previous one. Returns false if RAD can't read it. The
    // pixels are 8-bit B, G, R, A or, of wide codecs, 16-bit A, R, G, B.
    [[nodiscard]] bool decode(Bytes data, std::span<uint8_t> bgra) const;
    [[nodiscard]] bool decode(Bytes data, std::span<uint16_t> argb) const;

private:
    enum class Layout : uint8_t {
        kRunLengths,
        kRgb555,
        kRgb,
        k422,
        k444,
        k4444,
        kPng,
        kJpeg,
        kV210,
        kRgb10,
        kArgb64,
        kRgb48,
        kProres
    };

    // 16.16 factors.
    struct YuvMatrix {
        int32_t luma;
        int32_t cr_to_r;
        int32_t cb_to_g;
        int32_t cr_to_g;
        int32_t cb_to_b;

        int32_t black;
        int32_t center;
    };

    [[nodiscard]] static YuvMatrix yuv_matrix(
        uint32_t bits,
        bool is_rec709,
        bool is_full_range) noexcept;

    void decode_run_lengths(Bytes data, std::span<uint8_t> bgra) const noexcept;
    [[nodiscard]] size_t row_bytes() const noexcept;
    void decode_row(const uint8_t* in, uint8_t* out) const noexcept;
    void decode_row(const uint8_t* in, uint16_t* out) const noexcept;

    Layout layout_{};
    Format format_;
    bool has_alpha_{false};

    uint8_t order_[4]{};      // kRgb: where B, G, R and A are; k422: Y, Cb, second Y, Cr
    uint8_t chroma_sign_{0};  // k422: flips signed chroma
    bool is_little_endian_{false};
    uint8_t first_shift_{0};  // kRgb10: of blue

    YuvMatrix yuv_{};
};

// 16-bit A, R, G, B to linear R, G, B, A. RAD counts 80 nits as 1 in HDR files.
void make_linear(std::span<const uint16_t> argb, const Light& light, std::span<float> rgba);

// A frame as RAD's decoders for QuickTime files, which aren't the ones for picture files, read it.
[[nodiscard]] bool decode_jpeg_frame(
    Bytes data,
    uint32_t width,
    uint32_t height,
    std::span<uint8_t> bgra);
[[nodiscard]] bool decode_png_frame(
    Bytes data,
    uint32_t width,
    uint32_t height,
    std::span<uint8_t> bgra);
[[nodiscard]] bool decode_prores_frame(
    Bytes data,
    uint32_t width,
    uint32_t height,
    std::span<uint16_t> argb);

[[nodiscard]] bool is_prores(uint32_t tag) noexcept;

// Whether a ProRes file has alpha follows from the start of its first frame.
constexpr size_t kProresStartBytes = 32;
[[nodiscard]] bool has_prores_alpha(Bytes start) noexcept;

}  // namespace bink2::mov
