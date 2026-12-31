#pragma once

// Plane views shared by the Bink 1 and Bink 2 encoders: validated and edge-padded
// input planes, and the constant-plane test used by both encoders.

#include "bink2/encoder/encoder.hpp"
#include "bink2/video/frame_buffer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace bink2::encoder_detail {

struct PaddedPlane {
    uint32_t width{0};
    uint32_t height{0};
    std::vector<uint8_t> pixels;

    [[nodiscard]] uint8_t* row(uint32_t y) noexcept {
        return pixels.data() + static_cast<size_t>(y) * width;
    }

    [[nodiscard]] const uint8_t* row(uint32_t y) const noexcept {
        return pixels.data() + static_cast<size_t>(y) * width;
    }
};

// Copies `view` into a `width` x `height` plane, repeating its last column and row
// over the padding that lies beyond the source.
[[nodiscard]] inline PaddedPlane pad_plane(
    const VideoPlaneView& view,
    uint32_t width,
    uint32_t height) {
    PaddedPlane out;
    out.width = width;
    out.height = height;
    out.pixels.resize(static_cast<size_t>(width) * height);

    for (uint32_t y = 0; y < height; ++y) {
        const uint32_t sy = std::min(y, view.height - 1u);
        const uint8_t* src = view.data + static_cast<size_t>(sy) * view.stride;
        uint8_t* dst = out.pixels.data() + static_cast<size_t>(y) * width;

        for (uint32_t x = 0; x < width; ++x) {
            dst[x] = src[std::min(x, view.width - 1u)];
        }
    }

    return out;
}

[[nodiscard]] inline bool plane_is_constant(const PaddedPlane& plane) noexcept {
    if (plane.pixels.empty()) {
        return true;
    }

    const uint8_t first = plane.pixels[0];

    return std::all_of(plane.pixels.begin(), plane.pixels.end(), [&](uint8_t value) {
        return value == first;
    });
}

[[nodiscard]] inline bool plane_is_constant(const Plane& plane) noexcept {
    if (plane.buffer == nullptr || plane.width == 0 || plane.height == 0) {
        return true;
    }

    const uint8_t first = plane.row(0)[0];

    for (uint32_t y = 0; y < plane.height; ++y) {
        const uint8_t* row = plane.row(y);

        for (uint32_t x = 0; x < plane.width; ++x) {
            if (row[x] != first) {
                return false;
            }
        }
    }

    return true;
}

[[nodiscard]] inline Expected<void> validate_plane(
    const VideoPlaneView& plane,
    uint32_t width,
    uint32_t height,
    const char* name) {
    if (plane.data == nullptr) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, std::string("Missing ") + name + " plane."});
    }

    if (plane.width != width || plane.height != height) {
        return std::unexpected(
            Error{
                ErrorCode::InvalidArgument,
                std::string(name) + " plane dimensions do not match the frame."});
    }

    if (plane.stride < width) {
        return std::unexpected(
            Error{
                ErrorCode::InvalidArgument,
                std::string(name) + " plane stride is smaller than its width."});
    }

    if (static_cast<size_t>(plane.stride) * height > std::numeric_limits<size_t>::max()) {
        return std::unexpected(Error{ErrorCode::OutOfRange, "Plane size overflows address space."});
    }

    return {};
}

}  // namespace bink2::encoder_detail
