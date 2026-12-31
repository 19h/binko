#pragma once

#include "bink2/video/frame_list.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace bink2 {

// One file of an input.
struct InputEntry {
    std::string name;
    FrameList frames;  // of /Include on its line in a list file

    [[nodiscard]] bool operator==(const InputEntry&) const = default;
};

// Walks through the files of a numbered series such as shot???.png*1-20, or of a
// list file, in the order in which RAD reads them.
//
// A list file has one file or series per line. A line may hold /Include(frames)
// and /Loop#, which repeats the file; '#' starts a comment. RAD walks through the
// input for the pictures and for the sound, and the two walks treat some series
// differently.
//
// RAD walks at least twice, to open the files and to read them, and what the first
// walk leaves behind changes the next one. A series with /Loop is the usual reason:
// what gets repeated is the last file that was not in a series, or, if there was
// none, an empty name, which ends the walk.
class InputWalker {
public:
    enum class Purpose : uint8_t {
        kPictures,
        kSound
    };

    [[nodiscard]] static InputWalker series(std::string pattern, Purpose purpose);
    [[nodiscard]] static InputWalker list(std::string text, Purpose purpose);

    // The next file, or nullopt at the end, after which it goes on from the start.
    // A line with an invalid /Include is returned as it is, so that opening it fails.
    [[nodiscard]] std::optional<InputEntry> next();

    // Goes to the start of the list file, as after opening the files. Nothing else changes.
    void restart_file() noexcept {
        pos_ = 0;
    }

    // What RAD does before its second pass. Only the file to repeat stays.
    void rewind() noexcept;

    // After the first file: whether this is a series of sound files without an end. That
    // happens when its last number is 0.
    [[nodiscard]] bool is_endless() const noexcept {
        return !is_list_ && purpose_ == Purpose::kSound && end_ == 0;
    }

    [[nodiscard]] bool operator==(const InputWalker&) const = default;

private:
    InputWalker(std::string text, Purpose purpose, bool is_list)
        : text_(std::move(text))
        , purpose_(purpose)
        , is_list_(is_list) {
    }

    [[nodiscard]] InputEntry next_line();
    [[nodiscard]] std::string read_line();
    void start_series(const std::string& line, size_t star);
    [[nodiscard]] std::string series_name();

    std::string text_;  // the list file, or the series
    size_t pos_{0};
    Purpose purpose_;
    bool is_list_;

    int32_t repeats_{0};  // how often repeated_ still comes
    InputEntry repeated_;

    std::string pattern_;
    uint32_t number_{0};
    uint32_t end_{0};
    uint32_t mirror_{0};  // for a series that counts down: the first plus the last number
};

// Whether the name is a series: it has a '?'.
[[nodiscard]] bool is_input_series(std::string_view name) noexcept;

}  // namespace bink2
