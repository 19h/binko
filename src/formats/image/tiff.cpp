// TIFF reader with the rules of RAD's picture library.
//
// It reads the first directory of 8-bit gray and palette, 4 to 6-bit gray and
// palette, and 24/32-bit color files, stored raw or compressed with PackBits,
// LZW or JPEG. Anything else is accepted by the header check but fails to load.
// The strip decoders work on the same buffers as RAD's, including what earlier
// rows left in them, since that is what fills up strips that are too short.

#include "formats/image/image_formats.hpp"

#include <algorithm>
#include <climits>
#include <cstring>

namespace bink2::still {
namespace {

enum Compression : uint32_t {
    kRaw = 1,
    kLzw = 5,
    kOldJpeg = 6,
    kJpeg = 7,
    kPackBits = 0x8005
};

enum Photometric : uint32_t {
    kColors = 2,
    kPaletteIndex = 3,
    kSeparated = 5,
    kYcc = 6
};

enum FieldType : uint32_t {
    kShort = 3,
    kLong = 4,
    kRational = 5,
    kUndefined = 7
};

constexpr uint32_t kMaxEntries = 0x200;
constexpr uint32_t kMaxStrips = 1u << 24;
constexpr size_t kMaxRowBytes = size_t{1} << 28;

struct Tiff {
    bool big_endian = false;
    uint32_t width = 0, height = 0;
    uint32_t bits = 1;   // Bits of the first sample.
    uint32_t depth = 1;  // What RAD takes for the bits per pixel.
    uint32_t compression = kRaw, samples = 1, photometric = 1, planar = 1, predictor = 1;
    bool reversed_bits = false;
    uint32_t rows_per_strip = 1;

    uint32_t offsets_type = 0, offsets_at = 0, strip_count = 0;
    uint32_t sizes_type = 0, sizes_at = 0;
    uint32_t colors_at = 0, color_count = 0;
    uint32_t jpeg_at = 0, tables_at = 0, tables_size = 0;

    [[nodiscard]] bool has_alpha() const noexcept {
        return (samples == 4 && photometric == kColors) || (samples == 2 && photometric <= 1);
    }

    [[nodiscard]] uint32_t get16(const uint8_t* p) const noexcept {
        return big_endian ? be16(p) : le16(p);
    }

    [[nodiscard]] uint32_t get32(const uint8_t* p) const noexcept {
        return big_endian ? be32(p) : le32(p);
    }

    // The interpretation RAD expects; gray files with another one are inverted.
    [[nodiscard]] uint32_t expected_photometric() const noexcept {
        if (compression == kOldJpeg || compression == kJpeg) {
            return kYcc;
        }
        if (depth == 24) {
            return kColors;
        }
        return depth >= 4 && depth <= 8 && color_count != 0 ? uint32_t{kPaletteIndex} : 1u;
    }
};

uint32_t type_bytes(uint32_t type) noexcept {
    static constexpr uint8_t kBytes[14] = {0, 1, 1, 2, 4, 8, 4, 1, 1, 2, 4, 8, 4, 8};
    return type < 14 ? kBytes[type] : 0u;
}

bool parse(Bytes file, Tiff& tiff) {
    if (file.size() < 8) {
        return false;
    }

    const uint8_t* const p = file.data();
    tiff.big_endian = p[0] == 'M';
    if (p[0] != p[1] || (p[0] != 'M' && p[0] != 'I') || tiff.get16(p + 2) != 42) {
        return false;
    }
    const size_t directory = tiff.get32(p + 4);
    if (directory > INT_MAX || directory + 2 > file.size()) {
        return false;
    }
    const uint32_t entries = tiff.get16(p + directory);
    if (entries > kMaxEntries || directory + 2 + entries * size_t{12} + 4 > file.size()) {
        return false;
    }

    bool has_photometric = false;
    for (uint32_t i = 0; i < entries; ++i) {
        const size_t at = directory + 2 + i * size_t{12};
        const uint8_t* const entry = p + at;
        const uint32_t tag = tiff.get16(entry);
        const uint32_t type = tiff.get16(entry + 2);
        const uint32_t count = tiff.get32(entry + 4);
        const uint32_t value = type == kShort ? tiff.get16(entry + 8) : tiff.get32(entry + 8);
        const bool is_number = (count & 0xFFFFu) == 1 && (type == kShort || type == kLong);
        // Values that fit into the entry lie there, others where the entry points to.
        const uint32_t data_at =
            count * type_bytes(type) > 4 ? tiff.get32(entry + 8) : static_cast<uint32_t>(at) + 8u;

        switch (tag) {
            case 0x100:
                tiff.width = value;
                break;
            case 0x101:
                tiff.height = value;
                break;
            case 0x103:
                tiff.compression = value;
                break;
            case 0x106:
                tiff.photometric = value;
                has_photometric = true;
                break;
            case 0x10A:
                tiff.reversed_bits = value != 1;
                break;
            case 0x112:
                break;
            case 0x115:
                tiff.samples = value != 0 ? value : tiff.depth == 24 ? 3u : 1u;
                break;
            case 0x116:
                tiff.rows_per_strip = value > INT_MAX ? 0u : value;
                break;
            case 0x11C:
                tiff.planar = value;
                break;
            case 0x124:
                break;
            case 0x13D:
                tiff.predictor = value;
                break;
            case 0x201:
                tiff.jpeg_at = value;
                break;
            case 0x102:
                if (type != kShort || count == 0 || count > 4) {
                    return false;
                }
                if (data_at > INT_MAX) {
                    continue;
                }
                if (size_t{data_at} + count * 2u > file.size()) {
                    return false;
                }

                tiff.bits = tiff.depth = tiff.get16(p + data_at);
                if (count >= 3 && tiff.get16(p + data_at + 2) == 8) {
                    tiff.depth = 24;
                }
                continue;
            case 0x111:
                if (type != kShort && type != kLong) {
                    return false;
                }

                tiff.offsets_type = type;
                tiff.offsets_at = data_at;
                tiff.strip_count = count;
                continue;
            case 0x117:
                if (type != kShort && type != kLong) {
                    return false;
                }

                tiff.sizes_type = type;
                tiff.sizes_at = data_at;
                continue;
            case 0x11A:
            case 0x11B:
                if (type == kRational && data_at <= INT_MAX
                    && size_t{data_at} + std::min(count, 1u) * 8u > file.size()) {
                    return false;
                }
                continue;
            case 0x140:
                if (type == kShort) {
                    tiff.colors_at = data_at;
                    tiff.color_count = std::min(count, 768u);
                }
                continue;
            case 0x15B:
                if (type != kUndefined) {
                    return false;
                }

                tiff.tables_at = data_at;
                tiff.tables_size = count;
                continue;
            default:
                continue;
        }
        if (!is_number) {
            return false;
        }
    }

    if (tiff.samples >= 3) {
        tiff.depth = 24;
    }
    if (!has_photometric) {
        tiff.photometric = tiff.expected_photometric();
    }

    return true;
}

// Reads the numbers of a strip table. False when the file ends inside it.
bool read_numbers(
    Bytes file,
    const Tiff& tiff,
    uint32_t type,
    uint32_t at,
    std::vector<uint32_t>& out) {
    if (at > INT_MAX) {
        return true;  // The seek fails, which RAD does not take for an error.
    }

    const size_t bytes = type_bytes(type);
    if (at + out.size() * bytes > file.size()) {
        return false;
    }

    for (size_t i = 0; i < out.size(); ++i) {
        const uint8_t* const p = file.data() + at + i * bytes;
        out[i] = type == kShort ? tiff.get16(p) : tiff.get32(p);
    }

    return true;
}

struct Strips {
    std::vector<uint32_t> offsets, sizes;
};

bool find_strips(Bytes file, const Tiff& tiff, Strips& strips) {
    const uint32_t count = tiff.strip_count;
    if (tiff.offsets_at == 0 || count == 0 || count > kMaxStrips) {
        return false;
    }

    strips.offsets.resize(count);
    strips.sizes.resize(count);
    if (!read_numbers(file, tiff, tiff.offsets_type, tiff.offsets_at, strips.offsets)) {
        return false;
    }
    if (tiff.sizes_at != 0) {
        read_numbers(file, tiff, tiff.sizes_type, tiff.sizes_at, strips.sizes);
    }

    const auto file_size = static_cast<uint32_t>(file.size());
    if (count == 1 || tiff.sizes_at == 0 || strips.sizes[0] > file_size) {
        for (uint32_t i = 0; i < count; ++i) {
            strips.sizes[i] =
                (i + 1 < count ? strips.offsets[i + 1] : file_size) - strips.offsets[i];
        }
    }

    return true;
}

// The picture before it is turned into BGRA: palette indices or BGR colors, and
// the alpha plane of files that have one.
struct Image {
    uint32_t width = 0, height = 0, pixel_bytes = 0;
    std::vector<uint8_t> pixels, alpha;

    [[nodiscard]] size_t row_bytes() const noexcept {
        return static_cast<size_t>(width) * pixel_bytes;
    }

    [[nodiscard]] uint8_t* row(uint32_t y) noexcept {
        return pixels.data() + y * row_bytes();
    }

    [[nodiscard]] uint8_t* alpha_row(uint32_t y) noexcept {
        return alpha.empty() ? nullptr : alpha.data() + static_cast<size_t>(y) * width;
    }
};

size_t packed_row_bytes(const Tiff& tiff) noexcept {
    const uint32_t bits = tiff.width * tiff.samples * tiff.bits;

    return (bits + 7u) >> 3;
}

void reverse_bits(uint8_t* p, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i) {
        uint32_t v = p[i];

        v = ((v & 0x55u) << 1) | ((v >> 1) & 0x55u);
        v = ((v & 0x33u) << 2) | ((v >> 2) & 0x33u);
        p[i] = static_cast<uint8_t>((v << 4) | (v >> 4));
    }
}

void invert(uint8_t* p, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i) {
        p[i] = static_cast<uint8_t>(~p[i]);
    }
}

void swap_red_blue(uint8_t* row, uint32_t width) noexcept {
    for (uint32_t x = 0; x < width; ++x, row += 3) {
        std::swap(row[0], row[2]);
    }
}

// Brings a row to 1 or 3 bytes per pixel, in place: converts CMYK, or moves the
// extra sample to the alpha plane.
void drop_extra_sample(
    const Tiff& tiff,
    const Image& image,
    uint8_t* row,
    uint8_t* alpha) noexcept {
    if (tiff.depth == 24 && tiff.photometric == kSeparated) {
        for (uint32_t x = 0; x < image.width; ++x) {
            const uint8_t* const in = row + size_t{4} * x;
            const uint32_t black = 75u * in[3] / 100u;

            for (size_t c = 0; c < 3; ++c) {
                row[size_t{3} * x + c] = static_cast<uint8_t>(~std::min(in[c] + black, 255u));
            }
        }
    } else if (tiff.samples == 2 || tiff.samples == 4) {
        const size_t bytes = image.pixel_bytes;
        for (uint32_t x = 0; x < image.width; ++x) {
            const uint8_t* const in = row + (bytes + 1) * x;
            const uint8_t extra = in[bytes];

            std::memmove(row + bytes * x, in, bytes);
            if (alpha != nullptr) {
                alpha[x] = extra;
            }
        }
    }
}

// Expands samples of 4 to 6 bits to `count` bytes. Indices stay as they are, gray
// values move to the top of the byte.
void expand_samples(
    const uint8_t* in,
    uint32_t bits,
    bool indices,
    uint8_t* out,
    size_t count) noexcept {
    for (size_t i = 0; i < count; ++i) {
        const size_t bit = i * bits;
        const uint32_t pair = be16(in + bit / 8);
        const uint32_t v = (pair >> (16u - (bit & 7u) - bits)) & ((1u << bits) - 1u);

        out[i] = static_cast<uint8_t>(indices ? v : v << (8u - bits));
    }
}

// ---- Raw and PackBits strips ----

class RowReader {
public:
    RowReader(Bytes file, const Tiff& tiff, const Strips& strips, size_t row_bytes)
        : file_(file)
        , tiff_(tiff)
        , strips_(strips)
        , row_bytes_(row_bytes)
        , size_(std::max<size_t>(0x18000, packed() ? 2 * row_bytes + 8 : row_bytes + 4))
        // Behind the input lie the unpacked row and, in RAD, whatever else; zeros
        // have to do for the latter.
        , data_(size_ + 4 * (row_bytes + 4) + size_t{4} * tiff.width + 256) {
    }

    [[nodiscard]] bool packed() const noexcept {
        return tiff_.compression == kPackBits;
    }

    // The next row, unpacked but otherwise as stored; null when the strips have no more data.
    uint8_t* next() {
        if (at_ >= limit_ && !refill()) {
            return nullptr;
        }

        uint8_t* const in = data_.data() + at_;
        if (packed()) {
            at_ += unpack(in);
            return data_.data() + size_;
        }
        if (tiff_.depth == 24 || tiff_.depth == 8) {
            at_ += row_bytes_;
        } else {  // Up to the byte in which the last whole sample starts.
            const size_t count = 8 * row_bytes_ / tiff_.depth;
            at_ += count != 0 ? (count - 1) * tiff_.depth / 8 + 1 : 1;
        }

        return in;
    }

private:
    bool refill() {
        const size_t kept = total_ > at_ ? total_ - at_ : 0u;
        if (kept != 0) {
            std::memmove(data_.data(), data_.data() + at_, kept);
        }

        const size_t room = size_ - kept;
        if (strip_left_ == 0 && strip_ < strips_.offsets.size()) {
            strip_left_ = strips_.sizes[strip_];
            if (strips_.offsets[strip_] <= INT_MAX) {
                next_ = strips_.offsets[strip_++];
            }
        }

        const size_t wanted = std::min<size_t>(strip_left_, room);
        strip_left_ -= static_cast<uint32_t>(wanted);
        const size_t n = next_ < file_.size() ? std::min(wanted, file_.size() - next_) : 0u;
        if (n != 0) {
            std::memcpy(data_.data() + kept, file_.data() + next_, n);
        }
        next_ += n;
        if (tiff_.reversed_bits) {
            reverse_bits(data_.data() + kept, n);
        }

        total_ = kept + n;
        at_ = 0;
        const size_t reserve = packed() && tiff_.depth != 24 ? 2 * row_bytes_ : row_bytes_;
        limit_ = total_ > reserve ? total_ - reserve : 0u;

        return total_ != 0;
    }

    size_t unpack(const uint8_t* in) noexcept {
        uint8_t* out = data_.data() + size_;
        const uint8_t* const end = data_.data() + data_.size();
        const uint8_t* p = in;

        for (size_t left = row_bytes_; left != 0 && p + 130 < end;) {
            const uint8_t code = *p++;
            const bool run = (code & 0x80u) != 0;
            const size_t count = std::min<size_t>(run ? 257u - code : code + 1u, left);

            if (run) {
                std::memset(out, *p, count);
            } else {
                std::memmove(out, p, count);
            }
            p += run ? 1u : count;
            out += count;
            left -= count;
        }

        return static_cast<size_t>(p - in);
    }

    Bytes file_;
    const Tiff& tiff_;
    const Strips& strips_;
    size_t row_bytes_, size_;
    std::vector<uint8_t> data_;
    size_t at_ = 0, limit_ = 0, total_ = 0;
    size_t strip_ = 0, next_ = 0;
    uint32_t strip_left_ = 0;
};

bool read_plain_rows(
    Bytes file,
    const Tiff& tiff,
    const Strips& strips,
    size_t row_bytes,
    Image& image) {
    RowReader reader(file, tiff, strips, row_bytes);
    const bool inverted = tiff.photometric != tiff.expected_photometric();

    for (uint32_t y = 0; y < image.height; ++y) {
        uint8_t* const in = reader.next();
        if (in == nullptr) {
            return false;
        }
        uint8_t* const out = image.row(y);
        if (tiff.depth < 8) {
            expand_samples(
                in,
                tiff.depth,
                tiff.color_count != 0,
                out,
                std::min<size_t>(image.width, 8 * row_bytes / tiff.depth));
            if (inverted) {
                invert(out, image.width);
            }
            continue;
        }

        drop_extra_sample(tiff, image, in, image.alpha_row(y));
        if (tiff.depth == 24) {
            swap_red_blue(in, image.width);
        } else if (inverted) {
            invert(in, image.width);
        }
        std::copy_n(in, image.row_bytes(), out);
    }

    return true;
}

// ---- LZW strips ----

class LzwDecoder {
public:
    LzwDecoder(Bytes file, const Tiff& tiff, size_t row_bytes, Image& image)
        : file_(file)
        , tiff_(tiff)
        , image_(image)
        , row_bytes_(row_bytes)
        , rows_left_(image.height)
        , row_(row_bytes + size_t{4} * image.width + 16)
        , row_left_(static_cast<int64_t>(row_bytes)) {
    }

    bool decode(const Strips& strips) {
        for (size_t i = 0; i < strips.offsets.size() && rows_left_ > 0; ++i) {
            if (strips.offsets[i] <= INT_MAX) {
                next_ = strips.offsets[i];
            }
            strip_rows_left_ = tiff_.rows_per_strip;
            if (!decode_strip()) {
                return false;
            }
        }

        return true;
    }

private:
    static constexpr uint32_t kClear = 256, kEnd = 257, kFirstFree = 258, kTableSize = 0x1000;
    static constexpr size_t kStackSize = 0x8000;

    size_t read_words() {
        const size_t n =
            next_ < file_.size() ? std::min(file_.size() - next_, words_.size() * 2) : 0u;
        auto* const bytes = reinterpret_cast<uint8_t*>(words_.data());

        if (n != 0) {
            std::memcpy(bytes, file_.data() + next_, n);
        }
        next_ += n;
        if (tiff_.reversed_bits) {
            reverse_bits(bytes, n);
        }

        // An odd last byte is not swapped, so RAD misreads it.
        for (size_t i = 0; i + 1 < n; i += 2) {
            words_[i / 2] = be16(bytes + i);
        }
        if ((n & 1u) != 0) {
            words_[n / 2] = le16(bytes + n - 1);
        }

        return n;
    }

    // Splits the input into codes, a buffer at a time. At the end of the file the
    // buffer keeps older codes.
    void read_codes() {
        uint32_t mask = (1u << width_) - 1u;
        const auto word = [&] {
            return word_ < words_.size() ? uint32_t{words_[word_]} : 0u;
        };

        for (size_t i = 0; i < codes_.size(); ++i) {
            uint32_t v = word();
            const int rest = word_bits_ - width_;
            uint32_t code = 0;

            if (rest > 0) {
                word_bits_ = rest;
                code = mask & (v >> rest);
            } else {
                if (++word_ >= words_.size()) {
                    if (read_words() == 0) {
                        break;
                    }
                    word_ = 0;
                }

                if (rest == 0) {
                    word_bits_ = 16;
                    code = mask & v;
                } else {
                    v = mask & (v << -rest);
                    word_bits_ = rest + 16;
                    code = (word() >> word_bits_) | v;
                }
            }

            codes_[i] = static_cast<uint16_t>(code);
            if (codes_[i] == kClear) {
                code_count_ = kFirstFree;
                threshold_ = 512;
                width_ = 9;
            } else if (++code_count_ >= threshold_ && width_ < 12) {
                ++width_;
                threshold_ *= 2;
            }
            mask = (1u << width_) - 1u;
        }
    }

    uint32_t next_code() {
        if (++code_ >= codes_.size()) {
            read_codes();
            code_ = 0;
        }

        return codes_[code_];
    }

    // Stores one byte; false when the strip or the picture is complete.
    bool put(uint8_t v) {
        if (out_ < row_.size()) {
            row_[out_] = v;
        }
        ++out_;

        return --row_left_ > 0 || finish_row();
    }

    bool finish_row() {
        uint8_t* const row = row_.data();
        const uint32_t y = image_.height - rows_left_;
        const size_t samples = tiff_.samples;

        if (tiff_.predictor == 2) {
            for (size_t i = samples; i < std::min(samples * image_.width, row_.size()); ++i) {
                row[i] = static_cast<uint8_t>(row[i] + row[i - samples]);
            }
        }
        drop_extra_sample(tiff_, image_, row, image_.alpha_row(y));
        if (samples == 3 || samples == 4) {
            swap_red_blue(row, image_.width);
        }
        if (tiff_.bits >= 4 && tiff_.bits <= 6) {
            expand_samples(
                row,
                tiff_.bits,
                tiff_.photometric == kPaletteIndex,
                image_.row(y),
                std::min(image_.row_bytes(), 8 * row_bytes_ / tiff_.bits));
        } else {
            std::copy_n(row, image_.row_bytes(), image_.row(y));
        }

        out_ = 0;
        row_left_ = static_cast<int64_t>(row_bytes_);
        --strip_rows_left_;
        --rows_left_;

        return strip_rows_left_ > 0 && rows_left_ > 0;
    }

    bool decode_strip() {
        read_words();
        word_ = 0;
        word_bits_ = 16;
        width_ = 9;
        code_count_ = kFirstFree;
        threshold_ = 512;
        code_ = codes_.size();
        out_ = 0;

        for (;;) {
            const uint32_t code = next_code();
            if (code == kEnd) {
                return true;
            }
            if (code == kClear) {
                free_ = kFirstFree;
                previous_ = next_code();
                first_ = static_cast<uint8_t>(previous_);
                if (!put(first_)) {
                    return true;
                }
                continue;
            }
            if (code > free_) {
                return false;
            }

            size_t depth = 0;
            uint32_t v = code;
            if (code == free_) {
                stack_[depth++] = first_;
                v = previous_;
            }
            for (uint32_t steps = 0; v >= kClear; ++steps) {
                if (steps > 0xFFFF || v >= table_.size()) {
                    return false;  // A loop in the table would hang RAD.
                }
                if (depth < kStackSize) {
                    stack_[depth++] = table_[v].last;
                }
                v = table_[v].prefix;
            }

            first_ = static_cast<uint8_t>(v);
            if (depth < kStackSize) {
                stack_[depth] = first_;
            } else {
                --depth;
            }
            for (size_t i = depth + 1; i-- > 0;) {
                if (!put(stack_[i])) {
                    return true;
                }
            }

            table_[free_] = {static_cast<uint16_t>(previous_), first_};
            if (++free_ > kTableSize) {
                return false;
            }
            previous_ = code;
        }
    }

    struct Entry {
        uint16_t prefix = 0;
        uint8_t last = 0;
    };

    Bytes file_;
    const Tiff& tiff_;
    Image& image_;
    size_t row_bytes_;
    uint32_t rows_left_;
    int64_t strip_rows_left_ = 0;
    size_t next_ = 0;

    std::vector<uint8_t> row_;
    size_t out_ = 0;
    int64_t row_left_;  // Bytes until the row is complete; a strip that ends early
                        // leaves its count to the next one.

    std::vector<uint16_t> words_ = std::vector<uint16_t>(0x8000);
    size_t word_ = 0;
    int word_bits_ = 16, width_ = 9;
    uint32_t code_count_ = 0, threshold_ = 0;
    std::vector<uint16_t> codes_ = std::vector<uint16_t>(0x4000);
    size_t code_ = 0;

    std::vector<Entry> table_ = std::vector<Entry>(kTableSize + 1);
    std::vector<uint8_t> stack_ = std::vector<uint8_t>(kStackSize);
    uint32_t free_ = 0, previous_ = 0;
    uint8_t first_ = 0;
};

// ---- JPEG strips ----

Bytes clip(Bytes file, size_t at, size_t size) noexcept {
    at = std::min(at, file.size());

    return file.subspan(at, std::min(size, file.size() - at));
}

bool read_jpeg_strips(Bytes file, const Tiff& tiff, const Strips& strips, Image& image) {
    TiffJpeg jpeg;
    jpeg.file = file;
    JpegTarget target{
        image.pixels.data(),
        image.row_bytes(),
        image.width,
        image.height,
        image.pixel_bytes};

    if (tiff.compression == kOldJpeg) {
        jpeg.old_style = true;
        jpeg.rows_per_reset = tiff.rows_per_strip;
        const uint32_t end = strips.offsets.back() + strips.sizes.back();

        return load_jpeg_strip(
            clip(file, tiff.jpeg_at, end > tiff.jpeg_at ? end - tiff.jpeg_at : 0u),
            jpeg,
            target);
    }

    JpegTables tables;
    jpeg.tables = &tables;
    const Bytes segments = clip(file, tiff.tables_at, tiff.tables_size);
    for (size_t at = 0; at < segments.size();) {
        const Bytes segment = segments.subspan(at);
        const auto offset = static_cast<uint32_t>(tiff.tables_at + at);
        const uint32_t marker = segment.size() >= 2 ? be16(segment.data()) : 0u;

        if (marker == 0xFFDB) {
            at += collect_jpeg_quant_tables(segment, offset, tables.quant);
        } else if (marker == 0xFFC4) {
            at += collect_jpeg_huffman_tables(segment, offset, tables);
        } else {
            at += 2;
        }
    }

    for (size_t i = 0; i < strips.offsets.size(); ++i) {
        const uint64_t top = uint64_t{i} * tiff.rows_per_strip;
        if (top >= image.height) {
            break;
        }

        target.pixels = image.row(static_cast<uint32_t>(top));
        target.rows = image.height - static_cast<uint32_t>(top);
        if (!load_jpeg_strip(clip(file, strips.offsets[i], strips.sizes[i]), jpeg, target)) {
            return false;
        }
    }

    return true;
}

// ---- Whole pictures ----

bool can_load(const Tiff& tiff) noexcept {
    switch (tiff.compression) {
        case kRaw:
        case kPackBits:
            break;
        case kLzw:
            if (tiff.predictor != 1 && tiff.predictor != 2) {
                return false;
            }
            if (tiff.samples == 3 && tiff.bits < 8) {
                return false;  // These overrun a buffer of RAD, which always fails.
            }
            break;
        case kOldJpeg:
        case kJpeg:
            return tiff.depth == 8 || tiff.depth == 24;
        default:
            return false;
    }

    if (tiff.depth == 24) {
        if (tiff.planar != 1) {
            return false;
        }
        if (tiff.photometric == kColors) {
            return tiff.samples == 3 || tiff.samples == 4;
        }

        return tiff.photometric != kSeparated || tiff.samples == 4;
    }

    return tiff.depth == 8 || (tiff.depth >= 4 && tiff.depth <= 6);
}

using Palette = std::array<std::array<uint8_t, 3>, 256>;

// Entries that the file does not list keep their gray value.
Palette read_palette(Bytes file, const Tiff& tiff) noexcept {
    Palette palette{};
    for (size_t i = 0; i < 256; ++i) {
        palette[i].fill(static_cast<uint8_t>(i));
    }
    if (tiff.photometric != kPaletteIndex || tiff.samples < 1 || tiff.samples > 2) {
        return palette;
    }

    const size_t count = tiff.color_count / 3;
    for (size_t channel = 0; channel < 3; ++channel) {
        for (size_t i = 0; i < count; ++i) {
            const size_t at =
                tiff.colors_at + (channel * count + i) * 2 + (tiff.big_endian ? 0u : 1u);
            palette[i][2 - channel] = at < file.size() ? file[at] : uint8_t{0};
        }
    }

    return palette;
}

}  // namespace

bool read_tiff_header(Bytes file, Header& header) {
    Tiff tiff;
    if (!parse(file, tiff)) {
        return false;
    }

    header = {tiff.width, tiff.height, tiff.has_alpha()};

    return true;
}

bool load_tiff(Bytes file, const Header&, Pixels& out) {
    Tiff tiff;
    Strips strips;
    if (!parse(file, tiff) || !find_strips(file, tiff, strips) || !can_load(tiff)) {
        return false;
    }

    const size_t row_bytes = packed_row_bytes(tiff);
    if (row_bytes > kMaxRowBytes) {
        return false;
    }

    Image image;

    image.width = tiff.width;
    image.height = tiff.height;
    image.pixel_bytes = tiff.depth == 24 ? 3 : 1;
    image.pixels.resize(image.row_bytes() * image.height);
    if (tiff.has_alpha()) {
        image.alpha.resize(static_cast<size_t>(image.width) * image.height);
    }

    bool loaded = false;
    if (tiff.compression == kLzw) {
        loaded = LzwDecoder(file, tiff, row_bytes, image).decode(strips);
    } else if (tiff.compression == kOldJpeg || tiff.compression == kJpeg) {
        loaded = read_jpeg_strips(file, tiff, strips, image);
    } else {
        loaded = read_plain_rows(file, tiff, strips, row_bytes, image);
    }
    if (!loaded) {
        return false;
    }

    const Palette palette = read_palette(file, tiff);
    const size_t pixels = static_cast<size_t>(image.width) * image.height;
    for (size_t i = 0; i < pixels; ++i) {
        const uint8_t* const color =
            image.pixel_bytes == 3 ? image.pixels.data() + i * 3 : palette[image.pixels[i]].data();
        std::copy_n(color, 3, out.data() + i * 4);
        out[i * 4 + 3] = image.alpha.empty() ? uint8_t{255} : image.alpha[i];
    }

    return true;
}

}  // namespace bink2::still
