#pragma once

#include "bink2/encoder/clip_sound.hpp"
#include "bink2/formats/image_reader.hpp"
#include "bink2/core/switch_value.hpp"
#include "bink2/core/types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace bink2 {

struct ClipInfo {
    uint32_t width{0};
    uint32_t height{0};
    uint32_t fps_num{0};
    uint32_t fps_den{1};
    uint32_t frame_count{0};
    bool has_alpha{false};   // or could have: RAD takes video files for opaque pictures with alpha
    bool is_float{false};    // OpenEXR files, HDR Bink files and QuickTime files with more than 8
                             // bits
    uint64_t file_bytes{0};  // of all files; the automatic data rate depends on it
    uint32_t peak_nits{10000};  // the highest that floats can reach
    bool is_hdr{false};  // RAD takes all float pictures for HDR except those of a QuickTime file
                         // that doesn't say so

    [[nodiscard]] RadFrameRate rate() const noexcept {
        return {fps_num, fps_den};
    }

    void set_rate(RadFrameRate rate) noexcept {
        fps_num = rate.num;
        fps_den = rate.den;
    }
};

// The pictures and the sound of an input, as RAD's Bink command reads them.
//
// The first file of a list or a series decides the size, the frame rate and
// whether there is alpha. Pictures of other sizes keep their size here. The rate
// is the one in the file, which RAD reduces after it has used it for /Include.
class ClipSource {
public:
    virtual ~ClipSource() = default;

    [[nodiscard]] const ClipInfo& info() const noexcept {
        return info_;
    }

    // Replaces the frame rate, as /ForceFrameRate does.
    void force_frame_rate(RadFrameRate rate) noexcept {
        info_.set_rate(rate);
    }

    // How many threads of RAD's decoder read Bink files: as many as there are processors,
    // or as /CPUs says, but not more than this. That can change the pictures of damaged
    // files and of BIKf, BIKg and BIKh, see OpenOptions::rad_threads. To be called before
    // the first read.
    static constexpr uint32_t kMaxRadThreads = 8;

    virtual void use_rad_threads(uint32_t /*threads*/) {
    }

    [[nodiscard]] virtual Expected<Picture> read(uint32_t frame) = 0;

    // Tells that RAD's encoder would go back to the first frame now, for its second
    // pass. That makes a difference for damaged files. A list opens its files again.
    virtual void start_second_pass() {
    }

    // nullopt without sound. A list has sound only if all of its files do. A Bink
    // file can have several tracks; input_track is the ID of the one to read.
    [[nodiscard]] virtual std::optional<ClipSoundSource> sound(
        [[maybe_unused]] uint32_t input_track) const {
        return std::nullopt;
    }

protected:
    ClipInfo info_;
};

// Opens a Bink, Smacker, QuickTime, Y4M (y4m_reader.hpp), uncompressed AVI, WAV or picture
// file, a program (.exe or .scr) that plays a Smacker file, a list file (.lst) or a numbered
// series such as "shot???.png*1-20". A WAV file is a black 4x4 clip at 15 frames per second. A
// forced rate replaces the rate of every file.
//
// Windows paths work as in Wine, where Z:\ is the root directory.
[[nodiscard]] Expected<std::unique_ptr<ClipSource>> open_clip(
    const std::string& input,
    RadFrameRate forced_rate = {});

// The sound of such an input, whose pictures may be missing or unreadable.
[[nodiscard]] Expected<ClipSoundSource> open_sound(const std::string& input, uint32_t input_track);

}  // namespace bink2
