#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "bink2/encoder/encoder.hpp"

namespace bink2 {

// Rate control shared by the Bink 1 and Bink 2 encoders.
//
// RAD's encoder hands every frame a byte target computed over a two-frame
// window: frames i and i+1 pool their budgets (plus a carry from earlier
// frames) and split the pool by weight. All arithmetic below is integer and
// follows the reference encoder's order of operations, because a one-byte
// change of target can select a different quantizer.

struct RateFrame {
    uint32_t target{0};    // budget in bytes (data rate / frame rate)
    uint32_t peak{0};      // upper bound in bytes; ignored with key_bonus
    bool keyframe{false};  // as scheduled, before any promotion
    uint32_t weight{0};    // source_complexity(); unused when planned or key_bonus
};

// What the audio encoder did while a video frame was being written.
struct RateAudioStep {
    uint32_t read_bytes{0};      // 16-bit PCM bytes read from the source
    uint32_t coded_bytes{0};     // compressed bytes, without length prefixes
    uint32_t consumed_bytes{0};  // PCM bytes the coded blocks represent
    uint32_t block_bytes{4};     // bytes added to the file, prefixes included
    bool is_last{false};         // nothing is left, whatever total_bytes says
};

struct RateAudioTrack {
    uint32_t byte_rate{0};             // 2 * sample rate * channels
    uint64_t total_bytes{0};           // PCM bytes covering the whole video
    std::vector<RateAudioStep> steps;  // one per video frame
};

struct RateBudgetConfig {
    bool bink2{true};

    // Bink 1 only: BIKk-class encoders alternate the target by +/-256 bytes.
    bool alternate_targets{true};
    bool alpha{false};

    // Padded luma and chroma plane sizes (multiples of 32/16 for Bink 2 and 8
    // for Bink 1).
    uint32_t luma_width{0};
    uint32_t luma_height{0};
    uint32_t chroma_width{0};
    uint32_t chroma_height{0};
    uint32_t fps_num{15};
    uint32_t fps_den{1};

    // /KeyRate: extra bytes per keyframe (see key_rate_bonus()); 0 = off.
    uint32_t key_bonus{0};

    // Targets come from plan_two_pass_targets(), i.e. this is the second pass.
    bool planned{false};
};

class RateBudget {
public:
    RateBudget(
        const RateBudgetConfig& config,
        std::vector<RateFrame> frames,
        std::vector<RateAudioTrack> audio = {});

    // Byte target for frame `index`. Frames must be visited in order, each
    // with one target() call followed by one complete() call. The weights of this frame
    // and the next must be known by then.
    [[nodiscard]] uint32_t target(size_t index);

    void set_weight(size_t index, uint32_t weight) {
        frames_[index].weight = weight;
    }

    // Reports the coded video packet size of frame `index`.
    void complete(size_t index, uint32_t video_bytes);

    [[nodiscard]] const RateFrame& frame(size_t index) const {
        return frames_[index];
    }

private:
    [[nodiscard]] uint32_t audio_share(size_t index, uint32_t frames_left) const;

    RateBudgetConfig config_{};
    std::vector<RateFrame> frames_;

    struct TrackState {
        uint32_t byte_rate{0};
        uint32_t in_bytes{45};  // RAD seeds the ratio with 10/45
        uint32_t out_bytes{10};
        uint64_t remaining{0};
        std::vector<RateAudioStep> steps;
    };

    std::vector<TrackState> tracks_;

    // The carry and the budgets are signed numbers in RAD, which wrap at 32 bits.
    uint32_t carry_{0};

    // Current allocation window.
    size_t window_begin_{0};
    size_t window_process_{0};  // frames coded before the window is recomputed
    uint32_t window_count_{0};
    uint32_t window_weight_[2]{};
    uint32_t weight_left_{0};
    uint32_t budget_left_{0};
    uint32_t window_budget_{0};
};

// Second-pass targets from first-pass packet sizes: the total budget, less the
// audio, is shared in proportion to the first-pass sizes with each frame capped
// at its peak.
[[nodiscard]] std::vector<uint32_t> plan_two_pass_targets(
    std::span<const uint32_t> sizes,
    std::span<const uint32_t> targets,
    std::span<const uint32_t> peaks,
    uint64_t audio_bytes);

// Bytes per second RAD picks when no data rate is given. `bink2` also applies to
// Bink 1 encodes that use a VAQ, deblock or slice switch. `input_bytes` caps the
// rate at that of the source file (0 = no cap).
[[nodiscard]] uint32_t automatic_data_rate(
    bool bink2,
    uint32_t width,
    uint32_t height,
    uint32_t fps_num,
    uint32_t fps_den,
    uint64_t frame_count,
    uint64_t input_bytes);

// /KeyRate bytes per second to bytes per keyframe. Always at least 1 when the
// rate is nonzero.
[[nodiscard]] uint32_t key_rate_bonus(uint32_t key_rate, uint32_t fps_num, uint32_t fps_den);

// Resolves the keyframe flags of one pass. `scheduled` holds explicit requests
// (may be empty), `every` is /KeyFrameEvery (0 = off, negative = every frame)
// counted from the previous keyframe of any origin, and `planned` holds the first
// pass's final keyframes (empty in the first pass).
[[nodiscard]] std::vector<uint8_t> schedule_keyframes(
    size_t frame_count,
    std::span<const uint8_t> scheduled,
    uint32_t every,
    std::span<const uint8_t> planned = {});

// Weight of a frame in the single-pass budget window: the entropy of the whole
// frame for keyframes, otherwise of the pixels that changed by more than 2.
// Planes are padded to the given (coded) sizes by edge replication.
[[nodiscard]] uint32_t source_complexity(
    const VideoFrameView& current,
    const VideoFrameView* previous,
    bool keyframe,
    uint32_t luma_width,
    uint32_t luma_height,
    uint32_t chroma_width,
    uint32_t chroma_height,
    bool alpha,
    bool hdr);

}  // namespace bink2
