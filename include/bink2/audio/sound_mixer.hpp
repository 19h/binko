#pragma once

#include "bink2/encoder/clip_encoder.hpp"
#include "bink2/encoder/clip_sound.hpp"
#include "bink2/core/switch_value.hpp"
#include "bink2/core/types.hpp"

#include <cstdint>
#include <optional>
#include <span>

namespace bink2 {

struct MixOptions {
    // The file decides the frame rate, the number of frames and, for Bink Audio 2,
    // the codec. Levels of 100 and more select the old codec (without DCT).
    ClipSoundOptions sound;
    // Goes into the file as it is, so negative numbers are huge ones here. 0 keeps the
    // frame rate of the file.
    RadFrameRate force_rate;
};

// Puts a sound into a Bink file, byte for byte as RAD's BinkMix command does. The
// tracks take the place of those with the same IDs. Without a sound, the track
// `options.sound.track_id` is removed. The pictures stay as they are.
[[nodiscard]] Expected<EncodedClip> mix_sound(
    std::span<const uint8_t> file,
    const std::optional<ClipSoundSource>& sound,
    const MixOptions& options);

}  // namespace bink2
