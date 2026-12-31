// Combines files into one input in the way RAD does.
#include "bink2/encoder/clip_source.hpp"

#include "bink2/formats/avi_reader.hpp"
#include "bink2/video/decoder.hpp"
#include "bink2/encoder/input_list.hpp"
#include "bink2/formats/mov_reader.hpp"
#include "bink2/formats/smacker_reader.hpp"
#include "bink2/formats/y4m_reader.hpp"
#include "formats/player_file.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string_view>
#include <utility>

namespace bink2 {
namespace {

using Purpose = InputWalker::Purpose;

constexpr uint32_t kMaxBinkSide = 16384;  // that RAD's own reader takes
constexpr std::string_view kZip{"PK\x03\x04"};

std::unexpected<Error> bad_clip(const std::string& name, std::string_view reason) {
    return std::unexpected(Error{ErrorCode::InvalidArgument, name + ": " + std::string(reason)});
}

uint64_t file_bytes(const std::string& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);

    return error ? 0u : size;
}

bool has_extension(std::string_view path, std::string_view extension) noexcept {
    if (path.size() < extension.size()) {
        return false;
    }
    path.remove_prefix(path.size() - extension.size());

    return std::equal(path.begin(), path.end(), extension.begin(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == b;
    });
}

bool has_one_of(
    std::string_view path,
    std::initializer_list<std::string_view> extensions) noexcept {
    return std::ranges::any_of(extensions, [&](std::string_view e) {
        return has_extension(path, e);
    });
}

// Windows paths as Wine maps them, unless there is a file of that very name.
std::string native_path(std::string path) {
    if (file_bytes(path) != 0) {
        return path;
    }
    if (path.size() >= 2 && (path[0] == 'Z' || path[0] == 'z') && path[1] == ':') {
        path.erase(0, 2);
    }
    std::replace(path.begin(), path.end(), '\\', '/');

    return path;
}

// The file that RAD opens for a path without an extension: the first one that exists with one
// of these. The files of that very name, which RAD refuses, come last.
std::string complete_path(const std::string& path) {
    const size_t mark = path.find_last_of("./\\:");
    if (mark != std::string::npos && path[mark] == '.') {
        return path;
    }
    for (const std::string_view extension :
         {".bik",
          ".bk2",
          ".smk",
          ".wav",
          ".bmp",
          ".tga",
          ".mov",
          ".qt",
          ".tif",
          ".tiff",
          ".jpg",
          ".jpeg"}) {
        const std::string lower = path + std::string(extension);
        if (file_bytes(lower) != 0) {
            return lower;
        }

        std::string upper = path;
        for (const char c : extension) {
            upper += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        if (file_bytes(upper) != 0) {
            return upper;
        }
    }

    return path;
}

Picture picture_from_i420(const ClipInfo& info, const uint8_t* planes) {
    Picture pic;
    pic.width = info.width;
    pic.height = info.height;
    pic.has_alpha = info.has_alpha;
    pic.bgra.resize(static_cast<size_t>(pic.width) * pic.height * 4u);

    const uint32_t cw = (pic.width + 1u) / 2u;
    const uint32_t ch = (pic.height + 1u) / 2u;
    const uint8_t* const cb = planes + static_cast<size_t>(pic.width) * pic.height;

    convert_i420_to_bgra_rad(
        planes,
        cb,
        cb + static_cast<size_t>(cw) * ch,
        pic.width,
        pic.height,
        pic.width,
        cw,
        pic.bgra.data(),
        pic.width * 4u);

    return pic;
}

class Y4mClip final : public ClipSource {
public:
    static Expected<std::unique_ptr<ClipSource>> open(const std::string& path) {
        auto y4m = Y4mFile::open(path);
        if (!y4m) {
            return bad_clip(path, y4m.error().message);
        }

        auto clip = std::make_unique<Y4mClip>(std::move(*y4m), path);
        const Y4mFile& file = clip->file_;
        clip->info_ = {
            file.width(),
            file.height(),
            file.fps_num(),
            file.fps_den(),
            file.frame_count(),
            true,
            false,
            file_bytes(path)};

        return clip;
    }

    Y4mClip(Y4mFile file, std::string path)
        : file_(std::move(file))
        , path_(std::move(path)) {
    }

    Expected<Picture> read(uint32_t frame) override {
        // As for AVI files, the last picture that was read stays.
        if (frame < file_.picture_count()) {
            shown_ = frame;
        }
        if (!shown_) {
            return bad_clip(path_, "There is no picture for the first frame.");
        }

        auto pixels = file_.read_picture(*shown_);
        if (!pixels) {
            return bad_clip(path_, pixels.error().message);
        }

        Picture pic;
        pic.width = info_.width;
        pic.height = info_.height;
        pic.has_alpha = info_.has_alpha;
        pic.bgra = std::move(*pixels);

        return pic;
    }

private:
    Y4mFile file_;
    std::string path_;
    std::optional<uint32_t> shown_;
};

// A file that has only sound. RAD shows black pictures of 4x4 pixels for it.
class SoundOnlyClip final : public ClipSource {
public:
    static Expected<std::unique_ptr<ClipSource>> open_wav(const std::string& path) {
        auto sound = read_wav(read_whole_file(path));
        if (!sound) {
            return bad_clip(path, sound.error().message);
        }

        return std::make_unique<SoundOnlyClip>(std::move(*sound), file_bytes(path));
    }

    SoundOnlyClip(SoundClip sound, uint64_t bytes)
        : sound_(std::move(sound)) {
        // From the bytes and not from the samples, which counts if the last one isn't whole.
        const uint64_t byte_rate = uint64_t{sound_.rate} * sound_.block_bytes();
        info_ = {
            4,
            4,
            15,
            1,
            static_cast<uint32_t>(sound_.total_bytes * 15u / byte_rate + 1u),
            false,
            false,
            bytes};
    }

    Expected<Picture> read(uint32_t) override {
        std::vector<uint8_t> planes(16, 16);
        planes.resize(24, 128);

        return picture_from_i420(info_, planes.data());
    }

    std::optional<ClipSoundSource> sound(uint32_t) const override {
        return ClipSoundSource(sound_);
    }

private:
    SoundClip sound_;
};

class AviClip final : public ClipSource {
public:
    static Expected<std::unique_ptr<ClipSource>> open(const std::string& path, Purpose purpose) {
        const bool needs_pictures = purpose == Purpose::kPictures;
        auto avi = AviFile::parse(read_whole_file(path), needs_pictures);
        if (!avi) {
            return bad_clip(path, avi.error().message);
        }
        if (needs_pictures && !avi->has_pictures()) {
            return std::make_unique<SoundOnlyClip>(*avi->sound(), file_bytes(path));
        }
        if (needs_pictures && avi->frame_count() == 0) {
            return bad_clip(path, "Too short for a single frame.");
        }

        auto clip = std::make_unique<AviClip>();
        clip->info_ = {
            avi->width(),
            avi->height(),
            avi->fps_num(),
            avi->fps_den(),
            avi->frame_count(),
            true,
            false,
            file_bytes(path)};
        clip->avi_ = std::move(*avi);
        clip->path_ = path;

        return clip;
    }

    Expected<Picture> read(uint32_t frame) override {
        // After the end of the pictures RAD repeats the last one that it has read, and
        // that isn't the last one of the file if it skipped that.
        if (frame < avi_.picture_count()) {
            shown_ = frame;
        }
        if (!shown_) {
            return bad_clip(path_, "There is no picture for the first frame, only sound.");
        }

        Picture pic;
        pic.width = info_.width;
        pic.height = info_.height;
        pic.has_alpha = info_.has_alpha;

        const auto shown = avi_.shown_picture(*shown_, is_second_pass_);
        pic.is_damaged = shown != *shown_;
        pic.is_older = pic.is_damaged && shown;
        pic.has_unknown_pixels = !shown;
        pic.bgra = avi_.read_picture(shown);

        return pic;
    }

    void start_second_pass() override {
        is_second_pass_ = true;
    }

    std::optional<ClipSoundSource> sound(uint32_t) const override {
        if (!avi_.sound()) {
            return std::nullopt;
        }

        return ClipSoundSource(*avi_.sound());
    }

private:
    AviFile avi_;
    std::string path_;
    std::optional<uint32_t> shown_;  // the last picture that was read
    bool is_second_pass_{false};
};

// What RAD's reader has in memory of a Bink file. It reads blocks of 128 KB into a
// buffer for about one second, or for everything if that isn't much more. Otherwise
// the buffer is a ring, and going back means reading again. RAD doesn't do
// that any more when a block was shorter than the header made it expect.
class BinkFileBuffer {
public:
    BinkFileBuffer() = default;

    BinkFileBuffer(const BinkDecoder& bink, uint64_t bytes)
        : bytes_(bytes)
        , stated_(bink.total_file_size()) {
        const uint64_t count = bink.total_frames();
        const uint64_t rate = bink.frame_rate();
        const uint64_t divisor = bink.frame_rate_div();
        const uint64_t second = std::max<uint64_t>((rate + divisor / 2) / divisor, 1);
        const auto offsets = bink.frame_offsets();
        const auto at = [&offsets](uint64_t frame) {
            return offsets[frame] & ~uint64_t{3};
        };

        uint64_t most = 0;
        for (uint64_t i = 0; i + second < count; ++i) {
            most = std::max(most, at(i + second) - at(i));
        }
        if (second >= count) {
            most = (at(count) - at(0)) * second / count;
        }

        const uint64_t size = std::max((most + kBlock - 1) / kBlock, uint64_t{2}) * kBlock;
        is_ring_ = size + 2 * kBlock + 0x1000 < stated_ - 8;

        // The buffer is filled when the file is opened.
        const uint64_t end = bink.tables_end() + size;
        filled_ = stated_ <= end ? stated_ : end / kBlock * kBlock;
    }

    // Whether the way back is lost once everything before the position has been used.
    [[nodiscard]] bool is_one_way(uint64_t position) const noexcept {
        position = std::max(position, filled_);

        return is_ring_ && std::min((position + kBlock - 1) / kBlock * kBlock, stated_) > bytes_;
    }

    [[nodiscard]] bool is_one_way_when_opened() const noexcept {
        return is_one_way(0);
    }

private:
    static constexpr uint64_t kBlock = 0x20000;

    uint64_t bytes_{0};   // that there are
    uint64_t stated_{0};  // that the header claims
    uint64_t filled_{0};
    bool is_ring_{false};
};

class BinkClip final : public ClipSource {
public:
    static Expected<std::unique_ptr<ClipSource>> open(const std::string& path) {
        auto clip = std::make_unique<BinkClip>();
        clip->path_ = path;
        clip->start_ = bink_start(path);

        auto video = clip->open_decoder();
        if (!video) {
            return bad_clip(path, video.error().message);
        }
        clip->video_ = std::move(*video);
        const BinkDecoder& v = *clip->video_;
        if (v.width() > kMaxBinkSide || v.height() > kMaxBinkSide) {
            return bad_clip(path, "The file has a corrupt header.");
        }

        clip->info_ = {
            v.width(),
            v.height(),
            v.frame_rate(),
            v.frame_rate_div(),
            v.total_frames(),
            v.has_alpha(),
            v.has_hdr(),
            file_bytes(path)};
        if (v.has_hdr()) {
            clip->info_.peak_nits = static_cast<uint32_t>(std::max(v.colorspace()[5], 0.0f));
        }
        clip->info_.is_hdr = v.has_hdr();

        // In a file that is shorter than its header says, even a frame that just
        // reaches the end counts as a read error.
        const uint64_t bytes = clip->info_.file_bytes - clip->start_;
        clip->buffer_ = BinkFileBuffer(v, bytes);
        clip->readable_ = clip->info_.frame_count;
        if (bytes < v.total_file_size()) {
            while (clip->readable_ != 0
                   && (v.frame_offsets()[clip->readable_] & ~uint64_t{3}) >= bytes) {
                --clip->readable_;
            }
        }

        return clip;
    }

    void use_rad_threads(uint32_t threads) override {
        rad_threads_ = std::clamp(threads, 1u, kMaxRadThreads);
        must_open_ = true;
    }

    // Once RAD's decoder has met bad data or a read error, its picture stays.
    Expected<Picture> read(uint32_t frame) override {
        // The decoder only goes forward, so an earlier frame means starting again.
        if (must_open_ || (frame + 1 < decoded_ && !is_stuck_)) {
            auto video = open_decoder();
            if (!video) {
                return std::unexpected(video.error());
            }
            video_ = std::move(*video);
            decoded_ = 0;
            has_bad_data_ = must_open_ = false;
        }

        while (!is_stuck_ && !has_bad_data_ && decoded_ < std::min(frame + 1, readable_)) {
            if (decoded_ != 0) {
                video_->next_frame();
            }
            has_bad_data_ = !video_->do_frame();
            ++decoded_;
        }
        end_of_pass_ = frame + 1;

        Picture pic;
        pic.width = info_.width;
        pic.height = info_.height;
        pic.has_alpha = info_.has_alpha;
        if (video_->has_hdr()) {
            pic.exr.emplace();
            pic.exr->width = pic.width;
            pic.exr->height = pic.height;
            pic.exr->has_alpha = pic.has_alpha;
            pic.exr->rgba = rad_hdr_bink_to_float(
                video_->active_frame_planes(),
                pic.width,
                pic.height,
                std::span(video_->colorspace()).first<5>());

            return pic;
        }
        pic.bgra.resize(size_t{pic.width} * pic.height * 4u);

        auto copied = video_->copy_to_buffer(
            pic.bgra.data(),
            static_cast<int32_t>(pic.width * 4u),
            pic.height,
            0,
            0,
            SurfaceFormat::BGRA32);
        if (!copied) {
            return std::unexpected(copied.error());
        }

        return pic;
    }

    // Going back to the first frame doesn't clear the error, which is also
    // there when only the frame after the last used one couldn't be read.
    void start_second_pass() override {
        is_stuck_ = has_bad_data_ || (readable_ < info_.frame_count && end_of_pass_ >= readable_)
            || buffer_.is_one_way(end_of(*video_, end_of_pass_ + 1));
    }

    // Tracks with consecutive IDs belong together if they have 6 or 8 channels in
    // all; otherwise a track is on its own.
    std::optional<ClipSoundSource> sound(uint32_t input_track) const override {
        auto first = read_track(input_track);
        if (!first) {
            return std::nullopt;
        }

        uint32_t channels = first->clip.channels;
        uint32_t count = 1;
        uint32_t with_six = 1;
        while (channels < 8) {
            const auto tracks = video_->tracks();
            const auto next = std::find_if(tracks.begin(), tracks.end(), [&](const TrackInfo& t) {
                return t.track_id == input_track + count;
            });
            if (next == tracks.end()) {
                break;
            }
            channels += next->channels;
            ++count;
            if (channels == 6) {
                with_six = count;
            }
        }
        if (channels != 8) {
            count = with_six;
        }

        ClipSoundSource sound;
        sound.parts.push_back(std::move(*first));
        sound.layout = ClipSoundSource::Layout::kTracks;
        // The first one that cannot be opened ends the group.
        for (uint32_t i = 1; i < count; ++i) {
            auto track = read_track(input_track + i);
            if (!track) {
                break;
            }
            sound.parts.push_back(std::move(*track));
        }

        return sound;
    }

private:
    // Where so many frames end in the file.
    [[nodiscard]] static uint64_t end_of(const BinkDecoder& bink, uint32_t frames) {
        return bink.frame_offsets()[std::min(frames, bink.total_frames())] & ~uint64_t{3};
    }

    // Where the Bink starts: RAD also reads one that is stored in a ZIP file, where
    // it skips the headers in front of it.
    [[nodiscard]] static uint64_t bink_start(const std::string& path) {
        uint64_t start = 0;
        std::ifstream file(path, std::ios::binary);
        std::array<uint8_t, 44> head{};
        const auto word = [&head](size_t at) {
            return head[at] | uint32_t{head[at + 1]} << 8;
        };

        while (file.seekg(static_cast<std::streamoff>(start))
               && file.read(reinterpret_cast<char*>(head.data()), head.size())
               && std::equal(kZip.begin(), kZip.end(), head.begin()) && word(8) == 0) {
            start += 30u + word(26) + word(28);
        }

        return start;
    }

    // RAD takes the last track with the ID. The length follows from the number of
    // frames and cuts off the sound, except for that of the last frame. Frames
    // that cannot be read have none.
    [[nodiscard]] std::optional<ClipSoundSource::Part> read_track(uint32_t id) const {
        auto file = open_decoder();
        if (!file) {
            return std::nullopt;
        }

        BinkDecoder& bink = **file;
        (void)bink.set_video_on_off(false);
        std::unique_ptr<AudioTrackStream> track;
        for (const TrackInfo& info : bink.tracks()) {
            if (info.track_id != id) {
                continue;
            }
            auto stream = bink.open_track(info.index);
            track = stream ? std::move(*stream) : nullptr;
        }
        if (track == nullptr) {
            return std::nullopt;
        }

        ClipSoundSource::Part part;
        SoundClip& clip = part.clip;
        clip.rate = track->frequency();
        clip.channels = track->channels();
        clip.bits = 16;
        clip.total_bytes = uint64_t{clip.rate} * info_.frame_count * bink.frame_rate_div()
            / bink.frame_rate() * clip.block_bytes();
        std::vector<uint32_t>& pieces = clip.pieces.emplace();
        std::vector<uint8_t> piece(std::max(track->buffer_size(), 0x4000u));
        uint64_t left = clip.total_bytes;
        if (buffer_.is_one_way_when_opened()) {
            clip.failing_piece = 0;
        }

        for (uint32_t frame = 1; left != 0 && frame <= readable_; ++frame, bink.next_frame()) {
            if (!bink.do_frame()) {
                return std::nullopt;
            }
            // RAD goes to the next frame right after it took the sound of one.
            const bool is_last = frame == readable_ && frame != info_.frame_count;
            if (!clip.failing_piece && (is_last || buffer_.is_one_way(end_of(bink, frame + 1)))) {
                clip.failing_piece = pieces.size();
            }
            uint32_t got = track->decode_current_frame(piece);
            if (frame == info_.frame_count) {
                left = got;
            }
            got = static_cast<uint32_t>(std::min<uint64_t>(got, left));
            left -= got;
            if (got == 0) {
                continue;
            }
            clip.data.insert(clip.data.end(), piece.begin(), piece.begin() + got);
            pieces.push_back(got);
        }

        return part;
    }

    [[nodiscard]] Expected<std::unique_ptr<BinkDecoder>> open_decoder() const {
        OpenOptions options;
        options.open_flags = OpenFlags::Alpha | OpenFlags::SoundTrack
            | OpenFlags::FileOffset;  // of the tracks, none
        options.file_offset = start_;
        options.exact_errors = true;
        options.rad_threads = rad_threads_;

        return BinkDecoder::open(path_, options);
    }

    std::string path_;
    uint64_t start_{0};
    uint32_t rad_threads_{kMaxRadThreads};
    bool must_open_{false};  // the decoder has other settings
    std::unique_ptr<BinkDecoder> video_;
    BinkFileBuffer buffer_;
    uint32_t readable_{0};     // the number of frames before the first read error
    uint32_t decoded_{0};      // the number of frames given to the decoder
    uint32_t end_of_pass_{0};  // the number of frames asked for
    bool has_bad_data_{false};
    bool is_stuck_{false};
};

class SmackerClip final : public ClipSource {
public:
    static Expected<std::unique_ptr<ClipSource>> open(
        const std::string& path,
        uint64_t offset = 0) {
        auto file = SmackerFile::parse(read_whole_file(path), static_cast<size_t>(offset));
        if (!file) {
            return bad_clip(path, file.error().message);
        }
        if (file->fps_den() == 0) {
            return bad_clip(path, "The file has no frame rate.");
        }

        return std::make_unique<SmackerClip>(std::move(*file), file_bytes(path));
    }

    SmackerClip(SmackerFile file, uint64_t bytes)
        : file_(std::make_shared<SmackerFile>(std::move(file))) {
        info_ = {
            file_->width(),
            file_->height(),
            file_->fps_num(),
            file_->fps_den(),
            file_->frame_count(),
            false,
            false,
            bytes};
    }

    Expected<Picture> read(uint32_t frame) override {
        Picture pic;
        pic.width = info_.width;
        pic.height = info_.height;
        pic.bgra = file_->read_frame(frame);

        return pic;
    }

    void start_second_pass() override {
        file_->rewind();
    }

    std::optional<ClipSoundSource> sound(uint32_t input_track) const override {
        const auto track = file_->find_track(input_track);
        auto sound = track ? file_->sound(*track) : std::nullopt;
        if (!sound) {
            return std::nullopt;
        }

        ClipSoundSource source(std::move(*sound));
        // When RAD opens the file again to measure the level, it gives the track counted
        // from 0 where it expects 1 for the first one.
        if (*track != 0) {
            source.open_measured = [file = file_, number = *track]() -> std::optional<SoundClip> {
                const auto measured = file->find_track(number);
                return measured ? file->sound(*measured) : std::nullopt;
            };
        }

        return source;
    }

private:
    std::shared_ptr<SmackerFile> file_;
};

class MovClip final : public ClipSource {
public:
    static Expected<std::unique_ptr<ClipSource>> open(const std::string& path, Purpose purpose) {
        auto movie = MovFile::open(path, purpose == Purpose::kPictures);
        if (!movie) {
            return std::unexpected(movie.error());
        }

        const uint64_t bytes = file_bytes(path);
        if (purpose == Purpose::kPictures && !movie->has_pictures()) {
            auto sound = movie->sound();
            if (!sound || sound->rate == 0) {
                return bad_clip(path, "The QuickTime file has no pictures.");
            }

            return std::make_unique<SoundOnlyClip>(std::move(*sound), bytes);
        }

        if (purpose == Purpose::kPictures && movie->is_known_to_windows()
            && has_one_of(
                path,
                {".mp4", ".mkv", ".avi", ".wmv", ".asf", ".mpg", ".m4v", ".ts", ".m2ts"})) {
            return bad_clip(
                path,
                "RAD leaves these pictures to Windows, unless the extension is .mov.");
        }

        return std::make_unique<MovClip>(std::move(*movie), bytes);
    }

    MovClip(MovFile movie, uint64_t bytes)
        : movie_(std::move(movie)) {
        info_ = {
            movie_.width(),
            movie_.height(),
            movie_.fps_num(),
            movie_.fps_den(),
            movie_.frame_count(),
            movie_.has_alpha(),
            movie_.is_float(),
            bytes};

        info_.is_hdr = movie_.peak_nits() != 0;
        info_.peak_nits = info_.is_hdr ? movie_.peak_nits() : rad_sdr_hdr_nits();
    }

    Expected<Picture> read(uint32_t frame) override {
        // RAD counts the frames that it asked for, not those that could be read, and
        // only tells the reader where to go when it leaves out some of them.
        if (frame != next_) {
            movie_.go_to(frame);
        }
        next_ = frame + 1;

        return movie_.read_next();
    }

    void start_second_pass() override {
        movie_.go_to(0);
        next_ = 0;
    }

    std::optional<ClipSoundSource> sound(uint32_t) const override {
        auto sound = movie_.sound();
        if (!sound) {
            return std::nullopt;
        }

        return ClipSoundSource(std::move(*sound));
    }

private:
    MovFile movie_;
    uint32_t next_{0};
};

class PictureClip final : public ClipSource {
public:
    static Expected<std::unique_ptr<ClipSource>> open(const std::string& path) {
        auto picture = read_picture(path);
        if (!picture) {
            return std::unexpected(picture.error());
        }

        auto clip = std::make_unique<PictureClip>();
        clip->path_ = path;
        clip->info_ = {
            picture->width,
            picture->height,
            15,
            1,
            1,
            picture->has_alpha,
            picture->exr.has_value(),
            file_bytes(path)};
        clip->info_.is_hdr = clip->info_.is_float;
        clip->picture_ = std::move(*picture);

        return clip;
    }

    Expected<Picture> read(uint32_t) override {
        if (!picture_) {
            return read_picture(path_);
        }

        Picture picture = std::move(*picture_);
        picture_.reset();

        return picture;
    }

    [[nodiscard]] const std::string& path() const noexcept {
        return path_;
    }

private:
    std::string path_;
    std::optional<Picture> picture_;  // from opening the file, until it is used
};

std::vector<uint32_t> listed_frames(const FrameList& list, const ClipInfo& info) {
    const auto spans =
        list.resolve(static_cast<int32_t>(info.frame_count), info.fps_num, info.fps_den);
    std::vector<uint32_t> frames;

    for (uint32_t f = 0; f < info.frame_count; ++f) {
        if (find_span(spans, static_cast<int32_t>(f)) != nullptr) {
            frames.push_back(f);
        }
    }

    return frames;
}

// The files of a list or a series, one after the other. RAD opens each of them to add
// up their frames, and again when it gets there to read them.
class JoinedClip final : public ClipSource {
public:
    using Walk = std::function<InputWalker(Purpose)>;

    static Expected<std::unique_ptr<ClipSource>> open(
        const std::string& name,
        const Walk& walk,
        RadFrameRate rate,
        int depth,
        Purpose purpose) {
        auto clip = std::make_unique<JoinedClip>(walk, rate, depth);
        if (purpose == Purpose::kSound) {
            return clip;
        }

        while (auto entry = clip->walker_.next()) {
            if (auto added = clip->add(*entry); !added) {
                return std::unexpected(added.error());
            }
            if (clip->info_.frame_count > static_cast<uint32_t>(INT32_MAX)) {
                return bad_clip(name, "Too many frames.");
            }
        }

        if (clip->info_.frame_count == 0) {
            return bad_clip(name, "No files in the list file.");
        }

        clip->walker_.restart_file();
        clip->start_of_pass_ = clip->walker_;

        return clip;
    }

    JoinedClip(const Walk& walk, RadFrameRate rate, int depth)
        : walker_(walk(Purpose::kPictures))
        , start_of_pass_(walker_)
        , sound_walker_(walk(Purpose::kSound))
        , rate_(rate)
        , depth_(depth) {
    }

    void use_rad_threads(uint32_t threads) override {
        rad_threads_ = threads;
        if (part_) {
            part_->clip->use_rad_threads(threads);
        }
    }

    Expected<Picture> read(uint32_t frame) override {
        // The files are read in order, so an earlier one means starting the pass again.
        if (!part_ || frame < part_->first) {
            part_.reset();
            pictures_.clear();
            walker_ = start_of_pass_;
            if (!first_of_pass_) {
                first_of_pass_ = frame;
            }

            if (auto found = go_to(*first_of_pass_); !found) {
                return std::unexpected(found.error());
            }

            // The files before are opened, but their pictures aren't loaded.
            if (pictures_.size() > 1) {
                pictures_.erase(pictures_.begin(), pictures_.end() - 1);
            }

            // RAD goes to the first frame of the pass by leaving out files. If it is one of a list
            // among them, that list begins with its own first frame all the same, and ends early.
            const uint32_t skipped = *first_of_pass_ - part_->first;
            if (dynamic_cast<const JoinedClip*>(part_->clip.get()) != nullptr) {
                part_->moved_by = part_->frames[skipped] - part_->frames.front();
            }
        }
        if (auto found = go_to(frame); !found) {
            return std::unexpected(found.error());
        }

        auto picture = part_->clip->read(part_->frames[frame - part_->first] - part_->moved_by);
        if (picture && dynamic_cast<const PictureClip*>(part_->clip.get()) != nullptr) {
            add_older(*picture, pictures_, pictures_.size() - 1);
        }

        return picture;
    }

    void start_second_pass() override {
        part_.reset();
        last_pass_ = std::exchange(pictures_, {});
        first_of_pass_.reset();
        walker_.rewind();
        start_of_pass_ = walker_;
    }

    std::optional<ClipSoundSource> sound(uint32_t input_track) const override;

private:
    struct Part {
        std::unique_ptr<ClipSource> clip;
        std::vector<uint32_t> frames;  // that are used of it
        uint32_t first{0};             // the frame of the joined clip at which it starts
        uint32_t moved_by{0};
    };

    [[nodiscard]] Expected<Part> open_part(const InputEntry& entry) const;
    Expected<void> add(const InputEntry& entry);
    Expected<void> go_to(uint32_t frame);
    void add_older(Picture& picture, const std::vector<std::string>& pass, size_t index) const;

    InputWalker walker_;
    InputWalker start_of_pass_;
    InputWalker sound_walker_;
    RadFrameRate rate_;
    int depth_;
    std::optional<uint32_t> rad_threads_;
    std::optional<Part> part_;
    std::optional<uint32_t> first_of_pass_;  // the first frame that was read
    std::vector<std::string> pictures_;
    std::vector<std::string> last_pass_;  // the files with one picture that this pass and the
                                          // last one opened
};

// A file that is only opened for its sound needs no pictures.
Expected<std::unique_ptr<ClipSource>> open_file(
    const std::string& input,
    RadFrameRate rate,
    int depth,
    Purpose purpose = Purpose::kPictures);

Expected<JoinedClip::Part> JoinedClip::open_part(const InputEntry& entry) const {
    const std::string path = native_path(entry.name);
    auto clip = open_file(path, rate_, depth_ + 1);
    if (!clip) {
        return std::unexpected(clip.error());
    }

    Part part;
    part.frames = listed_frames(entry.frames, (*clip)->info());
    if (part.frames.empty()) {
        return bad_clip(path, "The include frames leave no frames to read.");
    }
    part.clip = std::move(*clip);

    return part;
}

Expected<void> JoinedClip::add(const InputEntry& entry) {
    const std::string path = native_path(entry.name);
    // RAD doesn't open the pictures after the first file yet.
    if (info_.frame_count != 0
        && has_one_of(path, {".bmp", ".tga", ".tif", ".tiff", ".jpg", ".jpeg", ".png", ".exr"})) {
        const uint64_t bytes = file_bytes(path);
        if (bytes == 0) {
            return bad_clip(path, "Error opening the file.");
        }
        info_.file_bytes += bytes;
        ++info_.frame_count;

        return {};
    }

    auto part = open_part(entry);
    if (!part) {
        return std::unexpected(part.error());
    }
    const ClipInfo& of_part = part->clip->info();
    if (info_.frame_count == 0) {
        info_ = of_part;
        info_.set_rate(reduced_rate(of_part.rate()));
        info_.frame_count = 0;
        info_.file_bytes = 0;
    }
    info_.file_bytes += of_part.file_bytes;
    info_.frame_count += static_cast<uint32_t>(part->frames.size());

    return {};
}

// Opens the files up to the one with the frame.
Expected<void> JoinedClip::go_to(uint32_t frame) {
    while (!part_ || frame - part_->first >= part_->frames.size()) {
        const uint32_t first =
            part_ ? part_->first + static_cast<uint32_t>(part_->frames.size()) : 0;
        part_.reset();
        auto entry = walker_.next();
        if (!entry) {
            entry = walker_.next();  // but not a third time
        }
        auto part = open_part(entry.value_or(InputEntry{}));
        if (!part) {
            return std::unexpected(part.error());
        }
        part_ = std::move(*part);
        part_->first = first;
        if (const auto* const file = dynamic_cast<const PictureClip*>(part_->clip.get())) {
            pictures_.push_back(file->path());
        }
        if (rad_threads_) {
            part_->clip->use_rad_threads(*rad_threads_);
        }
    }

    return {};
}

// RAD reads up to 32 pictures ahead, but not more than 2 GB. The memory
// of a finished picture is used again for the next one of its size, and where an
// OpenEXR file gives no pixels, that is what the picture shows. This includes the pictures that
// /Include leaves out: RAD loads them too, except those before the first one that is used. Which
// one it is depends on the timing of RAD's threads. This is what comes up most often.
void JoinedClip::add_older(Picture& picture, const std::vector<std::string>& pass, size_t index)
    const {
    if (!picture.exr || (picture.exr->is_loaded && picture.exr->has_row.empty())) {
        return;
    }
    const uint64_t bytes = uint64_t{16} * picture.width * picture.height;
    const size_t distance = std::clamp<uint64_t>((uint64_t{1} << 31) / bytes, 1, 33);
    const std::vector<std::string>* from = &pass;
    size_t older_index = 0;

    if (index >= distance + 2) {
        older_index = index - distance;
    } else if (index == 1 && &pass == &pictures_ && !last_pass_.empty()) {
        from = &last_pass_;
        older_index = last_pass_.size() - 1;
    } else {
        return;
    }
    auto older = read_picture((*from)[older_index]);
    if (!older || !older->exr || older->width != picture.width || older->height != picture.height) {
        return;
    }
    add_older(*older, *from, older_index);
    picture.older = std::make_shared<Picture>(std::move(*older));
}

std::optional<ClipSoundSource::Part> open_sound_part(const InputEntry& entry, int depth) {
    const auto clip = open_file(native_path(entry.name), {}, depth, Purpose::kSound);
    if (!clip) {
        return std::nullopt;
    }
    auto sound = (*clip)->sound(0);
    if (!sound) {
        return std::nullopt;
    }

    if (sound->layout == ClipSoundSource::Layout::kList) {
        return ClipSoundSource::Part{
            {},
            std::nullopt,
            std::make_shared<const ClipSoundSource>(std::move(*sound))};
    }
    ClipSoundSource::Part part = std::move(sound->parts.front());  // of several tracks, the first

    // Only video files have frames that say which part of the sound to use.
    if (!entry.frames.all_frames() && dynamic_cast<const SoundOnlyClip*>(clip->get()) == nullptr) {
        // For anything but Bink files, RAD works out the number of frames from the length of the
        // sound here, so that a frame which has sound for a part of its time doesn't count.
        // If none is left, it uses the whole sound.
        const ClipInfo& info = (*clip)->info();
        uint64_t frames = info.frame_count;
        if (dynamic_cast<const BinkClip*>(clip->get()) == nullptr) {
            frames = info.fps_num * part.clip.samples() / (uint64_t{part.clip.rate} * info.fps_den);
        }

        if (frames != 0) {
            part.ranges = entry.frames.sample_ranges(
                static_cast<int32_t>(frames),
                info.fps_num,
                info.fps_den,
                part.clip.rate,
                part.clip.samples());
        }
    }

    return part;
}

std::optional<ClipSoundSource> JoinedClip::sound(uint32_t) const {
    ClipSoundSource joined;
    joined.layout = ClipSoundSource::Layout::kList;
    const auto open = [depth = depth_ + 1](const InputEntry& entry) {
        return open_sound_part(entry, depth);
    };
    ClipSoundSource::Files files{{}, {}, sound_walker_, open};

    while (const auto entry = files.walker.next()) {
        const auto known = std::find(files.names.begin(), files.names.end(), *entry);
        files.order.push_back(static_cast<size_t>(known - files.names.begin()));
        if (known != files.names.end()) {
            continue;
        }
        auto part = open(*entry);
        if (!part) {
            return std::nullopt;
        }
        joined.parts.push_back(std::move(*part));
        files.names.push_back(*entry);
        if (files.walker.is_endless()) {
            break;
        }
    }

    // RAD takes a list for empty when its files have no sound between them.
    const auto has_samples = [](const ClipSoundSource::Part& part) {
        if (part.list != nullptr) {
            return true;
        }
        if (!part.ranges) {
            return part.clip.samples() != 0;
        }

        return std::ranges::any_of(*part.ranges, [](const SampleRange& r) {
            return r.begin < r.end;
        });
    };
    if (!files.walker.is_endless() && std::ranges::none_of(joined.parts, has_samples)) {
        return std::nullopt;
    }
    files.walker.restart_file();
    joined.files = std::move(files);

    return joined;
}

// What a file is according to its first bytes.
enum class Content : uint8_t {
    kWave,
    kAvi,
    kY4m,
    kBink,
    kSmacker,
    kQuickTime,
    kOther
};

Content content_of(std::string_view start) noexcept {
    const bool is_riff = start.starts_with("RIFF") || start.starts_with("AVF0");
    if ((is_riff || start.starts_with("RF64")) && start.substr(8, 4) == "WAVE") {
        return Content::kWave;
    }
    if (is_riff && start.substr(8, 4) == "AVI ") {
        return Content::kAvi;
    }
    if (start.starts_with("YUV4MPEG2")) {
        return Content::kY4m;
    }
    if (start.starts_with("BIK") || start.starts_with("KB2") || start.starts_with(kZip)) {
        return Content::kBink;
    }
    if (start.starts_with("SMK")) {
        return Content::kSmacker;
    }
    static constexpr std::string_view kAtoms[] =
        {"ftyp", "moov", "mdat", "wide", "free", "skip", "pnot"};

    return std::ranges::find(kAtoms, start.substr(4, 4)) != std::end(kAtoms) ? Content::kQuickTime
                                                                             : Content::kOther;
}

Expected<std::unique_ptr<ClipSource>> open_with_own_rate(
    const std::string& name,
    RadFrameRate rate,
    int depth,
    Purpose purpose) {
    constexpr int kMaxDepth = 16;
    if (depth > kMaxDepth) {
        return bad_clip(name, "List files are nested too deeply.");
    }
    if (is_input_series(name) && file_bytes(name) == 0) {
        return JoinedClip::open(
            name,
            [name](Purpose p) {
                return InputWalker::series(name, p);
            },
            rate,
            depth,
            purpose);
    }

    const std::string input = complete_path(name);
    if (has_extension(input, ".lst")) {
        const std::vector<uint8_t> bytes = read_whole_file(input);
        if (bytes.empty()) {
            return bad_clip(input, "Cannot read the list file.");
        }
        const std::string text(bytes.begin(), bytes.end());

        return JoinedClip::open(
            input,
            [text](Purpose p) {
                return InputWalker::list(text, p);
            },
            rate,
            depth,
            purpose);
    }

    std::ifstream file(input, std::ios::binary);
    if (!file) {
        return bad_clip(input, "Cannot open the file.");
    }
    char head[12] = {};
    file.read(head, sizeof(head));
    file.close();
    const Content content = content_of(std::string_view(head, sizeof(head)));

    // RAD asks the readers that know the extension first and then the others. Just
    // one of them can read most files, so that the content decides.
    if (content != Content::kOther && purpose == Purpose::kPictures && is_named_picture(input)) {
        return PictureClip::open(input);
    }
    switch (content) {
        case Content::kWave:
            return SoundOnlyClip::open_wav(input);
        case Content::kAvi:
            return AviClip::open(input, purpose);
        case Content::kY4m:
            return Y4mClip::open(input);
        case Content::kBink:
            return BinkClip::open(input);
        case Content::kSmacker:
            return SmackerClip::open(input);
        case Content::kQuickTime:
        case Content::kOther:
            break;
    }

    // RAD looks for a Bink file in a program, too, but at its start, so that it never
    // finds one.
    if (has_one_of(input, {".exe", ".scr"})) {
        if (const auto movie = movie_in_program(read_whole_file(input))) {
            return SmackerClip::open(input, *movie);
        }
    }

    if (content != Content::kQuickTime && !has_one_of(input, {".mov", ".qt"})) {
        if (auto picture = PictureClip::open(input)) {
            return picture;
        }
    }
    // For a movie with pictures that aren't supported, the first error is the right one.
    auto movie = MovClip::open(input, purpose);
    if (movie || content == Content::kQuickTime || MovFile::open(input, false)) {
        return movie;
    }

    return PictureClip::open(input);
}

Expected<std::unique_ptr<ClipSource>> open_file(
    const std::string& input,
    RadFrameRate rate,
    int depth,
    Purpose purpose) {
    auto clip = open_with_own_rate(input, rate, depth, purpose);
    if (clip && rate.num != 0) {
        (*clip)->force_frame_rate(rate);
    }

    return clip;
}

}  // namespace

Expected<std::unique_ptr<ClipSource>> open_clip(
    const std::string& input,
    RadFrameRate forced_rate) {
    return open_file(native_path(input), forced_rate, 0);
}

Expected<ClipSoundSource> open_sound(const std::string& input, uint32_t input_track) {
    const auto clip = open_file(native_path(input), {}, 0, Purpose::kSound);
    if (!clip) {
        return std::unexpected(clip.error());
    }
    auto sound = (*clip)->sound(input_track);
    if (!sound) {
        return bad_clip(input, "No sound found in the file.");
    }

    return std::move(*sound);
}

}  // namespace bink2
