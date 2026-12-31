#include "formats/avi/demuxer.hpp"

#include "formats/common/media_time.hpp"
#include "formats/common/riff.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <utility>

namespace bink2 {
namespace {

using namespace riff;
using Kind = AviStream::Kind;

constexpr uint64_t kNever = std::numeric_limits<uint64_t>::max();
constexpr size_t kMaxStreams = 16;
// a limit of ours against files that name the same index again and again
constexpr size_t kMaxChunks = size_t{1} << 26;

// Some programs forget the last byte of a list when they count its size.
std::vector<uint8_t> padded(Bytes list) {
    std::vector<uint8_t> bytes(list.begin(), list.end());

    if (bytes.size() % 2 != 0) {
        bytes.push_back(0);
    }

    return bytes;
}

// Calls visit(id, content) for the chunks of a list until it returns false. The end of the
// list may cut the last one. Empty ones are left out.
template<typename Visit> void each_chunk(Bytes list, Visit&& visit) {
    while (list.size() >= 8) {
        const uint32_t id = le32(list, 0);
        const uint32_t stated = le32(list, 4);
        const size_t size = std::min<size_t>(stated, list.size() - 8);

        if (stated > kMaxInt) {
            return;
        }

        if (size != 0 && !visit(id, list.subspan(8, size))) {
            return;
        }

        list = list.subspan(std::min<size_t>(8 + size + size % 2, list.size()));
    }
}

class Demuxer {
public:
    explicit Demuxer(Bytes file)
        : file_(file) {
    }

    // Returns what is wrong, or null.
    const char* run() {
        const char* problem = read_header();
        if (problem == nullptr) {
            problem = skip_to_movie();
        }
        if (problem != nullptr) {
            return problem;
        }

        if (indexes_[0]) {
            read_indexes();  // Without one for the first stream, GStreamer ignores the others.
        }
        if (count_ == 0 && has_index_) {
            read_old_index();
        }
        if (count_ == 0) {
            search_chunks();
        }
        if (count_ == 0) {
            return "The AVI file has no pictures and no sound.";
        }
        if (count_ > kMaxChunks) {
            return "The index of the AVI file is too large.";
        }

        for (AviStream& stream : streams_) {
            measure(stream);
        }

        return read_chunks();
    }

    std::vector<AviStream> take_streams() {
        return std::move(streams_);
    }

private:
    [[nodiscard]] bool has(uint64_t at, uint64_t bytes) const noexcept {
        return riff::has(file_, at, bytes);
    }

    std::optional<Chunk> take_chunk(uint64_t& at) const {
        return riff::take_chunk(file_, at);
    }

    const char* read_header() {
        constexpr const char* kBad = "Invalid header of the AVI file.";

        if (file_.size() < 12
            || (le32(file_, 0) != fourcc("RIFF") && le32(file_, 0) != fourcc("AVF0"))
            || le32(file_, 8) != fourcc("AVI ")) {
            return "Not an AVI file.";
        }

        at_ = 12;
        std::optional<Chunk> list;
        do {
            list = take_chunk(at_);
            if (!list || list->id != fourcc("LIST") || list->content.size() < 4) {
                return kBad;
            }
        } while (le32(list->content, 0) != fourcc("hdrl"));

        bool is_first = true;
        bool is_right = false;
        const std::vector<uint8_t> header = padded(list->content);

        // An empty chunk at the start is as bad as a wrong one.
        if (header.size() < 12 || le32(header, 4) != fourcc("avih") || le32(header, 8) < 56) {
            return kBad;
        }
        each_chunk(Bytes(header).subspan(4), [&](uint32_t id, Bytes content) {
            if (std::exchange(is_first, false)) {
                is_right = content.size() >= 56;
                if (!is_right) {
                    return false;
                }
                picture_time_ = le32(content, 0) * uint64_t{1000};
                has_index_ = (le32(content, 12) & 0x10) != 0;
            } else if (
                id == fourcc("LIST") && content.size() >= 4 && le32(content, 0) == fourcc("strl")) {
                add_stream(padded(content));
            }

            return true;
        });
        if (!is_right) {
            return kBad;
        }

        return streams_.empty() ? "The AVI file has no streams." : nullptr;
    }

    void add_stream(const std::vector<uint8_t>& list) {
        if (streams_.size() == kMaxStreams) {
            return;
        }

        AviStream stream;
        std::optional<std::vector<uint64_t>> indexes;
        const uint32_t number = static_cast<uint32_t>(streams_.size());
        const uint32_t own_index = fourcc("ix00") + ((number / 10) << 16) + ((number % 10) << 24);
        uint32_t type = 0;
        bool is_right = true;
        bool has_format = false;
        const auto fail = [&] {
            return is_right = false;
        };

        each_chunk(Bytes(list).subspan(4), [&](uint32_t id, Bytes content) {
            if (id == fourcc("strh")) {
                if (type != 0) {
                    return true;
                }
                if (content.size() < 48) {
                    return fail();
                }
                type = le32(content, 0);
                stream.handler = le32(content, 4);
                stream.scale = std::max(le32(content, 20), 1u);
                stream.rate = std::max(le32(content, 24), 1u);
                sample_size_ = le32(content, 44);

                if (type == fourcc("vids")) {
                    correct_rate(stream);
                }

                stream.length =
                    scale(uint64_t{le32(content, 32)} * stream.scale, kSecond, stream.rate);
                // Any type but 0 would do here; one of 0 is unknown anyway.
                if (type == 0) {
                    return fail();
                }
            } else if (id == fourcc("strf")) {
                if (has_format) {
                    return true;
                }
                if (!read_format(stream, type, content)) {
                    return fail();
                }
                has_format = true;
            } else if (id == fourcc("vprp")) {
                if (!has_format) {
                    return fail();
                }
            } else if (id == fourcc("indx") || id == own_index) {
                indexes = index_places(content);
            }

            return true;
        });
        if (!is_right || !has_format) {
            stream = {};
            indexes.reset();
        }

        streams_.push_back(std::move(stream));
        indexes_.push_back(std::move(indexes));
    }

    // A rate that is more than 10 times slower than the one of the file must be wrong.
    void correct_rate(AviStream& stream) const noexcept {
        if (picture_time_ <= 10'000'000
            || scale(kSecond, stream.scale, stream.rate) <= 10 * picture_time_) {
            return;
        }

        stream.rate = 1'000'000;
        stream.scale = static_cast<uint32_t>(picture_time_ / 1000);
    }

    bool read_format(AviStream& stream, uint32_t type, Bytes chunk) const {
        stream.format.assign(chunk.begin(), chunk.end());
        if (type == fourcc("vids")) {
            stream.kind = Kind::kVideo;
            return chunk.size() >= 40;
        }
        if (type != fourcc("auds")) {
            stream.kind = Kind::kOther;
            return type == fourcc("txts") || (type == fourcc("iavs") && chunk.size() >= 32);
        }

        auto f = WaveFormat::parse(chunk);
        if (!f) {
            return false;
        }

        stream.kind = Kind::kSound;
        stream.counts_blocks = sample_size_ == 0 && stream.scale > 1 && f->block != 1;
        if (!stream.counts_blocks && f->byte_rate == 0) {
            return false;
        }

        // Such small blocks are taken for a mistake.
        if (stream.counts_blocks && f->block <= 4) {
            f->block = 4096;
        }

        stream.sound = media_format(*f, chunk);

        return true;
    }

    // Where the parts of an OpenDML index are.
    static std::optional<std::vector<uint64_t>> index_places(Bytes chunk) {
        if (chunk.size() < 24) {
            return std::nullopt;
        }
        const bool is_usual = le16(chunk, 0) == 4 && (chunk[2] & 0xFE) == 0 && chunk[3] == 0;
        const size_t entry = is_usual ? 16u : static_cast<uint16_t>(le16(chunk, 0) * 4);
        const uint32_t count = le32(chunk, 4);

        if (count > kMaxInt || entry < 8) {
            return std::nullopt;
        }

        std::vector<uint64_t> places;
        for (size_t i = 0, at = 24; i < count && chunk.size() - at >= entry; ++i, at += entry) {
            const uint64_t place = le64(chunk, at);
            if (place == kNever) {
                break;
            }
            places.push_back(place);
        }

        return places;
    }

    const char* skip_to_movie() {
        constexpr const char* kBad = "The AVI file has no list of pictures and sound.";

        while (has(at_, 12)) {
            const uint32_t id = le32(file_, at_);
            const uint32_t size = le32(file_, at_ + 4);
            const uint32_t kind = le32(file_, at_ + 8);

            if (id == fourcc("LIST") && kind == fourcc("movi")) {
                return nullptr;
            }
            if (id == fourcc("LIST") && (kind == fourcc("INFO") || kind == fourcc("ncdt"))) {
                const uint64_t start = at_;
                if (!take_chunk(at_)) {
                    return kBad;
                }
                if (size < 4) {
                    at_ = start + 12;
                }
            } else {
                if (step_over(size) == 0) {
                    return kBad;  // GStreamer would stay here forever.
                }

                at_ += step_over(size);
            }
        }

        return kBad;
    }

    void add(size_t number, uint64_t offset, uint32_t size) {
        if (++count_ > kMaxChunks) {
            return;
        }

        streams_[number].chunks.push_back({offset, size});
    }

    // The stream of a chunk. Only the first two letters of its name count.
    [[nodiscard]] std::optional<size_t> stream_of(uint32_t id) const noexcept {
        const uint32_t number = ((id & 0xFF) - '0') * 10 + ((id >> 8) & 0xFF) - '0';
        if (number >= streams_.size() || streams_[number].kind == Kind::kDamaged) {
            return std::nullopt;
        }

        return number;
    }

    void read_indexes() {
        for (size_t number = 0; number < streams_.size(); ++number) {
            if (!indexes_[number]) {
                continue;
            }

            const auto digits = static_cast<uint32_t>(number / 10 + (number % 10 << 8));
            const uint32_t usual = fourcc("ix00") + (digits << 16);
            const uint32_t other = fourcc("00ix") + digits;

            for (uint64_t place : *indexes_[number]) {
                const auto chunk = take_chunk(place);
                if (!chunk || (chunk->id != usual && chunk->id != other)) {
                    continue;
                }
                read_index(number, chunk->content);
                if (count_ > kMaxChunks) {
                    return;
                }
            }
        }
    }

    void read_index(size_t number, Bytes chunk) {
        if (chunk.size() < 24 || (chunk[3] & 0x80) != 0) {
            return;
        }
        const size_t usual = (chunk[2] & 1) != 0 ? 12 : 8;
        const bool is_usual =
            le16(chunk, 0) == usual / 4 && (chunk[2] & 0xFE) == 0 && chunk[3] == 1;
        const size_t entry = is_usual ? usual : static_cast<uint16_t>(le16(chunk, 0) * 4);
        const uint32_t count = le32(chunk, 4);
        const uint64_t base = le64(chunk, 12);

        if (count > kMaxInt || entry < 8) {
            return;
        }

        for (size_t i = 0, at = 24; i < count && chunk.size() - at >= entry && count_ <= kMaxChunks;
             ++i, at += entry) {
            add(number,
                base + le32(chunk, at),
                le32(chunk, at + 4) & kMaxInt);  // The highest bit marks a dependent frame.
        }
    }

    // The index behind the list of the pictures, if it's there.
    void read_old_index() {
        uint64_t at = at_ + step_over(le32(file_, at_ + 4));
        if (!has(at, 8) || le32(file_, at) != fourcc("idx1")) {
            return;
        }
        const auto chunk = take_chunk(at);
        if (!chunk || chunk->content.size() < 16) {
            return;
        }

        const Bytes index = chunk->content;
        // The places are counted from the start of the list or of the file.
        const uint64_t base = le32(index, 8) < at_ ? at_ + 8 : 0;
        for (size_t entry = 0; entry + 16 <= index.size(); entry += 16) {
            const uint32_t id = le32(index, entry);
            const uint32_t offset = le32(index, entry + 8);

            if (id == fourcc("rec ") || id == 0 || (offset == 0 && count_ != 0)) {
                continue;
            }
            if (const auto number = stream_of(id)) {
                add(*number, offset + base + 8, le32(index, entry + 12));
            }
        }
    }

    // Goes through the whole file, not only through that list.
    void search_chunks() {
        for (uint64_t at = 0; has(at, 8);) {
            const uint32_t id = le32(file_, at);
            const uint32_t size = le32(file_, at + 4);

            if (id == fourcc("LIST") || id == fourcc("RIFF")) {
                at += 12;
                continue;
            }
            at += 8;
            if (const auto number = stream_of(id)) {
                add(*number, at, size);
            }
            at += even(size);
        }
    }

    // The time of a frame, or of the sound behind so many bytes or blocks.
    static uint64_t time_of(const AviStream& stream, uint64_t position) noexcept {
        if (stream.kind != Kind::kSound || stream.counts_blocks) {
            return scale(position, stream.scale * kSecond, stream.rate);
        }

        return stream.sound.byte_rate <= kMaxInt ? scale(position, kSecond, stream.sound.byte_rate)
                                                 : kNever;
    }

    // How far a chunk moves the position.
    static uint64_t span_of(const AviStream& stream, uint32_t size) noexcept {
        if (stream.kind != Kind::kSound) {
            return 1;
        }
        if (!stream.counts_blocks) {
            return size;
        }

        return stream.sound.block != 0
            ? (uint64_t{size} + stream.sound.block - 1) / stream.sound.block
            : 1;
    }

    static void measure(AviStream& stream) noexcept {
        if (stream.chunks.empty()) {
            return;
        }

        uint64_t position = 0;
        for (const auto& chunk : stream.chunks) {
            position += span_of(stream, chunk.size);
        }

        // The last chunk counts as one block.
        if (stream.kind == Kind::kSound && stream.counts_blocks) {
            position += 1 - span_of(stream, stream.chunks.back().size);
        }

        // Otherwise the length of the header remains.
        if (const uint64_t end = time_of(stream, position); end != kNever) {
            stream.length = end;
        }
    }

    // Reads the chunks of all streams in the order of their times until one isn't complete.
    // GStreamer visits a stream without chunks, too, and gets an error. An empty chunk behind
    // it hands the error on to its own stream, which has to deliver data before all others then.
    const char* read_chunks() {
        struct Progress {
            size_t next{0};
            uint64_t position{0};
            uint64_t time{0};
            bool has_failed{false};
        };

        std::vector<Progress> progress(streams_.size());
        for (size_t i = 0; i < streams_.size(); ++i) {
            if (!streams_[i].chunks.empty()) {
                progress[i].time = time_of(streams_[i], 0);
            }
        }

        bool has_failed = false;
        while (true) {
            const auto first = std::ranges::min_element(progress, {}, &Progress::time);
            if (first->time == kNever) {
                return nullptr;
            }

            AviStream& stream = streams_[static_cast<size_t>(first - progress.begin())];
            if (stream.chunks.empty()) {
                has_failed = true;
                first->time = kNever;
                continue;
            }

            const AviStream::Chunk& chunk = stream.chunks[first->next];
            const bool is_last = ++first->next == stream.chunks.size();
            if (chunk.size != 0) {
                if (!has(chunk.offset, chunk.size)) {
                    return nullptr;
                }
                stream.read.push_back(chunk);
            }

            first->position += span_of(stream, chunk.size);
            first->time = is_last ? kNever : time_of(stream, first->position);

            first->has_failed = has_failed && chunk.size == 0 && !is_last;
            has_failed = std::ranges::any_of(progress, &Progress::has_failed);

            if (has_failed && chunk.size != 0) {
                return "The AVI file has a stream without data in front of an empty chunk.";
            }
        }
    }

    Bytes file_;
    uint64_t at_{0};            // in the end that of the list of the pictures
    uint64_t picture_time_{0};  // that the header of the file states, in nanoseconds
    bool has_index_{false};
    uint32_t sample_size_{0};  // of the stream that is read
    std::vector<AviStream> streams_;
    // where the OpenDML index of each stream is
    std::vector<std::optional<std::vector<uint64_t>>> indexes_;
    size_t count_{0};  // of the chunks of all streams
};

}  // namespace

Expected<std::vector<AviStream>> read_avi_streams(std::span<const uint8_t> file) {
    Demuxer demuxer(file);
    if (const char* const problem = demuxer.run()) {
        return std::unexpected(Error{ErrorCode::UnsupportedFeature, problem});
    }

    return demuxer.take_streams();
}

}  // namespace bink2
