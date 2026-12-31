#include "support/test_harness.hpp"
#include "bink2/encoder/rate_switch.hpp"

#include <string>
#include <string_view>
#include <vector>

using bink2::RateClip;
using bink2::RateSwitches;

namespace {

bool accepts(std::string_view name, std::string_view text) {
    RateSwitches s;

    return s.add(name, text);
}

RateClip clip() {
    RateClip c;

    c.input_frames = 8;
    c.input_bytes = 80000;
    c.input_fps_num = c.fps_num = 10;
    c.automatic_rate = 50000;

    return c;
}

const std::vector<size_t> kFrames{0, 1, 2, 3, 4, 5, 6, 7};

}  // namespace

BINK2_TEST(rate_switch_limits) {
    CHECK(accepts("D", "0"));
    CHECK(accepts("D", "200"));
    CHECK(!accepts("D", "201"));
    CHECK(!accepts("D", "0.5"));
    CHECK(accepts("D", "1000"));
    CHECK(!accepts("DataRate", "50"));
    CHECK(accepts("DataRate", "1000.9(1-3)"));
    CHECK(!accepts("DataRate", "-1"));
    CHECK(!accepts("DataRate", "-2000"));
    CHECK(accepts("DataRate", "4294967294"));
    CHECK(!accepts("DataRate", "4294967295"));
    CHECK(accepts("PeakDataRate", "4294967295"));
    CHECK(accepts("PeakDataRate", "3000000000"));
    CHECK(accepts("KeyFrames", "3000000000"));
    CHECK(!accepts("DataRate", ""));
    CHECK(!accepts("DataRate", "2000,"));
    CHECK(accepts("DataRateAutomatic", ""));
    CHECK(accepts("DataRateByPercent", "200.9"));
    CHECK(!accepts("DataRateByPercent", "201"));
    CHECK(accepts("PeakDataRateMult", "10"));
    CHECK(!accepts("PeakDataRateMult", "10.1"));
    CHECK(!accepts("PeakDataRateMult", "0.9"));
    CHECK(!accepts("PeakDataRate", "999"));
    CHECK(accepts("KeyFrames", "(3;5)"));
    CHECK(!accepts("KeyFrames", "2.5"));
    CHECK(!accepts("KeyFrames", "(0)"));
}

BINK2_TEST(rate_switch_targets_follow_switch_order) {
    RateSwitches s;

    CHECK(s.add("D", "10000"));
    CHECK(s.add("DataRate", "20000(2-3)"));
    CHECK(s.add("DataRateByPercent", "50(3)"));
    CHECK(s.add("DataRateAutomatic", "(8)"));
    CHECK(s.add("PeakDataRate", "60000(1-2)"));
    CHECK(s.add("PeakDataRateMult", "1.5(2)"));

    const auto t = s.targets(clip(), kFrames);

    CHECK_EQ(t[0].rate, 10000u);
    CHECK_EQ(t[0].budget, 1000u);
    CHECK_EQ(t[0].peak, 6000u);
    CHECK_EQ(t[1].rate, 20000u);
    CHECK_EQ(t[1].peak, 3000u);   // the multiple replaces the peak rate
    CHECK_EQ(t[2].rate, 50000u);  // half of 80000 bytes in 0.8 s
    CHECK_EQ(t[3].peak, 3000u);
    CHECK_EQ(t[7].rate, 50000u);
}

BINK2_TEST(rate_switch_shorthands) {
    RateSwitches s;

    CHECK(s.add("d", "50"));
    CHECK(s.add("M", "2(1)"));
    CHECK(s.add("M", "70000(2)"));

    const auto t = s.targets(clip(), kFrames);

    CHECK_EQ(t[0].rate, 50000u);
    CHECK_EQ(t[0].peak, 10000u);
    CHECK_EQ(t[1].peak, 7000u);
}

// Rates from 2^31 on are negative numbers in RAD, which it then divides without
// a sign.
BINK2_TEST(rate_switch_huge_rates) {
    RateSwitches s;

    CHECK(s.add("DataRate", "3000000000(1)"));
    CHECK(s.add("DataRate", "4000000000(2)"));
    CHECK(s.add("PeakDataRate", "3000000000(3)"));

    const auto t = s.targets(clip(), kFrames);

    CHECK_EQ(t[0].budget, 2447483648u);
    CHECK_EQ(t[0].peak, 23826671u);
    CHECK_EQ(t[1].budget, 2547483648u);
    CHECK_EQ(t[1].peak, 2547483648u);
    CHECK_EQ(t[2].budget, 5000u);
    CHECK_EQ(t[2].peak, 5000u);
}

BINK2_TEST(rate_switch_key_frames) {
    RateSwitches s;

    CHECK(s.add("KeyFrames", "(3)"));
    CHECK(s.add("KeyFrames", "2(4-7)"));
    CHECK(s.key_frames(8, 10, 1) == (std::vector<uint8_t>{0, 0, 1, 1, 0, 1, 0, 0}));

    CHECK(s.add("KeyFrames", "4294967295(6-7)"));
    CHECK(s.key_frames(8, 10, 1) == (std::vector<uint8_t>{0, 0, 1, 1, 0, 1, 1, 0}));
}
