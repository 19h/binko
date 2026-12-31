// Smacker files as input of the encoder. tests/encoder/oracle/rad_fuzz.py compares the
// pictures and the sound of random files with those of RAD's player.
#include "formats/player_file.hpp"
#include "support/test_files.hpp"
#include "support/test_harness.hpp"
#include "bink2/core/bit_writer.hpp"
#include "bink2/encoder/clip_source.hpp"
#include "bink2/formats/smacker_reader.hpp"

#include <array>
#include <initializer_list>
#include <string>
#include <vector>

namespace {

using bink2_test::Bytes;
using Colour = std::array<uint8_t, 4>;  // B, G, R, A

constexpr Colour kRed{0, 0, 255, 255};
constexpr Colour kGreen{0, 255, 0, 255};
constexpr Colour kBlue{255, 0, 0, 255};

void put(Bytes& out, const Bytes& bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

void put32(Bytes& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
}

void put16(Bytes& out, uint32_t v) {
    for (int i = 0; i < 2; ++i) {
        out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
}

Bytes bits(std::initializer_list<std::array<uint32_t, 2>> values) {  // each one with its length
    bink2::BitWriter out;

    for (const auto& [value, length] : values) {
        out.write_bits(value, length);
    }

    return out.finish();
}

struct Frame {
    uint8_t kinds;  // 1: a palette, 2, 4, ...: sound of the first track, the second one, ...
    Bytes data;
};

// Two blocks of 4x4 pixels, 40 ms per frame. Each block has one colour of the palette:
// number 5 where the picture has a bit 0, and number 6 where it has a bit 1.
Bytes smacker(
    const std::vector<Frame>& frames,
    const std::array<uint32_t, 7>& tracks = {},
    uint32_t rate = 40) {
    const Bytes trees =
        bits({{0, 3},                             // three trees that are missing
              {1, 1},                             // the one for the kinds of blocks
              {1, 1},  {0, 1},  {3, 8},  {0, 1},  // low bytes: always 3, one filled block
              {1, 1},  {1, 1},  {0, 1},  {5, 8}, {0, 1}, {6, 8}, {0, 1},  // high bytes: 5 or 6
              {1, 16}, {2, 16}, {4, 16},  // codes for repetitions, not used
              {1, 1},  {0, 1},  {0, 1},  {0, 1}, {1, 1}, {0, 1}});  // both codes
    Bytes file{'S', 'M', 'K', '2'};

    for (const uint32_t v : {8u, 4u, static_cast<uint32_t>(frames.size()), rate, 0u}) {
        put32(file, v);
    }
    file.resize(file.size() + 28);  // the largest packets of the tracks
    put32(file, static_cast<uint32_t>(trees.size()));

    for (const uint32_t v : {0u, 0u, 0u, 12u}) {
        put32(file, v);
    }
    for (const uint32_t v : tracks) {
        put32(file, v);
    }
    put32(file, 0);

    for (const Frame& f : frames) {
        put32(file, static_cast<uint32_t>(f.data.size()));
    }
    for (const Frame& f : frames) {
        file.push_back(f.kinds);
    }

    put(file, trees);
    for (const Frame& f : frames) {
        put(file, f.data);
    }

    return file;
}

Bytes sound_packet(const Bytes& data) {
    Bytes out;

    put32(out, static_cast<uint32_t>(data.size() + 4));
    put(out, data);

    return out;
}

Bytes joined(std::initializer_list<Bytes> parts) {
    Bytes out;

    for (const Bytes& p : parts) {
        put(out, p);
    }

    return out;
}

// keeps five colours; red and green
const Bytes kPalette{2, 0x84, 63, 0, 0, 0, 63, 0};
// number 5 becomes the old number 6; blue
const Bytes kNextPalette{2, 0x84, 0x40, 6, 0, 0, 63, 0x80};

Bytes pictures(uint32_t left, uint32_t right) {
    return bits({{left, 1}, {right, 1}});
}

// Three frames; the colours change with the third one.
std::vector<Frame> three_frames() {
    return {
        {1, joined({kPalette, pictures(0, 1)})},
        {0, pictures(1, 1)},
        {1, joined({kNextPalette, pictures(0, 1)})}};
}

bool shows(const std::vector<uint8_t>& picture, Colour left, Colour right) {
    if (picture.size() != 8 * 4 * 4) {
        return false;
    }

    for (size_t i = 0; i < picture.size(); ++i) {
        if (picture[i] != (i / 16 % 2 == 0 ? left : right)[i % 4]) {
            return false;
        }
    }

    return true;
}

// A 32-bit program whose only section holds block `number` of its string table.
Bytes program(uint32_t number, const std::string& text) {
    constexpr uint32_t kSection = 0x200;
    constexpr uint32_t kAddress = 0x1000;
    constexpr uint32_t kStrings = 6;
    constexpr uint32_t kSub = 0x80000000;

    Bytes resources;
    const auto directory = [&](uint32_t id, uint32_t to) {
        resources.resize(resources.size() + 14);
        put16(resources, 1);
        put32(resources, id);
        put32(resources, to);
    };

    directory(kStrings, kSub | 24);
    directory(number, kSub | 48);
    directory(0x409, 72);

    Bytes strings;
    put16(strings, 0);  // the first string is empty
    put16(strings, static_cast<uint32_t>(text.size()));
    for (const char c : text) {
        put16(strings, static_cast<uint8_t>(c));
    }

    put32(resources, kAddress + 88);
    put32(resources, static_cast<uint32_t>(strings.size()));
    resources.resize(88);
    put(resources, strings);

    Bytes file{'M', 'Z'};
    file.resize(60);
    put32(file, 64);
    put(file, {'P', 'E', 0, 0, 0x4C, 1, 1, 0});
    file.resize(file.size() + 12);
    put16(file, 224);
    put16(file, 0x102);
    put16(file, 0x10B);

    file.resize(64 + 24 + 96 + 8 * 2);
    put32(file, kAddress);
    put32(file, static_cast<uint32_t>(resources.size()));

    file.resize(64 + 24 + 224);
    put(file, {'.', 'r', 's', 'r', 'c', 0, 0, 0});
    for (const uint32_t v : {0x200u, kAddress, 0x200u, kSection}) {
        put32(file, v);
    }

    file.resize(kSection);
    put(file, resources);
    file.resize(2 * kSection);

    return file;
}

}  // namespace

BINK2_TEST(smacker_pictures_and_palettes) {
    auto file = bink2::SmackerFile::parse(smacker(three_frames()));
    CHECK(file.has_value());
    CHECK_EQ(file->width(), 8u);
    CHECK_EQ(file->height(), 4u);
    CHECK_EQ(file->frame_count(), 3u);
    CHECK_EQ(file->fps_num(), 1000u);
    CHECK_EQ(file->fps_den(), 40u);

    CHECK(shows(file->read_frame(0), kRed, kGreen));
    CHECK(shows(file->read_frame(1), kGreen, kGreen));
    CHECK(shows(file->read_frame(2), kGreen, kBlue));
    CHECK(shows(file->read_frame(0), kRed, kGreen));  // goes back
    CHECK(shows(file->read_frame(2), kGreen, kBlue));
    CHECK(!file->find_track(0));

    const auto negative =
        bink2::SmackerFile::parse(smacker(three_frames(), {}, static_cast<uint32_t>(-3333)));
    CHECK(negative.has_value());
    CHECK_EQ(negative->fps_num(), 100000u);
    CHECK_EQ(negative->fps_den(), 3333u);
}

BINK2_TEST(smacker_sound) {
    constexpr uint32_t kThere = 0x40000000;
    constexpr uint32_t kPacked = 0x80000000;
    constexpr uint32_t kRate = 1000;

    // 8-bit differences of +1 or -1, starting with 100: 100, 101, 102, 101.
    Bytes packed;
    put32(packed, 4);
    put(packed,
        bits(
            {{1, 1},
             {0, 1},
             {0, 1},
             {0, 1},
             {1, 1},
             {0, 1},
             {1, 8},
             {0, 1},
             {255, 8},
             {0, 1},
             {100, 8},
             {0b100, 3}}));

    std::vector<Frame> frames = three_frames();
    frames[0] = {
        1 | 4 | 64,
        joined({kPalette, sound_packet({1, 2, 3, 4}), sound_packet(packed), pictures(0, 1)})};
    frames[2] = {4, joined({sound_packet({5, 6, 7, 8}), pictures(1, 1)})};

    std::array<uint32_t, 7> tracks{};
    tracks[1] = kThere | kRate;
    tracks[5] = kThere | kPacked | kRate;

    const auto file = bink2::SmackerFile::parse(smacker(frames, tracks));
    CHECK(file.has_value());
    CHECK(file->find_track(0) == 1u);  // the first one there is
    CHECK(file->find_track(2) == 1u);
    CHECK(file->find_track(6) == 5u);
    CHECK(!file->find_track(1));
    CHECK(!file->find_track(9));  // the seventh, which is missing

    const auto plain = file->sound(1);
    CHECK(plain.has_value());
    CHECK_EQ(plain->rate, kRate);
    CHECK_EQ(plain->channels, 1u);
    CHECK_EQ(plain->bits, 8u);
    CHECK(plain->data == Bytes({1, 2, 3, 4, 5, 6, 7, 8}));
    CHECK(plain->pieces == std::vector<uint32_t>({4, 4}));
    CHECK_EQ(plain->total_bytes, uint64_t{3 * kRate});  // RAD counts a second per frame here

    const auto differences = file->sound(5);
    CHECK(differences.has_value());
    CHECK(differences->data == Bytes({100, 101, 102, 101}));
    CHECK_EQ(differences->total_bytes, uint64_t{120});  // three frames of 40 ms
}

BINK2_TEST(smacker_damage) {
    const Bytes good = smacker(three_frames());
    const auto is_read = [](Bytes file) {
        return bink2::SmackerFile::parse(std::move(file)).has_value();
    };

    CHECK(is_read(good));
    for (size_t bytes = 0; bytes < good.size(); ++bytes) {
        CHECK(!is_read({good.begin(), good.begin() + static_cast<ptrdiff_t>(bytes)}));
    }

    // tag, width, height, frames, bytes of the trees
    for (const size_t field : {0u, 4u, 8u, 12u, 52u, 68u}) {
        Bytes bad = good;
        for (size_t i = 0; i < 4; ++i) {
            bad[field + i] = 0xFF;
        }
        CHECK(!is_read(bad));
    }

    // A sound packet that is longer than its frame is a read error: the picture stays from then on.
    std::vector<Frame> frames = three_frames();
    frames[1] = {4, joined({{255, 0, 0, 0}, pictures(1, 1)})};

    auto file = bink2::SmackerFile::parse(smacker(frames));
    CHECK(file.has_value());
    CHECK(shows(file->read_frame(0), kRed, kGreen));
    CHECK(shows(file->read_frame(2), kRed, kGreen));
}

BINK2_TEST(smacker_in_a_program) {
    CHECK(bink2::movie_in_program(program(2, "Player :1024")) == 1024u);
    // the first number after a colon
    CHECK(bink2::movie_in_program(program(1, "a: b :17 :18")) == 17u);
    // not a block where RAD looks
    CHECK(!bink2::movie_in_program(program(3, ":1024")));
    CHECK(!bink2::movie_in_program(program(2, "Player: 1024")));
    CHECK(!bink2::movie_in_program(Bytes{}));
    CHECK(!bink2::movie_in_program(Bytes(100, 0xFF)));

    const bink2_test::TestFiles files;
    const Bytes movie = smacker(three_frames());
    const auto check_clip = [&](const std::string& path) {
        const auto clip = bink2::open_clip(path);
        CHECK(clip.has_value());
        CHECK_EQ((*clip)->info().width, 8u);
        CHECK_EQ((*clip)->info().frame_count, 3u);

        const auto picture = (*clip)->read(2);
        CHECK(picture.has_value());
        CHECK(!(*clip)->sound(0));
    };

    check_clip(files.write("a.smk", movie));
    check_clip(files.write("b.exe", joined({program(2, ":1024"), movie})));
    check_clip(files.write("c.scr", joined({program(1, "x :1024"), movie})));
    CHECK(
        !bink2::open_clip(files.write("d.exe", joined({program(2, ":1023"), movie}))).has_value());
    CHECK(!bink2::open_clip(files.write("e.exe", program(2, "nothing"))).has_value());
}
