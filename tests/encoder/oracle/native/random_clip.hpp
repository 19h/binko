#pragma once

// Random clips for comparing the video encoders, given as planes. Every seed has
// its own size, content, codec, rates and sound.

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace clips {

// Open flags of RAD's compressor. Bits 0 and 1 hold the slice code, 14 and 15 the
// deblocking and 24 and 25 the variance-based quantization.
inline constexpr uint32_t kHdr = 0x4;
inline constexpr uint32_t kNewest = 0x40000;  // KB2n and Bink Audio 2
inline constexpr uint32_t kAlphaWeight = 0x80000;
inline constexpr uint32_t kAlpha = 0x100000;

struct SoundTrack {
    uint32_t id{0};
    uint32_t rate{0};
    uint32_t channels{0};
    uint32_t level{4};  // plus 100 for the oldest kind of sound

    std::vector<int16_t> pcm;
};

struct FrameRequest {
    uint32_t target{0};  // bytes
    uint32_t peak{0};
    bool is_key{false};
};

struct Settings {
    uint32_t version{200};  // 100 is BIKi, 101 BIKk, 200 KB2n or KB2i, 201 KB2j or KB2m
    uint32_t flags{0};

    uint32_t width{0};
    uint32_t height{0};

    uint32_t fps_num{15};
    uint32_t fps_den{1};
    uint32_t key_every{0};
    uint32_t key_rate{0};

    uint32_t nits{0};
    float quality{0.0f};
    bool two_pass{true};

    std::string text;
    std::vector<FrameRequest> frames;
    std::vector<SoundTrack> sound;

    [[nodiscard]] bool is_bink1() const {
        return version < 200;
    }

    [[nodiscard]] std::string description() const;
};

struct Clip {
    Settings settings;

    // By frame: Y, Cr, Cb, alpha and HDR, only their visible part. Unused ones are empty.
    std::vector<std::array<std::vector<uint8_t>, 5>> planes;
};

[[nodiscard]] Clip make(uint64_t seed);

// Tells whether two machines make the same clip from a seed: sin and pow of
// their C libraries may round differently.
[[nodiscard]] uint64_t hash(const Clip& clip);

// The whole file that our encoder makes, or nothing if it fails.
[[nodiscard]] std::vector<uint8_t> encode(const Clip& clip);

}  // namespace clips
