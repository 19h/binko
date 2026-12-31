#pragma once

// Helpers shared by the Bink decoder translation units.

#include "bink2/core/types.hpp"

#include <cstdint>

namespace bink2::decoder_detail {

[[nodiscard]] inline constexpr uint32_t flag_u32(OpenFlags f) noexcept {
    return static_cast<uint32_t>(f);
}

}  // namespace bink2::decoder_detail
