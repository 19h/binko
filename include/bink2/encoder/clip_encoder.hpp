#pragma once

#include "bink2/encoder/clip_sound.hpp"
#include "bink2/encoder/codec_switch.hpp"
#include "bink2/encoder/filter_switch.hpp"
#include "bink2/video/frame_list.hpp"
#include "bink2/video/input_normalize.hpp"
#include "bink2/encoder/rate_switch.hpp"
#include "bink2/core/switch_value.hpp"
#include "bink2/core/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace bink2 {

// The settings of RAD's Bink command. The defaults are RAD's.
struct ClipEncodeOptions {
    CodecChoice codec = CodecSwitches{}.choice();

    double quality{0.0};  // /DataRateByQuality; 0 encodes for a data rate
    RateSwitches rates;
    uint32_t key_rate{0};
    uint32_t key_frame_every{0};  // 0 = only the first and the listed frames

    FrameList include;
    RadFrameRate force_rate;
    RadFrameRate adjust_rate;  // num 0 = not given

    FilterSwitches filters;
    bool use_alpha{false};  // of the input, if it has any
    RadInputOptions alpha;
    uint32_t nits{0};  // 0 measures an OpenEXR clip
    bool force_rec709{false};

    bool use_sound{true};
    // encode_clip fills in what depends on the pictures.
    ClipSoundOptions sound;
    // Takes the place of the sound of the input.
    std::optional<ClipSoundSource> extra_sound;

    std::string text;     // /Text
    uint32_t threads{0};  // /CPUs; 0: enough, see ClipSource::use_rad_threads

    // For tests of the codecs: Y, Cr and Cb planes that replace the pictures of
    // the input, and alpha planes for either of them.
    std::vector<uint8_t> raw_planes;
    std::vector<uint8_t> raw_alpha;
};

struct EncodedClip {
    std::vector<uint8_t> file;
    uint32_t marker{0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t frame_count{0};

    // Problems that RAD asks about or passes over in silence.
    std::vector<std::string> warnings;
};

// Encodes an input of open_clip() to a Bink file, byte for byte as RAD's encoder
// does. InvalidArgument means that the settings do not fit the input.
[[nodiscard]] Expected<EncodedClip> encode_clip(
    const std::string& input,
    ClipEncodeOptions options);

}  // namespace bink2
