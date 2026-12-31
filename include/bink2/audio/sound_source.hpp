#pragma once

#include "bink2/video/frame_list.hpp"
#include "bink2/core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace bink2 {

// PCM as a file holds it.
struct SoundClip {
    uint32_t rate{0};
    uint32_t channels{0};
    uint32_t bits{0};
    bool is_float{false};
    std::vector<uint8_t> data;
    uint64_t total_bytes{0};        // as announced; zeros stand in for what data lacks
    uint32_t buffer_bytes{0x8000};  // RAD reads the file in such pieces
    uint32_t silence_bytes{0};      // and the missing part in these (0: buffer_bytes)

    // Or all reads, one after the other: Bink files have one per frame. Nothing stands in
    // for what is missing then.
    std::optional<std::vector<uint32_t>> pieces{};
    // The one of these reads, or the one after them, with which a file ends too early.
    // RAD can go on with what it has, but reads nothing more after going back to the start.
    std::optional<size_t> failing_piece{};
    // The data after going back to the start, if it isn't the same. RAD doesn't reset the
    // decoder of a Smacker file with one frame, so that its end blends into its start.
    std::vector<uint8_t> restart{};

    // Whether RAD takes such samples: 1 to 8 channels, whole bytes, up to 1 MHz.
    [[nodiscard]] bool is_supported() const noexcept;

    [[nodiscard]] uint32_t block_bytes() const noexcept {
        return channels * bits / 8u;
    }

    [[nodiscard]] uint64_t samples() const noexcept {
        return block_bytes() != 0 ? total_bytes / block_bytes() : 0u;
    }
};

// The format chunk of WAV and AVI files.
struct WaveFormat {
    uint16_t tag{0};  // 1 PCM, 3 float, 6 A-law, 7 mu-law, 0xFFFE another one behind the format
    uint32_t channels{0};
    uint32_t rate{0};
    uint32_t byte_rate{0};
    uint32_t block{0};
    uint32_t bits{0};

    [[nodiscard]] static std::optional<WaveFormat> parse(std::span<const uint8_t> chunk);
};

// Media Foundation, through which RAD reads AVI files and compressed WAV files,
// measures time in units of 100 ns.
inline constexpr uint64_t kMediaTicks = 10000000;

// Sound as Media Foundation hands it out for a file that lasts the given time.
// nullopt when RAD can't use the format.
[[nodiscard]] std::optional<SoundClip> media_sound(
    const WaveFormat& format,
    std::vector<uint8_t> data,
    uint64_t ticks);

// Reads WAV files (RIFF or RF64) with PCM, float, A-law or mu-law samples.
[[nodiscard]] Expected<SoundClip> read_wav(std::span<const uint8_t> file);

// Headerless samples as /InputForceType and /InputSkip describe them: type 1 is
// 8-bit mono, 2 8-bit stereo, 3 16-bit mono, 4 16-bit stereo. 5 is read like 1.
[[nodiscard]] Expected<SoundClip> read_raw_sound(
    std::span<const uint8_t> file,
    uint32_t type,
    uint32_t rate,
    uint64_t skip);

// 16-bit sound ready for the encoder: mono or interleaved stereo.
struct SoundTrack {
    uint32_t rate{0};
    uint32_t channels{0};
    std::vector<int16_t> pcm;
    uint64_t length{0};  // in samples, as announced; damaged files have less

    // Taking so many samples makes RAD read the failing piece of the clip.
    std::optional<uint64_t> fails_at{};
    // Where reading starts, or how much silence there is before the sound. If there is
    // such an offset, RAD also fills all reads up with silence, until the announced end.
    std::optional<int64_t> offset{};
    std::vector<uint64_t> not_numbers{};  // places in pcm, see copy_sound

    [[nodiscard]] size_t samples() const noexcept {
        return channels != 0 ? pcm.size() / channels : 0u;
    }

    void set_start_offset(float milliseconds);  // 0: none

    // Reads up to out.size() values from the sample `at` on, and returns the number of samples.
    size_t read(uint64_t at, std::span<int16_t> out) const;

    // Fills out with the samples from `from` on, which must exist, without regard to the offset.
    void copy(uint64_t from, std::span<int16_t> out) const;

    // Whether RAD reads the failing piece when it is asked for the first samples.
    [[nodiscard]] bool fails_within(uint64_t asked) const noexcept;
};

// Fills out with the values of pcm from the place `from` on. RAD converts the values of each
// request in groups of eight, and from the place `rest` on one by one. This makes a difference
// for those that aren't numbers: pcm has -32768 for them, and one by one they become 0.
void copy_sound(
    std::span<const int16_t> pcm,
    std::span<const uint64_t> not_numbers,
    uint64_t from,
    uint64_t rest,
    std::span<int16_t> out);

struct SoundTrackOptions {
    uint32_t rate{0};     // 0 keeps the rate of the clip
    uint32_t channel{0};  // the channel a track of a 6- or 8-channel clip plays
    // 1 or 2 converts any clip to so many channels; 0 lets the clip decide.
    uint32_t channels{0};

    std::optional<std::vector<SampleRange>> ranges;  // everything when not set
};

// The channels that become tracks, from `first` on: one mono track per channel for 6- and
// 8-channel clips, otherwise a single track. None if the clip has no such channel.
[[nodiscard]] std::vector<uint32_t> sound_track_channels(const SoundClip& clip, uint32_t first);

// Cuts, converts and resamples. Without a number of channels in the options,
// clips with other than 6 or 8 channels give a mono track or, from two channels
// on, a stereo track of the first two.
[[nodiscard]] Expected<SoundTrack> make_sound_track(
    const SoundClip& clip,
    const SoundTrackOptions& options);

enum class SoundNormalize : uint8_t {
    kNone,
    kPeak,
    kLoudness
};

// The gain that brings the tracks of a clip to a peak of -level dB or a loudness
// of -level LUFS; level 0 stands for 1 dB and 16 LUFS.
[[nodiscard]] float sound_gain(
    std::span<const SoundTrack> tracks,
    SoundNormalize mode,
    float level);

void apply_sound_gain(std::span<int16_t> pcm, float gain);

}  // namespace bink2
