#pragma once

#include "bink2/audio/sound_source.hpp"
#include "bink2/core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace bink2 {

// The first video and the first sound of an uncompressed AVI file, cut and extended the
// way RAD sees them through Media Foundation, which is GStreamer under Wine: the longest
// stream gives the length of the clip, rounded down to whole frames. The last picture stays
// for the rest of a longer sound, and silence follows a shorter one.
//
// Streams in a format that GStreamer doesn't know are ignored, as RAD does. Files with
// compressed streams are refused, since RAD's result depends on the decoders of the machine.
class AviFile {
public:
    // With needs_pictures == false, only the sound counts, and the video may be of a kind
    // that read_picture() can't read.
    [[nodiscard]] static Expected<AviFile> parse(
        std::vector<uint8_t> file,
        bool needs_pictures = true);

    // Without pictures, there is sound, and the other numbers are 0.
    [[nodiscard]] bool has_pictures() const noexcept {
        return width_ != 0;
    }

    [[nodiscard]] uint32_t width() const noexcept {
        return width_;
    }

    [[nodiscard]] uint32_t height() const noexcept {
        return height_;
    }

    [[nodiscard]] uint32_t fps_num() const noexcept {
        return fps_num_;
    }

    [[nodiscard]] uint32_t fps_den() const noexcept {
        return fps_den_;
    }

    // May be 0: RAD refuses such a clip.
    [[nodiscard]] uint32_t frame_count() const noexcept {
        return frame_count_;
    }

    // How many of the frames have a picture of their own. RAD skips empty ones, so that the
    // next one takes their place, and stops at the first one that the end of the file cuts.
    [[nodiscard]] size_t picture_count() const noexcept {
        return pictures_.size();
    }

    // The picture that RAD shows for this one. That's another one if its chunk is too small:
    // GStreamer converts the pictures in turns in two buffers, or in one if there is a
    // palette, and leaves the buffer as it is then. nullopt stands for memory that held
    // something else before. Of pictures with a single row, it shows only the first one.
    [[nodiscard]] std::optional<size_t> shown_picture(size_t index, bool is_second_pass = false)
        const noexcept;

    // The pixels of a picture in B, G, R, A order, without padding. Without an index, they
    // come from memory full of zeros, which is black in RGB and green in YUV formats.
    [[nodiscard]] std::vector<uint8_t> read_picture(std::optional<size_t> index) const;

    [[nodiscard]] const std::optional<SoundClip>& sound() const noexcept {
        return sound_;
    }

private:
    enum class Format : uint8_t {
        kI420,
        kYv12,
        kYuy2,
        kUyvy,
        kPalette,
        kBgr,
        kBgra,
        kOther,       // one that RAD can't read, or only with a decoder
        kRunLengths,  // the same, but the sound can be read in any case
        kUnknown
    };

    struct Chunk {
        size_t offset{0};
        size_t size{0};
    };

    [[nodiscard]] static Format format_of(uint32_t code, uint32_t bits) noexcept;
    [[nodiscard]] uint32_t stride() const noexcept;
    [[nodiscard]] uint32_t chroma_stride() const noexcept;
    [[nodiscard]] size_t pixel_bytes() const noexcept;
    [[nodiscard]] bool is_complete(const Chunk& chunk) const noexcept;

    std::vector<uint8_t> file_;
    std::vector<Chunk> pictures_;

    Format format_{Format::kUnknown};
    bool bottom_up_{false};
    std::vector<uint8_t> palette_;  // B, G, R, A; empty if the file has none that is usable

    uint32_t width_{0};
    uint32_t height_{0};
    uint32_t fps_num_{0};
    uint32_t fps_den_{0};
    uint32_t frame_count_{0};

    std::optional<SoundClip> sound_;
};

}  // namespace bink2
