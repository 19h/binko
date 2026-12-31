// Apple ProRes as RAD reads it, as 16-bit A, R, G, B. The transform and the conversion
// to RGB use floats, so their order of operations is part of the result.
#include "formats/mov/codecs.hpp"

#include "formats/image/image_formats.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <vector>

namespace bink2::mov {
namespace {

using still::be32;

constexpr uint32_t kCoefficients = 64;  // of a block
constexpr uint32_t kSide = 16;          // of a macroblock
constexpr uint32_t kMaxSliceBlocks = 8 * 12;
constexpr uint16_t kOpaque = 65535;

using Block = std::array<int16_t, kCoefficients>;
using Matrix = std::array<uint8_t, kCoefficients>;

// Zeros follow the last bit.
class BitReader {
public:
    // RAD reads its words four bytes at a time from aligned positions, and `at` tells how
    // the data lies in its buffer. That only matters behind codes of more than 32 bits,
    // which damaged data can have.
    BitReader(Bytes data, size_t at, size_t size) noexcept
        : next_(data.data() + at)
        , end_(next_ + size) {
        bits_ = uint64_t{next_word()} << 32;
        at += std::min<size_t>(size, 4);
        const size_t odd = (4 - at % 4) % 4;

        if (static_cast<size_t>(end_ - next_) < odd) {
            return;
        }

        for (; extra_ < static_cast<int32_t>(8 * odd); extra_ += 8) {
            bits_ |= uint64_t{*next_++} << (24 - extra_);
        }
    }

    [[nodiscard]] uint32_t peek() const noexcept {
        return static_cast<uint32_t>(bits_ >> 32);
    }

    void skip(uint32_t count) noexcept {
        bits_ <<= count & 63;
        extra_ -= static_cast<int32_t>(count);

        if (extra_ >= 0) {
            return;
        }

        bits_ |= uint64_t{next_word()} << (static_cast<uint32_t>(-extra_) & 63);
        extra_ += 32;
    }

private:
    uint32_t next_word() noexcept {
        if (end_ - next_ >= 4) {
            next_ += 4;
            return be32(next_ - 4);
        }

        uint32_t word = 0;
        for (uint32_t shift = 24; next_ != end_; shift -= 8) {
            word |= static_cast<uint32_t>(*next_++) << shift;
        }

        return word;
    }

    const uint8_t* next_;
    const uint8_t* end_;
    uint64_t bits_{0};
    int32_t extra_{0};  // how many bits are known behind the 32 of peek()
};

// Codes start with zeros and a one. Up to `max_zeros` zeros, `rice_bits` bits follow.
struct CodeBook {
    uint32_t max_zeros;
    uint32_t rice_bits;
    uint32_t golomb_bits;
};

struct Code {
    uint32_t value;
    uint32_t length;
};

// The bits must not all be 0.
Code read_code(uint32_t bits, const CodeBook& book) noexcept {
    const auto zeros = static_cast<uint32_t>(std::countl_zero(bits));

    if (zeros > book.max_zeros) {
        const uint32_t length = book.golomb_bits + 2 * (zeros - book.max_zeros) + book.max_zeros;
        const uint32_t base = ((book.max_zeros + 1) << book.rice_bits) - (1u << book.golomb_bits);
        return {base + (bits >> ((32 - length) & 31)), length};
    }

    if (book.rice_bits == 0) {
        return {zeros, zeros + 1};
    }

    return {
        (zeros << book.rice_bits) + (bits << (zeros + 1) >> (32 - book.rice_bits)),
        zeros + book.rice_bits + 1};
}

constexpr CodeBook kFirstDcBook{0, 5, 6};
constexpr std::array<CodeBook, 4> kDcBooks{{{0, 0, 1}, {0, 1, 2}, {1, 2, 3}, {0, 3, 4}}};
constexpr std::array<CodeBook, 16> kRunBooks{
    {{2, 0, 1},
     {2, 0, 1},
     {1, 0, 1},
     {1, 0, 1},
     {0, 0, 1},
     {1, 1, 2},
     {1, 1, 2},
     {1, 1, 2},
     {1, 1, 2},
     {0, 1, 2},
     {0, 1, 2},
     {0, 1, 2},
     {0, 1, 2},
     {0, 1, 2},
     {0, 1, 2},
     {0, 2, 3}}};
constexpr std::array<CodeBook, 10> kLevelBooks{
    {{0, 0, 1},
     {2, 0, 2},
     {1, 0, 1},
     {2, 0, 1},
     {0, 0, 1},
     {0, 1, 2},
     {0, 1, 2},
     {0, 1, 2},
     {0, 1, 2},
     {0, 2, 3}}};
constexpr uint32_t kMaxRun = 2015;
constexpr int32_t kMaxLevel = 16383;

constexpr uint32_t to_signed(uint32_t code) noexcept {
    return code >> 1 ^ (0u - (code & 1));
}

// Reads the coefficients of some blocks, a power of two. The DC values of all
// come first, then every other coefficient of all blocks in turn. `step` blocks lie
// between two of them.
void read_coefficients(
    BitReader bits,
    Block* blocks,
    uint32_t count,
    uint32_t step,
    const Matrix& scan) noexcept {
    if (bits.peek() == 0) {
        return;
    }

    Code code = read_code(bits.peek(), kFirstDcBook);
    bits.skip(code.length);
    uint32_t dc = to_signed(code.value);
    blocks[0][0] = static_cast<int16_t>(dc);
    int32_t change = 3;

    for (uint32_t i = 1; i < count; ++i) {
        if (bits.peek() == 0) {
            return;
        }

        code = read_code(bits.peek(), kDcBooks[static_cast<size_t>(std::min(std::abs(change), 3))]);
        bits.skip(code.length);
        const uint32_t value = to_signed(code.value);
        change = static_cast<int16_t>(change < 0 ? 0u - value : value);
        dc += static_cast<uint32_t>(change);
        blocks[size_t{i} * step][0] = static_cast<int16_t>(dc);
    }

    const auto shift = static_cast<uint32_t>(std::countr_zero(count));
    uint32_t run = 4;
    uint32_t at = count;
    int32_t level = 2;  // codes that are too long can give up to -3

    while (const uint32_t peeked = bits.peek()) {
        const CodeBook& level_book =
            kLevelBooks[static_cast<size_t>(std::clamp<int32_t>(level, 0, kLevelBooks.size() - 1))];
        const Code run_code =
            read_code(peeked, kRunBooks[std::min<size_t>(run, kRunBooks.size() - 1)]);
        // RAD takes both codes at once if they have up to 10 bits. The result differs only
        // behind codes that are too long.
        Code both{0, 11};
        if (run_code.length < 10 && peeked << run_code.length != 0) {
            both = read_code(peeked << run_code.length, level_book);
            both.length += run_code.length;
        }

        bool is_negative = false;
        if (both.length <= 10) {
            level = static_cast<int32_t>(both.value) + 1;
            is_negative = (peeked << both.length >> 31) != 0;
            bits.skip(both.length + 1);
        } else {
            bits.skip(run_code.length);
            const uint32_t rest = bits.peek();
            if (rest == 0) {
                return;
            }
            const Code level_code = read_code(rest, level_book);
            level = static_cast<int32_t>(level_code.value) + 1;
            if (run_code.value > kMaxRun || level > kMaxLevel) {
                return;
            }
            is_negative = (rest << (level_code.length & 31) >> 31) != 0;
            bits.skip(level_code.length + 1);
        }

        run = run_code.value;
        at += run;
        if (at >= kCoefficients * count) {
            return;
        }

        blocks[size_t{at & (count - 1)} * step][scan[at >> shift]] =
            static_cast<int16_t>(is_negative ? -level : level);
        ++at;
    }
}

// Reads the alpha values of a slice row by row: differences and runs.
void read_alpha(BitReader bits, bool has_16_bits, std::span<uint16_t> out) noexcept {
    const uint32_t long_bits = has_16_bits ? 16 : 8;
    const uint32_t short_bits = has_16_bits ? 7 : 4;
    const uint32_t mask = has_16_bits ? 0xFFFF : 0xFF;
    uint32_t value = mask;

    for (size_t at = 0; at < out.size();) {
        uint32_t peeked = bits.peek();
        uint32_t length = 1 + short_bits;
        if (peeked >> 31 != 0) {
            length = 1 + long_bits;
            value += peeked << 1 >> (32 - long_bits);
        } else {
            const uint32_t code = peeked >> (32 - length);
            const uint32_t size = code / 2 + 1;
            value += code % 2 != 0 ? 0u - size : size;
        }
        value &= mask;

        size_t run = 1;
        if (peeked << length >> 31 != 0) {
            bits.skip(length + 1);
        } else {
            // The run follows in 5 bits, or in 16 if those are 0.
            const uint32_t run_bits = (peeked << length & 0xF8000000) != 0 ? 5 : 16;
            if (length + run_bits > 32) {
                bits.skip(length);
                peeked = bits.peek();
                length = 0;
            }
            run = size_t{peeked << length >> (32 - run_bits)} + 1;
            bits.skip(length + run_bits);
        }

        run = std::min(run, out.size() - at);
        std::fill_n(
            out.begin() + static_cast<ptrdiff_t>(at),
            run,
            static_cast<uint16_t>(has_16_bits ? value : value * 257));
        at += run;
    }
}

// The transform with floats. On processors without AVX, RAD calculates with 16-bit
// integers instead, which isn't reproduced here.
class Transform {
public:
    // Turns coefficients into values from -4096, black being -3584.
    static void run(
        const Block& in,
        const std::array<uint16_t, kCoefficients>& scales,
        Block& out) noexcept {
        std::array<std::array<float, 8>, 8> rows;

        for (uint32_t y = 0; y < 8; ++y) {
            transform_row(&in[size_t{8} * y], &scales[size_t{8} * y], kWeights[kKind[y]], rows[y]);
        }

        for (uint32_t x = 0; x < 8; ++x) {
            const float sum17 = rows[7][x] * kTan1 + rows[1][x];
            const float difference17 = rows[1][x] * kTan1 - rows[7][x];
            const float sum35 = rows[5][x] * kTan3 + rows[3][x];
            const float difference35 = rows[5][x] - rows[3][x] * kTan3;
            const float a = sum17 - sum35;
            const float b = difference17 - difference35;
            const float odd0 = sum17 + sum35;
            const float odd3 = difference17 + difference35;
            const float odd1 = (a + b) * kSqrtHalf;
            const float odd2 = (a - b) * kSqrtHalf;

            const float sum26 = rows[6][x] * kTan2 + rows[2][x];
            const float difference26 = rows[2][x] * kTan2 - rows[6][x];
            const float first = rows[0][x] + kRounding;
            const float sum04 = rows[4][x] + first;
            const float difference04 = first - rows[4][x];
            const float even0 = sum04 + sum26;
            const float even3 = sum04 - sum26;
            const float even1 = difference04 + difference26;
            const float even2 = difference04 - difference26;

            out[x] = to_value(even0 + odd0);
            out[8 + x] = to_value(even1 + odd1);
            out[16 + x] = to_value(even2 + odd2);
            out[24 + x] = to_value(even3 + odd3);
            out[32 + x] = to_value(even3 - odd3);
            out[40 + x] = to_value(even2 - odd2);
            out[48 + x] = to_value(even1 - odd1);
            out[56 + x] = to_value(even0 - odd0);
        }
    }

private:
    // cos(i * pi / 16) for i from 1 to 7, times what the columns need. Bit 15 stands for 1/2.
    struct Weights {
        std::array<int32_t, 8> cosine;
    };

    static constexpr std::array<Weights, 4> kWeights{
        {{{0, 22725, 21407, 19266, 16384, 12873, 8867, 4520}},
         {{0, 31521, 29692, 26722, 22725, 17855, 12299, 6270}},
         {{0, 29692, 27969, 25172, 21407, 16819, 11585, 5906}},
         {{0, 26722, 25172, 22654, 19266, 15137, 10426, 5315}}}};
    static constexpr std::array<uint8_t, 8> kKind{0, 1, 2, 3, 0, 3, 2, 1};
    static constexpr float kTan1 = 0x1.975f5ep-3f;
    static constexpr float kTan2 = 0x1.a8279ap-2f;
    static constexpr float kTan3 = 0x1.561b82p-1f;
    static constexpr float kSqrtHalf = 0x1.6a09e6p-1f;
    static constexpr float kScale = 0x1p-15f;
    static constexpr float kRounding = 4096.5f;
    static constexpr int32_t kHalf = 4096;

    static void transform_row(
        const int16_t* in,
        const uint16_t* scales,
        const Weights& weights,
        std::array<float, 8>& out) noexcept {
        std::array<uint32_t, 8> c;
        bool is_empty = true;

        for (uint32_t i = 0; i < 8; ++i) {
            is_empty = is_empty && in[i] == 0;
            const auto product = static_cast<int16_t>(static_cast<uint32_t>(in[i]) * scales[i]);
            c[i] = static_cast<uint32_t>(product >> 1);
        }

        if (is_empty) {
            out.fill(0.0f);
            return;
        }

        std::array<uint32_t, 8> w;
        for (uint32_t i = 0; i < 8; ++i) {
            w[i] = static_cast<uint32_t>(weights.cosine[i]);
        }

        const uint32_t even0 = c[0] * w[4] + c[2] * w[2] + c[4] * w[4] + c[6] * w[6];
        const uint32_t even1 = c[0] * w[4] + c[2] * w[6] - c[4] * w[4] - c[6] * w[2];
        const uint32_t even2 = c[0] * w[4] - c[2] * w[6] - c[4] * w[4] + c[6] * w[2];
        const uint32_t even3 = c[0] * w[4] - c[2] * w[2] + c[4] * w[4] - c[6] * w[6];
        const uint32_t odd0 = c[1] * w[1] + c[3] * w[3] + c[5] * w[5] + c[7] * w[7];
        const uint32_t odd1 = c[1] * w[3] - c[3] * w[7] - c[5] * w[1] - c[7] * w[5];
        const uint32_t odd2 = c[1] * w[5] - c[3] * w[1] + c[5] * w[7] + c[7] * w[3];
        const uint32_t odd3 = c[1] * w[7] - c[3] * w[5] + c[5] * w[3] - c[7] * w[1];

        const auto scaled = [](uint32_t v) {
            return static_cast<float>(static_cast<int32_t>(v)) * kScale;
        };
        out = {
            scaled(even0 + odd0),
            scaled(even1 + odd1),
            scaled(even2 + odd2),
            scaled(even3 + odd3),
            scaled(even3 - odd3),
            scaled(even2 - odd2),
            scaled(even1 - odd1),
            scaled(even0 - odd0)};
    }

    static int16_t to_value(float v) noexcept {
        return static_cast<int16_t>(std::clamp(static_cast<int32_t>(v), -32768, 32767) - kHalf);
    }
};

struct ColorMatrix {
    float cr_to_r;
    float cr_to_g;
    float cb_to_g;
    float cb_to_b;
};

uint16_t to_16_bits(float v) noexcept {
    return static_cast<uint16_t>(std::clamp<long>(std::lrintf(v), 0, 65535));
}

struct Header {
    uint32_t size{0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t chroma{0};     // 2 is 4:2:2, 3 is 4:4:4
    uint32_t interlace{0};  // 1 or 2 is the field that comes first
    uint32_t color_matrix{0};
    uint32_t alpha{0};  // 1 has 8 bits, 2 has 16
    Matrix luma_scales;
    Matrix chroma_scales;
};

class FrameDecoder {
public:
    FrameDecoder(Bytes data, uint32_t width, uint32_t height, std::span<uint16_t> argb) noexcept
        : data_(data)
        , width_(width)
        , height_(height)
        , argb_(argb) {
    }

    // Returns false where RAD gives up. It leaves out slices that it can't read.
    bool run() {
        const uint32_t size = word(0);

        if (size > data_.size() || size <= 20 || size > 0x7FFFFFFF) {
            return false;
        }

        size_t at = is_old(0) ? 0 : 8;
        if (!read_header(at)) {
            return false;
        }
        if (header_.width > width_ || header_.height > height_) {
            return false;
        }

        // RAD's rows have room for an even number of pixels, but its decoder wants whole
        // macroblocks.
        if (header_.width % kSide != 0
            && macroblocks(header_.width) * kSide > (width_ + 1) / 2 * 2) {
            return false;
        }
        if (header_.chroma != 2 && header_.chroma != 3) {
            return false;
        }

        at += header_.size;
        if (header_.interlace == 0) {
            return decode_picture({at, 0, 1, header_.height});
        }
        if (header_.interlace > 2) {
            return false;
        }

        Field top{at, 0, 2, (header_.height + 1) / 2};
        Field bottom{at, 1, 2, header_.height / 2};
        Field& first = header_.interlace == 1 ? top : bottom;
        Field& second = header_.interlace == 1 ? bottom : top;
        second.at = at + word(at + 1);

        return is_readable(top) && is_readable(bottom) && decode_picture(first)
            && decode_picture(second);
    }

private:
    struct Field {
        size_t at;
        uint32_t first_row;
        uint32_t row_step;
        uint32_t height;
    };

    static uint32_t macroblocks(uint32_t size) noexcept {
        return (size + kSide - 1) / kSide;
    }

    [[nodiscard]] bool is_444() const noexcept {
        return header_.chroma == 3;
    }

    [[nodiscard]] bool has_alpha() const noexcept {
        return header_.alpha == 1 || header_.alpha == 2;
    }

    // RAD takes what is behind the data as zeros.
    [[nodiscard]] uint32_t byte(size_t at) const noexcept {
        return at < data_.size() ? data_[at] : 0u;
    }

    [[nodiscard]] uint32_t half(size_t at) const noexcept {
        return byte(at) << 8 | byte(at + 1);
    }

    [[nodiscard]] uint32_t word(size_t at) const noexcept {
        return half(at) << 16 | half(at + 2);
    }

    // Some older kind of file.
    [[nodiscard]] bool is_old(size_t at) const noexcept {
        return byte(at + 4) == 1 && byte(at + 5) == 18;
    }

    bool read_header(size_t at) noexcept {
        header_.luma_scales.fill(4);
        header_.chroma_scales.fill(4);

        if (is_old(at)) {
            header_.size = 24;
            header_.width = half(at + 6);
            header_.height = half(at + 8);
            if (byte(at + 16) >= 0x40) {
                header_.interlace = (byte(at + 16) & 15) == 14 ? 2 : 1;
            }
            header_.chroma = byte(at + 17) >> 6;
            header_.color_matrix = byte(at + 20);
        } else {
            header_.size = half(at);
            if (header_.size < 20 || byte(at + 3) > 1) {
                return false;
            }

            header_.width = half(at + 8);
            header_.height = half(at + 10);
            header_.chroma = byte(at + 12) >> 6;
            header_.interlace = byte(at + 12) >> 2 & 3;
            header_.color_matrix = byte(at + 16);
            header_.alpha = byte(at + 17) & 15;
            has_alpha_sizes_ = header_.alpha != 0;

            size_t from = at + 20;
            const auto read_scales = [this, &from](Matrix& scales) {
                for (uint8_t& scale : scales) {
                    scale = static_cast<uint8_t>(byte(from++));
                }
            };
            if ((byte(at + 19) & 2) != 0) {
                read_scales(header_.luma_scales);
            }
            header_.chroma_scales = header_.luma_scales;
            if ((byte(at + 19) & 1) != 0) {
                read_scales(header_.chroma_scales);
            }
        }

        const uint32_t matrix = header_.color_matrix;
        if (matrix != 1 && matrix != 6 && matrix != 9) {
            header_.color_matrix = header_.height >= 720 ? 1 : 6;
        }

        return true;
    }

    struct Layout {
        uint32_t header_size{0};
        uint32_t slice_macroblocks{1};
        uint32_t columns{0};
        uint32_t rows{0};
        uint32_t slices{0};
    };

    // There are no slices if the header is damaged.
    [[nodiscard]] Layout read_layout(const Field& field) const noexcept {
        Layout layout;
        const uint32_t size = byte(field.at) >> 3;

        if (size < 8 || field.at > data_.size() || data_.size() - field.at < size) {
            return layout;
        }

        const uint32_t shift = byte(field.at + 7) >> 4 & 3;
        layout.header_size = size;
        layout.slice_macroblocks = 1u << shift;
        layout.columns = macroblocks(header_.width);
        layout.rows = macroblocks(field.height);

        const uint32_t rest = layout.columns & (layout.slice_macroblocks - 1);
        layout.slices =
            layout.rows * ((layout.columns >> shift) + static_cast<uint32_t>(std::popcount(rest)));

        return layout;
    }

    [[nodiscard]] bool is_readable(const Field& field) const noexcept {
        return read_layout(field).slices != 0;
    }

    bool decode_picture(const Field& field) {
        const Layout layout = read_layout(field);

        if (layout.slices == 0) {
            return false;
        }

        size_t entry = field.at + layout.header_size;
        size_t at = std::min(entry + size_t{2} * layout.slices, data_.size());

        for (uint32_t row = 0; row < layout.rows; ++row) {
            const uint32_t lines = std::min(kSide, field.height - row * kSide);
            const Output output{
                field.first_row + row * kSide * field.row_step,
                field.row_step,
                lines};

            clear_row();
            uint32_t size = layout.slice_macroblocks;

            for (uint32_t column = 0; column < layout.columns; column += size, entry += 2) {
                while (layout.columns - column < size) {
                    size /= 2;
                }

                const size_t bytes = std::min<size_t>(half(entry), data_.size() - at);
                decode_slice(at, static_cast<uint32_t>(bytes), column, size, output);
                at += bytes;
            }

            if (!is_444()) {
                write_422(output);
            }
        }

        return true;
    }

    // Where a slice is damaged, RAD shows what its thread has left in the row. This is
    // nothing as a rule, since there are many threads that wait for a row, but can be a row
    // of an older frame. So RAD's result varies.
    void clear_row() {
        const size_t pixels = alpha_stride() * kSide;

        if (!is_444()) {
            y_.assign(pixels, 0);
            cb_.assign(pixels / 2, 0);
            cr_.assign(pixels / 2, 0);
        }

        if (has_alpha()) {
            alpha_.assign(pixels, 0);
        }
    }

    // Some lines of the picture.
    struct Output {
        uint32_t first;
        uint32_t step;
        uint32_t count;
    };

    void decode_slice(
        size_t at,
        uint32_t size,
        uint32_t column,
        uint32_t count,
        const Output& output) noexcept {
        const uint32_t header_size = byte(at) == 127 ? 8 : byte(at) >> 3;

        if (header_size == 0 || header_size >= size) {
            return;
        }

        uint32_t scale = std::clamp(byte(at + 1), 1u, 224u);
        if (scale > 128) {
            scale = 4 * scale - 384;
        }

        const uint32_t left = size - header_size;
        const uint32_t y_size = half(at + 2);
        const uint32_t cb_size = half(at + 4);
        if (y_size + cb_size > left) {
            return;
        }

        const uint32_t cr_size = has_alpha_sizes_ ? half(at + 6) : left - y_size - cb_size;
        if (y_size + cb_size + cr_size > left) {
            return;
        }

        const uint32_t alpha_size = left - y_size - cb_size - cr_size;
        at += header_size;

        if (scale != scale_) {
            for (uint32_t i = 0; i < kCoefficients; ++i) {
                luma_scales_[i] = static_cast<uint16_t>(scale * header_.luma_scales[i]);
                chroma_scales_[i] = static_cast<uint16_t>(scale * header_.chroma_scales[i]);
            }
            scale_ = scale;
        }

        // Four luma blocks of every macroblock, then its chroma blocks, Cb and Cr in turn.
        const Matrix& scan = header_.interlace == 0 ? kScan : kFieldScan;
        const uint32_t chroma_blocks = is_444() ? 4 : 2;  // of Cb or Cr
        const uint32_t blocks = count * (4 + 2 * chroma_blocks);
        std::array<Block, kMaxSliceBlocks> coefficients;
        std::fill_n(coefficients.begin(), blocks, Block{});
        Block* const chroma = &coefficients[size_t{4} * count];

        read_coefficients(BitReader(data_, at, y_size), coefficients.data(), 4 * count, 1, scan);
        at += y_size;
        read_coefficients(BitReader(data_, at, cb_size), chroma, chroma_blocks * count, 2, scan);
        at += cb_size;
        read_coefficients(
            BitReader(data_, at, cr_size),
            chroma + 1,
            chroma_blocks * count,
            2,
            scan);
        at += cr_size;
        if (has_alpha()) {
            read_slice_alpha(BitReader(data_, at, alpha_size), column, count, output.count);
        }

        for (uint32_t i = 0; i < count; ++i) {
            std::array<Block, 4> y;
            std::array<Block, 8> c;

            for (uint32_t b = 0; b < 4; ++b) {
                Transform::run(coefficients[size_t{4} * i + b], luma_scales_, y[b]);
            }
            for (uint32_t b = 0; b < 2 * chroma_blocks; ++b) {
                Transform::run(chroma[size_t{2} * chroma_blocks * i + b], chroma_scales_, c[b]);
            }

            if (is_444()) {
                write_444(y, c, column + i, output);
            } else {
                keep_422(y, c, column + i, output.count);
            }
        }
    }

    [[nodiscard]] size_t alpha_stride() const noexcept {
        return size_t{macroblocks(header_.width)} * kSide;
    }

    void read_slice_alpha(
        BitReader bits,
        uint32_t column,
        uint32_t count,
        uint32_t lines) noexcept {
        std::array<uint16_t, 8 * kSide * kSide> values;
        const uint32_t width = count * kSide;

        read_alpha(bits, header_.alpha == 2, std::span(values).first(size_t{width} * lines));
        for (uint32_t y = 0; y < lines; ++y) {
            std::copy_n(
                &values[size_t{width} * y],
                width,
                &alpha_[alpha_stride() * y + size_t{column} * kSide]);
        }
    }

    [[nodiscard]] uint16_t* pixels(uint32_t x, uint32_t y) const noexcept {
        return &argb_[(size_t{y} * width_ + x) * 4];
    }

    void write_444(
        const std::array<Block, 4>& luma,
        const std::array<Block, 8>& chroma,
        uint32_t column,
        const Output& output) const noexcept {
        static constexpr float kLuma = 0x1.2b3f2p+3f;
        static constexpr ColorMatrix kRec709{
            0x1.ccbc06p+3f,
            -0x1.11ea58p+2f,
            -0x1.b6706cp+0f,
            0x1.0f7192p+4f};
        static constexpr ColorMatrix kRec601{
            0x1.9a2dccp+3f,
            -0x1.a1dd88p+2f,
            -0x1.92bb4cp+1f,
            0x1.0336dep+4f};
        static constexpr ColorMatrix kRec2020{
            0x1.af6b54p+3f,
            -0x1.4e516ep+2f,
            -0x1.812478p+0f,
            0x1.1337bep+4f};
        const ColorMatrix& m = header_.color_matrix == 1 ? kRec709
            : header_.color_matrix == 9                  ? kRec2020
                                                         : kRec601;
        const uint32_t left = column * kSide;
        const uint32_t columns =
            std::min(kSide, width_ - left);  // one less at the end of an odd width

        for (uint32_t y = 0; y < output.count; ++y) {
            uint16_t* out = pixels(left, output.first + y * output.step);
            const uint16_t* const alpha =
                has_alpha() ? &alpha_[alpha_stride() * y + left] : nullptr;
            for (uint32_t x = 0; x < columns; ++x, out += 4) {
                const uint32_t at = y % 8 * 8 + x % 8;
                const uint32_t chroma_block = x / 8 * 4 + y / 8 * 2;
                const float l =
                    static_cast<float>(static_cast<int16_t>(luma[y / 8 * 2 + x / 8][at] + 3584))
                    * kLuma;
                const auto cb = static_cast<float>(chroma[chroma_block][at]);
                const auto cr = static_cast<float>(chroma[chroma_block + 1][at]);

                out[0] = alpha != nullptr ? alpha[x] : kOpaque;
                out[1] = to_16_bits(cr * m.cr_to_r + l);
                out[2] = to_16_bits(cr * m.cr_to_g + (cb * m.cb_to_g + l));
                out[3] = to_16_bits(cb * m.cb_to_b + l);
            }
        }
    }

    // RAD turns 4:2:2 into RGB when a row of macroblocks is complete, after storing it with
    // 16 bits.
    void keep_422(
        const std::array<Block, 4>& luma,
        const std::array<Block, 8>& chroma,
        uint32_t column,
        uint32_t lines) noexcept {
        const auto stored = [](int16_t v) {
            return static_cast<uint16_t>(std::clamp<int32_t>(v, -4096, 4095) * 8 + 32768);
        };
        const size_t stride = alpha_stride();

        for (uint32_t y = 0; y < lines; ++y) {
            const uint32_t at = y % 8 * 8;
            uint16_t* const to_y = &y_[stride * y + size_t{column} * kSide];
            uint16_t* const to_cb = &cb_[stride / 2 * y + size_t{column} * 8];
            uint16_t* const to_cr = &cr_[stride / 2 * y + size_t{column} * 8];

            for (uint32_t x = 0; x < 8; ++x) {
                to_y[x] = stored(luma[y / 8 * 2][at + x]);
                to_y[8 + x] = stored(luma[y / 8 * 2 + 1][at + x]);
                to_cb[x] = stored(chroma[y / 8 * 2][at + x]);
                to_cr[x] = stored(chroma[y / 8 * 2 + 1][at + x]);
            }
        }
    }

    // The second pixel of a pair gets the mean of its chroma and the next.
    void write_422(const Output& output) const noexcept {
        static constexpr float kLuma = 0x1.2b3f2p+0f;
        static constexpr ColorMatrix kRec709{
            0x1.ccbc06p+0f,
            -0x1.11ea58p-1f,
            -0x1.b6706cp-3f,
            0x1.0f7192p+1f};
        static constexpr ColorMatrix kRec601{
            0x1.9a2dccp+0f,
            -0x1.a1dd88p-1f,
            -0x1.92bb4cp-2f,
            0x1.0336dep+1f};
        static constexpr ColorMatrix kRec2020{
            0x1.af6b54p+0f,
            -0x1.4e516ep-1f,
            -0x1.812478p-3f,
            0x1.1337bep+1f};
        const ColorMatrix& m = header_.color_matrix == 1 ? kRec709
            : header_.color_matrix == 9                  ? kRec2020
                                                         : kRec601;
        const size_t stride = alpha_stride();
        const uint32_t last = (header_.width - 1) / 2;

        for (uint32_t y = 0; y < output.count; ++y) {
            uint16_t* out = pixels(0, output.first + y * output.step);
            const uint16_t* const luma = &y_[stride * y];
            const uint16_t* const cb = &cb_[stride / 2 * y];
            const uint16_t* const cr = &cr_[stride / 2 * y];
            const uint16_t* const alpha = has_alpha() ? &alpha_[stride * y] : nullptr;
            const auto centered = [](uint16_t v) {
                return static_cast<float>(static_cast<int32_t>(v) - 32768);
            };

            for (uint32_t x = 0; x < header_.width; ++x, out += 4) {
                const uint32_t pair = x / 2;
                const float l = static_cast<float>(static_cast<int32_t>(luma[x]) - 4096) * kLuma;
                float u = centered(cb[pair]);
                float v = centered(cr[pair]);
                if (x % 2 != 0) {
                    // RAD halves the factors, which is the same.
                    u = (u + centered(cb[std::min(pair + 1, last)])) * 0.5f;
                    v = (v + centered(cr[std::min(pair + 1, last)])) * 0.5f;
                }

                out[0] = alpha != nullptr ? alpha[x] : kOpaque;
                out[1] = to_16_bits(v * m.cr_to_r + l);
                out[2] = to_16_bits(u * m.cb_to_g + v * m.cr_to_g + l);
                out[3] = to_16_bits(u * m.cb_to_b + l);
            }
        }
    }

    static constexpr Matrix kScan{0,  1,  8,  9,  2,  3,  10, 11, 16, 17, 24, 25, 18, 19, 26, 27,
                                  4,  5,  12, 20, 13, 6,  7,  14, 21, 28, 29, 22, 15, 23, 30, 31,
                                  32, 33, 40, 48, 41, 34, 35, 42, 49, 56, 57, 50, 43, 36, 37, 44,
                                  51, 58, 59, 52, 45, 38, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
    static constexpr Matrix kFieldScan{
        0,  8,  1,  9,  16, 24, 17, 25, 2,  10, 3,  11, 18, 26, 19, 27, 32, 40, 33, 34, 41, 48,
        56, 49, 42, 35, 43, 50, 57, 58, 51, 59, 4,  12, 5,  6,  13, 20, 28, 21, 14, 7,  15, 22,
        29, 36, 44, 37, 30, 23, 31, 38, 45, 52, 60, 53, 46, 39, 47, 54, 61, 62, 55, 63};

    Bytes data_;
    uint32_t width_;
    uint32_t height_;
    std::span<uint16_t> argb_;
    Header header_;
    bool has_alpha_sizes_{false};
    uint32_t scale_{0};  // the slice's, that the next two were made for
    std::array<uint16_t, kCoefficients> luma_scales_{};
    std::array<uint16_t, kCoefficients> chroma_scales_{};
    std::vector<uint16_t> y_;  // a row of macroblocks in 4:2:2
    std::vector<uint16_t> cb_;
    std::vector<uint16_t> cr_;
    std::vector<uint16_t> alpha_;  // the same for alpha
};

}  // namespace

bool is_prores(uint32_t tag) noexcept {
    switch (tag) {
        case fourcc("ap4x"):
        case fourcc("ap4h"):
        case fourcc("apch"):
        case fourcc("apcn"):
        case fourcc("apco"):
        case fourcc("apcs"):
            return true;
        default:
            return false;
    }
}

bool has_prores_alpha(Bytes start) noexcept {
    return start.size() >= 26 && be32(&start[4]) == fourcc("icpf") && still::be16(&start[8]) >= 18
        && ((start[25] & 15) == 1 || (start[25] & 15) == 2);
}

bool decode_prores_frame(Bytes data, uint32_t width, uint32_t height, std::span<uint16_t> argb) {
    return FrameDecoder(data, width, height, argb).run();
}

}  // namespace bink2::mov
