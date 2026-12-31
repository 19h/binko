#pragma once

#include "bink2/core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <vector>

namespace bink2::decoder_detail {

// Returns bit `k` from a packed LSB-first bit array (returns 0 if out of range / empty).
[[nodiscard]] inline bool get_bit(const std::vector<uint8_t>& bits, uint32_t k) noexcept {
    const size_t byte_idx = k >> 3;

    if (byte_idx >= bits.size()) {
        return false;
    }

    return ((bits[byte_idx] >> (k & 7u)) & 1u) != 0;
}

// Map 4x4 grid (r, c) to Bink 2 quadrant-raster block index (0..15).
[[nodiscard]] constexpr int dc16_idx(int r, int c) noexcept {
    return ((r & 2) << 2) | ((c & 2) << 1) | ((r & 1) << 1) | (c & 1);
}

// Words that tell about each block: its DC, or how it differs from the predicted one, in
// 13 bits, how many coefficients it has, and whether it was drawn without the last frame.
inline constexpr uint16_t kIntra = 0x8000;
inline constexpr uint16_t kNoCoefficients = 0x6000;

[[nodiscard]] constexpr uint16_t info_word(int32_t dc, uint16_t flags) noexcept {
    return static_cast<uint16_t>((static_cast<uint32_t>(dc) & 0x1FFFu) | flags);
}

[[nodiscard]] constexpr int32_t info_dc(uint16_t word) noexcept {
    return static_cast<int16_t>(word << 3) >> 3;
}

// Four-case motion-vector predictor used for decoding and for the encoder's prediction.
struct SBMV {
    int32_t q[4][2]{};  // q[0..3][0=x, 1=y]
};

struct AbsMVs {
    int32_t q[4][2]{};
};

[[nodiscard]] inline std::unexpected<Error> bad_data() {
    return std::unexpected(Error{ErrorCode::CorruptBitstream, "The frame's data is bad."});
}

}  // namespace bink2::decoder_detail
