#pragma once

#include "bink2/video/input_normalize.hpp"
#include "bink2/core/types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace bink2 {

// A frame as its file holds it: 8-bit pixels, or the floats of an OpenEXR file.
struct Picture {
    uint32_t width{0};
    uint32_t height{0};

    bool has_alpha{false};
    bool is_damaged{false};  // the pixels cannot be read; like RAD, a transparent black frame takes
                             // their place
    bool is_older{false};    // or, in a video, one of the pictures before
    bool has_unknown_pixels{false};  // or whatever RAD had in its memory, which are zeros here

    std::vector<uint8_t> bgra;
    std::optional<RadExrImage> exr;

    // What the memory of an OpenEXR picture held before, where the file gave no pixels. Black if
    // there is none.
    std::shared_ptr<Picture> older;
};

// Reads EXR, PNG, JPEG, TIFF, BMP and TGA files with exactly the pixels RAD gets
// from them, which other libraries often miss by a step or more. Binary PGM and
// PPM files work as well. Fails only if the format is unknown.
[[nodiscard]] Expected<Picture> read_picture(const std::string& path);

// Whether RAD's reader for the extension of the file, which is that of a picture, takes it.
// It comes before those of movies, and the one for JPEG finds a picture in some of them.
[[nodiscard]] bool is_named_picture(const std::string& path);

[[nodiscard]] std::vector<uint8_t> read_whole_file(const std::string& path);  // empty on failure

}  // namespace bink2
