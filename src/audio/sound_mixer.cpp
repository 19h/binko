// RAD's BinkMix command.
#include "bink2/audio/sound_mixer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace bink2 {
namespace {

constexpr size_t kHeaderBytes = 44;
constexpr uint32_t kRdft = 0x80000000u;  // of the track types
constexpr uint32_t kDct = 0x10000000u;
constexpr uint32_t kSoundStateBytes = 112;  // per new track
// More only comes from damaged headers. RAD would try.
constexpr uint32_t kMostFrames = 100'000'000;
constexpr uint32_t kMostTracks = 1'000'000;

uint32_t load(const uint8_t* bytes) noexcept {
    return bytes[0] | uint32_t{bytes[1]} << 8 | uint32_t{bytes[2]} << 16 | uint32_t{bytes[3]} << 24;
}

void store(uint8_t* bytes, uint32_t value) noexcept {
    for (int i = 0; i < 4; ++i) {
        bytes[i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

void append(std::vector<uint8_t>& out, uint32_t value) {
    uint8_t bytes[4];

    store(bytes, value);
    out.insert(out.end(), bytes, bytes + 4);
}

std::unexpected<Error> bad_file(const char* reason) {
    return std::unexpected(Error{ErrorCode::CorruptHeader, reason});
}

struct Head {
    uint32_t marker{0};
    uint32_t bytes{0};
    uint32_t frames{0};
    uint32_t largest{0};
    uint32_t table_frames{0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t rate{0};
    uint32_t rate_div{0};
    uint32_t flags{0};
    uint32_t tracks{0};

    [[nodiscard]] uint32_t extension_bytes() const noexcept {
        if (!is_binkv23d_or_later(marker) && !is_binkv11_or_later_but_not_v2(marker)) {
            return 0;
        }

        uint32_t size = 4u + 4u * (flags >> 24);
        if ((flags & static_cast<uint32_t>(OpenFlags::Hdr)) != 0) {
            size += 12u;
        }
        if ((flags & static_cast<uint32_t>(OpenFlags::CustomColorSpace)) != 0) {
            size += 24u;
        }

        return size;
    }
};

// In the order of the file.
constexpr uint32_t Head::* kHeadFields[] = {
    &Head::marker,
    &Head::bytes,
    &Head::frames,
    &Head::largest,
    &Head::table_frames,
    &Head::width,
    &Head::height,
    &Head::rate,
    &Head::rate_div,
    &Head::flags,
    &Head::tracks};
static_assert(std::size(kHeadFields) * 4u == kHeaderBytes);

// RAD reads frames and tables into one block of memory and checks no size. What lies
// where decides what becomes of a damaged file: a frame that is larger than the header
// says runs on into the tables, and one that the file has no data for shows what the
// buffer holds from the frames before. An access to what RAD's result can't be told
// for fails, and so do all that follow.
class Memory {
public:
    explicit Memory(uint64_t first_part) noexcept
        : first_part_((first_part + 31u) & ~uint64_t{31}) {
    }

    // Returns where the part begins.
    uint64_t add(uint64_t size) noexcept {
        const uint64_t at = first_part_ + added_;
        const uint64_t lines = (size + 31u) / 32u;

        added_ += 32u * (lines + ((added_ / 32u - lines + 1u) & 31u));

        return at;
    }

    // Large parts that nothing is written to take up no memory.
    [[nodiscard]] bool allocate() {
        bytes_.reset(static_cast<uint8_t*>(std::calloc(first_part_ + added_, 1)));

        return bytes_ != nullptr;
    }

    void forbid(uint64_t begin, uint64_t size) noexcept {
        forbidden_ = begin, forbidden_end_ = begin + size;
    }

    [[nodiscard]] bool holds(uint64_t at, uint64_t size) const noexcept {
        const uint64_t end = first_part_ + added_;

        return at <= end && size <= end - at && (at >= forbidden_end_ || at + size <= forbidden_);
    }

    // No program has as much memory in one piece as sizes that come out negative ask for,
    // or as those that begin behind such a one.
    [[nodiscard]] bool goes_too_far(uint64_t at, uint64_t size) const noexcept {
        return at + size > first_part_ + added_ + (uint64_t{1} << 28);
    }

    // The `size` bytes from `at` on, or nullptr.
    uint8_t* find(uint64_t at, uint64_t size) noexcept {
        if (!holds(at, size)) {
            has_failed_ = true;
        }

        return has_failed_ ? nullptr : bytes_.get() + at;
    }

    uint32_t get(uint64_t at) noexcept {
        const uint8_t* p = find(at, 4);

        return p != nullptr ? load(p) : 0u;
    }

    void put(uint64_t at, uint32_t value) noexcept {
        if (uint8_t* p = find(at, 4)) {
            store(p, value);
        }
    }

    [[nodiscard]] bool has_failed() const noexcept {
        return has_failed_;
    }

private:
    struct Free {
        void operator()(uint8_t* p) const noexcept {
            std::free(p);
        }
    };

    std::unique_ptr<uint8_t, Free> bytes_;
    uint64_t first_part_;
    uint64_t added_{0};

    uint64_t forbidden_{0};
    uint64_t forbidden_end_{0};

    bool has_failed_{false};
};

// RAD's buffers for files. They matter where a size comes out
// negative, which makes it one of 2 to 4 GB: Windows refuses to read or write as much,
// but what the buffer has or takes is copied before.
constexpr uint32_t kFileBufferBytes = 0x40000;

class InputFile {
public:
    // Behind the header, with which the buffer was filled.
    explicit InputFile(std::span<const uint8_t> file) noexcept
        : file_(file)
        , position_(kHeaderBytes)
        , buffer_end_(std::min<size_t>(kFileBufferBytes, file.size()))
        , buffer_bytes_(static_cast<uint32_t>(buffer_end_)) {
    }

    void read(Memory& memory, uint64_t to, uint32_t size) noexcept {
        while (size != 0) {
            const size_t buffered = std::min<size_t>(size, buffer_end_ - position_);
            take(memory, to, buffered);
            size -= static_cast<uint32_t>(buffered);
            if (size == 0) {
                return;
            }

            to += buffered;
            const size_t rest = file_.size() - position_;
            if (size >= buffer_bytes_) {
                is_short_ |= size > rest;
                if (!memory.goes_too_far(to, size)) {
                    take(memory, to, std::min<size_t>(size, rest));
                }
                buffer_end_ = position_;
                return;
            }

            buffer_bytes_ = static_cast<uint32_t>(std::min<size_t>(kFileBufferBytes, rest));
            buffer_end_ = position_ + buffer_bytes_;
        }
    }

    [[nodiscard]] bool is_short() const noexcept {
        return is_short_;
    }

private:
    void take(Memory& memory, uint64_t to, size_t size) noexcept {
        if (size == 0) {
            return;
        }

        if (uint8_t* p = memory.find(to, size)) {
            std::memcpy(p, file_.data() + position_, size);
        }
        position_ += size;
    }

    std::span<const uint8_t> file_;
    size_t position_;

    size_t buffer_end_;
    uint32_t buffer_bytes_;  // of the last time that it was filled

    bool is_short_{false};
};

class OutputFile {
public:
    // `most_bytes` limits what is copied from the memory.
    OutputFile(std::vector<uint8_t>& bytes, uint64_t most_bytes) noexcept
        : bytes_(bytes)
        , most_bytes_(most_bytes) {
    }

    [[nodiscard]] uint32_t tell() const noexcept {
        return static_cast<uint32_t>(bytes_.size());
    }

    [[nodiscard]] bool is_too_long() const noexcept {
        return copied_ > most_bytes_;
    }

    // Makes room for what is only known in the end.
    void skip(size_t size) {
        bytes_.resize(bytes_.size() + size);
        count(size);
    }

    void write(Memory& memory, uint64_t from, uint32_t size) {
        const bool is_direct = size >= kFileBufferBytes * 2u && memory.goes_too_far(from, size);

        if (is_direct && buffered_ != 0) {
            copy(memory, from, kFileBufferBytes - buffered_);
        }
        if (is_direct) {
            buffered_ = 0;
            return;
        }

        copy(memory, from, size);
        count(size);
    }

    // RAD goes back to write the sizes of a sound that isn't empty, and so empties the buffer.
    void write_sound(std::span<const uint8_t> sound) {
        append(bytes_, static_cast<uint32_t>(sound.size()));
        bytes_.insert(bytes_.end(), sound.begin(), sound.end());

        if (sound.empty()) {
            count(4);
        } else {
            buffered_ = 0;
        }
    }

private:
    void copy(Memory& memory, uint64_t from, uint32_t size) {
        if (size == 0) {
            return;
        }

        copied_ += size;
        if (const uint8_t* p = memory.find(from, size); p != nullptr && !is_too_long()) {
            bytes_.insert(bytes_.end(), p, p + size);
        }
    }

    // The buffer is written when more comes than it has room for.
    void count(size_t size) noexcept {
        const size_t room = kFileBufferBytes - buffered_;

        if (buffered_ == 0 && size > kFileBufferBytes) {
            return;
        }
        if (size <= room) {
            buffered_ += static_cast<uint32_t>(size);
            return;
        }

        size -= room;
        buffered_ = size >= kFileBufferBytes ? 0u : static_cast<uint32_t>(size);
    }

    std::vector<uint8_t>& bytes_;

    uint64_t copied_{0};
    uint64_t most_bytes_;

    uint32_t buffered_{0};
};

Expected<ClipSound> encode_sound(
    const Head& head,
    const std::optional<ClipSoundSource>& source,
    ClipSoundOptions options) {
    // From the second frame on, RAD shows the frame rate, and crashes if it divides by 0.
    if (head.rate_div == 0 && head.frames > 1) {
        return bad_file("The Bink file has no frame rate.");
    }
    if (!source) {
        return ClipSound{};
    }
    if (head.rate == 0) {
        return bad_file("The Bink file has no frame rate.");
    }

    const bool is_version2 = (head.flags & static_cast<uint32_t>(OpenFlags::AudioV2)) != 0;
    const bool is_old = options.level >= 100;

    options.audio_flags = is_version2 ? audio_flags::kDCT | audio_flags::kVersion2
        : is_old                      ? 0u
                                      : audio_flags::kDCT;
    options.level %= 100u;
    options.fps_num = head.rate;
    options.fps_den = std::max(head.rate_div, 1u);
    options.frame_count =
        head.rate_div != 0 ? head.frames : 0u;  // a clip without duration has no sound

    auto sound = encode_clip_sound(*source, options);
    // RAD's encoder goes on without a sound that it cannot open, but BinkMix gives up.
    if (sound && sound->tracks.empty()) {
        return std::unexpected(Error{ErrorCode::InvalidArgument, "The sound has no such track."});
    }

    // The type names the old codec even where version 2 is used.
    if (sound && is_old && is_version2) {
        for (ContainerTrack& t : sound->tracks) {
            t.type += kRdft - kDct;
        }
    }

    return sound;
}

}  // namespace

Expected<EncodedClip> mix_sound(
    std::span<const uint8_t> file,
    const std::optional<ClipSoundSource>& sound,
    const MixOptions& options) {
    if (file.size() < kHeaderBytes || !is_bink(load(file.data()))) {
        return std::unexpected(Error{ErrorCode::NotABinkFile, "Input file isn't a Bink file."});
    }

    Head head;
    for (size_t i = 0; i < std::size(kHeadFields); ++i) {
        head.*kHeadFields[i] = load(file.data() + 4u * i);
    }

    if (std::max(head.frames, head.table_frames) > kMostFrames || head.tracks > kMostTracks) {
        return bad_file("The Bink file is damaged.");
    }
    if (options.force_rate.num != 0 && options.force_rate.den != 0) {
        head.rate = options.force_rate.num;
        head.rate_div = options.force_rate.den;
    }

    const auto fresh = encode_sound(head, sound, options.sound);
    if (!fresh) {
        return std::unexpected(fresh.error());
    }

    std::vector<uint32_t> fresh_ids;
    for (const ContainerTrack& t : fresh->tracks) {
        fresh_ids.push_back(t.track_id);
    }
    if (!sound) {
        fresh_ids.push_back(options.sound.track_id);  // the track to remove
    }

    const uint32_t extension_bytes = head.extension_bytes();
    const uint32_t offsets_bytes = 4u * head.table_frames + 4u;
    const uint32_t most_tracks_bytes = 4u * (static_cast<uint32_t>(fresh_ids.size()) + head.tracks);
    Memory memory(most_tracks_bytes);
    const uint64_t ids = 0;
    const uint64_t extension = extension_bytes != 0 ? memory.add(extension_bytes) : 0;
    const uint64_t buffer = memory.add(head.largest);
    const uint64_t sound_states = memory.add(kSoundStateBytes * uint64_t{fresh_ids.size()});
    const uint64_t offsets =
        memory.add(offsets_bytes);  // of the frames and the end; bit 0 marks key frames
    const uint64_t new_offsets = memory.add(offsets_bytes);
    const uint64_t sizes = memory.add(most_tracks_bytes);
    const uint64_t types = memory.add(most_tracks_bytes);

    if (!memory.allocate()) {
        return std::unexpected(
            Error{ErrorCode::OutOfMemory, "Not enough memory for the Bink file."});
    }
    if (sound) {
        memory.forbid(sound_states, kSoundStateBytes * uint64_t{fresh_ids.size()});
    }

    InputFile in(file);
    in.read(memory, extension, extension_bytes);
    in.read(memory, sizes, 4u * head.tracks);
    in.read(memory, types, 4u * head.tracks);
    in.read(memory, ids, 4u * head.tracks);
    in.read(memory, offsets, offsets_bytes);

    // A track without a type counts, but is left out all the same.
    uint32_t tracks = static_cast<uint32_t>(fresh->tracks.size());
    for (uint32_t t = 0; t < head.tracks; ++t) {
        if (std::ranges::find(fresh_ids, memory.get(ids + 4u * t)) != fresh_ids.end()) {
            memory.put(types + 4u * t, 0);
        } else {
            ++tracks;
        }
    }

    // An undamaged file grows by the new sound and its place in the header.
    size_t added = 12u * fresh->tracks.size();
    for (const auto& chunks : fresh->chunks) {
        added += 4u * size_t{head.frames};
        for (const BinkAudioChunk& chunk : chunks) {
            added += chunk.data.size();
        }
    }

    EncodedClip out;
    OutputFile to(out.file, uint64_t{file.size()} + UINT32_MAX);
    out.file.reserve(file.size() + added);
    for (const size_t size :
         {kHeaderBytes,
          size_t{extension_bytes},
          4u * size_t{tracks},
          4u * size_t{tracks},
          4u * size_t{tracks},
          size_t{offsets_bytes}}) {
        to.skip(size);
    }

    uint32_t largest = 0;
    for (uint32_t f = 0; f < head.frames && !memory.has_failed() && !to.is_too_long(); ++f) {
        const uint64_t at = 4u * uint64_t{f};
        const uint64_t next = at + 4u;
        const uint32_t begin = to.tell();
        const uint32_t size = (memory.get(offsets + next) & ~1u) - (memory.get(offsets + at) & ~1u);

        in.read(memory, buffer, size);
        memory.put(new_offsets + at, begin);
        memory.put(new_offsets + at, begin | (memory.get(offsets + at) & 1u));

        uint64_t rest = buffer;
        for (uint32_t t = 0; t < head.tracks && !memory.has_failed(); ++t) {
            const uint32_t chunk = memory.get(rest) + 4u;
            if (memory.get(types + 4u * t) != 0) {
                to.write(memory, rest, chunk);
            }
            rest += chunk;
        }

        for (const auto& chunks : fresh->chunks) {
            to.write_sound(f < chunks.size() ? chunks[f].data : std::span<const uint8_t>{});
        }
        to.write(memory, rest, size - static_cast<uint32_t>(rest - buffer));

        const uint32_t end = to.tell();
        memory.put(new_offsets + next, end);
        largest = std::max(largest, end - begin);
        memory.put(
            new_offsets + next,
            memory.get(new_offsets + next) | (memory.get(offsets + next) & 1u));
    }

    // The tracks that stay move up, and the new ones follow.
    const auto finish_table = [&](uint64_t table, uint32_t ContainerTrack::* field) {
        uint64_t used = 0;

        for (uint32_t t = 0; t < head.tracks; ++t) {
            if (memory.get(types + 4u * t) != 0) {
                memory.put(table + 4u * used++, memory.get(table + 4u * t));
            }
        }

        for (const ContainerTrack& t : fresh->tracks) {
            memory.put(table + 4u * used++, t.*field);
        }
    };
    finish_table(sizes, &ContainerTrack::max_size);
    finish_table(ids, &ContainerTrack::track_id);
    finish_table(types, &ContainerTrack::type);

    head.bytes = to.tell() - 8u;
    head.largest = largest;
    head.tracks = tracks;

    uint8_t* p = out.file.data();
    for (const auto field : kHeadFields) {
        store(p, head.*field), p += 4;
    }

    const auto finish = [&](uint64_t from, size_t size) {
        if (const uint8_t* q = memory.find(from, size); q != nullptr && size != 0) {
            std::memcpy(p, q, size);
        }
        p += size;
    };
    finish(extension, extension_bytes);
    finish(sizes, 4u * size_t{tracks});
    finish(types, 4u * size_t{tracks});
    finish(ids, 4u * size_t{tracks});
    finish(new_offsets, offsets_bytes);

    if (memory.has_failed() || to.is_too_long()) {
        return bad_file("The Bink file is damaged.");
    }

    if (in.is_short()) {
        out.warnings.emplace_back(
            "The Bink file is damaged or ends early. Old data takes the place of what is missing, "
            "as with RAD.");
    }

    out.marker = head.marker;
    out.width = head.width;
    out.height = head.height;
    out.frame_count = head.frames;

    return out;
}

}  // namespace bink2
