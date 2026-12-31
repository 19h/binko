#include "bink2/encoder/input_list.hpp"

#include "bink2/core/switch_value.hpp"

#include <algorithm>
#include <utility>

namespace bink2 {
namespace {

bool is_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

bool is_letter(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool is_blank(char c) noexcept {
    return static_cast<unsigned char>(c) <= ' ';
}

char upper(char c) noexcept {
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

char char_at(std::string_view text, size_t pos) noexcept {
    return pos < text.size() ? text[pos] : '\0';
}

std::string trim(std::string_view text) {
    while (!text.empty() && is_blank(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && is_blank(text.back())) {
        text.remove_suffix(1);
    }

    return std::string(text);
}

// The next slash outside of quotes, or npos.
size_t find_switch(std::string_view text, size_t pos) noexcept {
    for (; pos < text.size() && text[pos] != '/'; ++pos) {
        if (text[pos] != '"') {
            continue;
        }

        pos = text.find('"', pos + 1);
        if (pos == std::string_view::npos) {
            return pos;
        }
    }

    return pos < text.size() ? pos : std::string_view::npos;
}

// The position behind the name of the switch at the slash, or npos when it is
// another switch.
size_t match_switch(std::string_view text, size_t slash, std::string_view name) noexcept {
    const std::string_view rest = text.substr(slash + 1);
    if (rest.size() < name.size()
        || !std::equal(name.begin(), name.end(), rest.begin(), [](char a, char b) {
               return upper(a) == upper(b);
           })) {
        return std::string_view::npos;
    }

    return is_letter(char_at(rest, name.size())) ? std::string_view::npos : slash + 1 + name.size();
}

size_t match_switch(
    std::string_view text,
    size_t slash,
    std::string_view name,
    std::string_view short_name) noexcept {
    const size_t end = match_switch(text, slash, name);

    return end != std::string_view::npos ? end : match_switch(text, slash, short_name);
}

size_t skip_switch(std::string_view text, size_t slash) noexcept {
    size_t pos = slash + 1;
    if (is_letter(char_at(text, pos))) {
        while (is_letter(char_at(text, pos))) {
            ++pos;
        }
    } else if (pos < text.size()) {
        ++pos;
    }

    const char quote = char_at(text, pos);
    if (quote == '"' || quote == '\'') {
        pos = text.find(quote, pos + 1);

        return pos == std::string_view::npos ? text.size() : pos + 1;
    }

    while (pos < text.size() && !is_blank(text[pos]) && text[pos] != '/') {
        ++pos;
    }

    return pos;
}

// Takes /Include and its frames out of the line. False when they are invalid.
bool take_include(std::string& line, FrameList& frames) {
    for (size_t at = find_switch(line, 0); at != std::string::npos;
         at = find_switch(line, skip_switch(line, at))) {
        size_t end = match_switch(line, at, "Include", "I");
        if (end == std::string::npos) {
            continue;
        }

        auto list = FrameList::read(line, end);
        if (!list) {
            return false;
        }

        frames = std::move(*list);
        line.erase(at, end - at);

        return true;
    }

    return true;
}

// Takes /Loop# out of the line and returns its number, or 0.
int32_t take_loop(std::string& line) {
    for (size_t at = find_switch(line, 0); at != std::string::npos;
         at = find_switch(line, skip_switch(line, at))) {
        const size_t begin = match_switch(line, at, "Loop", "L");
        if (begin == std::string::npos) {
            continue;
        }

        size_t end = char_at(line, begin) == '-' ? begin + 1 : begin;
        if (!is_digit(char_at(line, end))) {
            continue;
        }

        while (is_digit(char_at(line, end)) || char_at(line, end) == '+') {
            ++end;
        }

        if (is_letter(char_at(line, end))) {
            continue;
        }

        const int32_t value =
            parse_rad_integer(std::string_view(line).substr(begin, end - begin)).value_or(0);
        line.erase(at, end - at);

        return value;
    }

    return 0;
}

uint32_t read_number(std::string_view text, size_t pos) noexcept {
    size_t end = pos;
    while (is_digit(char_at(text, end))) {
        ++end;
    }

    return static_cast<uint32_t>(parse_rad_integer(text.substr(pos, end - pos)).value_or(0));
}

}  // namespace

bool is_input_series(std::string_view name) noexcept {
    return name.find('?') != std::string_view::npos;
}

InputWalker InputWalker::series(std::string pattern, Purpose purpose) {
    return InputWalker(std::move(pattern), purpose, false);
}

InputWalker InputWalker::list(std::string text, Purpose purpose) {
    return InputWalker(std::move(text), purpose, true);
}

std::string InputWalker::read_line() {
    const size_t end = text_.find('\n', pos_);
    std::string line = text_.substr(pos_, end - pos_);
    pos_ = end == std::string::npos ? text_.size() : end + 1;

    while (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }

    return line;
}

void InputWalker::start_series(const std::string& line, size_t star) {
    // The numbers a series without an end runs to; opening it fails at the first
    // file that is missing.
    constexpr uint32_t kOpenEnd = 0x3FFFFFFE;

    pattern_ = line.substr(0, star);
    mirror_ = 0;

    if (purpose_ == Purpose::kSound) {
        // Of a series that counts down, only the first number has its sound.
        uint32_t last = 0;
        number_ = 0;

        if (star != std::string::npos) {
            number_ = last = read_number(line, star + 1);

            if (const size_t dash = line.find('-', star); dash != std::string::npos) {
                last = read_number(line, dash + 1);
            }
        }

        end_ = last != 0 ? last + 1 : 0;

        return;
    }

    uint32_t first = 1;
    uint32_t last = kOpenEnd + 1;

    if (star != std::string::npos) {
        first = read_number(line, star + 1);
        last = first + kOpenEnd;

        if (const size_t dash = line.find('-', star); dash != std::string::npos) {
            last = std::min(last, read_number(line, dash + 1));
        }

        if (first > last) {
            mirror_ = first + last;
            std::swap(first, last);
        }
    }

    number_ = first;
    end_ = last + 1;
}

std::string InputWalker::series_name() {
    // The question marks take the last digits; more digits go before the first one.
    std::string digits = std::to_string(mirror_ != 0 ? mirror_ - number_ : number_);
    ++number_;

    std::string name = pattern_;
    size_t first = std::string::npos;

    for (size_t i = name.size(); i-- > 0;) {
        if (name[i] != '?') {
            continue;
        }

        first = i;
        name[i] = digits.empty() ? '0' : digits.back();
        if (!digits.empty()) {
            digits.pop_back();
        }
    }

    if (first != std::string::npos) {
        name.insert(first, digits);
    }

    return name;
}

std::optional<InputEntry> InputWalker::next() {
    InputEntry entry;

    if (repeats_ > 0) {
        --repeats_;
        entry = repeated_;
    } else {
        entry = number_ < end_ ? InputEntry{series_name(), {}} : next_line();
    }

    if (entry.name.empty()) {
        return std::nullopt;
    }

    return entry;
}

InputEntry InputWalker::next_line() {
    for (;;) {
        const bool at_end = pos_ >= text_.size();
        InputEntry entry;
        std::string line = is_list_ ? read_line() : text_;

        if (purpose_ == Purpose::kSound && trim(line).starts_with('#')) {
            line.clear();
        }

        repeats_ = 0;

        if (!take_include(line, entry.frames)) {
            return {trim(line), {}};
        }

        repeats_ = std::max(take_loop(line), 1) - 1;
        line = trim(line);

        if (line.starts_with('#')) {
            line.clear();
            repeats_ = 0;
        }

        if (const size_t mark = line.find('?'); mark != std::string::npos) {
            const bool has_ended = !is_list_ && end_ != 0;

            start_series(line, line.find('*', mark));

            if (has_ended) {
                return {};
            }

            return {series_name(), {}};  // even when the end is before the first number
        }

        if (line.empty() && is_list_) {
            if (!at_end) {
                continue;
            }

            pos_ = 0;
        }

        entry.name = std::move(line);

        if (repeats_ > 0) {
            repeated_ = entry;
        }

        return entry;
    }
}

void InputWalker::rewind() noexcept {
    number_ = end_ = 0;
    repeats_ = 0;
    pos_ = 0;
}

}  // namespace bink2
