#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace bink2 {

// What RAD's codec switches ask for.
struct CodecChoice {
    uint32_t version{200};  // RAD's version number, with the packed bits of /V
    uint32_t marker{0};
    bool bink1{false};
    bool hdr{false};

    uint32_t slices{4};         // 2, 3, 4 or 8; small pictures get fewer
    uint32_t deblock_flags{0};  // DeblockFlags to set in the file
    uint32_t vaq_mode{0};       // 0 normal, 1 none, 2 light, 3 heavy
    uint32_t audio_flags{0};    // audio_flags of the sound tracks

    // RAD estimates the automatic data rate for Bink 2 by this number alone, so
    // also for Bink 1 with any slice, deblocking or VAQ switch.
    [[nodiscard]] bool bink2_data_rate() const noexcept {
        return version >= 200u;
    }

    // Float input is converted to Rec.2020 for this, and to Rec.709 otherwise.
    // Only differs from hdr for /V numbers whose slice code sets the HDR flag.
    [[nodiscard]] bool hdr_version() const noexcept {
        return (version & 0x3ffu) >= 270u;
    }
};

// RAD's switches for the codec version, slices, deblocking and quantization.
// Their order does not matter: a fixed one wins, whichever comes last.
class CodecSwitches {
public:
    // Adds /<name><text>: V, Slices, Bink1, Bink1Old, Bink2, Bink2HDR,
    // BinkAudio1Deprecated, BinkAudio11Deprecated, BinkAudio2, NoVAQ, LightVAQ,
    // HeavyVAQ, NoDeblock, NoDeblockUpDown or NoDeblockLeftRight. False when RAD
    // rejects it.
    [[nodiscard]] bool add(std::string_view name, std::string_view text);

    [[nodiscard]] CodecChoice choice() const noexcept;

private:
    enum Flag : uint32_t;

    uint32_t flags_{0};
    std::optional<int32_t> version_, slices_;  // the first one given counts
};

}  // namespace bink2
