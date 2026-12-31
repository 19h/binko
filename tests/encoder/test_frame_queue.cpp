#include "support/test_harness.hpp"
#include "encoder/frame_queue.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

// A reader that uses the same memory for each frame, of a clip whose frame `broken` can't
// be read.
struct Clip {
    std::vector<uint8_t> memory = std::vector<uint8_t>(16);
    std::vector<size_t> asked;
    size_t broken{1000};
    bool throws{false};

    bink2::FrameReader reader() {
        return [this](size_t index) -> bink2::Expected<bink2::VideoFrameView> {
            asked.push_back(index);
            if (index == broken) {
                if (throws) {
                    throw std::runtime_error("no memory");
                }
                return std::unexpected(bink2::Error{bink2::ErrorCode::IOError, "broken"});
            }

            std::fill(memory.begin(), memory.end(), static_cast<uint8_t>(index));
            bink2::VideoFrameView view;
            view.y = {memory.data(), 4, 4, 4};

            return view;
        };
    }
};

uint32_t weigh(
    size_t index,
    const bink2::VideoFrameView& frame,
    const bink2::VideoFrameView* previous) {
    return static_cast<uint32_t>(
        10000 * index + 100 * frame.y.data[15] + (previous != nullptr ? previous->y.data[0] : 99));
}

}  // namespace

BINK2_TEST(frame_queue_order_and_weights) {
    for (const bool use_thread : {false, true}) {
        for (int round = 0; round < 50; ++round) {
            Clip clip;
            const auto read = clip.reader();

            {
                bink2::FrameQueue queue(read, 9, weigh, use_thread);

                for (size_t i = 0; i < 9; ++i) {
                    const auto frame = queue.frame(i);

                    CHECK(frame.has_value());
                    CHECK_EQ(
                        queue.weight(i).value(),
                        i == 0 ? 99u : static_cast<uint32_t>(10000 * i + 100 * i + i - 1));
                    if (i + 1 < 9) {
                        CHECK_EQ(
                            queue.weight(i + 1).value(),
                            static_cast<uint32_t>(10100 * (i + 1) + i));
                    }
                    CHECK_EQ(static_cast<size_t>(frame->y.data[0]), i);  // still there
                }

                CHECK(!queue.frame(9).has_value());
            }

            CHECK((clip.asked == std::vector<size_t>{0, 1, 2, 3, 4, 5, 6, 7, 8}));
        }
    }
}

BINK2_TEST(frame_queue_errors_come_in_order) {
    for (const bool use_thread : {false, true}) {
        Clip clip;
        clip.broken = 2;
        const auto read = clip.reader();

        {
            bink2::FrameQueue queue(read, 9, {}, use_thread);

            CHECK_EQ(queue.weight(5).value(), 0u);
            CHECK_EQ(static_cast<int>(queue.frame(0)->y.data[0]), 0);
            CHECK_EQ(static_cast<int>(queue.frame(1)->y.data[0]), 1);

            for (int i = 0; i < 2; ++i) {
                const auto frame = queue.frame(2);

                CHECK(!frame.has_value());
                CHECK_EQ(frame.error().message, std::string("broken"));
            }
        }

        CHECK((clip.asked == std::vector<size_t>{0, 1, 2}));

        clip.throws = true;
        bink2::FrameQueue queue(read, 9, {}, use_thread);

        CHECK(queue.frame(1).has_value());  // skipping is allowed

        bool is_caught = false;
        try {
            (void)queue.frame(2);
        } catch (const std::runtime_error&) {
            is_caught = true;
        }

        CHECK(is_caught);
    }
}

BINK2_TEST(frame_queue_can_end_early) {
    for (const size_t used : {0u, 1u, 3u}) {
        Clip clip;
        const auto read = clip.reader();

        {
            bink2::FrameQueue queue(read, 100, weigh, true);

            for (size_t i = 0; i < used; ++i) {
                CHECK(queue.frame(i).has_value());
            }
        }

        CHECK(clip.asked.size() <= used + 2);
    }

    Clip clip;
    const auto read = clip.reader();
    bink2::FrameQueue empty(read, 0, weigh, true);

    CHECK(!empty.frame(0).has_value());
}
