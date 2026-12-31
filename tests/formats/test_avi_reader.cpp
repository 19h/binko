#include "support/test_files.hpp"
#include "support/test_harness.hpp"
#include "bink2/audio/audio_encoder.hpp"
#include "bink2/formats/avi_reader.hpp"
#include "bink2/encoder/clip_source.hpp"
#include "bink2/video/input_normalize.hpp"

#include <algorithm>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;

void put(Bytes& out, const char* tag) {
    out.insert(out.end(), tag, tag + 4);
}

void put(Bytes& out, uint32_t v, size_t bytes = 4) {
    for (size_t i = 0; i < bytes; ++i) {
        out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
}

Bytes chunk(const char* tag, const Bytes& body) {
    Bytes out;

    put(out, tag);
    put(out, static_cast<uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    if (body.size() % 2 != 0) {
        out.push_back(0);
    }

    return out;
}

Bytes list(const char* tag, const char* kind, std::initializer_list<Bytes> parts) {
    Bytes body;

    put(body, kind);
    for (const Bytes& p : parts) {
        body.insert(body.end(), p.begin(), p.end());
    }

    return chunk(tag, body);
}

Bytes stream_header(
    const char* type,
    uint32_t scale,
    uint32_t rate,
    uint32_t sample_size = 0,
    const char* handler = nullptr) {
    Bytes b;

    put(b, type);
    if (handler != nullptr) {
        put(b, handler);
    }
    b.resize(20, 0);
    put(b, scale);
    put(b, rate);
    b.resize(44, 0);  // no length: it must not matter
    put(b, sample_size);
    b.resize(56, 0);

    return chunk("strh", b);
}

Bytes file_header(uint32_t microseconds = 0, bool has_index = false) {
    Bytes b;

    put(b, microseconds);
    b.resize(12, 0);
    put(b, has_index ? 0x10u : 0u);
    b.resize(56, 0);

    return chunk("avih", b);
}

Bytes joined(std::initializer_list<Bytes> parts) {
    Bytes all;

    for (const Bytes& p : parts) {
        all.insert(all.end(), p.begin(), p.end());
    }

    return all;
}

// The BITMAPINFO of a stream. RGB formats have no code and rows from the bottom,
// unless the height is negative.
Bytes picture_format(
    const char* code,
    uint32_t bits,
    uint32_t w,
    int32_t h,
    const Bytes& palette = {}) {
    Bytes b;

    put(b, 40);
    put(b, w);
    put(b, static_cast<uint32_t>(h));
    put(b, 1 | (bits << 16));
    if (code != nullptr) {
        put(b, code);
    }
    b.resize(40, 0);
    b.insert(b.end(), palette.begin(), palette.end());

    return b;
}

Bytes make_avi(
    const Bytes& format,
    const std::vector<Bytes>& pictures,
    uint32_t fps_num,
    uint32_t fps_den,
    uint32_t rate = 0,
    uint32_t channels = 0,
    uint32_t samples = 0) {
    Bytes audio;

    put(audio, 1, 2);
    put(audio, channels, 2);
    put(audio, rate);
    put(audio, rate * channels * 2);
    put(audio, channels * 2, 2);
    put(audio, 16, 2);

    Bytes movie;

    for (const Bytes& picture : pictures) {
        const Bytes c = chunk("00dc", picture);
        movie.insert(movie.end(), c.begin(), c.end());
    }

    Bytes streams =
        list("LIST", "strl", {stream_header("vids", fps_den, fps_num), chunk("strf", format)});
    if (samples != 0) {
        const Bytes c = chunk("01wb", Bytes(size_t{samples} * channels * 2, 1));
        movie.insert(movie.end(), c.begin(), c.end());

        const Bytes s =
            list("LIST", "strl", {stream_header("auds", 1, rate), chunk("strf", audio)});
        streams.insert(streams.end(), s.begin(), s.end());
    }

    return list(
        "RIFF",
        "AVI ",
        {list("LIST", "hdrl", {file_header(), streams}), list("LIST", "movi", {movie})});
}

// Planar pictures of the given size whose bytes count up from the picture number.
Bytes make_avi(
    const char* codec,
    uint32_t w,
    uint32_t h,
    uint32_t fps_num,
    uint32_t fps_den,
    uint32_t pictures,
    uint32_t rate,
    uint32_t channels,
    uint32_t samples) {
    const uint32_t ch = (h + 1) / 2;
    const size_t size = ((w + 3) & ~3u) * 2 * ch + 2 * (((w + 1) / 2 + 3) & ~3u) * ch;
    std::vector<Bytes> made(pictures, Bytes(size));

    for (uint32_t i = 0; i < pictures; ++i) {
        for (size_t k = 0; k < size; ++k) {
            made[i][k] = static_cast<uint8_t>(i + k);
        }
    }

    return make_avi(
        picture_format(codec, 12, w, static_cast<int32_t>(h)),
        made,
        fps_num,
        fps_den,
        rate,
        channels,
        samples);
}

}  // namespace

// Lengths of files RAD made from such clips.
BINK2_TEST(avi_reader_clip_length_matches_rad) {
    struct Case {
        uint32_t rate;
        uint32_t channels;
        uint32_t pictures;
        uint32_t fps_num;
        uint32_t fps_den;
        uint32_t samples;
        uint32_t frames;
        uint32_t sound_bytes;
    };

    static const Case kCases[] = {
        {8000, 1, 1, 12, 1, 6956, 10, 13336},
        {11025, 2, 12, 12, 1, 14012, 15, 55128},
        {11025, 2, 3, 15, 1, 916, 3, 8820},
        {16000, 1, 5, 15, 1, 2374, 4, 8536},
        {11025, 2, 3, 15, 1, 4774, 6, 17640},
        {48000, 1, 3, 15, 1, 66511, 20, 128000},
        {16000, 2, 3, 24, 1, 3869, 5, 13336},
        {44100, 1, 12, 24, 1, 50927, 27, 99228},
        {11025, 1, 1, 25, 1, 4958, 11, 9704},
        {22050, 2, 1, 25, 1, 29438, 33, 116424},
        {32000, 2, 1, 30, 1, 3053, 2, 8536},
        {48000, 1, 1, 30, 1, 48811, 30, 96000},
        {32000, 1, 8, 60, 1, 36718, 68, 72536},
        {44100, 2, 12, 60, 1, 62734, 85, 249900},
        {11025, 1, 1, 24000, 1001, 13703, 29, 26672},
        {32000, 2, 3, 24000, 1001, 58134, 43, 229564},
        {32000, 2, 2, 30000, 1001, 9961, 9, 38440},
        {32000, 1, 5, 30000, 1001, 52406, 49, 104640},
        {11025, 1, 1, 60000, 1001, 19305, 104, 38260},
        {48000, 2, 5, 60000, 1001, 47394, 59, 188988},
    };

    for (const Case& c : kCases) {
        const auto avi = bink2::AviFile::parse(make_avi(
            "I420",
            16,
            16,
            c.fps_num,
            c.fps_den,
            c.pictures,
            c.rate,
            c.channels,
            c.samples));
        CHECK(avi.has_value());
        CHECK_EQ(avi->frame_count(), c.frames);

        bink2::BinkAudioEncoderOptions o;
        o.sample_rate = c.rate;
        o.channels = c.channels;

        const auto encoder = bink2::BinkAudioEncoder::create(o);
        CHECK(encoder.has_value());
        CHECK_EQ(encoder->stream_bytes(c.fps_num, c.fps_den, c.frames), uint64_t{c.sound_bytes});
    }

    // One picture at 15 or 30 frames per second is not a whole frame long.
    CHECK_EQ(
        bink2::AviFile::parse(make_avi("I420", 16, 16, 15, 1, 1, 8000, 1, 0))->frame_count(),
        0u);
    CHECK_EQ(
        bink2::AviFile::parse(make_avi("I420", 16, 16, 30, 1, 1, 8000, 1, 0))->frame_count(),
        0u);
    CHECK_EQ(
        bink2::AviFile::parse(make_avi("I420", 16, 16, 25, 1, 1, 8000, 1, 0))->frame_count(),
        1u);
}

BINK2_TEST(avi_reader_planes) {
    const auto avi = bink2::AviFile::parse(make_avi("I420", 6, 3, 50, 2, 2, 100, 1, 40));
    CHECK(avi.has_value());
    CHECK_EQ(avi->fps_num(), 25u);
    CHECK_EQ(avi->fps_den(), 1u);

    // Rows are padded to 8 and 4 bytes in the file, and there is a fourth row of luma.
    const Bytes luma = {1, 2, 3, 4, 5, 6, 9, 10, 11, 12, 13, 14, 17, 18, 19, 20, 21, 22};
    const Bytes first = {33, 34, 35, 37, 38, 39};
    const Bytes second = {41, 42, 43, 45, 46, 47};
    const auto pixels = [&](const Bytes& cb, const Bytes& cr) {
        Bytes bgra(6 * 3 * 4);

        bink2::convert_i420_to_bgra_rad(
            luma.data(),
            cb.data(),
            cr.data(),
            6,
            3,
            6,
            3,
            bgra.data(),
            24);

        return bgra;
    };

    CHECK(avi->read_picture(1) == pixels(first, second));
    // The sound is longer.
    CHECK_EQ(avi->frame_count(), 10u);
    CHECK_EQ(avi->picture_count(), 2u);

    const auto swapped = bink2::AviFile::parse(make_avi("YV12", 6, 3, 25, 1, 2, 0, 0, 0));
    CHECK(swapped.has_value());
    CHECK(!swapped->sound().has_value());
    CHECK(swapped->read_picture(1) == pixels(second, first));
}

BINK2_TEST(avi_clip_cannot_start_after_its_last_picture) {
    // 2 pictures and 5 frames of sound, as RAD sees such files with /Include.
    const bink2_test::TestFiles files;
    const std::string input =
        files.write("v.avi", make_avi("I420", 16, 16, 25, 1, 2, 8000, 1, 1600));

    CHECK(!(*bink2::open_clip(input))->read(2).has_value());

    const auto clip = bink2::open_clip(input);
    CHECK_EQ((*clip)->info().frame_count, 5u);
    CHECK((*clip)->read(1).has_value());
    CHECK((*clip)->read(4)->bgra == (*clip)->read(1)->bgra);
}

BINK2_TEST(avi_clip_repeats_the_last_picture_it_has_read) {
    const bink2_test::TestFiles files;
    const std::string input =
        files.write("v.avi", make_avi("I420", 16, 16, 25, 1, 2, 8000, 1, 1600));

    const auto clip = bink2::open_clip(input);
    const auto first = (*clip)->read(0);

    CHECK((*clip)->read(3)->bgra == first->bgra);  // without the second picture in between
    CHECK((*clip)->read(1)->bgra != first->bgra);
}

BINK2_TEST(avi_reader_rgb) {
    // Two rows of 3 pixels, padded to 12 bytes.
    const Bytes rows = {1,  2,  3,  4,  5,  6,  7,  8,  9,  0, 0, 0,
                        11, 12, 13, 14, 15, 16, 17, 18, 19, 0, 0, 0};
    const Bytes top_down = {1,  2,  3,  255, 4,  5,  6,  255, 7,  8,  9,  255,
                            11, 12, 13, 255, 14, 15, 16, 255, 17, 18, 19, 255};
    Bytes bottom_up(top_down.begin() + 12, top_down.end());
    bottom_up.insert(bottom_up.end(), top_down.begin(), top_down.begin() + 12);

    const auto first = [&](const char* code, uint32_t bits, int32_t h) {
        const auto avi =
            bink2::AviFile::parse(make_avi(picture_format(code, bits, 3, h), {rows}, 25, 1));
        return avi ? avi->read_picture(0) : Bytes{};
    };

    CHECK(first(nullptr, 24, -2) == top_down);
    CHECK(first(nullptr, 24, 2) == bottom_up);
    CHECK(first("DIB ", 24, 2) == bottom_up);
    CHECK(first("RGB ", 24, 2) == bottom_up);
    CHECK(first("RAW ", 24, 2) == bottom_up);
    // With 32 bits, the fourth byte is the alpha.
    CHECK(first(nullptr, 32, -2) == rows);
    CHECK(!bink2::AviFile::parse(make_avi(picture_format(nullptr, 16, 6, 2), {rows}, 25, 1))
               .has_value());
}

// Pixels that RAD gets from such files.
BINK2_TEST(avi_reader_packed_and_palette_formats_match_rad) {
    const auto blue_green_red = [](const char* code,
                                   uint32_t bits,
                                   uint32_t w,
                                   int32_t h,
                                   const Bytes& picture,
                                   const Bytes& palette) {
        const auto avi = bink2::AviFile::parse(
            make_avi(picture_format(code, bits, w, h, palette), {picture}, 25, 1));
        Bytes out;

        if (!avi) {
            return out;
        }

        const Bytes bgra = avi->read_picture(0);

        for (size_t i = 0; i < bgra.size(); ++i) {
            if (i % 4 != 3) {
                out.push_back(bgra[i]);
            } else if (bgra[i] != 255) {
                out.clear();
            }
        }

        return out;
    };

    Bytes packed;

    for (int i = 0; i < 24; ++i) {
        packed.push_back(static_cast<uint8_t>(i * 37 + 11));
    }

    const Bytes yuy2 = {0,   26,  0,  0,   120, 26, 226, 221, 26,  255, 255, 128, 14, 44,  35,
                        255, 226, 92, 162, 0,   0,  139, 43,  144, 118, 142, 246, 95, 255, 247};
    const Bytes uyvy = {0,   114, 0,  0,   156, 113, 196, 152, 255, 3,   0,   120, 0,   81, 120,
                        255, 255, 77, 131, 83,  0,   109, 131, 128, 214, 205, 230, 151, 7,  0};

    CHECK(blue_green_red("YUY2", 16, 5, 2, packed, {}) == yuy2);
    CHECK(blue_green_red("UYVY", 16, 5, 2, packed, {}) == uyvy);

    Bytes indexes;
    Bytes palette;

    for (int i = 0; i < 12; ++i) {
        indexes.push_back(static_cast<uint8_t>(i * 41 + 3));
    }

    for (int i = 0; i < 1024; ++i) {
        palette.push_back(static_cast<uint8_t>(i * 29 + i / 4 * 7));
    }

    const Bytes through_nv12 = {63, 27,  57,  228, 209, 237, 123, 134, 162, 100, 81,  109, 47, 39,
                                53, 187, 200, 182, 125, 136, 164, 61,  74,  56,  184, 206, 93};

    CHECK(blue_green_red(nullptr, 8, 3, 3, indexes, palette) == through_nv12);
}

namespace {

struct TallPicture {
    const char* code;
    uint32_t bits;
    uint32_t height;
    uint64_t hash;  // of the BGRA pixels
};

constexpr uint32_t kTallWidth = 5;

Bytes make_tall_avi(const TallPicture& p) {
    Bytes picture;
    Bytes palette;
    const size_t size = size_t{p.height} * (p.code != nullptr ? 12 : 8);  // rows are padded

    for (size_t i = 0; i < size; ++i) {
        picture.push_back(static_cast<uint8_t>((i * i + 31 * i) >> 3));
    }

    if (p.code == nullptr) {
        for (int i = 0; i < 1024; ++i) {
            palette.push_back(static_cast<uint8_t>(i * 29 + i / 4 * 7));
        }
    }

    return make_avi(
        picture_format(p.code, p.bits, kTallWidth, static_cast<int32_t>(p.height), palette),
        {picture},
        25,
        1);
}

// The colours change above 576 lines. Pictures with a palette of more than 200
// lines go through NV12 in slices, here of 134, 192 and 193 lines. RAD's files made
// from these pictures are the same as ours.
constexpr TallPicture kTallPictures[] = {
    {"I420", 12, 576, 0x09cd21c391a97f14},
    {"I420", 12, 578, 0x0e2a3ea5f1da0bc7},
    {"YUY2", 16, 576, 0x3e6e47284fa23a97},
    {"YUY2", 16, 578, 0x81547b527c98995b},
    {"UYVY", 16, 578, 0x9304b498b8010ba6},
    {nullptr, 8, 200, 0x127d50cd25bb210a},
    {nullptr, 8, 402, 0xb839b126f09272b9},
    {nullptr, 8, 576, 0x9b24fb65ea7d3a57},
    {nullptr, 8, 578, 0x597f2d3666ee8347},
};

}  // namespace

BINK2_TEST(avi_reader_tall_pictures_match_rad) {
    for (const TallPicture& p : kTallPictures) {
        const auto avi = bink2::AviFile::parse(make_tall_avi(p));
        CHECK(avi.has_value());

        uint64_t hash = 0xcbf29ce484222325u;
        for (const uint8_t b : avi->read_picture(0)) {
            hash = (hash ^ b) * 0x100000001b3u;
        }

        CHECK_EQ(hash, p.hash);
    }
}

BINK2_TEST(avi_reader_sound_without_pictures) {
    Bytes format;
    Bytes samples;

    for (const uint32_t v : {1u, 2u}) {
        put(format, v, 2);  // PCM, stereo
    }
    put(format, 8000);
    put(format, 32000);
    for (const uint32_t v : {4u, 16u}) {
        put(format, v, 2);
    }

    for (int i = 0; i < 400; ++i) {
        samples.push_back(static_cast<uint8_t>(i));
    }

    const Bytes streams =
        list("LIST", "strl", {stream_header("auds", 1, 8000), chunk("strf", format)});
    const Bytes file = list(
        "RIFF",
        "AVI ",
        {list("LIST", "hdrl", {file_header(), streams}),
         list("LIST", "movi", {chunk("00wb", samples)})});

    for (const bool needs_pictures : {false, true}) {
        const auto avi = bink2::AviFile::parse(file, needs_pictures);
        CHECK(avi.has_value());
        CHECK(!avi->has_pictures());
        CHECK_EQ(avi->frame_count(), 0u);
        CHECK(avi->sound().has_value());
    }

    // Like RAD, open_clip() makes small black pictures for it.
    const bink2_test::TestFiles files;
    const auto clip = bink2::open_clip(files.write("v.avi", file));
    CHECK(clip.has_value());
    CHECK_EQ((*clip)->info().width, 4u);
    CHECK_EQ((*clip)->info().fps_num, 15u);

    // GStreamer doesn't know pictures in this format, but the decoder of others may matter.
    CHECK(!bink2::AviFile::parse(make_avi("NV12", 16, 16, 25, 1, 2, 8000, 1, 300))->has_pictures());
    CHECK(!bink2::AviFile::parse(make_avi("NV12", 16, 16, 25, 1, 2, 0, 0, 0)).has_value());
    CHECK(!bink2::AviFile::parse(make_avi("MJPG", 16, 16, 25, 1, 2, 8000, 1, 300), false)
               .has_value());
}

namespace {

// A clip of BGR pictures with one pixel of the given levels.
constexpr uint32_t kSide = 2;
constexpr uint32_t kPictureBytes = 16;

Bytes level(uint8_t v, size_t bytes = kPictureBytes) {
    return chunk("00dc", Bytes(bytes, v));
}

Bytes video_stream(const Bytes& header, const Bytes& format) {
    return list("LIST", "strl", {header, chunk("strf", format)});
}

Bytes video_stream() {
    return video_stream(
        stream_header("vids", 1, 25),
        picture_format(nullptr, 24, kSide, int32_t{kSide}));
}

Bytes sound_format(
    uint32_t tag,
    uint32_t channels,
    uint32_t rate,
    uint32_t byte_rate,
    uint32_t block,
    uint32_t bits,
    const Bytes& extra = {}) {
    Bytes b;

    put(b, tag, 2);
    put(b, channels, 2);
    put(b, rate);
    put(b, byte_rate);
    put(b, block, 2);
    put(b, bits, 2);
    put(b, static_cast<uint32_t>(extra.size()), 2);

    return joined({b, extra});
}

Bytes sound_stream(
    const Bytes& format,
    uint32_t scale = 1,
    uint32_t rate = 8000,
    uint32_t sample_size = 1) {
    return list(
        "LIST",
        "strl",
        {stream_header("auds", scale, rate, sample_size), chunk("strf", format)});
}

Bytes file_of(const Bytes& headers, const Bytes& movie, const Bytes& index = {}) {
    return list(
        "RIFF",
        "AVI ",
        {list("LIST", "hdrl", {headers}), list("LIST", "movi", {movie}), index});
}

// The first pixels of the pictures that are read, and -1 for unknown ones. Empty if the file is
// refused.
std::vector<int> levels(const Bytes& file, bool is_second_pass = false) {
    const auto avi = bink2::AviFile::parse(file);
    std::vector<int> v;

    for (size_t i = 0; avi && i < avi->picture_count(); ++i) {
        const auto shown = avi->shown_picture(i, is_second_pass);
        v.push_back(shown ? avi->read_picture(shown)[0] : -1);
    }

    return v;
}

using Levels = std::vector<int>;

}  // namespace

// All rules here are RAD's.
BINK2_TEST(avi_reader_finds_pictures_like_gstreamer) {
    const Bytes headers = joined({file_header(), video_stream()});
    const Bytes pictures = joined({level(1), level(2), level(3)});
    const Bytes file = file_of(headers, pictures);

    CHECK(levels(file) == Levels({1, 2, 3}));

    // The sizes of the outer lists don't matter, nor what is behind the pictures.
    Bytes odd = file;

    for (size_t i = 4; i < 8; ++i) {
        odd[i] = 0xFF;
    }

    CHECK(levels(odd) == Levels({1, 2, 3}));
    CHECK(levels(joined({file, pictures})) == Levels({1, 2, 3, 1, 2, 3}));

    odd = file;
    odd[3] = 'X';
    CHECK(levels(odd).empty());

    // The first chunk of the header has to be the right one, but junk may be in front of the lists.
    CHECK(levels(file_of(joined({video_stream(), file_header()}), pictures)).empty());

    const Bytes junk = chunk("JUNK", Bytes(5));
    const Bytes hdrl = list("LIST", "hdrl", {headers});
    const Bytes movi = list("LIST", "movi", {pictures});
    CHECK(levels(list("RIFF", "AVI ", {junk, hdrl, junk, movi})) == Levels({1, 2, 3}));
    CHECK(levels(list("RIFF", "AVI ", {chunk("abcd", Bytes(5)), hdrl, movi})).empty());
    CHECK(levels(list("RIFF", "AVI ", {hdrl, chunk("abcd", Bytes(5)), movi})) == Levels({1, 2, 3}));
    CHECK(levels(list("RIFF", "AVI ", {hdrl})).empty());

    // Only the first two letters of a name count, and they needn't be digits.
    const auto named = [](const char* name) {
        return chunk(name, Bytes(kPictureBytes, 9));
    };

    CHECK(
        levels(file_of(headers, joined({named("00xx"), named("/:dc"), named("01dc"), level(4)})))
        == Levels({9, 9, 4}));

    // Lists may be nested.
    CHECK(
        levels(file_of(headers, joined({list("LIST", "rec ", {level(1)}), level(2)})))
        == Levels({1, 2}));
}

BINK2_TEST(avi_reader_follows_the_indexes) {
    const auto entry = [](const char* name, uint32_t offset, uint32_t size = kPictureBytes) {
        Bytes b;

        put(b, name);
        put(b, 0x10);
        put(b, offset);
        put(b, size);

        return b;
    };

    constexpr uint32_t kStep = 8 + kPictureBytes;
    const Bytes pictures = joined({level(1), level(2), level(3)});
    const auto file = [&](const Bytes& entries, bool has_index = true) {
        return file_of(
            joined({file_header(0, has_index), video_stream()}),
            pictures,
            chunk("idx1", entries));
    };

    const Bytes reversed = joined(
        {entry("00dc", 4 + 2 * kStep), entry("rec ", 4), entry("00dc", 4), entry("01dc", 4)});
    CHECK(levels(file(reversed)) == Levels({3, 1}));
    CHECK(levels(file(reversed, false)) == Levels({1, 2, 3}));

    // Offsets may also be counted from the start of the file.
    const uint32_t movie = static_cast<uint32_t>(file({}).size() - 8 - pictures.size() - 12);
    CHECK(
        levels(file(joined({entry("00dc", movie + 12 + kStep), entry("00dc", movie + 12)})))
        == Levels({2, 1}));

    // Empty chunks count for the length only, and the first one behind the end ends everything.
    const auto avi = bink2::AviFile::parse(file(joined(
        {entry("00dc", 4),
         entry("00dc", 4, 0),
         entry("00dc", 4 + kStep),
         entry("00dc", 1 << 20),
         entry("00dc", 4)})));
    CHECK_EQ(avi->picture_count(), 2u);
    CHECK_EQ(avi->frame_count(), 5u);

    // An OpenDML index has two levels.
    Bytes sub;
    Bytes super;

    put(sub, 2, 2);
    put(sub, 0x0100, 2);
    put(sub, 2);
    put(sub, "00dc");
    sub.resize(24, 0);  // The base is added later.
    for (const uint32_t i : {2u, 0u}) {
        put(sub, 8 + i * kStep);
        put(sub, kPictureBytes | (i == 0 ? 0u : 0x80000000u));
    }

    put(super, 4, 2);
    put(super, 0u, 2);
    put(super, 1);
    put(super, "00dc");
    super.resize(40, 0);

    const auto with_places = [&](uint32_t base, uint32_t place) {
        Bytes s = sub;
        Bytes p = super;

        for (size_t i = 0; i < 4; ++i) {
            s[12 + i] = static_cast<uint8_t>(base >> (8 * i));
            p[24 + i] = static_cast<uint8_t>(place >> (8 * i));
        }

        const Bytes stream = list(
            "LIST",
            "strl",
            {stream_header("vids", 1, 25),
             chunk("strf", picture_format(nullptr, 24, kSide, int32_t{kSide})),
             chunk("indx", p)});

        return file_of(joined({file_header(), stream}), joined({pictures, chunk("ix00", s)}));
    };

    const uint32_t size = static_cast<uint32_t>(with_places(0, 0).size());
    const uint32_t place = size - static_cast<uint32_t>(chunk("ix00", sub).size());
    CHECK(
        levels(with_places(place - static_cast<uint32_t>(pictures.size()), place))
        == Levels({3, 1}));

    // Without a usable one, the file is searched.
    CHECK(levels(with_places(0, place + 4)) == Levels({1, 2, 3}));
}

BINK2_TEST(avi_reader_shows_older_pictures_like_rad) {
    const Bytes headers = joined({file_header(), video_stream()});
    const Bytes cut = level(9, kPictureBytes - 1);

    CHECK(
        levels(file_of(headers, joined({level(1), level(2), cut, level(4), cut, cut})))
        == Levels({1, 2, 1, 4, 1, 4}));

    const Bytes early = file_of(headers, joined({cut, cut, level(3), level(4), cut}));
    CHECK(levels(early) == Levels({-1, -1, 3, 4, 3}));
    CHECK(levels(early, true) == Levels({4, -1, 3, 4, 3}));

    // A chunk that the end of the file cuts isn't read at all, but it counts for the length.
    Bytes file = file_of(headers, joined({level(1), level(2), level(3)}));
    file.pop_back();
    CHECK(levels(file) == Levels({1, 2}));
    CHECK_EQ(bink2::AviFile::parse(file)->frame_count(), 3u);

    // There is one buffer with a palette, and a longer chunk brings its own one.
    Bytes grey;
    Bytes light;

    for (uint32_t i = 0; i < 256; ++i) {
        put(grey, i * 0x010101);
        put(light, 0xFFFFFF);
    }

    const auto palette_file = [&](const Bytes& palette, const Bytes& pictures, int32_t height = 4) {
        return file_of(
            joined(
                {file_header(),
                 video_stream(
                     stream_header("vids", 1, 25),
                     picture_format(nullptr, 8, 4, height, palette))}),
            pictures);
    };

    const Bytes dark = level(16);
    const Bytes short_one = level(16, 15);
    const Levels shades = levels(palette_file(
        grey,
        joined({dark, level(200), short_one, chunk("00dc", joined({Bytes(16, 16), light}))})));

    CHECK_EQ(shades.size(), size_t{4});
    CHECK(shades[0] < 30 && shades[1] > 180 && shades[3] > 250);
    CHECK_EQ(shades[2], shades[1]);
    CHECK(levels(palette_file({}, dark)) == Levels({-1}));
    // Without the turning around, the palette isn't added.
    CHECK(levels(palette_file(grey, dark, -4)) == Levels({-1}));

    // The first picture with a single row stays, or with two if there is a palette.
    const auto rows = [](int32_t height) {
        return file_of(
            joined(
                {file_header(),
                 video_stream(
                     stream_header("vids", 1, 25),
                     picture_format(nullptr, 24, 4, height))}),
            joined({level(7), level(8), level(9, 32)}));
    };

    CHECK(levels(rows(1)) == Levels({7, 7, 7}));

    const Levels two = levels(palette_file(grey, joined({dark, level(200)}), 2));
    CHECK(two.size() == 2 && two[0] == two[1]);
}

BINK2_TEST(avi_reader_corrects_the_rate_like_gstreamer) {
    const auto rate = [](uint32_t microseconds, uint32_t scale, uint32_t rate_value) {
        const Bytes stream = video_stream(
            stream_header("vids", scale, rate_value),
            picture_format(nullptr, 24, kSide, int32_t{kSide}));
        const auto avi =
            bink2::AviFile::parse(file_of(joined({file_header(microseconds), stream}), level(1)));

        return avi ? std::pair(avi->fps_num(), avi->fps_den()) : std::pair(0u, 0u);
    };

    CHECK(rate(40000, 1, 1) == std::pair(25u, 1u));
    CHECK(rate(10000, 1, 1) == std::pair(1u, 1u));
    CHECK(rate(100000, 1, 1) == std::pair(1u, 1u));
    CHECK(rate(0, 1001, 30000) == std::pair(30000u, 1001u));
    CHECK(rate(0, 0, 0) == std::pair(1u, 1u));
    CHECK(rate(0, 0xFFFFFFFF, 0xFFFFFFE7) == std::pair(25u, 1u));
    CHECK(rate(0, 1, 0xFFFFFFE7) == std::pair(0u, 0u));
}

BINK2_TEST(avi_reader_chooses_streams_like_rad) {
    const Bytes sound = sound_format(1, 1, 8000, 16000, 2, 16);
    const Bytes samples = chunk("01wb", Bytes(3200, 1));
    const auto file = [&](const Bytes& first, const Bytes& second, const Bytes& movie) {
        return bink2::AviFile::parse(file_of(joined({file_header(), first, second}), movie));
    };

    // The longest stream counts, also a second video. The first one is shown.
    const Bytes other = chunk("01dc", Bytes(kPictureBytes, 5));
    const auto two = file(video_stream(), video_stream(), joined({level(1), other, other, other}));
    CHECK_EQ(two->picture_count(), 1u);
    CHECK_EQ(two->frame_count(), 3u);

    // A damaged stream keeps its number. Without a video, there is a clip with sound only.
    const Bytes damaged =
        list("LIST", "strl", {stream_header("vids", 1, 25), chunk("strf", Bytes(39))});
    CHECK(!file(damaged, sound_stream(sound), joined({level(1), samples}))->has_pictures());
    CHECK(!file(sound_stream(sound), {}, joined({level(1)}))->has_pictures());

    // A stream without chunks lets the file fail if an empty chunk follows, unless its stream
    // goes on first.
    const Bytes nothing = chunk("01dc", {});
    CHECK(
        !bink2::AviFile::parse(file_of(
                                   joined({file_header(), damaged, video_stream(), video_stream()}),
                                   joined({nothing, other, chunk("02dc", Bytes(kPictureBytes))})))
             .has_value());
    CHECK(
        bink2::AviFile::parse(file_of(
                                  joined({file_header(), damaged, video_stream(), video_stream()}),
                                  joined({nothing, other})))
            .has_value());
    CHECK(
        bink2::AviFile::parse(file_of(
                                  joined({file_header(), damaged, video_stream(), video_stream()}),
                                  joined({nothing, chunk("02dc", Bytes(kPictureBytes))})))
            .has_value());

    // Subtitles and formats that RAD can't read end everything, unless there is no data.
    const Bytes text =
        list("LIST", "strl", {stream_header("txts", 1, 25), chunk("strf", Bytes(4))});
    CHECK(file(video_stream(), text, level(1)).has_value());
    CHECK(!file(video_stream(), text, joined({level(1), samples})).has_value());

    const auto with_code = [&](const char* code, const char* handler) {
        return file(
            video_stream(
                stream_header("vids", 1, 25, 0, handler),
                picture_format(code, 24, kSide, 2)),
            sound_stream(sound),
            joined({level(1), samples}));
    };

    CHECK(!with_code("Y800", nullptr).has_value());
    CHECK(!with_code("abcd", nullptr)->has_pictures());
    CHECK(with_code("DIB ", "MJPG")->has_pictures());

    // The handler counts if there is no format.
    CHECK(!with_code(nullptr, "MJPG").has_value());
    CHECK(!with_code(nullptr, "abcd")->has_pictures());
    CHECK(with_code(nullptr, "DIB ")->has_pictures());

    // More rows than a texture may have.
    CHECK(!file(
               video_stream(stream_header("vids", 1, 25), picture_format(nullptr, 24, 32768, 2)),
               {},
               level(1))
               .has_value());
}

BINK2_TEST(avi_reader_sound_formats_match_rad) {
    const auto read = [](const Bytes& format,
                         uint32_t scale = 1,
                         uint32_t rate = 8000,
                         uint32_t sample_size = 1) {
        return bink2::AviFile::parse(file_of(
            joined({file_header(), video_stream(), sound_stream(format, scale, rate, sample_size)}),
            joined({level(1), chunk("01wb", Bytes(3200, 1)), chunk("01wb", Bytes(3200, 1))})));
    };
    const auto frames = [&](const Bytes& format,
                            uint32_t scale = 1,
                            uint32_t rate = 8000,
                            uint32_t sample_size = 1) {
        const auto avi = read(format, scale, rate, sample_size);

        return avi ? static_cast<int>(avi->frame_count()) : -1;
    };
    const auto has_sound = [&](const Bytes& format) {
        return read(format)->sound().has_value();
    };

    CHECK_EQ(frames(sound_format(1, 1, 8000, 16000, 2, 16)), 10);
    CHECK_EQ(frames(sound_format(1, 1, 8000, 32000, 2, 16)), 5);
    CHECK_EQ(frames(sound_format(1, 1, 8000, 0, 2, 16)), 1);  // The stream is damaged.

    // Blocks count if there is a scale but no sample size. The last chunk is one of them.
    CHECK_EQ(frames(sound_format(1, 1, 8000, 16000, 800, 16), 2, 25, 0), 10);
    CHECK_EQ(frames(sound_format(1, 1, 8000, 16000, 2, 16), 2, 25, 0), 4);

    // Unknown formats are left out, and those that need a decoder refused.
    CHECK_EQ(frames(sound_format(5, 1, 8000, 16000, 2, 16)), 1);
    CHECK_EQ(frames(sound_format(2, 1, 8000, 16000, 2, 16)), -1);

    // The size of a block says how large samples are.
    CHECK(has_sound(sound_format(1, 1, 8000, 16000, 2, 12)));
    CHECK(has_sound(sound_format(1, 1, 8000, 16000, 1, 16)));
    CHECK(!has_sound(sound_format(3, 1, 8000, 16000, 2, 16)));
    CHECK_EQ(frames(sound_format(1, 9, 8000, 16000, 18, 16)), -1);
    CHECK_EQ(frames(sound_format(6, 2, 8000, 16000, 2, 8)), 10);
    CHECK_EQ(frames(sound_format(6, 3, 8000, 16000, 3, 8)), 1);

    const auto extensible = [&](uint32_t channels, uint32_t mask, uint32_t tag, uint32_t block) {
        Bytes extra;

        put(extra, 16, 2);
        for (const uint32_t v : {mask, tag, 0x00100000u, 0xAA000080u, 0x719B3800u}) {
            put(extra, v);
        }

        return sound_format(0xFFFE, channels, 8000, 16000, block, 16, extra);
    };

    const auto is_silent = [&](const Bytes& format) {
        const auto avi = read(format);

        return std::ranges::all_of(
                   avi->sound()->data,
                   [](uint8_t b) {
                       return b == 0;
                   })
            && avi->sound()->total_bytes != 0;
    };

    // A-law and mu-law need whole samples in every chunk, and some data.
    const auto with_law = [](uint32_t channels, const std::vector<size_t>& sizes) {
        Bytes movie = level(1);

        for (const size_t n : sizes) {
            movie = joined({movie, chunk("01wb", Bytes(n))});
        }

        const Bytes stream =
            sound_stream(sound_format(6, channels, 8000, 8000 * channels, channels, 8));

        return bink2::AviFile::parse(
                   file_of(joined({file_header(), video_stream(), stream}), movie))
            .has_value();
    };

    CHECK(with_law(2, {}));
    CHECK(with_law(2, {0, 640}));
    CHECK(!with_law(2, {0, 0}));
    CHECK(!with_law(2, {639, 641}));
    CHECK(with_law(1, {639, 641}));
    CHECK(with_law(3, {0}));

    CHECK(!is_silent(extensible(2, 3, 1, 4)));
    CHECK(!is_silent(extensible(2, 7, 1, 4)));  // too many places
    CHECK(is_silent(extensible(2, 4, 1, 4)));   // too few
    CHECK(!is_silent(extensible(2, 0x3000, 1, 4)));
    CHECK(is_silent(extensible(2, 0x6000, 1, 4)));  // in another order
    CHECK(!read(extensible(3, 0x6001, 1, 6)).has_value());
    CHECK(!read(extensible(2, 4, 1, 2)).has_value());  // With 8 bits it's noise.
    CHECK(read(extensible(2, 3, 1, 2)).has_value());
    CHECK(!read(extensible(6, 4, 1, 12)).has_value());  // The chunks have no whole samples,
    CHECK(read(extensible(6, 0, 1, 12)).has_value());   // which usually doesn't matter.
    CHECK_EQ(frames(extensible(1, 0, 6, 1)), 1);        // A-law
    CHECK_EQ(frames(extensible(1, 0, 1, 5)), -1);
    CHECK_EQ(frames(extensible(9, 0, 1, 18)), 10);  // Only the length counts.
    CHECK(!has_sound(extensible(9, 0, 1, 18)));
}

BINK2_TEST(avi_reader_rejects) {
    CHECK(!bink2::AviFile::parse({}).has_value());
    CHECK(!bink2::AviFile::parse(make_avi("MJPG", 16, 16, 25, 1, 2, 0, 0, 0)).has_value());
    CHECK(!bink2::AviFile::parse(make_avi("I420", 16, 16, 25, 1, 0, 0, 0, 0)).has_value());

    // Truncated files must not read past the end.
    const Bytes whole = make_avi("I420", 16, 16, 25, 1, 3, 8000, 2, 700);

    for (size_t n = 0; n < whole.size(); n += 7) {
        const auto avi =
            bink2::AviFile::parse(Bytes(whole.begin(), whole.begin() + static_cast<ptrdiff_t>(n)));
        if (!avi) {
            continue;
        }

        for (size_t i = 0; i < avi->picture_count(); ++i) {
            CHECK_EQ(avi->read_picture(i).size(), size_t{16 * 16 * 4});
        }
    }
}
