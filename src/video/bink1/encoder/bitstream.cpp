#include "video/bink1/encoder/detail.hpp"
#include "video/bink1/decoder_tables.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace bink2::bink1_encoder_detail {

namespace {

struct Huff4Profile {
    uint8_t max_bits{0};
    uint8_t len[16]{};
    uint16_t code[16]{};
};

[[nodiscard]] const std::array<Huff4Profile, 16>& huff4_profiles() {
    static const std::array<Huff4Profile, 16> profiles = [] {
        std::array<Huff4Profile, 16> out{};

        for (int idx = 0; idx < 16; ++idx) {
            const uint8_t max_bits = detail::kBink1Huff4DecodeBits[static_cast<size_t>(idx)];
            out[static_cast<size_t>(idx)].max_bits = max_bits;

            for (int s = 0; s < 16; ++s) {
                out[static_cast<size_t>(idx)].len[s] = 255;
            }

            const uint32_t off = detail::kBink1Huff4DecodeOffsets[static_cast<size_t>(idx)];
            const uint32_t n = 1u << max_bits;

            for (uint32_t i = 0; i < n; ++i) {
                const uint8_t e = detail::kBink1Huff4Decodes[off + i];
                const uint8_t l = static_cast<uint8_t>(e >> 4);
                const uint8_t s = static_cast<uint8_t>(e & 0x0Fu);

                if (l < out[static_cast<size_t>(idx)].len[s]) {
                    out[static_cast<size_t>(idx)].len[s] = l;
                    out[static_cast<size_t>(idx)].code[s] =
                        static_cast<uint16_t>(i & ((1u << l) - 1u));
                }
            }
        }

        return out;
    }();

    return profiles;
}

struct MergeBitsBuilder {
    uint8_t pair_bit[8]{};

    uint8_t merge4[4][16]{};
    uint8_t merge4_len[4]{};
    uint8_t merge8[2][16]{};
    uint8_t merge8_len[2]{};
    uint8_t merge16[16]{};
    uint8_t merge16_len{0};

    uint8_t out_bits[64]{};
    uint8_t out_len{0};
    uint8_t depth{0};

    void decompose(const uint8_t* seq, uint32_t lo, uint32_t size) noexcept {
        if (size == 2) {
            pair_bit[lo / 2u] = static_cast<uint8_t>(seq[0] == lo + 1u);
            return;
        }

        const uint32_t half = size / 2u;
        uint8_t a[8]{};
        uint8_t b[8]{};
        uint32_t na = 0;
        uint32_t nb = 0;

        for (uint32_t i = 0; i < size; ++i) {
            if (seq[i] < lo + half) {
                a[na++] = seq[i];
            } else {
                b[nb++] = seq[i];
            }
        }

        uint8_t bits[16]{};
        uint8_t nb_bits = 0;
        uint32_t ia = 0;
        uint32_t ib = 0;

        for (uint32_t i = 0; i < size && ia < half && ib < half; ++i) {
            if (seq[i] < lo + half) {
                bits[nb_bits++] = 0;
                ++ia;
            } else {
                bits[nb_bits++] = 1;
                ++ib;
            }
        }

        if (size == 4) {
            const uint32_t g = lo / 4u;
            merge4_len[g] = nb_bits;

            for (uint8_t i = 0; i < nb_bits; ++i) {
                merge4[g][i] = bits[i];
            }
        } else if (size == 8) {
            const uint32_t g = lo / 8u;
            merge8_len[g] = nb_bits;

            for (uint8_t i = 0; i < nb_bits; ++i) {
                merge8[g][i] = bits[i];
            }
        } else {
            merge16_len = nb_bits;

            for (uint8_t i = 0; i < nb_bits; ++i) {
                merge16[i] = bits[i];
            }
        }

        decompose(a, lo, half);
        decompose(b, lo + half, half);
    }

    [[nodiscard]] bool build(const uint8_t order[16], uint8_t d) noexcept {
        depth = d;
        out_len = 0;
        const uint32_t root_size = 1u << (d + 1u);

        for (uint32_t base = 0; base < 16; base += root_size) {
            uint16_t mask = 0;

            for (uint32_t i = 0; i < root_size; ++i) {
                mask |= static_cast<uint16_t>(1u << order[base + i]);
            }

            const uint16_t want = static_cast<uint16_t>(
                (root_size == 16 ? 0xFFFFu : ((1u << root_size) - 1u)) << base);
            if (mask != want) {
                return false;
            }

            decompose(order + base, base, root_size);
        }

        for (int i = 0; i < 8; ++i) {
            out_bits[out_len++] = pair_bit[i];
        }

        if (d >= 1) {
            for (int g = 0; g < 4; ++g) {
                for (int i = 0; i < merge4_len[g]; ++i) {
                    out_bits[out_len++] = merge4[g][i];
                }
            }
        }

        if (d >= 2) {
            for (int g = 0; g < 2; ++g) {
                for (int i = 0; i < merge8_len[g]; ++i) {
                    out_bits[out_len++] = merge8[g][i];
                }
            }
        }

        if (d >= 3) {
            for (int i = 0; i < merge16_len; ++i) {
                out_bits[out_len++] = merge16[i];
            }
        }

        return true;
    }
};

}  // namespace

[[nodiscard]] Huff4Encoder build_huff4_encoder(const std::array<uint32_t, 16>& hist) {
    Huff4Encoder enc;
    const auto& profiles = huff4_profiles();
    uint8_t sorted[16]{};

    for (int i = 0; i < 16; ++i) {
        sorted[i] = static_cast<uint8_t>(i);
    }

    // RAD's sort is stable on equal counts, leaving tied symbols in ascending order.
    std::stable_sort(sorted, sorted + 16, [&](uint8_t a, uint8_t b) {
        if (hist[a] != hist[b]) {
            return hist[a] > hist[b];
        }
        return a < b;
    });

    // RAD counts with 32 bits, and takes no more than this for the cost of a table with
    // an order. So from 2^26 symbols on, such a table wins even if it is worse.
    constexpr uint32_t kMostBits = 0x0FFFFFFFu;

    struct Candidate {
        uint8_t tree_idx{0};
        bool merge_mode{false};
        uint8_t direct_count{0};
        uint8_t depth{0};

        uint32_t total_cost{kMostBits};
        uint8_t order[16]{};
        uint8_t merge_bits[64]{};
        uint8_t merge_len{0};
    };

    Candidate best;
    best.total_cost = 0;

    for (uint32_t f : hist) {
        best.total_cost += 4u * f;
    }
    for (int i = 0; i < 16; ++i) {
        best.order[i] = static_cast<uint8_t>(i);
    }

    for (int idx = 1; idx < 16; ++idx) {
        const auto& prof = profiles[static_cast<size_t>(idx)];

        // Direct list candidates (RAD evaluates p = 1..8 in order and keeps
        // the first strictly cheapest one).
        Candidate direct;
        for (uint8_t p = 1; p <= 8; ++p) {
            uint8_t ord[16]{};
            uint16_t used = 0;

            for (uint8_t i = 0; i < p; ++i) {
                ord[i] = sorted[i];
                used |= static_cast<uint16_t>(1u << ord[i]);
            }

            uint8_t pos = p;

            for (uint8_t sym = 0; sym < 16; ++sym) {
                if ((used & (1u << sym)) == 0) {
                    ord[pos++] = sym;
                }
            }

            uint32_t cost = 3u + 4u * p;

            for (int slot = 0; slot < 16; ++slot) {
                cost += hist[ord[slot]] * prof.len[slot];
            }

            if (cost < direct.total_cost) {
                direct.tree_idx = static_cast<uint8_t>(idx);
                direct.direct_count = p;
                direct.total_cost = cost;
                for (int i = 0; i < 16; ++i) {
                    direct.order[i] = ord[i];
                }
            }
        }

        // Merge-tree candidates. RAD first builds the pair level by
        // comparing the profile code lengths assigned to symbols 0..15, then
        // merges adjacent groups stably by that length. Depth d encodes the
        // tree after d merge levels (0 = pair swaps only, 3 = full 16).
        uint8_t sym_len[16]{};

        for (int slot = 0; slot < 16; ++slot) {
            sym_len[sorted[slot]] = prof.len[slot];
        }

        uint8_t groups[16][16]{};
        uint8_t group_len[16]{};
        int group_count = 0;
        Candidate merge;
        merge.tree_idx = static_cast<uint8_t>(idx);
        merge.merge_mode = true;

        uint8_t bits[64]{};
        int bits_len = 0;

        for (int k = 0; k < 16; k += 2) {
            const int a = k;
            const int b = k + 1;

            if (sym_len[a] <= sym_len[b]) {
                groups[group_count][0] = static_cast<uint8_t>(a);
                groups[group_count][1] = static_cast<uint8_t>(b);
                bits[bits_len++] = 0;
            } else {
                groups[group_count][0] = static_cast<uint8_t>(b);
                groups[group_count][1] = static_cast<uint8_t>(a);
                bits[bits_len++] = 1;
            }

            group_len[group_count] = 2;
            ++group_count;
        }

        auto evaluate_merge = [&](uint8_t depth) {
            uint8_t ord[16]{};
            int pos = 0;

            for (int g = 0; g < group_count; ++g) {
                for (uint8_t k = 0; k < group_len[g]; ++k) {
                    ord[pos++] = groups[g][k];
                }
            }

            uint32_t cost = 2u + static_cast<uint32_t>(bits_len);

            for (int slot = 0; slot < 16; ++slot) {
                cost += hist[ord[slot]] * prof.len[slot];
            }

            if (depth == 0 || cost < merge.total_cost) {
                merge.depth = depth;
                merge.total_cost = std::min(cost, kMostBits);
                for (int i = 0; i < 16; ++i) {
                    merge.order[i] = ord[i];
                }
                merge.merge_len = static_cast<uint8_t>(bits_len);
                for (int i = 0; i < bits_len; ++i) {
                    merge.merge_bits[i] = bits[i];
                }
            }
        };
        evaluate_merge(0);

        for (uint8_t depth = 1; depth <= 3; ++depth) {
            uint8_t next_groups[16][16]{};
            uint8_t next_len[16]{};
            int next_count = 0;

            for (int g = 0; g < group_count; g += 2) {
                const uint8_t* A = groups[g];
                const uint8_t* B = groups[g + 1];
                const int n = group_len[g];
                int ia = 0;
                int ib = 0;
                int out = 0;

                while (ia < n && ib < n) {
                    // Tie rule: on equal code lengths choose the
                    // right list only when it has fewer remaining entries
                    // (remaining B < remaining A  <=>  ib > ia).
                    const bool choose_b = sym_len[A[ia]] > sym_len[B[ib]]
                        || (sym_len[A[ia]] == sym_len[B[ib]] && ib > ia);

                    if (!choose_b) {
                        next_groups[next_count][out++] = A[ia++];
                        bits[bits_len++] = 0;
                    } else {
                        next_groups[next_count][out++] = B[ib++];
                        bits[bits_len++] = 1;
                    }
                }

                while (ia < n) {
                    next_groups[next_count][out++] = A[ia++];
                }
                while (ib < n) {
                    next_groups[next_count][out++] = B[ib++];
                }

                next_len[next_count] = static_cast<uint8_t>(out);
                ++next_count;
            }

            for (int g = 0; g < next_count; ++g) {
                group_len[g] = next_len[g];
                for (int k = 0; k < next_len[g]; ++k) {
                    groups[g][k] = next_groups[g][k];
                }
            }

            group_count = next_count;
            evaluate_merge(depth);
        }

        // RAD picks the merge form when its cost is <= the direct form.
        const Candidate& prof_best = (merge.total_cost <= direct.total_cost) ? merge : direct;
        if (prof_best.total_cost < best.total_cost) {
            best = prof_best;
        }
    }

    enc.tree_idx = best.tree_idx;
    for (int i = 0; i < 16; ++i) {
        enc.order[i] = best.order[i];
    }

    if (enc.tree_idx == 0) {
        for (int i = 0; i < 16; ++i) {
            enc.order[i] = static_cast<uint8_t>(i);
            enc.symbol_code[i] = static_cast<uint8_t>(i);
            enc.symbol_len[i] = 4;
        }
        enc.direct_count = 0;
        enc.merge_mode = false;
        enc.bit_count = 0;

        return enc;
    }

    const auto& prof = profiles[static_cast<size_t>(best.tree_idx)];

    for (int slot = 0; slot < 16; ++slot) {
        const uint8_t sym = best.order[slot];
        enc.symbol_code[sym] = static_cast<uint8_t>(prof.code[slot]);
        enc.symbol_len[sym] = prof.len[slot];
    }

    enc.merge_mode = best.merge_mode;
    enc.direct_count = best.direct_count;
    enc.depth = best.depth;
    if (best.merge_mode) {
        enc.bit_count = best.merge_len;
        for (uint8_t i = 0; i < enc.bit_count; ++i) {
            enc.bits[i] = best.merge_bits[i];
        }
    } else {
        enc.bit_count = 0;
    }

    return enc;
}

void write_huff4_table(BitWriter& bw, const Huff4Encoder& enc) {
    bw.write_bits(enc.tree_idx, 4u);
    if (enc.tree_idx == 0) {
        return;
    }

    if (!enc.merge_mode) {
        bw.write_bit(true);
        bw.write_bits(static_cast<uint32_t>(enc.direct_count - 1u), 3u);

        for (uint8_t i = 0; i < enc.direct_count; ++i) {
            bw.write_bits(enc.order[i], 4u);
        }
    } else {
        bw.write_bit(false);
        bw.write_bits(enc.depth, 2u);

        for (uint8_t i = 0; i < enc.bit_count; ++i) {
            bw.write_bit(enc.bits[i] != 0);
        }
    }
}

namespace {

[[nodiscard]] uint32_t dct_value_bits(int16_t v) noexcept {
    return bit_width_u32(static_cast<uint32_t>(std::abs(static_cast<int>(v))));
}

void write_dct_value(BitWriter& bw, int16_t v, uint32_t bp) noexcept {
    const uint32_t mag = static_cast<uint32_t>(std::abs(static_cast<int>(v)));

    if (bp <= 1u) {
        bw.write_bit(v < 0);
        return;
    }

    const uint32_t base = 1u << (bp - 1u);
    const uint32_t extra = mag - base;
    const uint32_t sign_bit = v < 0 ? (1u << (bp - 1u)) : 0u;

    bw.write_bits(extra | sign_bit, bp);
}

struct DctNode {
    uint8_t idx{0};
    uint8_t type{0};
};

}  // namespace

void write_bink1_dct(BitWriter& bw, const DctPlan& plan) noexcept {
    if (plan.n_bits == 0) {
        bw.write_bits(0u, 4u);
        return;
    }

    bw.write_bits(plan.n_bits, 4u);

    std::array<DctNode, 128> list{};
    uint32_t head = 64;
    uint32_t tail = 70;
    list[64] = DctNode{4, 0};
    list[65] = DctNode{24, 0};
    list[66] = DctNode{44, 0};
    list[67] = DctNode{1, 3};
    list[68] = DctNode{2, 3};
    list[69] = DctNode{3, 3};

    auto group_max_bits = [&](uint8_t idx, uint8_t count) -> uint32_t {
        uint32_t m = 0;
        for (uint8_t k = idx; k < idx + count; ++k) {
            m = std::max(m, dct_value_bits(plan.raw[k]));
        }
        return m;
    };

    for (uint32_t bp = plan.n_bits; bp >= 1u; --bp) {
        uint32_t p = head;

        while (p < tail) {
            const DctNode node = list[p];
            if (node.type == 0 && node.idx == 0) {
                ++p;
                continue;
            }

            const uint8_t idx = node.idx;
            switch (node.type) {
                case 3: {
                    const int16_t v = plan.raw[idx];
                    const bool active = v != 0 && dct_value_bits(v) == bp;

                    bw.write_bit(active);
                    if (active) {
                        write_dct_value(bw, v, bp);
                        list[p] = DctNode{};
                    }
                    ++p;
                    break;
                }
                case 0: {
                    // A type-0 node eventually turns into a type-1 node covering
                    // idx+4..idx+19, so it must split no later than the highest
                    // bitplane used anywhere in that 20-coefficient subtree.
                    const uint32_t mp = group_max_bits(idx, 20);

                    if (mp == bp) {
                        bw.write_bit(true);
                        list[p] = DctNode{static_cast<uint8_t>(idx + 4u), 1};
                        for (uint8_t k = idx; k < idx + 4u; ++k) {
                            const int16_t v = plan.raw[k];

                            if (v != 0 && dct_value_bits(v) == bp) {
                                bw.write_bit(false);
                                write_dct_value(bw, v, bp);
                            } else {
                                bw.write_bit(true);
                                if (head > 0) {
                                    list[--head] = DctNode{k, 3};
                                }
                            }
                        }
                        // Re-visit this slot (now type 1) at the same bitplane.
                    } else {
                        bw.write_bit(false);
                        ++p;
                    }
                    break;
                }
                case 1: {
                    const uint32_t mp = group_max_bits(idx, 16);

                    if (mp == bp) {
                        bw.write_bit(true);
                        list[p] = DctNode{idx, 2};
                        if (tail + 3 <= 128) {
                            list[tail++] = DctNode{static_cast<uint8_t>(idx + 4u), 2};
                            list[tail++] = DctNode{static_cast<uint8_t>(idx + 8u), 2};
                            list[tail++] = DctNode{static_cast<uint8_t>(idx + 12u), 2};
                        }
                    } else {
                        bw.write_bit(false);
                        ++p;
                    }
                    break;
                }
                case 2: {
                    const uint32_t mp = group_max_bits(idx, 4);

                    if (mp == bp) {
                        bw.write_bit(true);
                        list[p] = DctNode{};
                        ++p;
                        for (uint8_t k = idx; k < idx + 4u; ++k) {
                            const int16_t v = plan.raw[k];

                            if (v != 0 && dct_value_bits(v) == bp) {
                                bw.write_bit(false);
                                write_dct_value(bw, v, bp);
                            } else {
                                bw.write_bit(true);
                                if (head > 0) {
                                    list[--head] = DctNode{k, 3};
                                }
                            }
                        }
                    } else {
                        bw.write_bit(false);
                        ++p;
                    }
                    break;
                }
            }
        }
    }
}

}  // namespace bink2::bink1_encoder_detail
