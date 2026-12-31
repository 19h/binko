#pragma once

// Random numbers that every standard library makes alike, unlike the
// distributions of <random>, and a hash for recording results.

#include <cstddef>
#include <cstdint>
#include <random>
#include <span>

class Random {
public:
    explicit Random(uint64_t seed)
        : engine_(seed) {
    }

    double uniform(double low, double high) {
        return low + (high - low) * (static_cast<double>(engine_() >> 11) * 0x1p-53);
    }

    // From 0 to n - 1.
    uint32_t below(uint32_t n) {
        return static_cast<uint32_t>((engine_() >> 32) * n >> 32);
    }

    int between(int low, int high) {
        return low + static_cast<int>(below(static_cast<uint32_t>(high - low + 1)));
    }

    bool chance(double p) {
        return uniform(0.0, 1.0) < p;
    }

    template<typename T, size_t N> T pick(const T (&values)[N]) {
        return values[below(N)];
    }

private:
    std::mt19937_64 engine_;
};

// FNV-1a.
class Hash {
public:
    void add(std::span<const uint8_t> bytes) {
        for (const uint8_t b : bytes) {
            value_ = (value_ ^ b) * 0x100000001b3u;
        }
    }

    void add(uint64_t number) {
        for (int i = 0; i < 8; ++i) {
            value_ = (value_ ^ (number >> (8 * i) & 0xFF)) * 0x100000001b3u;
        }
    }

    [[nodiscard]] uint64_t value() const {
        return value_;
    }

private:
    uint64_t value_{0xcbf29ce484222325u};
};
