#pragma once

#include "bink2/core/types.hpp"

#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace bink2 {

// A Y4M file the way RAD sees it through Media Foundation, which is GStreamer under
// Wine: 4:2:0, 4:2:2, or 4:4:4 with alpha, with 8 bits and without interlacing.
//
// The length isn't counted but estimated from the size of the file. Since the header
// counts too, there can be more frames than pictures, and RAD repeats the last picture.
class Y4mFile {
public:
    [[nodiscard]] static Expected<Y4mFile> open(const std::string& path);

    [[nodiscard]] uint32_t width() const noexcept {
        return width_;
    }

    [[nodiscard]] uint32_t height() const noexcept {
        return height_;
    }

    [[nodiscard]] uint32_t fps_num() const noexcept {
        return fps_num_;
    }

    [[nodiscard]] uint32_t fps_den() const noexcept {
        return fps_den_;
    }

    [[nodiscard]] uint32_t frame_count() const noexcept {
        return frame_count_;
    }

    // How many of the frames have a picture of their own.
    [[nodiscard]] size_t picture_count() const noexcept {
        return pictures_.size();
    }

    // The pixels of a picture in B, G, R, A order, without padding.
    [[nodiscard]] Expected<std::vector<uint8_t>> read_picture(size_t index);

private:
    enum class Layout : uint8_t {
        k420,
        k422,
        k444Alpha
    };

    [[nodiscard]] const char* parse_header(std::string_view line);
    [[nodiscard]] uint64_t picture_bytes() const noexcept;
    [[nodiscard]] std::string read_line(uint64_t at);
    [[nodiscard]] bool find_pictures(uint64_t at, uint64_t file_size);

    std::ifstream file_;
    std::vector<uint64_t> pictures_;  // where they start in the file
    Layout layout_{Layout::k420};
    uint32_t width_{0};
    uint32_t height_{0};
    uint32_t fps_num_{1};
    uint32_t fps_den_{1};
    uint64_t picture_time_{0};  // in nanoseconds
    uint32_t frame_count_{0};
};

}  // namespace bink2
