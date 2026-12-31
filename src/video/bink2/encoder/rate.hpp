#pragma once

// Shared Bink 2 encoder state for the frame source, rate search and per-frame
// metadata helpers.

#include "bink2/encoder/encoder.hpp"
#include "bink2/core/types.hpp"
#include "video/bink2/encoder/coefficients.hpp"
#include "video/bink2/encoder/sb.hpp"
#include "video/bink2/encoder/transform.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace bink2::encoder_detail {

uint32_t b2_effective_slices(uint32_t requested, uint32_t height);

uint32_t b2_slice_flags(uint32_t actual);

// Search for the lambda whose coded size meets a byte target, in log2 space.
// The search restarts for every frame but keeps its last lambda, the
// rate/lambda slope and the bracketing coefficients from the previous one.
struct RateSearch {
    double target_log{0.0};
    int idx{0};
    double thr0{0.0};
    double thr1{0.0};
    int mode{0};
    int count{0};

    struct Hist {
        double lam;
        double rate;
    };

    std::array<Hist, 64> hist{};
    double exp{-3.0};

    double A{0};
    double B{0};
    double C{0};
    double D{0};
    double E{0};
    double F{0};
    double G{0};
    double H{0};

    double lastlam{-3.0};
    double slope{0.6};

    double thr() const;
    double hist_rate_at(int i) const;
    double hist_lam_at(int i) const;

    // log2 as RAD has it, log(x) / ln 2; std::log2 rounds differently.
    static double lg(double x);

    void init(uint32_t min_inter_bytes, uint32_t min_key_bytes);
    void begin(bool keyframe, uint32_t target_bytes);
    double lambda() const;

    // Sets the lambda of the next trial; 0 when there is none.
    int next_lambda();

    // Records one trial; false when the search has nothing better to offer.
    bool add(double lam, uint32_t bytes);
};

// Which rows of superblocks are the first of a slice.
std::vector<bool> slice_top_rows(const Slices& slices, uint32_t sb_rows);

// For the extended header: the largest raw metric of a row in each slice, for Y, Cr, Cb,
// alpha and HDR.
template<typename Superblock>
std::vector<uint16_t> metadata_codes(
    const Slices& slices,
    const std::vector<Superblock>& sbs,
    uint32_t sb_cols,
    bool has_alpha,
    bool has_hdr) {
    std::vector<uint16_t> codes;
    auto sb = sbs.begin();

    for (uint32_t sl = 0; sl < slices.slice_count; ++sl) {
        const size_t end =
            std::min(static_cast<size_t>((slices.slices[sl] + 31u) >> 5) * sb_cols, sbs.size());
        std::array<uint32_t, 5> most{};

        while (sb < sbs.begin() + static_cast<ptrdiff_t>(end)) {
            std::array<uint32_t, 5> sum{};

            for (uint32_t sbx = 0; sbx < sb_cols; ++sbx, ++sb) {
                for (size_t p = 0; p < 5; ++p) {
                    sum[p] += static_cast<uint32_t>(std::max(0, sb->raw[p]));
                }
            }
            for (size_t p = 0; p < 5; ++p) {
                most[p] = std::max(most[p], sum[p]);
            }
        }

        for (size_t p = 0; p < 5; ++p) {
            if ((p != 3 || has_alpha) && (p != 4 || has_hdr)) {
                codes.push_back(static_cast<uint16_t>(std::min((most[p] + 31u) >> 5, 0xFFFFu)));
            }
        }
    }

    return codes;
}

std::array<int16_t, 6> compute_hdr_metadata(uint32_t nits);

void copy_plane_owned(
    const Plane& src,
    uint32_t width,
    uint32_t rows,
    uint32_t height,
    PaddedPlane& dst);

}  // namespace bink2::encoder_detail

namespace bink2 {

using encoder_detail::AlphaWeights;
using encoder_detail::BlockDct;
using encoder_detail::PaddedPlane;
using encoder_detail::PlaneDct;
using encoder_detail::RateSearch;
using encoder_detail::ReferenceDecoder;

struct Bink2EncoderState {
    uint32_t ya_w{0};
    uint32_t ya_h{0};
    uint32_t h16{0};
    uint32_t cw{0};
    uint32_t ch{0};
    uint32_t sb_cols{0};
    uint32_t sb_rows{0};
    bool have_prev{false};
    PaddedPlane prev_y;
    PaddedPlane prev_cr;
    PaddedPlane prev_cb;
    PaddedPlane prev_a;
    PaddedPlane prev_h;

    PaddedPlane prev_search_pre_y;
    PaddedPlane prev_search_pre_cr;
    PaddedPlane prev_search_pre_cb;
    PaddedPlane prev_search_pre_a;
    PaddedPlane prev_search_pre_h;

    PaddedPlane next_search_pre_y;
    PaddedPlane next_search_pre_cr;
    PaddedPlane next_search_pre_cb;
    PaddedPlane next_search_pre_a;
    PaddedPlane next_search_pre_h;
    std::unique_ptr<ReferenceDecoder> decoder;
    bool have_header_meta{false};
    std::vector<uint16_t> header_meta_codes;

    // Persists across frames; thresholds depend only on the geometry.
    RateSearch rate;
    bool rate_ready{false};
};

// The source of one frame, shared by every pass over it: the trials of the rate
// search and a promoted keyframe. Like RAD, only the first pass derives data
// from the pixels, while inter passes keep changing the pixels
// themselves (take_prediction_where_weightless). Later passes therefore combine
// changed pixels with the original transforms and skip distortions.
struct Bink2SourceFrame {
    struct Superblock {
        PlaneDct dct[5];
        int32_t premetric[5][4][4]{};
        float activity{0.0f};
        uint8_t edge_byte{0};
        std::optional<float> skip_distortion;  // measured by the first inter pass
    };

    // Y, Cr, Cb, alpha, HDR, padded to whole superblocks. Alpha and HDR are
    // empty when the file has no such plane.
    PaddedPlane planes[5];
    AlphaWeights weights;

    bool constant_alpha{false};
    uint8_t alpha_value{0};    // when constant_alpha
    bool alpha_active{false};  // the alpha plane is coded
    bool hdr_active{false};

    std::vector<Superblock> superblocks;
    std::unique_ptr<BlockDct[]> transforms;  // behind Superblock::dct

    [[nodiscard]] static Expected<Bink2SourceFrame> prepare(
        const VideoFrameView& frame,
        uint32_t width,
        uint32_t height,
        const Bink2EncoderOptions& options);

private:
    // Of all planes of a superblock.
    [[nodiscard]] size_t quadrants() const noexcept {
        return 6u + (alpha_active ? 4u : 0u) + (hdr_active ? 4u : 0u);
    }

    void prepare_superblock(
        uint32_t sbx,
        uint32_t sby,
        uint32_t width,
        uint32_t height,
        bool all_transparent);
};

}  // namespace bink2
