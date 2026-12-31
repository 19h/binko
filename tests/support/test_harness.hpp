#pragma once

#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace bink2_test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;

    return tests;
}

inline int& failures() {
    static int f = 0;

    return f;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) {
        registry().push_back({name, std::move(fn)});
    }
};

#define BINK2_TEST(name)                                              \
    static void test_fn_##name();                                     \
    static ::bink2_test::Registrar reg_##name(#name, test_fn_##name); \
    static void test_fn_##name()

#define CHECK(cond)                                                 \
    do {                                                            \
        if (!(cond)) {                                              \
            ++::bink2_test::failures();                             \
            std::cerr << "  [FAIL] " << __FILE__ << ":" << __LINE__ \
                      << " CHECK(" #cond ") failed\n";              \
            return;                                                 \
        }                                                           \
    } while (0)

#define CHECK_EQ(a, b)                                                                           \
    do {                                                                                         \
        const auto _a = (a);                                                                     \
        const auto _b = (b);                                                                     \
        if (!(_a == _b)) {                                                                       \
            ++::bink2_test::failures();                                                          \
            std::cerr << "  [FAIL] " << __FILE__ << ":" << __LINE__                              \
                      << " CHECK_EQ(" #a ", " #b ") failed: got " << _a << " vs " << _b << "\n"; \
            return;                                                                              \
        }                                                                                        \
    } while (0)

// LSB-first 32-bit-word bitstream writer for constructing authoritative synthetic Bink 1 & 2
// streams.
class BitWriter {
public:
    void write_bits(uint32_t val, uint32_t nbits) {
        if (nbits == 0) {
            return;
        }

        const uint64_t masked =
            (nbits == 32) ? uint64_t(val) : (uint64_t(val) & ((1ULL << nbits) - 1ULL));

        buf_ |= masked << bits_in_buf_;
        bits_in_buf_ += nbits;

        while (bits_in_buf_ >= 32) {
            const uint32_t w = static_cast<uint32_t>(buf_ & 0xFFFFFFFFULL);
            append_u32(w);
            buf_ >>= 32;
            bits_in_buf_ -= 32;
        }
    }

    void write_bit(uint32_t b) {
        write_bits(b & 1u, 1);
    }

    void align32() {
        if (bits_in_buf_ > 0) {
            const uint32_t w = static_cast<uint32_t>(buf_ & 0xFFFFFFFFULL);
            append_u32(w);
            buf_ = 0;
            bits_in_buf_ = 0;
        }
    }

    void append_u32(uint32_t v) {
        const size_t pos = bytes_.size();

        bytes_.resize(pos + 4);
        std::memcpy(bytes_.data() + pos, &v, 4);
    }

    void append_bytes(const void* p, size_t n) {
        const size_t pos = bytes_.size();

        bytes_.resize(pos + n);
        std::memcpy(bytes_.data() + pos, p, n);
    }

    [[nodiscard]] const std::vector<uint8_t>& bytes() const noexcept {
        return bytes_;
    }

    [[nodiscard]] std::vector<uint8_t> finish() {
        align32();

        return bytes_;
    }

private:
    std::vector<uint8_t> bytes_;
    uint64_t buf_{0};
    uint32_t bits_in_buf_{0};
};

inline void append_le32(std::vector<uint8_t>& out, uint32_t v) {
    const size_t p = out.size();

    out.resize(p + 4);
    std::memcpy(out.data() + p, &v, 4);
}

inline void append_le16(std::vector<uint8_t>& out, int16_t v) {
    const size_t p = out.size();

    out.resize(p + 2);
    std::memcpy(out.data() + p, &v, 2);
}

}  // namespace bink2_test
