#pragma once

// Random streams of sound for comparing the audio encoders. Every seed has its
// own format, level and signal.

#include <cstdint>
#include <string>
#include <vector>

namespace sounds {

struct Stream {
    uint32_t rate{0};
    uint32_t channels{0};
    uint32_t flags{0};  // as in bink2::audio_flags
    int32_t level{0};
    uint32_t blocks{0};
    std::vector<int16_t> pcm;  // enough for all blocks

    [[nodiscard]] std::string description() const;
};

// Without a signal if our encoder doesn't take the format.
[[nodiscard]] Stream make(uint64_t seed);
[[nodiscard]] uint64_t hash(const Stream& stream);

// The packets of our encoder. They end early if it fails.
[[nodiscard]] std::vector<std::vector<uint8_t>> encode(const Stream& stream);

}  // namespace sounds
