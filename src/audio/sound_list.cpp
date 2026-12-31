#include "bink2/audio/sound_list.hpp"

#include <algorithm>
#include <limits>

namespace bink2 {
namespace {

constexpr size_t kBuffer = 0x2000;  // 16 KB, in which RAD reads what it only measures or skips

}  // namespace

Expected<SoundList> SoundList::open(
    const ClipSoundSource& source,
    uint32_t rate,
    uint32_t channels) {
    const ClipSoundSource::Files& files = *source.files;

    if (files.walker.is_endless()) {
        return std::unexpected(
            Error{
                ErrorCode::InvalidArgument,
                "RAD never finishes: the sound of a series whose last number is 0 has no end."});
    }

    SoundList list(files.walker, rate, channels);
    list.open_ = files.open;

    for (size_t i = 0; i < source.parts.size(); ++i) {
        auto file = list.convert(source.parts[i]);
        if (!file) {
            return std::unexpected(file.error());
        }

        list.files_.emplace_back(files.names[i], std::move(*file));
    }

    for (const size_t i : files.order) {
        list.length_ += list.files_[i].second->length;
    }

    return list;
}

Expected<SoundList::File> SoundList::convert(const ClipSoundSource::Part& part) const {
    if (part.list != nullptr) {
        auto inner = open(*part.list, rate_, channels_);
        if (!inner) {
            return std::unexpected(inner.error());
        }

        return SoundListReader(*inner, {{0, inner->length()}}, std::nullopt).as_file();
    }

    auto track = make_sound_track(part.clip, {rate_, 0, channels_, part.ranges});
    if (!track) {
        return std::unexpected(track.error());
    }

    const uint64_t end = track->samples();

    return File{std::move(track->pcm), {end}, track->length, std::move(track->not_numbers)};
}

const SoundList::File* SoundList::find(const InputEntry& entry) {
    for (size_t i = 0; i < files_.size(); ++i) {
        const size_t at = (next_ + i) % files_.size();
        if (files_[at].first != entry) {
            continue;
        }

        next_ = at + 1;

        return files_[at].second ? &*files_[at].second : nullptr;
    }

    files_.emplace_back(entry, std::nullopt);

    if (const auto part = open_ ? open_(entry) : std::nullopt) {
        if (auto file = convert(*part)) {
            files_.back().second = std::move(*file);
        }
    }

    return files_.back().second ? &*files_.back().second : nullptr;
}

SoundListReader::SoundListReader(
    SoundList& list,
    std::vector<SampleRange> ranges,
    std::optional<int64_t> offset)
    : list_(&list)
    , walker_(list.walker())
    , ranges_(std::move(ranges))
    , offset_(offset) {
    for (const SampleRange& r : ranges_) {
        used_ += r.end - r.begin;
    }
}

void SoundListReader::rewind() noexcept {
    walker_.rewind();
    file_ = nullptr;
    at_ = 0;

    is_done_ = has_skipped_ = false;
}

void SoundListReader::read_rest() {
    std::vector<int16_t> buffer(kBuffer);

    while (read_files(buffer) != 0) {
    }
}

SoundList::File SoundListReader::as_file() {
    SoundList::File file;
    uint64_t samples = 0;
    file.length = list_->length();

    // The requests come later, so the values that aren't numbers stay marked.
    const auto add = [&file](const SoundList::File& from, uint64_t at, size_t count, uint64_t) {
        for (auto it = std::ranges::lower_bound(from.not_numbers, at);
             it != from.not_numbers.end() && *it < at + count;
             ++it) {
            file.not_numbers.push_back(file.pcm.size() + (*it - at));
        }

        const auto begin = from.pcm.begin() + static_cast<ptrdiff_t>(at);
        file.pcm.insert(file.pcm.end(), begin, begin + static_cast<ptrdiff_t>(count));
    };

    while (!is_done_) {
        samples += read_file(std::numeric_limits<uint64_t>::max(), add);
        file.ends.push_back(samples);
    }

    return file;
}

// In RAD, a read stops short where a file ends, and gets shorter when samples are
// cut out. When the files have less than they announced, there is a read without any
// samples at the end of the list, and then it starts over. From there on RAD believes
// that the list is done, and also returns the reads of which nothing is left.
template<class Put> uint64_t SoundListReader::read_file(uint64_t most, const Put& put) {
    const size_t channels = list_->channels();

    for (;;) {
        const uint64_t wanted = used_ != 0 ? std::min(most, list_->length() - at_) : 0;
        if (wanted == 0) {
            is_done_ = is_done_ || used_ == 0;

            return 0;
        }

        if (file_ != nullptr && piece_ == file_->ends.size()) {
            file_ = nullptr;
        }

        while (file_ == nullptr) {
            const auto entry = walker_.next();
            if (!entry) {
                is_done_ = true;

                return 0;
            }

            file_ = list_->find(*entry);
            piece_ = 0;
            in_file_ = 0;
        }

        const uint64_t end_of_piece = file_->ends[piece_];
        const uint64_t begin = at_;
        const uint64_t end = at_ + std::min(wanted, end_of_piece - in_file_);
        const uint64_t rest = in_file_ * channels + (end - begin) * channels / 8 * 8;
        uint64_t got = 0;

        for (const SampleRange& r : ranges_) {
            const uint64_t from = std::max(r.begin, begin);
            const uint64_t to = std::min(r.end, end);
            if (from >= to) {
                continue;
            }

            put(*file_,
                (in_file_ + from - begin) * channels,
                static_cast<size_t>(to - from) * channels,
                rest);
            got += to - from;
        }

        in_file_ += end - begin;
        at_ = end;
        if (in_file_ == end_of_piece) {
            ++piece_;
        }
        if (at_ == list_->length()) {
            is_done_ = true;
        }

        if (got != 0 || is_done_) {
            return got;
        }
    }
}

size_t SoundListReader::read_files(std::span<int16_t> out) {
    size_t got = 0;

    read_file(
        out.size() / list_->channels(),
        [&](const SoundList::File& from, uint64_t at, size_t count, uint64_t rest) {
            const std::span<int16_t> piece = out.subspan(got, count);

            copy_sound(from.pcm, from.not_numbers, at, rest, piece);
            got += count;

            if (heard_ != nullptr) {
                heard_->insert(heard_->end(), piece.begin(), piece.end());
            }
        });

    return got;
}

// With a start offset, RAD repeats a read until it is full or one of its
// parts comes back empty. Silence takes the place of what is missing then.
size_t SoundListReader::read_shifted(std::span<int16_t> out, int64_t offset) {
    const size_t channels = list_->channels();

    if (!has_skipped_) {
        std::vector<int16_t> skipped(kBuffer);

        has_skipped_ = true;
        returned_ = 0;
        for (auto rest = static_cast<uint64_t>(std::max<int64_t>(offset, 0)); rest != 0;) {
            const uint64_t n = std::min<uint64_t>(rest, skipped.size() / channels);
            const size_t got =
                read_files(std::span(skipped).first(static_cast<size_t>(n) * channels));
            if (got == 0) {
                break;
            }

            rest -= got / channels;
        }
    }

    const uint64_t n = std::min<uint64_t>(out.size() / channels, used_ - returned_);
    if (n == 0) {
        return 0;
    }

    out = out.first(static_cast<size_t>(n) * channels);

    const uint64_t silent = offset < 0 ? static_cast<uint64_t>(-offset) : 0;
    size_t got = static_cast<size_t>(std::min(n, silent - std::min(silent, returned_))) * channels;

    std::ranges::fill(out.first(got), int16_t{0});

    while (got < out.size()) {
        const size_t more = read_files(out.subspan(got));
        if (more == 0) {
            break;
        }

        got += more;
    }

    std::ranges::fill(out.subspan(got), int16_t{0});
    returned_ += n;
    is_done_ = returned_ == used_;

    return out.size();
}

}  // namespace bink2
