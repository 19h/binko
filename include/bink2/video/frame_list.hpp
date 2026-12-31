#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace bink2 {

// Sound samples [begin, end) of a source, counted per channel.
struct SampleRange {
    uint64_t begin{0};
    uint64_t end{0};
};

// RAD frame lists, as in /Smooth10(40-50;80;e9-e): frame numbers from 1, s# and
// e# counted from the first and last frame, t# and te# in seconds. Entries are
// separated by spaces, tabs, commas or semicolons.
class FrameList {
public:
    // Inclusive 0-based frames; empty when first > last.
    struct Span {
        int32_t first{0};
        int32_t last{-1};
    };

    // Parses "(...)"; an empty text is the list of all frames. nullopt when RAD
    // rejects the list.
    [[nodiscard]] static std::optional<FrameList> parse(std::string_view text);

    // Reads a list that starts at pos and moves pos behind it. Without an opening
    // parenthesis there, it is the list of all frames.
    [[nodiscard]] static std::optional<FrameList> read(std::string_view text, size_t& pos);

    [[nodiscard]] bool all_frames() const noexcept {
        return entries_.empty();
    }

    [[nodiscard]] bool operator==(const FrameList&) const = default;

    // One span per entry, in list order, for a clip of total_frames.
    [[nodiscard]] std::vector<Span> resolve(
        int32_t total_frames,
        uint32_t fps_num,
        uint32_t fps_den) const;

    // The sound that belongs to the listed frames, in order and without overlaps,
    // for a source of total_samples at sample_rate.
    [[nodiscard]] std::vector<SampleRange> sample_ranges(
        int32_t total_frames,
        uint32_t fps_num,
        uint32_t fps_den,
        uint32_t sample_rate,
        uint64_t total_samples) const;

private:
    struct End {
        enum class Kind : uint8_t {
            kFrame,
            kTimeFromStart,
            kTimeFromEnd
        };
        Kind kind{Kind::kFrame};
        int32_t frame{0};  // 0-based, or negative from the end (-1 = last)
        uint64_t time{0};  // seconds in 32.32 fixed point

        [[nodiscard]] bool operator==(const End&) const = default;
    };

    struct Entry {
        End first;
        End last;

        [[nodiscard]] bool operator==(const Entry&) const = default;
    };

    [[nodiscard]] static std::optional<End> parse_end(std::string_view text, size_t& pos);
    [[nodiscard]] static Span resolve_entry(
        const Entry& entry,
        int32_t total_frames,
        uint32_t fps_num,
        uint32_t fps_den) noexcept;

    std::vector<Entry> entries_;
};

// The first span holding the frame, or nullptr.
[[nodiscard]] const FrameList::Span* find_span(
    const std::vector<FrameList::Span>& spans,
    int32_t frame) noexcept;

}  // namespace bink2
