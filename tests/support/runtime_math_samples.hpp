// Hashes of what the functions of runtime_math.hpp return for many arguments. The
// unit test takes them of our functions, record_runtime_math.cpp of the functions
// in Wine's ucrtbase.dll.
#pragma once

#include <array>
#include <cstdint>
#include <cstring>

namespace math_samples {

struct Functions {
    double (*exp)(double);
    double (*log)(double);
    double (*log10)(double);
    double (*pow)(double, double);
    double (*sin)(double);
    double (*cos)(double);
    double (*tan)(double);
    double (*atan2)(double, double);
    float (*expf)(float);
    float (*powf)(float, float);
};

constexpr std::array<const char*, 16> kNames{
    "exp",        "exp, large", "log",        "log, near one",
    "log10",      "pow(2, x)",  "pow(10, x)", "pow",
    "pow, large", "sin",        "cos",        "tan",
    "atan2",      "expf",       "powf",       "powf, dark",
};

class Samples {
public:
    [[nodiscard]] double uniform(double low, double high) {
        state_ ^= state_ << 13;
        state_ ^= state_ >> 7;
        state_ ^= state_ << 17;

        return low + (high - low) * (static_cast<double>(state_ >> 11) / 9007199254740992.0);
    }

    [[nodiscard]] float uniform_float(double low, double high) {
        return static_cast<float>(uniform(low, high));
    }

    template<typename T> void add(T result) {
        unsigned char bytes[sizeof(T)];
        std::memcpy(bytes, &result, sizeof(T));
        for (const unsigned char b : bytes) {
            hash_ = (hash_ ^ b) * 0x100000001b3u;
        }
    }

    [[nodiscard]] uint64_t hash() const {
        return hash_;
    }

private:
    uint64_t state_ = 88172645463325252u;
    uint64_t hash_ = 0xcbf29ce484222325u;
};

// In the order of kNames.
inline std::array<uint64_t, kNames.size()> hashes(const Functions& f) {
    constexpr int kCount = 200000;
    std::array<uint64_t, kNames.size()> out{};
    std::size_t next = 0;
    const auto take = [&](auto add_one) {
        Samples s;

        for (int i = 0; i < kCount; ++i) {
            add_one(s);
        }

        out[next++] = s.hash();
    };

    take([&](Samples& s) {
        s.add(f.exp(s.uniform(-20.0, 20.0)));
    });
    take([&](Samples& s) {
        s.add(f.exp(s.uniform(-760.0, 720.0)));
    });

    take([&](Samples& s) {
        s.add(f.log(s.uniform(0.0, 4.0)));
    });
    take([&](Samples& s) {
        s.add(f.log(s.uniform(0.93, 1.07)));
    });
    take([&](Samples& s) {
        s.add(f.log10(s.uniform(0.0, 100000.0)));
    });

    take([&](Samples& s) {
        s.add(f.pow(2.0, s.uniform(-16.0, 16.0)));
    });
    take([&](Samples& s) {
        s.add(f.pow(10.0, s.uniform(-7.0, 7.0)));
    });
    take([&](Samples& s) {
        const double x = s.uniform(0.0, 12.0);

        s.add(f.pow(x, s.uniform(-3.0, 3.0)));
    });
    take([&](Samples& s) {
        const double x = s.uniform(0.0, 1.0e6);

        s.add(f.pow(x, s.uniform(-60.0, 60.0)));
    });

    take([&](Samples& s) {
        s.add(f.sin(s.uniform(-100.0, 100.0)));
    });
    take([&](Samples& s) {
        s.add(f.cos(s.uniform(-100.0, 100.0)));
    });
    take([&](Samples& s) {
        s.add(f.tan(s.uniform(-100.0, 100.0)));
    });

    take([&](Samples& s) {
        const double y = s.uniform(-3.0, 3.0);

        s.add(f.atan2(y, s.uniform(-3.0, 3.0)));
    });

    take([&](Samples& s) {
        s.add(f.expf(s.uniform_float(-110.0, 90.0)));
    });

    take([&](Samples& s) {
        const float x = s.uniform_float(0.0, 2.0);

        s.add(f.powf(x, s.uniform_float(0.0, 80.0)));
    });
    take([&](Samples& s) {
        const float x = s.uniform_float(0.0, 1.0e-4);

        s.add(f.powf(x, s.uniform_float(0.0, 7.0)));
    });

    return out;
}

}  // namespace math_samples
