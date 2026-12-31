#pragma once

#include <cstdint>
#include <optional>
#include <span>

namespace bink2 {

// RAD's tools can put a Bink or Smacker file behind a player, which makes a Windows
// program (.exe) or a screen saver (.scr). Returns where the movie starts, or nullopt
// for other programs.
[[nodiscard]] std::optional<uint32_t> movie_in_program(std::span<const uint8_t> program);

}  // namespace bink2
