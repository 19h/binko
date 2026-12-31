#pragma once

#include "bink2/core/types.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace bink2 {

// A read-only 8-bit plane supplied to an encoder. Dimensions are the visible
// samples; rows are `stride` bytes apart. The encoder applies the codec's edge
// extension when it needs padded blocks.
struct VideoPlaneView {
    const uint8_t* data{nullptr};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t stride{0};
};

struct VideoFrameView {
    VideoPlaneView y{};
    VideoPlaneView cr{};
    VideoPlaneView cb{};
    VideoPlaneView alpha{};
    // Optional HDR high-intensity plane (same dimensions as Y). Required by
    // RAD /Bink2HDR profiles; when omitted, the H plane is encoded as zero.
    VideoPlaneView hdr{};
};

struct Bink1EncoderOptions {
    uint32_t marker{marker::kBink1k};
    bool encode_alpha{false};

    // When > 0, encode with RAD's single-pass /DataRateByQuality factor
    // instead of the default automatic two-pass data-rate mode.
    double quality_override{0.0};

    // How many threads to use at most; 0: one per processor. The packets are the same.
    uint32_t threads{0};
};

// Explicit per-frame controls used by the RAD-compatible two-pass rate
// controller and by callers that drive their own rate policy.
struct Bink1FrameParams {
    bool keyframe{false};

    // false: RAD budget allocator (quality threshold 0).
    // true: RAD quality allocator with quality_threshold.
    bool quality_mode{false};

    uint32_t target_bytes{0};
    double quality_threshold{0.0};
};

// The quality_threshold for a /DataRateByQuality factor. As in RAD, factors above 1
// count as 1, and those up to 0.000001 mean no fixed quality (0).
[[nodiscard]] double bink1_quality_threshold(double quality) noexcept;

struct Bink1EncoderState;
struct Bink2EncoderState;
struct Bink2SourceFrame;

// Encodes Bink 1 video packets using RAD's BIKk pipeline: stateful
// profile adaptation, inter prediction, exact block decisions and bundle
// entropy coding.
class Bink1Encoder {
public:
    Bink1Encoder() = default;

    [[nodiscard]] static Expected<Bink1Encoder> create(
        Bink1EncoderOptions options,
        uint32_t width,
        uint32_t height);

    // Returns one video packet: optional alpha plane, Y size+plane, then Cr/Cb.
    // The caller places it in the container and records the keyframe bit.
    [[nodiscard]] Expected<std::vector<uint8_t>> encode_frame(const VideoFrameView& frame) const;
    [[nodiscard]] Expected<std::vector<uint8_t>> encode_frame(
        const VideoFrameView& frame,
        const Bink1FrameParams& params) const;

    [[nodiscard]] uint32_t width() const noexcept {
        return width_;
    }

    [[nodiscard]] uint32_t height() const noexcept {
        return height_;
    }

    [[nodiscard]] bool has_alpha() const noexcept {
        return options_.encode_alpha;
    }

    [[nodiscard]] bool last_frame_keyframe() const noexcept;

private:
    Bink1EncoderOptions options_{};
    uint32_t width_{0};
    uint32_t height_{0};
    mutable std::shared_ptr<Bink1EncoderState> state_;
};

struct Bink2EncoderOptions {
    uint32_t marker{marker::kBink27n};
    bool encode_alpha{false};
    bool encode_hdr{false};

    // Number of slices requested through Bink's SliceCount open flags.
    uint32_t slice_count{1};

    // RAD /DataRateByQuality fixed-quality lambda (when > 0). Targets then only
    // influence keyframe promotion.
    double quality_override{0.0};

    // Used by encode_frame(frame) only: each frame gets an even share of this
    // rate (bytes/second, 0 = automatic). Encode the sequence with
    // encode_bink2_sequence() for RAD's lookahead, carry and two-pass budgets.
    uint32_t data_rate{0};
    uint32_t frame_rate{15};
    uint32_t frame_rate_div{1};

    // RAD VAQ mode index (matches kB2VaqMin/Max): 0 = default/medium
    // (clamp 0.5..2.0), 1 = /NoVAQ (1.0..1.0), 2 = /LightVAQ (0.75..1.333),
    // 3 = /HeavyVAQ (0.25..4.0).
    uint32_t vaq_mode{0};

    // Weight colour distortion, motion costs and the deblock seam metric by
    // alpha, and mask transparent areas. RAD does this unless /NoAlphaWeight or
    // /AlphaPremulOut is given.
    bool alpha_weight_mode{true};

    // Initial deblock control flags (normally 0).
    uint32_t deb_flags{0};
    // HDR peak-light value written to the extended header (RAD /Nits).
    // 0 selects the RAD automatic default of 1000 nits.
    uint32_t hdr_nits{0};
    // Second dword of a single-slice packet. RAD leaves it uninitialised, so its
    // files differ here between runs; decoders ignore it.
    uint32_t reserved_header_dword{0};

    // How many threads to use at most; 0: one per processor. The packets are the same.
    uint32_t threads{0};
};

struct Bink2FrameParams {
    bool keyframe{false};      // the first frame is always a keyframe
    uint32_t target_bytes{0};  // packet size to aim for
};

// Slice bits of the container flags for a requested slice count (1 = automatic).
// Low pictures get fewer slices than requested.
[[nodiscard]] uint32_t bink2_container_slice_flags(uint32_t requested, uint32_t height) noexcept;

// Encodes stateful Bink 2 video packets (KB2n): intra keyframes and inter
// frames with skip/motion-only/MDCT/intra block types, half-pel motion search,
// alpha and HDR (Y/Cr/Cb/A/H) planes, RAD-compatible extended-header metadata,
// deblock mask selection, and RAD-style automatic/data-rate targets.
class Bink2Encoder {
public:
    Bink2Encoder() = default;

    [[nodiscard]] static Expected<Bink2Encoder> create(
        Bink2EncoderOptions options,
        uint32_t width,
        uint32_t height);

    [[nodiscard]] Expected<std::vector<uint8_t>> encode_frame(const VideoFrameView& frame) const;
    [[nodiscard]] Expected<std::vector<uint8_t>> encode_frame(
        const VideoFrameView& frame,
        const Bink2FrameParams& params) const;

    [[nodiscard]] uint32_t width() const noexcept {
        return width_;
    }

    [[nodiscard]] uint32_t height() const noexcept {
        return height_;
    }

    [[nodiscard]] bool has_alpha() const noexcept {
        return options_.encode_alpha;
    }

    // Extended-header per-slice [Y, Cr, Cb] metadata codes from the last frame.
    [[nodiscard]] const std::vector<uint16_t>& last_meta_codes() const noexcept {
        return last_meta_codes_;
    }

    // Whether the most recently encoded packet is a keyframe.
    [[nodiscard]] bool last_frame_keyframe() const noexcept {
        return last_frame_keyframe_;
    }

    // Whether the most recent packet stored a per-frame constant alpha fill.
    [[nodiscard]] bool last_frame_constant_alpha() const noexcept {
        return last_constant_alpha_;
    }

    // RAD extended-header HDR metadata (H0..H5) for the most recent frame.
    [[nodiscard]] const std::array<int16_t, 6>& last_hdr_metadata() const noexcept {
        return last_hdr_metadata_;
    }

    // Size of the most recent packet without its deblocking masks, which is what
    // RAD's rate control counts.
    [[nodiscard]] uint32_t last_frame_counted_bytes() const noexcept {
        return last_frame_counted_bytes_;
    }

    // Builds the KB2n extended header bytes for the most recent frame's
    // metadata/header flags, including any HDR metadata and ACMX trailer.
    // `drop_alpha` omits the alpha plane's codes but keeps the size, which is
    // what RAD writes when the alpha plane turned out to be constant.
    [[nodiscard]] std::vector<uint8_t> build_extended_header(bool drop_alpha = false) const;

private:
    struct FrameResult {
        std::vector<uint8_t> packet;
        bool keyframe{false};
        bool constant_alpha{false};

        uint32_t counted_bytes{0};
        uint32_t est_bytes{0};
        uint32_t intra_sb_count{0};
        uint32_t sb_count{0};
        double dist_total{0.0};

        std::vector<uint16_t> meta_codes;
    };

    [[nodiscard]] Expected<FrameResult> encode_frame_to_target(
        const VideoFrameView& frame,
        bool keyframe,
        uint32_t target_bytes) const;
    // Changes the source's invisible pixels when alpha weighting is on.
    [[nodiscard]] Expected<FrameResult> encode_inter_frame_impl(
        Bink2SourceFrame& source,
        double frame_lambda,
        std::vector<uint64_t>* raw_slice_lens) const;
    [[nodiscard]] Expected<FrameResult> encode_keyframe_impl(
        const Bink2SourceFrame& source,
        double frame_lambda,
        std::vector<uint64_t>* raw_slice_lens) const;
    [[nodiscard]] Expected<void> commit_frame(const FrameResult& result) const;

    Bink2EncoderOptions options_{};
    uint32_t width_{0};
    uint32_t height_{0};
    mutable std::vector<uint16_t> last_meta_codes_;
    mutable bool last_frame_keyframe_{false};
    mutable bool last_constant_alpha_{false};
    mutable std::array<int16_t, 6> last_hdr_metadata_{};
    mutable uint32_t last_frame_counted_bytes_{0};
    mutable std::shared_ptr<Bink2EncoderState> state_;
};

}  // namespace bink2
