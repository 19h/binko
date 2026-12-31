#include "video/bink2/encoder/transform.hpp"

#include "video/bink2/decoder_simd.hpp"
#include "video/bink2/decoder_tables.hpp"
#include "video/bink2/encoder_simd.hpp"
#include "video/bink2/encoder_tables.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace bink2::encoder_detail {

using namespace detail;

namespace {

// ---------------------------------------------------------------------------
// Forward transform (float, in RAD's exact order of operations)
// ---------------------------------------------------------------------------
void fwd_dct1d(float* x) {
    // Inputs x[0..7].  Keep float precision at every step.
    const float x0 = x[0];
    const float x1 = x[1];
    const float x2 = x[2];
    const float x3 = x[3];
    const float x4 = x[4];
    const float x5 = x[5];
    const float x6 = x[6];
    const float x7 = x[7];
    const float sum07 = x0 + x7;
    const float diff07 = x0 - x7;
    const float sum16 = x1 + x6;
    const float diff16 = x1 - x6;
    const float sum25 = x2 + x5;
    const float diff25 = x2 - x5;
    const float sum34 = x3 + x4;
    const float diff34 = x3 - x4;

    const float inner = sum16 + sum25;
    const float inner_diff = sum16 - sum25;
    const float outer = sum07 + sum34;
    const float outer_diff = sum07 - sum34;

    x[0] = outer + inner;
    x[4] = outer - inner;
    x[2] = inner_diff * 0.5f + outer_diff * 1.25f;
    x[6] = outer_diff * 0.5f - inner_diff * 1.25f;

    const float edge_sum = 0.25f * diff34 + 1.1875f * diff07;
    const float edge_diff = 0.25f * diff07 - 1.1875f * diff34;
    const float middle_sum = 0.6875f * diff25 + diff16;
    const float middle_diff = diff25 - 0.6875f * diff16;
    const float a = middle_diff - edge_diff;
    const float b = edge_sum - middle_sum;

    x[1] = middle_sum + edge_sum;
    x[3] = b - a;
    x[5] = a + b;
    x[7] = middle_diff + edge_diff;
}

}  // namespace

void forward_dct_quadrant(const uint8_t* src, int stride, BlockDct& out) {
    alignas(16) float arr[64][4]{};

    for (int b = 0; b < 4; ++b) {
        const int bx = (b & 1) * 8;
        const int by = (b >> 1) * 8;
        for (int y = 0; y < 8; ++y) {
            const uint8_t* row = src + (by + y) * stride + bx;
            for (int x = 0; x < 8; ++x) {
                arr[y * 8 + x][b] = static_cast<float>(row[x]);
            }
        }
    }

    for (int x = 0; x < 8; ++x) {
        for (int b = 0; b < 4; ++b) {
            float tmp[8];
            for (int y = 0; y < 8; ++y) {
                tmp[y] = arr[y * 8 + x][b];
            }
            fwd_dct1d(tmp);
            for (int y = 0; y < 8; ++y) {
                arr[y * 8 + x][b] = tmp[y];
            }
        }
    }

    for (int y = 0; y < 8; ++y) {
        for (int b = 0; b < 4; ++b) {
            float tmp[8];
            for (int x = 0; x < 8; ++x) {
                tmp[x] = arr[y * 8 + x][b];
            }
            fwd_dct1d(tmp);
            for (int x = 0; x < 8; ++x) {
                arr[y * 8 + x][b] = tmp[x];
            }
        }
    }

    for (int g = 0; g < 64; ++g) {
        for (int b = 0; b < 4; ++b) {
            out.c[g][b] = arr[g][b] * kB2Norm[g];
        }
    }
}

void forward_dct_quadrant_resid(
    const uint8_t* src,
    int src_stride,
    const uint8_t* pred,
    int pred_stride,
    BlockDct& out) {
    alignas(16) float arr[64][4]{};

    for (int b = 0; b < 4; ++b) {
        const int bx = (b & 1) * 8;
        const int by = (b >> 1) * 8;
        for (int y = 0; y < 8; ++y) {
            const uint8_t* row = src + (by + y) * src_stride + bx;
            const uint8_t* prow = pred + (by + y) * pred_stride + bx;
            for (int x = 0; x < 8; ++x) {
                arr[y * 8 + x][b] =
                    static_cast<float>(static_cast<int>(row[x]) - static_cast<int>(prow[x]));
            }
        }
    }

    for (int x = 0; x < 8; ++x) {
        for (int b = 0; b < 4; ++b) {
            float tmp[8];
            for (int y = 0; y < 8; ++y) {
                tmp[y] = arr[y * 8 + x][b];
            }
            fwd_dct1d(tmp);
            for (int y = 0; y < 8; ++y) {
                arr[y * 8 + x][b] = tmp[y];
            }
        }
    }

    for (int y = 0; y < 8; ++y) {
        for (int b = 0; b < 4; ++b) {
            float tmp[8];
            for (int x = 0; x < 8; ++x) {
                tmp[x] = arr[y * 8 + x][b];
            }
            fwd_dct1d(tmp);
            for (int x = 0; x < 8; ++x) {
                arr[y * 8 + x][b] = tmp[x];
            }
        }
    }

    for (int g = 0; g < 64; ++g) {
        for (int b = 0; b < 4; ++b) {
            out.c[g][b] = arr[g][b] * kB2Norm[g];
        }
    }
}

namespace {

// ---------------------------------------------------------------------------
// DC prediction, quantization and the choice of codes.
// ---------------------------------------------------------------------------
int dc_symbol_bits(int value) {
    const int mag = std::abs(value);

    if (mag == 0) {
        return 0;
    }
    if (mag < 4) {
        return kB2LevelCodeLen[mag + 1] + 1;
    }

    const int bits = 32 - std::countl_zero(static_cast<uint32_t>(mag - 2));
    return bits + kB2LevelCodeLen[bits + 3];
}

void write_dc_symbol(BitVec& bw, int value) {
    const int mag = std::abs(value);

    if (mag < 4) {
        bw.put(kB2LevelCode[mag + 1], kB2LevelCodeLen[mag + 1]);
    } else {
        const uint32_t rest = static_cast<uint32_t>(mag - 2);
        const int bits = 32 - std::countl_zero(rest);
        bw.put(kB2LevelCode[bits + 3], kB2LevelCodeLen[bits + 3]);
        bw.put((bits >= 2) ? (rest & ((1u << (bits - 1)) - 1u)) : 0u, bits - 1);
    }

    if (value != 0) {
        bw.put_bit(value < 0);
    }
}

// The DC of block `at` as predicted from the blocks before it, in the way `kind` of the
// prediction tables. nb[] has the blocks around the superblock: four above, four on the
// left, and the corner.
int predict_dc(int kind, const int recon[16], int at, const int nb[9], int start_value) {
    const auto extrapolate = [](int a, int b) {
        return std::clamp(2 * a - b, std::min(a, b), std::max(a, b));
    };
    const auto gradient = [](int a, int b, int corner) {
        return std::clamp(a + b - corner, std::min({a, b, corner}), std::max({a, b, corner}));
    };

    switch (kind) {
        case 1:
            return recon[at - 1];
        case 2:
            return extrapolate(recon[at - 1], recon[at + 3]);
        case 3:
            return extrapolate(recon[at - 4], recon[at - 3]);
        case 4:
            return gradient(recon[at - 1], recon[at - 4], recon[at - 5]);
        case 5:
            return extrapolate(nb[4], nb[5]);
        case 6:
        case 7:
        case 8:
            return gradient(recon[at - 1], nb[kind - 1], nb[kind - 2]);
        case 9:
            return extrapolate(nb[0], nb[1]);
        case 10:
        case 11:
        case 12:
            return gradient(recon[at - 4], nb[kind - 9], nb[kind - 10]);
        case 13:
            return gradient(nb[4], nb[0], nb[8]);
        default:
            return start_value;
    }
}

}  // namespace

DcResult encode_dc_block(
    const float* dc_in,
    int quads,
    const int nb[9],
    const std::array<uint8_t, 16>& table,
    int q,
    double dist_scale,
    uint8_t edge_byte,
    bool inter) {
    const int nblocks = quads * 4;
    const int edge_shift = (quads == 1) ? 0 : 2;
    const int table_kind = [&]() {
        for (int i = 0; i < 4; ++i) {
            if (table == kB2PredTables[i]) {
                return i;
            }
        }
        return 0;
    }();
    const bool no_neighbors = !inter && (table_kind == 0);
    const int start_value = no_neighbors ? 1024 : 0;
    const int q_idx = std::max(8, q);
    const int dc_scale = static_cast<int>(kBink2Fix10DcDequant[std::min(q_idx, 39)]);
    const float inv = kB2InvQ[std::min(q_idx, 39)];

    DcResult result;
    result.nblocks = nblocks;
    result.present = true;
    double best_score = 1.0e300;
    std::array<int32_t, 16> best_dc{};
    BitVec best_bits;

    for (int trial = 0; trial < 2; ++trial) {
        const bool present = no_neighbors || trial != 0;
        BitVec bw;
        bw.put_bit(present);
        int recon[16]{};
        double dist_acc = 0.0;

        for (int block = 0; block < nblocks; ++block) {
            const int at = kB2Order[block];
            const bool outside = (edge_byte & (1u << (block >> edge_shift))) != 0;
            const double weight = outside ? kB2EdgeWeight : dist_scale;
            const float value = dc_in[block];
            const int pred = predict_dc(table[at], recon, at, nb, start_value);
            const auto rebuild = [&](int level) {
                const int dc = pred + ((dc_scale * level + 512) >> 10);
                return inter ? std::clamp(dc, -2047, 2047) : std::clamp(dc, 0, 2047);
            };
            const auto squared_error = [&](int dc) {
                const float diff = value - static_cast<float>(dc);
                return diff * diff;
            };
            const float scaled = (value - static_cast<float>(pred)) * inv;
            int level =
                std::clamp(static_cast<int>(scaled + std::copysign(0.5f, scaled)), -511, 511);
            if (!present || outside) {
                level = 0;
            }
            int dc = (inter && trial == 0) ? 0 : rebuild(level);
            float error = squared_error(dc);

            if (level != 0) {
                // The level next to it, if that needs fewer bits and is better in all.
                const int smaller = level > 0 ? level - 1 : level + 1;
                const int level_bits = dc_symbol_bits(level);
                const int smaller_bits = smaller == 0 ? 1 : dc_symbol_bits(smaller);

                if (smaller_bits < level_bits) {
                    const int smaller_dc = rebuild(smaller);
                    const float smaller_error = squared_error(smaller_dc);

                    if (static_cast<double>(error) * weight + static_cast<double>(level_bits)
                        > static_cast<double>(smaller_error) * weight
                            + static_cast<double>(smaller_bits)) {
                        level = smaller;
                        dc = smaller_dc;
                        error = smaller_error;
                    }
                }
            }

            if (present) {
                write_dc_symbol(bw, level);
            }
            recon[at] = dc;
            dist_acc += static_cast<double>(error) * weight;
        }

        double score = static_cast<double>(bw.size()) + dist_acc;
        if (best_score > score) {
            best_score = score;
            for (int i = 0; i < nblocks; ++i) {
                best_dc[i] = recon[kB2Order[i]];
            }
            best_bits = std::move(bw);
        }
    }

    result.dc = best_dc;
    result.bits = std::move(best_bits);
    return result;
}

// ---------------------------------------------------------------------------
// Control mask entropy
// ---------------------------------------------------------------------------
void write_4ctrl(BitVec& bw, uint32_t prev_ctrl, uint32_t target, bool bink25) {
    const uint32_t m = target & 0xFFFFu;
    const uint16_t prev = static_cast<uint16_t>(prev_ctrl);
    int cnt = std::popcount(static_cast<uint16_t>(prev));
    uint32_t xm = 0;

    if (cnt >= 8) {
        xm = 0xFFFFu;
        cnt = 16 - cnt;
    }

    const uint32_t val = m ^ xm;
    if (val == 0) {
        bw.put_bit(true);
    } else {
        bw.put_bit(false);
        if (cnt > 3) {
            bw.put(val, 16);
        } else {
            for (int i = 0; i < 4; ++i) {
                uint32_t nib = (val >> (4 * i)) & 0xFu;

                if (nib == 0) {
                    bw.put_bit(true);
                } else {
                    bw.put_bit(false);
                    bw.put(nib, 4);
                }
            }
        }
    }

    if (!bink25 || m != 0) {
        bw.put_bit((target >> 16) != 0);
    }
}

void write_1ctrl(BitVec& bw, uint32_t prev_ctrl, uint32_t target) {
    uint32_t pred = (prev_ctrl & 0xF0000u);

    if (std::popcount(prev_ctrl & 0xFu) >= 2) {
        pred |= 0xFu;
    }

    if ((target & 0xF000Fu) == pred) {
        bw.put_bit(true);
    } else {
        bw.put_bit(false);
        bw.put(target & 0xFu, 4);
        bw.put_bit((target & 0xF0000u) != 0);
    }
}

namespace {

// ---------------------------------------------------------------------------
// Coefficient distortion helpers
// ---------------------------------------------------------------------------
using V8 = std::array<int16_t, 8>;

V8 vadd(const V8& a, const V8& b) {
    V8 r{};

    for (int i = 0; i < 8; ++i) {
        r[i] = static_cast<int16_t>(static_cast<uint16_t>(a[i]) + static_cast<uint16_t>(b[i]));
    }

    return r;
}

V8 vsub(const V8& a, const V8& b) {
    V8 r{};

    for (int i = 0; i < 8; ++i) {
        r[i] = static_cast<int16_t>(static_cast<uint16_t>(a[i]) - static_cast<uint16_t>(b[i]));
    }

    return r;
}

V8 vsrai16(const V8& a, int n) {
    V8 r{};

    for (int i = 0; i < 8; ++i) {
        r[i] = static_cast<int16_t>(a[i] >> n);
    }

    return r;
}

V8 vmulhi(const V8& a, const V8& b) {
    V8 r{};

    for (int i = 0; i < 8; ++i) {
        r[i] =
            static_cast<int16_t>((static_cast<int32_t>(a[i]) * static_cast<int32_t>(b[i])) >> 16);
    }

    return r;
}

V8 vconst(int16_t v) {
    V8 r{};

    for (auto& x : r) {
        x = v;
    }

    return r;
}

// The DCs of two blocks side by side.
using DcPair = std::array<int16_t, 2>;

// Eight values from one neighbour of `own` to the other. The neighbours are given as their
// difference to it.
std::array<V8, 8> blend(const V8& own, const V8& before, const V8& after) {
    constexpr std::array<int16_t, 4> kNearWeight{26624, 18432, 12288, 7168};
    constexpr std::array<int, 4> kFarShift{0, 7, 5, 4};  // The first value has only one neighbour.
    std::array<V8, 8> out;

    for (size_t i = 0; i < 4; ++i) {
        out[i] = vadd(own, vmulhi(vconst(kNearWeight[i]), before));
        out[7 - i] = vadd(own, vmulhi(vconst(kNearWeight[i]), after));
        if (i == 0) {
            continue;
        }

        out[i] = vadd(out[i], vsrai16(after, kFarShift[i]));
        out[7 - i] = vadd(out[7 - i], vsrai16(before, kFarShift[i]));
    }

    return out;
}

// The pixels of a block with DC only, the left or the right one of `row`, smoothed towards
// the blocks around it. A neighbour counts if its DC differs by less than the threshold.
void smooth_dc_block(
    const DcPair& above,
    const DcPair& row,
    const DcPair& below,
    int16_t threshold,
    uint8_t* dst,
    int stride,
    bool right) {
    constexpr int kValue = 0x1FFF;  // Blocks with AC have the bit above.
    const size_t column = right ? 1 : 0;
    const int own = row[column];
    const auto pick = [&](int16_t other, int otherwise) {
        return static_cast<int16_t>(std::abs(own - other) < threshold ? other & kValue : otherwise);
    };
    const int16_t centre = static_cast<int16_t>(own & kValue);
    const int16_t west = pick(row[0], centre);
    const int16_t east = pick(row[1], centre);

    // The rows above, below, and of the block itself.
    const V8 middle{pick(above[column], centre), pick(below[column], centre), centre};
    const V8 before{pick(above[0], west), pick(below[0], west), west};
    const V8 after{pick(above[1], east), pick(below[1], east), east};
    const std::array<V8, 8> columns =
        blend(vadd(middle, vconst(4)), vsub(before, middle), vsub(after, middle));

    V8 up{};
    V8 down{};
    V8 inside{};

    for (size_t x = 0; x < 8; ++x) {
        up[x] = columns[x][0];
        down[x] = columns[x][1];
        inside[x] = columns[x][2];
    }

    const std::array<V8, 8> rows = blend(inside, vsub(up, inside), vsub(down, inside));
    dst += right ? 8 : 0;

    for (const V8& pixels : rows) {
        for (size_t x = 0; x < 8; ++x) {
            dst[x] = static_cast<uint8_t>(std::clamp(pixels[x] >> 3, 0, 255));
        }
        dst += stride;
    }
}

// `selector` has a bit for each of the two blocks.
void smooth_dc(
    int selector,
    const DcPair& above,
    const DcPair& row,
    const DcPair& below,
    int16_t threshold,
    uint8_t* dst,
    int stride) {
    if (selector & 1) {
        smooth_dc_block(above, row, below, threshold, dst, stride, false);
    }
    if (selector & 2) {
        smooth_dc_block(above, row, below, threshold, dst, stride, true);
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Alpha weighting
// ---------------------------------------------------------------------------
AlphaWeights make_alpha_weights(const PaddedPlane& alpha) {
    AlphaWeights out;
    const uint32_t w = alpha.width;
    const uint32_t h = alpha.height;  // padded to whole superblocks, like RAD's
    const uint32_t cw = w >> 1;

    out.luma.assign(alpha.pixels.size(), 0);
    out.chroma.assign(static_cast<size_t>(cw) * (alpha.height >> 1), 0);

    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = alpha.row(y);
        const uint8_t* above = y > 0 ? alpha.row(y - 1) : row;
        const uint8_t* below = y + 1 < h ? alpha.row(y + 1) : row;

        for (uint32_t x = 0; x < w; ++x) {
            uint8_t v = row[x];
            if (v == 0) {
                const uint32_t l = x > 0 ? x - 1 : 0;
                const uint32_t r = x + 1 < w ? x + 1 : x;

                if ((above[x] | above[l] | above[r] | row[l] | row[r] | below[x] | below[l]
                     | below[r])
                    != 0) {
                    v = 20;
                }
            }
            out.luma[static_cast<size_t>(y) * w + x] = v;
        }
    }

    for (uint32_t y = 0; y < h >> 1; ++y) {
        const uint8_t* a = out.luma.data() + static_cast<size_t>(2 * y) * w;
        const uint8_t* b = a + w;

        for (uint32_t x = 0; x < cw; ++x) {
            out.chroma[static_cast<size_t>(y) * cw + x] =
                static_cast<uint8_t>((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
        }
    }

    return out;
}

// Transparent pixels carry no information, so each 8x8 block replaces
// them with the average of its visible pixels. A block without any takes the
// average of its neighbours' averages, or `fallback` when they have none either.
void fill_transparent(PaddedPlane& plane, const PaddedPlane& alpha, uint8_t fallback) {
    const bool chroma = plane.width != alpha.width;
    const uint32_t cols = plane.width >> 3;
    const uint32_t rows = plane.height >> 3;
    auto opaque = [&](uint32_t x, uint32_t y) {
        if (!chroma) {
            return alpha.row(y)[x] != 0;
        }
        const uint8_t* a = alpha.row(2 * y) + 2 * x;
        const uint8_t* b = alpha.row(2 * y + 1) + 2 * x;
        return (a[0] | a[1] | b[0] | b[1]) != 0;
    };
    std::vector<int> average(static_cast<size_t>(cols) * rows, -1);

    for (uint32_t by = 0; by < rows; ++by) {
        for (uint32_t bx = 0; bx < cols; ++bx) {
            uint32_t sum = 0;
            uint32_t count = 0;

            for (uint32_t y = 0; y < 8; ++y) {
                for (uint32_t x = 0; x < 8; ++x) {
                    if (opaque(bx * 8 + x, by * 8 + y)) {
                        sum += plane.row(by * 8 + y)[bx * 8 + x];
                        ++count;
                    }
                }
            }

            if (count != 0) {
                average[static_cast<size_t>(by) * cols + bx] =
                    static_cast<int>((sum + (count >> 1)) / count);
            }
        }
    }
    for (uint32_t by = 0; by < rows; ++by) {
        for (uint32_t bx = 0; bx < cols; ++bx) {
            int value = average[static_cast<size_t>(by) * cols + bx];
            const bool empty = value < 0;

            if (empty) {
                uint32_t sum = 0;
                uint32_t count = 0;

                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        const uint32_t nx = bx + static_cast<uint32_t>(dx);
                        const uint32_t ny = by + static_cast<uint32_t>(dy);
                        if (nx >= cols || ny >= rows) {
                            continue;
                        }
                        const int v = average[static_cast<size_t>(ny) * cols + nx];
                        if (v >= 0) {
                            sum += static_cast<uint32_t>(v);
                            ++count;
                        }
                    }
                }
                value = count != 0 ? static_cast<int>((sum + (count >> 1)) / count) : fallback;
            }

            for (uint32_t y = 0; y < 8; ++y) {
                for (uint32_t x = 0; x < 8; ++x) {
                    if (empty || !opaque(bx * 8 + x, by * 8 + y)) {
                        plane.row(by * 8 + y)[bx * 8 + x] = static_cast<uint8_t>(value);
                    }
                }
            }
        }
    }
}

// Once a superblock's vectors are known, pixels without any weight take
// the prediction as their source, so they leave no residual to code. This runs
// after the skip distortion, source transforms and premetrics were taken.
void take_prediction_where_weightless(
    PaddedPlane& y,
    PaddedPlane& cr,
    PaddedPlane& cb,
    PaddedPlane* hdr,
    const AlphaWeights& weights,
    uint32_t sbx,
    uint32_t sby,
    const uint8_t pred[5][1024]) {
    const uint8_t* weight = weights.luma.data() + (static_cast<size_t>(sby) * y.width + sbx) * 32;

    for (uint32_t r = 0; r < 32; ++r) {
        const uint8_t* w = weight + static_cast<size_t>(r) * y.width;

        for (uint32_t c = 0; c < 32; ++c) {
            if (w[c] != 0) {
                continue;
            }
            y.row(sby * 32 + r)[sbx * 32 + c] = pred[0][r * 32 + c];
            if (hdr != nullptr) {
                hdr->row(sby * 32 + r)[sbx * 32 + c] = pred[4][r * 32 + c];
            }
        }
    }

    for (uint32_t r = 0; r < 16; ++r) {
        const uint8_t* a = weight + static_cast<size_t>(2 * r) * y.width;
        const uint8_t* b = a + y.width;

        for (uint32_t c = 0; c < 16; ++c) {
            if ((a[2 * c] | a[2 * c + 1] | b[2 * c] | b[2 * c + 1]) != 0) {
                continue;
            }
            cr.row(sby * 16 + r)[sbx * 16 + c] = pred[1][r * 16 + c];
            cb.row(sby * 16 + r)[sbx * 16 + c] = pred[2][r * 16 + c];
        }
    }
}

// Quadrants whose surroundings are fully transparent are treated like
// ones outside the picture. The window reaches 8 pixels up, left and down, but
// not right: RAD uses the quadrant's own right half there.
uint8_t transparent_quadrants(const PaddedPlane& alpha, uint32_t sbx, uint32_t sby) {
    uint8_t bits = 0;

    for (uint32_t q = 0; q < 4; ++q) {
        const uint32_t qx = sbx * 32 + 16 * (q & 1);
        const uint32_t qy = sby * 32 + 8 * (q & 2);
        const uint32_t x0 = qx >= 8 ? qx - 8 : 0;
        const uint32_t y1 = std::min(qy + 24, alpha.height);
        uint8_t any = 0;

        for (uint32_t y = qy > 8 ? qy - 8 : 0; y < y1; ++y) {
            for (uint32_t x = x0; x < qx + 16; ++x) {
                any |= alpha.row(y)[x];
            }
        }

        if (any == 0) {
            bits |= static_cast<uint8_t>(1u << q);
        }
    }

    return bits;
}

// The distortion of a quadrant, with or without alpha weights. A Hadamard sum
// tells how much texture a block has.
float calc_distortion(const uint8_t* recon, int recon_stride, const DistParams& dp) {
    int mask_top = 0;
    int mask_bottom = 0;

    if (dp.plane == 1 || dp.plane == 2) {
        mask_top = dp.edge_byte & 3;
        mask_bottom = (dp.edge_byte >> 2) & 3;
    } else if (dp.plane == 0 && ((1u << dp.quadrant) & dp.edge_byte)) {
        mask_top = mask_bottom = 3;
    }

    const simd::Differences d = simd::differences_16x16(
        {dp.src_quad, dp.src_stride},
        {recon, recon_stride},
        kB2HalfMasks[mask_top],
        kB2HalfMasks[mask_bottom],
        {dp.weight, dp.src_stride});
    const int sad = dp.weight != nullptr ? (d.sum + 127) / 255 : d.sum;
    const float base = static_cast<float>(sad + d.largest);

    if (sad < 200) {
        return base;
    }
    int texture = 0;

    for (int sub = 0; sub < 4; ++sub) {
        const uint8_t* block = recon + (sub >> 1) * 8 * recon_stride + (sub & 1) * 8;
        texture += std::abs(simd::texture_8x8({block, recon_stride}) - dp.src_premetric[sub]);
    }

    const float factor = (sad <= 1000) ? (static_cast<float>(sad - 200) * 0.00125f) : 1.0f;

    return (factor * 0.0625f * static_cast<float>(texture)) + base;
}

// Exact reconstruction and its distortion. `has_ac` tells which blocks have
// coefficients in `ac`; the first ones of the blocks are taken from `dc`. The result goes
// to dst, which has a pitch of 16.
float reconstruct_quadrant(
    const int16_t ac[4][64],
    const int32_t dc[4],
    const bool (&has_ac)[4],
    uint8_t* dst,
    const DistParams& dp,
    const uint8_t* pred,
    int pred_stride) {
    const auto [a0, a1, a2, a3] = has_ac;
    alignas(16) int16_t spatial[16 * 16];

    for (int b = 0; b < 4; ++b) {
        int16_t* block = spatial + (b >> 1) * 8 * 16 + (b & 1) * 8;

        if (pred == nullptr && !has_ac[b]) {  // replaced below
            for (int y = 0; y < 8; ++y) {
                std::fill_n(block + y * 16, 8, int16_t{0});
            }

            continue;
        }

        alignas(16) int16_t c[64];
        std::copy_n(ac[b], 64, c);
        c[0] = static_cast<int16_t>(8 * dc[b] + 32);
        simd::int_idct(c, block, 16, 63);
    }

    if (pred != nullptr) {
        for (int y = 0; y < 16; ++y) {
            std::copy_n(pred + y * pred_stride, 16, dst + y * 16);
        }

        simd::pack_s16_16x8_add_u8(spatial, 16, dst, 16);
        simd::pack_s16_16x8_add_u8(spatial + 8 * 16, 16, dst + 8 * 16, 16);

        return calc_distortion(dst, 16, dp);
    }

    simd::pack_s16_16x8_to_u8(spatial, 16, dst, 16);
    simd::pack_s16_16x8_to_u8(spatial + 8 * 16, 16, dst + 8 * 16, 16);

    const int16_t d0 = static_cast<int16_t>(std::clamp(dc[0], 0, 2047));
    const int16_t d1 = static_cast<int16_t>(std::clamp(dc[1], 0, 2047));
    const int16_t d2 = static_cast<int16_t>(std::clamp(dc[2], 0, 2047));
    const int16_t d3 = static_cast<int16_t>(std::clamp(dc[3], 0, 2047));
    const int16_t m0 = a0 ? int16_t{0x2000} : d0;
    const int16_t m1 = a1 ? int16_t{0x2000} : d1;
    const int16_t m2 = a2 ? int16_t{0x2000} : d2;
    const int16_t m3 = a3 ? int16_t{0x2000} : d3;
    const DcPair top_dc{m0, m1};
    const DcPair bottom_dc{m2, m3};

    // Only blocks without AC are smoothed.
    const int top = (a0 ? 0 : 1) | (a1 ? 0 : 2);
    const int bottom = (a2 ? 0 : 1) | (a3 ? 0 : 2);

    if (std::popcount(static_cast<unsigned>(top | bottom << 2)) <= 1) {
        smooth_dc(top, top_dc, top_dc, bottom_dc, 256, dst, 16);
        smooth_dc(bottom, top_dc, bottom_dc, bottom_dc, 256, dst + 8 * 16, 16);

        return calc_distortion(dst, 16, dp);
    }

    // Smoothed, or not if that is closer.
    alignas(16) uint8_t plain[16 * 16];
    std::copy_n(dst, 16 * 16, plain);
    smooth_dc(top, top_dc, top_dc, bottom_dc, 0, plain, 16);
    smooth_dc(bottom, top_dc, bottom_dc, bottom_dc, 0, plain + 8 * 16, 16);
    smooth_dc(top, top_dc, top_dc, bottom_dc, 256, dst, 16);
    smooth_dc(bottom, top_dc, bottom_dc, bottom_dc, 256, dst + 8 * 16, 16);

    const float d_dst = calc_distortion(dst, 16, dp);
    const float d_plain = calc_distortion(plain, 16, dp);
    if (d_dst > d_plain) {
        std::copy_n(plain, 16 * 16, dst);

        return d_plain;
    }

    return d_dst;
}

}  // namespace bink2::encoder_detail
