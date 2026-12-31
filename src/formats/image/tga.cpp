// Targa reader with the rules of RAD's picture library: 16-bit colors have no alpha,
// right-to-left files are not mirrored, and a file that ends early keeps the rows it has.

#include "formats/image/image_formats.hpp"

#include <algorithm>
#include <cstring>

namespace bink2::still {
namespace {

constexpr size_t kHeaderBytes = 18;

struct Tga {
    uint32_t kind = 0;  // 1 = palette, 2 = colors, 3 = gray.
    bool packed = false;
    bool top_down = false;
    bool has_alpha = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pixel_bytes = 0;
    size_t palette_at = 0;
    uint32_t palette_count = 0;
    uint32_t palette_entry_bytes = 0;
    uint32_t palette_bits = 0;
    size_t pixels_at = 0;
};

bool parse(Bytes file, Tga& tga) noexcept {
    if (file.size() < kHeaderBytes) {
        return false;
    }

    const uint8_t* const p = file.data();
    const uint8_t map = p[1];
    const uint8_t type = p[2];
    const uint8_t bits = p[16];
    const uint8_t descriptor = p[17];

    if (type < 1 || type > 11) {
        return false;
    }

    tga.kind = type & 7u;
    tga.packed = type >= 9;
    tga.width = le16(p + 12);
    tga.height = le16(p + 14);
    tga.pixel_bytes = bits / 8u;
    tga.top_down = (descriptor & 0x20u) != 0;
    tga.has_alpha = bits == 32 && (descriptor & 0xFu) != 0;

    if (tga.kind < 1 || tga.kind > 3 || (descriptor & 0xC0u) != 0 || tga.width == 0
        || tga.height == 0) {
        return false;
    }
    if (bits != 8 && bits != 16 && bits != 24 && bits != 32) {
        return false;
    }
    if ((tga.kind == 2) == (bits == 8)) {
        return false;
    }
    if (tga.kind == 1 && map != 1) {
        return false;
    }

    tga.pixels_at = tga.palette_at = kHeaderBytes + p[0];
    tga.palette_count = le16(p + 5);
    tga.palette_bits = p[7];
    tga.palette_entry_bytes = (tga.palette_bits + 7u) / 8u;

    if (map != 0) {
        tga.pixels_at += static_cast<size_t>(tga.palette_count) * tga.palette_entry_bytes;
    }

    return true;
}

using Palette = std::array<std::array<uint8_t, 3>, 256>;

Palette read_palette(Bytes file, const Tga& tga) noexcept {
    Palette palette{};
    const size_t count = std::min<size_t>(tga.palette_count, 256);
    const size_t step = tga.palette_bits == 24 ? 3u : tga.palette_bits == 32 ? 4u : 2u;
    const auto byte = [&](size_t i) {
        const size_t at = tga.palette_at + i;
        return i < count * tga.palette_entry_bytes && at < file.size() ? file[at] : uint8_t{0};
    };

    for (size_t i = 0; i < count; ++i) {
        if (step == 2) {
            const uint32_t v = byte(i * 2) | (uint32_t{byte(i * 2 + 1)} << 8);

            palette[i] = {
                static_cast<uint8_t>(8u * v),
                static_cast<uint8_t>((v >> 2) & 0xF8u),
                static_cast<uint8_t>((v >> 7) & 0xF8u)};
        } else {
            palette[i] = {byte(i * step), byte(i * step + 1), byte(i * step + 2)};
        }
    }

    return palette;
}

// Unpacks one row and returns the bytes used. Packets may go on into the next row: the packet
// header is then rewritten in the input to describe what is left of it.
size_t unpack_row(
    uint8_t* in,
    size_t in_size,
    uint8_t* out,
    int pixels,
    size_t pixel_bytes) noexcept {
    size_t at = 0;

    for (int left = pixels; left > 0;) {
        const size_t head = at;

        if (head + 1u + 128u * pixel_bytes > in_size) {
            return in_size;
        }

        const bool run = (in[head] & 0x80u) != 0;
        const int length = (in[head] & 0x7F) + 1;
        const int count = std::min(length, left);
        left -= length;
        const uint8_t rest = static_cast<uint8_t>((run ? 0x80 : 0) | ((-left - 1) & 0x7F));

        for (int i = 0; i < count; ++i, out += pixel_bytes) {
            std::memcpy(
                out,
                in + head + 1 + (run ? 0u : static_cast<size_t>(i) * pixel_bytes),
                pixel_bytes);
        }

        if (left >= 0) {
            at = head + 1u + (run ? 1u : static_cast<size_t>(count)) * pixel_bytes;
        } else {
            at = run ? head : head + static_cast<size_t>(count) * pixel_bytes;
            in[at] = rest;
        }
    }

    return at;
}

void expand_row(const Tga& tga, const Palette& palette, const uint8_t* in, uint8_t* out) noexcept {
    const auto widen = [](uint32_t v) {
        return static_cast<uint8_t>(((v & 31u) << 3) | ((v & 31u) >> 2));
    };

    for (uint32_t x = 0; x < tga.width; ++x, in += tga.pixel_bytes, out += 4) {
        out[3] = tga.has_alpha ? in[3] : uint8_t{255};
        if (tga.pixel_bytes >= 3) {
            std::copy_n(in, 3, out);
        } else if (tga.pixel_bytes == 2) {
            const uint32_t v = le16(in);

            out[0] = widen(v);
            out[1] = widen(v >> 5);
            out[2] = widen(v >> 10);
        } else if (tga.kind == 1) {
            std::copy(palette[in[0]].begin(), palette[in[0]].end(), out);
        } else {
            out[0] = out[1] = out[2] = in[0];
        }
    }
}

}  // namespace

bool read_tga_header(Bytes file, Header& header) {
    Tga tga;
    if (!parse(file, tga)) {
        return false;
    }

    header = {tga.width, tga.height, tga.has_alpha};

    return true;
}

bool load_tga(Bytes file, const Header&, Pixels& out) {
    Tga tga;
    if (!parse(file, tga) || file.size() <= tga.pixels_at) {
        return false;
    }

    const Palette palette = tga.kind == 1 ? read_palette(file, tga) : Palette{};
    // RAD lets rows run this far past the end of the file, where it reads zeros. The rest of the
    // padding only keeps the unpacking of the first row beyond that inside the buffer.
    const size_t row_slack = size_t{4} * tga.width;
    const size_t end = file.size() - tga.pixels_at + row_slack;
    std::vector<uint8_t> data(end + 2u * row_slack + 1024u);
    std::copy(file.begin() + static_cast<ptrdiff_t>(tga.pixels_at), file.end(), data.begin());
    std::vector<uint8_t> unpacked(row_slack);

    size_t at = 0;
    for (uint32_t y = 0; y < tga.height; ++y) {
        const uint8_t* row = data.data() + at;
        if (tga.packed) {
            at += unpack_row(
                data.data() + at,
                data.size() - at,
                unpacked.data(),
                static_cast<int>(tga.width),
                tga.pixel_bytes);
            row = unpacked.data();
        } else {
            at += static_cast<size_t>(tga.width) * tga.pixel_bytes;
        }

        if (at > end) {
            break;
        }

        const uint32_t to = tga.top_down ? y : tga.height - 1u - y;
        expand_row(tga, palette, row, out.data() + static_cast<size_t>(to) * tga.width * 4u);
    }

    return true;
}

}  // namespace bink2::still
