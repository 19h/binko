#pragma once

#include "bink2/core/types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace bink2 {

namespace audio_flags {
inline constexpr uint32_t kDCT = 1u << 0;           // DCT transform (required on Bink 2)
inline constexpr uint32_t kPlanarStereo = 1u << 1;  // Deinterleaved stereo output
inline constexpr uint32_t kVersion2 = 1u << 2;      // Bink Audio v2 (7-bit bands, split mag/sign)
}  // namespace audio_flags

// Circular PCM ring buffer between the decoder and its caller.
struct AudioRing {
    std::vector<uint8_t> storage;
    size_t write_pos{0};
    size_t read_pos{0};
    size_t used_bytes{0};
    uint32_t skip_bytes{0};
    uint32_t written_bytes{0};

    void init(size_t capacity_bytes) {
        storage.assign(capacity_bytes, 0);
        reset();
    }

    void reset() noexcept {
        write_pos = 0;
        read_pos = 0;
        used_bytes = 0;
        skip_bytes = 0;
        written_bytes = 0;
    }

    [[nodiscard]] size_t capacity() const noexcept {
        return storage.size();
    }

    [[nodiscard]] size_t free_bytes() const noexcept {
        return storage.size() - used_bytes;
    }

    // Appends `data` into the ring buffer, honoring `skip_bytes` and circular wrap.
    void write(std::span<const uint8_t> data) noexcept;

    // Reads up to `dst.size()` bytes out of the ring buffer; returns bytes copied.
    [[nodiscard]] size_t read(std::span<uint8_t> dst) noexcept;

    // Appends `count` zero bytes (used for audio priming on seek/resume).
    void write_silence(size_t count) noexcept;

    // Discards up to `count` unread bytes.
    void discard(size_t count) noexcept;
};

// Exact Bink Audio v1 & v2 decoder.
class AudioDecoder {
public:
    AudioDecoder() = default;

    // Opens decoder for `sample_rate` Hz, `channels` (1 or 2), and `audio_flags`.
    [[nodiscard]] Expected<void> open(uint32_t sample_rate, uint32_t channels, uint32_t flags);

    // Resets overlap-add state (next frame skips crossfade).
    void reset() noexcept;

    [[nodiscard]] bool is_open() const noexcept {
        return frame_len_ != 0;
    }

    [[nodiscard]] uint32_t sample_rate() const noexcept {
        return sample_rate_;
    }

    [[nodiscard]] uint32_t channels() const noexcept {
        return orig_channels_;
    }

    [[nodiscard]] uint32_t flags() const noexcept {
        return flags_;
    }

    [[nodiscard]] uint32_t frame_len() const noexcept {
        return frame_len_;
    }

    [[nodiscard]] uint32_t output_size_bytes() const noexcept {
        return output_bytes_;
    }

    [[nodiscard]] uint32_t overlap_bytes() const noexcept {
        return overlap_bytes_;
    }

    [[nodiscard]] uint32_t num_bands() const noexcept {
        return num_bands_;
    }

    // Decodes a single compressed audio frame into `ring` (and optionally planar second ring
    // `ring_r` when `audio_flags::kPlanarStereo` is set). Returns number of 4-byte-aligned input
    // bytes consumed. Damaged packets can go up to 72 bytes past their end; `readable_after` bytes
    // exist there, the others count as zeros.
    [[nodiscard]] size_t decode_frame(
        std::span<const uint8_t> packet,
        AudioRing& ring,
        AudioRing* ring_r = nullptr,
        size_t readable_after = 0) noexcept;

    // Decodes a complete container audio chunk (prefixed with LE `uint32_t unpacked_bytes`),
    // emitting up to `unpacked_bytes` (or masked with `~15u` when `mask_unpacked` is true) into
    // `ring`. Returns total PCM bytes written to `ring`.
    [[nodiscard]] uint32_t decode_chunk(
        std::span<const uint8_t> chunk,
        AudioRing& ring,
        bool mask_unpacked = false,
        AudioRing* ring_r = nullptr,
        size_t readable_after = 0) noexcept;

    // Exposed for unit testing SIMD vs scalar parity.
    static std::atomic<bool>& force_scalar() noexcept;

    static void crossfade_s16(
        int16_t* cur,
        const int16_t* prev,
        uint32_t k_samples,
        uint32_t shift) noexcept;

    // Exposed for unit testing v2 split mag/sign unpacking across all (nbits, bit_shift).
    static size_t decode_v2_run_to_float(
        float* out,
        const uint8_t* base,
        size_t mag_bit_pos,
        size_t sign_bit_pos,
        size_t count,
        uint32_t nbits,
        const float* band_quant,
        const uint32_t* bands,
        uint32_t& band_idx,
        uint32_t coeff_start) noexcept;

private:
    void decode_channel_v1(float* coeffs, struct AudioBitReader& in) const noexcept;
    void decode_channel_v2(float* coeffs, struct AudioBitReader& in) const;

    uint32_t sample_rate_{0};
    uint32_t orig_channels_{0};
    uint32_t num_channels_{0};
    uint32_t flags_{0};
    uint32_t frame_len_{0};
    uint32_t output_bytes_{0};
    uint32_t overlap_bytes_{0};
    uint32_t overlap_shift_{0};
    uint32_t num_bands_{0};
    float idct_scale_{0.0f};
    bool first_frame_{true};

    std::array<uint32_t, 26> bands_{};
    std::vector<int16_t> overlap_buf_;
    std::vector<float> work_coeffs_;
    std::vector<float> work_temp_;
    std::vector<int16_t> work_pcm_;
};

// Abstract sound output backend mirroring BINK::BINKSND callbacks.
class ISoundBackend {
public:
    virtual ~ISoundBackend() = default;

    virtual bool open(uint32_t freq, uint32_t channels, uint32_t flags) = 0;
    virtual void close() = 0;
    virtual void set_volume(int32_t volume) = 0;
    virtual void set_pan(int32_t pan) = 0;
    virtual void set_speaker_volumes(std::span<const uint32_t> volumes) = 0;
    virtual bool set_on_off(bool on) = 0;
    virtual bool pause(bool paused) = 0;
    virtual void submit_pcm(std::span<const uint8_t> pcm_s16) = 0;
    [[nodiscard]] virtual size_t free_bytes() const noexcept = 0;
    [[nodiscard]] virtual size_t queued_bytes() const noexcept = 0;
    virtual void reset_buffer() = 0;
};

// Default headless software sound backend that stores decoded 16-bit PCM in a ring buffer
// with volume/pan/speaker-gain metadata, allowing callers or audio callbacks to pull PCM cleanly.
class SoftwareSoundBackend final : public ISoundBackend {
public:
    explicit SoftwareSoundBackend(size_t buffer_bytes = 256u * 1024u);

    bool open(uint32_t freq, uint32_t channels, uint32_t flags) override;
    void close() override;
    void set_volume(int32_t volume) override;
    void set_pan(int32_t pan) override;
    void set_speaker_volumes(std::span<const uint32_t> volumes) override;
    bool set_on_off(bool on) override;
    bool pause(bool paused) override;
    void submit_pcm(std::span<const uint8_t> pcm_s16) override;

    [[nodiscard]] size_t free_bytes() const noexcept override {
        return ring_.free_bytes();
    }

    [[nodiscard]] size_t queued_bytes() const noexcept override {
        return ring_.used_bytes;
    }

    void reset_buffer() override {
        ring_.reset();
    }

    // Pull interleaved int16_t PCM samples (with software volume/pan applied if desired).
    [[nodiscard]] size_t pull_pcm(std::span<int16_t> out_samples, bool apply_gain = false) noexcept;

    [[nodiscard]] uint32_t freq() const noexcept {
        return freq_;
    }

    [[nodiscard]] uint32_t channels() const noexcept {
        return channels_;
    }

    [[nodiscard]] int32_t volume() const noexcept {
        return volume_;
    }

    [[nodiscard]] int32_t pan() const noexcept {
        return pan_;
    }

    [[nodiscard]] bool is_on() const noexcept {
        return on_;
    }

    [[nodiscard]] bool is_paused() const noexcept {
        return paused_;
    }

    [[nodiscard]] std::span<const uint32_t> speaker_volumes() const noexcept {
        return speaker_volumes_;
    }

private:
    size_t buffer_capacity_;
    AudioRing ring_;

    uint32_t freq_{0};
    uint32_t channels_{0};
    int32_t volume_{32768};
    int32_t pan_{32768};
    bool on_{true};
    bool paused_{false};

    std::vector<uint32_t> speaker_volumes_;
};

}  // namespace bink2
