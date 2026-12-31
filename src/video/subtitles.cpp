#include "bink2/video/subtitles.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace bink2 {

namespace {

// Scans up to `max_lookahead` chars (stopping on '\n' if !allow_newline),
// parses a base-10 unsigned int, clamps '-' prefixed values to 0.
bool scan_number(
    const char*& cur,
    const char* end,
    int32_t& out,
    ptrdiff_t max_lookahead,
    bool allow_newline) noexcept {
    const char* p = cur;
    const char* limit = (end - p > max_lookahead) ? (p + max_lookahead) : end;
    bool neg = false;

    while (p < limit) {
        if (!allow_newline && *p == '\n') {
            return false;
        }

        const unsigned char ch = static_cast<unsigned char>(*p);
        if (ch >= '0' && ch <= '9') {
            int32_t val = 0;

            while (p < end) {
                const unsigned char d = static_cast<unsigned char>(*p);
                if (d < '0' || d > '9') {
                    break;
                }

                val = val * 10 + static_cast<int32_t>(d - '0');
                ++p;
            }

            cur = p;
            out = neg ? 0 : val;

            return true;
        }

        neg = (*p == '-');
        ++p;
    }

    return false;
}

// Parses HH:MM:SS,mmm into milliseconds.
bool parse_time(const char*& cur, const char* end, uint32_t& out_ms, bool allow_newline) noexcept {
    int32_t h = 0;
    int32_t m = 0;
    int32_t s = 0;
    int32_t ms = 0;

    if (!scan_number(cur, end, h, 6, allow_newline)) {
        return false;
    }
    if (!scan_number(cur, end, m, 3, false)) {
        return false;
    }
    if (!scan_number(cur, end, s, 3, false)) {
        return false;
    }
    if (!scan_number(cur, end, ms, 3, false)) {
        return false;
    }

    out_ms = static_cast<uint32_t>(h * 3600000 + m * 60000 + s * 1000 + ms);

    return true;
}

// Advances `cur` to the start of trailing whitespace before the next blank line (\n\n).
void skip_blank_line(const char*& cur, const char* end) noexcept {
    const char* p = cur;
    const char* ws_start = nullptr;
    int newline_count = 0;

    while (p < end) {
        if (static_cast<unsigned char>(*p) > 0x20u) {
            ws_start = nullptr;
            newline_count = 0;
        } else {
            if (!ws_start) {
                ws_start = p;
            }
        }

        if (*p == '\n' && ++newline_count >= 2) {
            cur = ws_start ? ws_start : p;

            return;
        }
        ++p;
    }

    cur = ws_start ? ws_start : end;
}

}  // namespace

Expected<void> SubtitleTrack::load_from_memory(std::span<const uint8_t> srt_bytes) {
    clear();

    if (srt_bytes.size() < 0x18u || srt_bytes.size() >= kMaxSrtBytes) {
        return std::unexpected(
            Error{ErrorCode::SubtitleParseError, "Error: couldn't parse subtitles file."});
    }

    // Reject UTF-16 LE / BE BOM (error code 1).
    if ((srt_bytes[0] == 0xFFu && srt_bytes[1] == 0xFEu)
        || (srt_bytes[0] == 0xFEu && srt_bytes[1] == 0xFFu)) {
        return std::unexpected(
            Error{ErrorCode::SubtitleUtf16Unsupported, "Error: UTF16 subtitles not supported."});
    }

    const char* start = reinterpret_cast<const char*>(srt_bytes.data());
    const char* end = start + srt_bytes.size();

    bool has_utf8_bom = false;
    if (srt_bytes.size() >= 3 && srt_bytes[0] == 0xEFu && srt_bytes[1] == 0xBBu
        && srt_bytes[2] == 0xBFu) {
        has_utf8_bom = true;
        start += 3;
    }

    // First pass: detect encoding (UTF-8 multi-byte vs ANSI high-bit vs ASCII).
    uint8_t enc_flags = 0;
    for (const char* p = start; p + 1 < end; ++p) {
        const uint8_t b0 = static_cast<uint8_t>(p[0]);
        const uint8_t b1 = static_cast<uint8_t>(p[1]);

        if (b0 & 0x80u) {
            enc_flags |= 2u;
        }
        if ((b0 & 0xC0u) == 0xC0u && (b1 & 0xC0u) == 0x80u) {
            enc_flags |= 1u;
        }
    }

    if (has_utf8_bom || (enc_flags & 1u) != 0) {
        encoding_ = SubtitleEncoding::Utf8;
    } else if ((enc_flags & 2u) != 0) {
        encoding_ = SubtitleEncoding::Ansi;
    } else {
        encoding_ = SubtitleEncoding::Ascii;
    }

    text_arena_.reserve(srt_bytes.size());

    const char* cur = start;
    bool needs_sort = false;
    uint64_t prev_rec = 0;

    while (cur < end) {
        // Skip leading whitespace.
        while (cur < end && static_cast<unsigned char>(*cur) <= 0x20u) {
            ++cur;
        }
        if (cur >= end) {
            break;
        }

        // Parse one SRT cue (with up to 8 error-skip retries).
        uint32_t start_ms = 0;
        uint32_t end_ms = 0;
        bool parsed_times = false;

        for (int retries = 0; retries <= 8 && cur < end; ++retries) {
            const char* scan = cur;
            const char* num_limit = (end - scan > 8) ? (scan + 8) : end;

            while (scan < num_limit
                   && (static_cast<unsigned char>(*scan) < '0'
                       || static_cast<unsigned char>(*scan) > '9')) {
                ++scan;
            }

            if (scan < num_limit) {
                // Skip optional cue sequence number digits.
                while (scan < end && static_cast<unsigned char>(*scan) >= '0'
                       && static_cast<unsigned char>(*scan) <= '9') {
                    ++scan;
                }

                const char* after_num = scan;
                if (parse_time(after_num, end, start_ms, true)
                    && parse_time(after_num, end, end_ms, false)) {
                    cur = after_num;
                    parsed_times = true;
                    break;
                }
            }

            // Retry: skip to next blank line.
            skip_blank_line(cur, end);
            while (cur < end && static_cast<unsigned char>(*cur) <= 0x20u) {
                ++cur;
            }
        }

        if (!parsed_times) {
            if (packed_entries_.empty()) {
                return std::unexpected(
                    Error{ErrorCode::SubtitleParseError, "Error: couldn't parse subtitles file."});
            }

            break;
        }

        // Advance past rest of timestamp line to text start (skip \r / \n).
        while (cur < end && *cur != '\n') {
            ++cur;
        }

        int nl = 0;
        while (cur < end && (*cur == '\n' || *cur == '\r')) {
            if (*cur == '\n') {
                ++nl;
            }
            ++cur;
            if (nl >= 2) {
                break;
            }
        }

        const char* text_begin = cur;
        if (nl < 2) {
            skip_blank_line(cur, end);
        }
        const char* text_end = cur;

        // Trim trailing whitespace on cue text.
        while (text_end > text_begin && static_cast<unsigned char>(text_end[-1]) <= 0x20u) {
            --text_end;
        }

        const uint32_t text_off = static_cast<uint32_t>(text_arena_.size());
        if (text_off > 0xFFFFFu) {
            return std::unexpected(
                Error{ErrorCode::SubtitleTooLarge, "Error: couldn't parse subtitles file."});
        }
        text_arena_.append(text_begin, static_cast<size_t>(text_end - text_begin));
        text_arena_.push_back('\0');

        // Advance past blank-line whitespace after cue.
        while (cur < end && static_cast<unsigned char>(*cur) <= 0x20u) {
            ++cur;
        }

        const uint32_t clamped_start = std::min<uint32_t>(start_ms, 0x0FFFFFFFu);
        uint32_t dur = 0;

        if (end_ms > clamped_start) {
            dur = std::min<uint32_t>(end_ms - clamped_start, 0xFFFFu);
            max_end_ms_ = std::max(max_end_ms_, clamped_start + dur);
        }

        const uint64_t rec = (static_cast<uint64_t>(clamped_start) << 36)
            | (static_cast<uint64_t>(dur) << 20) | static_cast<uint64_t>(text_off & 0xFFFFFu);

        if (!packed_entries_.empty() && rec < prev_rec) {
            needs_sort = true;
        }

        prev_rec = rec;
        packed_entries_.push_back(rec);
    }

    if (packed_entries_.empty()) {
        return std::unexpected(
            Error{ErrorCode::SubtitleParseError, "Error: couldn't parse subtitles file."});
    }

    if (needs_sort) {
        std::sort(packed_entries_.begin(), packed_entries_.end());
    }

    return {};
}

Expected<void> SubtitleTrack::load_from_file(std::string_view path) {
    std::string p(path);
    std::FILE* fp = std::fopen(p.c_str(), "rb");
    if (!fp) {
        return std::unexpected(Error{ErrorCode::IOError, "Error opening file."});
    }

    std::fseek(fp, 0, SEEK_END);
    const long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || static_cast<size_t>(sz) >= kMaxSrtBytes) {
        std::fclose(fp);

        return std::unexpected(Error{ErrorCode::SubtitleTooLarge, "Out of memory."});
    }

    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    const size_t got = std::fread(buf.data(), 1, buf.size(), fp);
    std::fclose(fp);
    if (got != buf.size()) {
        return std::unexpected(Error{ErrorCode::IOError, "Error reading file."});
    }

    return load_from_memory(buf);
}

std::optional<SubtitleCue> SubtitleTrack::by_index(uint32_t idx) const noexcept {
    if (idx >= packed_entries_.size()) {
        return std::nullopt;
    }

    const uint64_t rec = packed_entries_[idx];
    const uint32_t start_ms = static_cast<uint32_t>(rec >> 36);
    const uint32_t dur_ms = static_cast<uint32_t>((rec >> 20) & 0xFFFFu);
    const uint32_t text_off = static_cast<uint32_t>(rec & 0xFFFFFu);

    if (text_off >= text_arena_.size()) {
        return std::nullopt;
    }

    return SubtitleCue{
        .start_ms = start_ms,
        .end_ms = start_ms + dur_ms,
        .text = std::string_view(text_arena_.c_str() + text_off),
    };
}

std::optional<SubtitleCue> SubtitleTrack::current(uint32_t time_ms, int32_t* overlap_index)
    const noexcept {
    if (packed_entries_.empty()) {
        return std::nullopt;
    }

    const uint32_t first_start = static_cast<uint32_t>(packed_entries_.front() >> 36);
    if (time_ms < first_start || time_ms > max_end_ms_) {
        return std::nullopt;
    }

    // Exact binary search window from BinkCurrentSubtitle (narrow until <= 32, back up 4, scan 37).
    const uint32_t n = static_cast<uint32_t>(packed_entries_.size());
    uint32_t lo = 0;
    uint32_t hi = n;
    const uint64_t key = static_cast<uint64_t>(time_ms) << 36;

    while (lo < hi && (hi - lo) > 32u) {
        const uint32_t mid = (lo + hi) >> 1;
        if (packed_entries_[mid] >= key) {
            hi = mid;
        } else {
            lo = mid + 1u;
        }
    }

    const uint32_t scan_begin = lo >= 4u ? (lo - 4u) : 0u;
    const uint32_t scan_end = std::min<uint32_t>(n, scan_begin + 37u);
    int32_t skip = overlap_index ? *overlap_index : 0;

    for (uint32_t i = scan_begin; i < scan_end; ++i) {
        const uint64_t rec = packed_entries_[i];
        const uint32_t start_ms = static_cast<uint32_t>(rec >> 36);

        if (start_ms <= time_ms) {
            const uint32_t end_ms = start_ms + static_cast<uint32_t>((rec >> 20) & 0xFFFFu);

            if (end_ms >= time_ms && skip-- == 0) {
                if (overlap_index) {
                    ++(*overlap_index);
                }

                const uint32_t text_off = static_cast<uint32_t>(rec & 0xFFFFFu);

                return SubtitleCue{
                    .start_ms = start_ms,
                    .end_ms = end_ms,
                    .text = std::string_view(text_arena_.c_str() + text_off),
                };
            }
        }
    }

    return std::nullopt;
}

}  // namespace bink2
