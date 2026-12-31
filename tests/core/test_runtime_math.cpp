#include "support/runtime_math_samples.hpp"
#include "support/test_harness.hpp"

#include "core/runtime_math.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>

namespace rt = bink2::runtime;

// RAD's files depend on the last bit of these functions, too rarely for the
// recorded clips to notice.
BINK2_TEST(runtime_math_is_that_of_wine) {
    // Printed by tests/encoder/oracle/record_runtime_math.cpp under Wine 10.0.
    constexpr std::array<uint64_t, math_samples::kNames.size()> kRecorded{
        0x26eb68730296e761,  // exp
        0xf07fcf7a5c770395,  // exp, large
        0x6113b04a0c16b7e8,  // log
        0x97709b0212445102,  // log, near one
        0x8ca1af47f978ba51,  // log10
        0xde405370874525c3,  // pow(2, x)
        0x66f45c56bb5f2b0a,  // pow(10, x)
        0x5ff66e69d698791b,  // pow
        0x6011ff8d2da2ae7a,  // pow, large
        0x68b3becd45b01ad3,  // sin
        0x8ecec9e46e326b59,  // cos
        0x5566e8f8979fc6da,  // tan
        0x7e7caef8ec3163df,  // atan2
        0xb398cd631781454e,  // expf
        0xbe36c10e790ec8cf,  // powf
        0x8dce39f3fe3d32cd,  // powf, dark
    };
    const auto ours = math_samples::hashes(
        {rt::exp,
         rt::log,
         rt::log10,
         rt::pow,
         rt::sin,
         rt::cos,
         rt::tan,
         rt::atan2,
         rt::expf,
         rt::powf});

    for (size_t i = 0; i < ours.size(); ++i) {
        if (ours[i] != kRecorded[i]) {
            std::printf("%s differs\n", math_samples::kNames[i]);
        }

        CHECK_EQ(ours[i], kRecorded[i]);
    }
}

BINK2_TEST(runtime_math_special_arguments) {
    constexpr double kInfinity = std::numeric_limits<double>::infinity();
    constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
    constexpr double kSmallest = std::numeric_limits<double>::denorm_min();
    constexpr double kLargest = std::numeric_limits<double>::max();
    constexpr float kInfinityF = std::numeric_limits<float>::infinity();
    constexpr float kNanF = std::numeric_limits<float>::quiet_NaN();
    const auto is_negative_zero = [](auto v) {
        return v == 0 && std::signbit(v);
    };

    CHECK(rt::exp(0.0) == 1.0);
    CHECK(rt::exp(-kInfinity) == 0.0);
    CHECK(rt::exp(1000.0) == kInfinity);
    CHECK(rt::exp(-1000.0) == 0.0);
    CHECK(rt::exp(-745.0) == kSmallest);
    CHECK(std::isnan(rt::exp(kNan)));

    CHECK(rt::log(1.0) == 0.0);
    CHECK(rt::log(0.0) == -kInfinity);
    CHECK(rt::log(kInfinity) == kInfinity);
    CHECK(rt::log(2.0) == 0x1.62e42fefa39efp-1);
    CHECK(rt::log(kSmallest) == -0x1.74385446d71c3p+9);
    CHECK(std::isnan(rt::log(-1.0)));
    CHECK(std::fabs(rt::log10(1000.0) - 3.0) < 1e-15);
    CHECK(rt::log10(0.0) == -kInfinity);
    CHECK(std::isnan(rt::log10(-1.0)));

    CHECK(rt::pow(0.0, 0.0) == 1.0);
    CHECK(rt::pow(kNan, 0.0) == 1.0);
    CHECK(rt::pow(1.0, kNan) == 1.0);
    CHECK(std::isnan(rt::pow(kNan, 1.0)));
    CHECK(rt::pow(0.0, -1.0) == kInfinity);
    CHECK(is_negative_zero(rt::pow(-0.0, 3.0)));
    CHECK(rt::pow(-2.0, 3.0) == -8.0);
    CHECK(rt::pow(-2.0, 2.0) == 4.0);
    CHECK(std::isnan(rt::pow(-2.0, 0.5)));
    CHECK(rt::pow(2.0, 1024.0) == kInfinity);
    CHECK(rt::pow(2.0, -1074.0) == kSmallest);
    CHECK(rt::pow(2.0, -1076.0) == 0.0);
    CHECK(rt::pow(0.5, kInfinity) == 0.0);
    CHECK(rt::pow(0.5, -kInfinity) == kInfinity);
    CHECK(rt::pow(kSmallest, 1.0) == kSmallest);
    CHECK(rt::pow(kLargest, 1.0) == kLargest);

    CHECK(is_negative_zero(rt::sin(-0.0)));
    CHECK(rt::cos(0.0) == 1.0);
    CHECK(is_negative_zero(rt::tan(-0.0)));
    CHECK(std::isnan(rt::sin(kInfinity)));
    CHECK(std::fabs(rt::sin(1.0e7) - 0.42054779319078249) < 1e-15);  // left to the C library
    CHECK(rt::atan2(0.0, -1.0) == 0x1.921fb54442d18p+1);
    CHECK(rt::atan2(-0.0, -1.0) == -0x1.921fb54442d18p+1);
    CHECK(rt::atan2(1.0, 0.0) == 0x1.921fb54442d18p+0);
    CHECK(is_negative_zero(rt::atan2(-1.0, kInfinity)));

    CHECK(rt::expf(-200.0f) == 0.0f);
    CHECK(rt::expf(200.0f) == kInfinityF);
    CHECK(rt::expf(0.0f) == 1.0f);
    CHECK(rt::powf(0.0f, 2.4f) == 0.0f);
    CHECK(rt::powf(2.0f, 128.0f) == kInfinityF);
    CHECK(rt::powf(2.0f, -149.0f) == std::numeric_limits<float>::denorm_min());
    CHECK(rt::powf(-2.0f, 3.0f) == -8.0f);
    CHECK(std::isnan(rt::powf(-2.0f, 0.5f)));
    CHECK(std::isnan(rt::powf(kNanF, 2.0f)));
}
