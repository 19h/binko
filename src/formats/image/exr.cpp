// Reads OpenEXR files like RAD, whose reader behaves like a changed tinyexr.
// What a chunk says about its own size is hardly checked, so damaged files give
// pictures too. Where RAD would read memory that isn't part of the file, this reader takes
// zeros and says so in `has_unknown_pixels`.
#include "bink2/video/input_normalize.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace bink2 {
namespace {

constexpr int32_t kUint = 0;
constexpr int32_t kHalf = 1;
constexpr int32_t kFloat = 2;
constexpr uint8_t kNone = 0;
constexpr uint8_t kRle = 1;
constexpr uint8_t kZip = 3;
constexpr uint8_t kPiz = 4;  // and 2 for ZIP with single lines
constexpr int64_t kMaxSide = 16384;
constexpr int64_t kMostInFront = 1 << 20;  // bytes that RAD can write in front of a picture,
                                           // more or less

float half_to_float(uint16_t half) noexcept {
    const uint32_t sign = (half & 0x8000u) << 16;
    const uint32_t rest = (half & 0x7fffu) << 13;
    const uint32_t exponent = rest & 0x0f800000u;

    if (exponent == 0x0f800000u) {
        return std::bit_cast<float>(sign | rest | 0x70000000u);
    }
    if (exponent != 0) {
        return std::bit_cast<float>(sign | (rest + 0x38000000u));
    }

    const float small =
        std::bit_cast<float>(rest + 0x38800000u) - std::bit_cast<float>(0x38800000u);

    return std::bit_cast<float>(sign | std::bit_cast<uint32_t>(small));
}

// The bytes of the file, with zeros behind them.
class File {
public:
    explicit File(std::span<const uint8_t> bytes)
        : bytes_(bytes) {
    }

    [[nodiscard]] size_t size() const noexcept {
        return bytes_.size();
    }

    [[nodiscard]] uint8_t u8(size_t at) const noexcept {
        if (at < bytes_.size()) {
            return bytes_[at];
        }
        was_left_ = true;

        return 0;
    }

    [[nodiscard]] uint32_t u32(size_t at) const noexcept {
        return u8(at) | uint32_t{u8(at + 1)} << 8 | uint32_t{u8(at + 2)} << 16
            | uint32_t{u8(at + 3)} << 24;
    }

    [[nodiscard]] int32_t i32(size_t at) const noexcept {
        return static_cast<int32_t>(u32(at));
    }

    [[nodiscard]] uint64_t u64(size_t at) const noexcept {
        return u32(at) | uint64_t{u32(at + 4)} << 32;
    }

    // The position of the zero that ends a name, or `end`.
    [[nodiscard]] size_t end_of_name(size_t at, size_t end) const noexcept {
        while (at < end && bytes_[at] != 0) {
            ++at;
        }

        return at;
    }

    [[nodiscard]] std::string name(size_t at) const {
        const size_t end = end_of_name(at, bytes_.size());

        return {reinterpret_cast<const char*>(bytes_.data()) + at, end - at};
    }

    void copy(size_t at, std::span<uint8_t> to) const noexcept {
        const size_t there = std::min(at < bytes_.size() ? bytes_.size() - at : 0u, to.size());

        if (there != 0) {
            std::memcpy(to.data(), bytes_.data() + at, there);
        }

        std::fill(to.begin() + static_cast<ptrdiff_t>(there), to.end(), uint8_t{0});
        if (there != to.size()) {
            was_left_ = true;
        }
    }

    [[nodiscard]] std::span<const uint8_t> part(size_t at, size_t size) const noexcept {
        if (at >= bytes_.size()) {
            return {};
        }

        return bytes_.subspan(at, std::min(size, bytes_.size() - at));
    }

    // Whether something behind the end was asked for.
    [[nodiscard]] bool was_left() const noexcept {
        return was_left_;
    }

private:
    std::span<const uint8_t> bytes_;
    mutable bool was_left_{false};
};

struct Channel {
    std::string name;
    int32_t type{0};
    bool is_subsampled{false};

    [[nodiscard]] size_t bytes() const noexcept {
        return type == kHalf ? 2u : type == kFloat || type == kUint ? 4u : 0u;
    }
};

struct ExrHeader {
    std::vector<Channel> channels;
    uint8_t compression{0};

    int32_t x0{0};
    int32_t y0{0};
    int32_t x1{0};
    int32_t y1{0};
    bool is_bottom_up{false};
    int32_t chunk_count{0};

    int32_t tile_width{0};
    int32_t tile_height{0};
    bool is_tiled{false};

    std::optional<std::array<float, 8>> chromaticities;
    size_t end{0};

    [[nodiscard]] int64_t width() const noexcept {
        return int64_t{x1} - x0 + 1;
    }

    [[nodiscard]] int64_t height() const noexcept {
        return int64_t{y1} - y0 + 1;
    }

    [[nodiscard]] int lines_per_chunk() const noexcept {
        return compression == kZip ? 16 : compression == kPiz ? 32 : 1;
    }
};

std::vector<Channel> read_channels(const File& file, size_t at) {
    std::vector<Channel> channels;

    while (at < file.size() && file.u8(at) != 0) {
        Channel channel;

        channel.name = file.name(at);
        at += channel.name.size() + 1;
        channel.type = file.i32(at);
        channel.is_subsampled = file.i32(at + 8) != 1 || file.i32(at + 12) != 1;
        at += 16;

        channels.push_back(std::move(channel));
    }

    return channels;
}

bool is_same_name(std::string_view a, std::string_view b) noexcept {
    return std::ranges::equal(a, b, [](char x, char y) {
        const auto lower = [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
        };

        return lower(x) == lower(y);
    });
}

// Nullptr, or why the file is refused.
const char* read_header(const File& file, ExrHeader& h) {
    if (file.size() < 8) {
        return "The file is too small.";
    }
    if (file.u32(0) != 20000630u) {
        return "Not an OpenEXR file.";
    }
    if (file.u8(4) != 2) {
        return "Unknown version of OpenEXR.";
    }
    h.is_tiled = (file.u8(5) & 2) != 0;

    constexpr size_t kMostOthers = 128;
    constexpr const char* kCut = "The header ends early.";

    enum : uint32_t {
        kChannels = 1,
        kCompression = 2,
        kDataWindow = 4,
        kDisplayWindow = 8,
        kLineOrder = 16,
        kCentre = 32,
        kScreenWidth = 64,
        kAll = 127
    };

    uint32_t found = 0;
    size_t at = 8;
    size_t others = 0;
    const size_t end = file.size();

    while (at < end && file.u8(at) != 0) {
        const size_t name_end = file.end_of_name(at, end);
        if (name_end == end) {
            return kCut;
        }
        const size_t type_end = file.end_of_name(name_end + 1, end);
        if (type_end == end || end - type_end - 1 < 4) {
            return kCut;
        }
        const uint32_t size = file.u32(type_end + 1);
        const size_t value = type_end + 5;
        if (end - value < size) {
            return kCut;
        }
        const std::string name = file.name(at);

        if (h.is_tiled && name == "tiles") {
            h.tile_width = file.i32(value);
            h.tile_height = file.i32(value + 4);
        } else if (name == "compression") {
            h.compression = file.u8(value);
            if (h.compression > kPiz) {
                return "Unknown compression.";
            }
            found |= kCompression;
        } else if (name == "channels") {
            h.channels = read_channels(file, value);
            if (h.channels.empty()) {
                return "The file has no channels.";
            }
            found |= kChannels;
        } else if (name == "dataWindow") {
            h.x0 = file.i32(value);
            h.y0 = file.i32(value + 4);
            h.x1 = file.i32(value + 8);
            h.y1 = file.i32(value + 12);
            found |= kDataWindow;
        } else if (name == "displayWindow") {
            found |= kDisplayWindow;
        } else if (name == "lineOrder") {
            h.is_bottom_up = file.u8(value) != 0;
            found |= kLineOrder;
        } else if (name == "screenWindowCenter") {
            found |= kCentre;
        } else if (name == "screenWindowWidth") {
            found |= kScreenWidth;
        } else if (name == "chunkCount") {
            h.chunk_count = file.i32(value);
        } else if (name != "pixelAspectRatio" && others < kMostOthers) {
            ++others;
            if (!h.chromaticities && size == 32 && is_same_name(name, "chromaticities")) {
                h.chromaticities.emplace();
                for (size_t i = 0; i < 8; ++i) {
                    (*h.chromaticities)[i] = std::bit_cast<float>(file.u32(value + i * 4));
                }
            }
        }
        at = value + size;
    }

    if (at >= end) {
        return kCut;
    }
    if (found != kAll) {
        return "The header is incomplete.";
    }

    h.end = at + 1;

    if (h.width() <= 0 || h.height() <= 0 || h.width() > kMaxSide || h.height() > kMaxSide) {
        return "The size of the picture is out of range.";
    }

    return nullptr;
}

// The offsets of the chunks. A table with a zero is made anew from the sizes of the chunks.
const char* read_offsets(const File& file, const ExrHeader& h, std::vector<uint64_t>& offsets) {
    uint64_t count = 0;

    if (h.chunk_count > 0) {
        count = static_cast<uint64_t>(h.chunk_count);
    } else if (h.is_tiled) {
        if (h.tile_width <= 0 || h.tile_height <= 0) {
            return "The tiles have no size.";
        }

        const auto parts = [](int64_t whole, int64_t part) {
            return static_cast<uint64_t>((whole + part - 1) / part);
        };

        count = parts(h.width(), h.tile_width) * parts(h.height(), h.tile_height);
    } else {
        count = static_cast<uint64_t>((h.height() + h.lines_per_chunk() - 1) / h.lines_per_chunk());
    }

    size_t at = h.end;
    bool has_zero = false;

    for (uint64_t i = 0; i < count; ++i, at += 8) {
        if (at + 8 >= file.size()) {
            return "The table of offsets ends early.";
        }

        const uint64_t offset = file.u64(at);
        if (offset >= file.size()) {
            return "The file ends early, or an offset is wrong.";
        }

        has_zero = has_zero || offset == 0;
        offsets.push_back(offset);
    }

    if (!has_zero) {
        return nullptr;
    }

    for (uint64_t& offset : offsets) {
        const uint32_t size = at + 8 < file.size() ? file.u32(at + 4) : UINT32_MAX;

        if (size >= file.size()) {
            return "The table of offsets can't be restored.";
        }

        offset = at;
        at += size_t{size} + 8;
    }

    return nullptr;
}

// Memory that lives as long as the file is read, so that a chunk which can't be decoded shows an
// older one.
class Scratch {
public:
    std::span<uint8_t> need(size_t size) {
        if (size > bytes_.size()) {
            bytes_.assign(size, 0);
            written_ = 0;
        }

        return std::span(bytes_).first(size);
    }

    void wrote(size_t size) noexcept {
        written_ = std::max(written_, size);
    }

    [[nodiscard]] size_t written() const noexcept {
        return written_;
    }

private:
    std::vector<uint8_t> bytes_;
    size_t written_{0};  // from the start
};

void undo_prediction(std::span<uint8_t> bytes) noexcept {
    for (size_t i = 1; i < bytes.size(); ++i) {
        bytes[i] = static_cast<uint8_t>(bytes[i] + bytes[i - 1] - 128);
    }
}

void join_halves(std::span<const uint8_t> from, uint8_t* to) noexcept {
    const size_t half = (from.size() + 1) / 2;

    for (size_t i = 0; i < from.size(); ++i) {
        to[i] = from[i % 2 == 0 ? i / 2 : half + i / 2];
    }
}

// The Huffman coder of PIZ, which is OpenEXR's FastHufDecoder.
class FastHuffman {
public:
    bool read_table(const File& file, size_t at, uint64_t size) {
        if (size < 20) {
            return false;
        }

        const int32_t first = file.i32(at);
        const int32_t table_bytes = file.i32(at + 8);
        last_ = file.i32(at + 4);
        bits_ = file.i32(at + 12);
        if (first < 0 || last_ > 0x10000 || first > last_) {
            return false;
        }
        if (size < static_cast<uint64_t>(int64_t{table_bytes} + 20)) {
            return false;
        }

        const size_t start = at + 20;
        std::array<int32_t, 64> count{};
        Bits lengths{file, start};
        const int64_t reached = walk(lengths, first, [&](int32_t, uint32_t length) {
            ++count[length];
            longest_ = std::max(longest_, static_cast<int>(length));
        });
        data_ = lengths.at - static_cast<size_t>(lengths.count / 8);
        if (static_cast<int64_t>(data_ - start) > table_bytes || reached != int64_t{last_} + 1) {
            return false;
        }

        int32_t code = 0;
        for (int length = longest_; length > 0; --length) {
            base_[length] = code;
            code = (count[length] + code) >> 1;
        }

        int32_t offset = 0;
        for (int length = kLookup + 1; length <= longest_; ++length) {
            limit_[length] = count[length] + base_[length];
            offset_[length] = offset;
            offset += count[length];
        }

        long_symbols_.assign(static_cast<size_t>(offset), 0);
        lengths_.fill(kNoCode);

        std::array<int32_t, 64> next = base_;
        std::array<int32_t, 64> next_long = offset_;
        Bits again{file, start};
        walk(again, first, [&](int32_t symbol, uint32_t length) {
            const int32_t value = next[length]++;
            if (length > kLookup) {
                const size_t slot = static_cast<size_t>(value >> (length - kLookup));
                if (slot < lengths_.size() && lengths_[slot] > static_cast<int8_t>(length)) {
                    lengths_[slot] = static_cast<int8_t>(length);
                }
                long_symbols_[static_cast<size_t>(next_long[length]++)] = symbol;

                return;
            }
            const size_t from = static_cast<size_t>(value) << (kLookup - length);
            const size_t size_of = size_t{1} << (kLookup - length);
            if (from + size_of > lengths_.size()) {
                return;
            }
            std::fill_n(
                lengths_.begin() + static_cast<ptrdiff_t>(from),
                size_of,
                static_cast<int8_t>(length));
            std::fill_n(symbols_.begin() + static_cast<ptrdiff_t>(from), size_of, symbol);
        });

        return true;
    }

    bool decode(const File& file, std::span<uint16_t> out) const {
        // The last bytes are read from a copy with zeros behind it. If they don't suffice, it
        // starts over.
        const int64_t bytes = (int64_t{bits_} + 7) / 8;
        if (bytes < 0) {
            return false;
        }

        const size_t end = data_ + static_cast<size_t>(bytes);
        const size_t aligned = end & ~size_t{7};
        size_t tail = data_;
        if (aligned >= data_ + 8) {
            tail = aligned - 8;
        }
        std::array<uint8_t, 32> copy{};
        file.copy(tail, std::span(copy).first(end - tail));
        const File rest(copy);

        Bits in{file, data_};
        bool is_in_tail = false;
        const int most = std::min(longest_, 56);
        size_t n = 0;
        while (n < out.size()) {
            if (!is_in_tail && in.at >= tail) {
                in.at -= tail;
                in.file = &rest;
                is_in_tail = true;
            } else if (is_in_tail && in.at >= 24) {
                in.at -= 24;
            }
            if (in.count < kLookup) {
                in.fill();
            }

            const size_t slot = static_cast<size_t>(in.value >> (64 - kLookup));
            int length = lengths_[slot];
            int32_t symbol = 0;
            if (length == kNoCode) {
                return false;
            }
            if (length > kLookup) {
                if (in.count < most) {
                    in.fill();
                }

                uint64_t code = 0;
                for (;; ++length) {
                    if (length > longest_) {
                        return false;
                    }
                    code = in.value >> (64 - length);
                    if (static_cast<uint32_t>(code) >= static_cast<uint32_t>(base_[length])
                        && code < static_cast<uint64_t>(int64_t{limit_[length]})) {
                        break;
                    }
                }

                symbol = long_symbols_[static_cast<size_t>(
                    static_cast<int64_t>(code) - base_[length] + offset_[length])];
            } else {
                symbol = symbols_[slot];
            }
            in.drop(length);
            if (symbol != last_) {
                out[n++] = static_cast<uint16_t>(symbol);

                continue;
            }
            if (in.count < 8) {
                in.fill();
            }
            const size_t run = static_cast<size_t>(in.value >> 56);
            if (run > out.size() - n) {
                return false;
            }
            in.drop(8);
            std::fill_n(
                out.begin() + static_cast<ptrdiff_t>(n),
                run,
                n == 0 ? uint16_t{0} : out[n - 1]);
            n += run;
        }

        return true;
    }

private:
    static constexpr int kLookup = 12;
    static constexpr int8_t kNoCode = 127;

    // Bits from the top of a word.
    struct Bits {
        Bits(const File& from, size_t start)
            : file(&from)
            , at(start) {
        }

        void fill() noexcept {
            const uint64_t more =
                uint64_t{std::byteswap(file->u32(at))} << 32 | std::byteswap(file->u32(at + 4));
            value |= more >> count;

            const int bytes = (64 - count) / 8;
            at += static_cast<size_t>(bytes);
            count += 8 * bytes;
        }

        void drop(int bits) noexcept {
            value <<= bits;
            count -= bits;
        }

        const File* file;
        size_t at;
        uint64_t value{0};
        int count{0};
    };

    // Goes through the lengths of the codes. Returns the symbol behind the last one.
    template<typename Use> int64_t walk(Bits& in, int32_t first, Use use) const {
        int64_t symbol = first;

        while (symbol <= last_) {
            if (in.count < 6) {
                in.fill();
            }
            const uint32_t length = static_cast<uint32_t>(in.value >> 58);
            in.drop(6);
            if (length == 63) {
                if (in.count < 8) {
                    in.fill();
                }
                symbol += static_cast<int64_t>(in.value >> 56) + 6;
                in.drop(8);
            } else if (length >= 59) {
                symbol += length - 57;
            } else {
                if (length != 0) {
                    use(static_cast<int32_t>(symbol), length);
                }
                ++symbol;
            }
        }

        return symbol;
    }

    int32_t last_{0};
    int32_t bits_{0};
    int longest_{0};
    size_t data_{0};

    std::array<int8_t, 1 << kLookup> lengths_{};
    std::array<int32_t, 1 << kLookup> symbols_{};
    std::array<int32_t, 64> base_{};
    std::array<int32_t, 64> limit_{};
    std::array<int32_t, 64> offset_{};
    std::vector<int32_t> long_symbols_;
};

// The values that a chunk uses, from the bits set for them. Returns the highest index.
uint16_t read_value_table(
    const File& file,
    size_t at,
    size_t end,
    uint32_t first,
    std::vector<uint16_t>& table) {
    table.clear();

    uint32_t value = 8 * first;
    uint32_t byte = file.u8(at);

    if (first != 0) {
        table.push_back(0);
    } else {
        byte |= 1;
    }

    for (;;) {
        size_t bytes = 1;

        if (byte != 0) {
            for (uint32_t bit = 0; bit < 8; ++bit) {
                if ((byte >> bit & 1) != 0) {
                    table.push_back(static_cast<uint16_t>(value + bit));
                }
            }
            ++at;
        } else {
            const size_t start = at++;
            while (at < end && file.u8(at) == 0) {
                ++at;
            }
            bytes = at - start;
        }

        if (at >= end) {
            break;
        }

        byte = file.u8(at);
        value += static_cast<uint32_t>(8 * bytes);
    }

    const auto highest = static_cast<uint16_t>(table.size() - 1);
    table.resize(size_t{1} << 16);

    return highest;
}

// The inverse of PIZ's Haar wavelet.
class Wavelet {
public:
    Wavelet(uint16_t* values, uint16_t highest)
        : values_(values)
        , has_14_bits_(highest < 0x4000) {
    }

    void undo(int width, int step, int height, int row) const noexcept {
        const int shorter = std::min(width, height);
        int half = 1;
        while (half <= shorter) {
            half *= 2;
        }

        int whole = half / 2;

        for (half = whole / 2; half >= 1; whole = half, half /= 2) {
            int y = 0;
            for (; y <= height - whole; y += whole) {
                uint16_t* const line = values_ + ptrdiff_t{y} * row;
                int x = 0;
                for (; x <= width - whole; x += whole) {
                    uint16_t* const p00 = line + ptrdiff_t{x} * step;
                    uint16_t* const p01 = p00 + ptrdiff_t{half} * step;
                    uint16_t* const p10 = p00 + ptrdiff_t{half} * row;
                    uint16_t* const p11 = p10 + ptrdiff_t{half} * step;

                    split(*p00, *p10);
                    split(*p01, *p11);
                    split(*p00, *p01);
                    split(*p10, *p11);
                }

                if ((width & half) != 0) {
                    uint16_t* const p = line + ptrdiff_t{x} * step;
                    split(p[0], p[ptrdiff_t{half} * row]);
                }
            }

            if ((height & half) == 0) {
                continue;
            }

            uint16_t* const line = values_ + ptrdiff_t{y} * row;
            for (int x = 0; x <= width - whole; x += whole) {
                uint16_t* const p = line + ptrdiff_t{x} * step;
                split(p[0], p[ptrdiff_t{half} * step]);
            }
        }
    }

private:
    // From a mean and a difference to two values.
    void split(uint16_t& a, uint16_t& b) const noexcept {
        if (has_14_bits_) {
            const int difference = static_cast<int16_t>(b);
            const int first = static_cast<int16_t>(a) + (difference & 1) + (difference >> 1);

            a = static_cast<uint16_t>(first);
            b = static_cast<uint16_t>(first - difference);
        } else {
            const auto second = static_cast<uint16_t>(a - (b >> 1));

            a = static_cast<uint16_t>(b + second - 0x8000);
            b = second;
        }
    }

    uint16_t* values_;
    bool has_14_bits_;
};

class Decoder {
public:
    Decoder(const File& file, const ExrHeader& header)
        : file_(file)
        , header_(header) {
        for (const Channel& channel : header.channels) {
            offsets_.push_back(bytes_per_pixel_);
            bytes_per_pixel_ += channel.bytes();
        }
    }

    // The values of a chunk, row by row and in each row channel by channel.
    std::span<const uint8_t> decode(size_t at, int32_t size, int width, int lines) {
        const size_t wanted =
            bytes_per_pixel_ * static_cast<size_t>(width) * static_cast<size_t>(lines);

        if (header_.compression == kNone) {
            const auto out = plain_.need(wanted);
            file_.copy(at, out);

            return out;
        }

        const auto out = out_.need(wanted);

        if (header_.compression == kRle) {
            decode_rle(at, size, out);
        } else if (header_.compression == kPiz) {
            decode_piz(at, width, lines, out);
        } else {
            decode_zip(at, size, out);
        }

        if (out_.written() < wanted) {
            has_unknown_pixels_ = true;
        }

        return out;
    }

    [[nodiscard]] size_t bytes_per_pixel() const noexcept {
        return bytes_per_pixel_;
    }

    [[nodiscard]] size_t offset(size_t channel) const noexcept {
        return offsets_[channel];
    }

    [[nodiscard]] bool has_unknown_pixels() const noexcept {
        return has_unknown_pixels_ || file_.was_left();
    }

private:
    void decode_rle(size_t at, int32_t size, std::span<uint8_t> out) {
        const auto raw = raw_.need(out.size());
        auto left = static_cast<int64_t>(out.size());
        size_t n = 0;

        for (int64_t in = size; in > 0;) {
            const int marker = static_cast<int8_t>(file_.u8(at));
            const int count = marker < 0 ? -marker : marker + 1;
            left -= count;
            if (left < 0) {
                break;
            }
            if (marker < 0) {
                file_.copy(at + 1, raw.subspan(n, static_cast<size_t>(count)));
                in -= count + 1;
                at += static_cast<size_t>(count) + 1;
            } else {
                std::fill_n(raw.begin() + static_cast<ptrdiff_t>(n), count, file_.u8(at + 1));
                in -= 2;
                at += 2;
            }

            n += static_cast<size_t>(count);
        }

        raw_.wrote(n);

        if (raw_.written() < out.size()) {
            has_unknown_pixels_ = true;
        }

        undo_prediction(raw);
        join_halves(raw, out.data());
        out_.wrote(out.size());
    }

    // RAD uses libdeflate, which gives nothing if anything is wrong.
    void decode_zip(size_t at, int32_t size, std::span<uint8_t> out) {
        const auto raw = raw_.need(out.size());
        const auto in = file_.part(at, size < 0 ? file_.size() : static_cast<size_t>(size));

        if (in.size() < 6 || ((in[0] << 8 | in[1]) % 31) != 0 || (in[0] & 15) != 8 || in[0] >> 4 > 7
            || (in[1] & 0x20) != 0) {
            return;
        }

        uLongf bytes = static_cast<uLongf>(raw.size());

        if (uncompress(raw.data(), &bytes, in.data(), static_cast<uLong>(in.size())) != Z_OK) {
            return;
        }

        undo_prediction(raw.first(bytes));
        join_halves(raw.first(bytes), out.data());
        out_.wrote(bytes);
    }

    void decode_piz(size_t at, int width, int lines, std::span<uint8_t> out) {
        const uint32_t first = file_.u32(at) & 0xffff;
        const uint32_t last = file_.u32(at) >> 16;
        if (last >= 0x2000) {
            return;
        }

        const size_t behind = first > last ? at + 4 : at + 4 + (last - first + 1);
        FastHuffman huffman;
        std::vector<uint16_t> values(out.size() / 2);
        if (!huffman
                 .read_table(file_, behind + 4, static_cast<uint64_t>(int64_t{file_.i32(behind)}))
            || !huffman.decode(file_, values)) {
            return;
        }

        std::vector<uint16_t> table;
        // The end lies in front of the start if first > last.
        const size_t end = at + 5 + last >= first ? at + 5 + last - first : 0;
        const uint16_t highest = read_value_table(file_, at + 4, end, first, table);

        uint16_t* channel = values.data();
        std::vector<const uint16_t*> rows;
        for (const Channel& c : header_.channels) {
            const int step = static_cast<int>(c.bytes() / 2);
            rows.push_back(channel);
            for (int i = 0; i < step; ++i) {
                Wavelet(channel + i, highest).undo(width, step, lines, width * step);
            }

            channel += ptrdiff_t{width} * step * lines;
        }

        uint8_t* to = out.data();
        for (int line = 0; line < lines; ++line) {
            for (size_t c = 0; c < rows.size(); ++c) {
                const size_t count = static_cast<size_t>(width) * header_.channels[c].bytes() / 2;
                for (size_t i = 0; i < count; ++i, to += 2) {
                    const uint16_t value = table[rows[c][i]];
                    to[0] = static_cast<uint8_t>(value);
                    to[1] = static_cast<uint8_t>(value >> 8);
                }

                rows[c] += count;
            }
        }

        out_.wrote(out.size());
    }

    const File& file_;
    const ExrHeader& header_;
    std::vector<size_t> offsets_;
    size_t bytes_per_pixel_{0};
    Scratch plain_;
    Scratch out_;
    Scratch raw_;
    bool has_unknown_pixels_{false};
};

// Which channels are the blue, green, red and alpha of the picture. Of several with a name, the
// last one counts.
struct Order {
    std::array<int, 4> channel{-1, -1, -1, -1};

    static Order of(const std::vector<Channel>& channels) {
        // If this variable has any value, RAD takes the channels "1;2;3;0" whatever they are
        // called.
        const char* const fixed = std::getenv("RAD_USE_FIXED_EXR_ORDER");

        if (fixed != nullptr && *fixed != 0) {
            return {{1, 2, 3, 0}};
        }

        Order order;
        static constexpr std::string_view kNames = "BGRA";

        for (size_t i = 0; i < channels.size(); ++i) {
            if (channels[i].name.size() == 1) {
                if (const size_t k = kNames.find(channels[i].name[0]);
                    k != std::string_view::npos) {
                    order.channel[k] = static_cast<int>(i);
                }
            }
        }

        return order;
    }

    [[nodiscard]] bool has_colours(size_t channels) const noexcept {
        return std::ranges::all_of(std::span(channel).first(3), [&](int c) {
            return c >= 0 && static_cast<size_t>(c) < channels;
        });
    }
};

// The channels one after the other in one block, as RAD keeps them for all files but those with
// halves only. It takes all of them for the type of the first one.
class Planes {
public:
    Planes(const std::vector<Channel>& channels, size_t pixels, size_t rows)
        : channels_(channels)
        , has_row_(rows, 0) {
        size_t at = ((8 * channels.size() + 15) & ~size_t{15}) + 16;

        for (const Channel& channel : channels) {
            starts_.push_back(at);
            if (channel.bytes() != 0) {
                at += ((channel.bytes() * pixels + 15) & ~size_t{15}) + 16;
            }
        }

        block_.resize(at);
    }

    void store(
        const Decoder& decoder,
        std::span<const uint8_t> chunk,
        int width,
        int lines,
        int stride,
        int64_t row,
        int step) {
        for (int line = 0; line < lines; ++line) {
            if (const auto to = static_cast<size_t>(row + int64_t{line} * step);
                to < has_row_.size()) {
                has_row_[to] = 1;
            }
        }

        for (size_t c = 0; c < channels_.size(); ++c) {
            const size_t bytes = channels_[c].bytes();
            const size_t size = bytes * static_cast<size_t>(width);

            for (int line = 0; line < lines; ++line) {
                const uint8_t* const from = chunk.data()
                    + (static_cast<size_t>(line) * decoder.bytes_per_pixel() + decoder.offset(c))
                        * static_cast<size_t>(width);
                const int64_t to = static_cast<int64_t>(starts_[c])
                    + (row + int64_t{line} * step) * stride * static_cast<int64_t>(bytes);

                if (to < 0
                    || to + static_cast<int64_t>(size) > static_cast<int64_t>(block_.size())) {
                    is_unknown_ = true;
                } else {
                    std::memcpy(block_.data() + to, from, size);
                }
            }
        }
    }

    [[nodiscard]] bool to_pixels(const Order& order, std::vector<float>& rgba) {
        if (!order.has_colours(channels_.size())) {
            return false;
        }
        for (int k = 0; k < 3; ++k) {
            if (channels_[static_cast<size_t>(order.channel[k])].bytes() == 0) {
                return false;
            }
        }

        const bool are_halves = channels_.front().type == kHalf;

        if (std::ranges::any_of(has_row_, [](uint8_t row) {
                return row == 0;
            })) {
            is_unknown_ = true;
        }

        for (int k = 0; k < 4; ++k) {
            const int channel = order.channel[k];
            const size_t to = k == 3 ? 3u : static_cast<size_t>(2 - k);

            if (channel < 0 || channels_[static_cast<size_t>(channel)].bytes() == 0) {
                for (size_t i = to; i < rgba.size(); i += 4) {
                    rgba[i] = 1.0f;
                }

                continue;
            }

            const size_t start = starts_[static_cast<size_t>(channel)];

            // Halves that are read as floats: the rest comes from behind the plane, where a gap is.
            if (!are_halves && channels_[static_cast<size_t>(channel)].type == kHalf) {
                is_unknown_ = true;
            }

            for (size_t i = 0; i < rgba.size() / 4; ++i) {
                rgba[4 * i + to] = are_halves
                    ? half_to_float(static_cast<uint16_t>(value(start + 2 * i, 2)))
                    : std::bit_cast<float>(value(start + 4 * i, 4));
            }
        }

        return true;
    }

    [[nodiscard]] bool has_unknown_pixels() const noexcept {
        return is_unknown_;
    }

private:
    [[nodiscard]] uint32_t value(size_t at, size_t bytes) const noexcept {
        if (at + bytes > block_.size()) {
            return 0;
        }
        uint32_t v = 0;
        for (size_t i = 0; i < bytes; ++i) {
            v |= uint32_t{block_[at + i]} << (8 * i);
        }

        return v;
    }

    const std::vector<Channel>& channels_;
    std::vector<size_t> starts_;
    std::vector<uint8_t> block_;
    std::vector<uint8_t> has_row_;
    bool is_unknown_{false};  // RAD uses memory behind the block, or some that it hasn't written
};

// Reads the pixels. Nullptr, or why RAD gives up.
const char* read_pixels(const File& file, const ExrHeader& h, RadExrImage& out) {
    std::vector<uint64_t> offsets;
    if (const char* const problem = read_offsets(file, h, offsets)) {
        return problem;
    }

    const auto width = static_cast<int>(h.width());
    const int64_t height = h.height();
    const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    const Order order = Order::of(h.channels);
    Decoder decoder(file, h);

    if (h.is_tiled) {
        // All other files with tiles are read, but not shown.
        if (offsets.size() != 1) {
            return "RAD shows files with more than one tile as black.";
        }
        const size_t at = offsets.front();
        const auto part = [](int64_t index, int64_t size, int64_t whole) {
            return size * (index + 1) < whole ? size : whole - size * index;
        };
        const int64_t w = part(file.i32(at), h.tile_width, width);
        const int64_t rows = part(file.i32(at + 4), h.tile_height, height);
        if (w <= 0 || rows <= 0 || w > width || rows > height || h.tile_width <= 0) {
            return "The tile is outside of the picture.";
        }

        Planes planes(h.channels, pixels, static_cast<size_t>(height));
        const auto chunk =
            decoder.decode(at + 20, file.i32(at + 16), static_cast<int>(w), static_cast<int>(rows));
        planes.store(
            decoder,
            chunk,
            static_cast<int>(w),
            static_cast<int>(rows),
            h.tile_width,
            h.is_bottom_up ? int64_t{h.tile_height} - 1 : 0,
            h.is_bottom_up ? -1 : 1);

        if (!planes.to_pixels(order, out.rgba)) {
            return "The file has no red, green and blue.";
        }

        // Lines that are longer than those of the picture leave gaps.
        out.has_unknown_pixels =
            decoder.has_unknown_pixels() || planes.has_unknown_pixels() || h.tile_width != width;

        return nullptr;
    }

    const bool is_direct = h.channels.size() >= 3 && h.channels.size() <= 16
        && order.has_colours(h.channels.size())
        && std::ranges::all_of(h.channels, [](const Channel& c) {
                               return c.type == kHalf && !c.is_subsampled;
                           });
    std::optional<Planes> planes;

    if (is_direct) {
        out.has_row.assign(static_cast<size_t>(height), 0);
    } else {
        planes.emplace(h.channels, pixels, static_cast<size_t>(height));
    }

    for (const uint64_t offset : offsets) {
        const size_t at = static_cast<size_t>(offset);
        const int64_t y = file.i32(at);
        const int64_t lines_left = int64_t{h.y1} + 1 - y;

        // RAD takes a negative number of lines for a huge one. That and a line far in front of the
        // picture end in an access violation, which RAD catches. What it has read until then stays.
        if (lines_left < 0 || (h.y0 - y) * width * 16 > kMostInFront) {
            return "A line number is out of range.";
        }
        if (lines_left == 0) {
            continue;
        }

        const auto lines = static_cast<int>(std::min<int64_t>(lines_left, h.lines_per_chunk()));
        const int64_t row = h.is_bottom_up ? height - 1 - (y - h.y0) : y - h.y0;
        const int step = h.is_bottom_up ? -1 : 1;
        const auto chunk = decoder.decode(at + 8, file.i32(at + 4), width, lines);

        if (planes) {
            planes->store(decoder, chunk, width, lines, width, row, step);

            continue;
        }

        for (int line = 0; line < lines; ++line) {
            const auto to = static_cast<size_t>(row + int64_t{line} * step);
            if (to >= out.has_row.size()) {
                continue;  // RAD writes them to other memory
            }

            out.has_row[to] = 1;
            float* const pixel = out.rgba.data() + to * static_cast<size_t>(width) * 4;

            for (int k = 0; k < 4; ++k) {
                const int channel = order.channel[k];
                const int into = k == 3 ? 3 : 2 - k;

                if (channel < 0) {
                    for (int x = 0; x < width; ++x) {
                        pixel[4 * x + into] = 1.0f;
                    }

                    continue;
                }

                const uint8_t* const from = chunk.data()
                    + (static_cast<size_t>(line) * decoder.bytes_per_pixel()
                       + decoder.offset(static_cast<size_t>(channel)))
                        * static_cast<size_t>(width);

                for (int x = 0; x < width; ++x) {
                    pixel[4 * x + into] =
                        half_to_float(static_cast<uint16_t>(from[2 * x] | from[2 * x + 1] << 8));
                }
            }
        }
    }

    if (planes) {
        if (!planes->to_pixels(order, out.rgba)) {
            return "The file has no red, green and blue.";
        }
        if (planes->has_unknown_pixels()) {
            out.has_unknown_pixels = true;
        }
    } else if (std::ranges::all_of(out.has_row, [](uint8_t row) {
                   return row != 0;
               })) {
        out.has_row.clear();
    }

    if (decoder.has_unknown_pixels()) {
        out.has_unknown_pixels = true;
    }

    return nullptr;
}

}  // namespace

bool rad_parse_exr(const uint8_t* data, size_t size, RadExrImage& out, std::string* error) {
    out = {};
    const File file(data == nullptr ? std::span<const uint8_t>() : std::span(data, size));
    ExrHeader header;

    if (const char* const problem = read_header(file, header)) {
        if (error != nullptr) {
            *error = problem;
        }

        return false;
    }

    out.width = static_cast<uint32_t>(header.width());
    out.height = static_cast<uint32_t>(header.height());
    out.has_alpha = std::ranges::any_of(header.channels, [](const Channel& c) {
        return c.name == "A";
    });
    out.has_chromaticities = header.chromaticities.has_value();
    if (header.chromaticities) {
        std::ranges::copy(*header.chromaticities, out.chromaticities);
    }
    out.rgba.assign(size_t{out.width} * out.height * 4u, 0.0f);

    const char* const problem = read_pixels(file, header, out);
    out.is_loaded = problem == nullptr;
    if (error != nullptr) {
        *error = problem == nullptr ? "" : problem;
    }

    return true;
}

}  // namespace bink2
