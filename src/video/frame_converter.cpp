#include "bink2/video/frame_converter.hpp"

#include "core/float_to_int.hpp"

#include <algorithm>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>
#include <variant>

namespace bink2 {
namespace {

struct Size {
    uint32_t width, height;

    bool operator==(const Size&) const = default;
};

// The number of values in a picture. The size of the clip has a limit, but that of a
// picture between two filters doesn't, and some systems promise memory that they don't have.
size_t value_count(Size size) {
    constexpr uint64_t kMaxPixels = uint64_t{1} << 31;
    const uint64_t pixels = uint64_t{size.width} * size.height;

    if (pixels > kMaxPixels) {
        throw std::bad_alloc();
    }

    return static_cast<size_t>(4 * pixels);
}

// The size that /Scale asks for: 0 keeps the shape, -1 is the size of the clip and
// other negative numbers are multiples of the current size.
Size scaled_size(const FilterSwitch& filter, Size now, Size clip) {
    const auto side = [](float wanted, uint32_t current, uint32_t original) {
        if (wanted == -1.0f) {
            return original;
        }

        const volatile float product = static_cast<float>(current) * wanted;

        return to_uint32(wanted > 0.0f ? wanted + 0.5f : 0.001f - product);
    };
    uint32_t width = side(filter.scale_x, now.width, clip.width);
    uint32_t height = side(filter.scale_y, now.height, clip.height);

    if (width == 0 && height == 0) {
        return now;
    }
    if (width == 0) {
        width = static_cast<uint32_t>(uint64_t{height} * now.width / now.height);
    } else if (height == 0) {
        height = static_cast<uint32_t>(uint64_t{width} * now.height / now.width);
    }

    return {std::max(width, 1u), std::max(height, 1u)};
}

// The size that /Crop and /Pad ask for, where 0 keeps the current one.
Size window_size(const FilterSwitch& filter, Size now) {
    return {
        filter.width != 0 ? filter.width : now.width,
        filter.height != 0 ? filter.height : now.height};
}

Size filtered_size(const FilterSwitch& filter, Size now, Size clip) {
    switch (filter.kind) {
        case FilterKind::kCrop:
        case FilterKind::kPad:
            return window_size(filter, now);
        case FilterKind::kScale:
        case FilterKind::kPointScale:
            return scaled_size(filter, now, clip);
        case FilterKind::kRotateLeft:
        case FilterKind::kRotateRight:
            return {now.height, now.width};
        default:
            return now;
    }
}

// Whether RAD runs the filter for a picture of this size.
bool has_effect(const FilterSwitch& filter, Size now, Size filtered) {
    switch (filter.kind) {
        case FilterKind::kCrop:
            return filter.x != 0 || filter.y != 0 || filtered != now;
        case FilterKind::kPad:
        case FilterKind::kScale:
        case FilterKind::kPointScale:
            return filtered != now;
        case FilterKind::kSmooth:
            return filter.value > 0.0f;
        default:
            return true;
    }
}

struct Point {
    int32_t x, y;
};

// Where the result of /Crop or /Pad starts in the picture. /Pad keeps the middle.
Point window_start(const FilterSwitch& filter, Size now, Size filtered) {
    if (filter.kind == FilterKind::kCrop) {
        return {filter.x, filter.y};
    }

    return {
        static_cast<int32_t>(now.width - filtered.width) / 2,
        static_cast<int32_t>(now.height - filtered.height) / 2};
}

// A window inside of the picture only narrows the view of it, and there is nothing
// to deinterlace in one row. All other filters write a new picture.
bool writes_picture(const FilterSwitch& filter, Size now, Size filtered) {
    if (filter.kind == FilterKind::kDeinterlace) {
        return now.height >= 2;
    }
    if (filter.kind != FilterKind::kCrop && filter.kind != FilterKind::kPad) {
        return true;
    }

    const Point start = window_start(filter, now, filtered);

    return start.x < 0 || start.y < 0 || int64_t{start.x} + filtered.width > now.width
        || int64_t{start.y} + filtered.height > now.height;
}

RadColorFilterKind color_filter(FilterKind kind) {
    switch (kind) {
        case FilterKind::kBlackClamp:
            return RadColorFilterKind::kBlackClamp;
        case FilterKind::kContrast:
            return RadColorFilterKind::kContrast;
        case FilterKind::kBrightness:
            return RadColorFilterKind::kBrightness;
        case FilterKind::kSaturation:
            return RadColorFilterKind::kSaturation;
        default:
            return RadColorFilterKind::kGamma;
    }
}

// /Brightness can change from the first to the last frame of its range.
float value_at(const FilterSwitch& filter, const FrameList::Span& span, int32_t frame) {
    if (filter.value_end == filter.value) {
        return filter.value;
    }

    const float position = span.last > span.first
        ? static_cast<float>(frame - span.first) / static_cast<float>(span.last - span.first)
        : 0.5f;
    const volatile float change = (filter.value_end - filter.value) * position;

    return change + filter.value;
}

}  // namespace

// A picture on its way through the filters.
struct FrameConverter::Pixels {
    using Bytes = std::vector<uint8_t>;  // sRGB in B, G, R, A order
    using Floats = std::vector<float>;   // linear light in R, G, B, A order

    uint32_t width, height;
    std::variant<Bytes, Floats> data;
    bool was_float;  // in its file
    bool has_alpha;
    int32_t alpha_state;      // 0 is not weighted, 1 straight, 2 premultiplied
    bool is_in_place{false};  // RAD needs no conversion to the format of the clip

    [[nodiscard]] bool is_float() const noexcept {
        return std::holds_alternative<Floats>(data);
    }

    void make_float() {
        if (is_float()) {
            return;
        }

        Floats floats(size_t{4} * width * height);
        rad_convert_bgra8_to_float_rgb(
            std::get<Bytes>(data).data(),
            width,
            height,
            width * 4u,
            floats.data(),
            width * 4u);
        data = std::move(floats);
    }

    void make_bytes() {
        if (!is_float()) {
            return;
        }

        Bytes bytes(size_t{4} * width * height);
        RadSdrFloatConvertOptions options;
        options.skip_color_matrix = true;

        rad_convert_float_rgb_to_bgra8(
            std::get<Floats>(data).data(),
            width,
            height,
            width * 4u,
            bytes.data(),
            width * 4u,
            options);
        data = std::move(bytes);
    }

    // Keeps the part that starts at a point. There are zeros outside of the picture.
    void take_window(Point start, Size size) {
        const int64_t begin = std::max(start.x, 0);
        const int64_t end = std::min(int64_t{start.x} + size.width, int64_t{width});

        std::visit(
            [&](auto& pixels) {
                std::remove_cvref_t<decltype(pixels)> out(value_count(size));

                for (int64_t row = 0; row < size.height && begin < end; ++row) {
                    const int64_t from = start.y + row;
                    if (from < 0 || from >= height) {
                        continue;
                    }
                    std::copy_n(
                        pixels.begin() + 4 * (from * width + begin),
                        4 * (end - begin),
                        out.begin() + 4 * (row * size.width + begin - start.x));
                }

                pixels = std::move(out);
            },
            data);

        width = size.width;
        height = size.height;
    }

    // Pixel (x, y) becomes the one that source(x, y) names.
    template<typename Source> void rearrange(Size size, Source source) {
        std::visit(
            [&](auto& pixels) {
                std::remove_cvref_t<decltype(pixels)> out(pixels.size());
                auto to = out.begin();

                for (uint32_t y = 0; y < size.height; ++y) {
                    for (uint32_t x = 0; x < size.width; ++x, to += 4) {
                        const auto [from_x, from_y] = source(x, y);
                        std::copy_n(
                            pixels.begin() + 4 * (static_cast<ptrdiff_t>(from_y) * width + from_x),
                            4,
                            to);
                    }
                }

                pixels = std::move(out);
            },
            data);

        width = size.width;
        height = size.height;
    }

    void fill_alpha(bool opaque) {
        std::visit(
            [opaque](auto& pixels) {
                using Value = typename std::remove_cvref_t<decltype(pixels)>::value_type;
                const Value alpha = !opaque        ? Value(0)
                    : std::is_same_v<Value, float> ? Value(1)
                                                   : Value(255);

                for (size_t i = 3; i < pixels.size(); i += 4) {
                    pixels[i] = alpha;
                }
            },
            data);
    }
};

FrameConverter::FrameConverter(const ClipInfo& clip, uint32_t first_frame, FrameConversion options)
    : options_(std::move(options))
    , clip_width_(clip.width)
    , clip_height_(clip.height)
    , is_float_(clip.is_float)
    , is_hdr_(clip.is_hdr) {
    Size size{clip.width, clip.height};

    for (const FilterSwitch& filter : options_.filters) {
        Filter& added = filters_.emplace_back(Filter{filter, {}, {}});
        added.spans = filter.frames.resolve(
            static_cast<int32_t>(clip.frame_count),
            clip.fps_num,
            clip.fps_den);
        if (find_span(added.spans, static_cast<int32_t>(first_frame)) != nullptr) {
            size = filtered_size(filter, size, {clip.width, clip.height});
        }
    }

    width_ = size.width;
    height_ = size.height;
}

void FrameConverter::restart() noexcept {
    last_frame_ = -1;
    for (Filter& filter : filters_) {
        filter.last_frame = {};
    }
}

void FrameConverter::filter_picture(Pixels& p, int32_t frame) {
    const Size clip{clip_width_, clip_height_};

    for (Filter& filter : filters_) {
        const FrameList::Span* const span = find_span(filter.spans, frame);
        if (span == nullptr) {
            filter.last_frame = {};
            continue;
        }

        const Size now{p.width, p.height};
        const Size size = filtered_size(filter, now, clip);
        if (!has_effect(filter, now, size)) {
            continue;
        }

        apply(filter, value_at(filter, *span, frame), p);

        // RAD's last filter writes straight into the picture for the encoder, if that
        // has the same format and room for the result.
        p.is_in_place = writes_picture(filter, now, size) && p.is_float() == is_float_
            && p.has_alpha == options_.has_alpha && size.width <= width_ && size.height <= height_;
    }
}

void FrameConverter::apply(Filter& filter, float value, Pixels& p) const {
    const Size now{p.width, p.height};
    const Size size = filtered_size(filter, now, {clip_width_, clip_height_});
    const bool scales = filter.kind == FilterKind::kScale || filter.kind == FilterKind::kPointScale;

    if (is_float_ && (scales || filter.kind == FilterKind::kSmooth)) {
        p.make_float();
    }

    // Without /Alpha, RAD's filters take pixels for opaque when they turn them into
    // floats. /Deinterlace leaves 8-bit pixels as they are.
    if (!p.has_alpha && filter.kind >= FilterKind::kDenoise
        && (p.is_float() || filter.kind != FilterKind::kDeinterlace)) {
        p.fill_alpha(true);
    }

    const uint32_t stride = p.width * 4u;
    float* const floats = p.is_float() ? std::get<Pixels::Floats>(p.data).data() : nullptr;
    uint8_t* const bytes = p.is_float() ? nullptr : std::get<Pixels::Bytes>(p.data).data();

    switch (filter.kind) {
        case FilterKind::kCrop:
        case FilterKind::kPad:
            p.take_window(window_start(filter, now, size), size);

            break;
        case FilterKind::kFlipH:
            p.rearrange(size, [&](uint32_t x, uint32_t y) {
                return std::pair(now.width - 1u - x, y);
            });

            break;
        case FilterKind::kFlipV:
            p.rearrange(size, [&](uint32_t x, uint32_t y) {
                return std::pair(x, now.height - 1u - y);
            });

            break;
        case FilterKind::kRotateLeft:
            p.rearrange(size, [&](uint32_t x, uint32_t y) {
                return std::pair(now.width - 1u - y, x);
            });

            break;
        case FilterKind::kRotateRight:
            p.rearrange(size, [&](uint32_t x, uint32_t y) {
                return std::pair(y, now.height - 1u - x);
            });

            break;
        case FilterKind::kScale:
        case FilterKind::kPointScale: {
            const bool point = filter.kind == FilterKind::kPointScale;
            const size_t values = value_count(size);

            if (floats != nullptr) {
                Pixels::Floats out(values);
                rad_resize_float(
                    floats,
                    now.width,
                    now.height,
                    stride,
                    out.data(),
                    size.width,
                    size.height,
                    size.width * 4u,
                    point,
                    p.has_alpha,
                    p.alpha_state);
                p.data = std::move(out);
            } else {
                RadResizeOptions resize;
                resize.mode = point ? RadResizeMode::kPointScale : RadResizeMode::kScale;
                resize.has_alpha = p.has_alpha;
                resize.alpha = options_.alpha;
                resize.skip_final_stage = true;
                resize.alpha_state_in = p.alpha_state;

                Pixels::Bytes out(values);
                rad_resize_bgra(
                    bytes,
                    now.width,
                    now.height,
                    stride,
                    out.data(),
                    size.width,
                    size.height,
                    size.width * 4u,
                    resize);
                p.data = std::move(out);
                if (p.alpha_state != 0) {
                    p.alpha_state = 2;
                }
            }

            p.width = size.width;
            p.height = size.height;

            break;
        }
        case FilterKind::kSmooth:
            if (floats != nullptr) {
                rad_apply_smooth_float(
                    floats,
                    p.width,
                    p.height,
                    stride,
                    value,
                    p.has_alpha,
                    p.alpha_state);
            } else {
                rad_apply_smooth_bgra(
                    bytes,
                    p.width,
                    p.height,
                    stride,
                    value,
                    p.has_alpha,
                    p.alpha_state);
            }

            break;
        case FilterKind::kDenoise:
            if (floats != nullptr) {
                rad_apply_denoise_float(
                    floats,
                    p.width,
                    p.height,
                    stride,
                    value,
                    filter.mode,
                    p.has_alpha,
                    p.alpha_state,
                    is_hdr_);
            } else {
                rad_apply_denoise_bgra(
                    bytes,
                    p.width,
                    p.height,
                    stride,
                    value,
                    filter.mode,
                    p.has_alpha,
                    p.alpha_state,
                    is_hdr_);
            }

            break;
        case FilterKind::kTemporalDenoise:
            if (floats != nullptr) {
                rad_apply_temporal_denoise_float(
                    floats,
                    p.width,
                    p.height,
                    stride,
                    value,
                    p.has_alpha,
                    p.alpha_state,
                    filter.last_frame,
                    is_hdr_);
            } else {
                rad_apply_temporal_denoise_bgra(
                    bytes,
                    p.width,
                    p.height,
                    stride,
                    value,
                    p.has_alpha,
                    p.alpha_state,
                    filter.last_frame,
                    is_hdr_);
            }

            break;
        case FilterKind::kDeinterlace:
            if (floats != nullptr) {
                rad_apply_deinterlace_float(
                    floats,
                    p.width,
                    p.height,
                    stride,
                    filter.mode,
                    p.has_alpha,
                    p.alpha_state);
            } else {
                rad_apply_deinterlace_bgra(
                    bytes,
                    p.width,
                    p.height,
                    stride,
                    filter.mode,
                    p.has_alpha,
                    p.alpha_state);
            }

            break;
        case FilterKind::kGamma:
        case FilterKind::kBlackClamp:
        case FilterKind::kContrast:
        case FilterKind::kBrightness:
        case FilterKind::kSaturation:
            if (floats != nullptr) {
                rad_apply_color_filter_float(
                    floats,
                    p.width,
                    p.height,
                    stride,
                    color_filter(filter.kind),
                    value,
                    p.has_alpha,
                    p.alpha_state,
                    is_hdr_,
                    options_.rec2020 && p.was_float);
            } else {
                rad_apply_color_filter_bgra(
                    bytes,
                    p.width,
                    p.height,
                    stride,
                    color_filter(filter.kind),
                    value,
                    p.has_alpha,
                    p.alpha_state,
                    is_hdr_);
            }

            break;
    }
}

void FrameConverter::to_clip_format(Pixels& p) const {
    if (is_float_) {
        p.make_float();

        if (!p.was_float && options_.rec2020) {
            rad_convert_rec709_to_rec2020(
                std::get<Pixels::Floats>(p.data).data(),
                p.width,
                p.height,
                p.width * 4u);
        }
    } else {
        p.make_bytes();
    }

    // The alpha of a clip without alpha only matters for /Bink1Old, which takes the
    // bytes of floats for pixels.
    if (options_.has_alpha ? !p.has_alpha : !p.is_in_place) {
        p.fill_alpha(options_.has_alpha);
    }
}

// The colours are converted in place, and where a file gives no pixels, those of an older
// picture stay.
std::vector<float> FrameConverter::linear_pixels(Picture& picture) const {
    RadExrImage& image = *picture.exr;

    if (picture.older) {
        const std::vector<float> older = linear_pixels(*picture.older);
        const size_t row = size_t{image.width} * 4u;

        for (size_t y = 0; y < image.height; ++y) {
            if (image.has_row.empty() ? !image.is_loaded : image.has_row[y] == 0) {
                std::copy_n(&older[y * row], row, &image.rgba[y * row]);
            }
        }
    }

    if (image.is_loaded) {
        rad_apply_exr_color_matrix_float(
            image.rgba.data(),
            image.width,
            image.height,
            image.width * 4u,
            options_.force_rec709 && !image.is_rec2020,
            image.has_chromaticities,
            image.chromaticities,
            !(options_.rec2020 && is_float_));
    }

    return std::move(image.rgba);
}

VideoFrameView FrameConverter::convert(Picture picture, uint32_t frame, bool is_listed_key_frame) {
    Pixels p{
        picture.width,
        picture.height,
        std::move(picture.bgra),
        picture.exr.has_value(),
        options_.use_alpha && picture.has_alpha,
        0};
    p.alpha_state = rad_initial_alpha_state(p.has_alpha, options_.alpha);
    if (picture.exr) {
        p.data = linear_pixels(picture);
    }

    const bool changes_color_space =
        is_float_ && options_.rec2020 && p.was_float != last_was_float_;
    if (int64_t{frame} != last_frame_ + 1 || is_listed_key_frame || changes_color_space) {
        restart();
    }
    last_frame_ = frame;
    last_was_float_ = p.was_float;

    filter_picture(p, static_cast<int32_t>(frame));

    if (p.is_float()) {
        RadHdrConvertOptions alpha;
        alpha.has_alpha = p.has_alpha;
        alpha.premul_in = p.alpha_state == 2;
        alpha.premul_out = p.alpha_state != 0 && options_.alpha.premul_out;

        rad_apply_hdr_alpha_float(
            std::get<Pixels::Floats>(p.data).data(),
            p.width,
            p.height,
            p.width * 4u,
            alpha);
    } else {
        rad_final_alpha_stage_bgra(
            std::get<Pixels::Bytes>(p.data).data(),
            p.width,
            p.height,
            p.width * 4u,
            p.has_alpha,
            p.alpha_state,
            options_.alpha);
    }

    to_clip_format(p);

    if (p.width != width_ || p.height != height_) {
        p.take_window({0, 0}, {width_, height_});
    }

    return make_planes(p);
}

VideoFrameView FrameConverter::make_planes(const Pixels& p) {
    const uint32_t w = width_;
    const uint32_t h = height_;
    const uint32_t stride = w * 4u;
    const uint32_t cw = (w + 1u) / 2u;
    const uint32_t ch = (h + 1u) / 2u;

    y_.resize(size_t{w} * h);
    cr_.resize(size_t{cw} * ch);
    cb_.resize(size_t{cw} * ch);
    if (options_.has_alpha) {
        alpha_.resize(size_t{w} * h);
    }
    if (options_.hdr) {
        hdr_.resize(size_t{w} * h);
    }

    uint8_t* const alpha_out = options_.has_alpha ? alpha_.data() : nullptr;
    const bool weights_chroma =
        options_.has_alpha && !options_.alpha.no_alpha_weight && !options_.alpha.premul_out;

    const auto* const floats = std::get_if<Pixels::Floats>(&p.data);
    const auto* const bytes = std::get_if<Pixels::Bytes>(&p.data);

    if (options_.hdr) {
        RadHdrConvertOptions hdr;
        hdr.nits = options_.nits;
        hdr.max_linear = &max_linear_;
        hdr.has_alpha = options_.has_alpha;
        hdr.alpha_weight = weights_chroma;
        hdr.skip_color_matrix = true;

        if (floats != nullptr) {
            rad_normalize_float_to_hdr(
                floats->data(),
                w,
                h,
                stride,
                y_.data(),
                cr_.data(),
                cb_.data(),
                alpha_out,
                hdr_.data(),
                w,
                cw,
                hdr);
        } else {
            rad_convert_bgra8_to_hdr(
                bytes->data(),
                w,
                h,
                stride,
                y_.data(),
                cr_.data(),
                cb_.data(),
                alpha_out,
                hdr_.data(),
                w,
                cw,
                hdr);
        }
    } else if (floats != nullptr) {
        RadSdrFloatConvertOptions sdr;
        sdr.skip_color_matrix = true;
        sdr.old_format = options_.bink1_old;
        sdr.has_alpha = options_.has_alpha;
        sdr.alpha_weight = weights_chroma;

        rad_normalize_float_to_sdr(
            floats->data(),
            w,
            h,
            stride,
            y_.data(),
            cr_.data(),
            cb_.data(),
            alpha_out,
            w,
            cw,
            sdr);
    } else {
        RadInputOptions sdr;
        sdr.no_alpha_weight = !weights_chroma;
        const auto normalize =
            options_.bink1_old ? normalize_bgra_to_rad_old : normalize_bgra_to_rad;

        normalize(bytes->data(), w, h, stride, y_.data(), cr_.data(), cb_.data(), w, cw, sdr);

        for (size_t i = 0; i < alpha_.size(); ++i) {
            alpha_[i] = (*bytes)[i * 4u + 3u];
        }
    }

    VideoFrameView view;
    view.y = {y_.data(), w, h, w};
    view.cr = {cr_.data(), cw, ch, cw};
    view.cb = {cb_.data(), cw, ch, cw};
    if (options_.has_alpha) {
        view.alpha = {alpha_.data(), w, h, w};
    }
    if (options_.hdr) {
        view.hdr = {hdr_.data(), w, h, w};
    }

    return view;
}

}  // namespace bink2
