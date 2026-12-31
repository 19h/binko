#include "random_file.hpp"

#include "random_clip.hpp"

#include "bink2/video/decoder.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

namespace files {
namespace {

using Bytes = std::vector<uint8_t>;

constexpr uint32_t kHdr = 4;
constexpr uint32_t kColorMatrix = 0x10000;  // of the flags in the file

uint32_t get(const Bytes& b, size_t at) {
    uint32_t v = 0;

    std::memcpy(&v, b.data() + at, 4);

    return v;
}

void put(Bytes& b, size_t at, uint32_t v) {
    std::memcpy(b.data() + at, &v, 4);
}

std::string change(const char* what, uint32_t from, uint32_t to) {
    char text[80];

    std::snprintf(text, sizeof(text), "%s %x to %x", what, from, to);

    return text;
}

uint32_t random_number(Random& r) {
    const uint32_t high = r.below(0x10000);

    return high << 16 | r.below(0x10000);
}

// Changes one thing in a file that isn't damaged yet, or not much. `tracks_at` is where the
// table of sound tracks is.
std::string damage(Random& r, Bytes& b, size_t tracks_at, uint32_t tracks, uint32_t frames) {
    static constexpr struct {
        const char* name;
        size_t at;
    } kFields[] = {
        {"size", 4},
        {"frames", 8},
        {"largest frame", 12},
        {"internal frames", 16},
        {"width", 20},
        {"height", 24},
        {"rate", 28},
        {"rate divisor", 32},
        {"flags", 36},
        {"tracks", 40}};

    const size_t offsets_at = tracks_at + 12 * size_t{tracks};
    const size_t data_at = offsets_at + 4 * (size_t{frames} + 1);
    const auto random_offset = [&] {
        return offsets_at + 4 * r.below(frames + 1);
    };
    const uint32_t kind = r.below(28);

    if (kind >= 24) {
        // The flags and the offsets of the slices, at the start of a frame's picture.
        size_t at = get(b, random_offset()) & ~3u;
        for (uint32_t t = 0; t < tracks && at + 4 <= b.size(); ++t) {
            at += 4 + size_t{get(b, at)};
        }

        const uint32_t word = r.below(8);
        const uint32_t other_word = r.below(8);
        const uint32_t bit = 1u << r.below(32);
        const uint32_t any = r.below(2000);
        if (at + 32 > b.size()) {
            return "";
        }

        const uint32_t old = get(b, at + 4 * word);
        const uint32_t other = get(b, at + 4 * other_word);
        put(b,
            at + 4 * word,
            r.pick(
                {0u,
                 1u,
                 old + 4,
                 old - 4,
                 old + 1,
                 old + 2,
                 old ^ bit,
                 old ^ bit,
                 other,
                 any,
                 ~0u}));

        char name[24];
        std::snprintf(name, sizeof(name), "frame word %u", word);

        return change(name, old, get(b, at + 4 * word));
    }
    if (kind < 10) {
        const auto [name, at] = kFields[kind];
        const uint32_t old = get(b, at);
        const uint32_t bit = 1u << r.below(32);
        const uint32_t any = random_number(r);
        const uint32_t small = 1 + r.below(199);
        const uint32_t values[] = {
            0,       1,       old + 1,     old - 1,     old ^ bit,        0 - old,    old * 2,
            old / 2, 0x4000,  0x4001,      0x10000000,  0x10000001,       0x80000000, 0xFFFFFFFF,
            1000000, 1000001, old * 10000, old * 10001, old + 0x40000000, any,        small};
        put(b, at, r.pick(values));

        return change(name, old, get(b, at));
    }
    if (kind == 10) {
        if (tracks == 0) {
            return "";
        }

        const size_t at = tracks_at + 4 * r.below(3 * tracks);
        const uint32_t old = get(b, at);
        const uint32_t bit = 1u << r.below(32);
        const uint32_t any = random_number(r);
        put(b,
            at,
            r.pick({0u, old ^ bit, old & 0xFFFF0000, old & 0x0FFFFFFF, old | 0x90000000, any}));

        return change("track", old, get(b, at));
    }
    if (kind < 14) {
        const size_t at = random_offset();
        const uint32_t old = get(b, at);
        const uint32_t bit = 1u << r.below(32);
        const uint32_t any = random_number(r);
        const uint32_t other = get(b, random_offset());
        put(b,
            at,
            r.pick(
                {0u,
                 old + 4,
                 old - 4,
                 old ^ 1,
                 old ^ 2,
                 old + 1000,
                 old - 1000,
                 old ^ bit,
                 any,
                 other}));

        return change("offset", old, get(b, at));
    }
    if (kind < 16) {
        const auto size = static_cast<uint32_t>(b.size());
        const uint32_t end = get(b, random_offset()) & ~3u;
        const uint32_t any = r.below(size);
        const uint32_t to = std::min(
            size,
            r.pick(
                {size - 1,
                 size - 2,
                 size - 4,
                 size - 8,
                 size - 20,
                 size / 2,
                 43u,
                 50u,
                 end,
                 end - 4,
                 end + 4,
                 any}));
        b.resize(to);

        return change("cut", size, to);
    }
    if (kind == 16) {
        const uint32_t name = 1 + r.below(8);
        const uint32_t extra = r.pick({0u, 0u, 5u});
        const uint32_t method = r.pick({0u, 0u, 0u, 8u});
        Bytes head(30 + name + extra, 'a');
        const uint32_t size = static_cast<uint32_t>(b.size());
        const uint16_t lengths[] = {static_cast<uint16_t>(name), static_cast<uint16_t>(extra)};

        put(head, 0, 0x04034B50), put(head, 4, 20), put(head, 8, method), put(head, 12, 0),
            put(head, 16, 0);
        put(head, 18, size), put(head, 22, size);
        std::memcpy(&head[26], lengths, 4);
        b.insert(b.begin(), head.begin(), head.end());

        return change("zip method", 0, method);
    }
    if (kind == 17) {
        const uint8_t old = b[3];
        b[3] = static_cast<uint8_t>("abdefghijkmno"[r.below(13)]);

        return change("version", old, b[3]);
    }

    // The frames themselves.
    const auto size = static_cast<uint32_t>(b.size() - data_at);
    const uint32_t from = r.below(size);

    if (kind < 21) {
        for (uint32_t n = 1 + r.below(8); n != 0; --n) {
            const uint32_t at = r.below(size);
            b[data_at + at] ^= static_cast<uint8_t>(1u << r.below(8));
        }

        return "bits";
    }

    const uint32_t n = std::min(size - from, 1 + r.below(200));
    if (kind == 21) {
        std::fill_n(
            b.begin() + static_cast<ptrdiff_t>(data_at + from),
            n,
            static_cast<uint8_t>(r.pick({0, 255})));

        return change("filled", from, from + n);
    }

    for (uint32_t i = 0; i < n; ++i) {
        b[data_at + from + i] = static_cast<uint8_t>(r.below(256));
    }

    return change("random", from, from + n);
}

// Sound at full scale, or with a rate that the 16 bits in the file cannot hold. Decoders take
// the packets of those for another rate, and read past their end into the next packet, the
// picture or older frames.
clips::SoundTrack make_odd_sound(Random& r, const clips::Settings& s) {
    clips::SoundTrack track;
    track.id = r.below(100);
    track.rate = r.chance(0.5) ? 65537 + r.below(60000) : 6000 + r.below(42000);
    track.channels = 1 + r.below(2);
    track.level = r.pick({0u, 0u, 1u, 4u, 9u}) + (s.version != 200 && r.chance(0.5) ? 100 : 0);
    const double seconds =
        std::min(4.0, static_cast<double>(s.frames.size()) * s.fps_den / s.fps_num);
    const auto samples = static_cast<uint32_t>(seconds * track.rate) + 1;
    const uint32_t period = 2 + r.below(r.pick({6u, 100u, 2000u}));
    uint32_t kind = 0;

    for (uint32_t i = 0; i < samples; ++i) {
        if (i % 3000 == 0) {
            kind = r.below(5);
        }

        for (uint32_t c = 0; c < track.channels; ++c) {
            const bool is_high = (i + c * period / 4) % period < period / 2;
            const int32_t noise = static_cast<int32_t>(r.below(0x10000)) - 0x8000;
            const int32_t v = kind == 0 ? (is_high ? 0x7FFF : -0x8000)
                : kind == 1             ? noise
                : kind == 2             ? (noise < 0 ? -0x8000 : 0x7FFF)
                : kind == 3             ? (i % period == 0 ? -0x8000 : 0)
                                        : 0;
            track.pcm.push_back(static_cast<int16_t>(v));
        }
    }

    return track;
}

}  // namespace

File make(uint64_t seed) {
    clips::Clip clip = clips::make(seed);
    Random r(seed + 0x62696E6B);

    if (clip.planes.size() > 10) {
        clip.planes.resize(10), clip.settings.frames.resize(10);
    }

    if (r.chance(0.3)) {
        clip.settings.sound.push_back(make_odd_sound(r, clip.settings));
    }

    const uint32_t threads = r.pick({1u, 2u, 3u, 4u, 8u, 8u, 8u});
    File file{
        clip.settings.description() + ", threads " + std::to_string(threads),
        clips::encode(clip),
        threads};
    Bytes& b = file.bytes;
    if (b.size() < 48) {
        return file;
    }

    const uint32_t frames = get(b, 16);
    const uint32_t flags = get(b, 36);
    const uint32_t tracks = get(b, 40);

    const bool is_oldest = b[0] == 'B' && b[3] < 'k';
    const size_t colors = (flags & kHdr) != 0 ? 12 : (flags & kColorMatrix) != 0 ? 24 : 0;
    const size_t tracks_at = is_oldest ? 44 : 48 + 4 * size_t{flags >> 24} + colors;
    if (r.chance(0.1)) {
        return file;
    }

    for (uint32_t n = r.pick({1u, 1u, 1u, 2u}); n != 0; --n) {
        const std::string note = damage(r, b, tracks_at, tracks, frames);
        file.description += ", " + note;
        if (note.starts_with("cut") || note.starts_with("zip")) {
            break;
        }
    }

    return file;
}

Hash hash_start(const bink2::ClipInfo& info) {
    Hash hash;
    for (const uint32_t number :
         {info.width, info.height, info.frame_count, info.fps_num, info.fps_den}) {
        hash.add(uint64_t{number});
    }

    return hash;
}

std::span<const uint8_t> pixels(const bink2::Picture& picture) {
    if (!picture.exr) {
        return picture.bgra;
    }

    const auto& rgba = picture.exr->rgba;

    return {reinterpret_cast<const uint8_t*>(rgba.data()), rgba.size() * sizeof(rgba[0])};
}

std::vector<uint32_t> track_ids(const std::string& path) {
    std::vector<uint32_t> ids;
    const auto bink = bink2::BinkDecoder::open(path);
    if (!bink) {
        return ids;
    }

    for (const bink2::TrackInfo& track : (*bink)->tracks()) {
        if (std::ranges::find(ids, track.track_id) == ids.end()) {
            ids.push_back(track.track_id);
        }
    }

    return ids;
}

std::optional<std::vector<uint8_t>> read_track(const bink2::ClipSource& clip, uint32_t id) {
    auto sound = clip.sound(id);
    if (!sound) {
        return std::nullopt;
    }

    return std::move(sound->parts[0].clip.data);
}

}  // namespace files
