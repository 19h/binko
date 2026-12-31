#include "video/bink2/encoder/motion.hpp"

#include "video/bink2/decoder_simd.hpp"
#include "video/bink2/encoder_simd.hpp"
#include "video/bink2/encoder_tables.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace bink2::encoder_detail {

using namespace detail;

namespace {

[[nodiscard]] int32_t clamp_abs_mv_enc(int32_t v, int32_t lim2, bool new_clamp) noexcept {
    const bool odd = (v & 1) != 0;
    const int32_t lo = new_clamp ? (odd ? 5 : 0) : (odd ? 4 : 0);
    const int32_t hi = lim2 - (new_clamp ? (odd ? 37 : 32) : (odd ? 42 : 32));

    return std::clamp(v, lo, hi);
}

}  // namespace

void prepare_mvs_enc(
    const SBMV4& rel,
    uint32_t sb_x_px,
    uint32_t sb_y_px,
    uint32_t ya_w,
    uint32_t ya_h,
    int32_t abs_mv[4][2]) noexcept {
    for (int q = 0; q < 4; ++q) {
        const int32_t base_x = static_cast<int32_t>(2u * sb_x_px + 32u * (q & 1));
        const int32_t base_y = static_cast<int32_t>(2u * sb_y_px + 32u * (q >> 1));

        abs_mv[q][0] =
            clamp_abs_mv_enc(base_x + rel.q[q][0], static_cast<int32_t>(2u * ya_w), true);
        abs_mv[q][1] =
            clamp_abs_mv_enc(base_y + rel.q[q][1], static_cast<int32_t>(2u * ya_h), true);
    }
}

namespace {

void apply_mv_prediction_enc(
    SBMV4& cur,
    const SBMV4* left,
    const SBMV4* up,
    const SBMV4* up_left,
    bool is_slice_top,
    bool is_x0,
    bool single_mv,
    const int32_t deltas[2][4]) noexcept {
    for (int c = 0; c < 2; ++c) {
        if (single_mv) {
            int32_t pred = 0;

            if (is_slice_top) {
                pred = is_x0 ? 0 : median3(left->q[3][c], left->q[1][c], left->q[0][c]);
            } else if (is_x0) {
                pred = median3(up->q[3][c], up->q[2][c], up->q[0][c]);
            } else {
                pred = median3(up_left->q[3][c], up->q[2][c], left->q[1][c]);
            }

            const int32_t v = pred + deltas[c][0];
            for (int q = 0; q < 4; ++q) {
                cur.q[q][c] = v;
            }
        } else {
            const int32_t d0 = deltas[c][0];
            const int32_t d1 = deltas[c][1];
            const int32_t d2 = deltas[c][2];
            const int32_t d3 = deltas[c][3];
            int32_t q0;
            int32_t q1;
            int32_t q2;
            int32_t q3;

            if (is_slice_top && is_x0) {
                q0 = d0;
                q1 = q0 + d1;
                q2 = q0 + d2;
                q3 = median3(q0, q1, q2) + d3;
            } else if (is_slice_top && !is_x0) {
                q0 = median3(left->q[1][c], left->q[0][c], left->q[3][c]) + d0;
                q2 = median3(left->q[1][c], q0, left->q[3][c]) + d2;
                q1 = median3(q0, q2, left->q[1][c]) + d1;
                q3 = median3(q0, q1, q2) + d3;
            } else if (!is_slice_top && is_x0) {
                q0 = median3(up->q[2][c], up->q[0][c], up->q[3][c]) + d0;
                q1 = median3(up->q[2][c], q0, up->q[3][c]) + d1;
                q2 = median3(q0, q1, up->q[2][c]) + d2;
                q3 = median3(q0, q1, q2) + d3;
            } else {
                q0 = median3(up->q[2][c], left->q[1][c], up_left->q[3][c]) + d0;
                q1 = median3(up->q[2][c], q0, up->q[3][c]) + d1;
                q2 = median3(left->q[1][c], q0, left->q[3][c]) + d2;
                q3 = median3(q0, q1, q2) + d3;
            }

            cur.q[0][c] = q0;
            cur.q[1][c] = q1;
            cur.q[2][c] = q2;
            cur.q[3][c] = q3;
        }
    }
}

}  // namespace

void predict_mvs_enc(
    SBMV4& cur,
    const SBMV4* left,
    const SBMV4* up,
    const SBMV4* up_left,
    bool is_slice_top,
    bool is_x0) noexcept {
    static constexpr int32_t kZero[2][4]{};

    apply_mv_prediction_enc(cur, left, up, up_left, is_slice_top, is_x0, false, kZero);
}

void encode_mv_values(
    BitVec& bw,
    const SBMV4& desired,
    const SBMV4* left,
    const SBMV4* up,
    const SBMV4* up_left,
    bool is_slice_top,
    bool is_x0,
    bool& single_out) {
    bool all_equal = true;

    for (int q = 1; q < 4; ++q) {
        for (int c = 0; c < 2; ++c) {
            if (desired.q[q][c] != desired.q[0][c]) {
                all_equal = false;
            }
        }
    }

    int32_t deltas[2][4]{};
    if (all_equal) {
        int32_t zero[2][4]{};

        // Single predictor = apply single formula with zero deltas.
        SBMV4 tmp{};
        apply_mv_prediction_enc(tmp, left, up, up_left, is_slice_top, is_x0, true, zero);

        for (int c = 0; c < 2; ++c) {
            deltas[c][0] = desired.q[0][c] - tmp.q[0][c];
        }
    } else {
        // Recover deltas in the exact dependency order used by the decoder.
        SBMV4 base{};
        apply_mv_prediction_enc(base, left, up, up_left, is_slice_top, is_x0, true, deltas);

        for (int c = 0; c < 2; ++c) {
            const int32_t q0 = desired.q[0][c];
            const int32_t q1 = desired.q[1][c];
            const int32_t q2 = desired.q[2][c];
            const int32_t q3 = desired.q[3][c];

            if (is_slice_top && is_x0) {
                deltas[c][0] = q0;
                deltas[c][1] = q1 - q0;
                deltas[c][2] = q2 - q0;
                deltas[c][3] = q3 - median3(q0, q1, q2);
            } else if (is_slice_top && !is_x0) {
                const int32_t p0 = median3(left->q[1][c], left->q[0][c], left->q[3][c]);
                deltas[c][0] = q0 - p0;
                const int32_t p2 = median3(left->q[1][c], q0, left->q[3][c]);
                deltas[c][2] = q2 - p2;
                const int32_t p1 = median3(q0, q2, left->q[1][c]);
                deltas[c][1] = q1 - p1;
                deltas[c][3] = q3 - median3(q0, q1, q2);
            } else if (!is_slice_top && is_x0) {
                const int32_t p0 = median3(up->q[2][c], up->q[0][c], up->q[3][c]);
                deltas[c][0] = q0 - p0;
                const int32_t p1 = median3(up->q[2][c], q0, up->q[3][c]);
                deltas[c][1] = q1 - p1;
                const int32_t p2 = median3(q0, q1, up->q[2][c]);
                deltas[c][2] = q2 - p2;
                deltas[c][3] = q3 - median3(q0, q1, q2);
            } else {
                const int32_t p0 = median3(up->q[2][c], left->q[1][c], up_left->q[3][c]);
                deltas[c][0] = q0 - p0;
                const int32_t p1 = median3(up->q[2][c], q0, up->q[3][c]);
                deltas[c][1] = q1 - p1;
                const int32_t p2 = median3(left->q[1][c], q0, left->q[3][c]);
                deltas[c][2] = q2 - p2;
                deltas[c][3] = q3 - median3(q0, q1, q2);
            }
        }
    }

    single_out = all_equal;
    bw.put_bit(all_equal);
    const int count = all_equal ? 1 : 4;
    auto write_delta = [&](int32_t v) {
        const uint32_t u =
            (v >= 0) ? static_cast<uint32_t>(2 * v) : static_cast<uint32_t>(-2 * v - 1);

        if (u < 0xFFFFu) {
            int k = 0;
            if (u > 0) {
                k = 31 - std::countl_zero(u + 1u);  // floor(log2(u+1))
            }

            for (int i = 0; i < k; ++i) {
                bw.put_bit(false);
            }
            bw.put_bit(true);

            if (k > 0) {
                bw.put(u - ((1u << k) - 1u), k);
            }
        } else {
            for (int i = 0; i < 16; ++i) {
                bw.put_bit(false);
            }
            bw.put(u - 0xFFFFu, 16);
        }
    };

    for (int c = 0; c < 2; ++c) {
        for (int i = 0; i < count; ++i) {
            write_delta(deltas[c][i]);
        }
    }
}

// Motion-compensated prediction of one 32x32 (luma-like) or 16x16 (chroma) SB
// from `prev`, written into `out` with stride 32 / 16.
void mocomp_pred_sb(
    const PaddedPlane& prev,
    bool chroma,
    const int32_t abs_mv[4][2],
    uint8_t* out,
    int out_stride) noexcept {
    if (!chroma) {
        for (int qi = 0; qi < 4; ++qi) {
            const int ox = (qi & 1) * 16;
            const int oy = (qi >> 1) * 16;
            const int32_t ax = abs_mv[qi][0];
            const int32_t ay = abs_mv[qi][1];
            const int px = ax >> 1;
            const int py = ay >> 1;
            const uint8_t* src = prev.pixels.data()
                + static_cast<size_t>(std::min(py, static_cast<int>(prev.height) - 1)) * prev.width
                + std::min(px, static_cast<int>(prev.width) - 1);

            simd::muratori_16x16(
                src,
                prev.width,
                out + oy * out_stride + ox,
                out_stride,
                ax & 1,
                ay & 1);
        }
    } else {
        for (int qi = 0; qi < 4; ++qi) {
            const int ox = (qi & 1) * 8;
            const int oy = (qi >> 1) * 8;
            const int32_t ax = abs_mv[qi][0];
            const int32_t ay = abs_mv[qi][1];
            const int px = ax >> 2;
            const int py = ay >> 2;
            const uint8_t* src = prev.pixels.data()
                + static_cast<size_t>(std::min(py, static_cast<int>(prev.height) - 4)) * prev.width
                + std::min(px, static_cast<int>(prev.width) - 4);

            simd::bilinear_8x8(
                src,
                prev.width,
                out + oy * out_stride + ox,
                out_stride,
                ax & 3,
                ay & 3);
        }
    }
}

void copy_skip_sb(
    const PaddedPlane& prev,
    bool chroma,
    uint32_t sbx,
    uint32_t sby,
    uint8_t* out) noexcept {
    const uint32_t n = chroma ? 16u : 32u;

    for (uint32_t y = 0; y < n; ++y) {
        std::copy_n(
            prev.pixels.data() + static_cast<size_t>(sby * n + y) * prev.width + sbx * n,
            n,
            out + static_cast<size_t>(y) * n);
    }
}

namespace {

// One search: a 16x16 quadrant or the whole superblock sharing one vector.
// Costs are doubles in distortion units and ties keep the earlier candidate, so
// both the arithmetic and the candidate order are part of the bitstream contract.
class MotionSearch {
public:
    MotionSearch(
        const MotionPlanes& planes,
        int x,
        int y,
        bool whole,
        double inv_lambda,
        double scale)
        : planes_(planes)
        , x_(x)
        , y_(y)
        , inv_lambda_(inv_lambda)
        , scale_(scale) {
        // A whole superblock at the bottom edge matches its top half only;
        // blocks entirely below the picture cost nothing but their vector.
        static constexpr int kDims[4][2] = {{16, 16}, {32, 32}, {32, 16}, {16, 16}};
        int kind = whole ? 1 : 0;
        if (2 * y >= 2 * planes.height) {
            kind = 3;
        } else if (whole && 2 * y + 32 >= 2 * planes.height) {
            kind = 2;
        }
        block_w_ = kDims[kind][0];
        block_h_ = kDims[kind][1];
        free_ = kind == 3;

        if (planes.luma_weight != nullptr && !free_) {
            transparent_ = true;

            for (int by = 0; by < block_h_ && transparent_; ++by) {
                for (int bx = 0; bx < block_w_; ++bx) {
                    if (planes.luma_weight[static_cast<size_t>(y + by) * planes.width + x + bx]
                        != 0) {
                        transparent_ = false;
                        break;
                    }
                }
            }
        }
    }

    struct Mv {
        int x{0};
        int y{0};
    };

    // Adds the winning cost to `total`; false when no vector was usable.
    bool run(Mv pred, std::span<const Mv> neighbors, const Mv extras[3], Mv& out, double& total) {
        static constexpr Mv kDiamond[6] = {{1, 0}, {0, -1}, {-1, 0}, {0, 1}, {1, 0}, {0, -1}};
        static constexpr Mv kHexagon[8] =
            {{2, 0}, {1, -2}, {-1, -2}, {-2, 0}, {-1, 2}, {1, 2}, {2, 0}, {1, -2}};
        static constexpr Mv kRing[16] = {
            {4, 0},
            {4, 1},
            {4, 2},
            {2, 3},
            {0, 4},
            {-2, 3},
            {-4, 2},
            {-4, 1},
            {-4, 0},
            {-4, -1},
            {-4, -2},
            {-2, -3},
            {0, -4},
            {2, -3},
            {4, -2},
            {4, -1}};
        static constexpr Mv kGrid[24] = {{-2, -2}, {-1, -2}, {0, -2}, {1, -2}, {2, -2}, {-2, -1},
                                         {-1, -1}, {0, -1},  {1, -1}, {2, -1}, {-2, 0}, {-1, 0},
                                         {1, 0},   {2, 0},   {-2, 1}, {-1, 1}, {0, 1},  {1, 1},
                                         {2, 1},   {-2, 2},  {-1, 2}, {0, 2},  {1, 2},  {2, 2}};

        pred_ = pred;
        reset();

        // A fully transparent block keeps the predicted vector if it costs nothing.
        if (transparent_) {
            satd_ = true;
            if (consider(pred) && static_cast<double>(best_bits_) * inv_lambda_ >= best_cost_) {
                out = best_;
                total = best_cost_ + total;
                return true;
            }
            reset();
        }

        // Whole-pel stage on plain absolute differences.
        satd_ = false;
        auto clamp_even = [](int v, int lo, int hi) {
            return v <= lo ? (lo >= hi ? hi : lo) : (v >= hi ? hi : v);
        };
        const Mv even{pred.x & ~1, pred.y & ~1};
        best_ = {
            clamp_even(even.x, -2 * x_, 2 * planes_.width - 2 * block_w_ - 2 * x_),
            clamp_even(even.y, -2 * y_, 2 * planes_.height - 2 * block_h_ - 2 * y_)};

        consider(best_);
        if (best_bits_ >= 0 && best_.x == even.x && best_.y == even.y) {
            best_cost_ -= static_cast<double>(best_bits_ - 2) * inv_lambda_;
        }

        consider({0, 0});
        for (const Mv& n : neighbors) {
            consider({n.x & ~1, n.y & ~1});
        }
        if (best_cost_ <= static_cast<double>(block_w_ * block_h_) * 3.0) {
            descend(kDiamond, 2, 3);
        } else {
            Mv center = best_;
            for (int step = 2; step != 130; step += 4) {
                probe(center, step, {kDiamond, 4});
            }
            center = best_;

            probe(center, 2, kGrid);
            center = best_;

            for (int step = 2; step != 34; step += 2) {
                probe(center, step, kRing);
            }
            center = best_;

            int dir = probe(center, 2, {kHexagon, 6});
            int hit = dir;

            for (int k = 1; k < 8 && hit >= 0; ++k) {
                center = best_;
                hit = probe(center, 2, {kHexagon + (dir + 5) % 6, 3});
                dir = (hit + 5 + dir) % 6;
            }

            descend(kDiamond, 2, 8);
        }

        // Half-pel stage on the Hadamard metric, from every known vector.
        satd_ = true;
        const Mv whole_pel = best_;
        reset();
        consider(whole_pel);
        consider(pred);

        for (const Mv& n : neighbors) {
            consider(n);
        }
        for (int i = 0; i < 3; ++i) {
            consider(extras[i]);
        }

        descend(kDiamond, 1, 8);

        out = best_;
        total = best_cost_ + total;
        return best_bits_ >= 0;
    }

private:
    void reset() {
        best_cost_ = std::bit_cast<double>(0x7E37E43C8800759CULL);
        best_bits_ = -1;
    }

    [[nodiscard]] static bool in_range(int pos, int limit, int block) {
        return (pos & 1) ? (pos >= 4 && pos <= limit - 2 * block - 6)
                         : (pos >= 0 && pos <= limit - 2 * block);
    }

    [[nodiscard]] static int vector_bits(int d) {
        const uint32_t v = (static_cast<uint32_t>(2 * d) ^ static_cast<uint32_t>(d >> 31)) + 1u;
        return 31 - std::countl_zero(v);
    }

    // An eighth of the Hadamard sums, or the absolute difference.
    [[nodiscard]] float luma_cost(int plane, int ax, int ay) const {
        if (free_) {
            return 0.0f;
        }
        const PaddedPlane& prev = *planes_.prev[plane];
        const PaddedPlane& src = *planes_.src[plane];
        const ptrdiff_t src_pitch = src.width;
        float hadamard = 0.0f;
        int32_t sad = 0;

        for (int by = 0; by < block_h_; by += 16) {
            for (int bx = 0; bx < block_w_; bx += 16) {
                simd::Pixels ref{
                    prev.pixels.data() + static_cast<size_t>((ay >> 1) + by) * prev.width
                        + (ax >> 1) + bx,
                    prev.width};
                alignas(16) uint8_t half[16 * 16];

                if ((ax | ay) & 1) {
                    simd::muratori_16x16(ref.data, ref.pitch, half, 16, ax & 1, ay & 1);
                    ref = {half, 16};
                }

                const ptrdiff_t at = (y_ + by) * src_pitch + x_ + bx;
                const simd::Pixels cur{src.pixels.data() + at, src_pitch};
                const simd::Pixels weight{
                    plane == 3 || planes_.luma_weight == nullptr ? nullptr
                                                                 : planes_.luma_weight + at,
                    src_pitch};

                if (satd_) {
                    hadamard += static_cast<float>(simd::hadamard_16x16(ref, cur, weight)) * 0.125f;
                } else {
                    sad += simd::sad<16>(ref, cur, weight);
                }
            }
        }

        return satd_ ? hadamard : static_cast<float>(sad);
    }

    [[nodiscard]] float chroma_cost(int plane, int ax, int ay) const {
        if (free_) {
            return 0.0f;
        }
        const PaddedPlane& prev = *planes_.prev[plane];
        const PaddedPlane& src = *planes_.src[plane];
        const ptrdiff_t src_pitch = src.width;
        int32_t sad = 0;

        for (int by = 0; by < block_h_ / 2; by += 8) {
            for (int bx = 0; bx < block_w_ / 2; bx += 8) {
                alignas(16) uint8_t pred[8 * 8];

                simd::bilinear_8x8(
                    prev.pixels.data() + static_cast<size_t>((ay >> 2) + by) * prev.width
                        + (ax >> 2) + bx,
                    prev.width,
                    pred,
                    8,
                    ax & 3,
                    ay & 3);

                const ptrdiff_t at = (y_ / 2 + by) * src_pitch + x_ / 2 + bx;
                sad += simd::sad<8>(
                    {pred, 8},
                    {src.pixels.data() + at, src_pitch},
                    {planes_.chroma_weight == nullptr ? nullptr : planes_.chroma_weight + at,
                     src_pitch});
            }
        }

        return static_cast<float>(sad);
    }

    // Only colour carries the edge weight; alpha and HDR add unscaled.
    bool consider(Mv mv) {
        const int ax = 2 * x_ + mv.x;
        const int ay = 2 * y_ + mv.y;

        if (!in_range(ax, 2 * planes_.width, block_w_)
            || !in_range(ay, 2 * planes_.height, block_h_)) {
            return false;
        }
        const int bits = 2 * (vector_bits(mv.x - pred_.x) + vector_bits(mv.y - pred_.y)) + 2;
        double cost = static_cast<double>(bits) * inv_lambda_;

        if (cost >= best_cost_) {
            return false;
        }
        cost = static_cast<double>(luma_cost(0, ax, ay)) * scale_ + cost;
        if (cost >= best_cost_) {
            return false;
        }

        for (int plane = 3; plane <= 4; ++plane) {
            if (planes_.src[plane] == nullptr) {
                continue;
            }
            cost = static_cast<double>(luma_cost(plane, ax, ay)) + cost;
            if (cost >= best_cost_) {
                return false;
            }
        }

        for (int plane = 1; plane <= 2; ++plane) {
            const float d = chroma_cost(plane, ax, ay);
            cost = static_cast<double>(d + d) * scale_ + cost;
            if (cost >= best_cost_) {
                return false;
            }
        }

        best_cost_ = cost;
        best_bits_ = bits;
        best_ = mv;
        return true;
    }

    // Tries every offset around a fixed centre; index of the last win.
    int probe(Mv center, int step, std::span<const Mv> offsets) {
        int last = -1;

        for (size_t i = 0; i < offsets.size(); ++i) {
            if (consider({center.x + offsets[i].x * step, center.y + offsets[i].y * step})) {
                last = static_cast<int>(i);
            }
        }

        return last;
    }

    void descend(const Mv (&diamond)[6], int step, int rounds) {
        int hit = probe(best_, step, {diamond, 4});
        int dir = hit;

        for (int k = 1; k < rounds && hit >= 0; ++k) {
            hit = probe(best_, step, {diamond + ((dir + 3) & 3), 3});
            dir += hit + 3;
        }
    }

    const MotionPlanes& planes_;
    int x_;
    int y_;
    double inv_lambda_;
    double scale_;
    int block_w_{16};
    int block_h_{16};
    bool free_{false};
    bool transparent_{false};
    bool satd_{false};
    Mv pred_{};
    Mv best_{};
    double best_cost_{0.0};
    int best_bits_{-1};
};

}  // namespace

// Four quadrant searches, then one shared vector if that is cheaper.
MotionResult search_motion_sb(
    const MotionPlanes& planes,
    uint32_t sbx,
    uint32_t sby,
    double lambda_sb,
    uint8_t edge_byte,
    const SBMV4* mv_left,
    const SBMV4* mv_up,
    const SBMV4* mv_ul) {
    using Mv = MotionSearch::Mv;
    MotionResult res;
    const double inv_lambda = 1.0 / lambda_sb;
    Mv found[4]{};
    Mv pred[4]{};
    Mv extras[4][3]{};
    auto from = [](const SBMV4* mv, int q) {
        return mv ? Mv{mv->q[q][0], mv->q[q][1]} : Mv{};
    };
    // Three candidate vectors per quadrant; the predictor is their median.
    auto candidates = [&](int q, Mv out[3]) {
        const bool left = sbx != 0;

        if (q == 3) {
            out[0] = found[0];
            out[1] = found[1];
            out[2] = found[2];
            return;
        }
        if (q != 0) {
            out[0] = found[0];
        }
        if (!mv_up) {
            if (!left) {
                out[0] = out[1] = out[2] = q != 0 ? found[0] : Mv{};
                return;
            }
            if (q == 1) {
                out[1] = found[2];
                out[2] = from(mv_left, 1);
                return;
            }
            if (q == 0) {
                out[0] = from(mv_left, 0);
            }
            out[1] = from(mv_left, 1);
            out[2] = from(mv_left, 3);
        } else if (left) {
            if (q == 0) {
                out[0] = from(mv_left, 1);
                out[1] = from(mv_up, 2);
                out[2] = from(mv_ul, 3);
            } else if (q == 1) {
                out[1] = from(mv_up, 3);
                out[2] = from(mv_up, 2);
            } else {
                out[1] = from(mv_left, 1);
                out[2] = from(mv_left, 3);
            }
        } else {
            if (q == 2) {
                out[1] = found[1];
                out[2] = from(mv_up, 2);
                return;
            }
            if (q == 0) {
                out[0] = from(mv_up, 0);
            }
            out[1] = from(mv_up, 2);
            out[2] = from(mv_up, 3);
        }
    };
    const bool raster = mv_up != nullptr || sbx == 0;
    const int order[4] = {0, raster ? 1 : 2, raster ? 2 : 1, 3};
    double total = inv_lambda;

    for (int i = 0; i < 4; ++i) {
        const int q = order[i];
        candidates(q, extras[q]);
        const Mv(&c)[3] = extras[q];
        pred[q] = {median3(c[0].x, c[1].x, c[2].x), median3(c[0].y, c[1].y, c[2].y)};

        // The edge mask is tested by search position, not by quadrant.
        const double scale = (edge_byte == 15 || (edge_byte >> i) & 1) ? kB2EdgeWeight : 1.0;
        MotionSearch search(
            planes,
            static_cast<int>(sbx * 32u) + 16 * (q & 1),
            static_cast<int>(sby * 32u) + 8 * (q & 2),
            false,
            inv_lambda,
            scale);

        if (!search.run(pred[q], {}, extras[q], found[q], total)) {
            return res;
        }
    }

    MotionSearch search(
        planes,
        static_cast<int>(sbx * 32u),
        static_cast<int>(sby * 32u),
        true,
        inv_lambda,
        edge_byte == 15 ? kB2EdgeWeight : 1.0);
    Mv shared{};
    double shared_total = inv_lambda;

    if (search.run(pred[0], found, extras[0], shared, shared_total) && total > shared_total) {
        for (Mv& mv : found) {
            mv = shared;
        }
    }

    for (int q = 0; q < 4; ++q) {
        res.rel.q[q][0] = found[q].x;
        res.rel.q[q][1] = found[q].y;
    }

    res.ok = true;

    return res;
}

}  // namespace bink2::encoder_detail
