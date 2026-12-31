#pragma once

#include <cstdint>
#include <limits>

// Conversions that cut off the fraction, towards zero.
// C++ leaves the result open when the number does not fit, but RAD's tools go on with
// the lowest value of the result type.
namespace bink2 {

// 64-bit result: numbers that do not fit give the lowest one.
[[nodiscard]] constexpr int64_t to_int64(double v) noexcept {
    return v >= -0x1p63 && v < 0x1p63 ? static_cast<int64_t>(v)
                                      : std::numeric_limits<int64_t>::min();
}

// 32-bit result: numbers that do not fit give the lowest one.
[[nodiscard]] constexpr int32_t to_int32(double v) noexcept {
    return v > -2147483649.0 && v < 2147483648.0 ? static_cast<int32_t>(v)
                                                 : std::numeric_limits<int32_t>::min();
}

// The way to an unsigned 32-bit number: the lower half of a 64-bit result.
[[nodiscard]] constexpr uint32_t to_uint32(double v) noexcept {
    return static_cast<uint32_t>(to_int64(v));
}

}  // namespace bink2
