#include "support/test_harness.hpp"
#include "bink2/core/switch_value.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace {

std::string fraction(std::string_view text) {
    const auto v = bink2::parse_rad_fraction(text);

    return v ? std::to_string(v->num) + "/" + std::to_string(v->den) : "rejected";
}

// Rates RAD writes to the file header for /ForceFrameRate<text>.
std::string rate(std::string_view text) {
    const auto v = bink2::parse_rad_fraction(text);

    if (!v) {
        return "rejected";
    }

    const auto r = bink2::rad_frame_rate(*v);

    return std::to_string(r.num) + "/" + std::to_string(r.den);
}

}  // namespace

BINK2_TEST(switch_value_fractions) {
    CHECK_EQ(fraction("24"), std::string("24/1"));
    CHECK_EQ(fraction("29.97"), std::string("2997/100"));
    CHECK_EQ(fraction(".5"), std::string("1/2"));
    CHECK_EQ(fraction("30000;1001"), std::string("30000/1001"));
    CHECK_EQ(fraction("0.5;2"), std::string("1/4"));
    CHECK_EQ(fraction("24;"), std::string("24/1"));
    CHECK_EQ(fraction("24;0"), std::string("24/1"));
    CHECK_EQ(fraction("0;5"), std::string("0/5"));
    CHECK_EQ(fraction("-2.5"), std::string("-5/2"));
}

BINK2_TEST(switch_value_rejects_other_text) {
    for (const char* text :
         {"", "-", ".", "x", "24x", "24;x", "+5", "1e1", " 5", "5 ", "-.", "1.2.3"}) {
        CHECK_EQ(fraction(text), std::string("rejected"));
    }
}

// The numbers that RAD writes to the file header for /TrackID<text>.
BINK2_TEST(switch_value_integers) {
    const std::pair<const char*, int32_t> kValues[] = {
        {"0", 0},
        {"7", 7},
        {"-1", -1},
        {"007", 7},
        {"5+3", 8},
        {"-5+3", -2},
        {"1+2+3", 6},
        {"5+", 5},
        {"5++3", 11},
        {"5+++3", 11},  // a term may start with a plus sign
        {"2147483648", INT32_MAX},
        {"-2147483649", INT32_MIN},
        {"4294967296", INT32_MAX},
        {"99999999999999999999", INT32_MAX},
        {"2147483647+1", INT32_MIN},
    };

    for (const auto& [text, value] : kValues) {
        CHECK_EQ(bink2::parse_rad_integer(text).value_or(-99), value);
    }

    for (const char* text :
         {"", "-", "+5", "5+-3", "--5", "5-3", "5.0", "5x", "x5", "5+x", "1e1", "0x10"}) {
        CHECK(!bink2::parse_rad_integer(text).has_value());
    }
}

BINK2_TEST(switch_value_frame_rates) {
    CHECK_EQ(rate("23.976"), std::string("2997/125"));
    CHECK_EQ(rate("-1"), std::string("1000/1"));
    CHECK_EQ(rate("-33"), std::string("1000/33"));
    CHECK_EQ(rate("-2.5"), std::string("400/1"));
    CHECK_EQ(rate("-1500"), std::string("2/3"));
    CHECK_EQ(rate("-1501"), std::string("100000/1501"));
    CHECK_EQ(rate("-3000"), std::string("100/3"));
    CHECK_EQ(rate("-0.5"), std::string("4294967295/2"));
    CHECK_EQ(rate("0"), std::string("0/1"));

    // From 2^31 on, both numbers count as negative.
    CHECK_EQ(rate("2147483683;54783"), std::string("1183332704/2147483613"));
    CHECK_EQ(rate("1;4294967295"), std::string("1000/1"));
    CHECK_EQ(rate("1;2147483649"), std::string("1/2147483649"));
}
