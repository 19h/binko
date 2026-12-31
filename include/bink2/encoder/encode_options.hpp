#pragma once

#include "bink2/encoder/clip_encoder.hpp"
#include "bink2/core/types.hpp"

#include <span>
#include <string>

namespace bink2 {

struct ParsedEncodeOptions {
    ClipEncodeOptions options;
    bool wants_help{false};
    bool text_is_command_line{false};  // "--text -", RAD's bare /Text
    // "--mix": the input is a Bink file whose sound changes, see mix_sound(). Only
    // the sound options and the forced frame rate count.
    bool is_mix{false};
};

// Reads options such as {"--bink2", "--data-rate", "250000"}, as the bink2_encode
// tool and the C interface take them, and the files that they name.
// InvalidArgument is a wrong option; other errors are about the files.
[[nodiscard]] Expected<ParsedEncodeOptions> parse_encode_options(
    std::span<const std::string> arguments);

// Does what the options ask for: encode_clip() or mix_sound().
[[nodiscard]] Expected<EncodedClip> encode_with_options(
    const std::string& input,
    ParsedEncodeOptions parsed);

// One line for every option.
[[nodiscard]] const char* encode_options_help() noexcept;

}  // namespace bink2
