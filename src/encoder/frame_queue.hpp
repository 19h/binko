#pragma once

#include "bink2/container/sequence_encoder.hpp"
#include "encoder/owned_frame.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

namespace bink2 {

// Reads the frames of a pass in order, on a thread of its own if wanted, so that the next
// ones are ready when the encoder has finished one. The thread ends with the queue.
class FrameQueue {
public:
    // The weight of a frame for the rate control. There is no previous one for the first.
    using Weigh = std::function<
        uint32_t(size_t index, const VideoFrameView& frame, const VideoFrameView* previous)>;

    // Without `weigh`, all weights are 0.
    FrameQueue(const FrameReader& read, size_t count, Weigh weigh, bool use_thread);
    ~FrameQueue();
    FrameQueue(const FrameQueue&) = delete;
    FrameQueue& operator=(const FrameQueue&) = delete;

    // The planes stay valid until a later frame is asked for; earlier ones are gone then.
    [[nodiscard]] Expected<VideoFrameView> frame(size_t index);

    [[nodiscard]] Expected<uint32_t> weight(size_t index);

private:
    struct Slot {
        OwnedFrame frame;
        uint32_t weight{0};
    };

    [[nodiscard]] size_t end() const noexcept {
        return first_ + slots_.size();
    }

    [[nodiscard]] bool is_over() const noexcept {
        return end() == count_ || error_ || exception_;
    }

    Expected<Slot*> wait_for(size_t index);
    void read_next() noexcept;
    void run();

    const FrameReader& read_;
    size_t count_;
    Weigh weigh_;

    std::mutex mutex_;  // for all that follows
    std::condition_variable changed_;
    std::deque<Slot> slots_;  // never without the last frame, which the weight of the next needs
    size_t first_{0};         // the index of the first slot
    size_t last_wanted_{0};
    std::optional<OwnedFrame> spare_;
    std::optional<Error> error_;  // of the frame after the last slot
    std::exception_ptr exception_;
    bool has_ended_{false};
    std::thread thread_;
};

}  // namespace bink2
