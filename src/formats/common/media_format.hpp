// The sound formats of AVI and WAV files as GStreamer (1.28) understands them.
#pragma once

#include "bink2/audio/sound_source.hpp"

#include <cstdint>
#include <span>

namespace bink2 {

// How GStreamer plays sound whose format names speakers.
enum class Speakers : uint8_t {
    kUsual,
    kSilent,
    kMixed
};

// The bits are those that a sample takes in the file, and an extensible format has the tag
// of its subformat. The tag is 0 if it's unknown.
struct MediaFormat : WaveFormat {
    bool is_extensible{false};
    Speakers speakers{Speakers::kUsual};

    [[nodiscard]] bool is_law() const noexcept {
        return tag == 6 || tag == 7;
    }

    // Whether anything can play it, as far as it isn't compressed. The decoders of A-law and
    // mu-law have limits.
    [[nodiscard]] bool is_playable() const noexcept {
        return tag != 0 && channels != 0 && rate != 0
            && (!is_law() || (channels <= 2 && rate >= 8000 && rate <= 192000));
    }

    // Whether GStreamer mixes the channels or, for silence of 8 bits, makes some noise. Neither
    // is supported.
    [[nodiscard]] bool needs_mixer() const noexcept {
        return speakers == Speakers::kMixed || (speakers == Speakers::kSilent && bits == 8);
    }

    // Whether RAD can get samples from it. It hangs with these rates and numbers of channels.
    [[nodiscard]] bool has_samples() const noexcept {
        return (tag == 1 || tag == 3 || is_law()) && rate <= INT32_MAX
            && (channels <= 8 || is_extensible);
    }
};

// `chunk` is the format chunk with at least 16 bytes, and `stated` what it says.
[[nodiscard]] MediaFormat media_format(const WaveFormat& stated, std::span<const uint8_t> chunk);

}  // namespace bink2
