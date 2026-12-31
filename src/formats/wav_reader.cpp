// WAV files. RAD's own reader does PCM
// and float. What it can't read goes to Media Foundation, which under Wine is GStreamer: its
// wavparse (1.28) understands more formats, but has other rules for the chunks.
#include "bink2/audio/sound_source.hpp"

#include "formats/common/media_format.hpp"
#include "formats/common/media_time.hpp"
#include "formats/common/riff.hpp"

#include <algorithm>
#include <optional>
#include <utility>

namespace bink2 {
namespace {

using namespace riff;

std::unexpected<Error> bad_wav(const char* message) {
    return std::unexpected(Error{ErrorCode::UnsupportedFeature, message});
}

bool is_wave(Bytes file, std::initializer_list<uint32_t> names) noexcept {
    return file.size() >= 12 && le32(file, 8) == fourcc("WAVE")
        && std::ranges::find(names, le32(file, 0)) != names.end();
}

std::vector<uint8_t> bytes_of(Bytes data) {
    return {data.begin(), data.end()};
}

// RAD's own reader. nullopt when it leaves the file to the next one.
std::optional<Expected<SoundClip>> read_directly(Bytes file) {
    if (!is_wave(file, {fourcc("RIFF"), fourcc("RF64")})) {
        return std::nullopt;
    }

    std::optional<WaveFormat> format;
    uint64_t large_size = 0;

    for (uint64_t at = 12; has(file, at, 8);) {
        const uint32_t id = le32(file, at);
        const uint32_t stated = le32(file, at + 4);
        const uint64_t left = file.size() - at - 8;
        const Bytes rest = file.subspan(at + 8);

        if (format && id == fourcc("data")) {
            if (format->channels == 0 || format->bits < 8) {
                return std::nullopt;
            }
            const uint64_t size = stated == UINT32_MAX && large_size != 0 ? large_size : stated;

            SoundClip clip;
            clip.rate = format->rate;
            clip.channels = format->channels;
            clip.bits = format->bits;
            clip.is_float = format->tag == 3;
            if (!clip.is_supported()) {
                return bad_wav("Unsupported format of the WAV file.");
            }
            clip.data = bytes_of(rest.first(static_cast<size_t>(std::min(size, left))));
            clip.total_bytes = clip.data.size();
            clip.buffer_bytes = 0x8000 - 0x8000 % clip.block_bytes();

            return clip;
        }
        if (stated > left) {
            return std::nullopt;
        }
        const Bytes content = rest.first(stated);
        if (!format && id == fourcc("ds64") && stated >= 16) {
            large_size = le64(content, 8);
        }
        if (!format && id == fourcc("fmt ")) {
            format = WaveFormat::parse(content);
            if (format && format->tag == 0xFFFE && content.size() >= 28) {
                format->tag = le16(content, 24);
            }
            if (!format || (format->tag != 1 && format->tag != 3)) {
                return std::nullopt;
            }
        }

        at += 8 + ((uint64_t{stated} + 1) & ~uint64_t{1});
    }

    return std::nullopt;
}

// How GStreamer finds the sound of the file.
class MediaWav {
public:
    explicit MediaWav(Bytes file)
        : file_(file) {
    }

    std::optional<SoundClip> read() {
        if (!is_wave(file_, {fourcc("RIFF"), fourcc("RF64"), fourcc("AVF0")})) {
            return std::nullopt;
        }
        if (!read_format() || !find_data()) {
            return std::nullopt;
        }
        if (!format_.is_playable() || !format_.has_samples() || format_.needs_mixer()) {
            return std::nullopt;
        }

        // RAD waits forever for a decoder that gets nothing, or for a block that is too large.
        const bool is_empty = data_.size() < format_.block;
        if ((is_empty && format_.is_law()) || piece() == 0) {
            return std::nullopt;
        }

        const bool is_silent = is_empty || format_.speakers == Speakers::kSilent;

        return media_sound(
            format_,
            is_silent ? std::vector<uint8_t>{} : bytes_of(played()),
            length() / kTick);
    }

private:
    bool read_format() {
        std::optional<Chunk> chunk;

        while ((chunk = take_chunk(file_, at_))) {
            if (chunk->id == fourcc("ds64")) {
                if (chunk->content.size() < 24) {
                    return false;
                }
                take_large_sizes(chunk->content);
            }
            if (chunk->id == fourcc("fmt ")) {
                break;
            }
        }

        const auto stated = chunk ? WaveFormat::parse(chunk->content) : std::nullopt;
        if (!stated || stated->channels == 0 || stated->rate == 0) {
            return false;
        }

        format_ = media_format(*stated, chunk->content);
        if (format_.tag == 0) {
            return false;
        }

        const uint32_t byte_rate = format_.block * format_.rate;
        if (stated->tag == 1) {
            if (format_.block > format_.channels * ((stated->bits + 7) / 8)) {
                return false;
            }
            format_.byte_rate = byte_rate;
        }

        return format_.byte_rate <= byte_rate
            && format_.channels * (format_.block * 8 / format_.channels) >= 8;
    }

    void take_large_sizes(Bytes content) noexcept {
        const auto take = [&](size_t at, uint64_t& size) {
            if (le32(content, at) != UINT32_MAX && le32(content, at + 4) != UINT32_MAX) {
                size = le64(content, at);
            }
        };

        take(8, large_size_);
        take(16, samples_);
    }

    // Goes through all chunks. The last one with data counts, up to the end of the file if it
    // has no size.
    bool find_data() {
        bool has_data = false;
        bool has_marks = false;

        while (has(file_, at_, 8)) {
            const uint32_t id = le32(file_, at_);
            const Bytes rest = file_.subspan(at_ + 8);
            uint64_t size = le32(file_, at_ + 4);

            if (id != fourcc("data")) {
                size = std::min<uint64_t>(size, kMaxInt);
            }
            size = std::min<uint64_t>(size, rest.size());
            at_ += 8;

            if (id == fourcc("data")) {
                if (size == UINT32_MAX && large_size_ != 0) {
                    size = large_size_;
                }
                size = size == 0 ? rest.size() : std::min<uint64_t>(size, rest.size());

                data_ = rest.first(static_cast<size_t>(size));
                large_size_ = size;
                has_data = true;

                at_ += size;  // without the byte that fills an odd size up
                continue;
            }
            if (id == fourcc("fact") && size >= 4 && samples_ == 0) {
                samples_ = le32(rest, 0);
            }
            // The end of the file, which is fine as long as nothing else has told how much
            // there is.
            if (id == fourcc("LIST") && size < 4) {
                return large_size_ == 0 && format_.byte_rate != 0;
            }
            if (id == fourcc("smpl") && size < 32) {
                return false;
            }
            if (id == fourcc("cue ") && !has_marks) {
                if (size < 4 || uint64_t{le32(rest, 0)} * 24 > size - 4) {
                    return false;
                }
                has_marks = le32(rest, 0) != 0;
            }
            at_ += (size + 1) & ~uint64_t{1};
        }

        return has_data;
    }

    // In nanoseconds, by the bytes a second or the number of samples. 0 if both are unknown.
    [[nodiscard]] uint64_t length() const noexcept {
        const auto scale_up = [](uint64_t a, uint64_t b, uint64_t c) {
            const uint64_t down = scale(a, b, c);

            return down + (down * c != a * b ? 1 : 0);  // exact, although both sides can wrap
        };

        if (format_.byte_rate != 0) {
            return scale_up(data_.size(), kSecond, format_.byte_rate);
        }
        if (samples_ != 0) {
            return scale_up(kSecond, samples_, format_.rate);
        }

        return 0;
    }

    // The file is read in pieces of so many bytes: whole blocks for 40 ms or in 4096 bytes.
    [[nodiscard]] size_t piece() const noexcept {
        const uint64_t most =
            std::max<uint64_t>((uint64_t{format_.byte_rate} * 40 + 999) / 1000, 4096);
        return static_cast<size_t>(most - most % format_.block);
    }

    // The decoders of A-law and mu-law stop at a piece without whole samples.
    [[nodiscard]] Bytes played() const noexcept {
        const size_t blocks = data_.size() - data_.size() % format_.block;
        const size_t last = blocks % piece();

        if (!format_.is_law()) {
            return data_.first(blocks);
        }
        if (blocks != last && piece() % format_.channels != 0) {
            return {};
        }

        return data_.first(last % format_.channels == 0 ? blocks : blocks - last);
    }

    Bytes file_;
    uint64_t at_{12};
    MediaFormat format_{};
    Bytes data_{};
    uint64_t large_size_{0};  // of the data
    uint64_t samples_{0};
};

}  // namespace

Expected<SoundClip> read_wav(std::span<const uint8_t> file) {
    if (auto clip = read_directly(file)) {
        return std::move(*clip);
    }
    if (auto clip = MediaWav(file).read()) {
        return std::move(*clip);
    }

    return bad_wav("Unsupported or damaged WAV file.");
}

}  // namespace bink2
