#include "random_prores.hpp"

#include "random.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>

namespace prores {
namespace {

class FrameWriter {
public:
    explicit FrameWriter(uint64_t seed)
        : r_(seed) {
    }

    Frame make() {
        Frame f;

        f.is_old = r_.chance(0.05);
        f.chroma = r_.chance(0.02) ? r_.below(2) : 2 + r_.below(2);
        f.interlace = r_.chance(0.7) ? 0 : r_.chance(0.05) ? 3 : 1 + r_.below(2);
        f.alpha = f.is_old || r_.chance(0.5) ? 0 : r_.chance(0.1) ? r_.below(16) : 1 + r_.below(2);

        uint32_t width = 1 + r_.below(r_.chance(0.2) ? 400 : 100);
        const uint32_t height = 1 + r_.below(r_.chance(0.2) ? 200 : 60);
        if (r_.chance(0.6)) {
            width = (width + 15) / 16 * 16;  // RAD can't read all others
        }
        f.width = width;
        f.height = height;
        if (r_.chance(0.3)) {
            f.width += r_.below(40);
        }
        if (r_.chance(0.1)) {
            f.height += r_.below(40);
        }
        if (r_.chance(0.02)) {
            f.width = 1 + r_.below(width);
        }

        put32(f.bytes, 0);
        if (f.is_old) {
            put_old_header(f, width, height);
        } else {
            put_header(f, width, height);
        }

        const uint32_t fields = f.interlace == 0 ? 1 : 2;
        for (uint32_t i = 0; i < fields; ++i) {
            const bool is_top = f.interlace == 0 || (i == 0) == (f.interlace == 1);
            put_picture(f, width, fields == 1 ? height : is_top ? (height + 1) / 2 : height / 2);
        }
        set_size(f.bytes, f.bytes.size());
        f.is_damaged = r_.chance(0.3);
        if (f.is_damaged) {
            damage(f.bytes);
        }

        return f;
    }

private:
    using Bytes = std::vector<uint8_t>;

    static void put16(Bytes& out, size_t v) {
        out.push_back(static_cast<uint8_t>(v >> 8));
        out.push_back(static_cast<uint8_t>(v));
    }

    static void put32(Bytes& out, size_t v) {
        put16(out, v >> 16);
        put16(out, v & 0xFFFF);
    }

    static void set_size(Bytes& out, size_t size) {
        for (size_t i = 0; i < std::min<size_t>(4, out.size()); ++i) {
            out[i] = static_cast<uint8_t>(size >> (24 - 8 * i));
        }
    }

    [[nodiscard]] uint8_t matrix() {
        return r_.pick<uint8_t>({0, 1, 2, 5, 6, 9});
    }

    void put_header(Frame& f, uint32_t width, uint32_t height) {
        Bytes& out = f.bytes;
        out.insert(out.end(), {'i', 'c', 'p', 'f'});
        const size_t start = out.size();
        const uint32_t scales = r_.chance(0.7) ? 3 : r_.below(4);
        const uint32_t size =
            20 + 64 * static_cast<uint32_t>(std::popcount(scales)) + (r_.chance(0.1) ? 4 : 0);

        put16(out, size);
        put16(out, r_.below(2));
        out.insert(out.end(), {'t', 'e', 's', 't'});
        put16(out, width);
        put16(out, height);
        out.push_back(static_cast<uint8_t>(f.chroma << 6 | f.interlace << 2));
        out.push_back(0);
        out.insert(
            out.end(),
            {1,
             1,
             matrix(),
             static_cast<uint8_t>(0x20 | f.alpha),
             0,
             static_cast<uint8_t>(scales)});

        for (int i = 0; i < 64 * std::popcount(scales); ++i) {
            out.push_back(static_cast<uint8_t>(r_.chance(0.02) ? r_.below(256) : 2 + r_.below(62)));
        }
        out.resize(start + size);
    }

    void put_old_header(Frame& f, uint32_t width, uint32_t height) {
        Bytes header{0, 0, 0, 0, 1, 18};
        put16(header, width);
        put16(header, height);
        header.resize(24);
        f.interlace = std::min(f.interlace, 2u);

        const uint32_t high = r_.below(12);
        const uint32_t low = r_.below(14);
        if (f.interlace != 0) {
            header[16] = static_cast<uint8_t>(0x40 + 16 * high + (f.interlace == 2 ? 14 : low));
        }
        header[17] = static_cast<uint8_t>(f.chroma << 6 | r_.below(64));
        header[20] = matrix();

        f.bytes.insert(f.bytes.end(), header.begin(), header.end());
    }

    void put_random(Bytes& out, size_t size) {
        const double ones = r_.pick({0.02, 0.1, 0.3, 0.5, 0.6, 0.7, 0.9});

        for (; size != 0; --size) {
            uint32_t byte = 0;

            for (int bit = 0; bit < 8; ++bit) {
                byte = byte * 2 + (r_.chance(ones) ? 1 : 0);
            }
            out.push_back(static_cast<uint8_t>(byte));
        }
    }

    void put_picture(Frame& f, uint32_t width, uint32_t height) {
        Bytes table;
        Bytes slices;
        const uint32_t shift = r_.below(4);
        const uint32_t columns = (width + 15) / 16;
        const uint32_t rows = (height + 15) / 16;
        const uint32_t longest = r_.pick({4u, 30u, 200u, 1000u});

        for (uint32_t row = 0; row < rows; ++row) {
            for (uint32_t left = columns, size = 1u << shift; left != 0; left -= size) {
                while (size > left) {
                    size /= 2;
                }
                const uint32_t header = r_.chance(0.1) ? 9 + r_.below(8) : f.alpha != 0 ? 8 : 6;
                uint32_t parts[4];
                for (uint32_t& p : parts) {
                    p = r_.chance(0.1) ? r_.below(4) : r_.below(longest);
                }
                if (f.alpha == 0) {
                    parts[3] = 0;
                }

                const size_t start = slices.size();
                slices.push_back(
                    static_cast<uint8_t>(r_.chance(0.05) && header == 8 ? 127 : header << 3));
                slices.push_back(
                    static_cast<uint8_t>(r_.chance(0.8) ? r_.below(20) : r_.below(256)));
                put16(slices, parts[0]);
                put16(slices, parts[1]);
                if (header > 6) {
                    put16(slices, parts[2]);
                }
                slices.resize(start + header);

                for (const uint32_t p : parts) {
                    put_random(slices, p);
                }
                put16(table, slices.size() - start);
            }
        }

        const uint32_t header = 8 + (r_.chance(0.1) ? r_.below(20) : 0);
        f.bytes.push_back(static_cast<uint8_t>(header << 3));
        put32(f.bytes, header + table.size() + slices.size());
        put16(f.bytes, columns * rows);
        f.bytes.push_back(static_cast<uint8_t>(shift << 4));
        f.bytes.resize(f.bytes.size() + header - 8);
        f.bytes.insert(f.bytes.end(), table.begin(), table.end());
        f.bytes.insert(f.bytes.end(), slices.begin(), slices.end());
    }

    void damage(Bytes& out) {
        const auto size = static_cast<uint32_t>(out.size());
        const auto change = [&](uint32_t from, uint32_t to) {
            const uint32_t at = from + r_.below(to - from);
            out[at] = static_cast<uint8_t>(r_.below(256));
        };

        switch (r_.below(4)) {
            case 0:
                for (uint32_t n = 1 + r_.below(4); n != 0; --n) {
                    const uint32_t at = 4 + r_.below(size - 4);
                    out[at] ^= static_cast<uint8_t>(1u << r_.below(8));
                }
                break;
            case 1:  // the headers
                for (uint32_t n = 1 + r_.below(3); n != 0; --n) {
                    change(0, std::min(size, 200u));
                }
                break;
            case 2:
                out.resize(1 + r_.below(size));
                set_size(out, r_.chance(0.9) ? out.size() : r_.below(size + 10));
                break;
            default:
                for (uint32_t n = 1 + r_.below(30); n != 0; --n) {
                    change(0, size);
                }
        }
    }

    Random r_;
};

}  // namespace

std::string Frame::description() const {
    char text[120];

    std::snprintf(
        text,
        sizeof(text),
        "%ux%u 4:%s, interlace %u, alpha %u, %zu bytes%s%s",
        width,
        height,
        chroma == 3       ? "4:4"
            : chroma == 2 ? "2:2"
                          : "?",
        interlace,
        alpha,
        bytes.size(),
        is_old ? ", old" : "",
        is_damaged ? ", damaged" : "");

    return text;
}

Frame make(uint64_t seed) {
    return FrameWriter(seed).make();
}

std::vector<uint16_t> background(const Frame& frame) {
    std::vector<uint16_t> picture;
    picture.reserve(size_t{frame.width} * frame.height * 4);

    for (uint32_t y = 0; y < frame.height; ++y) {
        for (uint32_t x = 0; x < 4 * frame.width; ++x) {
            picture.push_back(static_cast<uint16_t>(1234 + 7 * y + x));
        }
    }

    return picture;
}

uint64_t hash(std::span<const uint16_t> picture) {
    Hash values;

    for (const uint16_t v : picture) {
        const uint8_t bytes[] = {static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)};
        values.add(bytes);
    }

    return values.value();
}

}  // namespace prores
