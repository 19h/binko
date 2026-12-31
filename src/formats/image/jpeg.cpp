// JPEG reader with the arithmetic of RAD's picture library.
//
// The inverse transform is the accurate integer one of the Independent JPEG Group (with a 16-bit
// workspace). Chroma is enlarged by repeating samples, and the YCbCr factors are rounded towards
// zero, so colors differ by one step from what other decoders give. The input window is modelled
// exactly, because it decides where a truncated file is still accepted: once the data ends, up to
// 4096 zero bytes are supplied, but only while unread bits remain.

#include "formats/image/image_formats.hpp"

#include <algorithm>
#include <cstring>

namespace bink2::still {
namespace {

constexpr uint8_t kZigzag[80] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
                                 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                                 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                                 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
                                 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63};

constexpr int kWindow = 0x10000;
constexpr int kWindowReserve = 32;
constexpr int kMaxPaddingBytes = 0x1000;
constexpr uint32_t kMaxBlocksPerMcu = 10;

struct OutOfData {};

enum class Parsed {
    Scan,
    EndOfImage,
    Damaged
};

enum class Color {
    YccToRgb,
    Keep,
    YcckToRgb
};

// The shift counts of damaged streams may exceed the operand size; x86 takes them modulo 32.
constexpr uint32_t shl(uint32_t v, int n) noexcept {
    return v << (n & 31);
}

constexpr uint32_t shr(uint32_t v, int n) noexcept {
    return v >> (n & 31);
}

uint8_t clamp8(int v) noexcept {
    return static_cast<uint8_t>(std::clamp(v, 0, 255));
}

struct HuffmanTable {
    std::array<uint16_t, 256> short_length{};
    std::array<uint8_t, 256> short_value{};
    std::array<uint8_t, 256> values{};
    std::array<int32_t, 18> max_code{};
    std::array<uint16_t, 17> min_code{};
    std::array<uint16_t, 17> first_value{};

    HuffmanTable() noexcept {
        max_code.fill(-1);
        max_code[17] = 0xFFFFF;
    }

    bool build(const std::array<uint8_t, 16>& counts) {
        uint32_t total = 0;
        for (const uint8_t n : counts) {
            total += n;
        }
        if (total > 256) {
            return false;
        }

        short_length.fill(0);
        uint32_t code = 0;
        uint32_t next = 0;
        bool started = false;

        for (int length = 1; length <= 16; ++length) {
            const uint32_t n = counts[static_cast<size_t>(length - 1)];
            max_code[static_cast<size_t>(length)] = -1;
            if (started) {
                code <<= 1;
            }
            if (n == 0) {
                continue;
            }
            started = true;
            min_code[static_cast<size_t>(length)] = static_cast<uint16_t>(code);
            first_value[static_cast<size_t>(length)] = static_cast<uint16_t>(next);
            for (uint32_t i = 0; i < n; ++i, ++code, ++next) {
                if (length > 8) {
                    continue;
                }
                const uint32_t at = code << (8 - length);
                const uint32_t span = 1u << (8 - length);
                if (at + span > 256u) {
                    return false;  // More codes than the length allows.
                }
                for (uint32_t k = 0; k < span; ++k) {
                    short_length[at + k] = static_cast<uint16_t>(length);
                    short_value[at + k] = values[next];
                }
            }
            max_code[static_cast<size_t>(length)] = static_cast<uint16_t>(code - 1u);
        }

        return true;
    }
};

struct Component {
    uint32_t id = 0;
    uint32_t h = 0, v = 0;
    uint32_t quant = 0;
    uint32_t dc_table = 0, ac_table = 0;
    uint16_t predictor = 0;
    uint32_t blocks_wide = 0, blocks_high = 0;
    std::vector<int16_t> coefficients;
    size_t cursor = 0;                    // Next block of `coefficients`.
    std::vector<uint8_t> samples;         // One MCU at full resolution.
    std::array<uint32_t, 16> block_at{};  // Where the blocks of the MCU start in `samples`.
};

using Block = std::array<int16_t, 64>;

// One pass of the inverse transform; the caller rounds and shifts the 32-bit sums.
void inverse_transform_1d(const std::array<int32_t, 8>& in, std::array<uint32_t, 8>& out) noexcept {
    const auto u = [&](size_t i) {
        return static_cast<uint32_t>(in[i]);
    };

    const uint32_t even = 4433u * (u(2) + u(6));
    const uint32_t even_low = even - 15137u * u(6);
    const uint32_t even_high = even + 6270u * u(2);
    const uint32_t sum = (u(0) + u(4)) << 13;
    const uint32_t difference = (u(0) - u(4)) << 13;

    const uint32_t odd = 9633u * (u(1) + u(3) + u(5) + u(7));
    const uint32_t outer = 0u - 7373u * (u(7) + u(1));
    const uint32_t inner = 0u - 20995u * (u(5) + u(3));
    const uint32_t high = odd - 16069u * (u(7) + u(3));
    const uint32_t low = odd - 3196u * (u(5) + u(1));
    const uint32_t odd0 = outer + high + 2446u * u(7);
    const uint32_t odd1 = inner + low + 16819u * u(5);
    const uint32_t odd2 = inner + high + 25172u * u(3);
    const uint32_t odd3 = outer + low + 12299u * u(1);

    out[0] = sum + even_high + odd3;
    out[7] = sum + even_high - odd3;
    out[1] = difference + even_low + odd2;
    out[6] = difference + even_low - odd2;
    out[2] = difference - even_low + odd1;
    out[5] = difference - even_low - odd1;
    out[3] = sum - even_high + odd0;
    out[4] = sum - even_high - odd0;
}

void inverse_transform(
    const Block& coefficients,
    const std::array<uint16_t, 64>& quant,
    std::array<uint8_t, 64>& pixels) noexcept {
    Block work{};
    std::array<int32_t, 8> in{};
    std::array<uint32_t, 8> out{};

    for (size_t x = 0; x < 8; ++x) {
        for (size_t y = 0; y < 8; ++y) {
            in[y] = static_cast<int16_t>(
                coefficients[y * 8 + x] * static_cast<int32_t>(quant[y * 8 + x]));
        }
        inverse_transform_1d(in, out);
        for (size_t y = 0; y < 8; ++y) {
            work[y * 8 + x] = static_cast<int16_t>(static_cast<int32_t>(out[y] + 1024u) >> 11);
        }
    }

    for (size_t y = 0; y < 8; ++y) {
        for (size_t x = 0; x < 8; ++x) {
            in[x] = work[y * 8 + x];
        }
        inverse_transform_1d(in, out);
        for (size_t x = 0; x < 8; ++x) {
            const int value = static_cast<int>(((out[x] + 0x20000u) >> 18) & 0x3FFu);
            pixels[y * 8 + x] = clamp8((value >= 512 ? value - 1024 : value) + 128);
        }
    }
}

struct YccTables {
    std::array<int16_t, 256> cr_to_r{}, cb_to_b{};
    std::array<int32_t, 256> cr_to_g{}, cb_to_g{};

    constexpr YccTables() noexcept {
        for (int i = 0; i < 256; ++i) {
            const int v = i - 128;
            const auto at = static_cast<size_t>(i);
            cr_to_r[at] = static_cast<int16_t>((91881 * v + 0x8000) / 0x10000);
            cb_to_b[at] = static_cast<int16_t>((116130 * v + 0x8000) / 0x10000);
            cr_to_g[at] = 0x8000 - 46802 * v;
            cb_to_g[at] = -22554 * v;
        }
    }
};

constexpr YccTables kYcc;

class Decoder {
public:
    Decoder(Bytes source, Bytes table_file, const JpegTables* shared, bool old_style)
        : source_(source)
        , table_file_(table_file)
        , shared_(shared)
        , old_style_(old_style)
        , window_(static_cast<size_t>(kWindow) + 256u) {
    }

    bool read_header() noexcept {
        try {
            return parse(true) == Parsed::Scan;
        } catch (const OutOfData&) {
            return false;
        }
    }

    [[nodiscard]] uint32_t width() const noexcept {
        return width_;
    }

    [[nodiscard]] uint32_t height() const noexcept {
        return height_;
    }

    [[nodiscard]] uint32_t component_count() const noexcept {
        return count_;
    }

    bool decode(const JpegTarget& target, bool always_ycc, uint32_t rows_per_reset) {
        if (!prepare()) {
            return false;
        }

        try {
            return decode_image(target, always_ycc, rows_per_reset);
        } catch (const OutOfData&) {
            return false;
        }
    }

private:
    // ---- Input window ----

    void refill() {
        const int64_t next = static_cast<int64_t>(next_) + position_ - size_;
        if (next >= 0) {
            next_ = static_cast<size_t>(next);
        }
        const size_t left = next_ < source_.size() ? source_.size() - next_ : 0u;
        const size_t n = std::min(left, static_cast<size_t>(kWindow));
        if (n != 0) {
            std::memcpy(window_.data(), source_.data() + next_, n);
        }
        next_ += n;
        size_ = static_cast<int>(n);

        if (n == 0 && bit_count_ == 0) {
            if (scans_ == 0) {
                throw OutOfData{};
            }
            ended_ = true;

            return;
        }

        window_start_ += static_cast<uint32_t>(position_);
        limit_ = size_ > kWindowReserve ? size_ - kWindowReserve : size_;
        position_ = 0;
    }

    void fill_bits() noexcept {
        while (bit_count_ <= 24 && position_ < size_) {
            const uint8_t* const p = window_.data() + position_;
            position_ += p[0] == 0xFF && p[1] == 0 ? 2 : 1;
            bits_ = (bits_ << 8) | p[0];
            bit_count_ += 8;
        }
    }

    void pad_bits(int wanted) {
        for (; bit_count_ < wanted; bit_count_ += 8) {
            if (++padding_ > kMaxPaddingBytes) {
                throw OutOfData{};
            }
            bits_ <<= 8;
        }
    }

    uint32_t fetch(int n) {
        if (position_ >= limit_) {
            refill();
        }
        fill_bits();
        pad_bits(n);
        if (n == 0) {
            return 0;
        }
        bit_count_ -= n;

        return (shl(1, n) - 1u) & shr(bits_, bit_count_);
    }

    uint32_t take(int n) {
        if (bit_count_ < n) {
            return fetch(n);
        }
        bit_count_ -= n;

        return (shl(1, n) - 1u) & shr(bits_, bit_count_);
    }

    uint8_t symbol(const std::vector<HuffmanTable>& tables, uint32_t id) {
        if (id >= tables.size()) {
            throw OutOfData{};
        }
        const HuffmanTable& table = tables[id];
        if (bit_count_ < 8) {
            fetch(0);
        }

        int length = 1;
        if (bit_count_ >= 8) {
            const uint8_t next = static_cast<uint8_t>(bits_ >> (bit_count_ - 8));
            if (table.short_length[next] != 0) {
                bit_count_ -= table.short_length[next];

                return table.short_value[next];
            }
            length = 9;
        }
        int32_t code = static_cast<int32_t>(take(length));
        while (code > table.max_code[static_cast<size_t>(length)]) {
            code = code * 2 + static_cast<int32_t>(take(1));
            ++length;
        }
        if (length > 16) {
            throw OutOfData{};
        }
        const int32_t at = code + table.first_value[static_cast<size_t>(length)]
            - table.min_code[static_cast<size_t>(length)];

        return at >= 0 && at < 256 ? table.values[static_cast<size_t>(at)] : uint8_t{0};
    }

    // A signed value of `n` bits.
    int16_t signed_bits(int n) {
        if (n == 0) {
            return 0;
        }
        uint32_t v = take(n);
        if (static_cast<int32_t>(v) < static_cast<int32_t>(shl(1, n - 1))) {
            v += 1u - shl(1, n);
        }

        return static_cast<int16_t>(v);
    }

    // Looks for the next marker in the entropy-coded data and starts a new restart interval.
    void resynchronize(int* end_of_band_run) {
        bit_count_ &= 0xF8;
        uint32_t code = 0;
        do {
            do {
                if (position_ >= limit_) {
                    refill();
                }
                fill_bits();
                pad_bits(8);
                bit_count_ -= 8;
            } while (static_cast<uint8_t>(shr(bits_, bit_count_)) != 0xFF);
            do {
                code = fetch(8);
            } while (code == 255);
        } while (code == 0);

        for (uint32_t i = 0; i < count_; ++i) {
            components_[i].predictor = 0;
        }
        if (end_of_band_run != nullptr) {
            *end_of_band_run = 0;
        }
        restart_left_ = restart_interval_;
    }

    void before_block(int* end_of_band_run) {
        if (restart_interval_ != 0 && restart_left_ == 0) {
            resynchronize(end_of_band_run);
        }
    }

    // Whole bytes that were read ahead go back to the input before the next header.
    void return_bits() {
        position_ -= bit_count_ >> 3;
        bit_count_ = 0;
        if (position_ < 0) {
            refill();
        }
    }

    // ---- Markers ----

    Parsed parse(bool header_only) {
        bool expect_start = header_only;
        for (;;) {
            if (position_ >= limit_) {
                refill();
                if (ended_) {
                    return Parsed::Scan;
                }
            }
            const uint8_t* p = window_.data() + position_;

            if (p[0] != 0xFF) {
                ++position_;
                continue;
            }
            const uint8_t marker = p[1];

            if (expect_start) {
                if (marker != 0xD8) {
                    return Parsed::Damaged;
                }
                expect_start = false;
                position_ += 2;
                continue;
            }
            const int length = be16(p + 2);
            if (marker == 0xFF) {
                ++position_;
            } else if (marker <= 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
                position_ += 2;
            } else if ((marker >= 0xC0 && marker <= 0xC3) || (marker >= 0xC9 && marker <= 0xCB)) {
                if (!read_frame_header(p)) {
                    return Parsed::Damaged;
                }
                position_ += length + 2;
            } else if (marker == 0xD9) {
                return header_only ? Parsed::Damaged : Parsed::EndOfImage;
            } else if (marker == 0xDA) {
                if (!header_only) {
                    if (position_ + length > limit_) {
                        refill();
                    }
                    read_scan_header(window_.data() + position_, length);
                    position_ += length + 2;
                }

                return Parsed::Scan;
            } else if (marker == 0xE0 || marker == 0xE1 || marker == 0xEE) {
                if (position_ + length > limit_) {
                    refill();
                }
                if (marker == 0xEE) {
                    read_adobe_marker(window_.data() + position_);
                }
                position_ += length + 2;
            } else if (!read_segment(marker, length)) {
                return Parsed::Damaged;
            }
        }
    }

    bool read_segment(uint8_t marker, int length) {
        int step = old_style_ && marker < 0xC0 ? 0 : length;
        if (position_ + step > limit_) {
            refill();
            if (position_ + step + 2 > size_) {
                return false;
            }
        }
        const uint32_t offset = window_start_ + static_cast<uint32_t>(position_);
        const Bytes segment(
            window_.data() + position_,
            window_.size() - static_cast<size_t>(position_));

        if (marker == 0xC4) {
            collect_jpeg_huffman_tables(segment, offset, tables_);
        } else if (marker == 0xDB) {
            collect_jpeg_quant_tables(segment, offset, tables_.quant);
        } else if (marker == 0xDD) {
            if (length == 4) {
                restart_interval_ = restart_left_ = be16(segment.data() + 4);
            } else {
                step = 0;
            }
        }
        position_ += step + 2;

        return true;
    }

    bool read_frame_header(const uint8_t* p) noexcept {
        type_ = p[1] & 0xF;
        precision_ = p[4];
        height_ = be16(p + 5);
        width_ = be16(p + 7);
        count_ = p[9];
        if (count_ > 4) {
            return false;
        }
        for (uint32_t i = 0; i < count_; ++i) {
            const uint8_t* const c = p + 10 + i * 3;
            components_[i].id = c[0];
            components_[i].h = c[1] >> 4;
            components_[i].v = c[1] & 0xF;
            components_[i].quant = c[2];
        }
        if (type_ == 2) {
            progressive_ = true;
        }

        return true;
    }

    void read_adobe_marker(const uint8_t* p) noexcept {
        static constexpr char kName[] = "adobe";
        for (size_t i = 0; i < 5; ++i) {
            const uint8_t c = p[4 + i];
            if ((c >= 'A' && c <= 'Z' ? c + 32 : c) != kName[i]) {
                return;
            }
        }
        if (static_cast<uint16_t>(le16(p + 9) - 0x6400u) <= 0x1C00u) {
            adobe_transform_ = p[15];
        }
    }

    // The scan header as kept in `scan_`: component count, three component identifiers, then the
    // spectral range and the approximation bits. With four components the fourth identifier has no
    // place of its own; the start of the range is written over it.
    void read_scan_header(const uint8_t* p, int length) {
        const uint32_t n = std::min<uint32_t>(p[4], 4);
        scan_[0] = static_cast<uint8_t>(n);
        multiple_scans_ = !progressive_ && count_ > n;
        const bool single = n == 1 && !progressive_ && !multiple_scans_;
        mcu_width_ = single ? 8 * max_h_ * max_v_ : 8 * max_h_;
        mcu_height_ = single ? 8 : 8 * max_v_;

        for (uint32_t i = 0; i < n; ++i) {
            Component& c = component_by_id(p[5 + 2 * i]);
            place_blocks(c, single);
            scan_[i + 1] = static_cast<uint8_t>(c.id);
            c.dc_table = p[6 + 2 * i] >> 4;
            c.ac_table = p[6 + 2 * i] & 0xF;
        }
        scan_[4] = p[length - 1];
        scan_[5] = p[length];
        scan_[6] = p[length + 1] >> 4;
        scan_[7] = p[length + 1] & 0xF;
    }

    Component& component_by_id(uint32_t id) noexcept {
        for (uint32_t i = count_; i-- > 1;) {
            if (components_[i].id == id) {
                return components_[i];
            }
        }

        return components_[0];
    }

    void place_blocks(Component& c, bool single) noexcept {
        if (single) {
            for (uint32_t i = 0; i < max_h_ * max_v_; ++i) {
                c.block_at[i] = 8 * i;
            }

            return;
        }
        uint32_t n = 0;
        for (uint32_t y = 0; y < c.v; ++y) {
            for (uint32_t x = 0; x < c.h; ++x) {
                c.block_at[n++] = y * (mcu_height_ / c.v) * mcu_width_ + x * (mcu_width_ / c.h);
            }
        }
    }

    // ---- Tables ----

    // Copies table bytes from the JPEG file, or from the TIFF file when the JPEG itself has no
    // such table.
    template<size_t N>
    bool table_bytes(
        const JpegTableRef& own,
        const JpegTableRef* shared,
        std::array<uint8_t, N>& out,
        uint16_t& size) const noexcept {
        out.fill(0);
        const bool from_tiff = own.at == 0;
        if (from_tiff && (shared == nullptr || shared->at == 0)) {
            return false;
        }
        const JpegTableRef& ref = from_tiff ? *shared : own;
        const Bytes file = from_tiff ? table_file_ : source_;
        if (ref.at < file.size()) {
            const size_t n = std::min(N, file.size() - ref.at);
            std::memcpy(out.data(), file.data() + ref.at, n);
        }
        size = ref.size;

        return true;
    }

    void load_quant_tables() noexcept {
        for (size_t i = 0; i < 4; ++i) {
            std::array<uint8_t, 128> bytes{};
            uint16_t wide = 0;
            has_quant_[i] = table_bytes(
                tables_.quant[i],
                shared_ != nullptr ? &shared_->quant[i] : nullptr,
                bytes,
                wide);
            for (size_t k = 0; k < 64; ++k) {
                const uint16_t v = wide != 0 ? be16(bytes.data() + 2 * k) : bytes[k];
                quant_[i][kZigzag[k]] = v == 0 ? uint16_t{1} : v;
            }
        }
    }

    bool load_huffman_tables() {
        for (const bool dc : {true, false}) {
            for (size_t i = 0; i < 4; ++i) {
                std::array<uint8_t, 320> bytes{};
                uint16_t size = 0;
                const JpegTableRef* shared = nullptr;
                if (shared_ != nullptr) {
                    shared = dc ? &shared_->dc[i] : &shared_->ac[i];
                }
                if (!table_bytes(dc ? tables_.dc[i] : tables_.ac[i], shared, bytes, size)) {
                    continue;
                }
                HuffmanTable& table = dc ? dc_tables_[i] : ac_tables_[i];
                std::copy_n(bytes.begin() + 16, std::min<size_t>(size, 256), table.values.begin());
                std::array<uint8_t, 16> counts{};
                std::copy_n(bytes.begin(), 16, counts.begin());
                if (!table.build(counts)) {
                    return false;
                }
            }
        }

        return true;
    }

    // ---- Decoding ----

    bool prepare() {
        if (count_ != 1 && count_ != 3 && count_ != 4) {
            return false;
        }
        for (uint32_t i = 0; i < count_; ++i) {
            const Component& c = components_[i];
            if (c.h < 1 || c.h > 4 || c.v < 1 || c.v > 4 || c.quant > 3) {
                return false;
            }
            for (uint32_t k = 0; k < i; ++k) {
                if (components_[k].id == c.id) {
                    return false;
                }
            }
        }

        load_quant_tables();
        for (uint32_t i = 0; i < count_; ++i) {
            Component& c = components_[i];
            max_h_ = std::max(max_h_, c.h);
            max_v_ = std::max(max_v_, c.v);
            for (uint32_t k = 0; k < c.h * c.v; ++k) {
                if (blocks_ == kMaxBlocksPerMcu) {
                    return false;
                }
                block_component_[blocks_++] = i;
            }
        }
        if (type_ > 2 || width_ >= 0x8000 || height_ == 0 || height_ > 0x7FFF || precision_ != 8) {
            return false;
        }

        mcu_width_ = 8 * max_h_;
        mcu_height_ = 8 * max_v_;
        mcu_columns_ = (width_ + mcu_width_ - 1) / mcu_width_;
        mcu_rows_ = (height_ + mcu_height_ - 1) / mcu_height_;
        for (uint32_t i = 0; i < count_; ++i) {
            Component& c = components_[i];
            if (!has_quant_[c.quant]) {
                return false;
            }
            c.samples.assign(static_cast<size_t>(mcu_width_) * mcu_height_, 0);
            place_blocks(c, false);
        }

        // The headers are read a second time from the start of the file.
        std::fill(window_.begin(), window_.end(), uint8_t{0});
        next_ = 0;
        position_ = limit_ = size_ = 0;
        window_start_ = 0;
        padding_ = 0;
        bits_ = 0;
        bit_count_ = 0;

        return true;
    }

    void allocate_coefficients() {
        for (uint32_t i = 0; i < count_; ++i) {
            Component& c = components_[i];
            c.coefficients.assign(
                static_cast<size_t>(c.h) * c.v * mcu_columns_ * mcu_rows_ * 64u,
                0);
        }
    }

    void rewind_components() noexcept {
        for (uint32_t i = 0; i < count_; ++i) {
            Component& c = components_[i];
            c.predictor = 0;
            c.cursor = 0;
            c.blocks_wide = (8 * max_h_ + width_ * c.h - 1) / (8 * max_h_);
            c.blocks_high = (8 * max_v_ + height_ * c.v - 1) / (8 * max_v_);
        }
    }

    int16_t* coefficient_block(Component& c, size_t index) noexcept {
        if (index < c.coefficients.size() / 64u) {
            return c.coefficients.data() + index * 64u;
        }
        spare_.fill(0);  // Only scans that name more blocks than the picture has get here.

        return spare_.data();
    }

    void decode_sequential_block(Component& c, int16_t* out) {
        std::fill_n(out, 64, int16_t{0});
        c.predictor =
            static_cast<uint16_t>(c.predictor + signed_bits(symbol(dc_tables_, c.dc_table)));
        out[0] = static_cast<int16_t>(c.predictor);

        for (uint32_t k = 1; k < 64;) {
            const uint8_t code = symbol(ac_tables_, c.ac_table);
            const uint32_t run = code >> 4;
            const int length = code & 0xF;

            if (length != 0) {
                if (run + k >= 64) {
                    return;
                }
                out[kZigzag[run + k]] = signed_bits(length);
            } else if (run != 15) {
                return;
            }
            k += run + 1;
        }
    }

    void decode_dc_first(Component& c, int16_t* out) {
        c.predictor =
            static_cast<uint16_t>(c.predictor + signed_bits(symbol(dc_tables_, c.dc_table)));
        out[0] = static_cast<int16_t>(shl(c.predictor, scan_[7]));
    }

    void decode_dc_refine(int16_t* out) {
        if (take(1) != 0) {
            out[0] = static_cast<int16_t>(out[0] | static_cast<int16_t>(shl(1, scan_[7])));
        }
    }

    void decode_ac_first(Component& c, int16_t* out, int& run_of_ends) {
        if (run_of_ends != 0) {
            --run_of_ends;

            return;
        }
        for (uint32_t k = scan_[4]; k <= scan_[5];) {
            const uint8_t code = symbol(ac_tables_, c.ac_table);
            const uint32_t run = code >> 4;
            const int length = code & 0xF;

            if (length != 0) {
                if (run + k >= 64) {
                    return;
                }
                out[kZigzag[run + k]] =
                    static_cast<int16_t>(shl(static_cast<uint32_t>(signed_bits(length)), scan_[7]));
            } else if (run != 15) {
                run_of_ends = 1 << run;
                if (run != 0) {
                    run_of_ends += static_cast<int>(take(static_cast<int>(run)));
                }
                --run_of_ends;

                return;
            }
            k += run + 1;
        }
    }

    // Adds one more bit to a coefficient that is already nonzero.
    void refine(int16_t& coefficient, int bit) {
        if (take(1) == 0 || (coefficient & bit) != 0) {
            return;
        }
        coefficient = static_cast<int16_t>(coefficient < 0 ? coefficient - bit : coefficient + bit);
    }

    void decode_ac_refine(Component& c, int16_t* out, int& run_of_ends) {
        const int bit = 1 << scan_[7];
        const uint32_t last = scan_[5];
        uint32_t k = scan_[4];

        while (run_of_ends == 0) {
            if (k > last) {
                return;
            }
            const uint8_t code = symbol(ac_tables_, c.ac_table);
            int run = code >> 4;
            int added = 0;
            if ((code & 0xF) != 0) {
                added = take(1) != 0 ? bit : -bit;
            } else if (run != 15) {
                run_of_ends = 1 << run;
                if (run != 0) {
                    run_of_ends += static_cast<int>(take(run));
                }
                break;
            }
            for (; k <= last; ++k) {
                int16_t& coefficient = out[kZigzag[k]];
                if (coefficient != 0) {
                    refine(coefficient, bit);
                } else if (--run < 0) {
                    break;
                }
            }
            if (added != 0) {
                out[kZigzag[k]] = static_cast<int16_t>(added);
            }
            ++k;
        }

        for (; k <= last; ++k) {
            if (out[kZigzag[k]] != 0) {
                refine(out[kZigzag[k]], bit);
            }
        }
        --run_of_ends;
    }

    void decode_interleaved_dc_scan() {
        for (size_t mcu = static_cast<size_t>(mcu_columns_) * mcu_rows_; mcu != 0; --mcu) {
            before_block(nullptr);
            for (uint32_t b = 0; b < blocks_; ++b) {
                Component& c = components_[block_component_[b]];
                for (uint32_t i = 0; i < scan_[0]; ++i) {
                    if (static_cast<uint8_t>(c.id) != scan_[i + 1]) {
                        continue;
                    }
                    int16_t* const block = coefficient_block(c, c.cursor++);
                    if (scan_[6] == 0) {
                        decode_dc_first(c, block);
                    } else {
                        decode_dc_refine(block);
                    }
                }
            }
            --restart_left_;
        }
    }

    void decode_component_scan() {
        Component& c = component_by_id(scan_[1]);
        int run_of_ends = 0;
        uint32_t rows_left = c.blocks_high;
        const size_t blocks_per_row = static_cast<size_t>(mcu_columns_) * c.h * c.v;

        for (uint32_t mcu_row = 0; mcu_row < mcu_rows_; ++mcu_row) {
            for (uint32_t y = 0; y < c.v; ++y) {
                if (rows_left-- == 0) {
                    break;
                }
                uint32_t left = c.blocks_wide;
                for (uint32_t mcu = 0; mcu < mcu_columns_; ++mcu) {
                    for (uint32_t x = 0; x < c.h && left != 0; ++x, --left) {
                        before_block(&run_of_ends);
                        int16_t* const block = coefficient_block(
                            c,
                            blocks_per_row * mcu_row + static_cast<size_t>(c.h) * y
                                + static_cast<size_t>(c.h) * c.v * mcu + x);
                        if (scan_[4] == 0) {
                            if (scan_[6] == 0) {
                                decode_dc_first(c, block);
                            } else {
                                decode_dc_refine(block);
                            }
                        } else if (scan_[6] == 0) {
                            decode_ac_first(c, block, run_of_ends);
                        } else {
                            decode_ac_refine(c, block, run_of_ends);
                        }
                        --restart_left_;
                    }
                }
            }
        }
    }

    [[nodiscard]] bool scan_is_valid() const noexcept {
        const uint32_t first = scan_[4];
        const uint32_t last = scan_[5];
        const uint32_t high = scan_[6];
        const uint32_t low = scan_[7];
        if (first != 0 ? first > last || last >= 64 : last != 0) {
            return false;
        }

        return (high == 0 || low == high - 1) && low <= 13;
    }

    bool decode_progressive() {
        allocate_coefficients();
        for (;;) {
            rewind_components();
            tables_.dc.fill({});
            tables_.ac.fill({});
            const Parsed parsed = parse(false);
            if (parsed == Parsed::Damaged) {
                return false;
            }
            if (parsed == Parsed::EndOfImage || ended_) {
                break;
            }
            if (!scan_is_valid()) {
                return false;
            }
            bits_ = 0;
            bit_count_ = 0;
            if (restart_interval_ != 0) {
                restart_left_ = restart_interval_;
            }

            if (!load_huffman_tables()) {
                return false;
            }
            if (scan_[4] == 0 && (scan_[0] > 1 || count_ == 1)) {
                decode_interleaved_dc_scan();
            } else {
                decode_component_scan();
            }
            return_bits();
            ++scans_;
        }
        restart_interval_ = 0;

        return true;
    }

    // Baseline files whose components come in separate scans. Restart markers inside them are not
    // honored.
    bool decode_separate_scans() {
        allocate_coefficients();
        for (uint32_t done = 0;;) {
            rewind_components();
            if (done >= count_) {
                break;
            }
            uint32_t blocks = 0;
            uint32_t coded_blocks = 0;
            uint32_t rows = 0;
            uint32_t coded_rows = 0;
            for (uint32_t i = 0; i < scan_[0]; ++i) {
                const Component& c = component_by_id(scan_[i + 1]);
                blocks += c.h * mcu_columns_;
                coded_blocks += c.blocks_wide;
                rows = c.v * mcu_rows_;
                coded_rows = c.blocks_high;
            }
            for (uint32_t y = 0; y < rows; ++y) {
                for (uint32_t x = 0; x < blocks;) {
                    for (uint32_t i = 0; i < scan_[0]; ++i) {
                        Component& c = component_by_id(scan_[i + 1]);
                        for (uint32_t n = std::min(c.h * c.v, blocks - x); n != 0; --n, ++x) {
                            int16_t* const block = coefficient_block(c, c.cursor++);
                            if (y < coded_rows && x < coded_blocks) {
                                decode_sequential_block(c, block);
                            }
                        }
                    }
                }
            }
            done += scan_[0];
            if (done >= count_) {
                continue;
            }
            return_bits();
            const Parsed parsed = parse(false);
            if (parsed == Parsed::Damaged) {
                return false;
            }
            if (parsed == Parsed::EndOfImage) {
                break;
            }
            bits_ = 0;
            if (!load_huffman_tables()) {
                return false;
            }
        }
        for (uint32_t i = 0; i < count_; ++i) {
            order_by_mcu(components_[i]);
        }

        return true;
    }

    void order_by_mcu(Component& c) const {
        if (c.v < 2) {
            return;
        }
        const size_t row_blocks = static_cast<size_t>(mcu_columns_) * c.h;
        std::vector<int16_t> ordered(row_blocks * c.v * 64u);

        for (uint32_t mcu_row = 0; mcu_row < mcu_rows_; ++mcu_row) {
            int16_t* const rows = c.coefficients.data() + ordered.size() * mcu_row;
            int16_t* out = ordered.data();
            for (uint32_t mcu = 0; mcu < mcu_columns_; ++mcu) {
                for (uint32_t y = 0; y < c.v; ++y, out += static_cast<size_t>(c.h) * 64u) {
                    std::copy_n(
                        rows + (y * row_blocks + static_cast<size_t>(mcu) * c.h) * 64u,
                        static_cast<size_t>(c.h) * 64u,
                        out);
                }
            }
            std::copy(ordered.begin(), ordered.end(), rows);
        }
    }

    // ---- Output ----

    [[nodiscard]] Color color_conversion(bool always_ycc) const noexcept {
        if (always_ycc || count_ == 1) {
            return Color::YccToRgb;
        }
        if (adobe_transform_ == 0) {
            return Color::Keep;
        }

        return count_ == 4 ? Color::YcckToRgb : Color::YccToRgb;
    }

    void enlarge_blocks() noexcept {
        std::array<uint32_t, 4> used{};
        for (uint32_t b = 0; b < blocks_; ++b) {
            Component& c = components_[block_component_[b]];
            const uint32_t wide = max_h_ / c.h;
            const uint32_t high = max_v_ / c.v;
            const size_t start = c.block_at[used[block_component_[b]]++];
            for (size_t row = 0; row < size_t{8} * high; ++row) {
                uint8_t* const out = c.samples.data() + start + row * mcu_width_;
                const uint8_t* const from = block_pixels_[b].data() + row / high * 8;
                for (size_t x = 0; x < 8; ++x) {
                    std::fill_n(out + x * wide, wide, from[x]);
                }
            }
        }
    }

    void convert_colors(Color color) noexcept {
        if (count_ < 3 || color == Color::Keep) {
            return;
        }
        uint8_t* const first = components_[0].samples.data();
        uint8_t* const second = components_[1].samples.data();
        uint8_t* const third = components_[2].samples.data();
        const size_t n = static_cast<size_t>(mcu_width_) * mcu_height_;

        for (size_t i = 0; i < n; ++i) {
            const uint8_t cb = second[i];
            const uint8_t cr = third[i];
            int luma = first[i];
            if (color == Color::YcckToRgb) {
                luma += 50 * (255 - components_[3].samples[i]) / 100;
            }
            first[i] = clamp8(luma + kYcc.cr_to_r[cr]);
            second[i] = clamp8(luma + ((kYcc.cr_to_g[cr] + kYcc.cb_to_g[cb]) >> 16));
            third[i] = clamp8(luma + kYcc.cb_to_b[cb]);
        }
    }

    void store_mcu(const JpegTarget& target, uint32_t x, uint32_t y) const noexcept {
        if (x >= target.width) {
            return;
        }
        const uint32_t columns = std::min(mcu_width_, target.width - x);
        const uint32_t rows = std::min(mcu_height_, target.rows - y);

        for (uint32_t row = 0; row < rows; ++row) {
            uint8_t* out = target.pixels + static_cast<size_t>(y + row) * target.stride
                + static_cast<size_t>(x) * target.bytes_per_pixel;
            const size_t from = static_cast<size_t>(row) * mcu_width_;
            for (uint32_t i = 0; i < columns; ++i, out += target.bytes_per_pixel) {
                if (target.bytes_per_pixel == 1) {
                    out[0] = components_[0].samples[from + i];
                } else {
                    out[0] = components_[2].samples[from + i];
                    out[1] = components_[1].samples[from + i];
                    out[2] = components_[0].samples[from + i];
                }
            }
        }
    }

    bool decode_image(const JpegTarget& target, bool always_ycc, uint32_t rows_per_reset) {
        if (progressive_) {
            if (!decode_progressive()) {
                return false;
            }
        } else {
            if (parse(false) != Parsed::Scan) {
                return false;
            }
            bits_ = 0;
            bit_count_ = 0;
            if (!load_huffman_tables()) {
                return false;
            }
            if (multiple_scans_ && !decode_separate_scans()) {
                return false;
            }
        }
        if (rows_per_reset == 0 && target.rows > mcu_height_) {
            return false;
        }
        const Color color = color_conversion(always_ycc);

        for (uint32_t y = 0; y < target.rows; y += mcu_height_) {
            if (y != 0 && y % rows_per_reset == 0) {
                bit_count_ &= 0xF8;
                for (uint32_t i = 0; i < count_; ++i) {
                    components_[i].predictor = 0;
                }
            }
            for (uint32_t x = 0; x < width_; x += mcu_width_) {
                if (restart_interval_ != 0) {
                    if (restart_left_ == 0) {
                        resynchronize(nullptr);
                    }
                    --restart_left_;
                }
                uint32_t blocks = blocks_;
                if (count_ == 1 && x + mcu_width_ > width_) {
                    blocks = (width_ - x + 7) >> 3;
                }
                for (uint32_t b = 0; b < blocks; ++b) {
                    Component& c = components_[block_component_[b]];
                    Block block;
                    if (progressive_ || multiple_scans_) {
                        std::copy_n(coefficient_block(c, c.cursor++), 64, block.begin());
                    } else {
                        decode_sequential_block(c, block.data());
                    }
                    inverse_transform(block, quant_[c.quant], block_pixels_[b]);
                }
                enlarge_blocks();
                convert_colors(color);
                store_mcu(target, x, y);
            }
        }

        return true;
    }

    Bytes source_, table_file_;
    const JpegTables* shared_;
    bool old_style_;

    std::vector<uint8_t> window_;
    size_t next_ = 0;  // Where the next window starts in the file.
    uint32_t window_start_ = 0;
    int position_ = 0, limit_ = 0, size_ = 0;
    uint32_t bits_ = 0;
    int bit_count_ = 0;
    int padding_ = 0;
    int scans_ = 0;  // Completed scans of a progressive file.
    bool ended_ = false;

    int type_ = -1;
    uint32_t precision_ = 0, width_ = 0, height_ = 0, count_ = 0;
    std::array<Component, 4> components_{};
    bool progressive_ = false, multiple_scans_ = false;
    uint8_t adobe_transform_ = 1;
    uint16_t restart_interval_ = 0, restart_left_ = 0;
    std::array<uint8_t, 8> scan_{};

    uint32_t max_h_ = 0, max_v_ = 0;
    uint32_t blocks_ = 0;  // Blocks per MCU.
    std::array<uint32_t, kMaxBlocksPerMcu> block_component_{};
    std::array<std::array<uint8_t, 64>, kMaxBlocksPerMcu> block_pixels_{};
    uint32_t mcu_width_ = 0, mcu_height_ = 0, mcu_columns_ = 0, mcu_rows_ = 0;

    JpegTables tables_;
    std::array<std::array<uint16_t, 64>, 4> quant_{};
    std::array<bool, 4> has_quant_{};
    std::vector<HuffmanTable> dc_tables_ = std::vector<HuffmanTable>(4);
    std::vector<HuffmanTable> ac_tables_ = std::vector<HuffmanTable>(4);
    std::array<int16_t, 64> spare_{};
};

}  // namespace

size_t collect_jpeg_quant_tables(
    Bytes segment,
    uint32_t offset,
    std::array<JpegTableRef, 4>& quant) {
    const auto byte = [&](size_t i) {
        return i < segment.size() ? segment[i] : uint8_t{0};
    };
    const size_t end = static_cast<size_t>((byte(2) << 8) | byte(3)) + 2u;
    size_t at = 4;

    do {
        const uint8_t head = byte(at);
        const uint16_t wide = head >> 4;
        if ((head & 0xC) == 0) {
            quant[head & 3] = {offset + static_cast<uint32_t>(at) + 1u, wide};
        }
        at += static_cast<size_t>(wide) * 64u + 65u;
    } while (at < end);

    return at;
}

size_t collect_jpeg_huffman_tables(Bytes segment, uint32_t offset, JpegTables& tables) {
    const auto byte = [&](size_t i) {
        return i < segment.size() ? segment[i] : uint8_t{0};
    };
    const size_t end = static_cast<size_t>((byte(2) << 8) | byte(3)) + 2u;
    size_t at = 4;

    do {
        const uint8_t head = byte(at);
        uint32_t count = 0;
        for (size_t i = 1; i <= 16; ++i) {
            count += byte(at + i);
        }
        if ((head & 0xC) == 0 && count <= 256) {
            ((head & 0xF0) == 0 ? tables.dc : tables.ac)[head & 3] = {
                offset + static_cast<uint32_t>(at) + 1u,
                static_cast<uint16_t>(count)};
        }
        at += count + 17u;
    } while (at < end);

    return at;
}

bool read_jpeg_header(Bytes file, Header& header) {
    Decoder decoder(file, {}, nullptr, false);
    if (!decoder.read_header()) {
        return false;
    }
    header = {decoder.width(), decoder.height(), false};

    return true;
}

bool load_jpeg(Bytes file, const Header& header, Pixels& out) {
    Decoder decoder(file, {}, nullptr, false);
    if (!decoder.read_header()) {
        return false;
    }
    const uint32_t bytes = decoder.component_count() == 1 ? 1u : 3u;
    const size_t pixels = static_cast<size_t>(header.width) * header.height;
    std::vector<uint8_t> image(pixels * bytes);
    const JpegTarget target{
        image.data(),
        static_cast<size_t>(header.width) * bytes,
        header.width,
        header.height,
        bytes};

    if (!decoder.decode(target, false, 0xFFFFFFFFu)) {
        return false;
    }
    for (size_t i = 0; i < pixels; ++i) {
        const uint8_t* const p = image.data() + i * bytes;
        out[i * 4 + 0] = p[0];
        out[i * 4 + 1] = bytes == 1 ? p[0] : p[1];
        out[i * 4 + 2] = bytes == 1 ? p[0] : p[2];
        out[i * 4 + 3] = 255;
    }

    return true;
}

bool load_jpeg_strip(Bytes strip, const TiffJpeg& tiff, const JpegTarget& target) {
    // RAD reads on into whatever follows its copy of the strip; zeros stand for that here.
    std::vector<uint8_t> padded(strip.begin(), strip.end());
    padded.resize(strip.size() + static_cast<size_t>(kWindow) + 8u);
    Decoder decoder(padded, tiff.file, tiff.tables, tiff.old_style);
    if (!decoder.read_header()) {
        return false;
    }
    if ((decoder.component_count() == 1) != (target.bytes_per_pixel == 1)) {
        return false;
    }
    JpegTarget part = target;
    part.width = std::min(part.width, decoder.width());
    part.rows = std::min(part.rows, decoder.height());

    return decoder.decode(part, true, tiff.rows_per_reset);
}

}  // namespace bink2::still
