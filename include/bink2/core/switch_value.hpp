#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace bink2 {

// The numbers RAD's command line reads after a switch: NUM or NUM;NUM, where the
// second number divides the first. Each NUM is digits[.digits], and a leading
// minus sign negates the whole value.
struct RadFraction {
    int32_t num{0};
    uint32_t den{1};

    [[nodiscard]] float value() const noexcept {
        return static_cast<float>(num) / static_cast<float>(den);
    }
};

// Reads such a number at pos and moves pos behind it; nullopt when none starts
// there. Values are 32-bit and wrap, as in RAD, and the fraction is reduced.
[[nodiscard]] std::optional<RadFraction> read_rad_fraction(
    std::string_view text,
    size_t& pos) noexcept;

// nullopt unless the whole text is such a number.
[[nodiscard]] std::optional<RadFraction> parse_rad_fraction(std::string_view text) noexcept;

// The value of RAD's integer switches: [-]digits, or a sum such as 200+70.
// nullopt unless the whole text is one. Each term is limited to 32 bits, and
// the sum wraps.
[[nodiscard]] std::optional<int32_t> parse_rad_integer(std::string_view text) noexcept;

struct RadFrameRate {
    uint32_t num{0};
    uint32_t den{1};
};

// The value of /ForceFrameRate or /AdjustFrameRate as a rate; num 0 means the
// switch has no effect. Negative values give the duration of a frame: down to
// -1500 in 1/1000 s, below that in 1/100000 s.
[[nodiscard]] RadFrameRate rad_frame_rate(RadFraction value) noexcept;

// In lowest terms, as RAD writes and uses the rate of every input.
[[nodiscard]] RadFrameRate reduced_rate(RadFrameRate rate) noexcept;

}  // namespace bink2
