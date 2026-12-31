#pragma once

#include "bink2/audio/sound_source.hpp"
#include "bink2/core/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace bink2 {

// A Smacker file with the pictures and the sound that RAD's player gets from it, also
// when the file is damaged. Like RAD, it ignores that a picture can be meant to be shown
// at twice its height.
class SmackerFile {
public:
    // The Smacker starts at the given offset of the file.
    [[nodiscard]] static Expected<SmackerFile> parse(std::vector<uint8_t> file, size_t offset = 0);

    [[nodiscard]] uint32_t width() const noexcept;
    [[nodiscard]] uint32_t height() const noexcept;
    [[nodiscard]] uint32_t fps_num() const noexcept;
    [[nodiscard]] uint32_t fps_den() const noexcept;  // can be 0
    [[nodiscard]] uint32_t frame_count() const noexcept;

    // The pixels of a frame in B, G, R, A order. A picture builds on the ones before it, so
    // reading an earlier frame than the last time means going back to the first one.
    [[nodiscard]] const std::vector<uint8_t>& read_frame(uint32_t index);

    // Goes back to the first frame, unless there was a read error before: then RAD's player
    // stays where it is, and so does its picture.
    void rewind();

    // The track that RAD takes for a number from 1 on, counted from 0: the seventh for
    // all numbers above 7, and the first one there is for 0. nullopt if there is none.
    [[nodiscard]] std::optional<uint32_t> find_track(uint32_t number) const;

    // The sound of a track that find_track returned; nullopt if RAD refuses its format.
    [[nodiscard]] std::optional<SoundClip> sound(uint32_t track) const;

private:
    static constexpr uint32_t kTracks = 7;

    struct Movie;  // the file and what its header says

    // Goes through the frames of a file.
    class Player {
    public:
        explicit Player(std::shared_ptr<const Movie> movie);
        Player(Player&&) = default;
        Player& operator=(Player&&) = default;

        void next();
        void rewind();

        [[nodiscard]] uint32_t frame() const noexcept {
            return frame_;
        }

        [[nodiscard]] bool has_failed() const noexcept {
            return has_failed_;
        }

        [[nodiscard]] std::span<const uint8_t> picture() const noexcept {
            return picture_;
        }

        [[nodiscard]] std::span<const uint8_t> track(size_t i) const noexcept {
            return tracks_[i];
        }

        [[nodiscard]] const std::array<uint8_t, 768>& palette() const noexcept {
            return palette_;
        }

        // How many bytes of RAD's memory follow a part of the frame. Bink Audio reads some of
        // them if a packet is damaged.
        [[nodiscard]] size_t bytes_behind(std::span<const uint8_t> part) const noexcept {
            return static_cast<size_t>(
                memory_.data() + memory_.size() - (part.data() + part.size()));
        }

    private:
        void load();
        void read_palette(std::span<const uint8_t> commands);

        std::shared_ptr<const Movie> movie_;
        std::vector<uint8_t> memory_;  // the frame over what is left of older ones, or all frames
        uint32_t frame_{0};
        bool has_failed_{false};
        std::array<uint8_t, 768> palette_{};
        std::array<std::span<const uint8_t>, kTracks> tracks_{};
        std::span<const uint8_t> picture_{};
    };

    explicit SmackerFile(std::shared_ptr<const Movie> movie);

    void decode_picture();
    void show_picture();

    std::shared_ptr<const Movie> movie_;
    Player player_;
    std::vector<uint8_t> pixels_;  // indices into the palette
    std::vector<uint8_t> shown_;   // the last picture, with colours
    uint32_t read_{0};             // the number of frames read since the start
};

}  // namespace bink2
