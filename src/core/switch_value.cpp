#include "bink2/core/switch_value.hpp"

#include <algorithm>
#include <numeric>

namespace bink2 {
namespace {

bool is_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

void reduce(uint32_t& num, uint32_t& den) noexcept {
    if (num == 0 || den == 0) {
        return;
    }

    const uint32_t divisor = std::gcd(num, den);
    num /= divisor;
    den /= divisor;
}

// digits[.digits] from pos on; both parts may be empty.
void read_number(std::string_view text, size_t& pos, uint32_t& num, uint32_t& den) noexcept {
    num = 0;
    den = 1;

    for (; pos < text.size() && is_digit(text[pos]); ++pos) {
        num = num * 10u + static_cast<uint32_t>(text[pos] - '0');
    }
    if (pos < text.size() && text[pos] == '.') {
        for (++pos; pos < text.size() && is_digit(text[pos]); ++pos) {
            num = num * 10u + static_cast<uint32_t>(text[pos] - '0');
            den *= 10u;
        }
    }

    reduce(num, den);
}

}  // namespace

std::optional<RadFraction> read_rad_fraction(std::string_view text, size_t& pos) noexcept {
    const bool negative = pos < text.size() && text[pos] == '-';
    size_t at = negative ? pos + 1 : pos;
    const size_t first_digit = at < text.size() && text[at] == '.' ? at + 1 : at;
    if (first_digit >= text.size() || !is_digit(text[first_digit])) {
        return std::nullopt;
    }

    uint32_t num;
    uint32_t den;
    read_number(text, at, num, den);
    if (at < text.size() && text[at] == ';') {
        ++at;
        if (at < text.size() && is_digit(text[at])) {
            uint32_t divisor_num;
            uint32_t divisor_den;
            read_number(text, at, divisor_num, divisor_den);
            num *= divisor_den;
            den *= divisor_num;
            reduce(num, den);
        }
    }
    pos = at;
    if (den == 0) {
        den = 1;
    }

    return RadFraction{static_cast<int32_t>(negative ? 0u - num : num), den};
}

std::optional<RadFraction> parse_rad_fraction(std::string_view text) noexcept {
    size_t pos = 0;
    const auto value = read_rad_fraction(text, pos);

    return pos == text.size() ? value : std::nullopt;
}

std::optional<int32_t> parse_rad_integer(std::string_view text) noexcept {
    // The C library's atol, for which a term may also start with a plus sign.
    const auto read_term = [](std::string_view s) {
        const bool negative = s.starts_with('-');
        if (negative || s.starts_with('+')) {
            s.remove_prefix(1);
        }

        int64_t value = 0;
        for (size_t i = 0; i < s.size() && is_digit(s[i]) && value <= INT32_MAX; ++i) {
            value = value * 10 + (s[i] - '0');
        }

        return static_cast<int32_t>(
            std::clamp<int64_t>(negative ? -value : value, INT32_MIN, INT32_MAX));
    };

    size_t pos = text.starts_with('-') ? 1 : 0;
    if (pos >= text.size() || !is_digit(text[pos])) {
        return std::nullopt;
    }

    uint32_t sum = 0;
    for (size_t term = 0;; term = ++pos) {
        while (pos < text.size() && is_digit(text[pos])) {
            ++pos;
        }

        sum += static_cast<uint32_t>(read_term(text.substr(term)));
        if (pos == text.size()) {
            return static_cast<int32_t>(sum);
        }
        if (text[pos] != '+') {
            return std::nullopt;
        }
    }
}

RadFrameRate rad_frame_rate(RadFraction value) noexcept {
    RadFrameRate rate{static_cast<uint32_t>(value.num), value.den};

    // RAD divides as integers, so values between -1 and 0 are not seen
    // as negative and give a huge rate. Divisors from 2^31 on are negative, too.
    const auto magnitude = [](int64_t v) {
        return static_cast<uint32_t>(v < 0 ? -v : v);
    };
    const int64_t num = value.num;
    const int64_t den = static_cast<int32_t>(value.den);
    if (den == 0) {
        return rate;
    }
    const int64_t whole = num / den;
    if (whole >= 0) {
        return rate;
    }

    rate.num = (whole >= -1500 ? 1000u : 100000u) * magnitude(den);
    rate.den = magnitude(num);

    return reduced_rate(rate);
}

RadFrameRate reduced_rate(RadFrameRate rate) noexcept {
    reduce(rate.num, rate.den);

    return rate;
}

}  // namespace bink2
