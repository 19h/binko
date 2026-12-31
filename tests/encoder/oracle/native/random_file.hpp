#pragma once

// Bink files for comparing how they are read as input: the random clips, encoded, and
// nine out of ten of them damaged.

#include "random.hpp"

#include "bink2/encoder/clip_source.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace files {

struct File {
    std::string description;
    std::vector<uint8_t> bytes;
    uint32_t threads;  // that decode it, see OpenOptions::rad_threads
};

[[nodiscard]] File make(uint64_t seed);

// What a player gets from a file, for recording: a hash of the size, length and rate, the
// sound of each track and that many pictures, or kRefused if it doesn't open the file.
inline constexpr uint32_t kFramesShown = 40;
inline constexpr uint64_t kRefused = 1;

[[nodiscard]] Hash hash_start(const bink2::ClipInfo& info);
// BGRA, or floats of HDR files
[[nodiscard]] std::span<const uint8_t> pixels(const bink2::Picture& picture);
[[nodiscard]] std::vector<uint32_t> track_ids(const std::string& path);  // each one once
[[nodiscard]] std::optional<std::vector<uint8_t>> read_track(
    const bink2::ClipSource& clip,
    uint32_t id);

}  // namespace files
