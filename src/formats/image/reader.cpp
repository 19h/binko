// Tells the picture formats apart in the way RAD does.
#include "bink2/formats/image_reader.hpp"

#include "formats/image/image_formats.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <system_error>
#include <utility>

namespace bink2 {
namespace {

using still::Bytes;

constexpr uint32_t kMaxSide = 0x4000;
constexpr size_t kMaxSearchedBytes = 12'500'000;
constexpr std::string_view kExr{"\x76\x2f\x31\x01", 4};

struct Format {
    bool (*read_header)(Bytes, still::Header&);
    bool (*load)(Bytes, const still::Header&, still::Pixels&);
};

constexpr Format kPng{still::read_png_header, still::load_png};
constexpr Format kTga{still::read_tga_header, still::load_tga};
constexpr Format kTiff{still::read_tiff_header, still::load_tiff};
constexpr Format kBmp{still::read_bmp_header, still::load_bmp};
constexpr Format kJpeg{still::read_jpeg_header, still::load_jpeg};

bool starts_with(Bytes b, std::string_view magic) noexcept {
    return b.size() >= magic.size() && std::memcmp(b.data(), magic.data(), magic.size()) == 0;
}

std::string lower_extension(const std::string& path) {
    const size_t dot = path.find_last_of("./\\");

    if (dot == std::string::npos || path[dot] != '.') {
        return {};
    }

    std::string extension = path.substr(dot);
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });

    return extension;
}

const Format* format_by_name(const std::string& path) {
    const std::string extension = lower_extension(path);

    if (extension == ".png") {
        return &kPng;
    }
    if (extension == ".tga") {
        return &kTga;
    }
    if (extension == ".tif" || extension == ".tiff") {
        return &kTiff;
    }
    if (extension == ".jpg" || extension == ".jpeg") {
        return &kJpeg;
    }

    return nullptr;
}

// Targa files have no signature, so everything unknown could be one.
const Format* format_by_content(Bytes b) noexcept {
    if (b.size() >= 8 && starts_with(b, "\x89PNG")) {
        return &kPng;
    }
    if (starts_with(b, "BM")) {
        return &kBmp;
    }
    if (starts_with(b, "\xff\xd8\xff")) {
        return &kJpeg;
    }
    if (starts_with(b, {"II\x2a\0", 4}) || starts_with(b, {"MM\0\x2a", 4})) {
        return &kTiff;
    }

    return &kTga;
}

// The first of these formats whose header fits.
const Format* first_format(
    std::initializer_list<const Format*> formats,
    Bytes b,
    still::Header& header) {
    for (const Format* const format : formats) {
        if (format == nullptr) {
            continue;
        }
        // RAD looks for a JPEG picture behind other data only in small files.
        if (format == &kJpeg && b.size() >= kMaxSearchedBytes && format_by_content(b) != &kJpeg) {
            continue;
        }

        header = {};
        if (format->read_header(b, header) && header.width != 0 && header.height != 0
            && header.width <= kMaxSide && header.height <= kMaxSide) {
            return format;
        }
    }

    return nullptr;
}

// The format RAD reads a file as: that of its name if the header fits, or else one that its
// contents suggest.
const Format* find_format(const std::string& path, Bytes b, still::Header& header) {
    return first_format({format_by_name(path), format_by_content(b), &kTga, &kJpeg}, b, header);
}

// Binary PGM and PPM files, which RAD does not know.
bool read_pnm(Bytes b, Picture& pic) {
    if (!starts_with(b, "P5") && !starts_with(b, "P6")) {
        return false;
    }

    const size_t channels = b[1] == '6' ? 3u : 1u;
    size_t p = 2;

    const auto number = [&]() -> uint32_t {
        while (p < b.size() && (b[p] == '#' || std::isspace(b[p]) != 0)) {
            if (b[p] == '#') {
                while (p < b.size() && b[p] != '\n') {
                    ++p;
                }
            } else {
                ++p;
            }
        }

        uint64_t v = 0;
        for (; p < b.size() && std::isdigit(b[p]) != 0; ++p) {
            v = std::min<uint64_t>(v * 10u + (b[p] - '0'), 1u << 24);
        }

        return static_cast<uint32_t>(v);
    };

    pic.width = number();
    pic.height = number();
    const uint32_t top = number();

    if (pic.width == 0 || pic.height == 0 || top == 0) {
        return false;
    }

    if (p < b.size() && std::isspace(b[p]) != 0) {
        ++p;
    }

    const size_t bytes = top > 255 ? 2u : 1u;
    const uint64_t pixels = uint64_t{pic.width} * pic.height;

    if (p + pixels * channels * bytes > b.size()) {
        return false;
    }

    pic.bgra.resize(pixels * 4u);

    const auto sample = [&](const uint8_t* q) {
        const uint32_t v = bytes == 1 ? q[0] : still::be16(q);
        return static_cast<uint8_t>(v * 255u / top);
    };

    const uint8_t* q = b.data() + p;
    for (size_t i = 0; i < pixels; ++i, q += channels * bytes) {
        pic.bgra[i * 4 + 0] = sample(q + (channels - 1) * bytes);
        pic.bgra[i * 4 + 1] = sample(q + channels / 2 * bytes);
        pic.bgra[i * 4 + 2] = sample(q);
        pic.bgra[i * 4 + 3] = 255;
    }

    return true;
}

std::unexpected<Error> bad_picture(const std::string& path, std::string_view reason) {
    return std::unexpected(Error{ErrorCode::UnsupportedFeature, path + ": " + std::string(reason)});
}

}  // namespace

std::vector<uint8_t> read_whole_file(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::vector<uint8_t> bytes;
    std::error_code unknown;
    const uintmax_t size = std::filesystem::file_size(path, unknown);
    const size_t first = unknown ? 65536 : static_cast<size_t>(size) + 1;  // one more finds the end

    // For a directory, read() fails, where a stream iterator would throw.
    while (file) {
        const size_t used = bytes.size();
        bytes.resize(used + std::max(used, first));
        file.read(
            reinterpret_cast<char*>(bytes.data() + used),
            static_cast<std::streamsize>(bytes.size() - used));
        bytes.resize(used + static_cast<size_t>(file.gcount()));
    }

    return bytes;
}

bool is_named_picture(const std::string& path) {
    const Format* const named = format_by_name(path);

    if (named == nullptr) {
        return false;
    }

    const std::vector<uint8_t> file = read_whole_file(path);
    still::Header header;

    return first_format({named, format_by_content(file)}, file, header) != nullptr;
}

Expected<Picture> read_picture(const std::string& path) {
    const std::vector<uint8_t> file = read_whole_file(path);
    const Bytes b(file);
    Picture pic;
    std::string reason = "Unsupported kind of file.";

    if (starts_with(b, kExr)) {
        RadExrImage image;

        if (rad_parse_exr(b.data(), b.size(), image, &reason)) {
            pic.width = image.width;
            pic.height = image.height;
            pic.has_alpha = image.has_alpha;
            pic.is_damaged = !image.is_loaded;
            pic.exr = std::move(image);

            return pic;
        }
    }

    still::Header header;
    const Format* const format = find_format(path, b, header);

    if (format == nullptr) {
        if (read_pnm(b, pic)) {
            return pic;
        }

        return bad_picture(path, reason);
    }

    pic.width = header.width;
    pic.height = header.height;
    pic.has_alpha = header.has_alpha;

    const size_t bytes = size_t{4} * header.width * header.height;
    pic.bgra.assign(bytes, 0);
    pic.is_damaged = !format->load(b, header, pic.bgra);
    if (pic.is_damaged) {
        pic.bgra.assign(bytes, 0);
    }

    return pic;
}

}  // namespace bink2
