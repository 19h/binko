// Takes QuickTime files in the way RAD's own reader does.
#include "bink2/formats/mov_reader.hpp"

#include "core/float_to_int.hpp"
#include "formats/mov/codecs.hpp"
#include "formats/image/image_formats.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <string_view>
#include <utility>
#include <vector>

namespace bink2 {
namespace {

using mov::fourcc;

// Leaves a file that RAD refuses, or with which it crashes or never comes to an end.
struct BadMovie {
    std::string_view reason;
};

constexpr BadMovie kDamaged{"The QuickTime file is damaged."};

// A file that reads as zeros after its end, like RAD's reading functions.
class File {
public:
    explicit File(const std::string& path)
        : stream_(path, std::ios::binary) {
        std::error_code ignored;

        if (!std::filesystem::is_regular_file(path, ignored)) {
            return;  // directories can be opened, too
        }

        stream_.seekg(0, std::ios::end);
        const auto end = stream_.tellg();
        size_ = end > 0 ? static_cast<int64_t>(end) : 0;
    }

    [[nodiscard]] int64_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] int64_t position() const noexcept {
        return position_;
    }

    void seek(int64_t position) noexcept {
        if (position >= 0) {
            position_ = position;
        }
    }

    void skip(int64_t bytes) noexcept {
        seek(position_ + bytes);
    }

    size_t read(std::span<uint8_t> out) {
        const size_t count = static_cast<size_t>(
            std::clamp<int64_t>(size_ - position_, 0, static_cast<int64_t>(out.size())));

        if (count != 0) {
            stream_.clear();
            stream_.seekg(position_);
            stream_.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(count));
        }

        position_ += static_cast<int64_t>(count);

        return count;
    }

    uint8_t byte() {
        return number<uint8_t>();
    }

    uint16_t be16() {
        return number<uint16_t>();
    }

    uint32_t be32() {
        return number<uint32_t>();
    }

    uint64_t be64() {
        return number<uint64_t>();
    }

private:
    template<class T> T number() {
        // Tables are read value by value, so there is a small buffer.
        std::array<uint8_t, sizeof(T)> bytes{};

        for (uint8_t& b : bytes) {
            if (position_ >= size_) {
                break;
            }

            if (position_ < buffer_at_
                || position_ >= buffer_at_ + static_cast<int64_t>(buffer_.size())) {
                const int64_t at = position_;

                buffer_.resize(kBufferBytes);
                buffer_.resize(read(buffer_));
                buffer_at_ = position_ = at;
                if (buffer_.empty()) {
                    break;
                }
            }

            b = buffer_[static_cast<size_t>(position_++ - buffer_at_)];
        }

        T value = 0;
        for (const uint8_t b : bytes) {
            value = static_cast<T>(uint64_t{value} << 8 | b);
        }

        return value;
    }

    static constexpr size_t kBufferBytes = 0x4000;

    std::ifstream stream_;
    int64_t size_{0};
    int64_t position_{0};

    std::vector<uint8_t> buffer_;
    int64_t buffer_at_{0};
};

struct Sample {
    int64_t offset{0};
    uint64_t size{0};
    bool is_key{false};
};

struct Colors {
    uint32_t primaries{0};
    uint32_t transfer{0};
    uint32_t matrix{0};
    int32_t is_full_range{-1};  // as stored; -1 is unknown
};

struct Track {
    enum class Kind : uint8_t {
        kOther,
        kPictures,
        kSound,
        kText
    };

    struct TimeRun {
        uint32_t count;
        uint32_t duration;
    };

    struct ChunkRun {
        uint32_t first;
        uint32_t samples;
        uint32_t description;
    };

    struct Group {
        uint32_t count;
        uint32_t index;
    };

    struct Description {
        uint32_t tag{0};
        uint32_t depth{0};
    };

    struct Pcm {
        uint32_t rate{0};
        uint32_t channels{0};
        uint32_t bits{0};
        bool is_known{false};  // otherwise it is compressed
        bool is_float{false};
        bool is_big_endian{false};
    };

    Kind kind{Kind::kOther};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t timescale{0};
    std::vector<Description> descriptions;
    std::optional<Colors> colors;
    std::optional<bool> is_little_endian;  // from a wave atom
    Pcm pcm;                               // of the last description

    std::vector<TimeRun> times;
    std::vector<ChunkRun> chunk_runs;
    std::vector<uint32_t> keys;
    std::vector<uint32_t> partial_keys;
    std::vector<Group> groups;  // of samples; those with an index are key frames
    bool has_groups{false};
    uint32_t sample_bytes{0};   // of sound, or else the first uniform size
    uint32_t uniform_bytes{0};  // 0: every sample has a size of its own
    uint32_t sample_count{0};
    std::vector<uint32_t> sizes;
    std::vector<int64_t> chunks;

    [[nodiscard]] uint32_t frame_count() const noexcept {
        uint32_t frames = 0;

        for (const TimeRun& run : times) {
            frames += run.count;
        }

        return frames;
    }

    // Of the run with the most frames, the first of several.
    [[nodiscard]] uint32_t frame_duration() const noexcept {
        const auto longest = std::ranges::max_element(times, {}, &TimeRun::count);

        return longest != times.end() ? longest->duration : 0;
    }
};

// The atoms of a file.
class Movie {
public:
    explicit Movie(File& file)
        : file_(file) {
        tracks_.reserve(
            kMaxTracks);  // in damaged files, there can be a track inside of another's description

        while (file_.position() < file_.size()) {
            read_next_atom();
        }

        if (tracks_.empty()) {
            throw BadMovie{"The QuickTime file has no video."};
        }
    }

    [[nodiscard]] const Track& pictures() const {
        const Track& track = tracks_.at(picture_track_);

        if (track.kind != Track::Kind::kPictures) {
            throw BadMovie{"The QuickTime file has no video."};
        }

        return track;
    }

    [[nodiscard]] const Track* sound() const noexcept {
        if (sound_track_ >= tracks_.size() || tracks_[sound_track_].kind != Track::Kind::kSound) {
            return nullptr;
        }

        return &tracks_[sound_track_];
    }

    [[nodiscard]] uint32_t picture_codec() const noexcept {
        return picture_codec_;
    }

    [[nodiscard]] uint32_t timescale() const noexcept {
        return timescale_;
    }

    [[nodiscard]] std::vector<Track>& tracks() noexcept {
        return tracks_;
    }

private:
    static constexpr size_t kMaxTracks = 32;
    static constexpr int kMaxDepth = 64;
    static constexpr uint32_t kMaxEntries = 1u << 24;

    void read_next_atom() {
        const int64_t start = file_.position();

        file_.seek(read_atom());
        if (file_.position() <= start) {
            throw kDamaged;  // RAD would read it again and again
        }
    }

    // Reads an atom and returns where the next one starts.
    int64_t read_atom() {
        uint64_t size = file_.be32();
        const uint32_t tag = file_.be32();

        if (size == 1) {
            size = file_.be64() - 8;
        }

        const int64_t start = file_.position();
        const int64_t end =
            size != 0 ? static_cast<int64_t>(size + static_cast<uint64_t>(start) - 8) : start;

        switch (tag) {
            case fourcc("moov"):
            case fourcc("mdia"):
            case fourcc("minf"):
            case fourcc("mvex"):
            case fourcc("stbl"):
            case fourcc("traf"):
            case fourcc("tref"):
            case fourcc("udta"):
            case fourcc("sinf"):
            case fourcc("schi"):
            case fourcc("dinf"):
            case fourcc("edts"):
            case fourcc("wave"):
                read_children(end);
                break;
            case fourcc("trak"):
                if (tracks_.size() == kMaxTracks) {
                    throw BadMovie{"The QuickTime file has too many tracks."};
                }

                tracks_.emplace_back();
                read_children(end);
                break;
            case fourcc("mvhd"):
                read_movie_header();
                break;
            case fourcc("tkhd"):
                read_track_header(track());
                break;
            case fourcc("mdhd"):
                read_media_header(track());
                break;
            case fourcc("hdlr"):
                read_handler(track());
                break;
            case fourcc("enda"):
                if (!tracks_.empty()) {
                    track().is_little_endian = file_.be16() != 0;
                }
                break;
            case fourcc("colr"):
                if (!tracks_.empty()) {
                    read_colors(track());
                }
                break;
            case fourcc("stsd"):
                read_descriptions(track());
                break;
            case fourcc("stts"):
                read_table(track().times, [this] {
                    const uint32_t count = file_.be32();

                    return Track::TimeRun{count, file_.be32()};
                });
                break;
            case fourcc("stsc"):
                read_table(track().chunk_runs, [this] {
                    const uint32_t first = file_.be32();
                    const uint32_t samples = file_.be32();

                    return Track::ChunkRun{first, samples, file_.be32()};
                });

                repair(track().chunk_runs);
                break;
            case fourcc("stss"):
                read_table(track().keys, [this] {
                    return file_.be32();
                });
                break;
            case fourcc("stps"):
                read_table(track().partial_keys, [this] {
                    return file_.be32();
                });
                break;
            case fourcc("stsz"):
                read_sizes(track());
                break;
            case fourcc("stz2"):
                read_small_sizes(track());
                break;
            case fourcc("stco"):
                read_chunks(track(), [this] {
                    return int64_t{file_.be32()};
                });
                break;
            case fourcc("co64"):
                read_chunks(track(), [this] {
                    return static_cast<int64_t>(file_.be64());
                });
                break;
            case fourcc("sbgp"):
                read_groups(track());
                break;
            default:
                break;
        }

        return end;
    }

    void read_children(int64_t end) {
        if (++depth_ > kMaxDepth) {
            throw kDamaged;
        }

        while (file_.position() < end) {
            read_next_atom();
        }

        --depth_;
    }

    [[nodiscard]] Track& track() {
        if (tracks_.empty()) {
            throw kDamaged;  // RAD would crash
        }

        return tracks_.back();
    }

    template<class Entry, class Read>
    void read_entries(std::vector<Entry>& table, uint32_t count, const Read& read) {
        if (count > kMaxEntries) {
            throw kDamaged;
        }

        table.clear();
        table.reserve(count);

        for (uint32_t i = 0; i < count; ++i) {
            table.push_back(read());
        }
    }

    template<class Entry, class Read> void read_table(std::vector<Entry>& table, const Read& read) {
        file_.skip(4);
        read_entries(table, file_.be32(), read);
    }

    // RAD counts chunks with a sign, so it finds none if the number is too large for that.
    template<class Read> void read_chunks(Track& t, const Read& read) {
        file_.skip(4);
        const uint32_t count = file_.be32();

        read_entries(t.chunks, count <= INT32_MAX ? count : 0, read);
    }

    void read_movie_header() {
        file_.skip(is_long_version(file_.be32()) ? 16 : 8);
        const uint32_t scale = file_.be32();

        timescale_ = static_cast<int32_t>(scale) > 0 ? scale : 1;
    }

    // RAD takes the lowest byte of the first word here, which is the highest in the file.
    [[nodiscard]] static bool is_long_version(uint32_t word) noexcept {
        return word >> 24 == 1;
    }

    void read_track_header(Track& t) {
        file_.skip(is_long_version(file_.be32()) ? 32 : 20);
        file_.skip(8 + 2 * 3 + 2 + 9 * 4);

        t.width = file_.be32() >> 16;
        t.height = file_.be32() >> 16;
    }

    void read_media_header(Track& t) {
        file_.skip(is_long_version(file_.be32()) ? 16 : 8);
        t.timescale = std::max(file_.be32(), 1u);
    }

    void read_handler(Track& t) {
        file_.skip(8);
        const auto index = static_cast<uint32_t>(tracks_.size() - 1);

        switch (file_.be32()) {
            case fourcc("vide"):
                t.kind = Track::Kind::kPictures;
                picture_track_ = index;
                break;
            case fourcc("soun"):
                t.kind = Track::Kind::kSound;
                sound_track_ = index;
                break;
            case fourcc("subp"):
            case fourcc("clcp"):
                t.kind = Track::Kind::kText;
                break;
            default:
                break;
        }
    }

    void read_colors(Track& t) {
        const uint32_t type = file_.be32();
        Colors& colors = t.colors.emplace();

        if (type != fourcc("nclc") && type != fourcc("nclx")) {
            return;
        }

        colors.primaries = file_.be16();
        colors.transfer = file_.be16();
        colors.matrix = file_.be16();

        if (type == fourcc("nclx")) {
            colors.is_full_range = file_.byte() >> 7;
        }
    }

    void read_descriptions(Track& t) {
        file_.skip(4);
        const uint32_t count = file_.be32();  // may be too large, but there is an end below

        t.descriptions.clear();
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t size = file_.be32();
            Track::Description& description = t.descriptions.emplace_back();
            description.tag = file_.be32();
            const int64_t end = file_.position() + int64_t{size} - 8;

            if (size < 8) {
                return;
            }

            if (size >= 16) {
                file_.skip(8);
            }

            if (t.kind == Track::Kind::kPictures) {
                // Behind the size are the resolution, the frames per sample and a name of 32 bytes.
                file_.skip(2 + 2 + 3 * 4 + 2 * 2 + 3 * 4 + 2 + 32);
                description.depth = file_.be16();
                file_.skip(2);
                picture_codec_ = description.tag;
                read_children(end);
            } else if (t.kind == Track::Kind::kSound) {
                read_sound_description(t, description.tag, end);
            }

            file_.seek(end);
        }
    }

    void read_sound_description(Track& t, uint32_t tag, int64_t end) {
        const uint32_t version = file_.be16();
        file_.skip(2 + 4);
        uint32_t channels = file_.be16();
        uint32_t bits = file_.be16();
        uint32_t flags = 0;
        file_.skip(2 + 2);
        double rate = static_cast<double>(file_.be32()) * 0.0000152587890625;

        if (version == 1) {
            file_.skip(4);
            bits = 8 * file_.be32();
            file_.skip(8);
        } else if (version == 2) {
            file_.skip(4);
            rate = std::bit_cast<double>(file_.be64());
            channels = file_.be32();
            file_.skip(4);
            bits = file_.be32();
            flags = file_.be32();
            file_.skip(8);
        }

        read_children(end);

        t.pcm = {static_cast<uint32_t>(to_int32(rate)), channels, bits, true, false, false};
        const bool is_big_endian = !t.is_little_endian.value_or(false);
        const auto plain = [&t, channels](uint32_t bytes, bool big_endian, bool is_float = false) {
            t.sample_bytes = bytes * channels;
            t.pcm.is_big_endian = big_endian;
            t.pcm.is_float = is_float;
        };

        switch (tag) {
            case fourcc("lpcm"):
                plain(bits >> 3, (flags & 2) != 0, (flags & 1) != 0);
                break;
            case fourcc("raw "):
                plain(1, false);
                break;
            case fourcc("sowt"):
                plain(2, false);
                break;
            case fourcc("twos"):
                plain(2, is_big_endian);
                break;
            case fourcc("in24"):
                plain(3, is_big_endian);
                break;
            case fourcc("in32"):
                plain(4, is_big_endian);
                break;
            case fourcc("fl32"):
                plain(4, is_big_endian, true);
                break;
            case fourcc("fl64"):
                plain(8, is_big_endian, true);
                break;
            case fourcc("ima4"):
                plain(34, false);
                t.pcm.is_known = false;
                break;
            default:
                plain(bits >> 3, false);
                t.pcm.is_known = false;
                break;
        }
    }

    // Makes the runs of chunks count up, from the last one to the first.
    static void repair(std::vector<Track::ChunkRun>& runs) {
        for (size_t i = runs.size(); i-- != 0;) {
            const auto number = static_cast<uint32_t>(i + 1);
            const bool is_last = i + 1 >= runs.size();
            Track::ChunkRun& run = runs[i];

            if ((is_last || run.first < runs[i + 1].first)
                && (i == 0 || run.first > runs[i - 1].first) && run.first >= number
                && run.samples != 0 && run.description != 0) {
                continue;
            }

            if (!is_last) {
                run = {runs[i + 1].first - 1, runs[i + 1].samples, runs[i + 1].description};
            } else if (run.samples != 0 || i == 0) {
                run.first = std::max(run.first, number);
                if (i != 0 && run.first <= runs[i - 1].first) {
                    const uint32_t next = runs[i - 1].first + 1;
                    run.first = std::min<uint32_t>(next, INT32_MAX);
                }
                run.samples = std::max(run.samples, 1u);
                run.description = std::max(run.description, 1u);
            } else {
                runs.pop_back();
            }
        }
    }

    void read_sizes(Track& t) {
        file_.skip(4);
        t.uniform_bytes = file_.be32();

        if (t.sample_bytes == 0) {
            t.sample_bytes = t.uniform_bytes;
        }

        t.sample_count = file_.be32();

        if (t.uniform_bytes == 0) {
            read_entries(t.sizes, t.sample_count, [this] {
                return file_.be32();
            });
        }
    }

    void read_small_sizes(Track& t) {
        file_.skip(4 + 3);
        const uint32_t bits = file_.byte();

        if (bits > 32) {
            throw kDamaged;
        }

        t.sample_count = file_.be32();
        uint64_t buffer = 0;
        uint32_t have = 0;

        // Of two sizes in a byte, RAD takes the one in the lower half first.
        read_entries(t.sizes, t.sample_count, [&] {
            for (; have < bits; have += 8) {
                buffer = buffer << 8 | file_.byte();
            }

            const auto size = static_cast<uint32_t>(buffer & ((uint64_t{1} << bits) - 1));
            buffer >>= bits;
            have -= bits;

            return size;
        });
    }

    void read_groups(Track& t) {
        file_.skip(4);

        if (file_.be32() != fourcc("rap ")) {
            return;
        }

        t.has_groups = true;
        read_entries(t.groups, file_.be32(), [this] {
            const uint32_t count = file_.be32();

            return Track::Group{count, file_.be32()};
        });
    }

    File& file_;
    std::vector<Track> tracks_;

    uint32_t picture_track_{0};
    uint32_t sound_track_{0};
    uint32_t picture_codec_{0};
    uint32_t timescale_{0};
    int depth_{0};
};

// The run of a chunk, when going from one chunk to the next.
class RunOfChunk {
public:
    explicit RunOfChunk(const Track& track)
        : runs_(track.chunk_runs) {
        if (runs_.empty()) {
            throw kDamaged;
        }
    }

    [[nodiscard]] uint32_t samples(size_t chunk) noexcept {
        while (at_ + 1 < runs_.size() && chunk + 1 == runs_[at_ + 1].first) {
            ++at_;
        }

        return runs_[at_].samples;
    }

private:
    const std::vector<Track::ChunkRun>& runs_;
    size_t at_{0};
};

// The data of the chunks of a sound track.
std::vector<Sample> list_sound(const Track& track) {
    std::vector<Sample> list;

    if (track.chunks.empty()) {
        return list;
    }

    const uint32_t size =
        track.uniform_bytes == 0 || track.pcm.is_known ? track.sample_bytes : track.uniform_bytes;
    RunOfChunk run(track);

    for (size_t i = 0; i < track.chunks.size(); ++i) {
        list.push_back({track.chunks[i], uint64_t{size} * run.samples(i), true});
    }

    return list;
}

// Tells whether a sample is a key frame, for one after the other.
class KeyFrames {
public:
    explicit KeyFrames(const Track& track)
        : track_(track)
        , base_(
              (!track.keys.empty() && track.keys[0] != 0)
                      || (!track.partial_keys.empty() && track.partial_keys[0] != 0)
                  ? 1u
                  : 0u) {
    }

    [[nodiscard]] bool next(uint32_t sample) {
        const uint32_t number = sample + base_;
        bool is_key = is_next(track_.keys, key_, number)
            || is_next(track_.partial_keys, partial_key_, number);
        const bool has_groups = track_.has_groups && !track_.groups.empty();

        if (has_groups && group_ < track_.groups.size()) {
            is_key = is_key || track_.groups[group_].index != 0;
            if (++in_group_ == track_.groups[group_].count) {
                in_group_ = 0;
                ++group_;
            }
        }

        if (track_.keys.empty() && track_.partial_keys.empty() && !has_groups && sample == 0) {
            is_key = true;
        }

        return is_key;
    }

private:
    static bool is_next(const std::vector<uint32_t>& list, size_t& at, uint32_t number) noexcept {
        if (list.empty() || list[at] != number) {
            return false;
        }

        at += at + 1 < list.size() ? 1u : 0u;

        return true;
    }

    const Track& track_;
    uint32_t base_;
    size_t key_{0};
    size_t partial_key_{0};
    size_t group_{0};
    uint32_t in_group_{0};
};

std::vector<Sample> list_samples(Track& track) {
    constexpr uint32_t kMaxSampleBytes = 0x3FFFFFFF;
    std::vector<Sample> list;

    if (track.chunks.empty()) {
        return list;
    }

    if (track.times.empty()) {
        throw kDamaged;
    }

    RunOfChunk run(track);
    KeyFrames keys(track);

    for (size_t i = 0; i < track.chunks.size(); ++i) {
        const uint32_t count = run.samples(i);
        int64_t offset = track.chunks[i];
        const int64_t next = i + 1 < track.chunks.size() ? track.chunks[i + 1] : INT64_MAX;
        uint32_t& uniform = track.uniform_bytes;

        if (next > offset && track.sample_bytes != 0 && track.sample_bytes < uniform
            && uint64_t{uniform} * count > static_cast<uint64_t>(next - offset)) {
            uniform = track.sample_bytes;
        }

        if (uniform != 0) {
            uniform = std::max(uniform, track.sample_bytes);
        }

        for (uint32_t in_chunk = 0; in_chunk < count; ++in_chunk) {
            const auto sample = static_cast<uint32_t>(list.size());
            if (sample >= track.sample_count) {
                throw BadMovie{"The QuickTime file lacks the sizes of some frames."};
            }

            const bool is_key = keys.next(sample);
            const uint32_t size = uniform != 0 ? uniform : track.sizes.at(sample);
            if (size > kMaxSampleBytes) {
                throw kDamaged;
            }

            list.push_back({offset, size, is_key});
            offset += size;
        }
    }

    return list;
}

struct Rate {
    uint64_t num;
    uint64_t den;
};

// The frame rate that follows from the time of all frames.
Rate frame_rate(const Movie& movie, const Track& pictures) {
    const uint32_t frames = pictures.frame_count();
    const uint32_t timescale = pictures.timescale != 0 ? pictures.timescale : movie.timescale();
    Rate rate{uint64_t{frames} * timescale, uint64_t{frames} * pictures.frame_duration()};

    if (rate.num != 0 && rate.den != 0) {
        const uint64_t divisor = std::gcd(rate.num, rate.den);
        rate = {rate.num / divisor, rate.den / divisor};
    }

    return rate;
}

// IMA ADPCM as QuickTime packs it: 34 bytes for 64 samples of a channel.
class ImaDecoder {
public:
    static constexpr uint32_t kPacketBytes = 34;
    static constexpr uint32_t kSamples = 64;
    static constexpr uint32_t kMaxChannels = 8;

    explicit ImaDecoder(uint32_t channels)
        : channels_(channels) {
    }

    // A packet of every channel gives 64 samples of all of them, as little-endian 16-bit PCM.
    void decode(const uint8_t* packets, uint8_t* out) noexcept {
        for (uint32_t c = 0; c < channels_.size(); ++c, packets += kPacketBytes) {
            decode_channel(channels_[c], packets, out + 2 * c);
        }
    }

private:
    struct Channel {
        int32_t value{0};
        int32_t index{-1};
    };

    void decode_channel(Channel& channel, const uint8_t* packet, uint8_t* out) const noexcept {
        static constexpr std::array<uint16_t, 89> kSteps{
            7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,
            23,    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,
            73,    80,    88,    97,    107,   118,   130,   143,   157,   173,   190,   209,
            230,   253,   279,   307,   337,   371,   408,   449,   494,   544,   598,   658,
            724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
            2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,
            7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
            22385, 24623, 27086, 29794, 32767};
        static constexpr std::array<int8_t, 8> kIndexSteps{-1, -1, -1, -1, 2, 4, 6, 8};

        const uint32_t head = still::be16(packet);
        const int32_t index = std::min(static_cast<int32_t>(head & 127), 88);
        const int32_t value = static_cast<int16_t>(head & 0xFF80);

        // The start of a packet has fewer bits than the value before, which goes on if it fits.
        if (channel.index != index || value - channel.value < -127 || value - channel.value > 127) {
            channel.value = value;
        }
        channel.index = index;

        for (uint32_t i = 0; i < kSamples; ++i) {
            const uint32_t code = packet[2 + i / 2] >> (i % 2 * 4) & 15;
            const int32_t step = kSteps[static_cast<size_t>(channel.index)];
            int32_t change = step >> 3;

            if ((code & 4) != 0) {
                change += step;
            }
            if ((code & 2) != 0) {
                change += step >> 1;
            }
            if ((code & 1) != 0) {
                change += step >> 2;
            }

            channel.value =
                std::clamp(channel.value + ((code & 8) != 0 ? -change : change), -32768, 32767);
            channel.index = std::clamp(channel.index + kIndexSteps[code & 7], 0, 88);

            uint8_t* const to = out + size_t{2} * channels_.size() * i;
            to[0] = static_cast<uint8_t>(channel.value);
            to[1] = static_cast<uint8_t>(channel.value >> 8);
        }
    }

    std::vector<Channel> channels_;
};

// Whether a tag can be the name of a codec, which another program might know.
bool is_name(uint32_t tag) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        if ((tag >> shift & 0xFF) < ' ' || (tag >> shift & 0xFF) > '~') {
            return false;
        }
    }

    return true;
}

constexpr uint32_t kSoundBuffer = 0x10000;

SoundClip read_sound(File& file, const Track& track, uint32_t frames, Rate rate) {
    SoundClip clip;
    clip.rate = track.pcm.rate;
    clip.channels = track.pcm.channels;
    clip.bits = track.pcm.is_known ? track.pcm.bits : 16;
    clip.is_float = track.pcm.is_known && track.pcm.is_float;

    if (!track.pcm.is_known && clip.channels > ImaDecoder::kMaxChannels) {
        throw kDamaged;
    }
    if (uint64_t{clip.channels} * clip.bits > 8 * kSoundBuffer || clip.block_bytes() == 0
        || rate.num == 0) {
        throw kDamaged;
    }

    // The sound is as long as the pictures.
    const uint32_t block = clip.block_bytes();
    clip.total_bytes =
        static_cast<uint32_t>(rate.den * frames * (uint64_t{block} * clip.rate) / rate.num);

    const uint32_t packed_block =
        track.pcm.is_known ? block : ImaDecoder::kPacketBytes * clip.channels;
    const uint32_t unpacked_block = track.pcm.is_known ? block : ImaDecoder::kSamples * block;
    ImaDecoder ima(track.pcm.is_known ? 0 : clip.channels);

    // Chunks that follow each other in the file are read as one. What is left at the end of
    // them and too short for a block is left out.
    const std::vector<Sample> chunks = list_sound(track);
    std::vector<uint8_t> buffer(kSoundBuffer / packed_block * packed_block);

    if (buffer.empty()) {
        throw kDamaged;
    }

    uint64_t left = clip.total_bytes / unpacked_block * unpacked_block;

    for (size_t i = 0; i < chunks.size() && left != 0;) {
        int64_t at = chunks[i].offset;
        uint64_t size = chunks[i].size;

        for (++i; i < chunks.size() && chunks[i].offset == at + static_cast<int64_t>(size); ++i) {
            size += chunks[i].size;
        }

        while (size >= packed_block && left != 0) {
            const uint64_t wanted =
                std::min<uint64_t>(buffer.size(), size / packed_block * packed_block);
            file.seek(at);
            const size_t got = file.read(std::span(buffer).first(static_cast<size_t>(wanted)));
            const uint64_t blocks = std::min<uint64_t>(got / packed_block, left / unpacked_block);
            const size_t used = static_cast<size_t>(blocks * packed_block);
            const size_t start = clip.data.size();

            if (track.pcm.is_known) {
                clip.data.insert(
                    clip.data.end(),
                    buffer.begin(),
                    buffer.begin() + static_cast<ptrdiff_t>(used));
            } else {
                clip.data.resize(start + static_cast<size_t>(blocks * unpacked_block));
                for (uint64_t b = 0; b < blocks; ++b) {
                    ima.decode(
                        buffer.data() + b * packed_block,
                        clip.data.data() + start + b * unpacked_block);
                }
            }

            left -= blocks * unpacked_block;

            if (got < wanted) {  // the end of the file
                left = 0;
                break;
            }

            at += static_cast<int64_t>(got);
            size -= got;
        }
    }

    if (track.pcm.is_known && track.pcm.is_big_endian
        && (clip.bits == 16 || clip.bits == 24 || clip.bits == 32 || clip.bits == 64)) {
        const auto bytes = static_cast<ptrdiff_t>(clip.bits / 8);

        for (auto p = clip.data.begin(); clip.data.end() - p >= bytes; p += bytes) {
            std::reverse(p, p + bytes);
        }
    }

    // RAD asks for as much as fits into its buffer, until nothing more comes.
    std::vector<uint32_t>& pieces = clip.pieces.emplace();
    const uint32_t piece = kSoundBuffer / unpacked_block * unpacked_block;

    if (piece == 0) {
        throw kDamaged;
    }

    for (uint64_t at = 0; at < clip.data.size(); at += piece) {
        pieces.push_back(static_cast<uint32_t>(std::min<uint64_t>(piece, clip.data.size() - at)));
    }

    return clip;
}

}  // namespace

struct MovFile::State {
    explicit State(const std::string& path)
        : file(path) {
    }

    // Up to `limit` bytes of a sample. nullopt if it goes beyond the end of the file.
    [[nodiscard]] std::optional<std::vector<uint8_t>> load_sample(
        uint32_t number,
        uint64_t limit = UINT64_MAX) {
        if (number >= samples.size() || samples[number].offset < 0) {
            return std::nullopt;
        }

        const Sample& sample = samples[number];
        std::vector<uint8_t> data(static_cast<size_t>(std::min<uint64_t>(sample.size, limit)));

        file.seek(sample.offset);
        if (file.read(data) != data.size()) {
            return std::nullopt;
        }

        return data;
    }

    [[nodiscard]] bool read_sample(uint32_t number) {
        const std::optional<std::vector<uint8_t>> data = load_sample(number);

        if (!data) {
            return false;
        }

        return codec->is_wide() ? codec->decode(*data, std::span(wide))
                                : codec->decode(*data, std::span(pixels));
    }

    // Goes back to a key frame when the frames before this one haven't been read.
    void read_previous() {
        if (!codec->needs_previous() || index == expected) {
            return;
        }

        uint32_t first = index < samples.size() ? index : 0;

        while (first != 0 && !samples[first].is_key) {
            --first;
        }

        if (index > expected) {
            first = std::max(first, expected);
        }

        for (; first < index; ++first) {
            (void)read_sample(first);
        }
    }

    File file;

    uint32_t width{0};
    uint32_t height{0};
    uint32_t frame_count{0};
    uint32_t fps_num{1};
    uint32_t fps_den{1};
    bool has_pictures{false};
    bool is_known_to_windows{false};

    std::optional<mov::PictureCodec> codec;
    mov::Light light;

    std::vector<Sample> samples;
    std::vector<uint8_t> pixels;
    std::vector<uint16_t> wide;
    std::vector<float> linear;

    uint32_t index{0};     // of the frame to read
    uint32_t expected{0};  // the one that needs no going back

    std::optional<Track> sound;
    Rate rate{};
};

MovFile::MovFile(std::unique_ptr<State> state) noexcept
    : state_(std::move(state)) {
}

MovFile::MovFile(MovFile&&) noexcept = default;
MovFile& MovFile::operator=(MovFile&&) noexcept = default;
MovFile::~MovFile() = default;

Expected<MovFile> MovFile::open(const std::string& path, bool needs_pictures) {
    const auto fail = [&path](std::string_view reason) {
        return std::unexpected(
            Error{ErrorCode::UnsupportedFeature, path + ": " + std::string(reason)});
    };

    try {
        auto state = std::make_unique<State>(path);
        State& s = *state;
        Movie movie(s.file);

        for (Track& track : movie.tracks()) {
            if (track.kind == Track::Kind::kSound) {
                continue;
            }

            s.is_known_to_windows |=
                std::ranges::any_of(track.descriptions, [](const Track::Description& d) {
                    return d.tag == fourcc("jpeg") || d.tag == fourcc("png ")
                        || d.tag == fourcc("2vuy") || d.tag == fourcc("yuv2");
                });

            std::vector<Sample> samples = list_samples(track);
            if (&track == &movie.pictures()) {
                s.samples = std::move(samples);
            }
        }

        const Track& pictures = movie.pictures();
        s.width = pictures.width;
        s.height = pictures.height;
        s.frame_count = pictures.frame_count();

        if (pictures.times.empty()) {
            return fail(kDamaged.reason);
        }

        s.rate = frame_rate(movie, pictures);
        if (s.rate.num != 0 && s.rate.den != 0) {
            s.fps_num = static_cast<uint32_t>(s.rate.num);
            s.fps_den = static_cast<uint32_t>(s.rate.den);
        }

        // Nobody can read sound of an unknown format.
        if (const Track* const track = movie.sound(); track != nullptr
            && !track->descriptions.empty() && is_name(track->descriptions[0].tag)) {
            // RAD leaves such sound to Windows, so it depends on the system whether there is any.
            if (!track->pcm.is_known && track->descriptions[0].tag != fourcc("ima4")) {
                return fail("Only PCM and IMA ADPCM sound is supported in QuickTime files.");
            }

            // RAD takes the size of the chunks from the bytes that follow the empty table.
            if (track->chunk_runs.empty() && !track->chunks.empty()) {
                throw kDamaged;
            }

            s.sound = *track;

            // Wine doesn't know such sound and gives up then.
            if (track->pcm.is_known && track->pcm.is_big_endian && track->pcm.bits > 8) {
                s.is_known_to_windows = false;
            }
        }

        const Colors colors = pictures.colors.value_or(Colors{});
        mov::PictureCodec::Format format{movie.picture_codec(), 24, s.width, s.height};

        if (!pictures.descriptions.empty()) {
            format.depth = pictures.descriptions[0].depth;
        }

        format.is_rec709 =
            colors.matrix == 1 || (colors.matrix != 5 && colors.matrix != 6 && s.height >= 720);
        format.is_full_range = colors.is_full_range == 1;

        if (mov::is_prores(format.tag)) {
            const std::optional<std::vector<uint8_t>> start =
                s.load_sample(0, mov::kProresStartBytes);
            format.has_prores_alpha = start && mov::has_prores_alpha(*start);
        }

        s.codec = mov::PictureCodec::find(format);

        // Windows may know other codecs, but no other depths of these two.
        const bool may_be_known =
            is_name(format.tag) && format.tag != fourcc("raw ") && format.tag != fourcc("rle ");
        s.has_pictures = s.width != 0 && s.height != 0 && (s.codec || may_be_known);

        if (needs_pictures && s.has_pictures) {
            if (!s.codec) {
                return fail("RAD's QuickTime reader doesn't know the codec of the pictures.");
            }
            if (s.frame_count == 0) {
                return fail("The QuickTime file has no frames.");
            }

            const size_t values = size_t{4} * s.width * s.height;
            if (s.codec->is_wide()) {
                s.wide.resize(values);
                s.linear.resize(values);

                s.light.primaries = colors.primaries;
                if (colors.transfer == 16) {
                    s.light.curve = mov::Light::Curve::kPq;
                }
                if (colors.transfer == 18) {
                    s.light.curve = mov::Light::Curve::kHlg;
                }
            } else {
                s.pixels.resize(values);
            }
        }

        return MovFile(std::move(state));
    } catch (const BadMovie& bad) {
        return fail(bad.reason);
    }
}

bool MovFile::has_pictures() const noexcept {
    return state_->has_pictures;
}

bool MovFile::is_known_to_windows() const noexcept {
    return state_->is_known_to_windows;
}

uint32_t MovFile::width() const noexcept {
    return state_->width;
}

uint32_t MovFile::height() const noexcept {
    return state_->height;
}

uint32_t MovFile::fps_num() const noexcept {
    return state_->fps_num;
}

uint32_t MovFile::fps_den() const noexcept {
    return state_->fps_den;
}

uint32_t MovFile::frame_count() const noexcept {
    return state_->frame_count;
}

bool MovFile::has_alpha() const noexcept {
    return state_->codec && state_->codec->has_alpha();
}

bool MovFile::is_float() const noexcept {
    return state_->codec && state_->codec->is_wide();
}

uint32_t MovFile::peak_nits() const noexcept {
    switch (state_->light.curve) {
        case mov::Light::Curve::kPq:
            return 10000;
        case mov::Light::Curve::kHlg:
            return 1000;
        default:
            return 0;
    }
}

std::optional<SoundClip> MovFile::sound() const {
    const State& s = *state_;

    if (!s.sound) {
        return std::nullopt;
    }

    try {
        return read_sound(state_->file, *s.sound, s.frame_count, s.rate);
    } catch (const BadMovie&) {
        return std::nullopt;
    }
}

void MovFile::go_to(uint32_t frame) noexcept {
    state_->index = frame;
}

Picture MovFile::read_next() {
    State& s = *state_;
    s.read_previous();
    const bool has_read = s.read_sample(s.index);
    s.expected = has_read ? s.index + 1 : s.index;
    s.index = s.expected;

    Picture picture;
    picture.width = s.width;
    picture.height = s.height;
    picture.has_alpha = has_alpha();

    if (!is_float()) {
        picture.bgra = s.pixels;

        return picture;
    }

    if (has_read) {
        mov::make_linear(s.wide, s.light, s.linear);
    }

    RadExrImage& image = picture.exr.emplace();
    image.width = s.width;
    image.height = s.height;
    image.has_alpha = picture.has_alpha;
    image.rgba = s.linear;

    static constexpr std::array<float, 8>
        kRec709{0.64f, 0.33f, 0.3f, 0.6f, 0.15f, 0.06f, 0.3127f, 0.329f};
    static constexpr std::array<float, 8>
        kCinemaP3{0.68f, 0.32f, 0.265f, 0.69f, 0.15f, 0.06f, 0.314f, 0.351f};
    static constexpr std::array<float, 8>
        kDisplayP3{0.68f, 0.32f, 0.265f, 0.69f, 0.15f, 0.06f, 0.3127f, 0.329f};

    // Without HDR, RAD doesn't look at the primaries in the file.
    const bool is_hdr = peak_nits() != 0;
    const std::array<float, 8>* const primaries = !is_hdr ? &kRec709
        : s.light.primaries == 11                         ? &kCinemaP3
        : s.light.primaries == 12                         ? &kDisplayP3
                                                          : nullptr;

    image.is_rec2020 = is_hdr && s.light.primaries == 1;
    image.has_chromaticities = primaries != nullptr;
    if (primaries != nullptr) {
        std::ranges::copy(*primaries, image.chromaticities);
    }

    return picture;
}

}  // namespace bink2
