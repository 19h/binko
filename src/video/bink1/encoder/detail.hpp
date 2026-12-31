#pragma once

#include "bink2/core/bit_writer.hpp"
#include "bink2/encoder/encoder.hpp"
#include "video/encoder_plane.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace bink2::bink1_encoder_detail {

using encoder_detail::PaddedPlane;

[[nodiscard]] inline uint32_t bit_width_u32(uint32_t v) noexcept {
    return static_cast<uint32_t>(std::bit_width(v));
}

struct Huff4Encoder {
    uint8_t tree_idx{0};
    uint8_t order[16]{};        // slot -> symbol
    uint8_t symbol_code[16]{};  // symbol -> code bits
    uint8_t symbol_len[16]{};   // symbol -> code length

    bool merge_mode{false};
    uint8_t direct_count{0};
    uint8_t depth{0};
    uint8_t bits[64]{};
    uint8_t bit_count{0};
};

struct DctPlan {
    int16_t dc{0};
    std::array<int16_t, 64> raw{};
    uint8_t n_bits{0};
    uint8_t q{0};
};

struct ExactRec {
    int32_t cost{0};
    int32_t err{0};
    uint16_t val{0};
    uint8_t mode{0};
};

struct ExactBlock {
    std::vector<ExactRec> recs;
    int chosen = 0;

    int cm = 0;
    int cv = 0;
    int cc = 0;
    int ce = 0;

    int dx = 0;
    int dy = 0;
};

struct Bink1PlaneStats {
    std::array<uint32_t, 9> count{};
    std::array<uint32_t, 9> bits{};
};

[[nodiscard]] Huff4Encoder build_huff4_encoder(const std::array<uint32_t, 16>& hist);

void write_huff4_table(BitWriter& bw, const Huff4Encoder& enc);

inline void write_huff4_symbol(BitWriter& bw, const Huff4Encoder& enc, uint8_t sym) noexcept {
    bw.write_bits(enc.symbol_code[sym], enc.symbol_len[sym]);
}

void write_bink1_dct(BitWriter& bw, const DctPlan& plan) noexcept;

void bink1_fwd_dct(const uint8_t pixels[64], int32_t out[64]) noexcept;

void bink1_quant(const int32_t dct[64], int q, int16_t coeff[64]) noexcept;

void bink1_idct_8x8(const int16_t coeff[64], int q, uint8_t out[64]) noexcept;

void bink1_fwd_dct_signed(const int8_t pixels[64], int32_t out[64]) noexcept;

void bink1_quant_inter(const int32_t dct[64], int q, int16_t coeff[64]) noexcept;

void bink1_idct_8x8_inter(const int16_t coeff[64], int q, uint8_t out[64]) noexcept;

void bink1_pareto_slope(std::vector<ExactRec>& recs, int& out_count) noexcept;

void bink1_trunc_even(std::vector<ExactRec>& recs, int maxc) noexcept;

void bink1_downsample16to8(const uint8_t src16[256], uint8_t out[64]) noexcept;

[[nodiscard]] std::vector<ExactRec> bink1_make_low_candidates(
    const uint8_t src[64],
    const std::array<int, 83>& profile);

[[nodiscard]] std::vector<ExactRec> bink1_make_low_candidates_inter(
    const uint8_t src[64],
    const uint8_t prev_same[64],
    const uint8_t prev_mv[64],
    const std::array<int, 83>& profile);

void bink1_motion_search(
    const PaddedPlane& src,
    const PaddedPlane& prev,
    uint32_t x,
    uint32_t y,
    int& out_dx,
    int& out_dy) noexcept;

[[nodiscard]] std::vector<ExactRec> bink1_make_high_candidates(
    const uint8_t src16[256],
    const std::array<int, 83>& profile,
    const uint8_t* prev16 = nullptr,
    bool keyframe = true);

[[nodiscard]] std::array<int, 83> bink1_raw_profile_template(int kind) noexcept;

void bink1_rotate_profile(std::array<int, 83>& p) noexcept;

void bink1_update_entropy_profile(
    std::array<int, 83>& profile,
    const uint8_t* src,
    const uint8_t* prev,
    size_t count) noexcept;

[[nodiscard]] std::vector<uint8_t> bink1_serialize_exact_plane(
    const PaddedPlane& plane,
    const std::vector<ExactBlock>& low,
    size_t low_base,
    const PaddedPlane* prev = nullptr,
    PaddedPlane* recon_out = nullptr,
    Bink1PlaneStats* stats_out = nullptr,
    bool modern_format = true,
    bool legacy_color = false);

}  // namespace bink2::bink1_encoder_detail
