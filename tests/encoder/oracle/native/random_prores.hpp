#pragma once

// ProRes frames for comparing how they are decoded: all kinds of layouts, one in three of
// them damaged. Every sequence of bits is a valid slice, so the slices are random bits,
// with more or fewer ones for shorter or longer codes.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace prores {

struct Frame {
    uint32_t width{0};  // of the file, which may be larger than those in the frame
    uint32_t height{0};
    uint32_t chroma{0};
    uint32_t interlace{0};
    uint32_t alpha{0};
    bool is_old{false};
    bool is_damaged{false};
    std::vector<uint8_t> bytes;

    [[nodiscard]] std::string description() const;
};

[[nodiscard]] Frame make(uint64_t seed);

// What is in the picture before the frame is decoded, and stays where it has no valid
// data: 16-bit A, R, G, B.
[[nodiscard]] std::vector<uint16_t> background(const Frame& frame);

// For recording: a hash of the picture, or kRefused if the frame can't be decoded.
inline constexpr uint64_t kRefused = 1;
[[nodiscard]] uint64_t hash(std::span<const uint16_t> picture);

}  // namespace prores
