// Media Foundation reads these files for RAD. The rules are those of Wine 10, whose Media
// Foundation uses GStreamer (1.28).
#include "bink2/formats/y4m_reader.hpp"

#include "bink2/video/input_normalize.hpp"
#include "formats/common/media_time.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>

namespace bink2 {
namespace {

constexpr size_t kMaxLine = 128;  // of the header and of the line before a picture, with its end
constexpr uint64_t kMinFile = 128;
constexpr int64_t kMaxSide = 32767;

std::unexpected<Error> bad_file(std::string message) {
    return std::unexpected(Error{ErrorCode::UnsupportedFeature, std::move(message)});
}

// Takes a number from the front as strtol does.
std::optional<int64_t> take_number(std::string_view& text) {
    text.remove_prefix(std::min(text.find_first_not_of(" \t\n\v\f\r"), text.size()));
    const bool is_negative = text.starts_with('-');
    if (is_negative || text.starts_with('+')) {
        text.remove_prefix(1);
    }
    if (text.empty() || text[0] < '0' || text[0] > '9') {
        return std::nullopt;
    }

    int64_t value = 0;
    for (; !text.empty() && text[0] >= '0' && text[0] <= '9'; text.remove_prefix(1)) {
        const int digit = text[0] - '0';
        value = value > (INT64_MAX - digit) / 10 ? INT64_MAX : 10 * value + digit;
    }

    return is_negative ? -value : value;
}

// Two numbers as scanf's "%d:%d" reads them, which keeps the lower 32 bits.
std::optional<std::pair<int32_t, int32_t>> take_ratio(std::string_view text) {
    const auto first = take_number(text);
    if (!first || !text.starts_with(':')) {
        return std::nullopt;
    }
    text.remove_prefix(1);

    const auto second = take_number(text);
    if (!second) {
        return std::nullopt;
    }
    const auto low = [](int64_t v) {
        return static_cast<int32_t>(static_cast<uint32_t>(v));
    };

    return std::pair(low(*first), low(*second));
}

// The colors that GStreamer knows. It refuses a file as soon as it meets another one, but it
// goes on with those that RAD can't use.
bool is_known_color(std::string_view name) noexcept {
    static constexpr std::string_view kNames[] = {
        "420",
        "420jpeg",
        "420mpeg2",
        "420paldv",
        "420p10",
        "420p12",
        "411",
        "422",
        "422p10",
        "422p12",
        "444",
        "444p10",
        "444p12",
        "444alpha",
        "mono",
        "mono10",
        "mono16"};

    return std::ranges::find(kNames, name) != std::end(kNames);
}

}  // namespace

// Returns what is wrong, or null. The last field of a kind counts.
const char* Y4mFile::parse_header(std::string_view line) {
    constexpr std::string_view kStart = "YUV4MPEG2 ";
    if (!line.starts_with(kStart)) {
        return "Invalid Y4M header.";
    }
    line.remove_prefix(kStart.size());
    if (std::ranges::any_of(line, [](char c) {
            return static_cast<uint8_t>(c) >= 0x80;
        })) {
        return "The Y4M header isn't plain ASCII.";
    }

    int64_t width = 0;
    int64_t height = 0;
    std::pair<int32_t, int32_t> rate{0, 1};
    char interlacing = 'p';
    std::string_view colors = "420";

    while (!line.empty()) {
        const std::string_view field = line.substr(0, line.find(' '));
        line.remove_prefix(std::min(field.size() + 1, line.size()));
        if (field.empty()) {
            continue;
        }

        std::string_view value = field.substr(1);
        switch (field[0]) {
            case 'W':
            case 'H':
                if (const auto side = take_number(value); side.value_or(0) != 0) {
                    (field[0] == 'W' ? width : height) = *side;
                } else {
                    return "Invalid size in the Y4M header.";
                }
                break;
            case 'F':
                if (const auto ratio = take_ratio(value)) {
                    rate = *ratio;
                } else {
                    return "Invalid frame rate in the Y4M header.";
                }
                break;
            case 'A':
                if (!take_ratio(value)) {
                    return "Invalid pixel shape in the Y4M header.";
                }
                break;
            case 'I':
                if (value.empty()) {
                    return "Invalid interlacing in the Y4M header.";
                }
                interlacing = value[0];
                break;
            case 'C':
                if (!is_known_color(value)) {
                    return "Unknown colors in the Y4M header.";
                }
                colors = value;
                break;
            default:
                break;
        }
    }

    if (colors == "420" || colors == "420jpeg" || colors == "420mpeg2" || colors == "420paldv") {
        layout_ = Layout::k420;
    } else if (colors == "422") {
        layout_ = Layout::k422;
    } else if (colors == "444alpha") {
        layout_ = Layout::k444Alpha;
    } else {
        return "Only Y4M files with 4:2:0, 4:2:2 or 4:4:4 with alpha and 8 bits are supported.";
    }
    if (width <= 0 || height <= 0 || width > kMaxSide || height > kMaxSide) {
        return "Invalid size in the Y4M header.";
    }
    // RAD refuses them too, except for 4:2:2, where GStreamer makes two frames of each.
    if (interlacing != 'p' && interlacing != '?') {
        return "Interlaced Y4M files are not supported.";
    }

    if (rate.second == 0) {
        rate.second = 1;
    }
    if (rate.first == 0 && rate.second > 0) {
        rate = {1, 1};
    }
    if (rate.first == 0 || (rate.first < 0) != (rate.second < 0)) {
        return "Invalid frame rate in the Y4M header.";
    }
    width_ = static_cast<uint32_t>(width);
    height_ = static_cast<uint32_t>(height);
    fps_num_ = static_cast<uint32_t>(std::abs(int64_t{rate.first}));
    fps_den_ = static_cast<uint32_t>(std::abs(int64_t{rate.second}));
    if (fps_num_ > INT32_MAX || fps_den_ > INT32_MAX) {
        return "Invalid frame rate in the Y4M header.";
    }
    // With two negative numbers, the rate is right, but every picture takes a second.
    picture_time_ = rate.first < 0 ? kSecond : kSecond * fps_den_ / fps_num_;

    return nullptr;
}

uint64_t Y4mFile::picture_bytes() const noexcept {
    const uint64_t luma = uint64_t{width_} * height_;
    const uint64_t half_row = (width_ + 1u) / 2u;

    switch (layout_) {
        case Layout::k422:
            return luma + 2u * half_row * height_;
        case Layout::k444Alpha:
            return 4u * luma;
        default:
            return luma + 2u * half_row * ((height_ + 1u) / 2u);
    }
}

// The line that starts there with its end, or nothing if it's cut or too long. A zero ends
// it as well, but only if the end of the line isn't too far away.
std::string Y4mFile::read_line(uint64_t at) {
    std::string line(kMaxLine, '\0');
    file_.clear();
    file_.seekg(static_cast<std::streamoff>(at));
    file_.read(line.data(), static_cast<std::streamsize>(line.size()));
    line.resize(static_cast<size_t>(file_.gcount()));

    const size_t end = line.find('\n');
    line.resize(end == std::string::npos ? 0 : std::min(end, line.find('\0')) + 1);

    return line;
}

// Finds the pictures that are complete. Returns whether everything between them is right,
// too; a picture that the end of the file cuts is.
bool Y4mFile::find_pictures(uint64_t at, uint64_t file_size) {
    while (at < file_size) {
        const std::string line = read_line(at);
        if (!line.starts_with("FRAME")) {
            return false;
        }
        at += line.size();
        if (at + picture_bytes() > file_size) {
            return true;
        }
        pictures_.push_back(at);
        at += picture_bytes();
    }

    return true;
}

Expected<Y4mFile> Y4mFile::open(const std::string& path) {
    Y4mFile y4m;
    y4m.file_.open(path, std::ios::binary | std::ios::ate);
    if (!y4m.file_) {
        return bad_file("Cannot open the file.");
    }

    const auto file_size = static_cast<uint64_t>(y4m.file_.tellg());
    std::string header = y4m.read_line(0);
    const size_t header_size = header.size();
    if (header.empty()) {
        return bad_file("Invalid Y4M header.");
    }
    header.pop_back();
    if (const char* const message = y4m.parse_header(header)) {
        return bad_file(message);
    }
    if (file_size < kMinFile) {
        return bad_file("The Y4M file is too short.");
    }

    const bool is_right = y4m.find_pictures(header_size, file_size);
    if (y4m.pictures_.empty()) {
        return bad_file("The Y4M file has no pictures.");
    }
    const uint64_t pictures = y4m.pictures_.size();
    // GStreamer reads about 1.5 seconds ahead. RAD can't open the file if that part is damaged.
    const uint64_t read =
        y4m.picture_time_ == kSecond ? 1 : scale(3, y4m.fps_num_, uint64_t{2} * y4m.fps_den_);
    if (!is_right && pictures < std::max<uint64_t>(read, 1u)) {
        return bad_file("The Y4M file is damaged after picture " + std::to_string(pictures) + ".");
    }

    // GStreamer takes the average size of a frame. If the lines before the pictures have
    // different lengths, it depends on its timing how many frames it has seen by then.
    const uint64_t last_end = y4m.pictures_.back() + y4m.picture_bytes();
    const uint64_t length = scale(file_size, pictures * y4m.picture_time_, last_end - header_size);
    // Media Foundation's clock is signed, but RAD's arithmetic isn't, and it has only 64 bits.
    // More than 292 years give a wrong number of frames therefore.
    const auto ticks = static_cast<uint64_t>(static_cast<int64_t>(length) / kTick);
    const uint64_t frames = ticks * y4m.fps_num_ / (uint64_t{kSecond / kTick} * y4m.fps_den_);
    if (frames == 0) {
        return bad_file("The Y4M file is too short for a single frame.");
    }
    y4m.frame_count_ = static_cast<uint32_t>(std::min<uint64_t>(frames, UINT32_MAX));

    return y4m;
}

Expected<std::vector<uint8_t>> Y4mFile::read_picture(size_t index) {
    std::vector<uint8_t> planes(static_cast<size_t>(picture_bytes()));
    // GStreamer's converter only drops the last row when it needs one further up, so that
    // the first of several pictures with a single row stays. It doesn't convert 4:2:0.
    if (height_ == 1 && layout_ != Layout::k420) {
        index = 0;
    }
    file_.clear();
    file_.seekg(static_cast<std::streamoff>(pictures_.at(index)));
    if (!file_.read(
            reinterpret_cast<char*>(planes.data()),
            static_cast<std::streamsize>(planes.size()))) {
        return bad_file("Cannot read a picture.");
    }

    const uint32_t stride = 4u * width_;
    const uint32_t half_row = (width_ + 1u) / 2u;
    const size_t luma = size_t{width_} * height_;
    const uint8_t* const y = planes.data();
    const uint8_t* const cb = y + luma;
    std::vector<uint8_t> bgra(4u * luma);

    switch (layout_) {
        case Layout::k420:
            convert_i420_to_bgra_rad(
                y,
                cb,
                cb + size_t{half_row} * ((height_ + 1u) / 2u),
                width_,
                height_,
                width_,
                half_row,
                bgra.data(),
                stride);
            break;
        case Layout::k422: {
            const size_t chroma = size_t{half_row} * height_;
            std::vector<uint8_t> packed(4u * chroma);
            for (size_t row = 0; row < height_; ++row) {
                for (size_t x = 0; x < width_; ++x) {
                    packed[4u * row * half_row + 2u * x] = y[row * width_ + x];
                }
            }

            for (size_t i = 0; i < chroma; ++i) {
                packed[4u * i + 1u] = cb[i];
                packed[4u * i + 3u] = cb[chroma + i];
            }

            convert_packed422_to_bgra_rad(
                packed.data(),
                4u * half_row,
                false,
                width_,
                height_,
                bgra.data(),
                stride);
            break;
        }
        case Layout::k444Alpha:
            convert_yuva444_to_bgra_rad(
                y,
                cb,
                cb + luma,
                cb + 2u * luma,
                width_,
                height_,
                bgra.data());
            break;
    }

    return bgra;
}

}  // namespace bink2
