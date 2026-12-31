#pragma once

#include "bink2/formats/image_reader.hpp"
#include "bink2/audio/sound_source.hpp"
#include "bink2/core/types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace bink2 {

// A QuickTime file as RAD's own reader takes it: uncompressed pictures, Animation, PNG,
// Photo JPEG and ProRes, and PCM or IMA ADPCM sound. RAD leaves other codecs to Windows.
class MovFile {
public:
    // With needs_pictures == false, the pictures may have any codec: only the sound counts
    // then. There must still be a video track, whose length limits the sound.
    [[nodiscard]] static Expected<MovFile> open(
        const std::string& path,
        bool needs_pictures = true);

    // False if the pictures have no size or, in damaged files, no codec.
    [[nodiscard]] bool has_pictures() const noexcept;

    MovFile(MovFile&&) noexcept;
    MovFile& operator=(MovFile&&) noexcept;
    ~MovFile();

    [[nodiscard]] uint32_t width() const noexcept;
    [[nodiscard]] uint32_t height() const noexcept;
    [[nodiscard]] uint32_t fps_num() const noexcept;
    [[nodiscard]] uint32_t fps_den() const noexcept;
    [[nodiscard]] uint32_t frame_count() const noexcept;
    [[nodiscard]] bool has_alpha() const noexcept;

    // Codecs with more than 8 bits give linear light, like OpenEXR files.
    [[nodiscard]] bool is_float() const noexcept;
    // The highest brightness of a PQ or HLG file, 0 for all others.
    [[nodiscard]] uint32_t peak_nits() const noexcept;

    // Whether Windows can play the file, too. It gets other pixels then, and RAD asks it first
    // for files with an extension like .mp4 or .avi.
    [[nodiscard]] bool is_known_to_windows() const noexcept;

    // The next frame to read. Reading goes on with the one after it.
    void go_to(uint32_t frame) noexcept;

    // Reads a frame. RAD doesn't stop at one that it can't read: it shows the last picture
    // again, and tries the same frame once more when it is asked for the next one.
    [[nodiscard]] Picture read_next();

    // Reads the sound, if there is some in a format that RAD's reader knows.
    [[nodiscard]] std::optional<SoundClip> sound() const;

private:
    struct State;
    explicit MovFile(std::unique_ptr<State> state) noexcept;

    std::unique_ptr<State> state_;
};

}  // namespace bink2
