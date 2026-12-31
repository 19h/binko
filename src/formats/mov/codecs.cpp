#include "formats/mov/codecs.hpp"

#include "core/runtime_math.hpp"
#include "formats/image/image_formats.hpp"

#include <algorithm>
#include <array>

namespace bink2::mov {
namespace {

using still::be16;
using still::le32;

constexpr uint8_t kOpaque = 255;
constexpr uint16_t kWideOpaque = 65535;

constexpr uint8_t from_5_bits(uint32_t v) noexcept {
    return static_cast<uint8_t>(v << 3 | v >> 2);
}

constexpr uint16_t from_10_bits(uint32_t v) noexcept {
    return static_cast<uint16_t>(v << 6 | v >> 4);
}

void decode_555(const uint8_t* in, uint8_t* bgra) noexcept {
    const uint32_t v = be16(in);

    bgra[0] = from_5_bits(v & 31);
    bgra[1] = from_5_bits(v >> 5 & 31);
    bgra[2] = from_5_bits(v >> 10 & 31);
    bgra[3] = kOpaque;
}

template<class Out> Out rounded(int64_t v, int64_t top) noexcept {
    return static_cast<Out>(std::clamp<int64_t>((v + 0x8000) >> 16, 0, top));
}

}  // namespace

std::optional<PictureCodec> PictureCodec::find(const Format& format) {
    if (format.width == 0 || format.height == 0) {
        return std::nullopt;
    }

    PictureCodec codec;
    codec.format_ = format;

    const auto rgb = [&codec](std::array<uint8_t, 4> order) {
        codec.layout_ = Layout::kRgb;
        codec.format_.depth = 32;
        codec.has_alpha_ = true;
        std::ranges::copy(order, codec.order_);
    };
    const auto yuv = [&codec, &format](Layout layout) {
        codec.layout_ = layout;
        codec.yuv_ =
            yuv_matrix(layout == Layout::kV210 ? 10 : 8, format.is_rec709, format.is_full_range);
    };

    if (is_prores(format.tag)) {
        codec.layout_ = Layout::kProres;
        codec.has_alpha_ = format.has_prores_alpha;

        return codec;
    }

    switch (format.tag) {
        case fourcc("rle "):
            if (format.depth != 16 && format.depth != 24 && format.depth != 32) {
                return std::nullopt;
            }

            codec.layout_ = Layout::kRunLengths;
            codec.has_alpha_ = format.depth == 32;
            break;
        case fourcc("raw "):
            if (format.depth == 16) {
                codec.layout_ = Layout::kRgb555;
            } else if (format.depth == 24) {
                rgb({2, 1, 0, 0});
                codec.format_.depth = 24;
                codec.has_alpha_ = false;
            } else if (format.depth == 32) {
                rgb({3, 2, 1, 0});
            } else {
                return std::nullopt;
            }
            break;
        case fourcc("RGBA"):
            rgb({2, 1, 0, 3});
            break;
        case fourcc("ABGR"):
            rgb({1, 2, 3, 0});
            break;
        case fourcc("ARGB"):
            rgb({3, 2, 1, 0});
            break;
        case fourcc("BGRA"):
            rgb({0, 1, 2, 3});
            break;
        case fourcc("2vuy"):
            yuv(Layout::k422);
            std::ranges::copy(std::array<uint8_t, 4>{1, 0, 3, 2}, codec.order_);
            break;
        case fourcc("yuv2"):
            codec.chroma_sign_ = 0x80;
            [[fallthrough]];
        case fourcc("yuvs"):
            yuv(Layout::k422);
            std::ranges::copy(std::array<uint8_t, 4>{0, 1, 2, 3}, codec.order_);
            break;
        case fourcc("v308"):
            yuv(Layout::k444);
            break;
        case fourcc("v408"):
            yuv(Layout::k4444);
            codec.has_alpha_ = true;
            break;
        case fourcc("v210"):
            yuv(Layout::kV210);
            break;
        case fourcc("r210"):
            codec.layout_ = Layout::kRgb10;
            break;
        case fourcc("R10g"):
            codec.is_little_endian_ = true;
            [[fallthrough]];
        case fourcc("R10k"):
            codec.layout_ = Layout::kRgb10;
            codec.first_shift_ = 2;
            break;
        case fourcc("b64a"):
            codec.layout_ = Layout::kArgb64;
            codec.has_alpha_ = true;
            break;
        case fourcc("b48r"):
            codec.layout_ = Layout::kRgb48;
            break;
        case fourcc("png "):
            codec.layout_ = Layout::kPng;
            codec.has_alpha_ = format.depth == 32;
            break;
        case fourcc("jpeg"):
            codec.layout_ = Layout::kJpeg;
            break;
        default:
            return std::nullopt;
    }

    return codec;
}

PictureCodec::YuvMatrix PictureCodec::yuv_matrix(
    uint32_t bits,
    bool is_rec709,
    bool is_full_range) noexcept {
    const double kr = is_rec709 ? 0.2126 : 0.299;
    const double kb = is_rec709 ? 0.0722 : 0.114;
    const double kg = 1.0 - kr - kb;
    const double top = bits > 8 ? 65535.0 : 255.0;
    const int32_t full = (1 << bits) - 1;
    const int32_t luma_range = is_full_range ? full : 219 << (bits - 8);
    const int32_t chroma_range = is_full_range ? full : 224 << (bits - 8);
    const double chroma = top / static_cast<double>(chroma_range);

    const auto fixed = [](double v) {
        return static_cast<int32_t>(v * 65536.0 + 0.5);
    };

    YuvMatrix m{};
    m.black = is_full_range ? 0 : 16 << (bits - 8);
    m.center = 1 << (bits - 1);
    m.luma = fixed(top / static_cast<double>(luma_range));
    m.cr_to_r = fixed((1.0 - kr + (1.0 - kr)) * chroma);
    m.cb_to_b = fixed((1.0 - kb + (1.0 - kb)) * chroma);
    m.cb_to_g = fixed((kb + kb) * (1.0 - kb) / kg * chroma);
    m.cr_to_g = fixed((kr + kr) * (1.0 - kr) / kg * chroma);

    return m;
}

size_t PictureCodec::row_bytes() const noexcept {
    const size_t w = format_.width;

    switch (layout_) {
        case Layout::kRgb555:
            return 2 * w;
        case Layout::kRgb:
            return format_.depth / 8 * w;
        case Layout::k422:
            return (w + 1) / 2 * 4;
        case Layout::k444:
            return 3 * w;
        case Layout::k4444:
            return 4 * w;
        case Layout::kV210:
            return (w + 47) / 48 * 128;
        case Layout::kRgb10:
            return 4 * (first_shift_ == 0 ? (w + 63) / 64 * 64 : w);
        case Layout::kArgb64:
            return 8 * w;
        case Layout::kRgb48:
            return 6 * w;
        default:
            return 0;
    }
}

bool PictureCodec::decode(Bytes data, std::span<uint8_t> bgra) const {
    const uint32_t w = format_.width;
    const uint32_t h = format_.height;

    if (layout_ == Layout::kRunLengths) {
        decode_run_lengths(data, bgra);

        return true;
    }

    if (layout_ == Layout::kPng || layout_ == Layout::kJpeg) {
        // RAD looks at the data, not at the name of the codec.
        static constexpr std::array<uint8_t, 8>
            kPngSignature{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};

        if (data.size() < 8 || !std::ranges::equal(data.first(8), kPngSignature)) {
            return decode_jpeg_frame(data, w, h, bgra);
        }

        return decode_png_frame(data, w, h, bgra);
    }

    const size_t stride = row_bytes();
    if (data.size() < stride * h) {
        return false;
    }

    for (size_t y = 0; y < h; ++y) {
        decode_row(data.data() + stride * y, bgra.data() + size_t{4} * w * y);
    }

    return true;
}

bool PictureCodec::decode(Bytes data, std::span<uint16_t> argb) const {
    if (layout_ == Layout::kProres) {
        return decode_prores_frame(data, format_.width, format_.height, argb);
    }

    const size_t stride = row_bytes();
    if (data.size() < stride * format_.height) {
        return false;
    }

    for (size_t y = 0; y < format_.height; ++y) {
        decode_row(data.data() + stride * y, argb.data() + size_t{4} * format_.width * y);
    }

    return true;
}

// QuickTime Animation. RAD keeps what it has decoded when the data ends or
// doesn't fit into a row.
void PictureCodec::decode_run_lengths(Bytes data, std::span<uint8_t> bgra) const noexcept {
    const uint32_t w = format_.width;
    const uint32_t h = format_.height;
    const uint32_t size = format_.depth / 8;

    if (data.size() < 8) {
        return;
    }

    size_t at = 6;
    uint32_t y = 0;
    uint32_t rows = h;

    if ((data[5] & 8) != 0) {
        if (data.size() < 16) {
            return;
        }

        y = be16(&data[6]);
        rows = be16(&data[10]);
        at = 14;
    }

    if (y >= h) {
        return;
    }

    for (rows = std::min(rows, h - y); rows != 0; --rows, ++y) {
        if (at >= data.size()) {
            return;
        }

        uint32_t x = data[at] != 0 ? data[at] - 1u : 0u;
        ++at;

        while (true) {
            if (at >= data.size()) {
                return;
            }

            const auto code = static_cast<int8_t>(data[at++]);
            if (code == -1) {
                break;
            }

            if (code == 0) {
                if (at >= data.size()) {
                    return;
                }

                if (data[at] != 0) {
                    x += data[at] - 1u;
                }
                ++at;
                continue;
            }

            const uint32_t count = static_cast<uint32_t>(code > 0 ? code : -code);
            const uint32_t stored = code > 0 ? count : 1u;

            if (count + x > w || size * stored > data.size() - at) {
                return;
            }

            uint8_t* out = &bgra[(size_t{y} * w + x) * 4];
            for (uint32_t i = 0; i < count; ++i, out += 4) {
                const uint8_t* const p = &data[at + (code > 0 ? size * i : 0u)];

                if (size == 2) {
                    decode_555(p, out);
                } else {
                    const uint8_t* const rgb = p + (size - 3);

                    out[0] = rgb[2];
                    out[1] = rgb[1];
                    out[2] = rgb[0];
                    out[3] = size == 4 ? p[0] : kOpaque;
                }
            }

            at += size * stored;
            x += count;
        }
    }
}

void PictureCodec::decode_row(const uint8_t* in, uint8_t* out) const noexcept {
    const auto convert = [this, &out](int32_t luma, int32_t cb, int32_t cr, uint8_t alpha) {
        const int32_t y = yuv_.luma * (luma - yuv_.black);

        cb -= yuv_.center;
        cr -= yuv_.center;

        out[0] = rounded<uint8_t>(y + yuv_.cb_to_b * cb, 255);
        out[1] = rounded<uint8_t>(y - yuv_.cb_to_g * cb - yuv_.cr_to_g * cr, 255);
        out[2] = rounded<uint8_t>(y + yuv_.cr_to_r * cr, 255);
        out[3] = alpha;
        out += 4;
    };

    const uint32_t w = format_.width;
    const uint32_t size = format_.depth / 8;

    switch (layout_) {
        case Layout::kRgb555:
            for (uint32_t x = 0; x < w; ++x) {
                decode_555(in + 2 * x, out + 4 * x);
            }

            break;
        case Layout::kRgb:
            for (uint32_t x = 0; x < w; ++x, in += size, out += 4) {
                for (uint32_t c = 0; c < 3; ++c) {
                    out[c] = in[order_[c]];
                }
                out[3] = has_alpha_ ? in[order_[3]] : kOpaque;
            }

            break;
        case Layout::k422:
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t* const p = in + x / 2 * size_t{4};

                convert(
                    p[order_[x % 2 * 2]],
                    p[order_[1]] ^ chroma_sign_,
                    p[order_[3]] ^ chroma_sign_,
                    kOpaque);
            }

            break;
        case Layout::k444:
            for (uint32_t x = 0; x < w; ++x, in += 3) {
                convert(in[1], in[2], in[0], kOpaque);
            }

            break;
        case Layout::k4444:
            for (uint32_t x = 0; x < w; ++x, in += 4) {
                convert(in[1], in[0], in[2], in[3]);
            }

            break;
        default:
            break;
    }
}

void PictureCodec::decode_row(const uint8_t* in, uint16_t* out) const noexcept {
    const uint32_t w = format_.width;

    switch (layout_) {
        case Layout::kV210:
            // Six pixels are twelve values of 10 bits, three to a word: Cb Y Cr Y, Cb Y Cr Y, ...
            for (uint32_t x = 0; x < w; ++x, out += 4) {
                const auto value = [group = in + x / 6 * size_t{16}](uint32_t i) {
                    return static_cast<int32_t>(le32(group + i / 3 * 4) >> (i % 3 * 10) & 1023);
                };
                const uint32_t pair = x % 6 / 2 * 4;
                const int64_t luma = int64_t{yuv_.luma} * (value(2 * (x % 6) + 1) - yuv_.black);
                const int64_t cb = value(pair) - yuv_.center;
                const int64_t cr = value(pair + 2) - yuv_.center;

                out[0] = kWideOpaque;
                out[1] = rounded<uint16_t>(luma + cr * yuv_.cr_to_r, 65535);
                out[2] = rounded<uint16_t>(luma - cb * yuv_.cb_to_g - cr * yuv_.cr_to_g, 65535);
                out[3] = rounded<uint16_t>(luma + cb * yuv_.cb_to_b, 65535);
            }

            break;
        case Layout::kRgb10:
            for (uint32_t x = 0; x < w; ++x, in += 4, out += 4) {
                const uint32_t v = (is_little_endian_ ? le32(in) : still::be32(in)) >> first_shift_;

                out[0] = kWideOpaque;
                for (uint32_t c = 0; c < 3; ++c) {
                    out[3 - c] = from_10_bits(v >> (10 * c) & 1023);
                }
            }

            break;
        case Layout::kArgb64:
            for (uint32_t i = 0; i < 4 * w; ++i) {
                out[i] = be16(in + size_t{2} * i);
            }

            break;
        case Layout::kRgb48:
            for (uint32_t x = 0; x < w; ++x, in += 6, out += 4) {
                out[0] = kWideOpaque;
                for (uint32_t c = 0; c < 3; ++c) {
                    out[c + 1] = be16(in + size_t{2} * c);
                }
            }

            break;
        default:
            break;
    }
}

namespace {

constexpr float kUnit = 0.000015259022f;  // 1 / 65535

// Every 16-bit value of a curve.
template<class Value> std::vector<float> curve_table(Value value) {
    std::vector<float> table(65536);
    for (uint32_t i = 0; i < table.size(); ++i) {
        table[i] = value(i);
    }

    return table;
}

const std::vector<float>& srgb_curve() {
    static const std::vector<float> table = curve_table([](uint32_t i) {
        const double v = static_cast<double>(i) / 65535.0;

        return static_cast<float>(v > 0.04045 ? runtime::pow((v + 0.055) / 1.055, 2.4) : v / 12.92);
    });

    return table;
}

const std::vector<float>& pq_curve() {
    // RAD has a table of 4096 values, where the last one also stands for those above it.
    static const std::vector<float> steps = [] {
        std::vector<float> out(4096);
        for (uint32_t i = 1; i < out.size(); ++i) {
            const auto p = static_cast<float>(runtime::pow(i / 4096.0, double{0.012683313f}));
            const auto divisor = static_cast<float>(18.8515625 - 18.6875 * double{p});

            out[i] = static_cast<float>(
                runtime::pow((double{p} - 0.8359375) / double{divisor}, double{6.277395f}));
        }

        return out;
    }();

    static const std::vector<float> table = curve_table([](uint32_t i) {
        const uint32_t step = i >> 4;

        if (step == 4095) {
            return steps[step] * 125.0f;
        }

        const float part = static_cast<float>(i & 15) * 0.0625f;
        const float below = (1.0f - part) * steps[step];
        const float above = part * steps[step + 1];

        return (below + above) * 125.0f;
    });

    return table;
}

const std::vector<float>& hlg_curve() {
    static const std::vector<float> table = curve_table([](uint32_t i) {
        const float v = static_cast<float>(i) * kUnit;

        if (v > 0.5f) {
            return (runtime::expf((v - 0.5599107f) / 0.17883277f) + 0.28466892f) * 0.083333336f;
        }

        return v * v * 0.33333334f;
    });

    return table;
}

// What the light of an HLG pixel is multiplied by for a screen of 1000 nits.
float hlg_gain(float luma) {
    const auto exact = [](float v) {
        return runtime::powf(v, 0.2f) * 1000.0f * 0.0125f;
    };

    static const std::vector<float> table = [&exact] {
        std::vector<float> out(4097);
        for (uint32_t i = 0; i < out.size(); ++i) {
            out[i] = exact(static_cast<float>(i) * 0.00024414062f);
        }

        return out;
    }();

    const float at = luma * 4096.0f;
    const auto step = static_cast<int32_t>(at);

    if (step >= 4096) {
        return table.back();
    }

    if (step < 1) {
        return luma > 0.0f ? exact(luma) : 0.0f;
    }

    const float part = at - static_cast<float>(step);
    const float below = (1.0f - part) * table[static_cast<size_t>(step)];

    return below + part * table[static_cast<size_t>(step) + 1];
}

std::array<float, 3> luma_weights(uint32_t primaries) noexcept {
    switch (primaries) {
        case 1:
            return {0.212639f, 0.715169f, 0.072192f};
        case 11:
            return {0.209492f, 0.721595f, 0.068913f};
        case 12:
            return {0.228975f, 0.691739f, 0.079287f};
        default:
            return {0.2627f, 0.678f, 0.0593f};
    }
}

}  // namespace

void make_linear(std::span<const uint16_t> argb, const Light& light, std::span<float> rgba) {
    using Curve = Light::Curve;
    const std::vector<float>& curve = light.curve == Curve::kSrgb ? srgb_curve()
        : light.curve == Curve::kPq                               ? pq_curve()
                                                                  : hlg_curve();
    const auto [kr, kg, kb] = luma_weights(light.primaries);
    const bool to_rec2020 = light.curve != Curve::kSrgb && light.primaries == 1;

    for (size_t i = 0; i < argb.size(); i += 4) {
        float r = curve[argb[i + 1]];
        float g = curve[argb[i + 2]];
        float b = curve[argb[i + 3]];

        if (light.curve == Curve::kHlg) {
            const float gain = hlg_gain(g * kg + r * kr + b * kb);

            r = gain * r;
            g = gain * g;
            b = gain * b;
        }

        float* const out = &rgba[i];

        if (to_rec2020) {
            out[0] = g * 0.329283f + r * 0.627404f + b * 0.043313f;
            out[1] = r * 0.069097f + g * 0.91954f + b * 0.011362f;
            out[2] = r * 0.016391f + g * 0.088013f + b * 0.895595f;
        } else {
            out[0] = r;
            out[1] = g;
            out[2] = b;
        }
        out[3] = static_cast<float>(argb[i]) * kUnit;
    }
}

}  // namespace bink2::mov
