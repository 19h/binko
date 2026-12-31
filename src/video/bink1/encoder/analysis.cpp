#include "video/bink1/encoder/detail.hpp"
#include "video/bink1/encoder_tables.hpp"
#include "video/bink1/decoder_tables.hpp"
#include "core/runtime_math.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace bink2::bink1_encoder_detail {

// ---------------------------------------------------------------------------
// Exact RAD Bink 1 analysis model
// ---------------------------------------------------------------------------

namespace {

constexpr std::array<int, 64> kBink1CountScan = {{
    0,  1,  8,  9,  2,  3,  10, 11, 4,  5,  12, 13, 6,  7,  14, 15, 20, 21, 28, 29, 22, 23,
    30, 31, 16, 17, 24, 25, 32, 33, 40, 41, 34, 35, 42, 43, 48, 49, 56, 57, 50, 51, 58, 59,
    18, 19, 26, 27, 36, 37, 44, 45, 38, 39, 46, 47, 52, 53, 60, 61, 54, 55, 62, 63,
}};

// The number of bits that write_bink1_dct() writes for these coefficients. RAD goes through
// the bit planes to count them.
//
// A node costs one bit in each plane, from where it comes up down to the highest one in
// which it has bits; there it splits. A group of four that splits in plane n ends up
// costing 4 n bits and one more for each coefficient that isn't zero: the smaller one is,
// the longer it waits, and the fewer bits its value has.
[[nodiscard]] int bink1_dct_bits(const int16_t coeff[64]) noexcept {
    std::array<uint32_t, 16> any{};  // the bits in use in each group of four
    std::array<int, 16> nonzero{};

    for (size_t i = 1; i < 64; ++i) {
        const auto v = static_cast<uint32_t>(std::abs(int{coeff[kBink1CountScan[i]]}));
        any[i / 4] |= v;
        nonzero[i / 4] += v != 0;
    }

    const auto planes = [](uint32_t bits) {
        return static_cast<int>(std::bit_width(bits));
    };
    uint32_t all = 0;

    for (const uint32_t v : any) {
        all |= v;
    }

    const int top = planes(all);

    if (top == 0) {
        return 4;
    }

    int bits = 4 + 3 * top + nonzero[0];

    for (const size_t node :
         {1u, 6u, 11u}) {  // a group of four, and a node for the next four groups
        const uint32_t rest = any[node + 1] | any[node + 2] | any[node + 3] | any[node + 4];
        const int split = planes(any[node] | rest);
        const int rest_split = planes(rest);

        bits += top;
        if (split == 0) {
            continue;
        }
        bits += 1 + 4 * split + nonzero[node] - rest_split;
        if (rest_split == 0) {
            continue;
        }
        bits += 1 + 4 * rest_split;
        for (size_t g = node + 1; g <= node + 4; ++g) {
            bits += 3 * planes(any[g]) + (any[g] != 0) + nonzero[g];
        }
    }

    return bits;
}

// The cost of a block with coefficients, in 1/256 bits: that of its type, 4 bits for the
// quantizer, and the coefficients.
[[nodiscard]] int bink1_dct_cost(int type_cost, const int16_t coeff[64]) noexcept {
    return type_cost + ((4 + bink1_dct_bits(coeff)) << 8);
}

[[nodiscard]] inline int32_t b1_add32(int32_t a, int32_t b) noexcept {
    return static_cast<int32_t>(static_cast<uint32_t>(a) + static_cast<uint32_t>(b));
}

[[nodiscard]] inline int32_t b1_sub32(int32_t a, int32_t b) noexcept {
    return static_cast<int32_t>(static_cast<uint32_t>(a) - static_cast<uint32_t>(b));
}

[[nodiscard]] inline int32_t b1_mul32(int32_t a, int32_t b) noexcept {
    return static_cast<int32_t>(static_cast<uint32_t>(a) * static_cast<uint32_t>(b));
}

[[nodiscard]] inline int32_t b1_shl32(int32_t a, int n) noexcept {
    return static_cast<int32_t>(static_cast<uint32_t>(a) << n);
}

[[nodiscard]] inline int32_t b1_sar32(int32_t a, int n) noexcept {
    return a >> n;
}

// One pass of the forward transform. The result has `kBits` more bits of precision. Every
// intermediate is a 32-bit int, which can overflow.
template<int kBits> void bink1_fwd_pass(const int32_t x[8], int32_t out[8]) noexcept {
    const auto scaled = [](int32_t factor, int32_t value) {
        return b1_sar32(b1_mul32(factor << kBits, value), 11);
    };
    const int32_t sum07 = b1_add32(x[0], x[7]);
    const int32_t diff07 = b1_sub32(x[0], x[7]);
    const int32_t sum16 = b1_add32(x[1], x[6]);
    const int32_t diff16 = b1_sub32(x[1], x[6]);
    const int32_t sum25 = b1_add32(x[2], x[5]);
    const int32_t diff25 = b1_sub32(x[2], x[5]);
    const int32_t sum34 = b1_add32(x[3], x[4]);
    const int32_t diff34 = b1_sub32(x[3], x[4]);

    const int32_t inner = b1_add32(sum16, sum25);
    const int32_t outer = b1_add32(sum07, sum34);
    out[0] = b1_shl32(b1_add32(outer, inner), kBits);
    out[4] = b1_shl32(b1_sub32(outer, inner), kBits);

    const int32_t outer_diff = b1_sub32(sum07, sum34);
    const int32_t even = scaled(1448, b1_sub32(b1_add32(sum16, outer_diff), sum25));
    out[2] = b1_add32(b1_shl32(outer_diff, kBits), even);
    out[6] = b1_sub32(b1_shl32(outer_diff, kBits), even);

    const int32_t near_middle = b1_add32(diff34, diff25);
    const int32_t near_edge = b1_add32(diff16, diff07);
    const int32_t shared = scaled(784, b1_sub32(near_middle, near_edge));
    const int32_t odd35 = b1_add32(shared, scaled(1108, near_middle));
    const int32_t odd17 = b1_add32(shared, scaled(2676, near_edge));
    const int32_t between = scaled(1448, b1_add32(diff25, diff16));
    const int32_t high = b1_add32(b1_shl32(diff07, kBits), between);
    const int32_t low = b1_sub32(b1_shl32(diff07, kBits), between);
    out[5] = b1_add32(low, odd35);
    out[3] = b1_sub32(low, odd35);
    out[7] = b1_sub32(high, odd17);
    out[1] = b1_add32(high, odd17);
}

}  // namespace

void bink1_fwd_dct(const uint8_t pixels[64], int32_t out[64]) noexcept {
    int32_t tmp[64]{};

    for (int r = 0; r < 8; ++r) {
        int32_t x[8];
        int32_t o[8];

        for (int c = 0; c < 8; ++c) {
            x[c] = pixels[r * 8 + c];
        }

        bink1_fwd_pass<8>(x, o);
        for (int c = 0; c < 8; ++c) {
            tmp[r * 8 + c] = o[c];
        }
    }

    for (int c = 0; c < 8; ++c) {
        int32_t x[8];
        int32_t o[8];

        for (int r = 0; r < 8; ++r) {
            x[r] = tmp[r * 8 + c];
        }

        bink1_fwd_pass<0>(x, o);
        for (int r = 0; r < 8; ++r) {
            out[r * 8 + c] = o[r];
        }
    }
}

void bink1_quant(const int32_t dct[64], int q, int16_t coeff[64]) noexcept {
    const auto& tbl = detail::kBink1IntraForward8[static_cast<size_t>(q & 15)];

    for (int i = 0; i < 64; ++i) {
        const int64_t v =
            static_cast<int64_t>(dct[i]) * static_cast<int64_t>(tbl[i]) + 0x1FFFFFFFLL;
        const int64_t r = v >> 30;

        coeff[i] = static_cast<int16_t>(static_cast<uint16_t>(static_cast<uint64_t>(r) & 0xFFFFu));
    }
}

namespace {

void bink1_inv_butterfly(const int32_t y[8], int32_t out[8]) noexcept {
    bool nz = false;

    for (int i = 1; i < 8; ++i) {
        if (y[i] != 0) {
            nz = true;
        }
    }

    if (!nz) {
        for (int i = 0; i < 8; ++i) {
            out[i] = y[0];
        }
        return;
    }

    const int32_t y0 = y[0];
    const int32_t y1 = y[1];
    const int32_t y2 = y[2];
    const int32_t y3 = y[3];
    const int32_t y4 = y[4];
    const int32_t y5 = y[5];
    const int32_t y6 = y[6];
    const int32_t y7 = y[7];
    const auto scaled = [](int32_t factor, int32_t value) {
        return b1_sar32(b1_mul32(factor, value), 11);
    };
    const int32_t sum04 = b1_add32(y0, y4);
    const int32_t diff04 = b1_sub32(y0, y4);
    const int32_t sum26 = b1_add32(y2, y6);
    const int32_t turned26 = b1_sub32(scaled(2896, b1_sub32(y2, y6)), sum26);
    const int32_t even0 = b1_add32(sum04, sum26);
    const int32_t even1 = b1_add32(diff04, turned26);
    const int32_t even2 = b1_sub32(diff04, turned26);
    const int32_t even3 = b1_sub32(sum04, sum26);

    const int32_t sum35 = b1_add32(y3, y5);
    const int32_t diff53 = b1_sub32(y5, y3);
    const int32_t sum17 = b1_add32(y1, y7);
    const int32_t diff17 = b1_sub32(y1, y7);
    const int32_t shared = scaled(3784, b1_add32(diff17, diff53));
    const int32_t odd0 = b1_add32(sum17, sum35);
    const int32_t odd1 = b1_sub32(b1_add32(shared, scaled(-5352, diff53)), odd0);
    const int32_t odd2 = b1_sub32(scaled(2896, b1_sub32(sum17, sum35)), odd1);
    const int32_t odd3 = b1_sub32(b1_add32(odd2, scaled(2217, diff17)), shared);

    out[0] = b1_add32(even0, odd0);
    out[1] = b1_add32(even1, odd1);
    out[2] = b1_add32(even2, odd2);
    out[3] = b1_sub32(even3, odd3);
    out[4] = b1_add32(even3, odd3);
    out[5] = b1_sub32(even2, odd2);
    out[6] = b1_sub32(even1, odd1);
    out[7] = b1_sub32(even0, odd0);
}

}  // namespace

void bink1_idct_8x8(const int16_t coeff[64], int q, uint8_t out[64]) noexcept {
    const auto& tbl = detail::kBink1IntraQuant8[static_cast<size_t>(q & 15)];
    int32_t tmp[64]{};

    for (int c = 0; c < 8; ++c) {
        int32_t y[8];
        int32_t o[8];

        for (int r = 0; r < 8; ++r) {
            y[r] = b1_sar32(
                b1_mul32(
                    static_cast<int32_t>(tbl[r * 8 + c]),
                    static_cast<int32_t>(coeff[r * 8 + c])),
                11);
        }

        bink1_inv_butterfly(y, o);
        for (int r = 0; r < 8; ++r) {
            tmp[r * 8 + c] = o[r];
        }
    }

    for (int r = 0; r < 8; ++r) {
        int32_t y[8];
        int32_t o[8];

        for (int c = 0; c < 8; ++c) {
            y[c] = tmp[r * 8 + c];
        }

        bink1_inv_butterfly(y, o);
        for (int c = 0; c < 8; ++c) {
            const uint32_t v = static_cast<uint32_t>(b1_add32(o[c], 127));
            out[r * 8 + c] = static_cast<uint8_t>((v & 0xFFFFu) >> 8);
        }
    }
}

void bink1_fwd_dct_signed(const int8_t pixels[64], int32_t out[64]) noexcept {
    int32_t tmp[64]{};

    for (int r = 0; r < 8; ++r) {
        int32_t x[8];
        int32_t o[8];

        for (int c = 0; c < 8; ++c) {
            x[c] = static_cast<int32_t>(pixels[r * 8 + c]);
        }

        bink1_fwd_pass<8>(x, o);
        for (int c = 0; c < 8; ++c) {
            tmp[r * 8 + c] = o[c];
        }
    }

    for (int c = 0; c < 8; ++c) {
        int32_t x[8];
        int32_t o[8];

        for (int r = 0; r < 8; ++r) {
            x[r] = tmp[r * 8 + c];
        }

        bink1_fwd_pass<0>(x, o);
        for (int r = 0; r < 8; ++r) {
            out[r * 8 + c] = o[r];
        }
    }
}

void bink1_quant_inter(const int32_t dct[64], int q, int16_t coeff[64]) noexcept {
    const auto& tbl = detail::kBink1InterForward8[static_cast<size_t>(q & 15)];

    for (int i = 0; i < 64; ++i) {
        const int64_t v =
            static_cast<int64_t>(dct[i]) * static_cast<int64_t>(tbl[i]) + 0x1FFFFFFFLL;
        const int64_t r = v >> 30;

        coeff[i] = static_cast<int16_t>(static_cast<uint16_t>(static_cast<uint64_t>(r) & 0xFFFFu));
    }
}

void bink1_idct_8x8_inter(const int16_t coeff[64], int q, uint8_t out[64]) noexcept {
    const auto& tbl = detail::kBink1InterQuant8[static_cast<size_t>(q & 15)];
    int32_t tmp[64]{};

    for (int c = 0; c < 8; ++c) {
        int32_t y[8];
        int32_t o[8];

        for (int r = 0; r < 8; ++r) {
            y[r] = b1_sar32(
                b1_mul32(
                    static_cast<int32_t>(tbl[r * 8 + c]),
                    static_cast<int32_t>(coeff[r * 8 + c])),
                11);
        }

        bink1_inv_butterfly(y, o);
        for (int r = 0; r < 8; ++r) {
            tmp[r * 8 + c] = o[r];
        }
    }

    for (int r = 0; r < 8; ++r) {
        int32_t y[8];
        int32_t o[8];

        for (int c = 0; c < 8; ++c) {
            y[c] = tmp[r * 8 + c];
        }

        bink1_inv_butterfly(y, o);
        for (int c = 0; c < 8; ++c) {
            const uint32_t v = static_cast<uint32_t>(b1_add32(o[c], 127));
            out[r * 8 + c] = static_cast<uint8_t>((v & 0xFFFFu) >> 8);
        }
    }
}

namespace {

// Splits sorted pixels into a dark and a bright part, each shown as its middle value.
// Returns false if all are the same.
[[nodiscard]] bool bink1_pattern_split(const int* sorted, int& lo, int& hi) noexcept {
    int split = 1;  // the first pixel of the bright part

    while (split < 64 && sorted[split] == sorted[0]) {
        ++split;
    }

    if (split >= 64) {
        return false;
    }

    lo = hi = 0;
    int last_dark = -1;
    int last_bright = -1;
    int best_error = 0x7fffffff;

    while (split < 64) {
        const int dark_middle = split / 2;
        const int bright_middle = split + (63 - split) / 2;
        int dark;
        int bright;

        if (split & 1) {
            dark = (sorted[dark_middle] + sorted[dark_middle + 1]) >> 1;
            bright = sorted[bright_middle];
        } else {
            dark = sorted[dark_middle];
            bright = (sorted[bright_middle] + sorted[bright_middle + 1]) >> 1;
        }

        if (dark != last_dark || bright != last_bright) {
            int error = 0;
            for (int i = 0; i < split; ++i) {
                error += std::abs(sorted[i] - dark);
            }
            for (int i = split; i < 64; ++i) {
                error += std::abs(sorted[i] - bright);
            }

            if (error < best_error) {
                lo = dark;
                hi = bright;
                if (error == 0) {
                    break;
                }
                best_error = error;
            }
            last_dark = dark;
            last_bright = bright;
        }

        const int value = sorted[split];
        while (split < 64 && sorted[split] == value) {
            ++split;
        }
    }

    return true;
}

[[nodiscard]] bool bink1_pattern_candidate(
    const uint8_t src[64],
    int& value,
    int32_t& err) noexcept {
    int sorted[64];

    for (int i = 0; i < 64; ++i) {
        sorted[i] = src[i];
    }

    std::sort(sorted, sorted + 64);
    int lo = 0;
    int hi = 0;

    if (!bink1_pattern_split(sorted, lo, hi)) {
        return false;
    }

    value = (lo & 0xFF) | ((hi & 0xFF) << 8);
    err = 0;
    for (int i = 0; i < 64; ++i) {
        const int x = src[i];
        const int rec = (std::abs(x - lo) < std::abs(x - hi)) ? lo : hi;
        const int d = x - rec;
        err += d * d;
    }

    return true;
}

}  // namespace

// Keeps the records on the convex hull of cost and error: after each one comes that with
// the largest gain for its cost.
void bink1_pareto_slope(std::vector<ExactRec>& recs, int& out_count) noexcept {
    int n = static_cast<int>(recs.size());

    if (n == 0) {
        out_count = 0;
        return;
    }

    std::vector<ExactRec> all = recs;
    const auto rec = [&](int i) -> ExactRec& {
        return all[static_cast<size_t>(i)];
    };
    const auto keep = [&](int count) {
        recs.assign(all.begin(), all.begin() + count);
        out_count = count;
    };
    int cheapest = 0;
    int32_t least_error = 0x7fffffff;

    for (int i = 0; i < n; ++i) {
        if (rec(i).cost < rec(cheapest).cost
            || (rec(i).cost == rec(cheapest).cost && rec(i).err < rec(cheapest).err)) {
            cheapest = i;
        }
        least_error = std::min(least_error, rec(i).err);
    }

    if (cheapest != 0) {
        std::swap(rec(0), rec(cheapest));
    }
    if (rec(0).err == least_error) {
        return keep(1);
    }

    for (int last = 0;; ++last) {
        const int next = last + 1;
        int best = n - 1;
        int best_cost = 0x7fffffff;
        double best_slope = 0.0;

        for (int i = next; i < n; ++i) {
            int cost = 0;
            double gain = 0.0;

            while (true) {
                cost = rec(i).cost - rec(last).cost;
                gain = static_cast<double>(rec(last).err) - static_cast<double>(rec(i).err);
                if (cost > 0 && gain > 0.0) {
                    break;
                }
                --n;
                if (i >= n) {
                    break;
                }
                rec(i) = rec(n);
            }

            if (i >= n) {
                break;
            }

            const double slope = gain / static_cast<double>(cost);
            if (slope > best_slope || (slope == best_slope && cost < best_cost)) {
                best_slope = slope;
                best_cost = cost;
                best = i;
            }
        }

        if (next < best) {
            std::swap(rec(next), rec(best));
        }
        if (rec(next).err == least_error) {
            return keep(last + 2);
        }
        if (next >= n) {
            return keep(n);
        }
    }
}

namespace {

// Keeps the records that no other one beats in both cost and error, by rising cost.
void bink1_pareto_frontier(std::vector<ExactRec>& recs, int& out_count) noexcept {
    std::vector<ExactRec> all = recs;
    int n = static_cast<int>(all.size());

    if (n == 0) {
        out_count = 0;
        return;
    }

    const auto rec = [&](int i) -> ExactRec& {
        return all[static_cast<size_t>(i)];
    };
    const auto keep = [&](int count) {
        recs.assign(all.begin(), all.begin() + count);
        out_count = count;
    };
    constexpr uint32_t kTooExpensive = 0x100000u;
    int best = 0;
    uint32_t best_cost = kTooExpensive;
    int32_t best_error = 0x7fffffff;

    for (int i = 0; i < n; ++i) {
        const uint32_t cost = static_cast<uint32_t>(rec(i).cost);
        if (cost < best_cost || (cost == best_cost && rec(i).err < best_error)) {
            best_cost = cost;
            best_error = rec(i).err;
            best = i;
        }
    }

    if (best != 0) {
        std::swap(rec(0), rec(best));
    }
    if (n <= 1) {
        return keep(n);
    }

    int kept = 1;
    uint32_t last_cost = static_cast<uint32_t>(rec(0).cost);
    int32_t last_error = rec(0).err;

    while (kept < n) {
        best = -1;
        best_cost = kTooExpensive;
        best_error = 0x7fffffff;

        for (int i = kept; i < n;) {
            const uint32_t cost = static_cast<uint32_t>(rec(i).cost);
            const int32_t error = rec(i).err;

            if (cost < last_cost || error > last_error) {
                --n;
                rec(i) = rec(n);
                continue;
            }

            if (cost > last_cost && error < last_error
                && (cost < best_cost || (cost == best_cost && error < best_error))) {
                best_cost = cost;
                best_error = error;
                best = i;
            }
            ++i;
        }

        if (best < 0) {
            break;
        }
        if (best != kept) {
            std::swap(rec(kept), rec(best));
        }
        ++kept;
        if (best_error == 0) {
            break;
        }

        last_cost = best_cost;
        last_error = best_error;
    }

    keep(kept);
}

}  // namespace

void bink1_trunc_even(std::vector<ExactRec>& recs, int maxc) noexcept {
    const int n = static_cast<int>(recs.size());

    if (n <= maxc) {
        return;
    }

    std::vector<ExactRec> out(static_cast<size_t>(maxc));
    out[0] = recs[0];
    for (int i = 1; i < maxc; ++i) {
        const int src = static_cast<int>((static_cast<int64_t>(n - 1) * i) / (maxc - 1));
        out[static_cast<size_t>(i)] = recs[static_cast<size_t>(src)];
    }

    recs.swap(out);
}

void bink1_downsample16to8(const uint8_t src16[256], uint8_t out[64]) noexcept {
    for (int oy = 0; oy < 8; ++oy) {
        for (int ox = 0; ox < 8; ++ox) {
            const int a = src16[(2 * oy) * 16 + 2 * ox];
            const int c = src16[(2 * oy) * 16 + 2 * ox + 1];
            const int d = src16[(2 * oy + 1) * 16 + 2 * ox];
            const int b = src16[(2 * oy + 1) * 16 + 2 * ox + 1];
            const int min1 = std::min(a, b);
            const int max1 = std::max(a, b);
            const int min2 = std::min(c, d);
            const int max2 = std::max(c, d);

            out[oy * 8 + ox] =
                static_cast<uint8_t>((std::max(min1, min2) + std::min(max1, max2)) >> 1);
        }
    }
}

namespace {

[[nodiscard]] int32_t bink1_up_error(const uint8_t rec8[64], const uint8_t src16[256]) noexcept {
    int32_t err = 0;

    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            const int d =
                static_cast<int>(rec8[(y / 2) * 8 + (x / 2)]) - static_cast<int>(src16[y * 16 + x]);
            err += d * d;
        }
    }

    return err;
}

}  // namespace

[[nodiscard]] std::vector<ExactRec> bink1_make_low_candidates(
    const uint8_t src[64],
    const std::array<int, 83>& profile) {
    int sorted[64];

    for (int i = 0; i < 64; ++i) {
        sorted[i] = src[i];
    }

    std::sort(sorted, sorted + 64);
    const int mean = (sorted[31] + sorted[32]) >> 1;
    int32_t ferr = 0;

    for (int i = 0; i < 64; ++i) {
        const int d = src[i] - mean;
        ferr += d * d;
    }

    std::vector<ExactRec> recs;
    recs.push_back(ExactRec{profile[2], ferr, static_cast<uint16_t>(mean), 6});

    if (ferr == 0) {
        return recs;
    }

    int pval = 0;
    int32_t perr = 0;

    if (bink1_pattern_candidate(src, pval, perr)) {
        recs.push_back(ExactRec{profile[3] + 2 * profile[2], perr, static_cast<uint16_t>(pval), 8});
    }

    int32_t dct[64];

    bink1_fwd_dct(src, dct);

    for (int q = 0; q < 16; ++q) {
        int16_t coeff[64];
        bink1_quant(dct, q, coeff);

        bool all_ac_zero = true;
        for (int i = 1; i < 64; ++i) {
            if (coeff[i] != 0) {
                all_ac_zero = false;
                break;
            }
        }
        if (all_ac_zero) {
            continue;
        }

        uint8_t rec8[64];
        bink1_idct_8x8(coeff, q, rec8);
        int32_t err = 0;
        for (int i = 0; i < 64; ++i) {
            const int d = static_cast<int>(rec8[i]) - static_cast<int>(src[i]);
            err += d * d;
        }

        const int cost = bink1_dct_cost(profile[5], coeff);
        recs.push_back(ExactRec{cost, err, static_cast<uint16_t>(q), 5});
    }

    recs.push_back(ExactRec{profile[2] << 6, 0, 0, 9});
    int cnt = 0;
    bink1_pareto_slope(recs, cnt);

    return recs;
}

[[nodiscard]] std::vector<ExactRec> bink1_make_low_candidates_inter(
    const uint8_t src[64],
    const uint8_t prev_same[64],
    const uint8_t prev_mv[64],
    const std::array<int, 83>& profile) {
    int32_t skip_err = 0;

    for (int i = 0; i < 64; ++i) {
        const int d = static_cast<int>(src[i]) - static_cast<int>(prev_same[i]);
        skip_err += d * d;
    }

    std::vector<ExactRec> recs;
    recs.push_back(ExactRec{0, skip_err, 0, 0});

    if (skip_err == 0) {
        return recs;
    }

    int sorted[64];

    for (int i = 0; i < 64; ++i) {
        sorted[i] = src[i];
    }

    std::sort(sorted, sorted + 64);
    const int mean = (sorted[31] + sorted[32]) >> 1;
    int32_t ferr = 0;

    for (int i = 0; i < 64; ++i) {
        const int d = src[i] - mean;
        ferr += d * d;
    }

    recs.push_back(ExactRec{profile[2], ferr, static_cast<uint16_t>(mean), 6});

    if (ferr == 0) {
        return recs;
    }

    int pval = 0;
    int32_t perr = 0;

    if (bink1_pattern_candidate(src, pval, perr)) {
        recs.push_back(ExactRec{profile[3] + 2 * profile[2], perr, static_cast<uint16_t>(pval), 8});
    }

    int32_t dct[64];

    bink1_fwd_dct(src, dct);

    for (int q = 0; q < 16; ++q) {
        int16_t coeff[64];
        bink1_quant(dct, q, coeff);

        bool all_ac_zero = true;
        for (int i = 1; i < 64; ++i) {
            if (coeff[i] != 0) {
                all_ac_zero = false;
                break;
            }
        }
        if (all_ac_zero) {
            continue;
        }

        uint8_t rec8[64];
        bink1_idct_8x8(coeff, q, rec8);
        int32_t err = 0;
        for (int i = 0; i < 64; ++i) {
            const int d = static_cast<int>(rec8[i]) - static_cast<int>(src[i]);
            err += d * d;
        }

        const int cost = bink1_dct_cost(profile[5], coeff);
        recs.push_back(ExactRec{cost, err, static_cast<uint16_t>(q), 5});
    }

    int8_t residual[64];

    for (int i = 0; i < 64; ++i) {
        residual[i] = static_cast<int8_t>(static_cast<uint8_t>(src[i] - prev_mv[i]));
    }

    int32_t rdct[64];

    bink1_fwd_dct_signed(residual, rdct);

    for (int q = 0; q < 16; ++q) {
        int16_t coeff[64];
        bink1_quant_inter(rdct, q, coeff);
        if (coeff[0] < -1023) {
            coeff[0] = -1023;
        }

        const int cost = bink1_dct_cost(profile[4], coeff) + profile[6];
        uint8_t rec8[64];
        bink1_idct_8x8_inter(coeff, q, rec8);
        int32_t err = 0;
        for (int i = 0; i < 64; ++i) {
            const uint8_t pred = static_cast<uint8_t>(rec8[i] + prev_mv[i]);
            const int d = static_cast<int>(pred) - static_cast<int>(src[i]);
            err += d * d;
        }

        recs.push_back(ExactRec{cost, err, static_cast<uint16_t>(q), 7});

        bool all_ac_zero = true;
        for (int i = 1; i < 64; ++i) {
            if (coeff[i] != 0) {
                all_ac_zero = false;
                break;
            }
        }
        if (all_ac_zero) {
            break;
        }
    }

    int32_t motion_err = 0;

    for (int i = 0; i < 64; ++i) {
        const int d = static_cast<int>(src[i]) - static_cast<int>(prev_mv[i]);
        motion_err += d * d;
    }

    recs.push_back(ExactRec{profile[4], motion_err, 0, 2});
    recs.push_back(ExactRec{profile[2] << 6, 0, 0, 9});
    int cnt = 0;
    bink1_pareto_slope(recs, cnt);

    return recs;
}

void bink1_motion_search(
    const PaddedPlane& src,
    const PaddedPlane& prev,
    uint32_t x,
    uint32_t y,
    int& out_dx,
    int& out_dy) noexcept {
    const int w = static_cast<int>(src.width);
    const int h = static_cast<int>(src.height);
    const int ix = static_cast<int>(x);
    const int iy = static_cast<int>(y);
    const int minY = std::min(iy, 15);
    const int maxDY = std::min(15, h - iy - 8);
    const int minX = std::min(ix, 15);
    const int maxDX = std::min(15, w - ix - 8);
    int best = 0x7FFFFFF;
    int best_dx = 0;
    int best_dy = 0;

    for (int vy = -minY; vy <= maxDY; ++vy) {
        int dy = vy + minY;
        if (dy > maxDY) {
            dy = vy - maxDY - 1;
        }

        for (int vx = -minX; vx <= maxDX; ++vx) {
            int dx = vx + minX;
            if (dx > maxDX) {
                dx = vx - maxDX - 1;
            }

            int sad = 0;
            for (int r = 0; r < 8; ++r) {
                const uint8_t* s = src.pixels.data() + static_cast<size_t>(iy + r) * src.width + ix;
                const uint8_t* p =
                    prev.pixels.data() + static_cast<size_t>(iy + dy + r) * prev.width + ix + dx;
                for (int c = 0; c < 8; ++c) {
                    sad += std::abs(static_cast<int>(s[c]) - static_cast<int>(p[c]));
                }
            }

            if (sad < best) {
                best = sad;
                best_dx = dx;
                best_dy = dy;
                if (sad == 0) {
                    out_dx = best_dx;
                    out_dy = best_dy;
                    return;
                }
            }
        }
    }

    out_dx = best_dx;
    out_dy = best_dy;
}

[[nodiscard]] std::vector<ExactRec> bink1_make_high_candidates(
    const uint8_t src16[256],
    const std::array<int, 83>& profile,
    const uint8_t* prev16,
    bool keyframe) {
    if (!keyframe && prev16 != nullptr) {
        uint8_t down_check[64];
        bink1_downsample16to8(src16, down_check);
        if (bink1_up_error(down_check, prev16) == 0) {
            return {};
        }
    }

    int sorted[256];

    for (int i = 0; i < 256; ++i) {
        sorted[i] = src16[i];
    }

    std::sort(sorted, sorted + 256);
    const int mean = (sorted[127] + sorted[128]) >> 1;
    int32_t ferr = 0;

    for (int i = 0; i < 256; ++i) {
        const int d = src16[i] - mean;
        ferr += d * d;
    }

    std::vector<ExactRec> recs;
    recs.push_back(ExactRec{profile[2], ferr, static_cast<uint16_t>(mean), 6});

    if (ferr == 0) {
        const int offset = profile[1] + 2 * profile[0];
        for (auto& r : recs) {
            r.cost += offset;
        }

        return recs;
    }

    uint8_t down[64];
    bink1_downsample16to8(src16, down);

    int sorted_d[64];

    for (int i = 0; i < 64; ++i) {
        sorted_d[i] = down[i];
    }

    std::sort(sorted_d, sorted_d + 64);
    int lo = 0;
    int hi = 0;

    if (bink1_pattern_split(sorted_d, lo, hi)) {
        uint8_t pat[64];
        for (int i = 0; i < 64; ++i) {
            const int x = down[i];
            pat[i] = static_cast<uint8_t>((std::abs(x - lo) < std::abs(x - hi)) ? lo : hi);
        }

        const int32_t err = bink1_up_error(pat, src16);
        const int val = (lo & 0xFF) | ((hi & 0xFF) << 8);
        recs.push_back(ExactRec{profile[3] + 2 * profile[2], err, static_cast<uint16_t>(val), 8});
    }

    int32_t dct[64];

    bink1_fwd_dct(down, dct);

    for (int q = 0; q < 16; ++q) {
        int16_t coeff[64];
        bink1_quant(dct, q, coeff);

        bool all_ac_zero = true;
        for (int i = 1; i < 64; ++i) {
            if (coeff[i] != 0) {
                all_ac_zero = false;
                break;
            }
        }
        if (all_ac_zero) {
            continue;
        }

        uint8_t rec8[64];
        bink1_idct_8x8(coeff, q, rec8);
        const int32_t err = bink1_up_error(rec8, src16);
        const int cost = bink1_dct_cost(profile[5], coeff);
        recs.push_back(ExactRec{cost, err, static_cast<uint16_t>(q), 5});
    }

    recs.push_back(ExactRec{profile[2] << 6, bink1_up_error(down, src16), 0, 9});
    int cnt = 0;
    bink1_pareto_frontier(recs, cnt);
    bink1_trunc_even(recs, 31);

    const int offset = profile[1] + 2 * profile[0];

    for (auto& r : recs) {
        r.cost += offset;
    }

    return recs;
}

namespace {

[[nodiscard]] int64_t bink1_entropy_bytes(std::array<uint32_t, 257>& hist) noexcept {
    // Four values in a row with half of all bytes or more count as one.
    uint32_t last_three = hist[0] + hist[1] + hist[2];

    for (uint32_t i = 3; i < 256; ++i) {
        const uint32_t four = hist[i] + last_three;
        if (2u * four < hist[256]) {
            last_three = four - hist[i - 3];
        } else {
            hist[i - 3] = four;
            hist[i - 2] = 0;
            hist[i - 1] = 0;
            hist[i] = 0;
            last_three = 0;
        }
    }

    if (hist[0] == 0) {
        hist[0] = 1;
        ++hist[256];
    }
    if (hist[255] == 0) {
        hist[255] = 1;
        ++hist[256];
    }

    double sum = 0.0;

    for (uint32_t i = 0; i < 256; ++i) {
        const uint32_t c = hist[i];
        if (c == 0) {
            continue;
        }

        const double ratio = static_cast<double>(c) / static_cast<double>(hist[256]);
        const float yf = static_cast<float>(ratio);
        double val = -runtime::log(static_cast<double>(yf)) / 0.6931471824645996;
        if (val > 32.0) {
            val = 32.0;
        }

        sum += val * static_cast<double>(c);
    }

    return static_cast<int64_t>(sum * 0.125);
}

}  // namespace

[[nodiscard]] std::array<int, 83> bink1_raw_profile_template(int kind) noexcept {
    std::array<int, 83> p{};
    auto set_bounds = [&] {
        p[8] = 102;
        p[9] = 1024;
        p[18] = 76;
        p[19] = 1024;
        p[28] = 640;
        p[29] = 2048;
        p[33] = 8192;
        p[34] = 16384;
        p[43] = 1024;
        p[44] = 2560;
        p[53] = 1152;
        p[54] = 2816;
        p[63] = 947;
        p[64] = 2816;
        p[73] = 384;
        p[74] = 1024;

        for (int b : {14, 24, 39, 49, 59, 69, 79}) {
            for (int i = 0; i < 4; ++i) {
                p[b + i] = 10;
            }
        }
    };
    set_bounds();

    auto fill4 = [&](int base, int v) {
        for (int i = 0; i < 4; ++i) {
            p[base + i] = v;
        }
    };

    if (kind == 0) {  // luma
        fill4(10, 17);
        fill4(20, 13);
        fill4(35, 510);
        fill4(45, 80);
        fill4(55, 94);
        fill4(65, 60);
        fill4(75, 35);
    } else if (kind == 1) {  // chroma
        fill4(10, 12);
        fill4(20, 10);
        fill4(35, 550);
        fill4(45, 90);
        fill4(55, 98);
        fill4(65, 65);
        fill4(75, 35);
    } else {  // alpha
        fill4(10, 13);
        fill4(20, 9);
        fill4(35, 510);
        fill4(45, 70);
        fill4(55, 92);
        fill4(65, 57);
        fill4(75, 31);
    }

    return p;
}

void bink1_rotate_profile(std::array<int, 83>& p) noexcept {
    struct Group {
        int b;
        int out;
        int lo;
        int hi;
    };

    static constexpr Group groups[] = {
        {10, 0, 8, 9},
        {20, 1, 18, 19},
        {35, 3, 33, 34},
        {45, 4, 43, 44},
        {55, 5, 53, 54},
        {65, 6, 63, 64},
        {75, 7, 73, 74},
    };

    for (const auto& g : groups) {
        // 32 bits, so that the price drops when the last four frames have 2 MB
        // of a kind.
        uint32_t bits = 0;
        uint32_t count = 0;

        for (int i = 0; i < 4; ++i) {
            bits += static_cast<uint32_t>(p[g.b + i]);
            count += static_cast<uint32_t>(p[g.b + 4 + i]);
        }

        p[g.out] = static_cast<int>(std::clamp(
            (bits << 8) / count,
            static_cast<uint32_t>(p[g.lo]),
            static_cast<uint32_t>(p[g.hi])));
    }

    for (const auto& g : groups) {
        const int n0 = p[g.b + 0];
        const int n1 = p[g.b + 1];
        const int n2 = p[g.b + 2];
        const int d0 = p[g.b + 4];
        const int d1 = p[g.b + 5];
        const int d2 = p[g.b + 6];

        p[g.b + 1] = n0;
        p[g.b + 2] = n1;
        p[g.b + 3] = n2;
        p[g.b + 5] = d0;
        p[g.b + 6] = d1;
        p[g.b + 7] = d2;
    }
}

void bink1_update_entropy_profile(
    std::array<int, 83>& profile,
    const uint8_t* src,
    const uint8_t* prev,
    size_t count) noexcept {
    std::array<uint32_t, 257> hist{};

    if (count != 0) {
        uint8_t prev_src = static_cast<uint8_t>(src[0] - 1);

        for (size_t i = 0; i < count; ++i) {
            const uint8_t cur = src[i];
            if (prev == nullptr) {
                if (cur != prev_src) {
                    ++hist[cur];
                    ++hist[256];
                }
            } else {
                const int d = static_cast<int>(cur) - static_cast<int>(prev[i]);
                const int ad = d < 0 ? -d : d;
                if (cur != prev_src && ad > 1) {
                    ++hist[cur];
                    ++hist[256];
                }
            }
            prev_src = cur;
        }
    }

    // The price of a color in 1/256 bits, from the entropy in bytes. RAD calculates it with
    // 32 bits, so it wraps around for pictures with 2 MB of it.
    const uint32_t total = hist[256];
    const uint32_t price = total != 0
        ? (static_cast<uint32_t>(bink1_entropy_bytes(hist)) << 11) / total
        : static_cast<uint32_t>(profile[28]);
    const int corrected = static_cast<int>(price + static_cast<uint32_t>(profile[30]));

    profile[2] = std::clamp(corrected, profile[28], profile[29]);
    profile[32] = 1;
    profile[30] = profile[2] >> 8;
    profile[31] = static_cast<int>(static_cast<uint32_t>(profile[2]) - price);
}

}  // namespace bink2::bink1_encoder_detail
