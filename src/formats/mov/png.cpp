// PNG pictures as RAD's QuickTime reader decodes them. For whole
// files it shows the same pictures as the one for picture files in still_png.cpp. But it ignores
// all checksums, takes data that zlib refuses, and goes by other rules for unusual chunks.
#include "formats/mov/codecs.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <utility>
#include <vector>

namespace bink2::mov {
namespace {

// RAD gives up on the whole frame.
struct BadFrame {};

// Zeros follow the data.
class Input {

public:
    explicit Input(Bytes data)
        : data_(data) {
    }

    uint8_t byte() noexcept {
        return at_ < data_.size() ? data_[at_++] : uint8_t{0};
    }

    uint32_t be16() noexcept {
        const uint32_t high = byte();

        return high << 8 | byte();
    }

    uint32_t be32() noexcept {
        const uint32_t high = be16();

        return high << 16 | be16();
    }

    [[nodiscard]] Bytes take(size_t size) {
        if (size > data_.size() - at_) {
            throw BadFrame{};
        }
        at_ += size;
        return data_.subspan(at_ - size, size);
    }

    void skip(uint32_t size) noexcept {
        at_ += std::min<size_t>(size, data_.size() - at_);
    }

private:
    Bytes data_;
    size_t at_{0};
};

// Codes of up to 15 bits. A set doesn't have to be complete.
class Huffman {

public:
    static constexpr uint32_t kMaxSymbols = 288;

    void build(Bytes sizes) {
        std::array<uint32_t, 16> counts{};

        for (const uint8_t size : sizes) {
            ++counts[size];
        }
        counts[0] = 0;
        for (uint32_t size = 1; size < 16; ++size) {
            if (counts[size] > 1u << size) {
                throw BadFrame{};
            }
        }

        uint32_t code = 0;
        uint32_t symbol = 0;
        std::array<uint32_t, 16> next{};
        for (uint32_t size = 1; size < 16; ++size, code <<= 1) {
            first_code_[size] = code;
            first_symbol_[size] = next[size] = symbol;
            code += counts[size];
            if (counts[size] != 0 && code > 1u << size) {
                throw BadFrame{};
            }
            ends_[size] = code;
            symbol += counts[size];
        }

        for (uint32_t i = 0; i < sizes.size(); ++i) {
            if (sizes[i] != 0) {
                symbols_[next[sizes[i]]++] = static_cast<uint16_t>(i);
            }
        }
    }

    // `take_bit` gives the bits of a code, the highest one first.
    template<class TakeBit> [[nodiscard]] uint32_t read(const TakeBit& take_bit) const {
        uint32_t code = 0;

        for (uint32_t size = 1; size < 16; ++size) {
            code = code << 1 | take_bit();
            if (code < ends_[size]) {
                return symbols_[code - first_code_[size] + first_symbol_[size]];
            }
        }

        throw BadFrame{};
    }

private:
    std::array<uint32_t, 16> first_code_{}, first_symbol_{}, ends_{};
    std::array<uint16_t, kMaxSymbols> symbols_{};
};

// Inflates without the checks of zlib for the window and the checksum at the end.
class Inflater {

public:
    explicit Inflater(Bytes data)
        : data_(data) {
    }

    [[nodiscard]] std::vector<uint8_t> run(bool has_header) {
        if (has_header) {
            read_header();
        }
        bool is_last = false;

        while (!is_last) {
            is_last = take(1) != 0;
            switch (take(2)) {
                case 0:
                    copy_stored();
                    break;
                case 1:
                    read_fixed_codes();
                    read_block();
                    break;
                case 2:
                    read_codes();
                    read_block();
                    break;
                default:
                    throw BadFrame{};
            }
        }

        return std::move(out_);
    }

private:
    static constexpr size_t kMaxBytes = size_t{1} << 30;

    void read_header() {
        if (data_.size() < 3) {
            throw BadFrame{};
        }
        const uint32_t method = data_[0];
        const uint32_t flags = data_[1];
        if ((method << 8 | flags) % 31 != 0 || (flags & 0x20) != 0 || (method & 15) != 8) {
            throw BadFrame{};
        }
        at_ = 2;
    }

    void fill() noexcept {
        do {
            bits_ |= uint64_t{at_ < data_.size() ? data_[at_++] : uint8_t{0}} << have_;
            have_ += 8;
        } while (have_ <= 24);
    }

    uint32_t take(uint32_t count) noexcept {
        if (have_ < count) {
            fill();
        }
        const auto value = static_cast<uint32_t>(bits_ & ((uint64_t{1} << count) - 1));
        bits_ >>= count;
        have_ -= count;

        return value;
    }

    // At the end of the data, RAD lends the reader 16 zeros once.
    uint32_t take_symbol(const Huffman& codes) {
        if (have_ < 16) {
            if (at_ < data_.size()) {
                fill();
            } else {
                if (has_ended_) {
                    throw BadFrame{};
                }
                has_ended_ = true;
                have_ += 16;
            }
        }

        return codes.read([this] {
            return take(1);
        });
    }

    void copy_stored() {
        (void)take(have_ & 7);
        std::array<uint8_t, 4> head{};
        size_t i = 0;

        // At most 24 bits are left, or 32 after the 16 zeros.
        for (; have_ != 0 && i < head.size(); ++i) {
            head[i] = static_cast<uint8_t>(take(8));
        }
        for (; i < head.size(); ++i) {
            head[i] = at_ < data_.size() ? data_[at_++] : uint8_t{0};
        }
        const uint32_t size = head[0] | uint32_t{head[1]} << 8;
        const uint32_t check = head[2] | uint32_t{head[3]} << 8;
        if (check != (size ^ 0xFFFF) || size > data_.size() - at_) {
            throw BadFrame{};
        }

        const auto from = data_.begin() + static_cast<ptrdiff_t>(at_);
        out_.insert(out_.end(), from, from + static_cast<ptrdiff_t>(size));
        at_ += size;

        if (out_.size() > kMaxBytes) {
            throw BadFrame{};
        }
    }

    void read_fixed_codes() {
        std::array<uint8_t, Huffman::kMaxSymbols> sizes{};
        std::fill(sizes.begin(), sizes.begin() + 144, uint8_t{8});
        std::fill(sizes.begin() + 144, sizes.begin() + 256, uint8_t{9});
        std::fill(sizes.begin() + 256, sizes.begin() + 280, uint8_t{7});
        std::fill(sizes.begin() + 280, sizes.end(), uint8_t{8});
        lengths_ = {};
        lengths_.build(sizes);

        std::array<uint8_t, 32> fives{};
        fives.fill(5);
        distances_ = {};
        distances_.build(fives);
    }

    void read_codes() {
        static constexpr std::array<uint8_t, 19>
            kOrder{16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        const uint32_t literals = take(5) + 257;
        const uint32_t distances = take(5) + 1;
        const uint32_t count = take(4) + 4;
        std::array<uint8_t, 19> size_sizes{};

        for (uint32_t i = 0; i < count; ++i) {
            size_sizes[kOrder[i]] = static_cast<uint8_t>(take(3));
        }

        Huffman size_codes;
        size_codes.build(size_sizes);

        std::array<uint8_t, 288 + 32> sizes{};
        const uint32_t total = literals + distances;
        for (uint32_t n = 0; n < total;) {
            const uint32_t symbol = take_symbol(size_codes);
            if (symbol < 16) {
                sizes[n++] = static_cast<uint8_t>(symbol);
                continue;
            }

            uint8_t repeated = 0;
            uint32_t times = 0;
            if (symbol == 16) {
                times = take(2) + 3;
                if (n == 0) {
                    throw BadFrame{};
                }
                repeated = sizes[n - 1];
            } else {
                times = symbol == 17 ? take(3) + 3 : take(7) + 11;
            }
            if (total - n < times) {
                throw BadFrame{};
            }
            std::fill_n(sizes.begin() + n, times, repeated);
            n += times;
        }

        lengths_ = {};
        lengths_.build(Bytes(sizes).first(literals));
        distances_ = {};
        distances_.build(Bytes(sizes).subspan(literals, distances));
    }

    void read_block() {
        static constexpr std::array<uint16_t, 29> kLengths{
            3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
            31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static constexpr std::array<uint8_t, 29> kLengthBits{
            0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static constexpr std::array<uint16_t, 30> kDistances{
            1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
            193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};

        while (true) {
            const uint32_t symbol = take_symbol(lengths_);
            if (symbol < 256) {
                out_.push_back(static_cast<uint8_t>(symbol));
                continue;
            }
            if (symbol == 256) {
                break;
            }
            if (symbol >= 286) {
                throw BadFrame{};
            }

            const uint32_t length = kLengths[symbol - 257] + take(kLengthBits[symbol - 257]);
            const uint32_t which = take_symbol(distances_);
            if (which >= kDistances.size()) {
                throw BadFrame{};
            }
            const uint32_t distance = kDistances[which] + take(which < 4 ? 0 : which / 2 - 1);
            if (distance > out_.size() || out_.size() > kMaxBytes) {
                throw BadFrame{};
            }

            for (uint32_t i = 0; i < length; ++i) {
                out_.push_back(out_[out_.size() - distance]);
            }
        }

        if (has_ended_ && have_ < 16) {
            throw BadFrame{};  // it has used bits that aren't there
        }
    }

    Bytes data_;
    size_t at_{0};
    uint64_t bits_{0};
    uint32_t have_{0};
    bool has_ended_{false};
    std::vector<uint8_t> out_;
    Huffman lengths_, distances_;
};

enum Color : uint32_t {
    kGray = 0,
    kRgb = 2,
    kPalette = 3,
    kGrayAlpha = 4,
    kRgbAlpha = 6
};

class Decoder {

public:
    Decoder(Bytes data, uint32_t width, uint32_t height)
        : in_(data)
        , width_(width)
        , height_(height) {
    }

    void run(std::span<uint8_t> bgra) {
        in_.skip(8);  // the signature
        read_chunks();

        draw(Inflater(packed_).run(!lacks_zlib_header_), bgra);
    }

private:
    static constexpr std::array<uint8_t, 9> kDepthScales{0, 255, 85, 0, 17, 0, 0, 0, 1};

    void read_chunks() {
        bool has_header = false;

        while (true) {
            const uint32_t size = in_.be32();
            const uint32_t type = in_.be32();
            if (type == fourcc("CgBI")) {  // an iPhone wrote it
                lacks_zlib_header_ = true;
                in_.skip(size);
            } else if (type == fourcc("IHDR")) {
                if (has_header || size != 13) {
                    throw BadFrame{};
                }
                read_header();
                has_header = true;
            } else if (!has_header) {
                throw BadFrame{};
            } else if (type == fourcc("PLTE")) {
                read_palette(size);
            } else if (type == fourcc("tRNS")) {
                read_transparency(size);
            } else if (type == fourcc("IDAT")) {
                if ((color_ == kPalette && colors_ == 0) || size > 1u << 30) {
                    throw BadFrame{};
                }

                const Bytes contents = in_.take(size);
                packed_.insert(packed_.end(), contents.begin(), contents.end());
                has_pixels_ = true;
            } else if (type == fourcc("IEND")) {
                if (!has_pixels_) {
                    throw BadFrame{};
                }

                return;
            } else {
                if ((type & 1u << 29) == 0) {
                    throw BadFrame{};  // not optional
                }

                in_.skip(size);
            }
            in_.skip(4);  // the checksum
        }
    }

    void read_header() {
        // A picture of another size is refused later on.
        if (in_.be32() != width_ || in_.be32() != height_) {
            throw BadFrame{};
        }
        depth_ = in_.byte();
        color_ = in_.byte();
        if (depth_ != 1 && depth_ != 2 && depth_ != 4 && depth_ != 8 && depth_ != 16) {
            throw BadFrame{};
        }

        switch (color_) {
            case kGray:
                channels_ = 1;
                break;
            case kPalette:
                channels_ = 1;
                break;
            case kRgb:
                channels_ = 3;
                break;
            case kGrayAlpha:
                channels_ = 2;
                break;
            case kRgbAlpha:
                channels_ = 4;
                break;
            default:
                throw BadFrame{};
        }
        if (color_ == kPalette ? depth_ == 16 : depth_ < 8 && color_ != kGray) {
            throw BadFrame{};
        }

        const uint8_t compression = in_.byte();
        const uint8_t filter = in_.byte();
        const uint8_t interlacing = in_.byte();
        if (compression != 0 || filter != 0 || interlacing > 1) {
            throw BadFrame{};
        }
        is_interlaced_ = interlacing != 0;

        if ((1u << 30) / width_ / (color_ == kPalette ? 4 : channels_) < height_) {
            throw BadFrame{};
        }
    }

    void read_palette(uint32_t size) {
        if (size > 768 || size % 3 != 0) {
            throw BadFrame{};
        }

        colors_ = size / 3;
        for (uint32_t i = 0; i < colors_; ++i) {
            const uint8_t red = in_.byte();
            const uint8_t green = in_.byte();

            palette_[i] = {in_.byte(), green, red, 255};
        }
    }

    void read_transparency(uint32_t size) {
        if (has_pixels_) {
            throw BadFrame{};
        }

        if (color_ == kPalette) {
            if (colors_ == 0 || size > colors_) {
                throw BadFrame{};
            }
            for (uint32_t i = 0; i < size; ++i) {
                palette_[i][3] = in_.byte();
            }

            return;
        }

        if (channels_ % 2 == 0 || size != 2 * channels_) {
            throw BadFrame{};
        }
        has_key_ = true;
        for (uint32_t c = 0; c < channels_; ++c) {
            const uint32_t value = in_.be16();

            key_[c] = depth_ == 16 ? value : value * kDepthScales[depth_] & 255;
        }
    }

    void draw(std::vector<uint8_t> rows, std::span<uint8_t> bgra) const {
        struct Pass {
            uint32_t x;
            uint32_t x_step;
            uint32_t y;
            uint32_t y_step;
        };

        static constexpr std::array<Pass, 7> kPasses{
            {{0, 8, 0, 8},
             {4, 8, 0, 8},
             {0, 4, 4, 8},
             {2, 4, 0, 4},
             {0, 2, 2, 4},
             {1, 2, 0, 2},
             {0, 1, 1, 2}}};
        static constexpr std::array<Pass, 1> kWhole{{{0, 1, 0, 1}}};
        std::span<uint8_t> left(rows);

        for (const Pass& pass :
             is_interlaced_ ? std::span<const Pass>(kPasses) : std::span<const Pass>(kWhole)) {
            const uint32_t across = (width_ - pass.x + pass.x_step - 1) / pass.x_step;
            const uint32_t down = (height_ - pass.y + pass.y_step - 1) / pass.y_step;
            if (across == 0 || down == 0) {
                continue;
            }

            const size_t bytes = (size_t{across} * channels_ * depth_ + 7) / 8;
            if (left.size() < (bytes + 1) * down) {
                throw BadFrame{};
            }

            const std::vector<uint8_t> none(bytes);
            const uint8_t* above = none.data();
            for (uint32_t y = 0; y < down; ++y) {
                uint8_t* const row = left.data() + 1;
                undo_filter(left[0], row, above, bytes);
                uint8_t* out = &bgra[(size_t{pass.y + y * pass.y_step} * width_ + pass.x) * 4];
                for (uint32_t x = 0; x < across; ++x, out += size_t{4} * pass.x_step) {
                    show(row, x, out);
                }

                above = row;
                left = left.subspan(bytes + 1);
            }
        }
    }

    void undo_filter(uint8_t filter, uint8_t* row, const uint8_t* above, size_t bytes) const {
        if (filter > 4) {
            throw BadFrame{};
        }
        const size_t distance = std::max(channels_ * depth_ / 8, 1u);

        for (size_t i = 0; i < bytes; ++i) {
            const int32_t left = i >= distance ? row[i - distance] : 0;
            const int32_t up = above[i];
            const int32_t corner = i >= distance ? above[i - distance] : 0;
            int32_t guess = 0;

            if (filter == 1) {
                guess = left;
            }
            if (filter == 2) {
                guess = up;
            }
            if (filter == 3) {
                guess = (left + up) / 2;
            }
            if (filter == 4) {
                const int32_t a = std::abs(up - corner);
                const int32_t b = std::abs(left - corner);
                const int32_t c = std::abs(left + up - 2 * corner);

                guess = a <= b && a <= c ? left : b <= c ? up : corner;
            }
            row[i] = static_cast<uint8_t>(row[i] + guess);
        }
    }

    // Pixel x of a row as B, G, R, A.
    void show(const uint8_t* row, uint32_t x, uint8_t* out) const noexcept {
        std::array<uint32_t, 4> v{};

        for (uint32_t c = 0; c < channels_; ++c) {
            const size_t at = size_t{x} * channels_ + c;
            if (depth_ == 16) {
                v[c] = uint32_t{row[2 * at]} << 8 | row[2 * at + 1];
            } else {
                v[c] =
                    row[at * depth_ / 8] >> (8 - depth_ - at * depth_ % 8) & ((1u << depth_) - 1);
                if (color_ != kPalette) {
                    v[c] *= kDepthScales[depth_];
                }
            }
        }

        if (color_ == kPalette) {
            std::ranges::copy(palette_[v[0]], out);

            return;
        }

        const uint32_t top = depth_ == 16 ? 65535 : 255;
        const bool is_gray = channels_ < 3;
        uint32_t alpha = channels_ % 2 == 0 ? v[channels_ - 1] : top;
        if (has_key_ && std::equal(v.begin(), v.begin() + channels_, key_.begin())) {
            alpha = 0;
        }

        const uint32_t shift = depth_ == 16 ? 8 : 0;
        out[0] = static_cast<uint8_t>(v[is_gray ? 0 : 2] >> shift);
        out[1] = static_cast<uint8_t>(v[is_gray ? 0 : 1] >> shift);
        out[2] = static_cast<uint8_t>(v[0] >> shift);
        out[3] = static_cast<uint8_t>(alpha >> shift);
    }

    Input in_;
    uint32_t width_;
    uint32_t height_;
    uint32_t depth_{0};
    uint32_t color_{0};
    uint32_t channels_{0};
    bool is_interlaced_{false};
    bool lacks_zlib_header_{false};
    bool has_pixels_{false};
    bool has_key_{false};
    std::array<uint32_t, 4> key_{};
    std::array<std::array<uint8_t, 4>, 256>
        palette_{};  // colours that the file lacks are transparent
    uint32_t colors_{0};
    std::vector<uint8_t> packed_;
};

}  // namespace

bool decode_png_frame(Bytes data, uint32_t width, uint32_t height, std::span<uint8_t> bgra) {
    if (width == 0 || height == 0 || width > 1u << 24 || height > 1u << 24) {
        return false;
    }

    try {
        // RAD copies a picture only when all of it could be read.
        std::vector<uint8_t> pixels(bgra.size());

        Decoder(data, width, height).run(pixels);
        std::ranges::copy(pixels, bgra.begin());

        return true;
    } catch (const BadFrame&) {
        return false;
    }
}

}  // namespace bink2::mov
