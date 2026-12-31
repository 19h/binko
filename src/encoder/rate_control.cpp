#include "bink2/encoder/rate_control.hpp"
#include "core/runtime_math.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace bink2 {

namespace {

// Smallest useful Bink 1 packet, in bytes, for the padded plane sizes.
uint32_t bink1_rate_floor(const RateBudgetConfig& c) {
    const uint32_t luma = c.luma_width * c.luma_height;
    const uint32_t chroma = c.chroma_width * c.chroma_height;
    const uint32_t luma_units = (luma >> 6) + (luma >> 8);
    const uint32_t chroma_units = 4u * ((chroma >> 8) + (chroma >> 6));

    return (chroma_units + luma_units * (c.alpha ? 6u : 3u)) >> 3;
}

// Smallest Bink 2 keyframe target. The chroma term is the reference encoder's
// own expression, not the chroma pixel count.
uint32_t bink2_key_floor(const RateBudgetConfig& c) {
    const uint32_t luma = c.luma_width * c.luma_height;
    const uint32_t chroma = c.chroma_width * c.chroma_height;

    return (luma + (chroma >> 8) + (chroma >> 6)) / 930u;
}

// Order-0 entropy estimate in bytes. Runs of four histogram bins holding at
// least half of all samples are merged into the first bin, so nearly flat
// content costs close to nothing.
uint32_t histogram_entropy_bytes(std::array<uint32_t, 256>& bins, uint32_t total) {
    uint32_t window = bins[0] + bins[1] + bins[2];

    for (uint32_t i = 3; i < 256; ++i) {
        const uint32_t sum = bins[i] + window;
        if (2u * sum < total) {
            window = sum - bins[i - 3];
        } else {
            bins[i - 3] = sum;
            bins[i - 2] = 0;
            bins[i - 1] = 0;
            bins[i] = 0;
            window = 0;
        }
    }

    if (bins[0] == 0) {
        bins[0] = 1;
        ++total;
    }
    if (bins[255] == 0) {
        bins[255] = 1;
        ++total;
    }

    double bits = 0.0;
    for (const uint32_t n : bins) {
        if (n == 0) {
            continue;
        }

        const float p = static_cast<float>(static_cast<double>(n) / static_cast<double>(total));
        // log(2) as rounded by the reference encoder.
        const double cost = -(runtime::log(static_cast<double>(p)) / 0.6931471824645996);
        bits += std::fmin(32.0, cost) * static_cast<double>(n);
    }

    return static_cast<uint32_t>(static_cast<int64_t>(bits * 0.125));
}

uint32_t plane_complexity(
    const VideoPlaneView& cur,
    const VideoPlaneView* prev,
    uint32_t width,
    uint32_t height) {
    if (cur.data == nullptr || cur.width == 0 || cur.height == 0) {
        return 0;
    }

    std::array<uint32_t, 256> bins{};
    uint32_t total = 0;

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* c =
            cur.data + static_cast<size_t>(std::min(y, cur.height - 1u)) * cur.stride;
        const uint8_t* p = prev
            ? prev->data + static_cast<size_t>(std::min(y, prev->height - 1u)) * prev->stride
            : nullptr;
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t v = c[std::min(x, cur.width - 1u)];
            if (p != nullptr) {
                const int d =
                    static_cast<int>(v) - static_cast<int>(p[std::min(x, prev->width - 1u)]);
                if (d >= -2 && d <= 2) {
                    continue;
                }
            }
            ++bins[v];
            ++total;
        }
    }

    return (9u * histogram_entropy_bytes(bins, total)) >> 1;
}

}  // namespace

uint32_t source_complexity(
    const VideoFrameView& current,
    const VideoFrameView* previous,
    bool keyframe,
    uint32_t luma_width,
    uint32_t luma_height,
    uint32_t chroma_width,
    uint32_t chroma_height,
    bool alpha,
    bool hdr) {
    const bool diff = !keyframe && previous != nullptr;
    auto plane = [&](VideoPlaneView VideoFrameView::* m, uint32_t w, uint32_t h) {
        return plane_complexity(current.*m, diff ? &(previous->*m) : nullptr, w, h);
    };

    uint32_t sum = plane(&VideoFrameView::y, luma_width, luma_height);
    if (alpha) {
        sum += plane(&VideoFrameView::alpha, luma_width, luma_height);
    }
    if (hdr) {
        sum += plane(&VideoFrameView::hdr, luma_width, luma_height);
    }
    sum += plane(&VideoFrameView::cr, chroma_width, chroma_height);
    sum += plane(&VideoFrameView::cb, chroma_width, chroma_height);

    return sum;
}

uint32_t automatic_data_rate(
    bool bink2,
    uint32_t width,
    uint32_t height,
    uint32_t fps_num,
    uint32_t fps_den,
    uint64_t frame_count,
    uint64_t input_bytes) {
    if (fps_den == 0) {
        fps_den = 1;
    }

    const uint32_t fps = fps_num / fps_den;
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    uint64_t rate;

    if (pixels <= 0x140000u) {
        rate = bink2 ? pixels : (3u * pixels) >> 1;
        if (fps > 31u) {
            rate = 7u * rate / 4u;
        }
    } else {
        rate = bink2 ? (3u * pixels) >> 2 : (9u * pixels) >> 3;
        if (fps > 31u) {
            rate = 3u * rate / 2u;
        }
    }

    if (frame_count < fps) {
        rate *= 3u;
    }
    if (bink2 && input_bytes != 0 && frame_count != 0) {
        // input_bytes * fps_num / length in parts that fit; past the limit any value does.
        constexpr uint64_t kLimit = 0x7FFFFFFF;
        const uint64_t length = frame_count * fps_den;
        const uint64_t whole = input_bytes / length;
        const uint64_t source =
            whole > kLimit ? kLimit : whole * fps_num + input_bytes % length * fps_num / length;

        rate = std::min({rate, source, kLimit});
    }

    return static_cast<uint32_t>(std::min<uint64_t>(rate, 0xFFFFFFFFu));
}

uint32_t key_rate_bonus(uint32_t key_rate, uint32_t fps_num, uint32_t fps_den) {
    if (key_rate == 0 || fps_num == 0) {
        return 0;
    }

    return static_cast<uint32_t>(static_cast<uint64_t>(key_rate) * fps_den / fps_num + 1u);
}

std::vector<uint8_t> schedule_keyframes(
    size_t frame_count,
    std::span<const uint8_t> scheduled,
    uint32_t every,
    std::span<const uint8_t> planned) {
    std::vector<uint8_t> keys(frame_count, 0);
    uint32_t countdown = every;  // a signed number in RAD, which wraps

    for (size_t i = 0; i < frame_count; ++i) {
        bool key = i == 0 || (i < scheduled.size() && scheduled[i] != 0)
            || (i < planned.size() && planned[i] != 0);
        if (every != 0 && static_cast<int32_t>(--countdown) <= 0) {
            key = true;
        }
        if (key) {
            countdown = every;
        }
        keys[i] = key ? 1 : 0;
    }

    return keys;
}

RateBudget::RateBudget(
    const RateBudgetConfig& config,
    std::vector<RateFrame> frames,
    std::vector<RateAudioTrack> audio)
    : config_(config)
    , frames_(std::move(frames)) {
    if (config_.fps_num == 0) {
        config_.fps_num = 1;
    }
    if (config_.fps_den == 0) {
        config_.fps_den = 1;
    }

    tracks_.reserve(audio.size());
    for (auto& a : audio) {
        TrackState t;
        t.byte_rate = a.byte_rate;
        t.remaining = a.total_bytes;
        t.steps = std::move(a.steps);
        tracks_.push_back(std::move(t));
    }
}

uint32_t RateBudget::audio_share(size_t, uint32_t frames_left) const {
    if (config_.planned) {
        return 0;  // the plan already subtracted the audio
    }

    uint32_t share = 0;
    for (const auto& t : tracks_) {
        const uint32_t pcm = static_cast<uint32_t>(
            uint64_t{t.byte_rate} * frames_left * config_.fps_den / config_.fps_num);
        const uint32_t due = pcm <= t.remaining ? pcm : static_cast<uint32_t>(t.remaining);
        if (t.in_bytes != 0) {
            share += static_cast<uint32_t>(static_cast<uint64_t>(t.out_bytes) * due / t.in_bytes);
        }
    }

    return share;
}

uint32_t RateBudget::target(size_t index) {
    if (index >= frames_.size()) {
        return 0;
    }

    if (index >= window_begin_ + window_process_) {
        // A window covers this frame and the next. Only the first is coded
        // against it, except that the last window codes everything left.
        window_begin_ = index;
        window_count_ = static_cast<uint32_t>(std::min<size_t>(2, frames_.size() - index));
        window_process_ = index + window_count_ == frames_.size() ? window_count_ : 1u;
        window_budget_ = 0;
        weight_left_ = 0;

        const bool by_target = config_.planned || config_.key_bonus != 0;
        for (uint32_t k = 0; k < window_count_; ++k) {
            const RateFrame& f = frames_[index + k];
            uint32_t budget = f.target;
            if (by_target && f.keyframe) {
                budget += config_.key_bonus;
            }
            window_weight_[k] = by_target ? budget : f.weight;
            window_budget_ += budget;
            weight_left_ += window_weight_[k];
        }
        if (weight_left_ == 0) {
            window_weight_[0] = window_weight_[1] = 0;
        }
        budget_left_ = window_budget_ + carry_;
    }

    const uint32_t k = static_cast<uint32_t>(index - window_begin_);
    const RateFrame& f = frames_[index];
    const uint32_t available = budget_left_ - audio_share(index, window_count_ - k);

    uint32_t t = 0;
    if (static_cast<int32_t>(available) >= 0) {
        t = weight_left_ != 0
            ? static_cast<uint32_t>(uint64_t{available} * window_weight_[k] / weight_left_)
            : available / window_count_;
    }

    if (config_.bink2) {
        if (config_.key_bonus == 0) {
            t = std::min(t, f.peak);
        }
        if (f.keyframe) {
            t = std::max(t, bink2_key_floor(config_));
        }

        return std::max(t, f.target / 20u);
    }

    if (config_.alternate_targets && t > 0x400u) {
        t = (index & 1u) ? t + 256u : t - 256u;
    }
    t = std::max(t, f.target / 10u);
    t = std::max(t, bink1_rate_floor(config_));
    if (config_.key_bonus == 0) {
        t = std::min(t, f.peak);
    }

    return t;
}

void RateBudget::complete(size_t index, uint32_t video_bytes) {
    if (index >= frames_.size()) {
        return;
    }

    uint32_t actual = video_bytes;
    for (auto& t : tracks_) {
        const RateAudioStep step = index < t.steps.size() ? t.steps[index] : RateAudioStep{};
        // The first frame's audio is the preload, which is not charged.
        if (!config_.planned && index != 0) {
            actual += step.block_bytes;
        }
        t.in_bytes += step.read_bytes;
        t.out_bytes += step.coded_bytes;
        t.remaining -=
            step.is_last ? t.remaining : std::min<uint64_t>(t.remaining, step.consumed_bytes);
    }

    const uint32_t k = static_cast<uint32_t>(index - window_begin_);
    carry_ += frames_[index].target - actual;
    budget_left_ -= actual;
    weight_left_ -= window_weight_[k];
    if (k + 1u < window_process_) {
        return;
    }

    // The order of the comparisons matters when the window's budget is negative.
    const auto carry = static_cast<int32_t>(carry_);
    const uint32_t least = 0u - window_budget_;
    if (carry > static_cast<int32_t>(window_budget_)) {
        carry_ = window_budget_;
    } else if (carry < static_cast<int32_t>(least)) {
        carry_ = least;
    }
}

std::vector<uint32_t> plan_two_pass_targets(
    std::span<const uint32_t> sizes,
    std::span<const uint32_t> targets,
    std::span<const uint32_t> peaks,
    uint64_t audio_bytes) {
    const size_t n = sizes.size();
    std::vector<uint32_t> plan(n, 0);

    if (n == 0) {
        return plan;
    }

    uint64_t budget = 0;
    uint64_t coded = 0;
    double size_left = 0.0;
    for (size_t i = 0; i < n; ++i) {
        budget += i < targets.size() ? targets[i] : 0u;
        coded += sizes[i];
        size_left += static_cast<double>(sizes[i]);
    }

    const uint64_t video = budget > audio_bytes ? budget - audio_bytes : 0u;
    double budget_left = static_cast<double>(std::max(video, budget / 20u));
    // Without any first-pass output every frame weighs the same and is capped
    // at one byte.
    const bool sized = coded != 0;
    if (!sized) {
        size_left = static_cast<double>(n);
    }

    auto weight = [&](size_t i) {
        return sized ? static_cast<double>(sizes[i]) : 1.0;
    };
    auto cap = [&](size_t i) -> uint32_t {
        return sized && i < peaks.size() && peaks[i] != 0 ? peaks[i] : 1u;
    };

    for (int pass = 0; pass < 32; ++pass) {
        const double scale = budget_left / size_left;
        double capped_bytes = 0.0;
        double capped_size = 0.0;
        for (size_t i = 0; i < n; ++i) {
            if (plan[i] != 0 || !(weight(i) * scale > static_cast<double>(cap(i)))) {
                continue;
            }
            plan[i] = cap(i);
            capped_bytes += static_cast<double>(cap(i));
            capped_size += weight(i);
        }
        if (capped_size == 0.0) {
            break;
        }

        size_left -= capped_size;
        budget_left -= capped_bytes;
        if (size_left <= 0.0 || budget_left <= 0.0) {
            break;
        }
    }

    for (size_t i = 0; i < n; ++i) {
        if (plan[i] != 0) {
            continue;
        }

        const double share =
            size_left <= 0.0 || budget_left <= 0.0 ? 0.0 : weight(i) * budget_left / size_left;
        plan[i] = static_cast<uint32_t>(
            static_cast<int64_t>(std::fmax(1.0, std::fmin(static_cast<double>(cap(i)), share))));
    }

    return plan;
}

}  // namespace bink2
