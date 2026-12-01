#pragma once

#include "bink2/types.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <thread>

namespace bink2 {

// Token representing an in-flight batch of async worker jobs (supports wait with timeout).
struct AsyncJobBatch {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<uint32_t> remaining{0};
    std::atomic<bool> failed{false};
    Error first_error{};
    std::function<void()> on_finish;
    bool finish_ran{false};

    void mark_one_done() noexcept;
    void mark_failed(Error err) noexcept;

    // Wait up to `timeout_us` microseconds (`-1` = infinite, `0` = non-blocking poll).
    // Returns true if completed (and invokes `on_finish` exactly once), false if still running.
    [[nodiscard]] bool wait(int32_t timeout_us);
};

// Modern C++23 7-worker async thread pool mirroring Bink's async subsystem
// (`BinkStartAsyncThread`, `BinkRequestStopAsyncThread`, `BinkWaitStopAsyncThread`).
class AsyncPool {
public:
    AsyncPool() = default;
    ~AsyncPool();

    AsyncPool(const AsyncPool&) = delete;
    AsyncPool& operator=(const AsyncPool&) = delete;

    // Global default pool used by BinkDecoder / C API (lazy-initialized).
    static AsyncPool& instance() noexcept;

    // Starts worker thread `thread_num` (`0 .. kMaxAsyncThreads - 1`).
    [[nodiscard]] Expected<void> start_thread(uint32_t thread_num);

    // Requests stop of worker thread `thread_num`.
    [[nodiscard]] Expected<void> request_stop_thread(uint32_t thread_num);

    // Waits until worker thread `thread_num` finishes stopping and joins it.
    [[nodiscard]] Expected<void> wait_stop_thread(uint32_t thread_num);

    [[nodiscard]] Expected<void> request_stop_threads(std::span<const uint32_t> thread_nums);
    [[nodiscard]] Expected<void> wait_stop_threads(std::span<const uint32_t> thread_nums);

    // Stops and joins all active worker threads.
    void stop_all();

    [[nodiscard]] bool is_running(uint32_t thread_num) const noexcept;

    // Submits a task to worker `thread_num` belonging to `batch`.
    [[nodiscard]] Expected<void> submit(uint32_t thread_num,
                                        std::shared_ptr<AsyncJobBatch> batch,
                                        std::function<void()> work);

private:
    struct Worker {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::pair<std::shared_ptr<AsyncJobBatch>, std::function<void()>>> queue;
        std::jthread thread;
        std::atomic<bool> active{false};
        std::atomic<bool> stop_requested{false};
    };

    void worker_loop(uint32_t idx);

    std::array<Worker, kMaxAsyncThreads> workers_{};
};

} // namespace bink2
