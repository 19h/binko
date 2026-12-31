// QuickTime files as input of the encoder. tests/encoder/oracle/rad_fuzz.py compares the
// files that RAD and we make from random ones, and native/check_corpus.cpp checks the
// decoder for ProRes.
#include "formats/mov/codecs.hpp"
#include "support/test_files.hpp"
#include "support/test_harness.hpp"
#include "bink2/encoder/clip_source.hpp"
#include "bink2/formats/mov_reader.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <string>
#include <vector>

namespace {

using bink2_test::Bytes;

void put(Bytes& out, const Bytes& bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

Bytes joined(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes& p : parts) {
        put(out, p);
    }

    return out;
}

Bytes be(std::initializer_list<uint32_t> values, int bytes = 4) {
    Bytes out;
    for (const uint32_t v : values) {
        for (int i = bytes - 1; i >= 0; --i) {
            out.push_back(static_cast<uint8_t>(v >> (8 * i)));
        }
    }

    return out;
}

Bytes atom(const std::string& name, const Bytes& data) {
    Bytes out = be({static_cast<uint32_t>(8 + data.size())});

    out.insert(out.end(), name.begin(), name.end());
    put(out, data);

    return out;
}

// One with a version and flags.
Bytes full_atom(const std::string& name, const Bytes& data) {
    return atom(name, joined({be({0}), data}));
}

struct Track {
    std::string kind;
    std::string codec;
    Bytes description;  // behind the name of the codec
    uint32_t width{0};
    uint32_t height{0};
    uint32_t timescale{10};
    uint32_t duration{1};
    uint32_t uniform{0};         // size of all samples, or 0
    std::vector<Bytes> samples;  // each one a chunk
    uint32_t per_chunk{1};
    std::vector<uint32_t> keys{};
    std::optional<uint32_t> chunk_count{};  // instead of the right one
    bool has_chunk_sizes{true};
};

Bytes picture_description(uint32_t depth) {
    return joined({Bytes(8 + 34 + 32), be({depth, 0xFFFF}, 2)});  // the size in it doesn't count
}

Bytes sound_description(uint32_t channels, uint32_t bits, uint32_t rate) {
    return joined({Bytes(8), Bytes(8), be({channels, bits, 0, 0}, 2), be({rate << 16})});
}

Track pictures(
    const std::string& codec,
    uint32_t depth,
    uint32_t width,
    uint32_t height,
    std::vector<Bytes> frames) {
    return {
        .kind = "vide",
        .codec = codec,
        .description = picture_description(depth),
        .width = width,
        .height = height,
        .samples = std::move(frames)};
}

Track sound(
    const std::string& codec,
    uint32_t channels,
    uint32_t bits,
    uint32_t rate,
    Bytes data,
    uint32_t samples) {
    return {
        .kind = "soun",
        .codec = codec,
        .description = sound_description(channels, bits, rate),
        .timescale = rate,
        .uniform = 1,
        .samples = {std::move(data)},
        .per_chunk = samples};
}

Bytes mov(const std::vector<Track>& tracks) {
    Bytes media;
    Bytes movie = full_atom("mvhd", joined({Bytes(8), be({600}), Bytes(84)}));

    for (const Track& t : tracks) {
        const auto count = static_cast<uint32_t>(t.samples.size());
        Bytes offsets;
        Bytes sizes;

        for (const Bytes& s : t.samples) {
            put(offsets, be({static_cast<uint32_t>(8 + media.size())}));
            put(sizes, be({static_cast<uint32_t>(s.size())}));
            put(media, s);
        }

        const Bytes descriptions =
            t.codec.empty() ? be({0}) : joined({be({1}), atom(t.codec, t.description)});
        Bytes tables = joined(
            {full_atom("stsd", descriptions),
             full_atom("stts", be({1, count * t.per_chunk, t.duration})),
             full_atom("stsc", t.has_chunk_sizes ? be({1, 1, t.per_chunk, 1}) : be({0})),
             full_atom(
                 "stsz",
                 joined({be({t.uniform, count * t.per_chunk}), t.uniform == 0 ? sizes : Bytes{}})),
             full_atom("stco", joined({be({t.chunk_count.value_or(count)}), offsets}))});

        if (!t.keys.empty()) {
            Bytes keys = be({static_cast<uint32_t>(t.keys.size())});
            for (const uint32_t k : t.keys) {
                put(keys, be({k}));
            }

            put(tables, full_atom("stss", keys));
        }

        const Bytes handler =
            joined({{'m', 'h', 'l', 'r'}, Bytes(t.kind.begin(), t.kind.end()), Bytes(12)});
        put(movie,
            atom(
                "trak",
                joined(
                    {full_atom("tkhd", joined({Bytes(72), be({t.width << 16, t.height << 16})})),
                     atom(
                         "mdia",
                         joined(
                             {full_atom("mdhd", joined({Bytes(8), be({t.timescale}), Bytes(8)})),
                              full_atom("hdlr", handler),
                              atom("minf", atom("stbl", tables))}))})));
    }

    return joined({atom("mdat", media), atom("moov", movie)});
}

using Colour = std::array<uint8_t, 3>;  // R, G, B
constexpr Colour kRed{255, 0, 0};
constexpr Colour kGreen{0, 255, 0};
constexpr Colour kBlue{0, 0, 255};
constexpr Colour kBlack{0, 0, 0};

Bytes rgb(std::initializer_list<Colour> pixels) {
    Bytes out;
    for (const Colour& p : pixels) {
        out.insert(out.end(), p.begin(), p.end());
    }

    return out;
}

bool shows(const bink2::Picture& picture, std::initializer_list<Colour> pixels) {
    if (picture.bgra.size() != 4 * pixels.size()) {
        return false;
    }

    size_t at = 0;
    for (const Colour& p : pixels) {
        for (size_t c = 0; c < 3; ++c) {
            if (picture.bgra[at + c] != p[2 - c]) {
                return false;
            }
        }
        at += 4;
    }

    return true;
}

Bytes animation(const Bytes& lines) {
    return joined({be({static_cast<uint32_t>(6 + lines.size())}), be({0}, 2), lines});
}

}  // namespace

BINK2_TEST(mov_pictures) {
    const bink2_test::TestFiles files;
    const Bytes first = rgb({kRed, kGreen});
    const Bytes second = rgb({kBlue, kRed});

    auto file = bink2::MovFile::open(
        files.write("a.mov", mov({pictures("raw ", 24, 2, 1, {first, second, first})})));
    CHECK(file.has_value());
    CHECK_EQ(file->width(), 2u);
    CHECK_EQ(file->height(), 1u);
    CHECK_EQ(file->frame_count(), 3u);
    CHECK_EQ(file->fps_num(), 10u);
    CHECK_EQ(file->fps_den(), 1u);
    CHECK(!file->has_alpha());
    CHECK(!file->is_float());

    CHECK(shows(file->read_next(), {kRed, kGreen}));
    CHECK(shows(file->read_next(), {kBlue, kRed}));
    file->go_to(2);
    CHECK(shows(file->read_next(), {kRed, kGreen}));
    CHECK(!file->sound());

    // An unknown codec only matters if the pictures are needed.
    const std::string other = files.write("b.mov", mov({pictures("avc1", 24, 2, 1, {first})}));
    CHECK(!bink2::MovFile::open(other).has_value());
    CHECK(bink2::MovFile::open(other, false).has_value());
}

BINK2_TEST(mov_unreadable_frames) {
    const bink2_test::TestFiles files;
    // The second frame is too short. The picture stays, and the same frame is tried again.
    Bytes good = rgb({kRed, kGreen});
    auto file = bink2::MovFile::open(files.write(
        "a.mov",
        mov({pictures("raw ", 24, 2, 1, {good, {1, 2}, rgb({kBlue, kBlue})})})));
    CHECK(file.has_value());
    CHECK(shows(file->read_next(), {kRed, kGreen}));
    CHECK(shows(file->read_next(), {kRed, kGreen}));
    CHECK(shows(file->read_next(), {kRed, kGreen}));
    file->go_to(2);
    CHECK(shows(file->read_next(), {kBlue, kBlue}));

    // RAD counts the chunks with a sign, and opens files without any.
    Track track = pictures("raw ", 24, 2, 1, {good});
    track.chunk_count = 0x80000001;
    auto empty = bink2::MovFile::open(files.write("b.mov", mov({track})));
    CHECK(empty.has_value());
    CHECK_EQ(empty->frame_count(), 1u);
    CHECK(shows(empty->read_next(), {kBlack, kBlack}));

    CHECK(!bink2::MovFile::open(files.path("")).has_value());  // a directory
    CHECK(!bink2::MovFile::open(files.path("missing.mov")).has_value());

    const Bytes whole = mov({pictures("raw ", 24, 2, 1, {good})});
    for (size_t size = 0; size + 24 < whole.size(); size += 7) {
        CHECK(!bink2::MovFile::open(
                   files.write(
                       "c.mov",
                       Bytes(whole.begin(), whole.begin() + static_cast<ptrdiff_t>(size))))
                   .has_value());
    }
}

BINK2_TEST(mov_animation) {
    const bink2_test::TestFiles files;
    // Three red pixels, then one that skips the first and changes the other two.
    const Bytes key = animation({1, 0xFD, 255, 0, 0, 0xFF});
    const Bytes change = animation({2, 2, 0, 255, 0, 0, 0, 255, 0xFF});

    Track track = pictures("rle ", 24, 3, 1, {key, change, key, change});
    track.keys = {1, 3};

    auto file = bink2::MovFile::open(files.write("a.mov", mov({track})));
    CHECK(file.has_value());
    CHECK(shows(file->read_next(), {kRed, kRed, kRed}));
    CHECK(shows(file->read_next(), {kRed, kGreen, kBlue}));
    file->go_to(3);
    CHECK(shows(file->read_next(), {kRed, kGreen, kBlue}));  // goes back to the key frame
}

BINK2_TEST(mov_sound) {
    const bink2_test::TestFiles files;
    const Track video = pictures("raw ", 24, 2, 1, {rgb({kRed, kGreen}), rgb({kRed, kGreen})});
    const auto read = [&](const Track& track) {
        const auto file = bink2::MovFile::open(files.write("a.mov", mov({track, video})));
        return file ? file->sound() : std::nullopt;
    };

    const Bytes data{1, 2, 3, 4, 5, 6, 7, 8};

    const auto little = read(sound("sowt", 2, 16, 20, data, 2));
    CHECK(little.has_value());
    CHECK_EQ(little->rate, 20u);
    CHECK_EQ(little->channels, 2u);
    CHECK_EQ(little->bits, 16u);
    CHECK(little->data == data);
    CHECK_EQ(little->total_bytes, uint64_t{4 * 4});  // as long as the pictures: 0.2 s

    const auto big = read(sound("twos", 1, 16, 20, data, 4));
    CHECK(big.has_value());
    CHECK(big->data == Bytes({2, 1, 4, 3, 6, 5, 8, 7}));

    // The size comes from the tag, but the number of bits decides how it is read.
    const auto odd = read(sound("fl64", 1, 32, 20, data, 1));
    CHECK(odd.has_value());
    CHECK(odd->is_float);
    CHECK_EQ(odd->bits, 32u);
    CHECK(odd->data == Bytes({4, 3, 2, 1, 8, 7, 6, 5}));

    // Smallest steps up from 128.
    Bytes packet(34, 0);
    packet[1] = 0x80;
    packet[2] = 0x17;

    Track packed = sound("ima4", 1, 16, 640, packet, 1);
    packed.uniform = 34;

    const auto ima = read(packed);
    CHECK(ima.has_value());
    CHECK_EQ(ima->bits, 16u);
    CHECK_EQ(ima->data.size(), size_t{128});

    const auto sample = [&](size_t i) {
        return static_cast<int16_t>(ima->data[2 * i] | ima->data[2 * i + 1] << 8);
    };
    CHECK_EQ(sample(0), 128 + 11);          // step 7: 7/8 + 7 + 3 + 1
    CHECK_EQ(sample(1), 128 + 11 + 2 + 4);  // step 16

    CHECK(!read(sound("mp4a", 2, 16, 20, data, 2)));
    CHECK(!bink2::MovFile::open(files.path("a.mov")).has_value());

    Track unknown = sound("sowt", 2, 16, 20, data, 2);
    unknown.codec.clear();
    CHECK(!read(unknown));
    CHECK(bink2::MovFile::open(files.path("a.mov")).has_value());
}

BINK2_TEST(mov_without_a_size) {
    // RAD shows the clip it makes for sound without pictures.
    const bink2_test::TestFiles files;
    const Bytes frame = rgb({kRed, kGreen});
    const Track music = sound("sowt", 1, 16, 1000, Bytes(400), 200);

    const auto clip = bink2::open_clip(
        files.write("a.mov", mov({pictures("raw ", 24, 0, 0, {frame, frame}), music})));
    CHECK(clip.has_value());
    CHECK_EQ((*clip)->info().width, 4u);
    CHECK_EQ((*clip)->info().height, 4u);
    CHECK_EQ((*clip)->info().fps_num, 15u);
    CHECK_EQ((*clip)->info().frame_count, 4u);  // 0.2 s
    CHECK((*clip)->sound(0).has_value());

    Track nameless = pictures("raw ", 24, 2, 1, {frame, frame});
    nameless.codec.clear();
    for (const Track& unreadable :
         {nameless,
          pictures("raw ", 8, 2, 1, {frame, frame}),
          pictures("rle ", 48, 2, 1, {frame, frame}),
          pictures("a\1cn", 24, 2, 1, {frame, frame})}) {
        const auto same = bink2::open_clip(files.write("c.mov", mov({unreadable, music})));
        CHECK(same.has_value());
        CHECK_EQ((*same)->info().frame_count, 4u);
    }

    CHECK(!bink2::open_clip(files.write("b.mov", mov({pictures("raw ", 24, 0, 0, {frame})})))
               .has_value());

    // Windows might know this one, so it is no clip without pictures.
    CHECK(!bink2::open_clip(
               files.write("d.mov", mov({pictures("avc1", 24, 2, 1, {frame, frame}), music})))
               .has_value());
}

BINK2_TEST(mov_with_other_extensions) {
    const bink2_test::TestFiles files;
    const auto opens = [&](const std::string& name, const std::vector<Track>& tracks) {
        return bink2::open_clip(files.write(name, mov(tracks))).has_value();
    };

    const Track plain = pictures("raw ", 24, 2, 1, {rgb({kRed, kGreen})});
    const Track packed = pictures("2vuy", 24, 2, 1, {Bytes(4, 128)});
    const Track little = sound("sowt", 1, 16, 1000, Bytes(400), 200);
    const Track big = sound("twos", 1, 16, 1000, Bytes(400), 200);

    for (const std::string name : {"a.mov", "a.qt", "a.txt", "a.exe", "a.png"}) {
        CHECK(opens(name, {plain}));
        CHECK(opens(name, {packed, little}));
    }

    // RAD asks Windows first, which can play one of these and gets other pixels.
    for (const std::string name : {"a.mp4", "a.AVI", "a.m2ts"}) {
        CHECK(opens(name, {plain, little}));
        CHECK(!opens(name, {packed}));
        CHECK(!opens(name, {packed, little}));
        CHECK(opens(name, {packed, big}));
        CHECK(bink2::open_sound(files.write(name, mov({packed, little})), 0).has_value());
    }

    // Any atom can be the first one.
    const Bytes first = atom("udta", Bytes(4));
    CHECK(!bink2::open_clip(files.write("b.txt", first)).has_value());
    CHECK(bink2::open_clip(files.write("b.txt", joined({first, mov({plain})}))).has_value());

    // The error tells what is wrong with the movie, not that it is no picture.
    for (const std::string codec : {"png ", "jpeg", "yuv2"}) {
        const Bytes file = joined({first, mov({pictures(codec, 24, 2, 1, {Bytes(4)})})});
        CHECK(bink2::open_clip(files.write("c.mov", file)).has_value());
        const auto refused = bink2::open_clip(files.write("c.mp4", file));
        CHECK(!refused.has_value());
        if (!refused) {
            CHECK(refused.error().message.find("Windows") != std::string::npos);
        }
    }
}

BINK2_TEST(mov_unreadable_sound) {
    const bink2_test::TestFiles files;
    const Track picture = pictures("raw ", 24, 2, 1, {rgb({kRed, kGreen})});
    const auto open = [&](const Track& music) {
        return bink2::MovFile::open(files.write("a.mov", mov({picture, music})));
    };

    CHECK(open(sound("sowt", 1, 16, 1000, Bytes(400), 200))->sound().has_value());
    CHECK(!open(sound("s\1wt", 1, 16, 1000, Bytes(400), 200))->sound().has_value());
    CHECK(!open(sound("mp4a", 1, 16, 1000, Bytes(400), 200)).has_value());

    Track endless = sound("sowt", 1, 16, 1000, Bytes(400), 200);
    endless.has_chunk_sizes = false;
    CHECK(!open(endless).has_value());
    endless.chunk_count = 0;
    CHECK(open(endless).has_value());
}

BINK2_TEST(mov_light) {
    using bink2::mov::Light;
    const std::array<uint16_t, 8> argb{65535, 0, 65535, 32768, 0, 65535, 65535, 65535};
    std::array<float, 8> rgba{};

    bink2::mov::make_linear(argb, {Light::Curve::kPq, 9}, rgba);
    CHECK_EQ(rgba[0], 0.0f);
    CHECK(rgba[1] > 124.0f && rgba[1] < 125.0f);  // almost 10000 nits, and 80 count as 1
    CHECK(rgba[2] > 1.1f && rgba[2] < 1.2f);
    CHECK_EQ(rgba[3], 1.0f);
    CHECK_EQ(rgba[7], 0.0f);

    bink2::mov::make_linear(argb, {Light::Curve::kSrgb, 1}, rgba);
    CHECK_EQ(rgba[0], 0.0f);
    CHECK(std::abs(rgba[1] - 1.0f) < 0.0001f);
    CHECK(rgba[2] > 0.21f && rgba[2] < 0.22f);
}

BINK2_TEST(mov_prores) {
    const auto frame = [](uint32_t width, uint8_t alpha, const Bytes& luma) {
        Bytes slice = be({static_cast<uint32_t>(luma.size()), 0}, 2);
        const Bytes header = joined(
            {be({20, 0}, 2),
             {'t', 'e', 's', 't'},
             be({width, 16}, 2),
             {0xC0, 0, 1, 1, 1, alpha, 0, 0}});

        slice = joined(
            {{static_cast<uint8_t>(alpha != 0 ? 64 : 48), 1},
             slice,
             alpha != 0 ? be({0}, 2) : Bytes{},
             luma});

        const auto size = static_cast<uint32_t>(slice.size());
        const Bytes picture =
            joined({{64}, be({8 + 2 + size}), be({1}, 2), {0}, be({size}, 2), slice});
        Bytes out = joined({{'i', 'c', 'p', 'f'}, header, picture});

        return joined({be({static_cast<uint32_t>(4 + out.size())}), out});
    };
    const auto decode = [](const Bytes& data, uint32_t width, std::vector<uint16_t>& argb) {
        argb.assign(size_t{4} * width * 16, 7);
        return bink2::mov::decode_prores_frame(data, width, 16, argb);
    };

    std::vector<uint16_t> grey;
    std::vector<uint16_t> brighter;

    CHECK(decode(frame(16, 0, {0}), 16, grey));
    CHECK_EQ(grey[0], 65535);
    CHECK(grey[1] > 30000 && grey[1] < 35000);
    CHECK_EQ(grey[1], grey[2]);
    CHECK_EQ(grey[1], grey[3]);
    for (size_t i = 0; i < grey.size(); ++i) {
        CHECK_EQ(grey[i], grey[i & 3]);
    }

    CHECK(
        decode(frame(16, 0, {0x08, 0x00}), 16, brighter));  // a positive value for the first block
    CHECK(brighter[1] > grey[1]);
    CHECK_EQ(brighter[4 * 8 + 1], brighter[4 * 9 + 1]);

    CHECK(decode(frame(16, 0, {}), 16, grey));  // a slice without data is left out
    CHECK_EQ(grey[0], 7);

    CHECK(
        !decode(frame(17, 0, {0}), 17, grey));  // needs 32 pixels, and the picture has space for 18
    CHECK(decode(frame(17, 0, {0}), 32, grey));

    const Bytes good = frame(16, 2, {0});
    for (size_t size = 0; size < 60; ++size) {
        CHECK(!decode(
            Bytes(
                good.begin(),
                good.begin() + static_cast<ptrdiff_t>(std::min(size, good.size() - 1))),
            16,
            grey));
    }

    using bink2::mov::has_prores_alpha;
    CHECK(has_prores_alpha(std::span(good).first(bink2::mov::kProresStartBytes)));
    CHECK(!has_prores_alpha(std::span(good).first(25)));
    CHECK(!has_prores_alpha(frame(16, 0, {})));
    CHECK(bink2::mov::is_prores(bink2::mov::fourcc("ap4h")));
    CHECK(!bink2::mov::is_prores(bink2::mov::fourcc("avc1")));
}
