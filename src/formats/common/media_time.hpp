// The arithmetic of GStreamer's clock, on which the lengths of AVI and Y4M files depend.
#pragma once

#include <cstdint>

namespace bink2 {

inline constexpr uint64_t kSecond = 1'000'000'000;  // of GStreamer's clock
inline constexpr int64_t kTick = 100;               // of Media Foundation's clock, in the same unit

// a * b / c without overflow in between, rounded down.
[[nodiscard]] constexpr uint64_t scale(uint64_t a, uint64_t b, uint64_t c) noexcept {
    uint64_t quotient = 0;
    uint64_t rest = 0;
    const auto add = [&](uint64_t whole, uint64_t part) {
        quotient += whole;
        rest += part;
        if (rest >= c) {
            rest -= c;
            ++quotient;
        }
    };

    for (int bit = 63; bit >= 0; --bit) {
        add(quotient, rest);
        if ((a >> bit & 1) != 0) {
            add(b / c, b % c);
        }
    }

    return quotient;
}

}  // namespace bink2
