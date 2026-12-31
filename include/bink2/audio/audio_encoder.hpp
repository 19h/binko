#pragma once

#include "bink2/audio/audio.hpp"
#include "bink2/core/types.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace bink2 {

struct BinkAudioEncoderOptions {
    uint32_t sample_rate{44100};
    uint32_t channels{2};
    // kDCT selects the DCT transform; clearing kDCT selects the legacy RDFT
    // path (Bink Audio 1.0). kVersion2 selects Bink Audio v2 syntax; as in
    // the decoder, v2 always implies DCT.
    uint32_t flags{audio_flags::kDCT};
    // RAD /SoundCompress level: 0 to 99, and up to 199 for RAD's BinkMix.
    uint32_t level{4};
};

// The audio of one video frame. `data` is the container chunk: the unpacked size
// as a little-endian uint32, then the compressed audio frames. It is empty when
// no audio is due at this frame.
struct BinkAudioChunk {
    uint32_t unpacked_bytes{0};
    uint32_t read_bytes{0};  // PCM bytes taken from the source for this chunk
    bool is_last{false};     // no audio follows, even if the video plays longer
    std::vector<uint8_t> data;
};

// Fills the span with the next interleaved samples and returns how many it wrote.
// Writing fewer than asked for means that nothing follows.
using BinkAudioReader = std::function<size_t(std::span<int16_t>)>;

// Encodes Bink Audio v1/v2 frames using RAD's analysis,
// allocation, quantization, RLE and bit-packing pipeline.
//
// Each frame window has frame_samples() samples per channel; consecutive
// windows advance by hop_samples() samples. The tonal history state is
// shared across channels and frames (RAD behaviour), so calls to
// encode_frame()/encode_stream() must be made in stream order.
class BinkAudioEncoder {
public:
    BinkAudioEncoder() = default;

    [[nodiscard]] static Expected<BinkAudioEncoder> create(BinkAudioEncoderOptions options);

    // Resets the shared per-stream tonal analysis state.
    void reset() noexcept;

    [[nodiscard]] uint32_t frame_samples() const noexcept {
        return frame_len_;
    }

    [[nodiscard]] uint32_t hop_samples() const noexcept {
        return frame_len_ - (frame_len_ >> 4);
    }

    [[nodiscard]] uint32_t channels() const noexcept {
        return channels_;
    }

    [[nodiscard]] uint32_t output_bytes_per_frame() const noexcept {
        return 2u * channels_ * hop_samples();
    }

    [[nodiscard]] uint32_t num_bands() const noexcept {
        return num_bands_;
    }

    [[nodiscard]] uint32_t level() const noexcept {
        return level_;
    }

    [[nodiscard]] bool is_rdft() const noexcept {
        return (flags_ & audio_flags::kDCT) == 0;
    }

    // Number of effective analysis coefficients (flen for DCT, flen*channels for RDFT).
    [[nodiscard]] uint32_t effective_frame_samples() const noexcept {
        return eff_len_;
    }

    [[nodiscard]] uint32_t effective_channels() const noexcept {
        return eff_ch_;
    }

    // Encodes one analysis window of frame_samples()*channels() interleaved
    // int16 samples. DCT windows are per-channel; RDFT windows are the flat
    // interleaved frame of effective_frame_samples() samples. Returns the
    // compressed frame padded to a 32-bit boundary.
    [[nodiscard]] Expected<std::vector<uint8_t>> encode_frame(
        std::span<const int16_t> pcm_interleaved) const;

    // PCM bytes a clip of this length plays.
    [[nodiscard]] uint64_t stream_bytes(
        uint32_t fps_num,
        uint32_t fps_den,
        uint32_t video_frame_count) const noexcept;

    // Encodes the sound of a whole clip, one chunk per video frame: 0.75 s ahead
    // of the picture, silence where the source ends early. Needs a fresh or reset
    // encoder.
    [[nodiscard]] Expected<std::vector<BinkAudioChunk>> encode_stream(
        const BinkAudioReader& read,
        uint32_t fps_num,
        uint32_t fps_den,
        uint32_t video_frame_count) const;
    [[nodiscard]] Expected<std::vector<BinkAudioChunk>> encode_stream(
        std::span<const int16_t> pcm_interleaved,
        uint32_t fps_num,
        uint32_t fps_den,
        uint32_t video_frame_count) const;

private:
    uint32_t sample_rate_{0};
    uint32_t channels_{0};
    uint32_t flags_{0};
    uint32_t level_{4};

    uint32_t frame_len_{0};
    uint32_t eff_len_{0};
    uint32_t eff_ch_{0};
    uint32_t num_bands_{0};

    bool is_dct_{true};
    bool is_v2_{false};
    float scale_{0.0f};

    std::array<uint32_t, 26> bands_{};
    std::array<float, 25> cb_{};
    std::vector<float> curve_{};

    mutable std::vector<float> state_x_;
    mutable std::vector<float> state_a1_;
    mutable std::vector<float> state_a2_;
    mutable std::vector<float> state_a3_;
};

}  // namespace bink2
