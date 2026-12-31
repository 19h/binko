#include "bink2/encoder/filter_switch.hpp"

#include "bink2/core/switch_value.hpp"
#include "core/float_to_int.hpp"

#include <algorithm>
#include <array>
#include <cctype>

namespace bink2 {
namespace {

constexpr float kDefaultDenoise = 0.05f;
constexpr float kDefaultTemporalDenoise = 0.03f;

struct FilterName {
    std::string_view name;
    FilterKind kind;
    size_t min_values, max_values;
    bool takes_frames;
};

constexpr FilterName kFilterNames[] = {
    {"Crop", FilterKind::kCrop, 1, 4, true},
    {"Scale", FilterKind::kScale, 1, 2, true},
    {"PointScale", FilterKind::kPointScale, 1, 2, true},
    {"Pad", FilterKind::kPad, 1, 2, true},
    {"FlipH", FilterKind::kFlipH, 0, 0, true},
    {"FlipV", FilterKind::kFlipV, 0, 0, true},
    {"RotateLeft", FilterKind::kRotateLeft, 0, 0, false},
    {"RotateRight", FilterKind::kRotateRight, 0, 0, false},
    {"Smooth", FilterKind::kSmooth, 1, 1, true},
    {"Denoise", FilterKind::kDenoise, 0, 2, true},
    {"TemporalDenoise", FilterKind::kTemporalDenoise, 0, 1, true},
    {"Deinterlace", FilterKind::kDeinterlace, 1, 1, true},
    {"Gamma", FilterKind::kGamma, 1, 1, true},
    {"BlackClamp", FilterKind::kBlackClamp, 1, 1, true},
    {"Contrast", FilterKind::kContrast, 1, 1, true},
    {"Brightness", FilterKind::kBrightness, 1, 2, true},
    {"Saturation", FilterKind::kSaturation, 1, 1, true},
};

bool same_name(std::string_view a, std::string_view b) noexcept {
    return std::ranges::equal(a, b, [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x))
            == std::tolower(static_cast<unsigned char>(y));
    });
}

struct Values {
    std::array<float, 4> value{};
    size_t count{0};
};

// Up to max comma-separated numbers; a comma after the last one is skipped too.
Values read_values(std::string_view text, size_t& pos, size_t max) noexcept {
    Values out;

    while (out.count < max) {
        const auto number = read_rad_fraction(text, pos);
        if (!number) {
            break;
        }

        out.value[out.count++] = number->value();
        if (pos >= text.size() || text[pos] != ',') {
            break;
        }

        ++pos;
    }

    return out;
}

enum class Effect {
    kRejected,
    kNone,
    kFilter
};

Effect set_values(FilterSwitch& f, const Values& v) noexcept {
    const float a = v.value[0];
    const float b = v.value[1];

    switch (f.kind) {
        case FilterKind::kCrop:
            f.x = to_int32(a);
            f.y = to_int32(b);
            f.width = to_uint32(std::max(0.0f, v.value[2]));
            f.height = to_uint32(std::max(0.0f, v.value[3]));

            return Effect::kFilter;
        case FilterKind::kScale:
        case FilterKind::kPointScale:
            f.scale_x = a;
            f.scale_y = b;

            return a != 0.0f || b != 0.0f ? Effect::kFilter : Effect::kRejected;
        case FilterKind::kPad:
            f.width = to_uint32(a);
            f.height = to_uint32(b);

            return a >= 0.0f && b >= 0.0f ? Effect::kFilter : Effect::kRejected;
        case FilterKind::kFlipH:
        case FilterKind::kFlipV:
        case FilterKind::kRotateLeft:
        case FilterKind::kRotateRight:
            return Effect::kFilter;
        case FilterKind::kDenoise:
            if (a < 0.0f || a > 1.0f || (v.count > 1 && (b < 1.0f || b > 8.0f))) {
                return Effect::kRejected;
            }

            f.value = a > 0.0f ? a : kDefaultDenoise;
            f.mode = v.count > 1 ? static_cast<uint32_t>(b) : 2u;

            return Effect::kFilter;
        case FilterKind::kTemporalDenoise:
            if (a < 0.0f || a > 1.0f) {
                return Effect::kRejected;
            }

            f.value = a > 0.0f ? a : kDefaultTemporalDenoise;

            return Effect::kFilter;
        case FilterKind::kDeinterlace: {
            if (a < 0.0f) {
                return Effect::kRejected;
            }

            f.mode = to_uint32(a) & 15u;
            const uint32_t field = f.mode & 7u;

            return field == 1u || field == 2u ? Effect::kFilter : Effect::kNone;
        }
        case FilterKind::kBrightness:
            f.value = a;
            f.value_end = v.count > 1 ? b : a;
            if (a < 0.0f || f.value_end < 0.0f) {
                return Effect::kRejected;
            }

            return a != 1.0f || f.value_end != 1.0f ? Effect::kFilter : Effect::kNone;
        case FilterKind::kSaturation:
            f.value = a;
            if (a < 0.0f) {
                return Effect::kRejected;
            }

            return a != 1.0f ? Effect::kFilter : Effect::kNone;
        case FilterKind::kGamma:
            f.value = a;

            return a > 0.0f && a != 1.0f ? Effect::kFilter : Effect::kNone;
        case FilterKind::kSmooth:
            f.value = a;

            return a > 0.0f ? Effect::kFilter : Effect::kNone;
        case FilterKind::kBlackClamp:
            f.value = std::min(1.0f, a);

            return a > 0.0f ? Effect::kFilter : Effect::kNone;
        case FilterKind::kContrast:
            f.value = std::min(0.499f, a);

            return a > 0.0f ? Effect::kFilter : Effect::kNone;
    }

    return Effect::kRejected;
}

}  // namespace

bool FilterSwitches::add_crop_field(char field, float value, bool at_end) {
    if (!at_end) {
        return false;
    }

    if (!crop_fields_) {
        crop_fields_ = filters_.size();
        filters_.emplace_back().kind = FilterKind::kCrop;
    }

    FilterSwitch& crop = filters_[*crop_fields_];
    const int32_t whole = to_int32(value);
    const auto size = static_cast<uint32_t>(std::max(0, whole));

    switch (field) {
        case 'X':
            crop.x = whole;
            break;
        case 'Y':
            crop.y = whole;
            break;
        case 'W':
            crop.width = size;
            break;
        default:
            crop.height = size;
            break;
    }

    return true;
}

bool FilterSwitches::add(std::string_view name, std::string_view text) {
    size_t pos = 0;
    if (name.size() == 1) {
        const char field = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
        const Values v = read_values(text, pos, 1);

        return std::string_view("XYWH").find(field) != std::string_view::npos && v.count == 1
            && add_crop_field(field, v.value[0], pos == text.size());
    }

    const auto* const entry = std::ranges::find_if(kFilterNames, [&](const FilterName& f) {
        return same_name(f.name, name);
    });
    if (entry == std::end(kFilterNames)) {
        return false;
    }

    const Values values = read_values(text, pos, entry->max_values);
    if (values.count < entry->min_values) {
        return false;
    }

    const std::string_view list = text.substr(pos);
    if (!list.empty() && !entry->takes_frames) {
        return false;
    }

    auto frames = FrameList::parse(list);
    if (!frames) {
        return false;
    }

    FilterSwitch filter;
    filter.kind = entry->kind == FilterKind::kScale && point_sampling_ ? FilterKind::kPointScale
                                                                       : entry->kind;
    filter.frames = std::move(*frames);

    const Effect effect = set_values(filter, values);
    if (filter.kind != FilterKind::kBrightness) {
        filter.value_end = filter.value;
    }
    if (effect == Effect::kFilter) {
        filters_.push_back(std::move(filter));
    }

    return effect != Effect::kRejected;
}

void FilterSwitches::use_point_sampling() noexcept {
    point_sampling_ = true;

    for (FilterSwitch& filter : filters_) {
        if (filter.kind == FilterKind::kScale) {
            filter.kind = FilterKind::kPointScale;
        }
    }
}

}  // namespace bink2
