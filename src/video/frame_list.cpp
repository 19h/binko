#include "bink2/video/frame_list.hpp"

#include "core/float_to_int.hpp"

#include <algorithm>
#include <utility>

namespace bink2 {
namespace {

constexpr size_t kMaxEntries = 700;

bool is_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

bool is_separator(char c) noexcept {
    return c == '\t' || c == ' ' || c == ',' || c == ';';
}

char upper(char c) noexcept {
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

// Skips the digits at pos and returns their value, saturated like atol().
int32_t read_int(std::string_view text, size_t& pos) noexcept {
    int64_t v = 0;

    for (; pos < text.size() && is_digit(text[pos]); ++pos) {
        v = std::min<int64_t>(v * 10 + (text[pos] - '0'), INT32_MAX);
    }

    return static_cast<int32_t>(v);
}

}  // namespace

std::optional<FrameList::End> FrameList::parse_end(std::string_view text, size_t& pos) {
    const auto at = [&](size_t i) {
        return i < text.size() ? text[i] : '\0';
    };
    End end;
    const char lead = upper(at(pos));

    if (lead == 'S' || lead == 'E') {
        ++pos;
        const int32_t n = read_int(text, pos);
        end.frame = lead == 'S' ? n : ~n;

        return end;
    }
    if (lead != 'T') {
        const bool negative = at(pos) == '-';

        if (negative) {
            ++pos;
        }
        if (!is_digit(at(pos))) {
            return std::nullopt;
        }

        const int32_t n = read_int(text, pos);
        if (n == 0) {
            return std::nullopt;
        }

        end.frame = negative ? -n : n - 1;

        return end;
    }

    ++pos;
    const bool from_end = upper(at(pos)) == 'E';
    if (from_end || upper(at(pos)) == 'S') {
        ++pos;
    }

    end.kind = from_end ? End::Kind::kTimeFromEnd : End::Kind::kTimeFromStart;
    if (is_digit(at(pos))) {
        end.time = static_cast<uint64_t>(static_cast<uint32_t>(read_int(text, pos))) << 32;
    } else if (!from_end) {
        return std::nullopt;
    }

    if (at(pos) == '.') {
        if (!is_digit(at(++pos))) {
            return std::nullopt;
        }

        uint64_t scale = 1;
        uint64_t fraction = 0;
        for (; is_digit(at(pos)); ++pos) {
            if (scale >= 1000000000u) {
                continue;
            }
            scale *= 10;
            fraction = fraction * 10 + static_cast<uint64_t>(at(pos) - '0');
        }
        end.time += (fraction << 32) / scale;
    }

    return end;
}

std::optional<FrameList> FrameList::parse(std::string_view text) {
    size_t pos = 0;
    auto list = read(text, pos);

    return pos == text.size() ? list : std::nullopt;
}

std::optional<FrameList> FrameList::read(std::string_view text, size_t& start) {
    FrameList list;

    if (start >= text.size() || text[start] != '(') {
        return list;
    }

    const auto at = [&](size_t i) {
        return i < text.size() ? text[i] : '\0';
    };
    const auto ends_entry = [&](size_t i) {
        return at(i) == '\0' || at(i) == ')' || is_separator(at(i));
    };
    size_t pos = start + 1;

    while (true) {
        while (is_separator(at(pos))) {
            ++pos;
        }
        if (at(pos) == '\0') {
            return std::nullopt;
        }
        if (at(pos) == ')') {
            break;
        }

        const auto first = parse_end(text, pos);
        if (!first) {
            return std::nullopt;
        }

        Entry e{*first, *first};
        if (at(pos) == '-') {
            ++pos;
            if (ends_entry(pos)) {
                e.last = End{End::Kind::kFrame, -1, 0};  // "10-" runs to the last frame
            } else {
                const auto last = parse_end(text, pos);
                if (!last) {
                    return std::nullopt;
                }
                e.last = *last;
            }
        }

        if (!ends_entry(pos) || list.entries_.size() >= kMaxEntries) {
            return std::nullopt;
        }
        // Ends given the same way are put in order.
        if (e.first.kind == e.last.kind) {
            bool reversed = false;
            switch (e.first.kind) {
                case End::Kind::kFrame:
                    reversed =
                        (e.first.frame >= 0) == (e.last.frame >= 0) && e.last.frame < e.first.frame;
                    break;
                case End::Kind::kTimeFromStart:
                    reversed = e.last.time < e.first.time;
                    break;
                case End::Kind::kTimeFromEnd:
                    reversed = e.last.time > e.first.time;
                    break;
            }
            if (reversed) {
                std::swap(e.first, e.last);
            }
        }
        list.entries_.push_back(e);
    }

    if (list.entries_.empty()) {
        return std::nullopt;
    }

    start = pos + 1;

    return list;
}

FrameList::Span FrameList::resolve_entry(
    const Entry& entry,
    int32_t total_frames,
    uint32_t fps_num,
    uint32_t fps_den) noexcept {
    const bool first_time = entry.first.kind != End::Kind::kFrame;
    const bool last_time = entry.last.kind != End::Kind::kFrame;

    if ((first_time || last_time) && (fps_num == 0 || fps_den == 0)) {
        return {1, 0};
    }

    const auto position = [&](const End& end) {
        const double t = static_cast<double>(end.time) * 2.3283064365386963e-10
            * static_cast<double>(fps_num) / static_cast<double>(fps_den);
        return end.kind == End::Kind::kTimeFromEnd ? static_cast<double>(total_frames) - t : t;
    };
    // The first frame shown at or after a time.
    const auto next_frame = [](double t) {
        const int32_t whole = to_int32(t);
        return t - 0.0000001 <= static_cast<double>(whole) ? whole : whole + 1;
    };

    int32_t first = 0;
    int32_t last = 0;

    if (first_time && entry.first.kind == entry.last.kind && entry.first.time == entry.last.time) {
        const double t = position(entry.first);  // a single time is the frame shown then
        first = last = t >= 0.0 ? to_int32(t) : -1;
    } else {
        if (first_time) {
            const double t = position(entry.first);
            first = t >= 0.0 ? next_frame(t) : 0;
        } else {
            first = entry.first.frame < 0 ? entry.first.frame + total_frames : entry.first.frame;
        }

        if (last_time) {
            const double t = position(entry.last);
            last = t >= 0.0 ? next_frame(t) - 1 : -1;
        } else {
            last = entry.last.frame < 0 ? entry.last.frame + total_frames : entry.last.frame;
        }

        if (!first_time && !last_time && first > last) {
            std::swap(first, last);
        }
    }

    return {std::max(first, 0), std::min(last, total_frames - 1)};
}

std::vector<FrameList::Span> FrameList::resolve(
    int32_t total_frames,
    uint32_t fps_num,
    uint32_t fps_den) const {
    if (entries_.empty()) {
        return {Span{0, total_frames - 1}};
    }

    std::vector<Span> spans;
    spans.reserve(entries_.size());
    for (const Entry& e : entries_) {
        spans.push_back(resolve_entry(e, total_frames, fps_num, fps_den));
    }

    return spans;
}

std::vector<SampleRange> FrameList::sample_ranges(
    int32_t total_frames,
    uint32_t fps_num,
    uint32_t fps_den,
    uint32_t sample_rate,
    uint64_t total_samples) const {
    if (total_frames <= 0 || fps_num == 0 || fps_den == 0) {
        return {{0, total_samples}};
    }

    const auto frame_sample = [&](int64_t frame) {
        return static_cast<uint64_t>(frame) * fps_den * sample_rate / fps_num;
    };
    const uint64_t clip_end = frame_sample(total_frames);
    const auto time_sample = [&](const End& end) {
        const uint64_t t = (end.time >> 32) * sample_rate
            + (((end.time & 0xFFFFFFFFu) * sample_rate + 0x80000000u) >> 32);
        if (end.kind != End::Kind::kTimeFromEnd) {
            return t;
        }
        return t > clip_end ? uint64_t{0} : clip_end - t;
    };

    static const Entry kAllFrames{End{}, End{End::Kind::kFrame, -1, 0}};
    std::vector<SampleRange> ranges;
    for (size_t i = 0; i < std::max<size_t>(entries_.size(), 1); ++i) {
        const Entry& e = entries_.empty() ? kAllFrames : entries_[i];
        const Span span = resolve_entry(e, total_frames, fps_num, fps_den);
        const bool first_time = e.first.kind != End::Kind::kFrame;
        const bool last_time = e.last.kind != End::Kind::kFrame;
        SampleRange r;

        r.begin =
            first_time ? time_sample(e.first) : frame_sample(std::min(span.first, total_frames));
        if (first_time && e.first.kind == e.last.kind && e.first.time == e.last.time) {
            r.end = r.begin + frame_sample(1);  // a single time is one frame long
        } else {
            r.end = last_time ? time_sample(e.last)
                              : frame_sample(static_cast<int64_t>(std::max(span.last, -1)) + 1);
        }

        r.begin = std::min(r.begin, total_samples);
        r.end = std::min(r.end, total_samples);
        if (r.begin >= r.end) {
            continue;
        }

        auto at = std::find_if(ranges.begin(), ranges.end(), [&](const SampleRange& x) {
            return r.begin <= x.end;
        });
        if (at == ranges.end() || r.end < at->begin) {
            ranges.insert(at, r);
            continue;
        }

        at->begin = std::min(at->begin, r.begin);
        at->end = std::max(at->end, r.end);
        while (at + 1 != ranges.end() && (at + 1)->begin <= at->end) {
            at->end = std::max(at->end, (at + 1)->end);
            ranges.erase(at + 1);
        }
    }

    return ranges;
}

const FrameList::Span* find_span(
    const std::vector<FrameList::Span>& spans,
    int32_t frame) noexcept {
    for (const auto& s : spans) {
        if (frame >= s.first && frame <= s.last) {
            return &s;
        }
    }

    return nullptr;
}

}  // namespace bink2
