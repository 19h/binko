#pragma once

// Shared Bink 2 encoder helpers for the transform, DC prediction and coding, control
// mask entropy, alpha weighting and distortion measurement.

#include "bink2/core/types.hpp"
#include "bink2/encoder/encoder.hpp"
#include "video/encoder_plane.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace bink2::encoder_detail {

// ---------------------------------------------------------------------------
// LSB-first bit vector (0/1 per element); RAD's bitstreams are LSB-first.
// ---------------------------------------------------------------------------
struct BitVec {
    std::vector<uint8_t> bits;

    void clear() {
        bits.clear();
    }

    [[nodiscard]] uint64_t size() const noexcept {
        return bits.size();
    }

    void put(uint32_t v, int n) {
        for (int i = 0; i < n; ++i) {
            bits.push_back(static_cast<uint8_t>((v >> i) & 1u));
        }
    }

    void put_bit(bool b) {
        bits.push_back(static_cast<uint8_t>(b ? 1u : 0u));
    }

    void append(const BitVec& o) {
        bits.insert(bits.end(), o.bits.begin(), o.bits.end());
    }

    void append(const std::vector<uint8_t>& b) {
        bits.insert(bits.end(), b.begin(), b.end());
    }

    void align32() {
        while ((bits.size() & 31u) != 0) {
            bits.push_back(0);
        }
    }
};

// ---------------------------------------------------------------------------
// Forward transform (float, in RAD's exact order of operations)
// ---------------------------------------------------------------------------
struct BlockDct {
    // [pos][lane] where pos = v*8 + u, lane 0..3 = TL,TR,BL,BR blocks.
    std::array<std::array<float, 4>, 64> c;
};

void forward_dct_quadrant(const uint8_t* src, int stride, BlockDct& out);

void forward_dct_quadrant_resid(
    const uint8_t* src,
    int src_stride,
    const uint8_t* pred,
    int pred_stride,
    BlockDct& out);

// ---------------------------------------------------------------------------
// DC prediction, quantization and the choice of codes.
// ---------------------------------------------------------------------------
struct DcResult {
    std::array<int32_t, 16> dc{};
    BitVec bits;  // presence bit + symbols
    int nblocks{16};
    bool present{true};
};

DcResult encode_dc_block(
    const float* dc_in,
    int quads,
    const int nb[9],
    const std::array<uint8_t, 16>& table,
    int q,
    double dist_scale,
    uint8_t edge_byte,
    bool inter = false);

// ---------------------------------------------------------------------------
// Control mask entropy
// ---------------------------------------------------------------------------
void write_4ctrl(BitVec& bw, uint32_t prev_ctrl, uint32_t target, bool bink25 = true);

void write_1ctrl(BitVec& bw, uint32_t prev_ctrl, uint32_t target);

// ---------------------------------------------------------------------------
// Alpha weighting
// ---------------------------------------------------------------------------
// Distortion weights derived from alpha. A transparent pixel touching a
// visible one keeps a small weight so that filtered edges stay clean.
struct AlphaWeights {
    std::vector<uint8_t> luma;    // same layout as the padded luma plane
    std::vector<uint8_t> chroma;  // same layout as the padded chroma planes

    [[nodiscard]] bool active() const noexcept {
        return !luma.empty();
    }

    // Weights for one 16x16 quadrant, or null when the plane is unweighted.
    [[nodiscard]] const uint8_t* quadrant(int plane, uint32_t sbx, uint32_t sby, int qi, int stride)
        const {
        if (!active() || plane == 3) {
            return nullptr;
        }

        const bool is_chroma = plane == 1 || plane == 2;
        const size_t size = is_chroma ? 16u : 32u;

        return (is_chroma ? chroma : luma).data() + sbx * size
            + sby * size * static_cast<size_t>(stride) + static_cast<size_t>(16 * (qi & 1))
            + static_cast<size_t>(16 * (qi >> 1)) * stride;
    }
};

AlphaWeights make_alpha_weights(const PaddedPlane& alpha);

void fill_transparent(PaddedPlane& plane, const PaddedPlane& alpha, uint8_t fallback);

void take_prediction_where_weightless(
    PaddedPlane& y,
    PaddedPlane& cr,
    PaddedPlane& cb,
    PaddedPlane* hdr,
    const AlphaWeights& weights,
    uint32_t sbx,
    uint32_t sby,
    const uint8_t pred[5][1024]);

uint8_t transparent_quadrants(const PaddedPlane& alpha, uint32_t sbx, uint32_t sby);

struct DistParams {
    int plane{0};
    int quadrant{0};
    uint8_t edge_byte{0};
    int src_stride{0};
    const uint8_t* src_quad{nullptr};
    const int32_t* src_premetric{nullptr};  // [4]
    const uint8_t* weight{nullptr};         // alpha weights at src_stride, or null
};

float calc_distortion(const uint8_t* recon, int recon_stride, const DistParams& dp);

// The pixels of a quadrant and how much they differ from the source.
struct Reconstruction {
    float distortion{0.0f};
    alignas(16) uint8_t pixels[16 * 16];
};

float reconstruct_quadrant(
    const int16_t ac[4][64],
    const int32_t dc[4],
    const bool (&has_ac)[4],
    uint8_t* dst,
    const DistParams& dp,
    const uint8_t* pred,
    int pred_stride);

}  // namespace bink2::encoder_detail
