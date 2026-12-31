// Ported from musl 1.2.5 (src/math), the source of the functions in Wine's
// ucrtbase, without its variants for processors with FMA.
//
// exp, log, pow, expf and powf:
//   Copyright (c) 2017-2018, Arm Limited.
//   SPDX-License-Identifier: MIT
//
// musl as a whole:
//   Copyright (c) 2005-2020 Rich Felker, et al.
//
//   Permission is hereby granted, free of charge, to any person obtaining
//   a copy of this software and associated documentation files (the
//   "Software"), to deal in the Software without restriction, including
//   without limitation the rights to use, copy, modify, merge, publish,
//   distribute, sublicense, and/or sell copies of the Software, and to
//   permit persons to whom the Software is furnished to do so, subject to
//   the following conditions:
//
//   The above copyright notice and this permission notice shall be
//   included in all copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
//   EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
//   MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
//   IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
//   CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
//   TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
//   SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
//
// sin, cos, tan, atan2 and log10, which musl has from FreeBSD:
//   Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.
//
//   Developed at SunSoft, a Sun Microsystems, Inc. business.
//   Permission to use, copy, modify, and distribute this
//   software is freely granted, provided that this notice
//   is preserved.

#include "core/runtime_math.hpp"

#include "core/runtime_math_tables.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

namespace bink2::runtime {

namespace {

constexpr double kInfinity = std::numeric_limits<double>::infinity();
constexpr uint64_t kInfinityBits = std::bit_cast<uint64_t>(kInfinity);
constexpr uint64_t kOneBits = std::bit_cast<uint64_t>(1.0);

constexpr double kLn2High = 0x1.62e42fefa38p-1;
constexpr double kLn2Low = 0x1.ef35793c7673p-45;

[[nodiscard]] uint64_t bits_of(double v) {
    return std::bit_cast<uint64_t>(v);
}

[[nodiscard]] uint32_t bits_of(float v) {
    return std::bit_cast<uint32_t>(v);
}

[[nodiscard]] double from_bits(uint64_t v) {
    return std::bit_cast<double>(v);
}

[[nodiscard]] uint32_t high_word(double v) {
    return static_cast<uint32_t>(bits_of(v) >> 32);
}

[[nodiscard]] double without_low_word(double v) {
    return from_bits(bits_of(v) & 0xffffffff00000000u);
}

// The sign and the exponent.
[[nodiscard]] constexpr uint32_t top12(double v) {
    return static_cast<uint32_t>(std::bit_cast<uint64_t>(v) >> 52);
}

// NaN, made as the C runtime makes it for an argument out of the function's domain.
[[nodiscard]] double invalid(double x) {
    const double difference = x - x;

    return std::isnan(x) ? x : difference / difference;
}

// scale * (1 + t) for a scale whose exponent is out of range, `k` being the
// exponent in steps of 1/128.
[[nodiscard]] double scaled_out_of_range(double t, uint64_t scale_bits, uint64_t k) {
    if ((k & 0x80000000u) == 0) {
        const double scale = from_bits(scale_bits - (uint64_t{1009} << 52));

        return 0x1p1009 * (scale + scale * t);
    }

    scale_bits += uint64_t{1022} << 52;
    const double scale = from_bits(scale_bits);
    double y = scale + scale * t;

    if (std::fabs(y) < 1.0) {
        // Round to the precision of the subnormal result first.
        const double one = y < 0.0 ? -1.0 : 1.0;
        double low = scale - y + scale * t;
        const double high = one + y;

        low = one - high + y + low;
        y = (high + low) - one;
        if (y == 0.0) {
            y = from_bits(scale_bits & 0x8000000000000000u);
        }
    }

    return 0x1p-1022 * y;
}

// exp(x + tail), negative if asked for.
[[nodiscard]] double exp_of_sum(double x, double tail, bool is_negative) {
    const uint32_t exponent = top12(x) & 0x7ff;
    bool is_out_of_range = false;

    if (exponent - top12(0x1p-54) >= top12(512.0) - top12(0x1p-54)) {
        if (exponent < top12(0x1p-54)) {
            return is_negative ? -(1.0 + x) : 1.0 + x;
        }

        if (exponent >= top12(1024.0)) {
            const double value = bits_of(x) >> 63 ? 0.0 : kInfinity;

            return is_negative ? -value : value;
        }

        is_out_of_range = true;
    }

    // x = k * ln2 / 128 + r
    constexpr double kShift = 0x1.8p+52;
    const double shifted = 0x1.71547652b82fep+7 * x + kShift;
    const uint64_t k = bits_of(shifted);
    const double kd = shifted - kShift;
    double r = x + kd * -0x1.62e42fefap-8 + kd * -0x1.cf79abc9e3b3ap-47;
    r += tail;
    const tables::Exp2Step& step = tables::kExp2[k % 128];
    const uint64_t scale_bits = step.bits + ((k + (is_negative ? uint64_t{0x800} << 7 : 0)) << 45);
    const double r2 = r * r;
    const double t = from_bits(step.tail) + r
        + r2 * (0x1.ffffffffffdbdp-2 + r * 0x1.555555555543cp-3)
        + r2 * r2 * (0x1.55555cf172b91p-5 + r * 0x1.1111167a4d017p-7);

    if (is_out_of_range) {
        return scaled_out_of_range(t, scale_bits, k);
    }

    const double scale = from_bits(scale_bits);

    return scale + scale * t;
}

struct Sum {
    double high;
    double low;
};

// log(x) in two parts, for the bits of a normal number or of a subnormal one that
// has been given a negative exponent.
[[nodiscard]] Sum log_for_pow(uint64_t x) {
    const uint64_t offset = x - 0x3fe6955500000000u;
    const tables::PowLogStep& step = tables::kPowLog[(offset >> 45) % 128];
    const double k = static_cast<double>(static_cast<int64_t>(offset) >> 52);
    const uint64_t z_bits = x - (offset & uint64_t{0xfff} << 52);
    const double z = from_bits(z_bits);

    const double z_high = from_bits((z_bits + (uint64_t{1} << 31)) & 0xffffffff00000000u);
    const double z_low = z - z_high;
    const double r_high = z_high * step.inverse - 1.0;
    const double r_low = z_low * step.inverse;
    const double r = r_high + r_low;

    const double t1 = k * kLn2High + step.log;
    const double t2 = t1 + r;
    const double low1 = k * kLn2Low + step.log_tail;
    const double low2 = t1 - t2 + r;

    const double ar = -0.5 * r;
    const double ar2 = r * ar;
    const double ar3 = r * ar2;
    const double ar_high = -0.5 * r_high;
    const double ar_high2 = r_high * ar_high;
    const double high = t2 + ar_high2;
    const double low3 = r_low * (ar + ar_high);
    const double low4 = t2 - high + ar_high2;
    const double p = ar3
        * (-0x1.555555555556p-1 + r * 0x1.0000000000006p-1
           + ar2
               * (0x1.999999959554ep-1 + r * -0x1.555555529a47ap-1
                  + ar2 * (-0x1.2495b9b4845e9p+0 + r * 0x1.0002b8b263fc3p+0)));
    const double low = low1 + low2 + low3 + low4 + p;
    const double y = high + low;

    return {y, high - y + low};
}

enum class Parity : uint8_t {
    kNotInteger,
    kOdd,
    kEven
};

[[nodiscard]] Parity parity(uint64_t bits) {
    const int exponent = static_cast<int>(bits >> 52 & 0x7ff);

    if (exponent < 0x3ff) {
        return Parity::kNotInteger;
    }

    if (exponent > 0x3ff + 52) {
        return Parity::kEven;
    }

    const uint64_t one = uint64_t{1} << (0x3ff + 52 - exponent);

    if (bits & (one - 1)) {
        return Parity::kNotInteger;
    }

    return bits & one ? Parity::kOdd : Parity::kEven;
}

[[nodiscard]] Parity parity(uint32_t bits) {
    const int exponent = static_cast<int>(bits >> 23 & 0xff);

    if (exponent < 0x7f) {
        return Parity::kNotInteger;
    }

    if (exponent > 0x7f + 23) {
        return Parity::kEven;
    }

    const uint32_t one = uint32_t{1} << (0x7f + 23 - exponent);

    if (bits & (one - 1)) {
        return Parity::kNotInteger;
    }

    return bits & one ? Parity::kOdd : Parity::kEven;
}

[[nodiscard]] bool is_zero_or_not_finite(uint64_t bits) {
    return 2 * bits - 1 >= 2 * kInfinityBits - 1;
}

[[nodiscard]] bool is_zero_or_not_finite(uint32_t bits) {
    return 2 * bits - 1 >= 2 * 0x7f800000u - 1;
}

// x less the nearest multiple of pi/2, in two parts, and that multiple.
struct Reduced {
    Sum rest;
    int quadrant;
};

constexpr uint32_t kReducible = 0x413921fb;  // high word of 2^20 * pi / 2

[[nodiscard]] Reduced less_multiple(double x, int n) {
    const double z = x - n * 1.57079632673412561417e+00;
    const double tail = n * 6.07710050650619224932e-11;
    const double high = z - tail;

    return {{high, (z - high) - tail}, n};
}

[[nodiscard]] Reduced reduce(double x) {
    const uint32_t top = high_word(x) & 0x7fffffff;
    const bool is_negative = high_word(x) >> 31 != 0;

    // Up to 9/4 pi, unless x is so close to a multiple that much would cancel.
    if (top <= 0x400f6a7a) {  // 5/4 pi
        if ((top & 0xfffff) != 0x921fb) {
            const int n = top <= 0x4002d97c ? 1 : 2;

            return less_multiple(x, is_negative ? -n : n);
        }
    } else if (top <= 0x401c463b) {
        const int n = top <= 0x4015fdbc ? 3 : 4;

        if (top != (n == 3 ? 0x4012d97cu : 0x401921fbu)) {
            return less_multiple(x, is_negative ? -n : n);
        }
    }

    constexpr double kToInteger = 1.5 / std::numeric_limits<double>::epsilon();
    constexpr double kQuarterPi = 0x1.921fb54442d18p-1;
    double multiple = x * 6.36619772367581382433e-01 + kToInteger - kToInteger;
    int n = static_cast<int>(multiple);
    double r = x - multiple * 1.57079632673412561417e+00;
    double w = multiple * 6.07710050650619224932e-11;

    if (r - w < -kQuarterPi || r - w > kQuarterPi) {
        const int step = r - w < 0.0 ? -1 : 1;

        n += step;
        multiple += step;
        r = x - multiple * 1.57079632673412561417e+00;
        w = multiple * 6.07710050650619224932e-11;
    }

    double high = r - w;
    const auto lost_bits = [&] {
        return static_cast<int>(top >> 20) - static_cast<int>(bits_of(high) >> 52 & 0x7ff);
    };

    if (lost_bits() > 16) {
        double t = r;
        w = multiple * 6.07710050630396597660e-11;
        r = t - w;
        w = multiple * 2.02226624879595063154e-21 - ((t - r) - w);
        high = r - w;

        if (lost_bits() > 49) {
            t = r;
            w = multiple * 2.02226624871116645580e-21;
            r = t - w;
            w = multiple * 8.47842766036889956997e-32 - ((t - r) - w);
            high = r - w;
        }
    }

    return {{high, (r - high) - w}, n};
}

// sin, cos and tan of x + y for an x up to pi/4.
[[nodiscard]] double sin_kernel(double x) {
    const double z = x * x;
    const double w = z * z;
    const double r = 8.33333333332248946124e-03
        + z * (-1.98412698298579493134e-04 + z * 2.75573137070700676789e-06)
        + z * w * (-2.50507602534068634195e-08 + z * 1.58969099521155010221e-10);
    const double v = z * x;

    return x + v * (-1.66666666666666324348e-01 + z * r);
}

[[nodiscard]] double sin_kernel(double x, double y) {
    const double z = x * x;
    const double w = z * z;
    const double r = 8.33333333332248946124e-03
        + z * (-1.98412698298579493134e-04 + z * 2.75573137070700676789e-06)
        + z * w * (-2.50507602534068634195e-08 + z * 1.58969099521155010221e-10);
    const double v = z * x;

    return x - ((z * (0.5 * y - v * r) - y) - v * -1.66666666666666324348e-01);
}

[[nodiscard]] double cos_kernel(double x, double y) {
    const double z = x * x;
    double w = z * z;
    const double r = z
            * (4.16666666666666019037e-02
               + z * (-1.38888888888741095749e-03 + z * 2.48015872894767294178e-05))
        + w * w
            * (-2.75573143513906633035e-07
               + z * (2.08757232129817482790e-09 + z * -1.13596475577881948265e-11));
    const double half = 0.5 * z;

    w = 1.0 - half;

    return w + (((1.0 - w) - half) + (z * r - x * y));
}

[[nodiscard]] double tan_kernel(double x, double y, bool is_odd) {
    const bool is_big = (high_word(x) & 0x7fffffff) >= 0x3fe59428;  // 0.6744
    const bool is_negative = high_word(x) >> 31 != 0;

    if (is_big) {
        if (is_negative) {
            x = -x;
            y = -y;
        }

        x = (7.85398163397448278999e-01 - x) + (3.06161699786838301793e-17 - y);
        y = 0.0;
    }

    const double z = x * x;
    const double w = z * z;
    double r = 1.33333333333201242699e-01
        + w
            * (2.18694882948595424599e-02
               + w
                   * (3.59207910759131235356e-03
                      + w
                          * (5.88041240820264096874e-04
                             + w
                                 * (7.81794442939557092300e-05
                                    + w * -1.85586374855275456654e-05))));
    const double v = z
        * (5.39682539762260521377e-02
           + w
               * (8.86323982359930005737e-03
                  + w
                      * (1.45620945432529025516e-03
                         + w
                             * (2.46463134818469906812e-04
                                + w
                                    * (7.14072491382608190305e-05
                                       + w * 2.59073051863633712884e-05)))));
    const double s = z * x;

    r = y + z * (s * (r + v) + y) + s * 3.33333333333334091986e-01;
    const double sum = x + r;

    if (is_big) {
        const double sign = is_odd ? -1.0 : 1.0;
        const double value = sign - 2.0 * (x + (r - sum * sum / (sum + sign)));

        return is_negative ? -value : value;
    }

    if (!is_odd) {
        return sum;
    }

    // -1 / (x + r)
    const double sum_high = without_low_word(sum);
    const double sum_low = r - (sum_high - x);
    const double a = -1.0 / sum;
    const double a_high = without_low_word(a);

    return a_high + a * (1.0 + a_high * sum_high + a_high * sum_low);
}

[[nodiscard]] double atan_of_magnitude(double x) {
    struct Base {
        double high;
        double low;
    };

    constexpr Base kAtanInfinity{1.57079632679489655800e+00, 6.12323399573676603587e-17};
    const uint32_t top = high_word(x);

    if (top >= 0x44100000) {
        return kAtanInfinity.high + 0x1p-120;  // 2^66
    }

    if (top < 0x3e400000) {
        return x;  // 2^-27
    }

    Base base{};
    const bool is_small = top < 0x3fdc0000;  // 7/16

    if (is_small) {
    } else if (top < 0x3fe60000) {  // 11/16
        base = {4.63647609000806093515e-01, 2.26987774529616870924e-17};
        x = (2.0 * x - 1.0) / (2.0 + x);
    } else if (top < 0x3ff30000) {  // 19/16
        base = {7.85398163397448278999e-01, 3.06161699786838301793e-17};
        x = (x - 1.0) / (x + 1.0);
    } else if (top < 0x40038000) {  // 39/16
        base = {9.82793723247329054082e-01, 1.39033110312309984516e-17};
        x = (x - 1.5) / (1.0 + 1.5 * x);
    } else {
        base = kAtanInfinity;
        x = -1.0 / x;
    }

    const double z = x * x;
    const double w = z * z;
    const double s1 = z
        * (3.33333333333329318027e-01
           + w
               * (1.42857142725034663711e-01
                  + w
                      * (9.09088713343650656196e-02
                         + w
                             * (6.66107313738753120669e-02
                                + w
                                    * (4.97687799461593236017e-02
                                       + w * 1.62858201153657823623e-02)))));
    const double s2 = w
        * (-1.99999999998764832476e-01
           + w
               * (-1.11111104054623557880e-01
                  + w
                      * (-7.69187620504482999495e-02
                         + w * (-5.83357013379057348645e-02 + w * -3.65315727442169155270e-02))));

    if (is_small) {
        return x - x * (s1 + s2);
    }

    return base.high - (x * (s1 + s2) - base.low - x);
}

// exp2(k + r) = 2^k * (1 + polynomial(r)), k in steps of 1/32.
[[nodiscard]] float exp2_scaled(
    uint64_t k,
    uint64_t sign_bias,
    double r,
    double c0,
    double c1,
    double c2) {
    const double scale = from_bits(tables::kExp2[k % 32 * 4].bits + ((k + sign_bias) << 47));
    const double z = c0 * r + c1;
    const double r2 = r * r;
    double y = c2 * r + 1.0;

    y = z * r2 + y;
    y = y * scale;

    return static_cast<float>(y);
}

}  // namespace

double exp(double x) noexcept {
    if (std::isnan(x)) {
        return 1.0 + x;
    }

    return exp_of_sum(x, 0.0, false);
}

double log(double x) noexcept {
    uint64_t bits = bits_of(x);
    constexpr uint64_t kNearOne = std::bit_cast<uint64_t>(1.0 - 0x1p-4);

    if (bits - kNearOne < std::bit_cast<uint64_t>(1.0 + 0x1.09p-4) - kNearOne) {
        if (bits == kOneBits) {
            return 0.0;
        }

        const double r = x - 1.0;
        const double r2 = r * r;
        const double r3 = r * r2;
        double y = r3
            * (0x1.5555555555577p-2 + r * -0x1.ffffffffffdcbp-3 + r2 * 0x1.999999995dd0cp-3
               + r3
                   * (-0x1.55555556745a7p-3 + r * 0x1.24924a344de3p-3 + r2 * -0x1.fffffa4423d65p-4
                      + r3
                          * (0x1.c7184282ad6cap-4 + r * -0x1.999eb43b068ffp-4
                             + r2 * 0x1.78182f7afd085p-4 + r3 * -0x1.5521375d145cdp-4)));

        double w = r * 0x1p27;
        const double r_high = r + w - w;
        const double r_low = r - r_high;

        w = r_high * r_high * -0.5;
        const double high = r + w;
        double low = r - high + w;

        low += -0.5 * r_low * (r_high + r);
        y += low;
        y += high;

        return y;
    }

    const uint32_t top = static_cast<uint32_t>(bits >> 48);

    if (top - 0x0010 >= 0x7ff0 - 0x0010) {
        if (bits * 2 == 0) {
            return -kInfinity;
        }

        if (bits == kInfinityBits) {
            return x;
        }

        if ((top & 0x8000) != 0 || (top & 0x7ff0) == 0x7ff0) {
            return invalid(x);
        }

        bits = bits_of(x * 0x1p52) - (uint64_t{52} << 52);  // subnormal
    }

    const uint64_t offset = bits - 0x3fe6000000000000u;
    const tables::LogStep& step = tables::kLog[(offset >> 45) % 128];
    const double k = static_cast<double>(static_cast<int64_t>(offset) >> 52);
    const double z = from_bits(bits - (offset & uint64_t{0xfff} << 52));
    const double r = (z - step.c - step.c_tail) * step.inverse;
    const double w = k * kLn2High + step.log;
    const double high = w + r;
    const double low = w - high + r + k * kLn2Low;
    const double r2 = r * r;

    return low + r2 * -0x1.0000000000001p-1
        + r * r2
        * (0x1.555555551305bp-2 + r * -0x1.fffffffeb459p-3
           + r2 * (0x1.999b324f10111p-3 + r * -0x1.55575e506c89fp-3))
        + high;
}

double log10(double x) noexcept {
    uint64_t bits = bits_of(x);
    int k = 0;

    if (bits * 2 == 0) {
        return -kInfinity;
    }

    if (bits >> 63) {
        return invalid(x);
    }

    if (bits >= kInfinityBits) {
        return x;
    }

    if (bits == kOneBits) {
        return 0.0;
    }

    if (bits >> 52 == 0) {
        k = -54;
        bits = bits_of(x * 0x1p54);
    }

    // x in [sqrt(2) / 2, sqrt(2)]
    uint32_t top = static_cast<uint32_t>(bits >> 32) + (0x3ff00000 - 0x3fe6a09e);
    k += static_cast<int>(top >> 20) - 0x3ff;
    top = (top & 0xfffff) + 0x3fe6a09e;
    const double f = from_bits(uint64_t{top} << 32 | (bits & 0xffffffff)) - 1.0;

    const double half_square = 0.5 * f * f;
    const double s = f / (2.0 + f);
    const double z = s * s;
    const double w = z * z;
    const double t1 = w
        * (3.999999999940941908e-01
           + w * (2.222219843214978396e-01 + w * 1.531383769920937332e-01));
    const double t2 = z
        * (6.666666666666735130e-01
           + w
               * (2.857142874366239149e-01
                  + w * (1.818357216161805012e-01 + w * 1.479819860511658591e-01)));
    const double r = t2 + t1;

    const double high = without_low_word(f - half_square);
    const double low = f - high - half_square + s * (half_square + r);
    const double value_high = high * 4.34294481878168880939e-01;
    const double dk = k;
    const double y = dk * 3.01029995663611771306e-01;
    double value_low = dk * 3.69423907715893078616e-13 + (low + high) * 2.50829467116452752298e-11
        + low * 4.34294481878168880939e-01;

    const double sum = y + value_high;
    value_low += (y - sum) + value_high;

    return value_low + sum;
}

double pow(double x, double y) noexcept {
    uint64_t x_bits = bits_of(x);
    const uint64_t y_bits = bits_of(y);
    bool is_negative = false;

    if (is_zero_or_not_finite(y_bits)) {
        if (2 * y_bits == 0 || x_bits == kOneBits) {
            return 1.0;
        }

        if (std::isnan(x) || std::isnan(y)) {
            return x + y;
        }

        if (2 * x_bits == 2 * kOneBits) {
            return 1.0;
        }

        return (2 * x_bits < 2 * kOneBits) == (y > 0.0) ? 0.0 : kInfinity;
    }

    if (is_zero_or_not_finite(x_bits)) {
        double square = x * x;

        if (x_bits >> 63 && parity(y_bits) == Parity::kOdd) {
            square = -square;
        }

        return y_bits >> 63 ? 1.0 / square : square;
    }

    if (x_bits >> 63) {
        const Parity kind = parity(y_bits);

        if (kind == Parity::kNotInteger) {
            return invalid(x);
        }

        is_negative = kind == Parity::kOdd;
        x_bits &= 0x7fffffffffffffff;
    }

    const uint32_t y_exponent = top12(y) & 0x7ff;

    if (y_exponent < 0x3be || y_exponent >= 0x43e) {
        // The result is next to one, or infinite or zero.
        if (x_bits == kOneBits) {
            return 1.0;
        }

        if (y_exponent < 0x3be) {
            return x_bits > kOneBits ? 1.0 + y : 1.0 - y;
        }

        return (x_bits > kOneBits) == (y > 0.0) ? kInfinity : 0.0;
    }

    if (x_bits >> 52 == 0) {  // subnormal
        x_bits = (bits_of(x * 0x1p52) & 0x7fffffffffffffff) - (uint64_t{52} << 52);
    }

    const Sum log = log_for_pow(x_bits);
    const double y_high = from_bits(y_bits & ~uint64_t{0} << 27);
    const double y_low = y - y_high;
    const double log_high = from_bits(bits_of(log.high) & ~uint64_t{0} << 27);
    const double log_low = log.high - log_high + log.low;

    return exp_of_sum(y_high * log_high, y_low * log_high + y * log_low, is_negative);
}

double sin(double x) noexcept {
    const uint32_t top = high_word(x) & 0x7fffffff;

    if (top <= 0x3fe921fb) {
        return top < 0x3e500000 ? x : sin_kernel(x);
    }

    if (top >= kReducible) {
        return std::sin(x);
    }

    const Reduced r = reduce(x);

    switch (r.quadrant & 3) {
        case 0:
            return sin_kernel(r.rest.high, r.rest.low);
        case 1:
            return cos_kernel(r.rest.high, r.rest.low);
        case 2:
            return -sin_kernel(r.rest.high, r.rest.low);
        default:
            return -cos_kernel(r.rest.high, r.rest.low);
    }
}

double cos(double x) noexcept {
    const uint32_t top = high_word(x) & 0x7fffffff;

    if (top <= 0x3fe921fb) {
        return top < 0x3e46a09e ? 1.0 : cos_kernel(x, 0.0);
    }

    if (top >= kReducible) {
        return std::cos(x);
    }

    const Reduced r = reduce(x);

    switch (r.quadrant & 3) {
        case 0:
            return cos_kernel(r.rest.high, r.rest.low);
        case 1:
            return -sin_kernel(r.rest.high, r.rest.low);
        case 2:
            return -cos_kernel(r.rest.high, r.rest.low);
        default:
            return sin_kernel(r.rest.high, r.rest.low);
    }
}

double tan(double x) noexcept {
    const uint32_t top = high_word(x) & 0x7fffffff;

    if (top <= 0x3fe921fb) {
        return top < 0x3e400000 ? x : tan_kernel(x, 0.0, false);
    }

    if (top >= kReducible) {
        return std::tan(x);
    }

    const Reduced r = reduce(x);

    return tan_kernel(r.rest.high, r.rest.low, (r.quadrant & 1) != 0);
}

double atan2(double y, double x) noexcept {
    constexpr double kPi = 3.1415926535897931160e+00;
    constexpr double kPiLow = 1.2246467991473531772e-16;

    if (std::isnan(x) || std::isnan(y)) {
        return x + y;
    }

    const bool is_left = std::signbit(x);
    const auto with_sign = [&](double v) {
        return std::signbit(y) ? -v : v;
    };

    if (y == 0.0) {
        return is_left ? with_sign(kPi) : y;
    }

    if (x == 0.0) {
        return with_sign(kPi / 2);
    }

    if (std::isinf(x)) {
        if (std::isinf(y)) {
            return with_sign(is_left ? 3 * kPi / 4 : kPi / 4);
        }

        return with_sign(is_left ? kPi : 0.0);
    }

    const uint32_t x_top = high_word(x) & 0x7fffffff;
    const uint32_t y_top = high_word(y) & 0x7fffffff;

    if (x_top + (64u << 20) < y_top || std::isinf(y)) {
        return with_sign(kPi / 2);
    }

    const double z =
        is_left && y_top + (64u << 20) < x_top ? 0.0 : atan_of_magnitude(std::fabs(y / x));

    return with_sign(is_left ? kPi - (z - kPiLow) : z);
}

float expf(float x) noexcept {
    if (std::isnan(x)) {
        return x + x;
    }

    if (x > 0x1.62e42ep6f) {
        return std::numeric_limits<float>::infinity();
    }

    if (x < -0x1.9fe368p6f) {
        return 0.0f;
    }

    constexpr double kShift = 0x1.8p+52;
    const double z = 0x1.71547652b82fep+5 * static_cast<double>(x);
    const double shifted = z + kShift;

    return exp2_scaled(
        bits_of(shifted),
        0,
        z - (shifted - kShift),
        0x1.c6af84b912394p-20,
        0x1.ebfce50fac4f3p-13,
        0x1.62e42ff0c52d6p-6);
}

float powf(float x, float y) noexcept {
    constexpr uint32_t kOne = std::bit_cast<uint32_t>(1.0f);
    uint32_t x_bits = bits_of(x);
    const uint32_t y_bits = bits_of(y);
    bool is_negative = false;

    if (is_zero_or_not_finite(y_bits)) {
        if (2 * y_bits == 0 || x_bits == kOne) {
            return 1.0f;
        }

        if (std::isnan(x) || std::isnan(y)) {
            return x + y;
        }

        if (2 * x_bits == 2 * kOne) {
            return 1.0f;
        }

        return (2 * x_bits < 2 * kOne) == (y > 0.0f) ? 0.0f
                                                     : std::numeric_limits<float>::infinity();
    }

    if (is_zero_or_not_finite(x_bits)) {
        float square = x * x;

        if (x_bits >> 31 && parity(y_bits) == Parity::kOdd) {
            square = -square;
        }

        return y_bits >> 31 ? 1.0f / square : square;
    }

    if (x_bits >> 31) {
        const Parity kind = parity(y_bits);

        if (kind == Parity::kNotInteger) {
            return static_cast<float>(invalid(static_cast<double>(x)));
        }

        is_negative = kind == Parity::kOdd;
        x_bits &= 0x7fffffff;
    }

    if (x_bits < 0x00800000) {  // subnormal
        x_bits = (bits_of(x * 0x1p23f) & 0x7fffffff) - (23u << 23);
    }

    // log2(x)
    const uint32_t offset = x_bits - 0x3f330000;
    const tables::PowfLogStep& step = tables::kPowfLog[(offset >> 19) % 16];
    const uint32_t top = offset & 0xff800000;
    const double z = static_cast<double>(std::bit_cast<float>(x_bits - top));
    double r = z * step.inverse - 1.0;
    const double y0 = step.log2 + static_cast<double>(static_cast<int32_t>(top) >> 23);
    const double r2 = r * r;
    double log2 = 0x1.27616c9496e0bp-2 * r + -0x1.71969a075c67ap-2;
    const double p = 0x1.ec70a6ca7baddp-2 * r + -0x1.7154748bef6c8p-1;
    const double r4 = r2 * r2;
    double q = 0x1.71547652ab82bp+0 * r + y0;

    q = p * r2 + q;
    log2 = log2 * r4 + q;

    const double exponent = static_cast<double>(y) * log2;

    if (exponent > 0x1.fffffffd1d571p+6) {
        constexpr float kFloatInfinity = std::numeric_limits<float>::infinity();

        return is_negative ? -kFloatInfinity : kFloatInfinity;
    }

    if (exponent <= -150.0) {
        return is_negative ? -0.0f : 0.0f;
    }

    constexpr double kShift = 0x1.8p+47;
    const double shifted = exponent + kShift;
    r = exponent - (shifted - kShift);

    return exp2_scaled(
        bits_of(shifted),
        is_negative ? uint64_t{1} << 16 : 0,
        r,
        0x1.c6af84b912394p-5,
        0x1.ebfce50fac4f3p-3,
        0x1.62e42ff0c52d6p-1);
}

}  // namespace bink2::runtime
