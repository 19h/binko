#pragma once

#include "bink2/audio/audio_encoder.hpp"
#include "bink2/container/container_writer.hpp"
#include "bink2/video/frame_list.hpp"
#include "bink2/encoder/input_list.hpp"
#include "bink2/encoder/rate_control.hpp"
#include "bink2/audio/sound_source.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace bink2 {

// The sound of an input: a single clip, those of a list file one after the other,
// or several tracks of a Bink file, each of which becomes a track again. In a list
// the first clip decides the rate and the channels.
struct ClipSoundSource {
    struct Part {
        SoundClip clip;
        std::optional<std::vector<SampleRange>> ranges;  // of the clip; everything when not set
        // a list among the files of a list, in place of a clip
        std::shared_ptr<const ClipSoundSource> list;
    };

    std::vector<Part> parts;

    enum class Layout : uint8_t {
        kClip,
        kList,
        kTracks
    } layout{Layout::kClip};

    // Of a list or a series.
    struct Files {
        std::vector<InputEntry> names;  // of the parts
        std::vector<size_t> order;      // in which RAD opened the parts, to add up their lengths
        InputWalker walker;  // as it is after that; RAD goes on with it to read the sound
        // for files that came up only then
        std::function<std::optional<Part>(const InputEntry&)> open;
    };

    std::optional<Files> files;

    // For a clip: opens what RAD measures the level of when it opens the file once more for
    // that, if it isn't the clip itself. Without a result, the level stays as it is.
    std::function<std::optional<SoundClip>()> open_measured;

    ClipSoundSource() = default;

    ClipSoundSource(SoundClip clip) {
        parts.push_back({std::move(clip), std::nullopt, nullptr});
    }  // NOLINT: a plain clip is one
};

struct ClipSoundOptions {
    uint32_t level{4};  // /SoundCompress, 0 to 99
    uint32_t audio_flags{audio_flags::kDCT};
    uint32_t track_id{0};     // of the first track; the next ones count up
    uint32_t input_track{0};  // first channel of a 6- or 8-channel source
    uint32_t rate{0};         // 0 keeps the rate of the source
    SoundNormalize normalize{SoundNormalize::kNone};
    float normalize_level{0.0f};
    float start_offset_ms{0.0f};
    bool loop{false};  // repeat a source that is too short

    // Silence before the source: up to this frame, counted from 1, or -milliseconds.
    int32_t start_frame{0};

    // The part of the source that belongs to the listed frames of the input. No
    // input frames: everything.
    FrameList include;
    uint32_t input_frames{0};
    uint32_t input_fps_num{0};
    uint32_t input_fps_den{0};

    // Of the encoded clip.
    uint32_t fps_num{15};
    uint32_t fps_den{1};
    uint32_t frame_count{0};
    bool two_pass{false};
};

// The encoded sound of a clip.
struct ClipSound {
    std::vector<ContainerTrack> tracks;
    std::vector<std::vector<BinkAudioChunk>> chunks;  // per track and video frame

    // What the rate control sees, per track. In a two-pass encode, that is the sound
    // of the analysis pass: RAD measures the level during it, so it has no gain yet.
    // It is also still there when the final pass finds none. The final pass only
    // follows the plan made from the analysis.
    std::vector<RateAudioTrack> budget;

    // Bytes that this sound takes in the file.
    uint64_t analysis_bytes{0};

    // Moves the chunks into the frames they belong to.
    void add_to(std::vector<ContainerFrame>& frames);
};

[[nodiscard]] Expected<ClipSound> encode_clip_sound(
    const ClipSoundSource& source,
    const ClipSoundOptions& options);

}  // namespace bink2
