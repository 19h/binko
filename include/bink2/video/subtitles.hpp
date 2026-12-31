#pragma once

#include "bink2/core/types.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bink2 {

enum class SubtitleEncoding : uint32_t {
    Ascii = 0,
    Ansi = 1,
    Utf8 = 2,
};

struct SubtitleCue {
    uint32_t start_ms{0};
    uint32_t end_ms{0};
    std::string_view text{};
};

// SRT subtitle parser and lookup table matching the Bink subtitle API
// (BinkLoadSubtitles, BinkCurrentSubtitle, BinkGetSubtitleByIndex).
class SubtitleTrack {
public:
    SubtitleTrack() = default;

    // Parse an SRT file from raw bytes (< 1 MB, rejects UTF-16 BOM, strips UTF-8 BOM,
    // packs cues into 64-bit records (start_ms<<36)|(dur_ms<<20)|text_off and sorts if needed).
    [[nodiscard]] Expected<void> load_from_memory(std::span<const uint8_t> srt_bytes);
    [[nodiscard]] Expected<void> load_from_file(std::string_view path);

    void clear() noexcept {
        packed_entries_.clear();
        text_arena_.clear();
        max_end_ms_ = 0;
        encoding_ = SubtitleEncoding::Ascii;
    }

    [[nodiscard]] bool empty() const noexcept {
        return packed_entries_.empty();
    }

    [[nodiscard]] uint32_t count() const noexcept {
        return static_cast<uint32_t>(packed_entries_.size());
    }

    [[nodiscard]] uint32_t max_end_ms() const noexcept {
        return max_end_ms_;
    }

    [[nodiscard]] SubtitleEncoding encoding() const noexcept {
        return encoding_;
    }

    // BinkGetSubtitleByIndex equivalent (0-based index).
    [[nodiscard]] std::optional<SubtitleCue> by_index(uint32_t idx) const noexcept;

    // BinkCurrentSubtitle equivalent: finds the `overlap_index`-th active subtitle at `time_ms`,
    // incrementing `*overlap_index` if non-null so callers can iterate overlapping cues.
    [[nodiscard]] std::optional<SubtitleCue> current(
        uint32_t time_ms,
        int32_t* overlap_index = nullptr) const noexcept;

private:
    static constexpr size_t kMaxSrtBytes = 0xFFFFFu;  // Matches BinkLoadSubtitles (< 1 MiB)

    // Packed 64-bit entry matching Bink's exact bit layout:
    //   bits [36..63] (28 bits): start_ms (clamped to 0x0FFFFFFF)
    //   bits [20..35] (16 bits): duration_ms (clamped to 0xFFFF)
    //   bits [ 0..19] (20 bits): byte offset into text_arena_
    std::vector<uint64_t> packed_entries_;
    std::string text_arena_;

    uint32_t max_end_ms_{0};
    SubtitleEncoding encoding_{SubtitleEncoding::Ascii};
};

}  // namespace bink2
