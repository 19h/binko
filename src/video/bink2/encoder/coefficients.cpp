#include "video/bink2/encoder/coefficients.hpp"

#include "video/bink2/decoder_tables.hpp"
#include "video/bink2/encoder_simd.hpp"
#include "video/bink2/encoder_tables.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <utility>

namespace bink2::encoder_detail {

using namespace detail;

namespace {

constexpr std::array<std::array<int, 66>, 2> kSkipCosts = [] {
    std::array<std::array<int, 66>, 2> t{};
    for (int m = 0; m < 2; ++m) {
        const auto& len = (m == 0) ? kB2SkipLen1 : kB2SkipLen2;
        for (int i = 0; i <= 10; ++i) {
            t[m][i] = len[i];
        }
        for (int i = 11; i <= 63; ++i) {
            t[m][i] = len[11] + 6;
        }
        t[m][64] = len[12];
        t[m][65] = len[13];
    }
    return t;
}();

// The coefficients of a block that aren't 0, from the last one down to the DC (which
// costs nothing here).
struct Candidates {
    int count;
    int zig[64];
    int rate[64];
    bool is_large[64];  // its level is more than 1
    double dist[64];    // what the picture loses without it
    double before[64];  // sum of dist of the ones before it in this list
    double total;
};

struct Selection {
    uint64_t mask{0};
    int bits{0};
};

// The dynamic programming: which coefficients are worth their bits, with each of
// the two tables of run lengths.
#if !BINK2_X86_64_SIMD
Selection select_coefficients(const Candidates& c, const std::array<int, 66>& skip_costs) {
    // The cheapest ways to code what comes after a candidate, and that with the candidate.
    struct Path {
        double cost;
        uint64_t mask;
        int bits;
    };

    Path after[64];
    Path with[64];

    for (int k = 0; k < c.count; ++k) {
        const int zig = c.zig[k];
        Path best{0.0, 0, 0};

        if (zig != 63) {
            const int end = skip_costs[64];
            best = {static_cast<double>(end) + c.before[k], 0, end};
            double dropped = 0.0;
            int next = -1;
            int next_skip = 0;

            for (int j = k - 1; j >= 0; --j) {
                const int skip = skip_costs[static_cast<size_t>(c.zig[j] - zig - 1)];
                const double cost = static_cast<double>(skip) + dropped + with[j].cost;
                if (best.cost > cost) {
                    best.cost = cost;
                    next = j;
                    next_skip = skip;
                }
                if (c.is_large[j]) {
                    break;
                }
                dropped += c.dist[j];
                if (dropped > best.cost) {
                    break;
                }
            }

            if (next >= 0) {
                best.bits = next_skip + with[next].bits;
                best.mask = with[next].mask;
            }

            // A run of seven has a code of its own.
            if (k >= 7 && c.zig[k - 7] == zig + 7) {
                int run = skip_costs[65];

                for (int j = k - 7; j < k; ++j) {
                    run += c.rate[j];
                }

                const double cost = static_cast<double>(run) + after[k - 7].cost;
                if (best.cost > cost) {
                    best = {
                        cost,
                        after[k - 7].mask | (0x7FULL << (zig + 1)),
                        after[k - 7].bits + run};
                }
            }
        }

        after[k] = best;
        with[k] = {
            static_cast<double>(c.rate[k]) + best.cost,
            best.mask | (1ULL << zig),
            c.rate[k] + best.bits};
    }

    const Path& all = with[c.count - 1];
    return c.total > all.cost ? Selection{all.mask & ~1ULL, all.bits} : Selection{};
}

void select_with_both_tables(const Candidates& c, Selection (&out)[2]) {
    for (size_t mode = 0; mode < 2; ++mode) {
        out[mode] = select_coefficients(c, kSkipCosts[mode]);
    }
}
#else
// The costs of both tables side by side.
constexpr std::array<std::array<double, 2>, 66> kSkipCostPairs = [] {
    std::array<std::array<double, 2>, 66> pairs{};
    for (size_t i = 0; i < pairs.size(); ++i) {
        for (size_t mode = 0; mode < 2; ++mode) {
            pairs[i][mode] = kSkipCosts[mode][i];
        }
    }
    return pairs;
}();

// The same for both tables at once: the additions and comparisons are those of the version
// above, carried out for the two tables side by side.
void select_with_both_tables(const Candidates& c, Selection (&out)[2]) {
    struct Path {
        uint64_t mask;
        int bits;
    };

    alignas(16) double after_cost[64][2];
    alignas(16) double with_cost[64][2];
    Path after[64][2];
    Path with[64][2];

    for (int k = 0; k < c.count; ++k) {
        const int zig = c.zig[k];
        __m128d best = _mm_setzero_pd();
        Path path[2]{};

        if (zig != 63) {
            best = _mm_add_pd(_mm_loadu_pd(kSkipCostPairs[64].data()), _mm_set1_pd(c.before[k]));
            __m128d dropped = _mm_setzero_pd();
            __m128d is_active = _mm_castsi128_pd(_mm_set1_epi32(-1));
            __m128i next = _mm_set1_epi32(-1);

            for (int j = k - 1; j >= 0; --j) {
                const __m128d skip =
                    _mm_loadu_pd(kSkipCostPairs[static_cast<size_t>(c.zig[j] - zig - 1)].data());
                const __m128d cost =
                    _mm_add_pd(_mm_add_pd(skip, dropped), _mm_load_pd(with_cost[j]));
                const __m128d is_better = _mm_and_pd(_mm_cmpgt_pd(best, cost), is_active);
                best = _mm_or_pd(_mm_and_pd(is_better, cost), _mm_andnot_pd(is_better, best));
                const __m128i chosen = _mm_castpd_si128(is_better);
                next = _mm_or_si128(
                    _mm_and_si128(chosen, _mm_set1_epi32(j)),
                    _mm_andnot_si128(chosen, next));
                if (c.is_large[j]) {
                    break;
                }
                dropped = _mm_add_pd(dropped, _mm_set1_pd(c.dist[j]));
                is_active = _mm_andnot_pd(_mm_cmpgt_pd(dropped, best), is_active);
                if (_mm_movemask_pd(is_active) == 0) {
                    break;
                }
            }

            const int nexts[2] = {
                _mm_cvtsi128_si32(next),
                _mm_cvtsi128_si32(_mm_unpackhi_epi64(next, next))};

            for (size_t mode = 0; mode < 2; ++mode) {
                const int j = nexts[mode];
                path[mode] = j < 0 ? Path{0, kSkipCosts[mode][64]}
                                   : Path{
                                         with[j][mode].mask,
                                         kSkipCosts[mode][static_cast<size_t>(c.zig[j] - zig - 1)]
                                             + with[j][mode].bits};
            }

            if (k >= 7 && c.zig[k - 7] == zig + 7) {
                int rates = 0;

                for (int j = k - 7; j < k; ++j) {
                    rates += c.rate[j];
                }

                alignas(16) double costs[2];
                _mm_store_pd(costs, best);

                for (size_t mode = 0; mode < 2; ++mode) {
                    const int run = kSkipCosts[mode][65] + rates;
                    const double cost = static_cast<double>(run) + after_cost[k - 7][mode];
                    if (!(costs[mode] > cost)) {
                        continue;
                    }
                    costs[mode] = cost;
                    path[mode] = {
                        after[k - 7][mode].mask | (0x7FULL << (zig + 1)),
                        after[k - 7][mode].bits + run};
                }
                best = _mm_load_pd(costs);
            }
        }

        _mm_store_pd(after_cost[k], best);
        _mm_store_pd(with_cost[k], _mm_add_pd(_mm_set1_pd(c.rate[k]), best));

        for (size_t mode = 0; mode < 2; ++mode) {
            after[k][mode] = path[mode];
            with[k][mode] = {path[mode].mask | (1ULL << zig), c.rate[k] + path[mode].bits};
        }
    }

    for (size_t mode = 0; mode < 2; ++mode) {
        const Path& all = with[c.count - 1][mode];
        out[mode] = c.total > with_cost[c.count - 1][mode] ? Selection{all.mask & ~1ULL, all.bits}
                                                           : Selection{};
    }
}
#endif

// The coefficients of block b.
void list_candidates(const QuadrantInput& in, int b, Candidates& out) {
    const float step = kB2StepQ[std::min(in.q, 39)];
    const bool is_visible = in.x + (b & 1) * 8 < in.vis_w && in.y + (b >> 1) * 8 < in.vis_h;
    int n = 0;
    double sum = 0.0;

    for (uint64_t m = in.quantised.mask[b]; m != 0; ++n) {
        const int zig = 63 - std::countl_zero(m);
        m ^= 1ULL << zig;
        const int code = in.quantised.kcode[zig][b];
        out.zig[n] = zig;
        out.rate[n] = (code >= 4 ? code - 2 : 1) + kB2LevelCodeLen[static_cast<size_t>(code)];
        out.is_large[n] = code > 1;

        double dist = 0.0;
        if (is_visible) {
            const int pos = kBink2ZigzagScan[zig];
            const float src = in.weight[pos] * in.dct.c[pos][b];
            const float error = static_cast<float>(in.quantised.level[zig][b]) * step - src;

            dist = static_cast<double>(src * src - error * error) * in.dist_scale;
        }

        out.dist[n] = dist;
        out.before[n] = sum;
        sum += dist;
    }
    out.zig[n] = 0;
    out.rate[n] = 0;
    out.is_large[n] = false;
    out.dist[n] = 0.0;
    out.before[n] = sum;
    out.total = sum;
    out.count = n + 1;
}

}  // namespace

void quantize_quadrant(
    const BlockDct& dct,
    int q,
    const std::array<float, 64>& weight,
    QuantQuad& out) {
    const float inv = kB2InvQ[std::min(q, 39)];
    uint64_t masks[4]{};

    for (int b = 0; b < 4; ++b) {
        out.level[0][b] = out.kcode[0][b] = 0;
    }

    for (int s = 1; s < 64; ++s) {
        const int pos = kBink2ZigzagScan[s];
        const uint64_t used =
            simd::quantize_4(dct.c[pos].data(), weight[pos], inv, out.level[s], out.kcode[s]);

        for (int b = 0; b < 4; ++b) {
            masks[b] |= ((used >> b) & 1u) << s;
        }
    }

    std::copy_n(masks, 4, out.mask);
}

// Selects the coefficients of a quadrant with either of the two tables of run lengths, and
// puts the pixels that they give into pixels[0] and pixels[1].
void choose_coefficients(
    const QuadrantInput& in,
    QuadrantResult (&results)[2],
    uint8_t* const (&pixels)[2],
    int stride) {
    const auto rebuild =
        [&](const int16_t ac[4][64], const bool (&has_ac)[4], Reconstruction& out) {
            out.distortion = reconstruct_quadrant(
                ac,
                in.dc,
                has_ac,
                out.pixels,
                in.dist_params,
                in.pred,
                in.pred_stride);
            if (in.is_chroma) {
                out.distortion += out.distortion;  // it counts twice in RAD
            }
        };
    const auto store = [&](const Reconstruction& from, int mode) {
        for (int y = 0; y < 16; ++y) {
            std::copy_n(from.pixels + y * 16, 16, pixels[mode] + y * stride);
        }
    };

    Reconstruction dc_only_memory;
    bool has_dc_only = false;
    const auto dc_only = [&]() -> const Reconstruction& {
        static constexpr int16_t kNoAc[4][64]{};
        if (!has_dc_only) {
            rebuild(kNoAc, {false, false, false, false}, dc_only_memory);
        }
        has_dc_only = true;
        return dc_only_memory;
    };

    // Out-of-frame / edge: no AC, and it costs nothing.
    if (in.x >= in.vis_w || in.y >= in.vis_h || in.is_edge) {
        for (int mode = 0; mode < 2; ++mode) {
            results[mode] = {};
            store(dc_only(), mode);
        }

        return;
    }

    Selection selections[4][2];

    for (int b = 0; b < 4; ++b) {
        Candidates candidates;
        list_candidates(in, b, candidates);
        select_with_both_tables(candidates, selections[b]);
    }
    Reconstruction with_ac;
    uint64_t rebuilt[4]{};  // the coefficients of with_ac

    for (int mode = 0; mode < 2; ++mode) {
        QuadrantResult& res = results[mode];
        res = {};
        uint64_t used = 0;

        for (int b = 0; b < 4; ++b) {
            const Selection& s = selections[b][mode];
            res.out.masks[b] = s.mask;
            res.out.bits[b] = s.bits;
            res.bits += s.bits;
            used |= s.mask;
        }
        if (used != 0 && !std::ranges::equal(rebuilt, res.out.masks)) {
            alignas(16) int16_t ac[4][64]{};
            bool has_ac[4];

            for (int b = 0; b < 4; ++b) {
                rebuilt[b] = res.out.masks[b];
                has_ac[b] = rebuilt[b] != 0;

                for (uint64_t m = rebuilt[b]; m != 0; m &= m - 1) {
                    const int zig = std::countr_zero(m);
                    const int pos = kBink2ZigzagScan[zig];
                    const int trans = (pos >> 3) | ((pos & 7) << 3);
                    const int scaled =
                        in.quantised.level[zig][b] * static_cast<int>(in.scale[in.q & 3][trans]);
                    ac[b][trans] = static_cast<int16_t>(((scaled << (in.q >> 2)) + 64) >> 7);
                }
            }

            rebuild(ac, has_ac, with_ac);
        }
        const Reconstruction& selected = used != 0 ? with_ac : dc_only();

        // Nothing but the DC may be better, but RAD only looks if there are just low
        // coefficients.
        const double dc_cost =
            (used & ~7ULL) != 0 ? kInf : static_cast<double>(dc_only().distortion) * in.plane_x;
        const double cost =
            static_cast<double>(selected.distortion) * in.plane_x + static_cast<double>(res.bits);
        if (cost <= dc_cost) {
            res.distortion = selected.distortion;
            res.cost_delta = cost;
            store(selected, mode);
        } else {
            res = {.distortion = dc_only().distortion, .cost_delta = dc_cost};
            store(dc_only(), mode);
        }

        for (int b = 0; b < 4; ++b) {
            if (res.out.bits[b] != 0) {
                res.out.flags |= (mode != 0 ? 0x10001u : 1u) << b;
            }
        }
    }
}

namespace {

// ---------------------------------------------------------------------------
// AC writer
// ---------------------------------------------------------------------------
void write_ac_block(BitVec& bw, const QuantQuad& qq, int block, const OutQuad& oq) {
    const bool active = (oq.flags & (1u << block)) != 0;
    if (!active) {
        return;
    }

    const int mode = (oq.flags >> (block + 16)) & 1;
    const auto& len_tbl = mode ? kB2SkipLen2 : kB2SkipLen1;
    const auto& code_tbl = mode ? kB2SkipCode2 : kB2SkipCode1;
    int pos = 1;
    int run = 0;  // of seven coefficients in a row that aren't 0

    while (true) {
        if (--run <= 0) {
            const uint64_t rest = oq.masks[block] >> pos;

            if (rest == 0) {
                break;
            }
            if ((rest & 0x7FULL) == 0x7FULL) {
                bw.put(code_tbl[13], len_tbl[13]);
                run = 7;
            } else {
                const int skip = std::countr_zero(rest);

                if (skip <= 10) {
                    bw.put(code_tbl[skip], len_tbl[skip]);
                } else {
                    bw.put(code_tbl[11], len_tbl[11]);
                    bw.put(static_cast<uint32_t>(skip & 0x3F), 6);
                }
                pos += skip;
            }
        }

        const int lev = qq.level[pos][block];
        const int code = qq.kcode[pos][block];
        const int mag = std::abs(lev);

        bw.put(kB2LevelCode[code], kB2LevelCodeLen[code]);
        if (code >= 4) {
            const int extra_len = code - 3;
            const uint32_t mask = (1u << extra_len) - 1u;
            const int extra = (mag - (1 << extra_len) - 2) & static_cast<int>(mask);
            bw.put(static_cast<uint32_t>(extra), extra_len);
        }
        bw.put_bit(lev < 0);
        ++pos;

        if (pos >= 64) {
            return;
        }
    }

    // EOB (only when remaining mask became zero)
    bw.put(code_tbl[12], len_tbl[12]);
}

// Superblock AC energy, summed as RAD sums it because the float rounding feeds
// lambda and the mode decision: four running totals, one per block position of
// a quadrant, add up the quadrants in turn (for the luma total: Y, then alpha,
// then HDR), and the four are summed from the first to the last. Chroma (the
// Cb quadrant, then the Cr one) is summed the same way, and that total is
// added to the luma total twice.
template<typename Term>
float sum_ac_energy(const PlaneDct pdct[5], bool alpha_active, bool hdr_active, Term term) {
    struct Totals {
        float one[4]{};

        void add(const Totals& o) {
            for (int l = 0; l < 4; ++l) {
                one[l] = one[l] + o.one[l];
            }
        }

        [[nodiscard]] float sum() const {
            return ((one[0] + one[1]) + one[2]) + one[3];
        }
    };

    auto quadrant = [&](const BlockDct& d) {
        Totals acc;
        for (int g = 1; g < 64; ++g) {
            for (int l = 0; l < 4; ++l) {
                acc.one[l] = acc.one[l] + term(d.c[g][l]);
            }
        }
        return acc;
    };
    Totals luma;

    for (int q = 0; q < 4; ++q) {
        luma.add(quadrant(pdct[0].q[q]));
        if (alpha_active) {
            luma.add(quadrant(pdct[3].q[q]));
        }
        if (hdr_active) {
            luma.add(quadrant(pdct[4].q[q]));
        }
    }
    Totals chroma = quadrant(pdct[2].q[0]);
    chroma.add(quadrant(pdct[1].q[0]));
    const float c = chroma.sum();

    return luma.sum() + (c + c);
}

}  // namespace

// Sum of squares, drives the adaptive quantizer.
float compute_activity(const PlaneDct pdct[5], bool alpha_active, bool hdr_active) {
    return sum_ac_energy(pdct, alpha_active, hdr_active, [](float c) {
        return c * c;
    });
}

// Sum of magnitudes, orders the inter/intra candidates.
float compute_activity_abs(const PlaneDct pdct[5], bool alpha_active, bool hdr_active) {
    return sum_ac_energy(pdct, alpha_active, hdr_active, [](float c) {
        return std::fabs(c);
    });
}

void encode_plane_candidate(
    PlaneCand& pc,
    const PlaneDct& pdct,
    const int nb[9],
    const std::array<uint8_t, 16>& table,
    uint32_t prev_ctrl,
    int q,
    int sb_x,
    int sb_y,
    int vis_w,
    int vis_h,
    const uint8_t* src_base,
    int src_stride,
    const uint8_t* weight_base,
    uint8_t* mode_bufs[2]) {
    std::array<float, 16> dc_in{};

    for (int qi = 0; qi < pc.quads; ++qi) {
        for (int b = 0; b < 4; ++b) {
            dc_in[qi * 4 + b] = pdct.q[qi].c[0][b];
        }
    }

    pc.dc = encode_dc_block(dc_in.data(), pc.quads, nb, table, q, pc.dist_scale, pc.edge_byte);

    // Per quadrant, both modes.
    double mode_cost[2]{0.0, 0.0};

    for (int qi = 0; qi < pc.quads; ++qi) {
        QuantQuad qq;
        if (pc.chroma) {
            quantize_quadrant(pdct.q[0], q, kB2WeightChroma, qq);
        } else {
            quantize_quadrant(pdct.q[qi], q, kB2WeightLuma, qq);
        }
        const uint8_t* src_q = src_base + 16 * (qi & 1) + 16 * (qi >> 1) * src_stride;
        DistParams dp;
        dp.plane = pc.plane;
        dp.quadrant = qi;
        dp.edge_byte = pc.edge_byte;
        dp.src_stride = src_stride;
        dp.src_quad = src_q;
        dp.src_premetric = pc.premetric[qi];
        if (weight_base != nullptr) {
            dp.weight = weight_base + (src_q - src_base);
        }

        int32_t dcq[4];
        for (int b = 0; b < 4; ++b) {
            dcq[b] = pc.dc.dc[qi * 4 + b];
        }

        // edge flag and temporary scaling
        bool edge = false;
        double px = pc.plane_x;
        double ds = pc.dist_scale;

        if (pc.luma_like) {
            if ((1u << qi) & pc.edge_byte) {
                if (pc.edge_byte != 15) {
                    px *= kB2EdgeWeight;
                    ds *= kB2EdgeWeight;
                }
                edge = true;
            }
        } else {
            edge = (pc.edge_byte == 15);
        }

        const int stride = pc.chroma ? 16 : 32;
        const int at = (qi & 1) * 16 + (qi >> 1) * 16 * stride;

        const QuadrantInput in{
            qq,
            pdct.q[qi],
            pc.chroma ? kB2WeightChroma : kB2WeightLuma,
            pc.chroma ? kBink2IntraChromaScaleT : kBink2IntraLumaScaleT,
            q,
            pc.chroma,
            edge,
            px,
            ds,
            sb_x + 16 * (qi & 1),
            sb_y + 16 * (qi >> 1),
            vis_w,
            vis_h,
            dcq,
            dp,
            nullptr,
            0};
        QuadrantResult results[2];
        choose_coefficients(in, results, {mode_bufs[0] + at, mode_bufs[1] + at}, stride);
        for (int mode = 0; mode < 2; ++mode) {
            pc.out_mode[mode][qi] = results[mode].out;
            pc.quad_bits[mode][qi] = results[mode].bits;
            pc.quad_dist[mode][qi] = results[mode].distortion;
            mode_cost[mode] += results[mode].cost_delta;
        }
    }

    const int mode = (mode_cost[0] > mode_cost[1]) ? 1 : 0;
    pc.chosen_mode = mode;
    for (int qi = 0; qi < pc.quads; ++qi) {
        pc.out[qi] = pc.out_mode[mode][qi];
    }

    // Control target from selected modes' flags.
    uint32_t target = 0;
    for (int qi = 0; qi < pc.quads; ++qi) {
        uint32_t fl = pc.out[qi].flags;
        // Ensure selected mode's duplicate mask is intact (choose_coefficients already emits
        // it); shift into place.
        target |= fl << (4 * qi);
    }

    pc.target_ctrl = target;
    BitVec cb;

    if (pc.luma_like) {
        write_4ctrl(cb, prev_ctrl, target, true);
    } else {
        write_1ctrl(cb, prev_ctrl, target);
    }
    pc.control_bits = cb;
    pc.header_bits = cb;
    pc.header_bits.append(pc.dc.bits);

    int ac = 0;

    for (int qi = 0; qi < pc.quads; ++qi) {
        ac += pc.quad_bits[mode][qi];
    }
    pc.ac_bits = ac;
    pc.plane_bits = static_cast<int>(pc.header_bits.size()) + ac;

    float pd = 0.0f;

    for (int qi = 0; qi < pc.quads; ++qi) {
        pd = pd + pc.quad_dist[mode][qi];
    }
    pc.plane_dist = pd;

    int ac_metric = 4;

    for (int qi = 0; qi < pc.quads; ++qi) {
        uint32_t fl = pc.out[qi].flags;
        for (int b = 0; b < 4; ++b) {
            if (fl & (1u << b)) {
                ac_metric += 2 * std::popcount(pc.out[qi].masks[b] & ~1ULL) + 8;
            }
        }
    }

    pc.raw_metric = (ac_metric + 3) & ~3;
}

void write_plane_ac(
    BitVec& bw,
    const PlaneCand& pc,
    const PlaneDct& pdct,
    int q,
    const std::array<float, 64>* weight_override) {
    for (int qi = 0; qi < pc.quads; ++qi) {
        QuantQuad qq;

        const auto& weight = weight_override ? *weight_override
            : pc.chroma                      ? kB2WeightChroma
                                             : kB2WeightLuma;
        quantize_quadrant(pdct.q[pc.chroma ? 0 : qi], q, weight, qq);

        for (int b = 0; b < 4; ++b) {
            write_ac_block(bw, qq, b, pc.out[qi]);
        }
    }
}

}  // namespace bink2::encoder_detail
