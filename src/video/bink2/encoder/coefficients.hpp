#pragma once

// Shared Bink 2 encoder helpers for plane quantization, coefficient selection, AC
// energy and per-plane candidate work.

#include "video/bink2/encoder/transform.hpp"

#include <array>
#include <cstdint>

namespace bink2::encoder_detail {

// ---------------------------------------------------------------------------
// Plane quantization and the choice of coefficients
// ---------------------------------------------------------------------------
// The quantised coefficients of the four blocks of a quadrant, in zigzag order.
struct QuantQuad {
    alignas(16) int32_t level[64][4];
    alignas(16) int32_t kcode[64][4];
    uint64_t mask[4]{};  // of 1..63, those that aren't 0
};

struct OutQuad {
    uint64_t masks[4]{};
    int32_t bits[4]{};
    uint32_t flags{0};  // bits 0..3: which blocks are coded; 16..19: with the second table
};

inline constexpr double kInf = 1.0e300;

// RAD's search for the quantiser of a superblock: from the best value so far,
// 8 steps down or up, then 4, 2 and 1.
class QSearch {
public:
    // A search without neighbours tries only the start value.
    QSearch(int start, double lambda, bool start_only = false) noexcept
        : q_(start)
        , start_only_(start_only)
        , lambda_(lambda) {
    }

    [[nodiscard]] int q() const noexcept {
        return q_;
    }

    // Takes the cost of q() and moves to the next value; false when the search is over.
    [[nodiscard]] bool next(double cost) noexcept {
        tried_[static_cast<size_t>(q_)] = true;
        costs_[static_cast<size_t>(q_)] = cost;

        if (start_only_) {
            return false;
        }

        int best = -1;
        double best_cost = kInf;
        for (int i = 0; i < kCount; ++i) {
            if (tried_[static_cast<size_t>(i)] && best_cost > costs_[static_cast<size_t>(i)]) {
                best = i;
                best_cost = costs_[static_cast<size_t>(i)];
            }
        }

        if (best < 0) {
            return false;
        }

        for (;; step_ /= 2) {
            if (move_to(best - step_) || move_to(best + step_)) {
                return true;
            }
            if (step_ == 1) {
                return lambda_ > 16384.0 && move_to(0);
            }
        }
    }

private:
    static constexpr int kCount = 37;

    [[nodiscard]] bool move_to(int q) noexcept {
        if (q < 0 || q >= kCount || tried_[static_cast<size_t>(q)]) {
            return false;
        }
        q_ = q;

        return true;
    }

    int q_;
    int step_{8};
    bool start_only_;
    double lambda_;
    std::array<bool, kCount> tried_{};
    std::array<double, kCount> costs_{};
};

void quantize_quadrant(
    const BlockDct& dct,
    int q,
    const std::array<float, 64>& weight,
    QuantQuad& out);

// The transforms of the quadrants of a superblock; chroma has just one.
struct PlaneDct {
    int quads{0};
    const BlockDct* q{nullptr};
};

struct QuadrantResult {
    int bits{0};
    float distortion{0.0f};
    double cost_delta{0.0};
    OutQuad out{};
};

// What choose_coefficients gets for a quadrant.
struct QuadrantInput {
    const QuantQuad& quantised;
    const BlockDct& dct;
    const std::array<float, 64>& weight;
    const std::array<std::array<uint16_t, 64>, 4>& scale;
    int q;
    bool is_chroma;
    bool is_edge;
    double plane_x;
    double dist_scale;
    int x;
    int y;  // in pixels
    int vis_w;
    int vis_h;
    const int32_t* dc;
    const DistParams& dist_params;
    const uint8_t* pred;
    int pred_stride;
};

// Selects the coefficients of a quadrant with either of the two tables of run lengths, and
// puts the pixels that they give into pixels[0] and pixels[1].
void choose_coefficients(
    const QuadrantInput& in,
    QuadrantResult (&results)[2],
    uint8_t* const (&pixels)[2],
    int stride);

// Sum of squares, drives the adaptive quantizer.
float compute_activity(const PlaneDct pdct[5], bool alpha_active, bool hdr_active);

// Sum of magnitudes, orders the inter/intra candidates.
float compute_activity_abs(const PlaneDct pdct[5], bool alpha_active, bool hdr_active);

// ---------------------------------------------------------------------------
// Per-plane candidate work
// ---------------------------------------------------------------------------
struct PlaneCand {
    int plane{0};
    int quads{4};
    int stride{0};
    int vis_w{0};
    int vis_h{0};
    int sb_x{0};
    int sb_y{0};
    bool chroma{false};
    bool luma_like{false};
    uint8_t edge_byte{0};
    double lambda{0.0};
    double plane_x{0.0};
    double dist_scale{0.0};
    DcResult dc;
    BitVec control_bits;
    BitVec header_bits;  // control + dc bits
    OutQuad out[4]{};
    OutQuad out_mode[2][4]{};
    int quad_bits[2][4]{};
    float quad_dist[2][4]{};
    int chosen_mode{0};
    int ac_bits{0};
    int plane_bits{0};
    float plane_dist{0.0f};
    int32_t raw_metric{0};
    uint32_t target_ctrl{0};
    int32_t premetric[4][4]{};
};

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
    uint8_t* mode_bufs[2]);

void write_plane_ac(
    BitVec& bw,
    const PlaneCand& pc,
    const PlaneDct& pdct,
    int q,
    const std::array<float, 64>* weight_override = nullptr);

}  // namespace bink2::encoder_detail
