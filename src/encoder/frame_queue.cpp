#include "encoder/frame_queue.hpp"

#include <algorithm>
#include <system_error>
#include <utility>

namespace bink2 {

namespace {
constexpr size_t kAhead = 1;  // frames that the thread reads after the last one asked for
}  // namespace

FrameQueue::FrameQueue(const FrameReader& read, size_t count, Weigh weigh, bool use_thread)
    : read_(read)
    , count_(count)
    , weigh_(std::move(weigh)) {
    if (!use_thread) {
        return;
    }

    try {
        thread_ = std::thread([this] {
            run();
        });
    } catch (const std::system_error&) {
        // The frames are read when they are needed.
    }
}

FrameQueue::~FrameQueue() {
    {
        const std::lock_guard lock(mutex_);
        has_ended_ = true;
    }

    changed_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

Expected<VideoFrameView> FrameQueue::frame(size_t index) {
    {
        const std::lock_guard lock(mutex_);

        for (; first_ < index && slots_.size() > 1; ++first_) {
            spare_ = std::move(slots_.front().frame);
            slots_.pop_front();
        }
    }

    const auto slot = wait_for(index);

    if (!slot) {
        return std::unexpected(slot.error());
    }

    return (*slot)->frame.view;
}

Expected<uint32_t> FrameQueue::weight(size_t index) {
    if (!weigh_) {
        return 0;
    }

    const auto slot = wait_for(index);

    if (!slot) {
        return std::unexpected(slot.error());
    }

    return (*slot)->weight;
}

Expected<FrameQueue::Slot*> FrameQueue::wait_for(size_t index) {
    std::unique_lock lock(mutex_);

    last_wanted_ = std::max(last_wanted_, index);
    changed_.notify_all();

    while (end() <= index && !is_over()) {
        if (thread_.joinable()) {
            changed_.wait(lock);
        } else {
            lock.unlock();
            read_next();
            lock.lock();
        }
    }

    if (index >= first_ && index < end()) {
        return &slots_[index - first_];
    }
    if (exception_) {
        std::rethrow_exception(exception_);
    }

    return std::unexpected(
        error_.value_or(Error{ErrorCode::InvalidArgument, "There is no such frame."}));
}

void FrameQueue::read_next() noexcept {
    // Only this function adds slots, and the last one is never removed, so it can be
    // used without the lock.
    std::unique_lock lock(mutex_);
    const size_t index = end();
    const Slot* const previous = slots_.empty() ? nullptr : &slots_.back();
    std::optional<OwnedFrame> memory = std::exchange(spare_, std::nullopt);

    lock.unlock();

    try {
        const auto view = read_(index);

        if (!view) {
            lock.lock();
            error_ = view.error();

            return;
        }
        if (memory) {
            memory->assign(*view);
        } else {
            memory.emplace(*view);
        }

        const uint32_t weight = weigh_
            ? weigh_(index, memory->view, previous != nullptr ? &previous->frame.view : nullptr)
            : 0;

        lock.lock();
        slots_.push_back({std::move(*memory), weight});
    } catch (...) {
        if (!lock.owns_lock()) {
            lock.lock();
        }
        exception_ = std::current_exception();
    }
}

void FrameQueue::run() {
    std::unique_lock lock(mutex_);

    while (true) {
        changed_.wait(lock, [this] {
            return has_ended_ || is_over() || end() <= last_wanted_ + kAhead;
        });

        if (has_ended_ || is_over()) {
            return;
        }

        lock.unlock();
        read_next();
        changed_.notify_all();
        lock.lock();
    }
}

}  // namespace bink2
