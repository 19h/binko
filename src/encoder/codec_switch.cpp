#include "bink2/encoder/codec_switch.hpp"

#include "bink2/audio/audio_encoder.hpp"
#include "bink2/core/switch_value.hpp"
#include "bink2/core/types.hpp"

#include <array>
#include <utility>

namespace bink2 {

enum CodecSwitches::Flag : uint32_t {
    kBink1 = 1u << 0,
    kBink1Old = 1u << 1,
    kBink2 = 1u << 2,
    kBink2Hdr = 1u << 3,
    kAudio1 = 1u << 4,
    kAudio11 = 1u << 5,
    kAudio2 = 1u << 6,
    kNoVaq = 1u << 7,
    kLightVaq = 1u << 8,
    kHeavyVaq = 1u << 9,
    kNoDeblock = 1u << 10,
    kNoDeblockUpDown = 1u << 11,
    kNoDeblockLeftRight = 1u << 12,
};

bool CodecSwitches::add(std::string_view name, std::string_view text) {
    if (name == "V" || name == "Slices") {
        const auto value = parse_rad_integer(text);

        if (!value) {
            return false;
        }

        auto& first = name == "V" ? version_ : slices_;
        if (!first) {
            first = value;
        }

        return true;
    }

    static constexpr std::array<std::pair<std::string_view, uint32_t>, 13> kNames{{
        {"Bink1", kBink1},
        {"Bink1Old", kBink1Old},
        {"Bink2", kBink2},
        {"Bink2HDR", kBink2Hdr},
        {"BinkAudio1Deprecated", kAudio1},
        {"BinkAudio11Deprecated", kAudio11},
        {"BinkAudio2", kAudio2},
        {"NoVAQ", kNoVaq},
        {"LightVAQ", kLightVaq},
        {"HeavyVAQ", kHeavyVaq},
        {"NoDeblock", kNoDeblock},
        {"NoDeblockUpDown", kNoDeblockUpDown},
        {"NoDeblockLeftRight", kNoDeblockLeftRight},
    }};

    for (const auto& [known, flag] : kNames) {
        if (name != known) {
            continue;
        }

        flags_ |= flag;
        return text.empty();
    }

    return false;
}

CodecChoice CodecSwitches::choice() const noexcept {
    const auto given = [this](uint32_t flag) {
        return (flags_ & flag) != 0;
    };

    // /V packs the version (10 bits), the slice code, deblocking and VAQ.
    const auto packed = static_cast<uint32_t>(version_.value_or(0));
    uint32_t version = packed & 0x3ffu;
    uint32_t slice_code = packed >> 11 & 7u;  // 0 = not given
    uint32_t deblock = packed >> 14 & 3u;
    uint32_t vaq = packed >> 16 & 3u;

    enum {
        kNone,
        kOne,
        kTwo
    } codec = version >= 200 ? kTwo : version != 0 ? kOne : kNone;

    bool hdr = version >= 270;
    bool old_audio = version >= 200 && (version & 1u) != 0;

    if (version == 1) {
        version = 101;
    } else if (version == 2 || version == 3) {
        codec = kTwo;
        hdr = version == 3;
    }

    if (given(kBink1)) {
        codec = kOne, version = 101;
    }
    if (given(kBink1Old)) {
        codec = kOne, version = 100;
    }
    if (given(kBink2)) {
        codec = kTwo, hdr = false;
    }
    if (given(kBink2Hdr)) {
        codec = kTwo, hdr = true;
    }
    if (given(kAudio2)) {
        old_audio = false;
    }
    if (given(kAudio11)) {
        old_audio = true;
    }

    switch (slices_.value_or(0)) {
        case 2:
            slice_code = 1;
            break;
        case 3:
            slice_code = 2;
            break;
        case 4:
            slice_code = 3;
            break;
        case 8:
            slice_code = 4;
            break;
        default:
            break;
    }

    if (given(kNoDeblockUpDown)) {
        deblock = 1;
    }
    if (given(kNoDeblockLeftRight)) {
        deblock = 2;
    }
    if (given(kNoDeblock)) {
        deblock = 3;
    }

    if (given(kNoVaq)) {
        vaq = 1;
    }
    if (given(kLightVaq)) {
        vaq = 2;
    }
    if (given(kHeavyVaq)) {
        vaq = 3;
    }

    if (codec == kTwo) {
        version = hdr ? 270 : 200;
    } else if (codec == kNone) {
        version = 200;
    }
    if (codec != kOne) {
        version |= (old_audio || given(kAudio1)) ? 1u : 0u;
    }

    CodecChoice choice;
    choice.version = version + (slice_code << 11 | deblock << 14 | vaq << 16);
    choice.bink1 = version < 200;
    choice.vaq_mode = vaq;

    if (choice.bink1) {
        choice.marker = version <= 100 ? marker::kBink1i : marker::kBink1k;
        choice.audio_flags = given(kAudio1) ? 0u : audio_flags::kDCT;

        return choice;
    }

    // Slice codes 5 to 7 spill into the HDR flag of the file.
    const uint32_t slice_bits = slice_code != 0 ? slice_code - 1 : 2;
    static constexpr uint32_t kSliceCounts[4]{2, 3, 4, 8};

    choice.slices = kSliceCounts[slice_bits & 3u];
    choice.hdr = version >= 270 || (slice_bits & 4u) != 0;
    choice.deblock_flags = deblock << 14;

    if ((version & 1u) != 0) {
        choice.marker = choice.hdr ? marker::kBink27 : marker::kBink25;
        choice.audio_flags = given(kAudio1) ? 0u : audio_flags::kDCT;
    } else {
        choice.marker = marker::kBink27n;
        choice.audio_flags = audio_flags::kDCT | audio_flags::kVersion2;
    }

    return choice;
}

}  // namespace bink2
