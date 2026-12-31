#include "bink2/c_encoder.h"

#include "bink2/encoder/clip_encoder.hpp"
#include "bink2/encoder/encode_options.hpp"

#include <exception>
#include <string>
#include <utility>
#include <vector>

struct Bink2EncodedClip {
    bink2::EncodedClip clip;
};

namespace {

thread_local std::string g_error;

bink2::Expected<bink2::EncodedClip> encode(
    const char* input,
    const char* const* options,
    uint32_t num_options) {
    const auto invalid = [](const char* message) {
        return std::unexpected(bink2::Error{bink2::ErrorCode::InvalidArgument, message});
    };

    if (input == nullptr) {
        return invalid("No input.");
    }
    if (options == nullptr && num_options != 0) {
        return invalid("No options.");
    }

    std::vector<std::string> arguments;
    arguments.reserve(num_options);
    for (uint32_t i = 0; i < num_options; ++i) {
        if (options[i] == nullptr) {
            return invalid("An option is NULL.");
        }
        arguments.emplace_back(options[i]);
    }

    auto parsed = bink2::parse_encode_options(arguments);
    if (!parsed) {
        return std::unexpected(std::move(parsed.error()));
    }
    if (parsed->wants_help) {
        return invalid("--help is not a setting.");
    }

    return bink2::encode_with_options(input, std::move(*parsed));
}

}  // namespace

extern "C" {

Bink2EncodedClip* bink2_encode(
    const char* input,
    const char* const* options,
    uint32_t num_options) {
    // No exception, e.g. for a lack of memory, may reach a caller in C.
    try {
        g_error.clear();
        auto clip = encode(input, options, num_options);
        if (clip) {
            return new Bink2EncodedClip{std::move(*clip)};
        }
        g_error = std::move(clip.error().message);
    } catch (const std::exception& e) {
        g_error = e.what();
    }

    return nullptr;
}

void bink2_encoded_free(Bink2EncodedClip* clip) {
    delete clip;
}

const char* bink2_encode_get_error(void) {
    return g_error.c_str();
}

const char* bink2_encode_help(void) {
    return bink2::encode_options_help();
}

const void* bink2_encoded_data(const Bink2EncodedClip* clip) {
    return clip != nullptr ? clip->clip.file.data() : nullptr;
}

size_t bink2_encoded_size(const Bink2EncodedClip* clip) {
    return clip != nullptr ? clip->clip.file.size() : 0;
}

uint32_t bink2_encoded_width(const Bink2EncodedClip* clip) {
    return clip != nullptr ? clip->clip.width : 0;
}

uint32_t bink2_encoded_height(const Bink2EncodedClip* clip) {
    return clip != nullptr ? clip->clip.height : 0;
}

uint32_t bink2_encoded_total_frames(const Bink2EncodedClip* clip) {
    return clip != nullptr ? clip->clip.frame_count : 0;
}

const char* bink2_encoded_warning(const Bink2EncodedClip* clip, uint32_t index) {
    return clip != nullptr && index < clip->clip.warnings.size()
        ? clip->clip.warnings[index].c_str()
        : nullptr;
}

}  // extern "C"
