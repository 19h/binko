#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>

namespace bink2 {

// High-performance LSB-first 32-bit-word bitstream reader matching Bink 1 & Bink 2 bitstreams.
// Bounds-checked on refills so truncated or malformed inputs read trailing zeros safely.
class BitReader {
public:
    BitReader() noexcept = default;

    BitReader(const uint8_t* data, size_t size_bytes) noexcept
        : base_(data)
        , cur_(data)
        , end_(data ? data + size_bytes : nullptr) {
    }

    explicit BitReader(std::span<const uint8_t> bytes) noexcept
        : BitReader(bytes.data(), bytes.size()) {
    }

    [[nodiscard]] bool eof() const noexcept {
        return cur_ >= end_ && bits_left_ == 0;
    }

    [[nodiscard]] const uint8_t* ptr() const noexcept {
        return cur_;
    }

    [[nodiscard]] const uint8_t* base() const noexcept {
        return base_;
    }

    [[nodiscard]] const uint8_t* end() const noexcept {
        return end_;
    }

    [[nodiscard]] uint32_t bits_left() const noexcept {
        return bits_left_;
    }

    [[nodiscard]] size_t bits_consumed() const noexcept {
        const size_t bytes_loaded = static_cast<size_t>(cur_ - base_) + bytes_missing_;

        return bytes_loaded * 8u - bits_left_;
    }

    // Whether bits were consumed that the data doesn't have.
    [[nodiscard]] bool is_past_end() const noexcept {
        return bytes_missing_ * 8u > bits_left_;
    }

    // Ensure at least `n` bits (1 <= n <= 32) are available in the 64-bit bit buffer.
    void ensure(uint32_t n) noexcept {
        if (bits_left_ < n) {
            refill32();
        }
    }

    // Peek `n` LSB bits (1 <= n <= 32) without advancing.
    [[nodiscard]] uint32_t peek_bits(uint32_t n) noexcept {
        ensure(n);

        if (n == 32) {
            return static_cast<uint32_t>(buf_);
        }

        return static_cast<uint32_t>(buf_) & ((1u << n) - 1u);
    }

    // Consume `n` bits (1 <= n <= 32) already ensured via peek_bits/ensure.
    void skip_bits(uint32_t n) noexcept {
        ensure(n);
        buf_ >>= n;
        bits_left_ -= n;
    }

    // Read `n` bits (0 <= n <= 32) LSB-first.
    [[nodiscard]] uint32_t read_bits(uint32_t n) noexcept {
        if (n == 0) {
            return 0u;
        }

        ensure(n);

        uint32_t v;
        if (n == 32) {
            v = static_cast<uint32_t>(buf_);
            buf_ >>= 32;
        } else {
            v = static_cast<uint32_t>(buf_) & ((1u << n) - 1u);
            buf_ >>= n;
        }
        bits_left_ -= n;

        return v;
    }

    [[nodiscard]] uint32_t read_bit() noexcept {
        ensure(1);

        const uint32_t b = static_cast<uint32_t>(buf_) & 1u;
        buf_ >>= 1;
        --bits_left_;

        return b;
    }

    // Discard remaining bits in the current 32-bit word (align to next 4-byte boundary).
    void align32() noexcept {
        const uint32_t rem = bits_left_ & 31u;

        if (rem != 0) {
            buf_ >>= rem;
            bits_left_ -= rem;
        }
    }

    // Byte offset from base() of the first whole word without consumed bits. It goes on
    // behind the end of the data.
    [[nodiscard]] size_t aligned_offset32() const noexcept {
        return static_cast<size_t>(cur_ - base_) + bytes_missing_ - (bits_left_ >> 5) * 4u;
    }

    // Reposition to an exact byte offset (must be 4-byte aligned for Bink slices).
    void seek_bytes(const uint8_t* p) noexcept {
        cur_ = p;
        buf_ = 0;
        bits_left_ = 0;
        bytes_missing_ = 0;
    }

    // Direct 32-bit word load helper (used for BIKk leading byte/bit logic).
    [[nodiscard]] uint32_t peek_word_le() const noexcept {
        return load_u32_safe(cur_);
    }

private:
    [[nodiscard]] uint32_t load_u32_safe(const uint8_t* p) const noexcept {
        if (!p || p >= end_) {
            return 0u;
        }

        const size_t avail = static_cast<size_t>(end_ - p);
        uint32_t w = 0;
        if (avail >= 4) {
            std::memcpy(&w, p, 4);
        } else {
            std::memcpy(&w, p, avail);
        }

        return w;
    }

    void refill32() noexcept {
        const uint32_t w = load_u32_safe(cur_);
        const size_t adv = cur_ < end_ ? std::min<size_t>(4, static_cast<size_t>(end_ - cur_)) : 0;
        cur_ += adv;
        bytes_missing_ += 4u - adv;

        buf_ |= static_cast<uint64_t>(w) << bits_left_;
        bits_left_ += 32u;
    }

    const uint8_t* base_{nullptr};
    const uint8_t* cur_{nullptr};
    const uint8_t* end_{nullptr};
    uint64_t buf_{0};
    uint32_t bits_left_{0};
    size_t bytes_missing_{0};  // read as zeros
};

// Exact Bink 2 RLE bit-array decoder.
// Writes `count` bits LSB-first into `dst` starting at bit position `init_bit_pos`.
inline void rle_bit_decode(
    uint8_t* dst,
    uint32_t init_bit_pos,
    BitReader& br,
    uint32_t count) noexcept {
    if (count == 0 || !dst) {
        return;
    }

    const uint32_t total_bytes = (init_bit_pos + count + 7u) >> 3;
    std::memset(dst, 0, total_bytes);

    uint32_t bit_pos = init_bit_pos;
    auto emit_bit = [&](uint32_t b) noexcept {
        if (b & 1u) {
            dst[bit_pos >> 3] |= static_cast<uint8_t>(1u << (bit_pos & 7u));
        }
        ++bit_pos;
    };

    if (br.read_bit() == 0) {
        for (uint32_t i = 0; i < count; ++i) {
            emit_bit(br.read_bit());
        }

        return;
    }

    uint32_t rem = count;
    uint32_t last_bit = 0;
    uint32_t prev_mode = 0;  // 0=init, 1=max_run, 2=literal, 3=non_max_run

    while (rem > 0) {
        if (br.read_bit() == 1) {
            const uint32_t nb = (rem < 4u) ? 2u : (rem < 16u) ? 4u : 5u;
            const uint32_t min_run = (prev_mode == 3u) ? (nb + 1u) : (nb + 2u);

            if (prev_mode == 3u) {
                last_bit ^= 1u;
            } else {
                last_bit = br.read_bit();
            }

            uint32_t run = std::min(rem, min_run);
            rem -= run;
            if (rem > 0) {
                const uint32_t extra = br.read_bits(nb);
                const uint32_t take = std::min(rem, extra);
                run += take;
                rem -= take;
                prev_mode = (extra == ((1u << nb) - 1u)) ? 1u : 3u;
            }

            for (uint32_t i = 0; i < run; ++i) {
                emit_bit(last_bit);
            }
        } else {
            if (prev_mode == 3u) {
                last_bit ^= 1u;
            } else {
                last_bit = br.read_bit();
            }

            emit_bit(last_bit);
            --rem;
            prev_mode = 2u;

            const uint32_t k = std::min(rem, 4u);
            if (k > 0) {
                const uint32_t v = br.read_bits(k);
                for (uint32_t i = 0; i < k; ++i) {
                    emit_bit((v >> i) & 1u);
                }
                rem -= k;
            }
        }
    }
}

}  // namespace bink2
