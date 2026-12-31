#include "core/parallel_grid.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <system_error>
#include <thread>

namespace bink2 {

uint32_t threads_for(uint32_t wanted, size_t superblocks) noexcept {
    constexpr size_t kLeastWork = 16;  // starting a thread costs about as much as a few superblocks

    if (superblocks < 2 * kLeastWork) {
        return 1;
    }

    if (wanted == 0) {
        wanted = std::max(std::thread::hardware_concurrency(), 1u);
    }

    return static_cast<uint32_t>(std::min<size_t>(wanted, superblocks / kLeastWork));
}

void for_each_cell(
    const std::vector<bool>& starts_part,
    uint32_t columns,
    uint32_t threads,
    const std::function<void(uint32_t row, uint32_t column)>& work) {
    const auto rows = static_cast<uint32_t>(starts_part.size());
    threads = std::min(threads, rows);

    if (threads <= 1) {
        for (uint32_t row = 0; row < rows; ++row) {
            for (uint32_t column = 0; column < columns; ++column) {
                work(row, column);
            }
        }

        return;
    }

    std::vector<std::atomic<uint32_t>> done(rows);  // cells of each row
    std::atomic<uint32_t> next_row{0};
    std::atomic<bool> has_failed{false};
    std::exception_ptr failure;

    const auto run = [&] {
        for (uint32_t row = next_row++; row < rows; row = next_row++) {
            for (uint32_t column = 0; column < columns; ++column) {
                if (row != 0 && !starts_part[row]) {
                    for (uint32_t above = done[row - 1].load(std::memory_order_acquire);
                         above <= column;
                         above = done[row - 1].load(std::memory_order_acquire)) {
                        done[row - 1].wait(above, std::memory_order_acquire);
                    }
                }

                // After a failure the counters go on, so that nobody waits for ever.
                if (!has_failed.load(std::memory_order_relaxed)) {
                    try {
                        work(row, column);
                    } catch (...) {
                        if (!has_failed.exchange(true)) {
                            failure = std::current_exception();
                        }
                    }
                }

                done[row].store(column + 1, std::memory_order_release);
                done[row].notify_all();
            }
        }
    };

    {
        std::vector<std::jthread> others;
        others.reserve(threads - 1);

        try {
            while (others.size() < threads - 1) {
                others.emplace_back(run);
            }
        } catch (const std::system_error&) {
            // The ones that could be started are enough.
        }

        run();
    }

    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace bink2
