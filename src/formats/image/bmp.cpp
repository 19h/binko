// BMP reader with the rules of RAD's picture library. It never reports alpha, looks for bit masks
// behind the whole header (also where a long header already contains them), and does not know
// the "delta" code of 4-bit run lengths.

#include "formats/image/image_formats.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace bink2::still {
namespace {

constexpr size_t kFileHeaderBytes = 14;
constexpr size_t kMinReadAhead = 0x18000;

enum class Rows {
    None,
    Bits1,
    Bits4,
    Copy,
    Packed4,
    Packed8,
    Masks16,
    Masks32
};

struct Bmp {
    size_t pixels_at = 0;
    size_t header_bytes = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool top_down = false;
    bool old_header = false;
    uint32_t bits = 0;
    uint32_t compression = 0;
    uint32_t color_count = 0;
    std::array<uint32_t, 3> masks{};  // Red, green, blue.

    [[nodiscard]] size_t stride() const noexcept {
        return ((static_cast<size_t>(width) * bits + 31u) >> 3) & ~size_t{3};
    }
};

uint32_t le32_at(Bytes file, size_t at) noexcept {
    uint32_t v = 0;

    for (size_t i = 0; i < 4; ++i) {
        if (at + i < file.size()) {
            v |= uint32_t{file[at + i]} << (8 * i);
        }
    }

    return v;
}

bool parse(Bytes file, Bmp& bmp) noexcept {
    if (file.size() < kFileHeaderBytes + 40 || file[0] != 'B' || file[1] != 'M') {
        return false;
    }

    const uint8_t* const p = file.data() + kFileHeaderBytes;

    bmp.pixels_at = le32(file.data() + 10);
    if (bmp.pixels_at > 0x7FFFFFFFu) {
        bmp.pixels_at = 0;  // The seek fails and leaves the position at the start.
    }

    bmp.header_bytes = le32(p);
    bmp.old_header = bmp.header_bytes <= 12;
    if (bmp.old_header) {
        bmp.width = le16(p + 4);
        bmp.height = le16(p + 6);
        bmp.bits = le16(p + 10);
    } else {
        bmp.width = static_cast<int32_t>(le32(p + 4));
        bmp.height = static_cast<int32_t>(le32(p + 8));
        bmp.bits = le16(p + 14);
        bmp.compression = le32(p + 16);
        bmp.color_count = le32(p + 32);
    }

    if (bmp.color_count == 0 && bmp.bits < 16) {
        bmp.color_count = 1u << bmp.bits;
    }

    bmp.top_down = bmp.height < 0;
    if (bmp.height == INT32_MIN) {
        return false;
    }
    bmp.height = std::abs(bmp.height);

    if (bmp.compression == 3) {
        for (size_t i = 0; i < 3; ++i) {
            bmp.masks[i] = le32_at(file, kFileHeaderBytes + bmp.header_bytes + 4 * i);
        }
    } else if (bmp.bits == 16) {
        bmp.masks = {0x7C00, 0x3E0, 0x1F};
    } else {
        bmp.masks = {0xFF0000, 0xFF00, 0xFF};
    }

    return true;
}

Rows row_format(const Bmp& bmp) noexcept {
    switch (static_cast<uint64_t>(bmp.compression) + uint64_t{4} * bmp.bits) {
        case 4 * 1:
            return bmp.bits == 1 ? Rows::Bits1 : Rows::None;
        case 4 * 4:
            return bmp.bits == 4 ? Rows::Bits4 : Rows::None;
        case 4 * 4 + 2:
            return bmp.bits == 4 ? Rows::Packed4 : Rows::None;
        case 4 * 8:
            return bmp.bits == 8 ? Rows::Copy : Rows::None;
        case 4 * 8 + 1:
            return bmp.bits == 8 ? Rows::Packed8 : Rows::None;
        case 4 * 16:
        case 4 * 16 + 3:
            return bmp.bits == 16 ? Rows::Masks16 : Rows::None;
        case 4 * 24:
        case 4 * 24 + 1:
        case 4 * 24 + 2:
        case 4 * 24 + 3:
            return bmp.bits == 24 ? Rows::Copy : Rows::None;
        case 4 * 32:
        case 4 * 32 + 3:
            return bmp.bits == 32 ? Rows::Masks32 : Rows::None;
        default:
            return Rows::None;
    }
}

// The input window of the row readers. Its stale contents matter: a last row that the file does
// not hold completely is filled up with bytes of earlier rows.
class Window {
public:
    Window(Bytes source, size_t stride, bool packed)
        : source_(source)
        , reserve_(packed ? 2 * stride : stride)
        , data_(std::max(kMinReadAhead, reserve_)) {
    }

    // Moves on to the next row; false when the file has nothing left.
    bool next_row() noexcept {
        if (at_ < limit_) {
            return true;
        }

        const size_t kept = total_ > at_ ? total_ - at_ : 0u;
        if (kept != 0) {
            std::memmove(data_.data(), data_.data() + at_, kept);
        }

        const size_t n = std::min(data_.size() - kept, source_.size() - next_);
        if (n != 0) {
            std::memcpy(data_.data() + kept, source_.data() + next_, n);
        }

        next_ += n;
        total_ = kept + n;
        if (total_ == 0) {
            return false;
        }

        limit_ = total_ > reserve_ ? total_ - reserve_ : 0u;
        at_ = 0;

        return true;
    }

    [[nodiscard]] Bytes row() const noexcept {
        return Bytes(data_).subspan(std::min(at_, data_.size()));
    }

    [[nodiscard]] size_t position() const noexcept {
        return at_;
    }

    // A step back beyond the start of the window makes RAD read wild memory.
    bool advance(ptrdiff_t bytes) noexcept {
        const ptrdiff_t to = static_cast<ptrdiff_t>(at_) + bytes;

        if (to < 0) {
            return false;
        }

        at_ = static_cast<size_t>(to);

        return true;
    }

private:
    Bytes source_;
    size_t next_ = 0;
    size_t reserve_;
    std::vector<uint8_t> data_;
    size_t at_ = 0;
    size_t limit_ = 0;
    size_t total_ = 0;
};

constexpr ptrdiff_t kDamaged = -9;
constexpr ptrdiff_t kEndOfBitmap = -100;  // RAD really moves the input back by this error code.

// Unpacks one row of run lengths and returns the bytes used or one of the codes above.
ptrdiff_t unpack_row(
    Bytes in,
    size_t position,
    bool nibbles,
    ptrdiff_t room,
    std::vector<uint8_t>& out) noexcept {
    size_t at = 0;
    size_t to = 0;

    while (room >= 0) {
        if (at + 2 > in.size()) {
            return kDamaged;
        }

        const uint8_t count = in[at];
        const uint8_t value = in[at + 1];
        at += 2;

        if (count != 0) {
            if ((room -= count) < 0) {
                return kDamaged;
            }

            for (uint32_t i = 0; i < count; ++i) {
                out[to++] = nibbles ? static_cast<uint8_t>((i & 1u) != 0 ? value & 0xF : value >> 4)
                                    : value;
            }
        } else if (value >= 3) {
            if ((room -= value) < 0) {
                return kDamaged;
            }

            const size_t bytes = nibbles ? (value + 1u) / 2u : value;
            if (at + bytes > in.size()) {
                return kDamaged;
            }

            for (size_t i = 0; i < value; ++i) {
                const uint8_t v = in[at + (nibbles ? i / 2 : i)];
                out[to++] = nibbles ? static_cast<uint8_t>((i & 1u) != 0 ? v & 0xF : v >> 4) : v;
            }

            at += bytes;
            at += (position + at) & 1u;
        } else if (value == 0) {
            return static_cast<ptrdiff_t>(at);
        } else if (value == 1) {
            return kEndOfBitmap;
        } else {
            if (nibbles || at + 2 > in.size() || in[at + 1] != 0) {
                return kDamaged;
            }

            room -= in[at];
            to += in[at];
            at += 2;
        }
    }

    return kDamaged;
}

// Shift counts are taken modulo 32, as x86 does.
constexpr uint32_t shl(uint32_t v, uint32_t n) noexcept {
    return v << (n & 31u);
}

constexpr uint32_t shr(uint32_t v, uint32_t n) noexcept {
    return v >> (n & 31u);
}

struct Mask16 {
    uint32_t mask;
    uint32_t first;
    uint32_t up;
    uint32_t down;

    explicit Mask16(uint32_t m) noexcept
        : mask(m & 0xFFFFu)
        , first(0) {
        while (first < 32 && (shr(m, first) & 1u) == 0) {
            ++first;
        }

        uint32_t bits = 0;
        for (uint32_t rest = m; rest != 0; rest >>= 1) {
            bits += rest & 1u;
        }

        up = 8u - bits;
        down = 2u * bits - 8u;
    }

    [[nodiscard]] uint8_t operator()(uint32_t pixel) const noexcept {
        const uint32_t v = shr(pixel & mask, first);

        return static_cast<uint8_t>(shl(v & 0xFFu, up) | shr(v, down));
    }
};

struct Mask32 {
    uint32_t mask;
    uint32_t down;

    explicit Mask32(uint32_t m) noexcept
        : mask(m)
        , down(0) {
        uint32_t top = 0;

        while (top < 32 && ((m >> top) & 1u) == 0) {
            ++top;
        }
        for (uint32_t next = top + 1; next < 32 && ((m >> (next - 1u)) & 1u) != 0; ++next) {
            ++top;
        }

        down = top < 8 ? 0u : top - 8u;
    }

    [[nodiscard]] uint8_t operator()(uint32_t pixel) const noexcept {
        return static_cast<uint8_t>(shr(pixel & mask, down));
    }
};

// The picture in memory as a device-independent bitmap, bottom row first.
struct Dib {
    uint32_t bits = 0;  // 1, 8 or 24.
    size_t stride = 0;
    std::vector<uint8_t> pixels;
    std::array<uint8_t, 1024> palette{};
};

bool read_rows(Bytes file, const Bmp& bmp, Dib& dib) {
    const Rows format = row_format(bmp);
    if (format == Rows::None) {
        return false;
    }

    const auto width = static_cast<size_t>(bmp.width);
    const size_t stride = bmp.stride();
    const bool packed = format == Rows::Packed4 || format == Rows::Packed8;
    const size_t row_bytes = width * (dib.bits >> 3);

    Window window(file.subspan(std::min(bmp.pixels_at, file.size())), stride, packed);
    std::vector<uint8_t> unpacked(
        2 * stride + 4 * width + 8);  // Keeps its contents between the rows.
    const std::array<Mask16, 3> masks16{
        Mask16(bmp.masks[2]),
        Mask16(bmp.masks[1]),
        Mask16(bmp.masks[0])};
    const std::array<Mask32, 3> masks32{
        Mask32(bmp.masks[2]),
        Mask32(bmp.masks[1]),
        Mask32(bmp.masks[0])};

    for (int32_t y = 0; y < bmp.height; ++y) {
        if (!window.next_row()) {
            return true;
        }

        const Bytes in = window.row();
        uint8_t* const out = dib.pixels.data() + static_cast<size_t>(y) * dib.stride;
        ptrdiff_t used = static_cast<ptrdiff_t>(stride);

        switch (format) {
            case Rows::Bits1:
                std::copy_n(in.begin(), (width + 7) / 8, out);
                break;
            case Rows::Bits4:
                for (size_t x = 0; x < width; ++x) {
                    out[x] = static_cast<uint8_t>((x & 1u) != 0 ? in[x / 2] & 0xF : in[x / 2] >> 4);
                }
                break;
            case Rows::Packed4:
            case Rows::Packed8:
                if (format == Rows::Packed8) {
                    std::copy_n(out, row_bytes, unpacked.begin());
                }

                used = unpack_row(
                    in,
                    window.position(),
                    format == Rows::Packed4,
                    static_cast<ptrdiff_t>(format == Rows::Packed4 ? 2 * stride : stride),
                    unpacked);
                if (used == kDamaged) {
                    return false;
                }

                std::copy_n(unpacked.begin(), row_bytes, out);
                break;
            case Rows::Masks16:
                for (size_t x = 0; x < width; ++x) {
                    for (size_t c = 0; c < 3; ++c) {
                        out[x * 3 + c] = masks16[c](le16(in.data() + x * 2));
                    }
                }
                break;
            case Rows::Masks32:
                for (size_t x = 0; x < width; ++x) {
                    for (size_t c = 0; c < 3; ++c) {
                        out[x * 3 + c] = masks32[c](le32(in.data() + x * 4));
                    }
                }
                break;
            default:
                std::copy_n(in.begin(), row_bytes, out);
                break;
        }

        if (y + 1 < bmp.height && !window.advance(used)) {
            return false;
        }
    }

    return true;
}

void turn_over(const Bmp& bmp, Dib& dib) {
    for (size_t top = 0, bottom = static_cast<size_t>(bmp.height) - 1; top < bottom;
         ++top, --bottom) {
        std::swap_ranges(
            dib.pixels.begin() + static_cast<ptrdiff_t>(top * dib.stride),
            dib.pixels.begin() + static_cast<ptrdiff_t>((top + 1) * dib.stride),
            dib.pixels.begin() + static_cast<ptrdiff_t>(bottom * dib.stride));
    }
}

// The palette starts as a gray ramp. A 1-bit picture has room for two entries only; what the
// file lists beyond them lands in the pixels, which follow the palette in memory.
void read_palette(Bytes file, const Bmp& bmp, Dib& dib) {
    const size_t entries = size_t{1} << dib.bits;

    for (size_t i = 0; i < entries; ++i) {
        std::fill_n(
            dib.palette.begin() + static_cast<ptrdiff_t>(i * 4),
            3,
            static_cast<uint8_t>(i * (255u / (entries - 1u))));
    }

    if (bmp.bits >= 16) {
        return;
    }

    const size_t entry_bytes = bmp.old_header ? 3 : 4;

    for (size_t i = 0; i < std::min<size_t>(bmp.color_count, 256); ++i) {
        uint8_t entry[4] = {};
        const size_t at = kFileHeaderBytes + bmp.header_bytes + i * entry_bytes;

        for (size_t c = 0; c < 3; ++c) {
            if (at + c < file.size()) {
                entry[c] = file[at + c];
            }
        }

        if (i < entries) {
            std::copy_n(entry, 4, dib.palette.begin() + static_cast<ptrdiff_t>(i * 4));
        } else {
            const size_t to = (i - entries) * 4;

            for (size_t c = 0; c < 4 && to + c < dib.pixels.size(); ++c) {
                dib.pixels[to + c] = entry[c];
            }
        }
    }
}

}  // namespace

bool read_bmp_header(Bytes file, Header& header) {
    Bmp bmp;

    if (!parse(file, bmp)) {
        return false;
    }

    header = {static_cast<uint32_t>(bmp.width), static_cast<uint32_t>(bmp.height), false};

    return true;
}

bool load_bmp(Bytes file, const Header& header, Pixels& out) {
    Bmp bmp;

    if (!parse(file, bmp)) {
        return false;
    }

    Dib dib;

    dib.bits = bmp.bits == 1 ? 1 : bmp.bits <= 8 ? 8 : 24;
    dib.stride = ((static_cast<size_t>(header.width) * dib.bits + 31u) >> 3) & ~size_t{3};
    dib.pixels.resize(dib.stride * header.height);

    if (!read_rows(file, bmp, dib)) {
        return false;
    }

    if (bmp.top_down) {
        turn_over(bmp, dib);
    }
    if (dib.bits < 16) {
        read_palette(file, bmp, dib);
    }

    for (size_t y = 0; y < header.height; ++y) {
        const uint8_t* const in = dib.pixels.data() + (header.height - 1u - y) * dib.stride;
        uint8_t* to = out.data() + y * header.width * 4u;

        for (size_t x = 0; x < header.width; ++x, to += 4) {
            const uint8_t* color = in + x * 3;
            if (dib.bits == 8) {
                color = dib.palette.data() + in[x] * size_t{4};
            } else if (dib.bits == 1) {
                color = dib.palette.data() + ((in[x / 8] >> (7u - (x & 7u))) & 1u) * size_t{4};
            }

            std::copy_n(color, 3, to);
            to[3] = 255;
        }
    }

    return true;
}

}  // namespace bink2::still
