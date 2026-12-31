// The chunks of AVI and WAV files, read like GStreamer does it.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

namespace bink2::riff {

using Bytes = std::span<const uint8_t>;

inline constexpr uint32_t kMaxInt = std::numeric_limits<int32_t>::max();

[[nodiscard]] constexpr uint32_t fourcc(const char (&t)[5]) noexcept {
    uint32_t code = 0;

    for (int i = 3; i >= 0; --i) {
        code = code << 8 | static_cast<uint8_t>(t[i]);
    }

    return code;
}

[[nodiscard]] inline uint16_t le16(Bytes b, size_t at) noexcept {
    return static_cast<uint16_t>(b[at] | (b[at + 1] << 8));
}

[[nodiscard]] inline uint32_t le32(Bytes b, size_t at) noexcept {
    return le16(b, at) | (static_cast<uint32_t>(le16(b, at + 2)) << 16);
}

[[nodiscard]] inline uint64_t le64(Bytes b, size_t at) noexcept {
    return le32(b, at) | (static_cast<uint64_t>(le32(b, at + 4)) << 32);
}

[[nodiscard]] constexpr uint32_t even(uint32_t size) noexcept {
    return (size + 1u) & ~1u;
}

// The way over a chunk to the next one. It has 32 bits, so that huge sizes lead back.
[[nodiscard]] constexpr uint32_t step_over(uint32_t size) noexcept {
    return 8u + even(size);
}

// Whether the file has so many bytes there.
[[nodiscard]] inline bool has(Bytes file, uint64_t at, uint64_t bytes) noexcept {
    return at < file.size() && file.size() - at >= bytes;
}

struct Chunk {
    uint32_t id;
    Bytes content;
};

// The chunk there or behind junk, if it's complete. Then the position is moved behind it.
[[nodiscard]] inline std::optional<Chunk> take_chunk(Bytes file, uint64_t& at) {
    while (has(file, at, 8)) {
        const uint32_t id = le32(file, at);
        const uint32_t size = le32(file, at + 4);

        if (size > kMaxInt) {
            break;
        }

        if (id != fourcc("JUNK") && id != fourcc("JUNQ")) {
            if (size != 0 && !has(file, at + 8, size)) {
                break;
            }

            const Bytes content = file.subspan(std::min<size_t>(at + 8, file.size()), size);
            at += step_over(size);

            return Chunk{id, content};
        }

        at += step_over(size);
    }

    return std::nullopt;
}

}  // namespace bink2::riff
