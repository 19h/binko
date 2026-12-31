#pragma once

#include "bink2/encoder/clip_source.hpp"
#include "bink2/encoder/encoder.hpp"
#include "bink2/encoder/filter_switch.hpp"
#include "bink2/video/input_normalize.hpp"

#include <cstdint>
#include <vector>

namespace bink2 {

struct FrameConversion {
    std::vector<FilterSwitch> filters;
    RadInputOptions alpha;
    bool use_alpha{false};  // /Alpha: weight pictures with their alpha, even if the clip has none
    bool has_alpha{false};  // make an alpha plane
    bool force_rec709{false};  // /ForceRec709Input, for OpenEXR files
    bool rec2020{false};    // floats become Rec.2020 instead of Rec.709 (CodecChoice::hdr_version)
    bool hdr{false};        // make the planes of /Bink2HDR
    bool bink1_old{false};  // make the planes of /Bink1Old
    uint32_t nits{0};       // peak of HDR planes
};

// Filters the pictures of a clip and converts them to the planes of the encoder.
//
// The first file decides whether a clip has 8-bit or float pixels. A list can mix
// both: RAD filters a picture in its own format, but on the brightness scale of
// the clip, and converts it last. /Scale and /Smooth already write the format of
// a float clip.
class FrameConverter {
public:
    // The first frame, with the filters that apply to it, decides the size. Other
    // frames are cropped or padded to it at the right and bottom.
    FrameConverter(const ClipInfo& clip, uint32_t first_frame, FrameConversion options);

    [[nodiscard]] uint32_t width() const noexcept {
        return width_;
    }

    [[nodiscard]] uint32_t height() const noexcept {
        return height_;
    }

    // The planes stay valid until the next call. /TemporalDenoise continues only
    // from the frame before, and not at a frame listed with /KeyFrames.
    [[nodiscard]] VideoFrameView convert(Picture picture, uint32_t frame, bool is_listed_key_frame);

    // Forgets the last frame, before the clip is read again.
    void restart() noexcept;

    void set_nits(uint32_t nits) noexcept {
        options_.nits = nits;
    }

    // The brightest component of the float pixels so far, for rad_hdr_auto_nits.
    [[nodiscard]] float max_linear() const noexcept {
        return max_linear_;
    }

private:
    struct Filter : FilterSwitch {
        std::vector<FrameList::Span> spans;
        RadTemporalDenoiseState last_frame;
    };
    struct Pixels;

    [[nodiscard]] std::vector<float> linear_pixels(Picture& picture) const;
    void filter_picture(Pixels& pixels, int32_t frame);
    void apply(Filter& filter, float value, Pixels& pixels) const;
    void to_clip_format(Pixels& pixels) const;
    [[nodiscard]] VideoFrameView make_planes(const Pixels& pixels);

    FrameConversion options_;
    std::vector<Filter> filters_;
    uint32_t clip_width_, clip_height_;
    uint32_t width_, height_;
    bool is_float_;
    bool is_hdr_;  // filters that depend on the brightness use the PQ curve
    float max_linear_{0.0f};
    int64_t last_frame_{-1};
    bool last_was_float_{true};
    std::vector<uint8_t> y_, cr_, cb_, alpha_, hdr_;
};

}  // namespace bink2
