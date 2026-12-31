// The streams of an AVI file as RAD gets them from Media Foundation. Under Wine that is
// GStreamer, whose avidemux (1.28) finds the chunks through the index of the file and stops
// at the first one that isn't complete, in whichever stream that is.
#pragma once

#include "bink2/core/types.hpp"
#include "formats/common/media_format.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace bink2 {

struct AviStream {
    enum class Kind : uint8_t {
        kDamaged,  // It keeps its number, but its chunks don't count.
        kVideo,
        kSound,
        kOther,  // subtitles, or picture and sound in one
    };

    struct Chunk {
        uint64_t offset{0};
        uint32_t size{0};
    };

    Kind kind{Kind::kDamaged};
    uint32_t handler{0};
    uint32_t scale{1};
    uint32_t rate{1};
    std::vector<uint8_t> format{};  // the whole format chunk
    MediaFormat sound{};
    bool counts_blocks{false};  // Sound is timed by blocks, not by bytes.

    std::vector<Chunk> chunks{};  // all that the index names, or that a search finds without one
    std::vector<Chunk> read{};    // those of them that are read, without empty ones
    uint64_t length{0};           // in nanoseconds; 0 if it's unknown
};

[[nodiscard]] Expected<std::vector<AviStream>> read_avi_streams(std::span<const uint8_t> file);

}  // namespace bink2
