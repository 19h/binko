#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "bink2/container/container_writer.hpp"
#include "bink2/encoder/encoder.hpp"
#include "bink2/encoder/rate_control.hpp"

namespace bink2 {

// The rate control of a whole clip, for both codecs.
struct SequenceRateOptions {
    uint32_t fps_num{15};
    uint32_t fps_den{1};

    // Budget and upper bound of every frame in bytes.
    std::vector<uint32_t> targets;
    std::vector<uint32_t> peaks;

    // Explicit keyframe requests (may be empty) and /KeyFrameEvery (0 = off).
    std::vector<uint8_t> keyframes;
    uint32_t key_frame_every{0};

    // /KeyRate in bytes per second; nonzero disables the analysis pass.
    uint32_t key_rate{0};

    // Run the fixed-quality analysis pass that redistributes the budget.
    // Ignored with a quality_override of the encoder or key_rate.
    bool two_pass{true};

    // Audio written alongside the video; it is charged against the budget.
    std::vector<RateAudioTrack> audio;
    // Bytes the audio takes during the analysis pass.
    uint64_t analysis_audio_bytes{0};

    // Called between the analysis pass, if there is one, and the final pass.
    std::function<void()> before_final_pass;
};

struct Bink1SequenceOptions : SequenceRateOptions {
    // `quality_override` keeps every frame at that quality.
    Bink1EncoderOptions video;
};

// Hands out frame `index` of a clip. Every pass asks for all frames in order,
// starting at 0. The planes must stay valid until the next call. A pass with several
// threads (see `threads` of the encoders) calls it on one of its own, but never after the
// pass has ended.
using FrameReader = std::function<Expected<VideoFrameView>(size_t index)>;

// Hands out frames that are in memory.
[[nodiscard]] FrameReader read_from(std::vector<VideoFrameView> frames);

// Encodes a whole Bink 1 clip with RAD's rate control.
[[nodiscard]] Expected<std::vector<ContainerFrame>> encode_bink1_sequence(
    const Bink1SequenceOptions& options,
    uint32_t width,
    uint32_t height,
    size_t frame_count,
    const FrameReader& read);

struct Bink2SequenceOptions : SequenceRateOptions {
    // `quality_override` selects a single fixed-quality pass. `data_rate` is
    // ignored: the budgets above replace it.
    Bink2EncoderOptions video;

    // Called after before_final_pass. The final pass may use other options and other
    // pixels: automatic /Nits is measured by the first pass and applied by the second.
    std::function<void(Bink2EncoderOptions& video)> after_analysis;
};

struct Bink2Sequence {
    std::vector<ContainerFrame> frames;  // video packets and keyframe flags
    std::vector<uint8_t> extended_header;

    // Whether the container advertises an alpha plane. False for clips whose
    // alpha has one value throughout, even though a single pass codes it.
    bool alpha{false};
};

// Encodes a whole Bink 2 clip with RAD's rate control.
[[nodiscard]] Expected<Bink2Sequence> encode_bink2_sequence(
    const Bink2SequenceOptions& options,
    uint32_t width,
    uint32_t height,
    size_t frame_count,
    const FrameReader& read);

}  // namespace bink2
