#pragma once

#include "bink2/video/frame_list.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace bink2 {

enum class FilterKind : uint8_t {
    kCrop,
    kScale,
    kPointScale,
    kPad,
    kFlipH,
    kFlipV,
    kRotateLeft,
    kRotateRight,
    kSmooth,
    kDenoise,
    kTemporalDenoise,
    kDeinterlace,
    kGamma,
    kBlackClamp,
    kContrast,
    kBrightness,
    kSaturation,
};

struct FilterSwitch {
    FilterKind kind{FilterKind::kGamma};
    int32_t x{0}, y{0};            // crop
    uint32_t width{0}, height{0};  // crop and pad; 0 keeps the size
    float scale_x{0.0f}, scale_y{0.0f};

    float value{1.0f};      // percentage of /Smooth, otherwise strength or factor
    float value_end{1.0f};  // where /Brightness ends on the last frame of its range
    uint32_t mode{0};       // denoise radius or deinterlace flags

    FrameList frames;
};

// RAD's picture filter switches. They run in command-line order.
class FilterSwitches {
public:
    // Adds /<name><text>, e.g. "Smooth" and "30(2-8)". Values that change
    // nothing add no filter. False when RAD rejects the switch.
    [[nodiscard]] bool add(std::string_view name, std::string_view text);

    // /PointSample turns every /Scale into /PointScale.
    void use_point_sampling() noexcept;

    [[nodiscard]] const std::vector<FilterSwitch>& filters() const noexcept {
        return filters_;
    }

private:
    [[nodiscard]] bool add_crop_field(char field, float value, bool at_end);

    std::vector<FilterSwitch> filters_;
    std::optional<size_t> crop_fields_;  // the one crop /X, /Y, /W and /H share
    bool point_sampling_{false};
};

}  // namespace bink2
