#pragma once

#include "bink2/encoder/encoder.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace bink2 {

// A copy of a frame, for when the planes behind a view don't live long enough.
struct OwnedFrame {
    VideoFrameView view;
    std::array<std::vector<uint8_t>, 5> planes;

    OwnedFrame(OwnedFrame&&) = default;
    OwnedFrame& operator=(OwnedFrame&&) = default;

    explicit OwnedFrame(const VideoFrameView& frame) {
        assign(frame);
    }

    // Copies another frame into the same memory, if it is large enough.
    void assign(const VideoFrameView& frame) {
        view = frame;
        const std::array all = {&view.y, &view.cr, &view.cb, &view.alpha, &view.hdr};

        for (size_t i = 0; i < all.size(); ++i) {
            planes[i].clear();
            if (all[i]->data == nullptr) {
                continue;
            }
            planes[i].assign(all[i]->data, all[i]->data + size_t{all[i]->stride} * all[i]->height);
            all[i]->data = planes[i].data();
        }
    }
};

}  // namespace bink2
