#include "support/test_harness.hpp"
#include "bink2/core/bit_writer.hpp"
#include "bink2/core/bitstream.hpp"

#include <array>
#include <cstdint>
#include <vector>

BINK2_TEST(bit_writer_matches_reader_for_every_width) {
    bink2::BitWriter writer;
    std::vector<uint32_t> expected;
    std::vector<uint32_t> widths;

    // Every width, including values with high bits set to catch missing masks.
    for (uint32_t n = 1; n <= 32; ++n) {
        const uint32_t value = 0xA5C3F00Du >> (32u - n);
        writer.write_bits(value, n);
        expected.push_back(value);
        widths.push_back(n);
    }

    writer.write_bit(true);
    writer.write_bit(false);
    expected.push_back(1);
    widths.push_back(1);
    expected.push_back(0);
    widths.push_back(1);

    const auto bytes = writer.finish(false);
    CHECK(bytes.size() % 4u == 0);

    bink2::BitReader reader(bytes);
    for (size_t i = 0; i < expected.size(); ++i) {
        CHECK_EQ(reader.read_bits(widths[i]), expected[i]);
    }
}

namespace {
uint32_t load_le32(const std::vector<uint8_t>& bytes) noexcept {
    return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8)
        | (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
}
}  // namespace

BINK2_TEST(bit_writer_alignment_controls_padding_bits) {
    bink2::BitWriter zeros;
    zeros.write_bits(0b101u, 3);
    zeros.align32(false);
    const auto zero_padded = zeros.finish();
    CHECK_EQ(zero_padded.size(), size_t{4});
    CHECK_EQ(load_le32(zero_padded), uint32_t{0x00000005u});

    bink2::BitWriter ones;
    ones.write_bits(0b101u, 3);
    ones.align32(true);
    const auto one_padded = ones.finish();
    CHECK_EQ(one_padded.size(), size_t{4});
    CHECK_EQ(load_le32(one_padded), uint32_t{0xFFFFFFFDu});

    // Aligning a complete word must not invent another word.
    bink2::BitWriter aligned;
    aligned.write_bits(0x12345678u, 32);
    aligned.align32(true);
    CHECK_EQ(aligned.finish().size(), size_t{4});
}

BINK2_TEST(bit_writer_is_little_endian_and_appendable) {
    bink2::BitWriter writer;
    writer.write_bits(0x11223344u, 32);
    const std::array<uint8_t, 3> tail = {0xDE, 0xAD, 0xBE};
    writer.append_bytes(tail);
    const auto bytes = writer.finish();

    CHECK_EQ(bytes.size(), size_t{7});
    CHECK_EQ(bytes[0], uint8_t{0x44});
    CHECK_EQ(bytes[1], uint8_t{0x33});
    CHECK_EQ(bytes[2], uint8_t{0x22});
    CHECK_EQ(bytes[3], uint8_t{0x11});
    CHECK_EQ(bytes[4], uint8_t{0xDE});
    CHECK_EQ(bytes[5], uint8_t{0xAD});
    CHECK_EQ(bytes[6], uint8_t{0xBE});
}

BINK2_TEST(bit_writer_randomized_roundtrip) {
    uint32_t state = 0xC0FFEE01u;
    auto next = [&]() noexcept {
        state = state * 1664525u + 1013904223u;

        return state;
    };

    for (int round = 0; round < 200; ++round) {
        bink2::BitWriter writer;
        std::vector<uint32_t> values;
        std::vector<uint32_t> widths;
        const uint32_t count = 1u + (next() % 128u);

        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t n = 1u + (next() % 32u);
            const uint32_t mask = (n == 32u) ? 0xFFFFFFFFu : ((uint32_t{1} << n) - 1u);
            const uint32_t value = next() & mask;
            writer.write_bits(value, n);
            values.push_back(value);
            widths.push_back(n);
        }

        const auto bytes = writer.finish((round & 1) != 0);

        bink2::BitReader reader(bytes);
        for (size_t i = 0; i < values.size(); ++i) {
            CHECK_EQ(reader.read_bits(widths[i]), values[i]);
        }

        // Padding, if any, is present but its value is a writer choice.
        while (!reader.eof()) {
            (void)reader.read_bit();
        }
    }
}
