#include "bink2/video/bink1/decoder.hpp"
#include "bink2/core/bitstream.hpp"
#include "video/bink1/decoder_tables.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace bink2 {

namespace {

// Shared 8x8 subband tree permutation used by the intra and lossy block readers.
constexpr std::array<uint8_t, 64> kSubbandPerm = {{
    0,  1,  4,  5,  8,  9,  12, 13, 2,  3,  6,  7,  10, 11, 14, 15, 24, 25, 44, 45, 16, 17,
    20, 21, 26, 27, 46, 47, 18, 19, 22, 23, 28, 29, 32, 33, 48, 49, 52, 53, 30, 31, 34, 35,
    50, 51, 54, 55, 36, 37, 40, 41, 56, 57, 60, 61, 38, 39, 42, 43, 58, 59, 62, 63,
}};

// ============================================================================
// Bink 1 Huffman Tree & Merge-Sort Permutation Reader
// ============================================================================

struct Huff4Table {
    const uint8_t* decode_tbl{detail::kBink1Huff4Decodes.data()};
    uint8_t max_bits{4};
    std::array<uint8_t, 16> syms{};

    [[nodiscard]] uint8_t decode(BitReader& br) const noexcept {
        const uint32_t mask = (1u << max_bits) - 1u;
        const uint8_t entry = decode_tbl[br.peek_bits(max_bits) & mask];

        br.skip_bits(entry >> 4);

        return syms[entry & 0xFu];
    }
};

void simp_merge_sort(
    uint8_t* dst,
    const uint8_t* a,
    const uint8_t* b,
    uint32_t len,
    BitReader& br) noexcept {
    uint32_t rem_a = len;
    uint32_t rem_b = len;

    while (rem_a > 0 && rem_b > 0) {
        if (br.read_bit() == 0) {
            *dst++ = *a++;
            --rem_a;
        } else {
            *dst++ = *b++;
            --rem_b;
        }
    }

    while (rem_a-- > 0) {
        *dst++ = *a++;
    }
    while (rem_b-- > 0) {
        *dst++ = *b++;
    }
}

void read_huff_table(Huff4Table& tbl, BitReader& br) noexcept {
    const uint32_t tree_idx = br.read_bits(4);
    tbl.decode_tbl = detail::kBink1Huff4Decodes.data() + detail::kBink1Huff4DecodeOffsets[tree_idx];
    tbl.max_bits = detail::kBink1Huff4DecodeBits[tree_idx];

    if (tree_idx == 0) {
        for (uint8_t i = 0; i < 16; ++i) {
            tbl.syms[i] = i;
        }

        return;
    }

    if (br.read_bit() != 0) {
        // Direct list mode
        const uint32_t n_m1 = br.read_bits(3);
        uint16_t avail = 0xFFFFu;
        uint32_t i = 0;

        for (; i <= n_m1; ++i) {
            const uint8_t s = static_cast<uint8_t>(br.read_bits(4));
            tbl.syms[i] = s;
            avail &= static_cast<uint16_t>(~(1u << s));
        }

        for (uint8_t s = 0; s < 16 && i < 16 && avail != 0; ++s) {
            if ((avail & (1u << s)) != 0) {
                tbl.syms[i++] = s;
                avail &= static_cast<uint16_t>(~(1u << s));
            }
        }
    } else {
        // Merge-sort permutation mode
        const uint32_t depth = br.read_bits(2);
        uint8_t tmp2[16];

        for (uint8_t k = 0; k < 16; k += 2) {
            if (br.read_bit() == 0) {
                tmp2[k] = k;
                tmp2[k + 1] = static_cast<uint8_t>(k + 1);
            } else {
                tmp2[k] = static_cast<uint8_t>(k + 1);
                tmp2[k + 1] = k;
            }
        }

        if (depth == 0) {
            std::memcpy(tbl.syms.data(), tmp2, 16);
        } else if (depth == 1) {
            for (int g = 0; g < 4; ++g) {
                simp_merge_sort(&tbl.syms[g * 4], &tmp2[g * 4], &tmp2[g * 4 + 2], 2, br);
            }
        } else if (depth == 2) {
            uint8_t tmp4[16];

            for (int g = 0; g < 4; ++g) {
                simp_merge_sort(&tmp4[g * 4], &tmp2[g * 4], &tmp2[g * 4 + 2], 2, br);
            }

            simp_merge_sort(&tbl.syms[0], &tmp4[0], &tmp4[4], 4, br);
            simp_merge_sort(&tbl.syms[8], &tmp4[8], &tmp4[12], 4, br);
        } else {
            uint8_t tmp4[16];
            uint8_t tmp8[16];

            for (int g = 0; g < 4; ++g) {
                simp_merge_sort(&tmp4[g * 4], &tmp2[g * 4], &tmp2[g * 4 + 2], 2, br);
            }

            simp_merge_sort(&tmp8[0], &tmp4[0], &tmp4[4], 4, br);
            simp_merge_sort(&tmp8[8], &tmp4[8], &tmp4[12], 4, br);
            simp_merge_sort(&tbl.syms[0], &tmp8[0], &tmp8[8], 8, br);
        }
    }
}

// ============================================================================
// Bundle State & 7 Refill Decoders
// ============================================================================

// The bits of a plane. RAD only looks for the end of the data at some places, which
// decides what comes out of a damaged frame.
class PlaneReader : public BitReader {
public:
    // Bytes from `limit` on are behind the end, but those in `bytes` can still be read.
    PlaneReader(std::span<const uint8_t> bytes, size_t limit) noexcept
        : BitReader(bytes)
        , limit_(limit) {
    }

    [[nodiscard]] bool is_behind_end() const noexcept {
        return aligned_offset32() >= limit_;
    }

    // Whether the next `n` bits need a word from behind the end.
    [[nodiscard]] bool is_at_end(uint32_t n) const noexcept {
        return (bits_left() & 31u) < n && is_behind_end();
    }

private:
    size_t limit_;
};

struct Bundle {
    // How far a block can read behind the end of a bundle: up to 63 bytes for a run
    // block that began on the last byte, and 64 for a raw block after that.
    static constexpr uint32_t kReadBehind = 160;

    uint8_t* start{nullptr};
    uint8_t* cur{nullptr};
    uint8_t* end{nullptr};
    uint32_t len_bits{0};
    uint32_t max_bytes{0};

    void init(uint8_t* storage, uint32_t lb, uint32_t mb) noexcept {
        start = storage;
        cur = start;
        end = start;

        len_bits = lb;
        max_bytes = mb;
    }

    void set_error() noexcept {
        cur = start + 4;
        end = start;
    }

    [[nodiscard]] bool need_refill() const noexcept {
        return cur == end;
    }

    [[nodiscard]] bool is_empty() const noexcept {
        return cur >= end;
    }

    // A block of a damaged frame that finds a bundle empty gets the old bytes in it.
    void restart_if_empty() noexcept {
        if (is_empty()) {
            cur = start + 4;
        }
    }
};

void refill_rle_huff4(Bundle& b, const Huff4Table& tbl, PlaneReader& br, bool is_binkk) noexcept {
    if (!b.need_refill()) {
        return;
    }

    uint32_t count = br.read_bits(b.len_bits);
    if (is_binkk) {
        count ^= 0xBBu;
    }

    if (count == 0 || count > b.max_bytes) {
        b.set_error();
        return;
    }

    b.cur = b.start;
    b.end = b.start + count;

    if (br.read_bit() != 0) {
        const uint8_t val = static_cast<uint8_t>(br.read_bits(4));

        std::memset(b.start, val, count);
    } else {
        uint8_t* out = b.start;
        uint8_t last = 0;
        uint32_t rem = count;

        while (rem > 0) {
            if (br.is_at_end(tbl.max_bits)) {
                b.set_error();
                return;
            }

            const uint8_t s = tbl.decode(br);
            if (s < 12) {
                *out++ = s;
                last = s;
                --rem;
            } else {
                const uint32_t run = detail::kBink1RleLens1[s - 12];
                if (run > rem) {
                    break;
                }

                std::memset(out, last, run);
                out += run;
                rem -= run;
            }
        }
    }
}

void refill_huff4(Bundle& b, const Huff4Table& tbl, PlaneReader& br) noexcept {
    if (!b.need_refill()) {
        return;
    }

    const uint32_t count = br.read_bits(b.len_bits);
    if (count == 0 || count > b.max_bytes) {
        b.set_error();
        return;
    }

    b.cur = b.start;
    b.end = b.start + count;

    if (br.read_bit() != 0) {
        const uint8_t val = static_cast<uint8_t>(br.read_bits(4));

        std::memset(b.start, val, count);
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            if (br.is_at_end(tbl.max_bits)) {
                b.set_error();
                return;
            }
            b.start[i] = tbl.decode(br);
        }
    }
}

void refill_huff4_pair(Bundle& b, const Huff4Table& tbl, PlaneReader& br) noexcept {
    if (!b.need_refill()) {
        return;
    }

    const uint32_t count = br.read_bits(b.len_bits);
    if (count == 0 || count > b.max_bytes) {
        b.set_error();
        return;
    }

    b.cur = b.start;
    b.end = b.start + count;

    for (uint32_t i = 0; i < count; ++i) {
        if (br.is_at_end(tbl.max_bits)) {
            b.set_error();
            return;
        }
        const uint8_t lo = tbl.decode(br);
        const uint8_t hi = tbl.decode(br);
        b.start[i] = static_cast<uint8_t>(lo | (hi << 4));
    }
}

void refill_huff4_signed(Bundle& b, const Huff4Table& tbl, PlaneReader& br) noexcept {
    if (!b.need_refill()) {
        return;
    }

    const uint32_t count = br.read_bits(b.len_bits);
    if (count == 0 || count > b.max_bytes) {
        b.set_error();
        return;
    }

    b.cur = b.start;
    b.end = b.start + count;

    if (br.read_bit() != 0) {
        int32_t val = static_cast<int32_t>(br.read_bits(4));
        if (val != 0 && br.read_bit() != 0) {
            val = -val;
        }

        std::memset(b.start, static_cast<uint8_t>(val), count);
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            if (br.is_at_end(tbl.max_bits)) {
                b.set_error();
                return;
            }

            int32_t val = tbl.decode(br);
            if (val != 0 && br.read_bit() != 0) {
                val = -val;
            }
            b.start[i] = static_cast<uint8_t>(val);
        }
    }
}

void refill_huff8_color(
    Bundle& b,
    const std::array<Huff4Table, 16>& hi_tbls,
    const Huff4Table& lo_tbl,
    uint8_t& last_hi,
    PlaneReader& br,
    bool old_format) noexcept {
    if (!b.need_refill()) {
        return;
    }

    const uint32_t count = br.read_bits(b.len_bits);
    if (count == 0 || count > b.max_bytes) {
        b.set_error();
        return;
    }

    b.cur = b.start;
    b.end = b.start + count;
    const bool is_const = (br.read_bit() != 0);
    const uint32_t n = is_const ? 1u : count;
    uint8_t hi_state = last_hi;

    for (uint32_t i = 0; i < n; ++i) {
        if (br.is_at_end(hi_tbls[hi_state].max_bits)) {
            b.set_error();
            return;
        }
        const uint8_t hi = hi_tbls[hi_state].decode(br);
        hi_state = hi;
        const uint8_t lo = lo_tbl.decode(br);
        const uint8_t raw = static_cast<uint8_t>(lo | (hi << 4));

        if (old_format) {
            b.start[i] = (raw & 0x80u) ? static_cast<uint8_t>(0x80u - (raw & 0x7Fu))
                                       : static_cast<uint8_t>(0x80u + (raw & 0x7Fu));
        } else {
            b.start[i] = raw;
        }
    }

    if (is_const && count > 1) {
        std::memset(b.start, b.start[0], count);
    }

    last_hi = hi_state;
}

void refill_delta16(Bundle& b, PlaneReader& br, bool is_signed) noexcept {
    if (!b.need_refill()) {
        return;
    }

    const uint32_t count = br.read_bits(b.len_bits);
    if (count == 0 || count > (b.max_bytes >> 1)) {
        b.set_error();
        return;
    }

    b.cur = b.start;
    b.end = b.start + count * sizeof(int16_t);
    auto* out = reinterpret_cast<int16_t*>(b.start);

    int32_t acc = 0;
    if (!is_signed) {
        acc = static_cast<int32_t>(br.read_bits(11));
    } else {
        acc = static_cast<int32_t>(br.read_bits(10));
        if (acc != 0 && br.read_bit() != 0) {
            acc = -acc;
        }
    }
    *out++ = static_cast<int16_t>(acc);

    uint32_t rem = count - 1u;

    while (rem > 0) {
        const uint32_t grp = std::min<uint32_t>(rem, 8u);

        if (br.is_at_end(4)) {
            b.set_error();
            return;
        }

        const uint32_t dbits = br.read_bits(4);
        if (dbits == 0) {
            for (uint32_t i = 0; i < grp; ++i) {
                *out++ = static_cast<int16_t>(acc);
            }
        } else {
            for (uint32_t i = 0; i < grp; ++i) {
                int32_t d = static_cast<int32_t>(br.read_bits(dbits));
                if (d != 0 && br.read_bit() != 0) {
                    d = -d;
                }
                acc += d;
                *out++ = static_cast<int16_t>(acc);
            }
        }

        rem -= grp;
    }
}

// ============================================================================
// Intra DCT and lossy block decoding
// ============================================================================

void read_dct(int16_t coeffs[64], BitReader& br) noexcept {
    int16_t raw[64]{};
    const uint32_t n_bits = br.read_bits(4);

    if (n_bits == 0) {
        std::memset(coeffs + 1, 0, 63 * sizeof(int16_t));
        return;
    }

    uint8_t list[128]{};
    uint32_t head = 64;
    uint32_t tail = 70;
    list[64] = (4u << 2) | 0u;
    list[65] = (24u << 2) | 0u;
    list[66] = (44u << 2) | 0u;
    list[67] = (1u << 2) | 3u;
    list[68] = (2u << 2) | 3u;
    list[69] = (3u << 2) | 3u;

    auto decode_val = [&](uint32_t bp) noexcept -> int16_t {
        if (bp > 1) {
            const uint32_t v = br.read_bits(bp);
            const uint32_t mag = (1u << (bp - 1u)) | (v & ((1u << (bp - 1u)) - 1u));
            const bool sign = ((v >> (bp - 1u)) & 1u) != 0;

            return static_cast<int16_t>(
                sign ? -static_cast<int32_t>(mag) : static_cast<int32_t>(mag));
        }

        return br.read_bit() ? int16_t{-1} : int16_t{1};
    };

    for (uint32_t bp = n_bits; bp >= 1; --bp) {
        uint32_t p = head;
        while (p < tail) {
            const uint8_t node = list[p];
            if (node == 0) {
                ++p;
                continue;
            }
            if (br.read_bit() == 0) {
                ++p;
                continue;
            }

            const uint8_t idx = node >> 2;
            const uint8_t type = node & 3u;
            if (type == 0) {
                list[p] = static_cast<uint8_t>(((idx + 4u) << 2) | 1u);  // re-visit same p!
                for (uint8_t k = idx; k < idx + 4u; ++k) {
                    if (br.read_bit() != 0) {
                        if (head > 0) {
                            list[--head] = static_cast<uint8_t>((k << 2) | 3u);
                        }
                    } else {
                        raw[k] = decode_val(bp);
                    }
                }
            } else if (type == 1) {
                list[p] = static_cast<uint8_t>((idx << 2) | 2u);  // re-visit same p!
                if (tail + 3 <= 128) {
                    list[tail++] = static_cast<uint8_t>(((idx + 4u) << 2) | 2u);
                    list[tail++] = static_cast<uint8_t>(((idx + 8u) << 2) | 2u);
                    list[tail++] = static_cast<uint8_t>(((idx + 12u) << 2) | 2u);
                }
            } else if (type == 2) {
                list[p] = 0;
                ++p;
                for (uint8_t k = idx; k < idx + 4u; ++k) {
                    if (br.read_bit() != 0) {
                        if (head > 0) {
                            list[--head] = static_cast<uint8_t>((k << 2) | 3u);
                        }
                    } else {
                        raw[k] = decode_val(bp);
                    }
                }
            } else {
                list[p] = 0;
                ++p;
                raw[idx] = decode_val(bp);
            }
        }
    }

    for (int i = 1; i < 64; ++i) {
        coeffs[i] = raw[kSubbandPerm[i]];
    }
}

void read_lossy(int8_t raw[64], BitReader& br, uint32_t nz_limit) noexcept {
    const uint32_t top_bit = br.read_bits(3);
    uint32_t umask = 1u << top_bit;
    uint32_t nz_count = 0;

    uint8_t sig_list[132]{};
    uint32_t sig_count = 0;

    uint8_t list[128]{};
    uint32_t head = 64;
    uint32_t tail = 68;
    list[64] = (4u << 2) | 0u;
    list[65] = (24u << 2) | 0u;
    list[66] = (44u << 2) | 0u;
    list[67] = (0u << 2) | 2u;

    for (uint32_t pass = 0; pass <= top_bit; ++pass) {
        const int8_t smask = static_cast<int8_t>(umask);

        // Step A: Refinement pass
        for (uint32_t j = 0; j < sig_count; ++j) {
            if (br.read_bit() != 0) {
                int8_t& v = raw[sig_list[j]];
                v = static_cast<int8_t>(
                    v + (v >= 0 ? smask : static_cast<int8_t>(-static_cast<int32_t>(smask))));
                if (nz_count++ == nz_limit) {
                    return;
                }
            }
        }

        // Step B: Significance / tree expansion pass
        uint32_t p = head;
        while (p < tail) {
            const uint8_t node = list[p];
            if (node == 0) {
                ++p;
                continue;
            }
            if (br.read_bit() == 0) {
                ++p;
                continue;
            }

            const uint8_t idx = node >> 2;
            const uint8_t type = node & 3u;
            if (type == 0) {
                list[p] = static_cast<uint8_t>(((idx + 4u) << 2) | 1u);
                for (uint8_t k = idx; k < idx + 4u; ++k) {
                    if (br.read_bit() != 0) {
                        if (head > 0) {
                            list[--head] = static_cast<uint8_t>((k << 2) | 3u);
                        }
                    } else {
                        if (sig_count < 132) {
                            sig_list[sig_count++] = k;
                        }
                        raw[k] = br.read_bit() ? static_cast<int8_t>(-static_cast<int32_t>(smask))
                                               : smask;
                        if (nz_count++ == nz_limit) {
                            return;
                        }
                    }
                }
            } else if (type == 1) {
                list[p] = static_cast<uint8_t>((idx << 2) | 2u);
                if (tail + 3 <= 128) {
                    list[tail++] = static_cast<uint8_t>(((idx + 4u) << 2) | 2u);
                    list[tail++] = static_cast<uint8_t>(((idx + 8u) << 2) | 2u);
                    list[tail++] = static_cast<uint8_t>(((idx + 12u) << 2) | 2u);
                }
            } else if (type == 2) {
                list[p] = 0;
                ++p;
                for (uint8_t k = idx; k < idx + 4u; ++k) {
                    if (br.read_bit() != 0) {
                        if (head > 0) {
                            list[--head] = static_cast<uint8_t>((k << 2) | 3u);
                        }
                    } else {
                        if (sig_count < 132) {
                            sig_list[sig_count++] = k;
                        }
                        raw[k] = br.read_bit() ? static_cast<int8_t>(-static_cast<int32_t>(smask))
                                               : smask;
                        if (nz_count++ == nz_limit) {
                            return;
                        }
                    }
                }
            } else {
                list[p] = 0;
                ++p;
                if (sig_count < 132) {
                    sig_list[sig_count++] = idx;
                }
                raw[idx] =
                    br.read_bit() ? static_cast<int8_t>(-static_cast<int32_t>(smask)) : smask;
                if (nz_count++ == nz_limit) {
                    return;
                }
            }
        }

        umask >>= 1;
    }
}

void read_bp_lossy_with_motion(
    uint8_t* dst,
    ptrdiff_t dst_pitch,
    BitReader& br,
    uint32_t nz_limit,
    const uint8_t* ref,
    ptrdiff_t ref_pitch) noexcept {
    int8_t raw[64]{};

    read_lossy(raw, br, nz_limit);

    for (int r = 0; r < 8; ++r) {
        for (int c = 0; c < 8; ++c) {
            // Wrapping 8-bit add (NO clamping), as the lossy block decoder does.
            dst[r * dst_pitch + c] = static_cast<uint8_t>(
                ref[r * ref_pitch + c] + static_cast<uint8_t>(raw[kSubbandPerm[r * 8 + c]]));
        }
    }
}

// ============================================================================
// 8x8 AAN IDCT (100% Bit-Exact with fastidct8x8 / fastidct8x8scaled / WithMotion)
// ============================================================================

// Unsigned, since the numbers of damaged files wrap around.
inline void aan_idct_1d(
    uint32_t x0,
    uint32_t x1,
    uint32_t x2,
    uint32_t x3,
    uint32_t x4,
    uint32_t x5,
    uint32_t x6,
    uint32_t x7,
    uint32_t y[8]) noexcept {
    const auto scaled = [](int32_t factor, uint32_t v) noexcept {
        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<uint32_t>(factor) * v) >> 11);
    };

    const uint32_t a0 = x0 + x4;
    const uint32_t a1 = x0 - x4;
    const uint32_t a2 = x2 + x6;
    const uint32_t a3 = scaled(2896, x2 - x6) - a2;
    const uint32_t e0 = a0 + a2;
    const uint32_t e3 = a0 - a2;
    const uint32_t e1 = a1 + a3;
    const uint32_t e2 = a1 - a3;

    const uint32_t b0 = x5 + x3;
    const uint32_t b1 = x5 - x3;
    const uint32_t b2 = x7 + x1;
    const uint32_t b3 = x1 - x7;
    const uint32_t o0 = b2 + b0;
    const uint32_t z5 = scaled(3784, b3 + b1);
    const uint32_t o1 = z5 + scaled(-5352, b1) - o0;  // Negate BEFORE >> 11!
    const uint32_t o2 = scaled(2896, b2 - b0) - o1;
    const uint32_t o3 = o2 + scaled(2217, b3) - z5;

    y[0] = e0 + o0;
    y[7] = e0 - o0;
    y[1] = e1 + o1;
    y[6] = e1 - o1;
    y[2] = e2 + o2;
    y[5] = e2 - o2;
    y[3] = e3 - o3;
    y[4] = e3 + o3;  // Exact AAN sign order!
}

inline void aan_idct_2d(
    const int16_t coeffs[64],
    const std::array<uint32_t, 64>& qtbl,
    uint32_t out[64]) noexcept {
    uint32_t tmp[64];

    // Pass 1: Columns
    for (int c = 0; c < 8; ++c) {
        // Bad data can overflow the product, which has 32 bits in RAD's decoder.
        const auto x = [&](int r) noexcept {
            const uint32_t product =
                qtbl[r * 8 + c] * static_cast<uint32_t>(int32_t{coeffs[r * 8 + c]});
            return static_cast<uint32_t>(static_cast<int32_t>(product) >> 11);
        };

        if ((coeffs[1 * 8 + c] | coeffs[2 * 8 + c] | coeffs[3 * 8 + c] | coeffs[4 * 8 + c]
             | coeffs[5 * 8 + c] | coeffs[6 * 8 + c] | coeffs[7 * 8 + c])
            == 0) {
            const uint32_t x0 = x(0);
            for (int r = 0; r < 8; ++r) {
                tmp[r * 8 + c] = x0;
            }
            continue;
        }

        uint32_t y[8];
        aan_idct_1d(x(0), x(1), x(2), x(3), x(4), x(5), x(6), x(7), y);
        for (int r = 0; r < 8; ++r) {
            tmp[r * 8 + c] = y[r];
        }
    }

    // Pass 2: Rows
    for (int r = 0; r < 8; ++r) {
        const uint32_t* row = &tmp[r * 8];
        aan_idct_1d(row[0], row[1], row[2], row[3], row[4], row[5], row[6], row[7], &out[r * 8]);
    }
}

// ============================================================================
// Single Plane Decoder
// ============================================================================

// Returns the byte offset (relative to the start of the plane) of the next 32-bit aligned plane.
size_t expand_plane(
    Bink1DecodeContext::Scratch& scratch,
    Plane& dst,
    const Plane& prev,
    PlaneReader br,
    uint32_t open_flags,
    bool is_alpha_plane,
    uint32_t marker,
    uint32_t& unchanged_blocks) noexcept {
    if (dst.buffer == nullptr || dst.width == 0 || dst.height == 0) {
        return 0;
    }

    const bool is_binkk = is_binkv11_or_later_but_not_v2(marker);
    const bool old_format = (open_flags & static_cast<uint32_t>(OpenFlags::OldFrameFormat)) != 0
        || is_binkv1_old_format(marker);

    // BIKk unconditionally consumes 1 leading bit on every plane; if alpha plane and bit == 1,
    // fills the entire alpha plane with (first_dword >> 1) & 0xFF and returns +4.
    if (is_binkk) {
        const uint32_t lead_bit = br.read_bit();
        if (is_alpha_plane && lead_bit != 0) {
            const uint8_t fill = static_cast<uint8_t>(br.peek_bits(8));
            for (uint32_t y = 0; y < dst.height; ++y) {
                std::memset(dst.row(y), fill, dst.width);
            }

            unchanged_blocks = 0;
            return 4;
        }
    }

    // Read the 23 Huffman tables in exact bitstream order.
    Huff4Table tbl_type;
    Huff4Table tbl_type16;
    std::array<Huff4Table, 16> tbl_color_hi;
    Huff4Table tbl_color_lo;
    Huff4Table tbl_bits2;
    Huff4Table tbl_mx;
    Huff4Table tbl_my;
    Huff4Table tbl_pat;

    read_huff_table(tbl_type, br);
    read_huff_table(tbl_type16, br);
    for (int i = 0; i < 16; ++i) {
        read_huff_table(tbl_color_hi[i], br);
    }
    read_huff_table(tbl_color_lo, br);
    read_huff_table(tbl_bits2, br);
    read_huff_table(tbl_mx, br);
    read_huff_table(tbl_my, br);
    read_huff_table(tbl_pat, br);

    // Initialize the 9 bundles for this plane's width.
    const uint32_t w = dst.width;
    const uint32_t h = dst.height;
    const uint32_t bw = w >> 3;
    auto bw_bits = [](uint32_t expr) noexcept -> uint32_t {
        return static_cast<uint32_t>(std::bit_width(expr));
    };

    Bundle b_type;
    Bundle b_type16;
    Bundle b_color;
    Bundle b_bits2;
    Bundle b_mx;
    Bundle b_my;
    Bundle b_dct;
    Bundle b_mdct;
    Bundle b_pat;

    b_type.init(scratch.bundle(0), bw_bits(bw + 511u), (bw + 527u) & ~15u);
    b_type16.init(scratch.bundle(1), bw_bits((w >> 4) + 511u), ((w >> 4) + 527u) & ~15u);
    b_color.init(scratch.bundle(2), bw_bits((bw << 6) + 511u), ((bw << 6) + 527u) & ~15u);
    b_bits2.init(scratch.bundle(3), bw_bits(8u * bw + 511u), (8u * bw + 527u) & ~15u);
    b_mx.init(scratch.bundle(4), bw_bits(bw + 511u), (bw + 527u) & ~15u);
    b_my.init(scratch.bundle(5), bw_bits(bw + 511u), (bw + 527u) & ~15u);
    b_dct.init(scratch.bundle(6), bw_bits(bw + 511u), (2u * bw + 1039u) & ~15u);
    b_mdct.init(scratch.bundle(7), bw_bits(bw + 511u), (2u * bw + 1039u) & ~15u);
    b_pat.init(scratch.bundle(8), bw_bits(48u * bw + 511u), (48u * bw + 527u) & ~15u);

    uint8_t color_last_hi = 0;

    // A run block with bad data keeps some pixels of the last one, maybe of another plane.
    auto& runs = scratch.run_pixels;

    auto decode_run_8x8 = [&]() noexcept {
        const uint32_t scan_idx = br.read_bits(4);
        const auto& scan = detail::kBink1Patterns[scan_idx];
        uint32_t pos = 0;
        uint32_t rem = 64;

        b_color.restart_if_empty();
        b_pat.restart_if_empty();

        do {
            const uint32_t run = static_cast<uint32_t>(*b_pat.cur++) + 1u;
            if (run > rem) {
                break;
            }
            rem -= run;
            if (br.read_bit() != 0) {
                const uint8_t c = *b_color.cur++;
                for (uint32_t i = 0; i < run; ++i) {
                    runs[scan[pos++]] = c;
                }
            } else {
                for (uint32_t i = 0; i < run; ++i) {
                    runs[scan[pos++]] = *b_color.cur++;
                }
            }
        } while (rem > 1);

        if (pos == 63) {
            runs[scan[63]] = *b_color.cur++;
        }
    };

    const auto read_coeffs = [&br](Bundle& dcs, int16_t coeffs[64]) noexcept {
        dcs.restart_if_empty();
        std::memcpy(&coeffs[0], dcs.cur, 2);
        dcs.cur += 2;
        read_dct(coeffs, br);

        return br.read_bits(4);  // the quantizer
    };

    const uint8_t* prev_base = prev.buffer;
    const uint8_t* prev_max = (prev.buffer != nullptr && h >= 8 && w >= 8)
        ? (prev.buffer + static_cast<size_t>(prev.pitch) * (h - 8u) + (w - 8u))
        : nullptr;

    // Takes the next motion vector. There is no block outside of the frame, but one may
    // go over its left or right edge.
    auto next_ref = [&](uint32_t x, uint32_t y) noexcept -> const uint8_t* {
        if (b_my.is_empty()) {
            b_my.cur = b_my.start + 4;
            b_mx.cur = b_mx.start + 4;
        }

        const int8_t dy = static_cast<int8_t>(*b_my.cur++);
        const int8_t dx = static_cast<int8_t>(*b_mx.cur++);

        if (prev_base == nullptr || prev_max == nullptr) {
            return nullptr;
        }

        const ptrdiff_t off =
            (static_cast<ptrdiff_t>(y) + dy) * prev.pitch + static_cast<ptrdiff_t>(x) + dx;

        return off >= 0 && off <= prev_max - prev_base ? prev_base + off : nullptr;
    };

    for (uint32_t y = 0; y < h; y += 8) {
        // Refill all 9 bundles in exact index order 0..8.
        refill_rle_huff4(b_type, tbl_type, br, is_binkk);
        refill_rle_huff4(b_type16, tbl_type16, br, is_binkk);
        refill_huff8_color(b_color, tbl_color_hi, tbl_color_lo, color_last_hi, br, old_format);
        refill_huff4_pair(b_bits2, tbl_bits2, br);
        refill_huff4_signed(b_mx, tbl_mx, br);
        refill_huff4_signed(b_my, tbl_my, br);

        // Exact plane-decoder synchronization quirk between motionX and motionY.
        b_mx.cur = b_mx.start + (b_my.cur - b_my.start);

        refill_delta16(b_dct, br, false);
        refill_delta16(b_mdct, br, true);
        refill_huff4(b_pat, tbl_pat, br);

        uint32_t x = 0;

        while (x < w) {
            if (br.is_behind_end() || b_type.is_empty()) {
                x += 8;
                continue;
            }

            const uint8_t blk = *b_type.cur++;
            uint8_t* dp = dst.row(y) + x;

            switch (blk) {
                case 0: {  // SKIP
                    if (prev.buffer != nullptr) {
                        const uint8_t* sp = prev.row(y) + x;
                        for (int r = 0; r < 8; ++r) {
                            std::memcpy(dp + r * dst.pitch, sp + r * prev.pitch, 8);
                        }
                    }

                    ++unchanged_blocks;
                    x += 8;
                    break;
                }

                case 1: {  // SCALED 16x16
                    if (w - x < 16) {
                        x += 8;
                        break;
                    }

                    if ((y & 8u) != 0 || b_type16.is_empty()) {
                        x += 16;
                        break;
                    }

                    const uint8_t sub = *b_type16.cur++;
                    if (sub == 3 || sub == 5 || sub == 6 || sub == 8 || sub == 9) {
                        if (h - y < 16) {
                            x += 8;
                            break;
                        }
                    }

                    switch (sub) {
                        case 3: {  // Scaled Run
                            decode_run_8x8();

                            for (int r = 0; r < 8; ++r) {
                                uint8_t* r0 = dp + (2 * r) * dst.pitch;
                                uint8_t* r1 = dp + (2 * r + 1) * dst.pitch;
                                for (int c = 0; c < 8; ++c) {
                                    const uint8_t v = runs[r * 8 + c];
                                    r0[2 * c] = v;
                                    r0[2 * c + 1] = v;
                                    r1[2 * c] = v;
                                    r1[2 * c + 1] = v;
                                }
                            }

                            break;
                        }

                        case 5: {  // Scaled Intra DCT
                            int16_t coeffs[64]{};
                            const uint32_t q = read_coeffs(b_dct, coeffs);

                            bink1_detail::fast_idct_8x8_scaled(dp, dst.pitch, coeffs, q);
                            break;
                        }

                        case 6: {  // Scaled Fill
                            b_color.restart_if_empty();
                            const uint8_t c = *b_color.cur++;

                            for (int r = 0; r < 16; ++r) {
                                std::memset(dp + r * dst.pitch, c, 16);
                            }

                            break;
                        }

                        case 8: {  // Scaled Pattern
                            b_color.restart_if_empty();
                            b_bits2.restart_if_empty();

                            const uint8_t c0 = *b_color.cur++;
                            const uint8_t c1 = *b_color.cur++;

                            for (int r = 0; r < 8; ++r) {
                                const uint8_t bits = *b_bits2.cur++;
                                uint8_t* r0 = dp + (2 * r) * dst.pitch;
                                uint8_t* r1 = dp + (2 * r + 1) * dst.pitch;
                                for (int c = 0; c < 8; ++c) {
                                    const uint8_t v = ((bits >> c) & 1u) ? c1 : c0;
                                    r0[2 * c] = v;
                                    r0[2 * c + 1] = v;
                                    r1[2 * c] = v;
                                    r1[2 * c + 1] = v;
                                }
                            }

                            break;
                        }

                        case 9: {  // Scaled Raw
                            b_color.restart_if_empty();

                            for (int r = 0; r < 8; ++r) {
                                uint8_t* r0 = dp + (2 * r) * dst.pitch;
                                uint8_t* r1 = dp + (2 * r + 1) * dst.pitch;
                                for (int c = 0; c < 8; ++c) {
                                    const uint8_t v = *b_color.cur++;
                                    r0[2 * c] = v;
                                    r0[2 * c + 1] = v;
                                    r1[2 * c] = v;
                                    r1[2 * c + 1] = v;
                                }
                            }

                            break;
                        }

                        default:
                            break;
                    }

                    x += 16;
                    break;
                }

                case 2: {  // MOTION
                    // In a file with one frame, the picture is its own reference. That is why
                    // the order counts: RAD reads two rows before it writes them.
                    if (const uint8_t* ref = next_ref(x, y)) {
                        for (int r = 0; r < 8; r += 2) {
                            uint64_t rows[2];
                            for (int i = 0; i < 2; ++i) {
                                std::memcpy(&rows[i], ref + (r + i) * prev.pitch, 8);
                            }
                            for (int i = 0; i < 2; ++i) {
                                std::memcpy(dp + (r + i) * dst.pitch, &rows[i], 8);
                            }
                        }
                    }

                    x += 8;
                    break;
                }

                case 3: {  // RUN
                    decode_run_8x8();

                    for (int r = 0; r < 8; ++r) {
                        std::memcpy(dp + r * dst.pitch, &runs[r * 8], 8);
                    }

                    x += 8;
                    break;
                }

                case 4: {  // RESIDUE (Lossy Motion)
                    if (const uint8_t* ref = next_ref(x, y)) {
                        const uint32_t nz_limit = br.read_bits(7);

                        read_bp_lossy_with_motion(dp, dst.pitch, br, nz_limit, ref, prev.pitch);
                    }

                    x += 8;
                    break;
                }

                case 5: {  // INTRA DCT
                    int16_t coeffs[64]{};
                    const uint32_t q = read_coeffs(b_dct, coeffs);

                    bink1_detail::fast_idct_8x8(dp, dst.pitch, coeffs, q);

                    x += 8;
                    break;
                }

                case 6: {  // FILL
                    b_color.restart_if_empty();
                    const uint8_t c = *b_color.cur++;

                    for (int r = 0; r < 8; ++r) {
                        std::memset(dp + r * dst.pitch, c, 8);
                    }

                    x += 8;
                    break;
                }

                case 7: {  // INTER DCT
                    if (const uint8_t* ref = next_ref(x, y)) {
                        int16_t coeffs[64]{};
                        const uint32_t q = read_coeffs(b_mdct, coeffs);

                        bink1_detail::fast_idct_8x8_with_motion(
                            dp,
                            dst.pitch,
                            coeffs,
                            q,
                            ref,
                            prev.pitch);
                    }

                    x += 8;
                    break;
                }

                case 8: {  // PATTERN
                    b_color.restart_if_empty();
                    b_bits2.restart_if_empty();

                    const uint8_t c0 = *b_color.cur++;
                    const uint8_t c1 = *b_color.cur++;

                    for (int r = 0; r < 8; ++r) {
                        const uint8_t bits = *b_bits2.cur++;
                        uint8_t* dr = dp + r * dst.pitch;

                        for (int c = 0; c < 8; ++c) {
                            dr[c] = ((bits >> c) & 1u) ? c1 : c0;
                        }
                    }

                    x += 8;
                    break;
                }

                case 9: {  // RAW
                    // RAD takes the pixels from behind an empty bundle before it restarts.
                    const uint8_t* pixels = b_color.cur;
                    b_color.restart_if_empty();
                    b_color.cur += 64;

                    for (int r = 0; r < 8; ++r) {
                        std::memcpy(dp + r * dst.pitch, pixels + r * 8, 8);
                    }

                    x += 8;
                    break;
                }

                default:
                    x += 8;
                    break;
            }
        }
    }

    // Discard remaining cached bits in the current 32-bit word -> 4-byte aligned plane end.
    return br.aligned_offset32();
}

}  // namespace

// ============================================================================
// Public Bink 1 API
// ============================================================================

namespace bink1_detail {

void fast_idct_8x8(uint8_t* dst, ptrdiff_t pitch, const int16_t coeffs[64], uint32_t q) noexcept {
    uint32_t out[64];

    aan_idct_2d(coeffs, detail::kBink1IntraQuant8[q & 15u], out);

    for (int r = 0; r < 8; ++r) {
        uint8_t* dr = dst + r * pitch;
        for (int c = 0; c < 8; ++c) {
            dr[c] = static_cast<uint8_t>((out[r * 8 + c] + 127u) >> 8);
        }
    }
}

void fast_idct_8x8_scaled(
    uint8_t* dst,
    ptrdiff_t pitch,
    const int16_t coeffs[64],
    uint32_t q) noexcept {
    uint32_t out[64];

    aan_idct_2d(coeffs, detail::kBink1IntraQuant8[q & 15u], out);

    for (int r = 0; r < 8; ++r) {
        uint8_t* r0 = dst + (2 * r) * pitch;
        uint8_t* r1 = dst + (2 * r + 1) * pitch;
        for (int c = 0; c < 8; ++c) {
            const uint8_t v = static_cast<uint8_t>((out[r * 8 + c] + 127u) >> 8);
            r0[2 * c] = v;
            r0[2 * c + 1] = v;
            r1[2 * c] = v;
            r1[2 * c + 1] = v;
        }
    }
}

void fast_idct_8x8_with_motion(
    uint8_t* dst,
    ptrdiff_t dst_pitch,
    const int16_t coeffs[64],
    uint32_t q,
    const uint8_t* ref,
    ptrdiff_t ref_pitch) noexcept {
    uint32_t out[64];

    aan_idct_2d(coeffs, detail::kBink1InterQuant8[q & 15u], out);

    for (int r = 0; r < 8; ++r) {
        uint8_t* dr = dst + r * dst_pitch;
        const uint8_t* sr = ref + r * ref_pitch;

        // RAD's order, in case that the block is its own reference (see MOTION).
        for (const int c : {0, 7, 1, 6, 2, 5, 3, 4}) {
            // Exact wrapping 8-bit add (NO clamping).
            dr[c] =
                static_cast<uint8_t>(sr[c] + static_cast<uint8_t>((out[r * 8 + c] + 127u) >> 8));
        }
    }
}

}  // namespace bink1_detail

void Bink1DecodeContext::prepare(uint32_t width) {
    const uint32_t a2 = (width + 15u) & ~15u;

    if (a2 == allocated_aligned_w && !scratch.bundles.empty()
        && split_planes == !luma_scratch.bundles.empty()) {
        return;
    }

    allocated_aligned_w = a2;

    const std::array<size_t, 9> sizes = {{
        ((a2 >> 3) + 527u) & 0x3FFFFFF0u,
        ((a2 >> 4) + 527u) & 0x1FFFFFF0u,
        ((a2 >> 3) << 6) + 576u,
        (((8u * (a2 >> 3)) + 527u) & 0x3FFFFFF0u) + 8u,
        ((a2 >> 3) + 527u) & 0x3FFFFFF0u,
        ((a2 >> 3) + 527u) & 0x3FFFFFF0u,
        ((2u * (a2 >> 3)) + 1039u) & 0x3FFFFFF0u,
        ((2u * (a2 >> 3)) + 1039u) & 0x3FFFFFF0u,
        (((48u * (a2 >> 3)) + 527u) & 0x3FFFFFF0u) + 64u,
    }};
    size_t total = 0;

    for (size_t i = sizes.size(); i-- > 0;) {
        scratch.bundle_offsets[i] = luma_scratch.bundle_offsets[i] = total;
        total += (sizes[i] + 30u) & ~size_t{15};
    }

    total += Bundle::kReadBehind;
    scratch.bundles.resize(total);
    luma_scratch.bundles.resize(split_planes ? total : 0u);
}

uint32_t bink1_decode_frame(
    Bink1DecodeContext& ctx,
    std::span<const uint8_t> video_packet,
    uint32_t marker,
    uint32_t bink_type_flags,
    uint32_t open_flags,
    FramePlaneSet& dst,
    const FramePlaneSet& prev,
    size_t bytes_behind) {
    if (video_packet.empty()) {
        return 0;
    }

    ctx.prepare(std::max({dst.y.width, dst.cr.width, dst.cb.width, dst.alpha.width}));

    uint32_t unchanged = 0;
    size_t pos = 0;

    // A size only tells where the next plane starts. The plane itself may read on to
    // the end of the frame, which is one word too late in RAD's decoder.
    const std::span<const uint8_t> bytes(video_packet.data(), video_packet.size() + bytes_behind);
    const size_t total = video_packet.size() + 4u;
    const auto size_at = [&](size_t at) {
        uint32_t size = 0;

        if (at < bytes.size()) {
            std::memcpy(&size, bytes.data() + at, std::min<size_t>(4, bytes.size() - at));
        }

        return size;
    };
    const auto data_from = [&](size_t at) {
        return PlaneReader(bytes.subspan(std::min(at, bytes.size())), total - std::min(at, total));
    };

    // 1. Optional Alpha plane (present iff BinkType & BINKALPHA)
    const uint32_t kAlphaBit = static_cast<uint32_t>(OpenFlags::Alpha);
    const uint32_t kOldBit = static_cast<uint32_t>(OpenFlags::OldFrameFormat);
    const uint32_t kNoYBit = static_cast<uint32_t>(OpenFlags::NoYPlane);
    const uint32_t kGrayBit = static_cast<uint32_t>(OpenFlags::Grayscale);

    if ((bink_type_flags & kAlphaBit) != 0) {
        if ((open_flags & kAlphaBit) != 0 && dst.alpha.buffer != nullptr) {
            (void)expand_plane(
                ctx.scratch,
                dst.alpha,
                prev.alpha,
                data_from(4),
                open_flags,
                true,
                marker,
                unchanged);
        }

        pos = size_at(0);
    }

    // 2. Y plane
    const bool old_format = (open_flags & kOldBit) != 0 || is_binkv1_old_format(marker);
    auto& luma_scratch = ctx.split_planes ? ctx.luma_scratch : ctx.scratch;
    size_t chroma_pos = total;

    if (pos < total) {
        if (!old_format) {
            if ((open_flags & kNoYBit) == 0 && dst.y.buffer != nullptr) {
                (void)expand_plane(
                    luma_scratch,
                    dst.y,
                    prev.y,
                    data_from(pos + 4),
                    open_flags & ~kAlphaBit,
                    false,
                    marker,
                    unchanged);
            }

            chroma_pos = pos + size_at(pos);
        } else {
            const size_t consumed = expand_plane(
                luma_scratch,
                dst.y,
                prev.y,
                data_from(pos),
                open_flags & ~kAlphaBit,
                false,
                marker,
                unchanged);
            chroma_pos = ctx.split_planes ? pos : pos + consumed;
        }
    }

    // 3. First chroma plane (cR, or Cb on BIKf/BIKg) and Second chroma plane
    // (cB, or Cr on BIKf/BIKg)
    if ((open_flags & kGrayBit) == 0 && chroma_pos < total && dst.cr.buffer != nullptr) {
        const size_t c1_len = expand_plane(
            ctx.scratch,
            dst.cr,
            prev.cr,
            data_from(chroma_pos),
            open_flags & ~kAlphaBit,
            false,
            marker,
            unchanged);
        const size_t c2_pos = chroma_pos + c1_len;

        if (c2_pos < total && dst.cb.buffer != nullptr) {
            (void)expand_plane(
                ctx.scratch,
                dst.cb,
                prev.cb,
                data_from(c2_pos),
                open_flags & ~kAlphaBit,
                false,
                marker,
                unchanged);
        }
    }

    return unchanged;
}

}  // namespace bink2
