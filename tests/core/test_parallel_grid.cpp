// The threads of the encoders. That packets don't depend on them is checked here for
// whole frames, and for the corpora by tests/encoder/oracle.
#include "support/test_harness.hpp"
#include "bink2/encoder/encoder.hpp"
#include "core/parallel_grid.hpp"

#include <atomic>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace {

// Every cell depends on the ones to the left, above, and above to the left.
std::vector<uint32_t> mix_neighbours(
    const std::vector<bool>& starts_part,
    uint32_t columns,
    uint32_t threads) {
    std::vector<uint32_t> cells(starts_part.size() * columns);

    bink2::for_each_cell(starts_part, columns, threads, [&](uint32_t row, uint32_t column) {
        const size_t at = size_t{row} * columns + column;
        uint32_t v = 7u * row + column;

        if (column != 0) {
            v = v * 31u + cells[at - 1];
        }
        if (!starts_part[row]) {
            v = v * 37u + cells[at - columns];
            if (column != 0) {
                v = v * 41u + cells[at - columns - 1];
            }
        }

        cells[at] = v;
    });

    return cells;
}

}  // namespace

BINK2_TEST(parallel_grid_keeps_the_order) {
    std::vector<bool> starts_part(40, false);
    starts_part[0] = starts_part[13] = starts_part[14] = true;

    for (const uint32_t columns : {1u, 2u, 57u}) {
        const auto expected = mix_neighbours(starts_part, columns, 1);

        for (const uint32_t threads : {2u, 7u, 100u}) {
            for (int i = 0; i < 20; ++i) {
                CHECK(mix_neighbours(starts_part, columns, threads) == expected);
            }
        }
    }

    bink2::for_each_cell({}, 5, 4, [](uint32_t, uint32_t) {
        throw std::logic_error("there are no cells");
    });
}

BINK2_TEST(parallel_grid_passes_exceptions_on) {
    for (const uint32_t threads : {1u, 6u}) {
        std::atomic<uint32_t> done{0};
        bool is_caught = false;

        try {
            bink2::for_each_cell(
                std::vector<bool>(20, false),
                20,
                threads,
                [&](uint32_t row, uint32_t column) {
                    if (row == 3 && column == 5) {
                        throw std::runtime_error("no memory");
                    }

                    ++done;
                });
        } catch (const std::runtime_error&) {
            is_caught = true;
        }

        CHECK(is_caught);
        CHECK(done < 399);
    }
}

BINK2_TEST(parallel_grid_thread_count) {
    CHECK_EQ(bink2::threads_for(8, 4), 1u);
    CHECK_EQ(bink2::threads_for(8, 64), 4u);
    CHECK_EQ(bink2::threads_for(8, 100000), 8u);
    CHECK_EQ(bink2::threads_for(1, 100000), 1u);
    CHECK(bink2::threads_for(0, 100000) >= 1u);
}

BINK2_TEST(encoders_give_the_same_packets_with_threads) {
    constexpr uint32_t kWidth = 320;
    constexpr uint32_t kHeight = 272;

    // A pattern that moves, so that there are blocks of all kinds.
    const auto encode = [&](auto& encoder) {
        std::vector<std::vector<uint8_t>> packets;

        for (uint32_t frame = 0; frame < 3; ++frame) {
            std::vector<uint8_t> y(size_t{kWidth} * kHeight);
            std::vector<uint8_t> c(y.size() / 4);
            uint32_t noise = 12345u + frame;

            for (uint32_t i = 0; i < y.size(); ++i) {
                const uint32_t row = i / kWidth;
                const uint32_t column = i % kWidth + 3 * frame;

                noise = noise * 1664525u + 1013904223u;
                y[i] = static_cast<uint8_t>((row * column >> 5) + (row > 150 ? noise >> 27 : 0));
            }

            for (uint32_t i = 0; i < c.size(); ++i) {
                c[i] = static_cast<uint8_t>(i / kWidth + 90 + frame);
            }

            bink2::VideoFrameView view;
            view.y = {y.data(), kWidth, kHeight, kWidth};
            view.cr = view.cb = {c.data(), kWidth / 2, kHeight / 2, kWidth / 2};
            packets.push_back(encoder.encode_frame(view).value());
        }

        return packets;
    };
    const auto same_with_threads = [&]<typename Encoder>(auto options, Encoder) {
        options.threads = 1;
        const auto alone = Encoder::create(options, kWidth, kHeight).value();

        options.threads = 5;
        const auto together = Encoder::create(options, kWidth, kHeight).value();

        return encode(alone) == encode(together);
    };

    bink2::Bink1EncoderOptions one;
    one.quality_override = 0.5;

    bink2::Bink2EncoderOptions two;
    two.quality_override = 0.5;
    two.slice_count = 4;

    CHECK(same_with_threads(one, bink2::Bink1Encoder{}));
    CHECK(same_with_threads(two, bink2::Bink2Encoder{}));
}
