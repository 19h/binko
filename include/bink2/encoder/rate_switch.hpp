#pragma once

#include "bink2/video/frame_list.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace bink2 {

// What the rate switches need to know about a clip.
struct RateClip {
    int32_t input_frames{0};  // before /Include
    uint64_t input_bytes{0};
    uint32_t input_fps_num{0}, input_fps_den{1};  // for times in frame lists
    uint32_t fps_num{0}, fps_den{1};              // of the output
    uint32_t automatic_rate{0};
};

struct FrameRateTarget {
    uint32_t rate{0};    // bytes per second
    uint32_t budget{0};  // bytes per frame
    uint32_t peak{0};    // most bytes a frame may take
};

// RAD's data rate and key frame switches. All that list a frame are applied to
// it in command-line order.
class RateSwitches {

public:
    // Adds /<name><text>: DataRate, D, DataRateByPercent, DataRateAutomatic,
    // PeakDataRate, PeakDataRateMult, M or KeyFrames. False when RAD rejects it.
    [[nodiscard]] bool add(std::string_view name, std::string_view text);

    // One entry per output frame, given the input frame each one shows.
    [[nodiscard]] std::vector<FrameRateTarget> targets(
        const RateClip& clip,
        std::span<const size_t> input_frames) const;

    // 1 for every input frame a /KeyFrames switch asks for.
    [[nodiscard]] std::vector<uint8_t> key_frames(
        int32_t input_frames,
        uint32_t fps_num,
        uint32_t fps_den) const;

private:
    enum class Kind : uint8_t {
        kDataRate,
        kPercent,
        kPeakMultiple,
        kPeakRate,
        kKeyFrames
    };

    struct Entry {
        Kind kind{Kind::kDataRate};
        uint32_t num{0}, den{1};  // data rate 0 is automatic, key frame step 0 is every frame
        FrameList frames;
    };

    std::vector<Entry> entries_;
};

}  // namespace bink2
