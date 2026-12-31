#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace bink2 {

// LSB-first bit writer matching BitReader and the Bink 1/Bink 2 word layout.
//
// Bits are accumulated into 32-bit little-endian words. A completed word is
// emitted immediately; a trailing partial word is emitted by align32() (or
// finish()). Because the decoders ignore unused bits in the final word, the
// caller chooses their value explicitly with align32(). This is important
// when an encoder has to reproduce another encoder's padding exactly.
class BitWriter {
public:
    BitWriter() = default;

    // Write the low `nbits` bits of `value`, LSB first. 0 <= nbits <= 32.
    void write_bits(uint32_t value, uint32_t nbits) noexcept {
        assert(nbits <= 32u);
        if (nbits == 0) {
            return;
        }

        const uint64_t masked = (nbits == 32u)
            ? static_cast<uint64_t>(value)
            : (static_cast<uint64_t>(value) & ((uint64_t{1} << nbits) - 1u));

        pending_ |= masked << pending_bits_;
        pending_bits_ += nbits;
        total_bits_ += nbits;

        if (pending_bits_ >= 32u) {
            emit_word(static_cast<uint32_t>(pending_));
            pending_ >>= 32;
            pending_bits_ -= 32u;
        }
    }

    void write_bit(bool bit) noexcept {
        write_bits(bit ? 1u : 0u, 1u);
    }

    // Pad to the next 32-bit word boundary with copies of `fill_bit`.
    void align32(bool fill_bit = false) noexcept {
        const uint32_t padding = (32u - (pending_bits_ & 31u)) & 31u;
        if (padding == 0) {
            return;
        }

        write_bits(fill_bit ? 0xFFFFFFFFu : 0u, padding);
    }

    // Append bytes at a word boundary. Used for syntax fields stored outside
    // the bit-coded portion of a packet.
    void append_bytes(std::span<const uint8_t> bytes) {
        assert(pending_bits_ == 0);
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
    }

    // Number of bits written, including any explicit alignment padding.
    [[nodiscard]] uint64_t bits_written() const noexcept {
        return total_bits_;
    }

    // Number of complete bytes already emitted. Does not include a pending
    // partial word.
    [[nodiscard]] size_t bytes_written() const noexcept {
        return bytes_.size();
    }

    [[nodiscard]] uint32_t pending_bits() const noexcept {
        return pending_bits_;
    }

    [[nodiscard]] bool word_aligned() const noexcept {
        return pending_bits_ == 0;
    }

    // Emit the final partial word, then return the completed byte vector.
    [[nodiscard]] std::vector<uint8_t> finish(bool fill_bit = false) {
        align32(fill_bit);

        return take_bytes();
    }

    // Return the bytes emitted so far without padding a partial word.
    [[nodiscard]] std::vector<uint8_t> take_bytes() noexcept {
        assert(pending_bits_ == 0);
        std::vector<uint8_t> out = std::move(bytes_);

        bytes_.clear();
        total_bits_ = 0;

        return out;
    }

    // Read-only view of emitted complete bytes.
    [[nodiscard]] const std::vector<uint8_t>& bytes() const noexcept {
        return bytes_;
    }

private:
    void emit_word(uint32_t word) {
        const size_t pos = bytes_.size();
        bytes_.resize(pos + 4u);

        bytes_[pos + 0] = static_cast<uint8_t>(word);
        bytes_[pos + 1] = static_cast<uint8_t>(word >> 8);
        bytes_[pos + 2] = static_cast<uint8_t>(word >> 16);
        bytes_[pos + 3] = static_cast<uint8_t>(word >> 24);
    }

    std::vector<uint8_t> bytes_;
    uint64_t pending_{0};
    uint32_t pending_bits_{0};
    uint64_t total_bits_{0};
};

}  // namespace bink2
