#include "bink2/core/async_pool.hpp"

#include <chrono>

namespace bink2 {

void AsyncJobBatch::mark_one_done() noexcept {
    if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        std::lock_guard<std::mutex> lock(mutex);
        cv.notify_all();
    }
}

void AsyncJobBatch::mark_failed(Error err) noexcept {
    bool expected = false;

    if (failed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        std::lock_guard<std::mutex> lock(mutex);
        first_error = std::move(err);
    }
}

bool AsyncJobBatch::wait(int32_t timeout_us) {
    auto finish_if_ready = [&]() -> bool {
        if (remaining.load(std::memory_order_acquire) != 0) {
            return false;
        }

        std::lock_guard<std::mutex> lock(mutex);
        if (!finish_ran) {
            finish_ran = true;
            if (on_finish) {
                on_finish();
            }
        }

        return true;
    };

    if (finish_if_ready()) {
        return true;
    }
    if (timeout_us == 0) {
        return false;
    }

    std::unique_lock<std::mutex> lock(mutex);
    if (timeout_us < 0) {
        cv.wait(lock, [&]() {
            return remaining.load(std::memory_order_acquire) == 0;
        });
    } else {
        const bool done = cv.wait_for(lock, std::chrono::microseconds(timeout_us), [&]() {
            return remaining.load(std::memory_order_acquire) == 0;
        });
        if (!done) {
            return false;
        }
    }

    if (!finish_ran) {
        finish_ran = true;
        if (on_finish) {
            on_finish();
        }
    }

    return true;
}

AsyncPool::~AsyncPool() {
    stop_all();
}

AsyncPool& AsyncPool::instance() noexcept {
    static AsyncPool pool;

    return pool;
}

Expected<void> AsyncPool::start_thread(uint32_t thread_num) {
    if (thread_num >= kMaxAsyncThreads) {
        return std::unexpected(Error{ErrorCode::AsyncOutOfRange, "Out of range thread number."});
    }

    Worker& w = workers_[thread_num];
    std::lock_guard<std::mutex> lock(w.mutex);

    if (w.active.load(std::memory_order_acquire)) {
        return std::unexpected(
            Error{ErrorCode::AsyncAlreadyStarted, "Already loaded on this thread number."});
    }

    w.stop_requested.store(false, std::memory_order_release);
    w.active.store(true, std::memory_order_release);
    w.thread = std::jthread([this, thread_num]() {
        worker_loop(thread_num);
    });

    return {};
}

Expected<void> AsyncPool::request_stop_thread(uint32_t thread_num) {
    if (thread_num >= kMaxAsyncThreads) {
        return std::unexpected(Error{ErrorCode::AsyncOutOfRange, "Out of range thread number."});
    }

    Worker& w = workers_[thread_num];
    std::lock_guard<std::mutex> lock(w.mutex);

    if (!w.active.load(std::memory_order_acquire)) {
        return std::unexpected(Error{ErrorCode::AsyncNotStarted, "Thread number not started."});
    }

    w.stop_requested.store(true, std::memory_order_release);
    w.cv.notify_all();

    return {};
}

Expected<void> AsyncPool::wait_stop_thread(uint32_t thread_num) {
    if (thread_num >= kMaxAsyncThreads) {
        return std::unexpected(Error{ErrorCode::AsyncOutOfRange, "Out of range thread number."});
    }

    Worker& w = workers_[thread_num];

    {
        std::lock_guard<std::mutex> lock(w.mutex);
        if (!w.active.load(std::memory_order_acquire) && !w.thread.joinable()) {
            return {};
        }
        w.stop_requested.store(true, std::memory_order_release);
        w.cv.notify_all();
    }

    if (w.thread.joinable()) {
        w.thread.join();
    }

    w.active.store(false, std::memory_order_release);

    return {};
}

Expected<void> AsyncPool::request_stop_threads(std::span<const uint32_t> thread_nums) {
    for (uint32_t t : thread_nums) {
        auto r = request_stop_thread(t);
        if (!r) {
            return r;
        }
    }

    return {};
}

Expected<void> AsyncPool::wait_stop_threads(std::span<const uint32_t> thread_nums) {
    for (uint32_t t : thread_nums) {
        auto r = wait_stop_thread(t);
        if (!r) {
            return r;
        }
    }

    return {};
}

void AsyncPool::stop_all() {
    for (uint32_t i = 0; i < kMaxAsyncThreads; ++i) {
        (void)request_stop_thread(i);
    }

    for (uint32_t i = 0; i < kMaxAsyncThreads; ++i) {
        (void)wait_stop_thread(i);
    }
}

bool AsyncPool::is_running(uint32_t thread_num) const noexcept {
    if (thread_num >= kMaxAsyncThreads) {
        return false;
    }

    return workers_[thread_num].active.load(std::memory_order_acquire);
}

Expected<void> AsyncPool::submit(
    uint32_t thread_num,
    std::shared_ptr<AsyncJobBatch> batch,
    std::function<void()> work) {
    if (thread_num >= kMaxAsyncThreads) {
        return std::unexpected(Error{ErrorCode::AsyncOutOfRange, "Out of range thread number."});
    }

    Worker& w = workers_[thread_num];
    std::lock_guard<std::mutex> lock(w.mutex);

    if (!w.active.load(std::memory_order_acquire)) {
        return std::unexpected(Error{ErrorCode::AsyncNotStarted, "Thread number not started."});
    }

    batch->remaining.fetch_add(1, std::memory_order_acq_rel);
    w.queue.emplace_back(std::move(batch), std::move(work));
    w.cv.notify_one();

    return {};
}

void AsyncPool::worker_loop(uint32_t idx) {
    Worker& w = workers_[idx];

    for (;;) {
        std::pair<std::shared_ptr<AsyncJobBatch>, std::function<void()>> item;

        {
            std::unique_lock<std::mutex> lock(w.mutex);
            w.cv.wait(lock, [&]() {
                return !w.queue.empty() || w.stop_requested.load(std::memory_order_acquire);
            });
            if (w.queue.empty() && w.stop_requested.load(std::memory_order_acquire)) {
                break;
            }

            item = std::move(w.queue.front());
            w.queue.pop_front();
        }

        if (item.second) {
            item.second();
        }
        if (item.first) {
            item.first->mark_one_done();
        }
    }
}

}  // namespace bink2
