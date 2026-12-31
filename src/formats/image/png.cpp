// PNG reader with the rules of RAD's picture library: gamma is ignored, 16-bit samples keep their
// high byte, and every checksum except that of the image data has to be right.

#include "formats/image/image_formats.hpp"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <zlib.h>

namespace bink2::still {
namespace {

enum ColorType : uint32_t {
    kGray = 0,
    kRgb = 2,
    kPalette = 3,
    kGrayAlpha = 4,
    kRgbAlpha = 6
};

struct Chunk {
    size_t at = 0;  // First byte of the contents; 0 means that the file has no such chunk.
    uint32_t size = 0;
};

struct Png {
    uint32_t width = 0;
    uint32_t height = 0;

    uint32_t depth = 0;
    uint32_t color = 0;
    uint32_t channels = 0;
    bool interlaced = false;

    Chunk pixels;
    Chunk palette;

    bool has_transparency = false;
    std::array<uint32_t, 3> key{};  // Transparent color, at the full depth of the file.
    std::array<uint8_t, 256> palette_alpha{};
    uint32_t palette_alpha_count = 0;

    [[nodiscard]] uint32_t bits_per_pixel() const noexcept {
        return depth * channels;
    }

    [[nodiscard]] size_t row_bytes(uint32_t pixels_wide) const noexcept {
        return (static_cast<size_t>(pixels_wide) * bits_per_pixel() + 7u) >> 3;
    }
};

struct Pass {
    uint32_t x;
    uint32_t x_step;
    uint32_t y;
    uint32_t y_step;
};

constexpr std::array<Pass, 7> kInterlaced{
    {{0, 8, 0, 8},
     {4, 8, 0, 8},
     {0, 4, 4, 8},
     {2, 4, 0, 4},
     {0, 2, 2, 4},
     {1, 2, 0, 2},
     {0, 1, 1, 2}}};
constexpr std::array<Pass, 1> kWhole{{{0, 1, 0, 1}}};

std::span<const Pass> passes(const Png& png) noexcept {
    if (png.interlaced) {
        return kInterlaced;
    }

    return kWhole;
}

uint32_t steps(uint32_t size, uint32_t start, uint32_t step) noexcept {
    return size > start ? (size - start + step - 1u) / step : 0u;
}

bool read_image_header(const uint8_t* p, Png& png) noexcept {
    png.width = be32(p);
    png.height = be32(p + 4);
    png.depth = p[8];
    png.color = p[9];
    png.interlaced = p[12] != 0;

    if (png.width == 0 || png.height == 0 || p[10] != 0 || p[11] != 0 || p[12] > 1) {
        return false;
    }

    const bool whole_bytes = png.depth == 8 || png.depth == 16;
    const bool packed = png.depth == 1 || png.depth == 2 || png.depth == 4;

    switch (png.color) {
        case kGray:
            png.channels = 1;
            return whole_bytes || packed;
        case kRgb:
            png.channels = 3;
            return whole_bytes;
        case kPalette:
            png.channels = 1;
            return png.depth == 8 || packed;
        case kGrayAlpha:
            png.channels = 2;
            return whole_bytes;
        case kRgbAlpha:
            png.channels = 4;
            return whole_bytes;
        default:
            return false;
    }
}

void read_transparency(Bytes contents, Png& png) noexcept {
    if (png.has_transparency || contents.size() > 256) {
        return;
    }

    png.has_transparency = true;
    if (png.color == kPalette) {
        std::copy(contents.begin(), contents.end(), png.palette_alpha.begin());
        png.palette_alpha_count = static_cast<uint32_t>(contents.size());

        return;
    }

    if (contents.size() < 2) {
        return;
    }

    png.key.fill(be16(contents.data()));
    if (png.color == kRgb && contents.size() >= 6) {
        png.key[1] = be16(contents.data() + 2);
        png.key[2] = be16(contents.data() + 4);
    }
}

bool parse(Bytes file, Png& png) {
    static constexpr uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};

    if (file.size() < 8 || std::memcmp(file.data(), kSignature, 8) != 0) {
        return false;
    }

    for (size_t at = 8;;) {
        if (at + 8 > file.size()) {
            return false;
        }

        const uint32_t length = be32(file.data() + at);
        const std::string_view type(reinterpret_cast<const char*>(file.data()) + at + 4, 4);
        at += 8;
        if (type == "IEND") {
            return true;
        }

        // The readers of some chunks go by the size that the chunk should have, not by its
        // length field.
        size_t used = length;
        if (type == "gAMA") {
            used = 4;
        } else if (type == "pHYs" || type == "oFFs") {
            used = 9;
        } else if (type == "sBIT") {
            used = png.color == kPalette ? 3u : png.channels;
        }

        if (at + used + 4 > file.size()) {
            return false;
        }

        const Bytes contents = file.subspan(at, used);
        if (type == "IDAT") {
            if (length > static_cast<uint32_t>(INT_MAX)) {
                return false;
            }
            if (png.pixels.at == 0) {
                png.pixels = {at, length};
            }
        } else if (type == "IHDR") {
            if (length != 13 || !read_image_header(contents.data(), png)) {
                return false;
            }
        } else if (type == "PLTE") {
            if (png.palette.at == 0) {
                png.palette = {at, length};
            }
        } else if (type == "tRNS") {
            read_transparency(contents, png);
        } else if (
            type != "gAMA" && type != "pHYs" && type != "oFFs" && type != "sBIT" && type != "tEXt"
            && type != "bKGD" && (type[0] & 0x20) == 0) {
            return false;
        }

        if (type != "IDAT") {
            const uLong sum = crc32(0, file.data() + at - 4, 4);
            if (crc32_z(sum, contents.data(), used) != be32(file.data() + at + used)) {
                return false;
            }
        }

        at += used + 4;
    }
}

// The contents of the first run of consecutive IDAT chunks.
bool join_pixel_chunks(Bytes file, const Png& png, std::vector<uint8_t>& joined) {
    if (png.pixels.at == 0) {
        return false;
    }

    size_t at = png.pixels.at;

    for (uint32_t length = png.pixels.size;;) {
        if (at + length > file.size()) {
            return false;
        }

        joined.insert(
            joined.end(),
            file.begin() + static_cast<ptrdiff_t>(at),
            file.begin() + static_cast<ptrdiff_t>(at + length));
        at += static_cast<size_t>(length) + 4;

        if (at + 8 > file.size() || std::memcmp(file.data() + at + 4, "IDAT", 4) != 0) {
            return true;
        }

        length = be32(file.data() + at);
        at += 8;
    }
}

bool inflate_exactly(const std::vector<uint8_t>& packed, std::vector<uint8_t>& out) {
    z_stream stream{};
    if (inflateInit(&stream) != Z_OK) {
        return false;
    }

    stream.next_in = const_cast<Bytef*>(packed.data());
    stream.next_out = out.data();
    size_t in_left = packed.size();
    size_t out_left = out.size();
    int status = Z_OK;

    while (status == Z_OK) {
        if (stream.avail_in == 0) {
            stream.avail_in = static_cast<uInt>(std::min<size_t>(in_left, 1u << 30));
            in_left -= stream.avail_in;
        }
        if (stream.avail_out == 0) {
            stream.avail_out = static_cast<uInt>(std::min<size_t>(out_left, 1u << 30));
            out_left -= stream.avail_out;
        }
        status = inflate(&stream, Z_NO_FLUSH);
    }

    const bool complete = status == Z_STREAM_END && stream.avail_out == 0 && out_left == 0;
    inflateEnd(&stream);

    return complete;
}

uint8_t paeth(int left, int up, int corner) noexcept {
    const int guess = left + up - corner;
    const int a = std::abs(guess - left);
    const int b = std::abs(guess - up);
    const int c = std::abs(guess - corner);

    return static_cast<uint8_t>(a <= b && a <= c ? left : b <= c ? up : corner);
}

void undo_filter(
    uint8_t filter,
    uint8_t* row,
    const uint8_t* above,
    size_t bytes,
    size_t distance) noexcept {
    for (size_t i = 0; i < bytes; ++i) {
        const uint8_t left = i >= distance ? row[i - distance] : uint8_t{0};
        const uint8_t up = above != nullptr ? above[i] : uint8_t{0};
        const uint8_t corner = above != nullptr && i >= distance ? above[i - distance] : uint8_t{0};

        switch (filter) {
            case 1:
                row[i] = static_cast<uint8_t>(row[i] + left);
                break;
            case 2:
                row[i] = static_cast<uint8_t>(row[i] + up);
                break;
            case 3:
                row[i] = static_cast<uint8_t>(row[i] + (left + up) / 2);
                break;
            case 4:
                row[i] = static_cast<uint8_t>(row[i] + paeth(left, up, corner));
                break;
            default:
                return;  // Unknown filters count as none.
        }
    }
}

using Palette = std::array<std::array<uint8_t, 4>, 256>;

Palette read_palette(Bytes file, const Png& png) noexcept {
    Palette palette{};
    const size_t count = std::min<size_t>(png.palette.size / 3u, 256);

    for (size_t i = 0; i < 256; ++i) {
        if (i < count) {
            const uint8_t* const p = file.data() + png.palette.at + i * 3;
            palette[i] = {p[2], p[1], p[0], 0};
        }
        palette[i][3] = i < png.palette_alpha_count ? png.palette_alpha[i] : uint8_t{255};
    }

    return palette;
}

// Expands `count` pixels of a row to BGRA, `out_step` bytes apart.
void expand_row(
    const Png& png,
    const Palette& palette,
    const uint8_t* row,
    uint32_t count,
    uint8_t* out,
    size_t out_step) noexcept {
    const uint32_t channels = png.channels;

    if (png.depth < 8 || png.color == kPalette) {
        const uint32_t top = (1u << png.depth) - 1u;

        for (uint32_t i = 0; i < count; ++i, out += out_step) {
            const size_t bit = static_cast<size_t>(i) * png.depth;
            const uint32_t v = (row[bit >> 3] >> (8u - png.depth - (bit & 7u))) & top;

            if (png.color == kPalette) {
                std::copy(palette[v].begin(), palette[v].end(), out);
            } else {
                out[0] = out[1] = out[2] = static_cast<uint8_t>(v * (255u / top));
                out[3] = png.has_transparency && v == png.key[0] ? uint8_t{0} : uint8_t{255};
            }
        }

        return;
    }

    const size_t bytes = png.depth / 8u;
    const bool has_alpha = (png.color & 4u) != 0;
    const uint32_t colors = has_alpha ? channels - 1u : channels;

    for (uint32_t i = 0; i < count; ++i, row += channels * bytes, out += out_step) {
        out[0] = row[(colors - 1u) * bytes];
        out[1] = row[(colors / 2u) * bytes];
        out[2] = row[0];
        if (has_alpha) {
            out[3] = row[colors * bytes];
            continue;
        }

        bool is_key = png.has_transparency;
        for (uint32_t c = 0; c < colors && is_key; ++c) {
            is_key = (bytes == 1 ? uint32_t{row[c]} : be16(row + c * 2)) == png.key[c];
        }

        out[3] = is_key ? uint8_t{0} : uint8_t{255};
    }
}

}  // namespace

bool read_png_header(Bytes file, Header& header) {
    Png png;

    if (!parse(file, png)) {
        return false;
    }

    header = {png.width, png.height, (png.color & 4u) != 0 || png.has_transparency};

    return true;
}

bool load_png(Bytes file, const Header&, Pixels& out) {
    Png png;
    std::vector<uint8_t> packed;

    if (!parse(file, png) || !join_pixel_chunks(file, png, packed)) {
        return false;
    }

    size_t total = 0;

    for (const Pass& pass : passes(png)) {
        const uint32_t wide = steps(png.width, pass.x, pass.x_step);
        if (wide != 0) {
            total += (png.row_bytes(wide) + 1u) * steps(png.height, pass.y, pass.y_step);
        }
    }

    std::vector<uint8_t> rows(total);

    if (!inflate_exactly(packed, rows)) {
        return false;
    }

    const Palette palette = read_palette(file, png);
    const size_t distance = std::max<size_t>(png.bits_per_pixel() / 8u, 1u);
    uint8_t* row = rows.data();

    for (const Pass& pass : passes(png)) {
        const uint32_t wide = steps(png.width, pass.x, pass.x_step);
        if (wide == 0) {
            continue;
        }

        const size_t bytes = png.row_bytes(wide);
        const uint8_t* above = nullptr;

        for (uint32_t y = pass.y; y < png.height; y += pass.y_step, row += bytes + 1u) {
            undo_filter(row[0], row + 1, above, bytes, distance);
            above = row + 1;
            expand_row(
                png,
                palette,
                row + 1,
                wide,
                out.data() + (static_cast<size_t>(y) * png.width + pass.x) * 4u,
                size_t{4} * pass.x_step);
        }
    }

    return true;
}

}  // namespace bink2::still
