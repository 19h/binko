// RAD's QuickTime reader has a JPEG decoder of its own.
// It rounds and upsamples differently from the one for picture files in still_jpeg.cpp, and
// it takes other liberties with damaged data. Both are followed here.
#include "formats/mov/codecs.hpp"

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <string_view>
#include <utility>
#include <vector>

namespace bink2::mov {
namespace {

// RAD gives up on the whole frame.
struct BadFrame {};

constexpr uint8_t kNoMarker = 0xFF;

constexpr std::array<uint8_t, 64 + 16> kZigzag{
    0,
    1,
    8,
    16,
    9,
    2,
    3,
    10,
    17,
    24,
    32,
    25,
    18,
    11,
    4,
    5,
    12,
    19,
    26,
    33,
    40,
    48,
    41,
    34,
    27,
    20,
    13,
    6,
    7,
    14,
    21,
    28,
    35,
    42,
    49,
    56,
    57,
    50,
    43,
    36,
    29,
    22,
    15,
    23,
    30,
    37,
    44,
    51,
    58,
    59,
    52,
    45,
    38,
    31,
    39,
    46,
    53,
    60,
    61,
    54,
    47,
    55,
    62,
    63,
    // Runs can lead behind the end of a block.
    63,
    63,
    63,
    63,
    63,
    63,
    63,
    63,
    63,
    63,
    63,
    63,
    63,
    63,
    63,
    63};

using Block = std::array<int16_t, 64>;

class Input {
public:
    explicit Input(Bytes data)
        : data_(data) {
    }

    [[nodiscard]] bool at_end() const noexcept {
        return at_ >= data_.size();
    }

    uint8_t byte() noexcept {
        return at_end() ? uint8_t{0} : data_[at_++];
    }

    uint32_t be16() noexcept {
        const uint32_t high = byte();

        return high << 8 | byte();
    }

    void skip(int32_t bytes) noexcept {
        const size_t left = data_.size() - at_;

        at_ = bytes < 0 ? data_.size() : at_ + std::min(static_cast<size_t>(bytes), left);
    }

private:
    Bytes data_;
    size_t at_{0};
};

struct Huffman {
    static constexpr uint32_t kFastBits = 9;

    std::array<uint8_t, 1u << kFastBits> fast{};  // index of a short code, 255 for a long one
    std::array<uint16_t, 256> codes{};
    std::array<uint8_t, 256> values{};
    std::array<uint8_t, 257> sizes{};
    std::array<uint32_t, 18> ends{};
    std::array<int32_t, 17> deltas{};
    // Of AC tables: value, run and length of codes that fit into the 9 bits with their value.
    std::array<int16_t, 1u << kFastBits> fast_ac{};

    void build(const std::array<uint8_t, 16>& counts) {
        uint32_t k = 0;

        for (uint32_t i = 0; i < 16; ++i) {
            for (uint32_t j = 0; j < counts[i]; ++j) {
                if (k == 256) {
                    throw BadFrame{};
                }

                sizes[k++] = static_cast<uint8_t>(i + 1);
            }
        }

        sizes[k] = 0;
        const uint32_t count = k;
        uint32_t code = 0;
        k = 0;

        for (uint32_t size = 1; size <= 16; ++size, code <<= 1) {
            deltas[size] = static_cast<int32_t>(k - code);
            if (sizes[k] == size) {
                while (sizes[k] == size) {
                    codes[k++] = static_cast<uint16_t>(code++);
                }

                if (code - 1 >= 1u << size) {
                    throw BadFrame{};
                }
            }
            ends[size] = code << (16 - size);
        }

        ends[17] = UINT_MAX;
        fast.fill(255);

        for (uint32_t i = 0; i < count; ++i) {
            if (sizes[i] > kFastBits) {
                continue;
            }

            const uint32_t free_bits = kFastBits - sizes[i];

            std::fill_n(
                fast.begin() + (codes[i] << free_bits),
                1u << free_bits,
                static_cast<uint8_t>(i));
        }
    }

    void build_fast_ac() noexcept {
        for (uint32_t i = 0; i < fast_ac.size(); ++i) {
            fast_ac[i] = 0;
            if (fast[i] == 255) {
                continue;
            }

            const uint32_t symbol = values[fast[i]];
            const uint32_t run = symbol >> 4;
            const uint32_t bits = symbol & 15;
            const uint32_t size = sizes[fast[i]];

            if (bits == 0 || size + bits > kFastBits) {
                continue;
            }

            auto value =
                static_cast<int32_t>((i << size & (fast_ac.size() - 1)) >> (kFastBits - bits));
            if (value < 1 << (bits - 1)) {
                value += 1 - (1 << bits);
            }

            if (value >= -128 && value <= 127) {
                fast_ac[i] = static_cast<int16_t>(
                    value * 256 + static_cast<int32_t>(run * 16 + size + bits));
            }
        }
    }
};

struct Component {
    uint32_t id{0}, across{0}, down{0};  // blocks in a unit
    uint32_t quant{0}, dc{0}, ac{0};
    uint32_t width{0}, height{0};
    uint32_t stride{0}, rows{0};  // whole units
    int32_t dc_value{0};
    std::vector<uint8_t> samples;
    std::vector<Block> blocks;  // of a progressive picture

    [[nodiscard]] uint32_t blocks_across() const noexcept {
        return (width + 7) / 8;
    }

    [[nodiscard]] uint32_t blocks_down() const noexcept {
        return (height + 7) / 8;
    }

    [[nodiscard]] uint8_t* at(uint32_t x, uint32_t y) noexcept {
        return &samples[(size_t{y} * stride + x) * 8];
    }

    [[nodiscard]] Block& block(uint32_t x, uint32_t y) noexcept {
        return blocks[size_t{y} * (stride / 8) + x];
    }
};

constexpr int32_t kernel(double v) noexcept {
    return static_cast<int32_t>(v * 4096 + 0.5);
}

// The inverse transform works with 16-bit values that wrap around in sums and saturate in
// the results, as with SSE2.
template<uint32_t kShift, uint32_t kBias> void transform(std::array<int16_t, 8>& v) noexcept {
    const auto dot = [](int32_t a, int32_t ka, int32_t b, int32_t kb) {
        return static_cast<uint32_t>(a * ka) + static_cast<uint32_t>(b * kb);
    };
    const auto sum = [](int32_t a, int32_t b) {
        return int32_t{static_cast<int16_t>(a + b)};
    };

    constexpr int32_t k0 = kernel(0.5411961f);
    constexpr int32_t k1 = kernel(1.175875602f);
    constexpr int32_t k2 = kernel(-1.961570560f);
    constexpr int32_t k3 = kernel(-0.390180644f);
    const uint32_t even_2 = dot(v[2], k0, v[6], k0 + kernel(-1.847759065f));
    const uint32_t even_3 = dot(v[2], k0 + kernel(0.765366865f), v[6], k0);
    const auto even_0 = static_cast<uint32_t>(sum(v[0], v[4]) * 4096);
    const auto even_1 = static_cast<uint32_t>(sum(v[0], -v[4]) * 4096);
    const uint32_t even[4] = {even_0 + even_3, even_1 + even_2, even_1 - even_2, even_0 - even_3};

    const int32_t sum_17 = sum(v[1], v[7]);
    const int32_t sum_35 = sum(v[3], v[5]);
    const uint32_t both_0 = dot(sum_17, k1 + kernel(-0.899976223f), sum_35, k1);
    const uint32_t both_1 = dot(sum_17, k1, sum_35, k1 + kernel(-2.562915447f));
    const uint32_t odd[4] = {
        dot(v[5], k3, v[1], k3 + kernel(1.501321110f)) + both_0,
        dot(v[7], k2, v[3], k2 + kernel(3.072711026f)) + both_1,
        dot(v[5], k3 + kernel(2.053119869f), v[1], k3) + both_1,
        dot(v[7], k2 + kernel(0.298631336f), v[3], k2) + both_0};

    const auto out = [](uint32_t value) {
        return static_cast<int16_t>(
            std::clamp(static_cast<int32_t>(value + kBias) >> kShift, -32768, 32767));
    };

    for (size_t i = 0; i < 4; ++i) {
        v[i] = out(even[i] + odd[i]);
        v[7 - i] = out(even[i] - odd[i]);
    }
}

void draw(const Block& block, uint8_t* out, size_t stride) noexcept {
    std::array<std::array<int16_t, 8>, 8> columns;

    for (size_t x = 0; x < 8; ++x) {
        for (size_t y = 0; y < 8; ++y) {
            columns[x][y] = block[8 * y + x];
        }

        transform<10, 512>(columns[x]);
    }

    for (size_t y = 0; y < 8; ++y, out += stride) {
        std::array<int16_t, 8> row;

        for (size_t x = 0; x < 8; ++x) {
            row[x] = columns[x][y];
        }

        transform<17, 65536 + (128 << 17)>(row);

        for (size_t x = 0; x < 8; ++x) {
            out[x] = static_cast<uint8_t>(std::clamp<int16_t>(row[x], 0, 255));
        }
    }
}

// Upsamples a row for two output rows; `near` is the closer one. Returns what to show.
using Row = const uint8_t*;

Row resample(
    std::vector<uint8_t>& buffer,
    Row near,
    Row far,
    uint32_t width,
    uint32_t across,
    uint32_t down) {
    if (across == 1 && down == 1) {
        return near;
    }

    uint8_t* const out = buffer.data();

    if (across == 1 && down == 2) {
        for (uint32_t i = 0; i < width; ++i) {
            out[i] = static_cast<uint8_t>((3 * near[i] + far[i] + 2) >> 2);
        }
    } else if (across == 2 && down == 1) {
        out[0] = out[1] = near[0];

        if (width == 1) {
            return out;
        }

        out[1] = static_cast<uint8_t>((3 * near[0] + near[1] + 2) >> 2);

        for (uint32_t i = 1; i + 1 < width; ++i) {
            const int32_t v = 3 * near[i] + 2;

            out[2 * i] = static_cast<uint8_t>((v + near[i - 1]) >> 2);
            out[2 * i + 1] = static_cast<uint8_t>((v + near[i + 1]) >> 2);
        }

        // The weights of these two are the wrong way round in RAD.
        out[2 * width - 2] = static_cast<uint8_t>((3 * near[width - 2] + near[width - 1] + 2) >> 2);
        out[2 * width - 1] = near[width - 1];
    } else if (across == 2 && down == 2) {
        int32_t v = 3 * near[0] + far[0];

        out[0] = static_cast<uint8_t>((v + 2) >> 2);

        for (uint32_t i = 1; i < width; ++i) {
            const int32_t before = std::exchange(v, 3 * near[i] + far[i]);

            out[2 * i - 1] = static_cast<uint8_t>((3 * before + v + 8) >> 4);
            out[2 * i] = static_cast<uint8_t>((3 * v + before + 8) >> 4);
        }

        out[2 * width - 1] = static_cast<uint8_t>((v + 2) >> 2);
    } else {
        for (uint32_t i = 0; i < width; ++i) {
            std::fill_n(out + size_t{i} * across, across, near[i]);
        }
    }

    return out;
}

// a * b / 255
uint8_t multiply(uint32_t a, uint32_t b) noexcept {
    const uint32_t v = a * b + 128;

    return static_cast<uint8_t>((v + (v >> 8)) >> 8);
}

class Decoder {
public:
    explicit Decoder(Bytes data)
        : in_(data) {
    }

    void decode(uint32_t width, uint32_t height, std::span<uint8_t> bgra) {
        if (next_marker() != 0xD8) {
            throw BadFrame{};
        }

        read_header();

        if (width_ != width || height_ != height) {
            throw BadFrame{};
        }

        read_scans();

        if (is_progressive_) {
            draw_blocks();
        }

        show(bgra);
    }

private:
    uint8_t next_marker() noexcept {
        if (marker_ != kNoMarker) {
            return std::exchange(marker_, kNoMarker);
        }

        if (in_.byte() != 0xFF) {
            return kNoMarker;
        }

        uint8_t marker = 0xFF;

        while (marker == 0xFF) {
            marker = in_.byte();
        }

        return marker;
    }

    void read_header() {
        uint8_t marker = next_marker();

        while (marker != 0xC0 && marker != 0xC1 && marker != 0xC2) {
            read_segment(marker);

            for (marker = next_marker(); marker == kNoMarker; marker = next_marker()) {
                if (in_.at_end()) {
                    throw BadFrame{};
                }
            }
        }

        is_progressive_ = marker == 0xC2;
        read_frame_header();
    }

    void read_scans() {
        bool has_scan = false;

        for (uint8_t marker = next_marker(); marker != 0xD9;) {
            if (marker == 0xDA) {
                read_scan_header();
                read_scan();
                has_scan = true;

                if (marker_ == kNoMarker) {
                    marker_ = find_marker();
                }

                marker = next_marker();

                if (marker < 0xD0 || marker > 0xD7) {
                    continue;
                }
            } else if (marker == 0xDC) {
                const uint32_t length = in_.be16();
                const uint32_t rows = in_.be16();

                if (length != 4 || rows != height_) {
                    throw BadFrame{};
                }
            } else {
                read_segment(marker);
            }

            marker = next_marker();
        }

        if (!has_scan) {
            throw BadFrame{};
        }
    }

    // Skips data behind a scan that doesn't belong to anything.
    uint8_t find_marker() noexcept {
        while (!in_.at_end()) {
            uint8_t b = in_.byte();

            while (b == 0xFF) {
                if (in_.at_end()) {
                    return kNoMarker;
                }

                b = in_.byte();

                if (b != 0 && b != 0xFF) {
                    return b;
                }
            }
        }

        return kNoMarker;
    }

    void read_segment(uint8_t marker) {
        if (marker == 0xDD) {
            if (in_.be16() != 4) {
                throw BadFrame{};
            }

            restart_interval_ = in_.be16();

            return;
        }

        if (marker == 0xDB || marker == 0xC4) {
            auto left = static_cast<int32_t>(in_.be16()) - 2;

            while (left > 0) {
                left -= marker == 0xDB ? read_quantizer() : read_huffman();
            }

            if (left != 0) {
                throw BadFrame{};
            }

            return;
        }

        if ((marker < 0xE0 || marker > 0xEF) && marker != 0xFE) {
            throw BadFrame{};
        }

        auto left = static_cast<int32_t>(in_.be16()) - 2;

        if (left < 0) {
            throw BadFrame{};
        }

        // The whole name is read, even if it isn't the right one.
        const auto starts_with = [this](std::string_view name) {
            bool is_same = true;

            for (const char c : name) {
                is_same = (in_.byte() == static_cast<uint8_t>(c)) && is_same;
            }

            return is_same;
        };

        if (marker == 0xE0 && left >= 5) {
            left -= 5;

            if (starts_with({"JFIF\0", 5})) {
                has_jfif_ = true;
            }
        } else if (marker == 0xEE && left >= 12) {
            left -= 6;

            if (starts_with({"Adobe\0", 6})) {
                in_.byte();
                in_.be16();
                in_.be16();
                adobe_transform_ = in_.byte();
                left -= 6;
            }
        }

        in_.skip(left);
    }

    int32_t read_quantizer() {
        const uint32_t head = in_.byte();
        const bool is_wide = head >> 4 == 1;

        if (head >> 4 > 1 || (head & 15) > 3) {
            throw BadFrame{};
        }

        for (size_t i = 0; i < 64; ++i) {
            quantizers_[head & 15][kZigzag[i]] =
                static_cast<uint16_t>(is_wide ? in_.be16() : in_.byte());
        }

        return is_wide ? 129 : 65;
    }

    int32_t read_huffman() {
        const uint32_t head = in_.byte();

        if (head >> 4 > 1 || (head & 15) > 3) {
            throw BadFrame{};
        }

        std::array<uint8_t, 16> counts;
        uint32_t count = 0;

        for (uint8_t& c : counts) {
            count += c = in_.byte();
        }

        if (count > 256) {
            throw BadFrame{};
        }

        const bool is_ac = head >> 4 == 1;
        Huffman& table = (is_ac ? ac_ : dc_)[head & 15];

        table.build(counts);

        for (uint32_t i = 0; i < count; ++i) {
            table.values[i] = in_.byte();
        }

        if (is_ac) {
            table.build_fast_ac();
        }

        return static_cast<int32_t>(17 + count);
    }

    void read_frame_header() {
        const uint32_t length = in_.be16();

        if (length < 11 || in_.byte() != 8) {
            throw BadFrame{};
        }

        height_ = in_.be16();
        width_ = in_.be16();
        const uint32_t count = in_.byte();

        if (width_ == 0 || height_ == 0 || (count != 1 && count != 3 && count != 4)
            || length != 8 + 3 * count) {
            throw BadFrame{};
        }

        components_.resize(count);

        for (size_t i = 0; i < count; ++i) {
            Component& c = components_[i];

            c.id = in_.byte();
            if (count == 3 && c.id == static_cast<uint8_t>("RGB"[i])) {
                ++rgb_names_;
            }

            const uint32_t sampling = in_.byte();

            c.across = sampling >> 4;
            c.down = sampling & 15;

            if (c.across - 1 > 3 || c.down - 1 > 3) {
                throw BadFrame{};
            }

            c.quant = in_.byte();

            if (c.quant > 3) {
                throw BadFrame{};
            }

            across_ = std::max(across_, c.across);
            down_ = std::max(down_, c.down);
        }

        if (uint64_t{width_} * height_ * count > INT_MAX) {
            throw BadFrame{};
        }

        for (const Component& c : components_) {
            if (across_ % c.across != 0 || down_ % c.down != 0) {
                throw BadFrame{};
            }
        }

        units_across_ = (width_ + 8 * across_ - 1) / (8 * across_);
        units_down_ = (height_ + 8 * down_ - 1) / (8 * down_);

        for (Component& c : components_) {
            c.width = (width_ * c.across + across_ - 1) / across_;
            c.height = (height_ * c.down + down_ - 1) / down_;
            c.stride = units_across_ * c.across * 8;
            c.rows = units_down_ * c.down * 8;
        }
    }

    void read_scan_header() {
        const uint32_t length = in_.be16();
        const uint32_t count = in_.byte();

        if (count - 1 > 3 || count > components_.size() || length != 6 + 2 * count) {
            throw BadFrame{};
        }

        scan_.clear();

        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t id = in_.byte();
            const uint32_t tables = in_.byte();
            const auto c = std::ranges::find(components_, id, &Component::id);

            if (c == components_.end() || tables >> 4 > 3 || (tables & 15) > 3) {
                throw BadFrame{};
            }

            c->dc = tables >> 4;
            c->ac = tables & 15;
            scan_.push_back(&*c);
        }

        first_ = in_.byte();
        last_ = in_.byte();
        const uint32_t steps = in_.byte();

        high_ = steps >> 4;
        low_ = steps & 15;

        if (is_progressive_) {
            if (first_ > 63 || last_ > 63 || first_ > last_ || high_ > 13 || low_ > 13) {
                throw BadFrame{};
            }
        } else if (first_ != 0 || steps != 0) {
            throw BadFrame{};
        }
    }

    void reset() noexcept {
        for (Component& c : components_) {
            c.dc_value = 0;
        }

        bits_ = have_ = eob_run_ = 0;
        has_ended_ = false;
        marker_ = kNoMarker;
        left_ = restart_interval_ != 0 ? restart_interval_ : INT_MAX;
    }

    // Returns false when the scan is over.
    bool count_unit() noexcept {
        if (--left_ > 0) {
            return true;
        }

        if (have_ < 24) {
            fill();
        }

        if (marker_ < 0xD0 || marker_ > 0xD7) {
            return false;
        }

        reset();

        return true;
    }

    void read_scan() {
        for (Component& c : components_) {
            if (is_progressive_) {
                c.blocks.resize(size_t{c.stride / 8} * (c.rows / 8));
            }

            c.samples.resize(size_t{c.stride} * c.rows);
        }

        reset();

        if (scan_.size() == 1) {
            Component& c = *scan_[0];

            for (uint32_t y = 0; y < c.blocks_down(); ++y) {
                for (uint32_t x = 0; x < c.blocks_across(); ++x) {
                    // RAD drops the blocks of a progressive scan whose bits it has already buffered
                    // when it comes to the marker behind them. stb_image has no such test.
                    if (!is_progressive_ || !has_ended_) {
                        read_block(c, x, y);
                    }

                    if (!count_unit()) {
                        return;
                    }
                }
            }

            return;
        }

        for (uint32_t unit_y = 0; unit_y < units_down_; ++unit_y) {
            for (uint32_t unit_x = 0; unit_x < units_across_; ++unit_x) {
                for (Component* const c : scan_) {
                    for (uint32_t y = 0; y < c->down; ++y) {
                        for (uint32_t x = 0; x < c->across; ++x) {
                            read_block(*c, unit_x * c->across + x, unit_y * c->down + y);
                        }
                    }
                }

                if (!count_unit()) {
                    return;
                }
            }
        }
    }

    void read_block(Component& c, uint32_t x, uint32_t y) {
        if (!is_progressive_) {
            Block block{};

            read_whole(c, block);
            draw(block, c.at(x, y), c.stride);
        } else if (first_ == 0 || scan_.size() != 1) {
            read_progressive_dc(c, c.block(x, y));
        } else if (high_ == 0) {
            read_first_ac(ac_[c.ac], c.block(x, y));
        } else {
            refine_ac(ac_[c.ac], c.block(x, y));
        }
    }

    void fill() noexcept {
        do {
            uint32_t b = has_ended_ ? 0u : in_.byte();

            if (b == 0xFF) {
                uint8_t marker = in_.byte();
                while (marker == 0xFF) {
                    marker = in_.byte();
                }

                if (marker != 0) {
                    marker_ = marker;
                    has_ended_ = true;

                    return;
                }
            }

            bits_ |= b << (24 - have_);
            have_ += 8;
        } while (have_ <= 24);
    }

    // Missing bits are zeros, even if there are some.
    uint32_t take(uint32_t count) noexcept {
        if (have_ < static_cast<int32_t>(count)) {
            fill();
        }

        if (have_ < static_cast<int32_t>(count) || count == 0) {
            return 0;
        }

        const uint32_t v = bits_ >> (32 - count);

        bits_ <<= count;
        have_ -= static_cast<int32_t>(count);

        return v;
    }

    int32_t take_signed(uint32_t count) noexcept {
        if (have_ < static_cast<int32_t>(count)) {
            fill();
        }

        if (have_ < static_cast<int32_t>(count) || count == 0) {
            return 0;
        }

        const bool is_negative = bits_ >> 31 == 0;
        const auto v = static_cast<int32_t>(take(count));

        return is_negative ? v + 1 - (1 << count) : v;
    }

    uint32_t take_symbol(const Huffman& table) {
        if (have_ < 16) {
            fill();
        }

        uint32_t size = 0;
        uint32_t index = table.fast[bits_ >> (32 - Huffman::kFastBits)];

        if (index != 255) {
            size = table.sizes[index];
        } else {
            size = Huffman::kFastBits + 1;
            while (bits_ >> 16 >= table.ends[size]) {
                ++size;
            }

            if (size == 17) {
                throw BadFrame{};
            }

            index = (bits_ >> (32 - size)) + static_cast<uint32_t>(table.deltas[size]);
        }

        if (static_cast<int32_t>(size) > have_ || index > 255) {
            throw BadFrame{};
        }

        bits_ <<= size;
        have_ -= static_cast<int32_t>(size);

        return table.values[index];
    }

    // Takes a short AC code with its value. Returns 0 if there is none.
    int32_t take_fast_ac(const Huffman& table) {
        if (have_ < 16) {
            fill();
        }

        const int32_t code = table.fast_ac[bits_ >> (32 - Huffman::kFastBits)];
        const int32_t size = code & 15;

        if (size > have_) {
            throw BadFrame{};
        }

        bits_ <<= size;
        have_ -= size;

        return code;
    }

    int32_t take_dc(Component& c, int32_t factor) {
        if (have_ < 16) {
            fill();
        }

        const uint32_t size = take_symbol(dc_[c.dc]);

        if (size > 15) {
            throw BadFrame{};
        }

        const int64_t value = int64_t{c.dc_value} + take_signed(size);

        if (value != static_cast<int32_t>(value)) {
            throw BadFrame{};
        }

        c.dc_value = static_cast<int32_t>(value);

        const int64_t product = value * factor;

        if (product != static_cast<int16_t>(product)) {
            throw BadFrame{};
        }

        return static_cast<int32_t>(product);
    }

    void read_whole(Component& c, Block& block) {
        const std::array<uint16_t, 64>& quantizer = quantizers_[c.quant];
        const Huffman& table = ac_[c.ac];

        block[0] = static_cast<int16_t>(take_dc(c, quantizer[0]));

        const auto put = [&block, &quantizer](uint32_t k, int32_t value) {
            const size_t at = kZigzag[k];

            block[at] = static_cast<int16_t>(value * quantizer[at]);
        };

        for (uint32_t k = 1; k < 64;) {
            if (const int32_t code = take_fast_ac(table); code != 0) {
                k += static_cast<uint32_t>(code) >> 4 & 15;
                put(k++, code >> 8);
                continue;
            }

            const uint32_t symbol = take_symbol(table);
            const uint32_t size = symbol & 15;

            if (size != 0) {
                k += symbol >> 4;

                const int32_t value = take_signed(size);

                put(k++, value);
            } else if (symbol == 0xF0) {
                k += 16;
            } else {
                return;
            }
        }
    }

    void read_progressive_dc(Component& c, Block& block) {
        if (last_ != 0) {
            throw BadFrame{};
        }

        const int32_t step = 1 << low_;

        if (high_ == 0) {
            block[0] = static_cast<int16_t>(take_dc(c, step));
        } else {
            if (have_ < 16) {
                fill();
            }

            if (take(1) != 0) {
                block[0] = static_cast<int16_t>(block[0] + step);
            }
        }
    }

    void read_first_ac(const Huffman& table, Block& block) {
        if (eob_run_ != 0) {
            --eob_run_;

            return;
        }

        const int32_t step = 1 << low_;

        for (uint32_t k = first_; k <= last_;) {
            if (const int32_t code = take_fast_ac(table); code != 0) {
                k += static_cast<uint32_t>(code) >> 4 & 15;
                block[kZigzag[k++]] = static_cast<int16_t>((code >> 8) * step);
                continue;
            }

            const uint32_t symbol = take_symbol(table);
            const uint32_t run = symbol >> 4;
            const uint32_t size = symbol & 15;

            if (size != 0) {
                k += run;

                block[kZigzag[k++]] = static_cast<int16_t>(take_signed(size) * step);
            } else if (run == 15) {
                k += 16;
            } else {
                eob_run_ = (1u << run) + take(run) - 1;

                return;
            }
        }
    }

    void refine(int16_t& value) noexcept {
        const int32_t step = 1 << low_;

        if (take(1) != 0 && (value & step) == 0) {
            value = static_cast<int16_t>(value > 0 ? value + step : value - step);
        }
    }

    void refine_ac(const Huffman& table, Block& block) {
        if (eob_run_ != 0) {
            --eob_run_;

            for (uint32_t k = first_; k <= last_; ++k) {
                if (int16_t& value = block[kZigzag[k]]; value != 0) {
                    refine(value);
                }
            }

            return;
        }

        for (uint32_t k = first_; k <= last_;) {
            const uint32_t symbol = take_symbol(table);
            const uint32_t size = symbol & 15;
            uint32_t run = symbol >> 4;
            int32_t next = 0;

            if (size == 1) {
                next = take(1) != 0 ? 1 << low_ : -(1 << low_);
            } else if (size != 0) {
                throw BadFrame{};
            } else if (run != 15) {
                eob_run_ = (1u << run) - 1 + take(run);
                run = 64;
            }

            while (k <= last_) {
                int16_t& value = block[kZigzag[k++]];

                if (value != 0) {
                    refine(value);
                } else if (run-- == 0) {
                    value = static_cast<int16_t>(next);
                    break;
                }
            }
        }
    }

    void draw_blocks() noexcept {
        for (Component& c : components_) {
            for (uint32_t y = 0; y < c.blocks_down(); ++y) {
                for (uint32_t x = 0; x < c.blocks_across(); ++x) {
                    Block& block = c.block(x, y);

                    for (size_t i = 0; i < 64; ++i) {
                        block[i] = static_cast<int16_t>(block[i] * quantizers_[c.quant][i]);
                    }

                    draw(block, c.at(x, y), c.stride);
                }
            }
        }
    }

    void show(std::span<uint8_t> bgra) {
        struct Rows {
            std::vector<uint8_t> buffer;
            Row upper, lower;
            uint32_t width, across, down, step, y;
        };

        std::vector<Rows> rows;

        for (const Component& c : components_) {
            const uint32_t across = across_ / c.across;
            const uint32_t down = down_ / c.down;
            const Row first = c.samples.data();

            rows.push_back(
                {std::vector<uint8_t>(size_t{width_} + 4),
                 first,
                 first,
                 (width_ + across - 1) / across,
                 across,
                 down,
                 down / 2,
                 0});
        }

        const size_t count = rows.size();
        const bool is_rgb =
            count == 3 && (rgb_names_ == 3 || (adobe_transform_ == 0 && !has_jfif_));
        uint8_t* out = bgra.data();

        for (uint32_t y = 0; y < height_; ++y) {
            std::array<Row, 4> in{};

            for (size_t i = 0; i < count; ++i) {
                Rows& r = rows[i];
                const bool is_lower = r.step >= r.down / 2;

                in[i] = resample(
                    r.buffer,
                    is_lower ? r.lower : r.upper,
                    is_lower ? r.upper : r.lower,
                    r.width,
                    r.across,
                    r.down);

                if (++r.step < r.down) {
                    continue;
                }

                r.step = 0;
                r.upper = r.lower;

                if (++r.y < components_[i].height) {
                    r.lower += components_[i].stride;
                }
            }

            for (uint32_t x = 0; x < width_; ++x, out += 4) {
                const uint32_t black = count == 4 ? in[3][x] : 255u;

                if (count == 1) {
                    out[0] = out[1] = out[2] = in[0][x];
                } else if (is_rgb) {
                    for (size_t i = 0; i < 3; ++i) {
                        out[2 - i] = in[i][x];
                    }
                } else if (count == 4 && adobe_transform_ == 0) {
                    for (size_t i = 0; i < 3; ++i) {
                        out[2 - i] = multiply(in[i][x], black);
                    }
                } else {
                    convert(in[0][x], in[1][x] - 128, in[2][x] - 128, out);

                    if (count == 4 && adobe_transform_ == 2) {
                        for (size_t i = 0; i < 3; ++i) {
                            out[i] = multiply(255u - out[i], black);
                        }
                    }
                }

                out[3] = 255;
            }
        }
    }

    static void convert(int32_t luma, int32_t cb, int32_t cr, uint8_t* bgr) noexcept {
        const int32_t y = (luma << 20) + (1 << 19);
        const auto to_byte = [](int32_t v) {
            return static_cast<uint8_t>(std::clamp(v >> 20, 0, 255));
        };

        bgr[0] = to_byte(y + cb * (7258 << 8));
        bgr[1] = to_byte(y - cr * (2925 << 8) + ((-cb * (1410 << 8)) & ~0xFFFF));
        bgr[2] = to_byte(y + cr * (5743 << 8));
    }

    Input in_;
    uint8_t marker_{kNoMarker};

    std::array<std::array<uint16_t, 64>, 4> quantizers_{};
    std::array<Huffman, 4> dc_{}, ac_{};
    uint32_t restart_interval_{0};
    bool has_jfif_{false};
    int32_t adobe_transform_{-1};

    bool is_progressive_{false};
    uint32_t width_{0}, height_{0};
    uint32_t across_{1}, down_{1};  // most blocks of a component in a unit
    uint32_t units_across_{0}, units_down_{0};
    uint32_t rgb_names_{0};
    std::vector<Component> components_;

    // The current scan.
    std::vector<Component*> scan_;
    uint32_t first_{0}, last_{0}, high_{0}, low_{0};
    uint32_t bits_{0};
    int32_t have_{0};
    bool has_ended_{false};
    int32_t left_{0};
    uint32_t eob_run_{0};
};

}  // namespace

bool decode_jpeg_frame(Bytes data, uint32_t width, uint32_t height, std::span<uint8_t> bgra) {
    try {
        Decoder(data).decode(width, height, bgra);

        return true;
    } catch (const BadFrame&) {
        return false;
    }
}

}  // namespace bink2::mov
