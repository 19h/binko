#include "bink2/encoder/rate_switch.hpp"

#include "bink2/core/switch_value.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
#include <utility>

namespace bink2 {
namespace {

bool same_name(std::string_view a, std::string_view b) noexcept {
    return std::ranges::equal(a, b, [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x))
            == std::tolower(static_cast<unsigned char>(y));
    });
}

// RAD keeps rates in signed 32-bit integers but divides without a sign, which
// shows from 2^31 on.
uint64_t sign_extended(uint32_t rate) noexcept {
    return static_cast<uint64_t>(int64_t{static_cast<int32_t>(rate)});
}

uint32_t per_frame(uint32_t rate, const RateClip& clip) noexcept {
    return static_cast<uint32_t>(sign_extended(rate) * clip.fps_den / clip.fps_num);
}

}  // namespace

bool RateSwitches::add(std::string_view name, std::string_view text) {
    Entry entry;
    bool shorthand = false;
    bool number_required = true;

    if (same_name(name, "DataRate")) {
        entry.kind = Kind::kDataRate;
    } else if (same_name(name, "D")) {
        shorthand = true;
    } else if (same_name(name, "DataRateAutomatic")) {
        number_required = false;
    } else if (same_name(name, "DataRateByPercent")) {
        entry.kind = Kind::kPercent;
    } else if (same_name(name, "PeakDataRateMult")) {
        entry.kind = Kind::kPeakMultiple;
    } else if (same_name(name, "M")) {
        entry.kind = Kind::kPeakMultiple, shorthand = true;
    } else if (same_name(name, "PeakDataRate")) {
        entry.kind = Kind::kPeakRate;
    } else if (same_name(name, "KeyFrames")) {
        entry.kind = Kind::kKeyFrames, number_required = false;
    } else {
        return false;
    }

    size_t pos = 0;
    const auto number = read_rad_fraction(text, pos);

    if ((!number && number_required) || (number && text.front() == '-')) {
        return false;
    }
    if (number) {
        entry.num = static_cast<uint32_t>(number->num);
        entry.den = number->den;
    }

    const uint32_t whole = entry.num / entry.den;
    // /D takes percentages up to 200, and /M also a peak rate.
    if (shorthand && entry.kind == Kind::kDataRate && whole <= 200u && entry.num != 0) {
        entry.kind = Kind::kPercent;
    }
    if (shorthand && entry.kind == Kind::kPeakMultiple && whole > 1000u) {
        entry.kind = Kind::kPeakRate;
    }

    switch (entry.kind) {
        case Kind::kDataRate:
            // RAD takes -1 for an error.
            if ((whole < 1000u && whole != 0) || whole == UINT32_MAX) {
                return false;
            }
            break;
        case Kind::kPercent:
            if (whole < 1u || whole > 200u) {
                return false;
            }
            break;
        case Kind::kPeakRate:
            if (whole < 1000u) {
                return false;
            }
            break;
        case Kind::kPeakMultiple:
            if (entry.num < entry.den || entry.num > uint64_t{10} * entry.den) {
                return false;
            }
            break;
        case Kind::kKeyFrames:
            if (entry.den != 1u) {
                return false;
            }
            break;
    }

    if (entry.kind != Kind::kPeakMultiple) {
        entry.num = whole;
    }
    if (entry.kind == Kind::kKeyFrames && whole == 1u) {
        entry.num = 0;
    }

    auto frames = FrameList::parse(text.substr(pos));
    if (!frames) {
        return false;
    }
    entry.frames = std::move(*frames);
    entries_.push_back(std::move(entry));

    return true;
}

std::vector<FrameRateTarget> RateSwitches::targets(
    const RateClip& clip,
    std::span<const size_t> input_frames) const {
    std::vector<std::vector<FrameList::Span>> spans;
    spans.reserve(entries_.size());

    for (const Entry& entry : entries_) {
        spans.push_back(
            entry.frames.resolve(clip.input_frames, clip.input_fps_num, clip.input_fps_den));
    }

    std::vector<FrameRateTarget> out(input_frames.size());
    for (size_t i = 0; i < out.size(); ++i) {
        uint32_t rate = clip.automatic_rate;
        std::optional<uint32_t> peak_rate;
        uint32_t multiple_num = 3;
        uint32_t multiple_den = 1;

        for (size_t k = 0; k < entries_.size(); ++k) {
            if (find_span(spans[k], static_cast<int32_t>(input_frames[i])) == nullptr) {
                continue;
            }

            const Entry& entry = entries_[k];
            switch (entry.kind) {
                case Kind::kDataRate:
                    rate = entry.num != 0 ? entry.num : clip.automatic_rate;
                    break;
                case Kind::kPercent:
                    rate = static_cast<uint32_t>(
                        clip.input_bytes * clip.fps_num * entry.num
                        / (uint64_t{100} * static_cast<uint32_t>(clip.input_frames)
                           * clip.fps_den));
                    break;
                case Kind::kPeakMultiple:
                    multiple_num = entry.num;
                    multiple_den = entry.den;
                    peak_rate.reset();
                    break;
                case Kind::kPeakRate:
                    peak_rate = entry.num;
                    break;
                case Kind::kKeyFrames:
                    break;
            }
        }

        const uint64_t percent = uint64_t{100} * multiple_num / multiple_den;
        uint32_t peak =
            peak_rate ? *peak_rate : static_cast<uint32_t>(sign_extended(rate) * percent / 100u);
        if (static_cast<int32_t>(peak) < static_cast<int32_t>(rate)) {
            peak = rate;
        }

        out[i] = {rate, per_frame(rate, clip), per_frame(peak, clip)};
    }

    return out;
}

std::vector<uint8_t> RateSwitches::key_frames(
    int32_t input_frames,
    uint32_t fps_num,
    uint32_t fps_den) const {
    std::vector<uint8_t> out(static_cast<size_t>(std::max(0, input_frames)));

    for (const Entry& entry : entries_) {
        if (entry.kind != Kind::kKeyFrames) {
            continue;
        }

        const auto spans = entry.frames.resolve(input_frames, fps_num, fps_den);
        for (int32_t f = 0; f < input_frames; ++f) {
            const auto* const span = find_span(spans, f);

            // The step has a sign in RAD, so 4294967295 asks for every frame.
            if (span != nullptr
                && (entry.num == 0 || (f - span->first) % static_cast<int32_t>(entry.num) == 0)) {
                out[static_cast<size_t>(f)] = 1;
            }
        }
    }

    return out;
}

}  // namespace bink2
