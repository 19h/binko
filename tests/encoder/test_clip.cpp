// Inputs of the encoder: pictures, series, list files and whole clips. The exact
// pixels and files are compared with RAD's by tests/encoder/oracle.
#include "support/test_files.hpp"
#include "support/test_harness.hpp"
#include "bink2/c_encoder.h"
#include "bink2/encoder/clip_encoder.hpp"
#include "bink2/encoder/clip_source.hpp"
#include "bink2/video/decoder.hpp"
#include "bink2/encoder/encode_options.hpp"
#include "bink2/video/frame_converter.hpp"
#include "bink2/formats/image_reader.hpp"
#include "bink2/encoder/input_list.hpp"

#include <array>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace {

using bink2::InputWalker;
using bink2_test::Bytes;
using bink2_test::TestFiles;
using bink2_test::y4m;
using Colour = std::array<uint8_t, 4>;  // B, G, R, A

constexpr Colour kWhite{255, 255, 255, 255};
constexpr Colour kBlack{0, 0, 0, 255};
constexpr Colour kGreen{0, 255, 0, 255};

void put16(Bytes& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v));
    out.push_back(static_cast<uint8_t>(v >> 8));
}

// An uncompressed Targa file, 24 bits without alpha.
template<typename PixelAt> Bytes targa(uint32_t w, uint32_t h, bool has_alpha, PixelAt pixel_at) {
    Bytes file(12, 0);
    file[2] = 2;
    put16(file, w);
    put16(file, h);
    file.push_back(has_alpha ? 32 : 24);
    file.push_back(has_alpha ? 0x28 : 0x20);  // from the top

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const Colour c = pixel_at(x, y);
            file.insert(file.end(), c.begin(), c.begin() + (has_alpha ? 4 : 3));
        }
    }

    return file;
}

Bytes targa(uint32_t w, uint32_t h, Colour colour) {
    return targa(w, h, false, [&](uint32_t, uint32_t) {
        return colour;
    });
}

// A 16x16 PNG file whose pixels cannot be decompressed.
Bytes damaged_png() {
    static constexpr unsigned char kFile[] =
        "\x89PNG\r\n\x1a\n"
        "\0\0\0\x0dIHDR\0\0\0\x10\0\0\0\x10\x08\x02\0\0\0\x90\x91\x68\x36"
        "\0\0\0\x04IDAT\x01\x02\x03\x04\0\0\0\0"
        "\0\0\0\0IEND\0\0\0";  // and the zero at the end of the string

    return {std::begin(kFile), std::end(kFile)};
}

std::string names(InputWalker walker) {
    std::string out;

    while (const auto entry = walker.next()) {
        out += (out.empty() ? "" : " ") + entry->name;
    }

    return out;
}

// The size, the frame count and the rate of an input, or "refused".
std::string clip_info(const std::string& input) {
    const auto clip = bink2::open_clip(input);

    if (!clip) {
        return "refused";
    }

    const bink2::ClipInfo& i = (*clip)->info();

    return std::to_string(i.width) + "x" + std::to_string(i.height) + " "
        + std::to_string(i.frame_count) + " frames " + std::to_string(i.fps_num) + "/"
        + std::to_string(i.fps_den);
}

bink2::Picture solid(uint32_t w, uint32_t h, Colour colour, bool has_alpha = false) {
    bink2::Picture p;
    p.width = w;
    p.height = h;
    p.has_alpha = has_alpha;

    for (uint32_t i = 0; i < w * h; ++i) {
        p.bgra.insert(p.bgra.end(), colour.begin(), colour.end());
    }

    return p;
}

bink2::ClipInfo info_of(const bink2::Picture& first, uint32_t frames) {
    return {first.width, first.height, 24, 1, frames, first.has_alpha, false, 0};
}

}  // namespace

BINK2_TEST(input_series_names) {
    using enum InputWalker::Purpose;

    CHECK_EQ(
        names(InputWalker::series("a??.tga*8-11", kPictures)),
        std::string("a08.tga a09.tga a10.tga a11.tga"));
    CHECK_EQ(
        names(InputWalker::series("a?.tga*3-1", kPictures)),
        std::string("a3.tga a2.tga a1.tga"));
    CHECK_EQ(names(InputWalker::series("a?.tga*9-10", kPictures)), std::string("a9.tga a10.tga"));
    CHECK_EQ(names(InputWalker::series("a?.tga*3-1", kSound)), std::string("a3.tga"));
    CHECK(bink2::is_input_series("a?.tga"));
    CHECK(!bink2::is_input_series("a.tga"));
}

// The second walk, which reads the files that the first one has opened, starts with what that
// has left behind.
BINK2_TEST(input_walks_again) {
    using enum InputWalker::Purpose;
    const auto walks = [](InputWalker walker, int count) {
        std::string out;

        for (int i = 0; i < count; ++i) {
            const auto entry = walker.next();
            out += (i == 0 ? "" : " ") + (entry ? entry->name : "-");
        }

        return out;
    };

    // Pictures start over; of a sound series that counts down, nothing comes any more.
    CHECK_EQ(walks(InputWalker::series("a?*3-1", kPictures), 6), std::string("a3 a2 a1 - a3 a2"));
    CHECK_EQ(walks(InputWalker::series("a?*1-2", kSound), 5), std::string("a1 a2 - a1 a2"));
    CHECK_EQ(walks(InputWalker::series("a?*3-1", kSound), 4), std::string("a3 - - -"));

    InputWalker down = InputWalker::series("a?*3-1", kSound);
    CHECK_EQ(names(down), std::string("a3"));
    down.rewind();
    CHECK_EQ(walks(down, 3), std::string("a3 - -"));

    // /Loop repeats the last file outside of a series, or nothing.
    const std::string looped = "a?*1-2 /Loop3\nb";
    for (const auto purpose : {kPictures, kSound}) {
        InputWalker walker = InputWalker::list(looped, purpose);

        CHECK_EQ(walks(walker, 7), std::string("a1 - - a2 b - a1"));
        CHECK_EQ(
            names(InputWalker::list("c /Loop2\n" + looped, purpose)),
            std::string("c c a1 c c a2 b"));

        // What it is like when RAD has opened the files and begins to read them.
        CHECK(walker.next().has_value());
        CHECK(!walker.next().has_value());
        walker.restart_file();
        CHECK_EQ(walks(walker, 4), std::string("- a2 a1 -"));

        walker.rewind();
        CHECK_EQ(walks(walker, 3), std::string("a1 - -"));
    }

    InputWalker endless = InputWalker::series("a?*2-0", kSound);
    CHECK_EQ(walks(endless, 1), std::string("a2"));
    (void)endless.next();
    CHECK(endless.is_endless());

    for (const char* name : {"a?*0-1", "a?*2"}) {
        InputWalker walker = InputWalker::series(name, kSound);

        (void)walker.next();
        CHECK(!walker.is_endless());
    }
}

BINK2_TEST(input_list_lines) {
    using enum InputWalker::Purpose;
    const std::string text = "# a comment\r\n  b.tga /Loop2\r\n\r\nc.y4m "
                             "/Include(2-3)\r\nd?.tga*1-2\r\n#e.tga\r\n\"f /Loop3.tga\"";

    CHECK_EQ(
        names(InputWalker::list(text, kPictures)),
        std::string("b.tga b.tga c.y4m d1.tga d2.tga \"f /Loop3.tga\""));

    InputWalker walker = InputWalker::list(text, kPictures);

    for (int i = 0; i < 2; ++i) {
        CHECK(walker.next()->frames.all_frames());
    }

    const auto included = walker.next();

    CHECK(included.has_value());
    CHECK(!included->frames.all_frames());

    // An invalid list stays in the name, so that there is no such file.
    CHECK_EQ(
        names(InputWalker::list("c.y4m /Include(x)", kPictures)).substr(0, 6),
        std::string("c.y4m "));
}

BINK2_TEST(picture_reader_formats_and_damage) {
    const TestFiles files;
    const Bytes two = targa(2, 1, true, [](uint32_t x, uint32_t) {
        return x == 0 ? Colour{1, 2, 3, 4} : kWhite;
    });

    for (const char* name :
         {"a.tga", "a.png", "a.xyz"}) {  // the contents decide when the name is wrong
        const auto picture = bink2::read_picture(files.write(name, two));

        CHECK(picture.has_value());
        CHECK_EQ(picture->width, 2u);
        CHECK(picture->has_alpha);
        CHECK(!picture->is_damaged);
        CHECK((picture->bgra == Bytes{1, 2, 3, 4, 255, 255, 255, 255}));
    }

    const auto damaged = bink2::read_picture(files.write("b.png", damaged_png()));

    CHECK(damaged.has_value());
    CHECK(damaged->is_damaged);
    CHECK_EQ(damaged->width, 16u);
    CHECK((damaged->bgra == Bytes(16 * 16 * 4, 0)));

    CHECK(!bink2::read_picture(files.write("c.png", std::string("no picture"))).has_value());
    CHECK(!bink2::read_picture(files.path("missing.tga")).has_value());
}

BINK2_TEST(clip_source_paths_without_extension) {
    const TestFiles files;

    files.write("pic.tga", targa(3, 3, kWhite));
    CHECK_EQ(clip_info(files.path("pic")), std::string("3x3 1 frames 15/1"));

    files.write(
        "pic.BMP",
        targa(5, 5, kWhite));  // comes first; the contents say that it is a Targa file
    CHECK_EQ(clip_info(files.path("pic")), std::string("5x5 1 frames 15/1"));

    files.write("plain", targa(3, 3, kWhite));
    CHECK_EQ(clip_info(files.path("plain")), std::string("3x3 1 frames 15/1"));

    // Windows names of the same file.
    std::string windows = "Z:" + files.path("pic.tga");

    for (char& c : windows) {
        if (c == '/') {
            c = '\\';
        }
    }

    CHECK_EQ(clip_info(windows), std::string("3x3 1 frames 15/1"));
}

BINK2_TEST(clip_source_sound_only) {
    const TestFiles files;
    // 48000 bytes a second. The last sample isn't whole, but its bytes count for the length.
    const auto wav = [](size_t bytes) {
        Bytes file{
            'R',
            'I',
            'F',
            'F',
            0,
            0,
            0,
            0,
            'W',
            'A',
            'V',
            'E',
            'f',
            'm',
            't',
            ' ',
            16,
            0,
            0,
            0,
            1,
            0,
            1,
            0,
            0x80,
            0x3E,
            0,
            0,
            0x80,
            0xBB,
            0,
            0,
            3,
            0,
            24,
            0,
            'd',
            'a',
            't',
            'a',
            static_cast<uint8_t>(bytes),
            static_cast<uint8_t>(bytes >> 8),
            0,
            0};

        file.resize(file.size() + bytes);

        return file;
    };

    CHECK_EQ(clip_info(files.write("a.wav", wav(31999))), std::string("4x4 10 frames 15/1"));
    CHECK_EQ(clip_info(files.write("a.wav", wav(32000))), std::string("4x4 11 frames 15/1"));
    CHECK_EQ(clip_info(files.write("a.wav", wav(0))), std::string("4x4 1 frames 15/1"));
}

BINK2_TEST(clip_source_other_extensions) {
    const TestFiles files;
    const Bytes picture = targa(3, 3, kWhite);
    const Bytes movie = y4m(8, 8, 2);

    for (const std::string name :
         {"a.mov", "a.qt", "a.exe", "a.scr", "a.avi", "a.png", "a.wav", "a.txt"}) {
        CHECK_EQ(clip_info(files.write(name, picture)), std::string("3x3 1 frames 15/1"));
        CHECK_EQ(clip_info(files.write(name, movie)), std::string("8x8 2 frames 24/1"));
        CHECK_EQ(
            clip_info(files.write(name, std::string("neither of them"))),
            std::string("refused"));
    }
}

BINK2_TEST(clip_source_lists) {
    const TestFiles files;

    files.write("a.tga", targa(6, 4, kWhite));
    files.write("v.y4m", y4m(8, 8, 5));

    Bytes cut = y4m(8, 8, 3);
    cut.resize(cut.size() - 40);
    CHECK_EQ(clip_info(files.write("cut.y4m", cut)), std::string("8x8 2 frames 24/1"));

    // The first file decides the size and the rate.
    const std::string a = files.path("a.tga");
    const std::string v = files.path("v.y4m");

    CHECK_EQ(
        clip_info(files.write("1.lst", a + "\n" + v + "\n")),
        std::string("6x4 6 frames 15/1"));
    CHECK_EQ(
        clip_info(files.write("2.lst", v + " /Include(2-3)\n" + a + " /Loop3")),
        std::string("8x8 5 frames 24/1"));
    CHECK_EQ(
        clip_info(files.write("3.lst", files.path("2.lst") + "\n" + a)),
        std::string("8x8 6 frames 24/1"));

    // Every line keeps its own pictures.
    const auto clip = bink2::open_clip(files.path("2.lst"));

    CHECK(clip.has_value());

    const auto second = (*clip)->read(1);
    const auto third = (*clip)->read(2);

    CHECK(second.has_value() && third.has_value());
    CHECK_EQ(second->width, 8u);
    CHECK_EQ(third->width, 6u);
    CHECK_EQ(+third->bgra[0], 255);

    CHECK_EQ(
        clip_info(files.write("4.lst", a + "\n" + files.path("missing.tga"))),
        std::string("refused"));
    CHECK_EQ(clip_info(files.write("5.lst", v + " /Include(9)")), std::string("refused"));
    CHECK_EQ(clip_info(files.write("6.lst", std::string("# nothing\n"))), std::string("refused"));
    CHECK_EQ(
        clip_info(files.write("7.lst", files.path("7.lst"))),
        std::string("refused"));  // lists itself

    std::filesystem::create_directory(files.path("folder"));
    CHECK_EQ(
        clip_info(files.write("8.lst", a + "\n" + files.path("folder"))),
        std::string("refused"));
    CHECK_EQ(clip_info(files.path("folder")), std::string("refused"));
}

BINK2_TEST(clip_source_list_in_a_list) {
    const TestFiles files;
    const std::string inner = files.write("inner.lst", files.write("v.y4m", y4m(8, 8, 6)) + "\n");
    const auto clip =
        bink2::open_clip(files.write("outer.lst", inner + " /Include(2-6)\n" + inner));

    CHECK(clip.has_value());
    CHECK_EQ((*clip)->info().frame_count, 11u);

    // Which frames of the clip come back; they get lighter by 11.6 each.
    const auto frames = [&](std::vector<uint32_t> wanted) {
        std::string out;

        for (const uint32_t frame : wanted) {
            const auto picture = (*clip)->read(frame);
            out += picture ? std::to_string((picture->bgra[0] + 6) / 11) : "-";
        }

        return out;
    };

    CHECK_EQ(frames({0, 1, 4, 5, 10}), std::string("12505"));
    CHECK_EQ(frames({3, 4}), std::string("45"));  // read again in the same pass

    // When a pass begins further on, RAD moves the list within the list, but not what it reads.
    (*clip)->start_second_pass();
    CHECK_EQ(frames({2, 3, 4, 5}), std::string("1230"));
    (*clip)->start_second_pass();
    CHECK_EQ(frames({7, 8, 10}), std::string("013"));
}

BINK2_TEST(clip_source_lists_open_files_again) {
    const TestFiles files;
    // After opening, a series with /Loop goes on with the file that it repeats.
    const std::string v = files.write("v.y4m", y4m(8, 8, 1));

    for (const char* name : {"p1.tga", "p2.tga"}) {
        files.write(name, targa(name[1] - '0', 4, kWhite));
    }

    const auto clip =
        bink2::open_clip(files.write("a.lst", v + " /Loop2\n" + files.path("p?.tga*1-2 /Loop2")));

    CHECK(clip.has_value());
    CHECK_EQ((*clip)->info().frame_count, 5u);  // v v p1 v p2

    const auto widths = [&] {
        std::string out;

        for (uint32_t i = 0; i < 5; ++i) {
            const auto picture = (*clip)->read(i);
            out += picture ? std::to_string(picture->width) : "-";
        }

        return out;
    };

    CHECK_EQ(widths(), std::string("88182"));

    (*clip)->start_second_pass();
    CHECK_EQ(widths(), std::string("88182"));

    std::filesystem::remove(files.path("p2.tga"));
    CHECK_EQ(widths(), std::string("8818-"));
}

BINK2_TEST(frame_converter_fits_pictures_to_the_first) {
    const bink2::Picture first = solid(16, 12, kWhite);
    bink2::FrameConverter converter(info_of(first, 3), 0, {});

    CHECK_EQ(converter.width(), 16u);
    CHECK_EQ(converter.height(), 12u);

    const uint8_t white = converter.convert(first, 0, false).y.data[0];
    const uint8_t black = converter.convert(solid(16, 12, kBlack), 1, false).y.data[0];

    CHECK(white > black);

    // A smaller picture gets black borders at the right and bottom, a larger one is cut.
    bink2::VideoFrameView view = converter.convert(solid(8, 6, kWhite), 2, false);
    CHECK_EQ(view.y.width, 16u);
    CHECK_EQ(+view.y.data[0], +white);
    CHECK_EQ(+view.y.data[7 + 5 * view.y.stride], +white);
    CHECK_EQ(+view.y.data[8], +black);
    CHECK_EQ(+view.y.data[6 * view.y.stride], +black);

    view = converter.convert(solid(40, 40, kWhite), 3, false);
    CHECK_EQ(view.y.width, 16u);
    CHECK_EQ(+view.y.data[15 + 11 * view.y.stride], +white);
}

BINK2_TEST(frame_converter_filters_decide_the_size) {
    bink2::FilterSwitches filters;

    CHECK(filters.add("Scale", "20,0"));   // 0 keeps the shape: 20x10
    CHECK(filters.add("RotateLeft", ""));  // 10x20
    CHECK(filters.add("Pad", "14,24"));
    CHECK(filters.add("Crop", "2,2,12,22"));

    bink2::FrameConversion conversion;
    conversion.filters = filters.filters();

    const bink2::Picture first = solid(40, 20, kGreen);
    bink2::FrameConverter converter(info_of(first, 1), 0, conversion);

    CHECK_EQ(converter.width(), 12u);
    CHECK_EQ(converter.height(), 22u);

    const bink2::VideoFrameView view = converter.convert(first, 0, false);

    // The padding was 2 pixels wide at the top and left, which the crop removed.
    CHECK_EQ(+view.y.data[0], +view.y.data[9 + 19 * view.y.stride]);
    CHECK(view.y.data[0] > view.y.data[10]);
}

// The size of a 40x20 picture after a filter. RAD keeps the lower 32 bits of huge numbers.
BINK2_TEST(frame_converter_wraps_huge_sizes) {
    const bink2::Picture first = solid(40, 20, kGreen);
    const auto converter = [&](const char* name, const char* values) {
        bink2::FilterSwitches filters;
        (void)filters.add(name, values);

        bink2::FrameConversion conversion;
        conversion.filters = filters.filters();

        return bink2::FrameConverter(info_of(first, 1), 0, std::move(conversion));
    };
    const auto size = [&](const char* name, const char* values) {
        const auto c = converter(name, values);

        return std::to_string(c.width()) + "x" + std::to_string(c.height());
    };

    CHECK_EQ(size("Scale", "-2,-1"), std::string("80x20"));
    CHECK_EQ(size("Scale", "-0.01,-0.01"), std::string("40x20"));
    CHECK_EQ(
        size("Scale", "7,-1073741824"),
        std::string("7x3"));  // 20 * 2^30 is 0, which keeps the shape
    CHECK_EQ(
        size("Scale", "-107374192,8"),
        std::string("512x8"));  // 40 times that is 2^32 + 512 as a float
    CHECK_EQ(size("Pad", "2147483647,30"), std::string("2147483648x30"));
    CHECK_EQ(size("Crop", "0,0,2147483647,0"), std::string("2147483648x20"));

    bool is_refused = false;

    try {
        (void)converter("Pad", "2147483647,30").convert(first, 0, false);
    } catch (const std::bad_alloc&) {
        is_refused = true;
    }

    CHECK(is_refused);
}

BINK2_TEST(frame_converter_makes_an_alpha_plane) {
    bink2::FrameConversion conversion;
    conversion.use_alpha = conversion.has_alpha = true;

    const bink2::Picture first = solid(8, 8, {255, 255, 255, 77}, true);
    bink2::FrameConverter converter(info_of(first, 2), 0, conversion);
    const bink2::VideoFrameView view = converter.convert(first, 0, false);

    CHECK(view.alpha.data != nullptr);
    CHECK_EQ(+view.alpha.data[0], 77);
    CHECK(
        bink2::FrameConverter(info_of(first, 2), 0, {}).convert(first, 0, false).alpha.data
        == nullptr);
}

// The encoders once crashed when alpha changed from a constant to a varying plane.
BINK2_TEST(encode_clip_constant_and_varying_alpha) {
    const TestFiles files;

    const auto write = [&](int number, auto alpha_at) {
        files.write(
            "p" + std::to_string(number) + ".tga",
            targa(40, 24, true, [&](uint32_t x, uint32_t y) {
                return Colour{
                    static_cast<uint8_t>(x * 6),
                    static_cast<uint8_t>(y * 10),
                    90,
                    static_cast<uint8_t>(alpha_at(x, y))};
            }));
    };

    const auto constant = [](uint32_t, uint32_t) {
        return 255u;
    };
    const auto varying = [](uint32_t x, uint32_t) {
        return x < 20 ? 0u : 255u;
    };

    write(1, constant);
    write(2, varying);
    write(3, varying);
    write(4, constant);

    for (const bool is_bink1 : {true, false}) {
        bink2::ClipEncodeOptions options;
        bink2::CodecSwitches codec;

        CHECK(codec.add(is_bink1 ? "Bink1" : "Bink2", ""));
        options.codec = codec.choice();
        options.use_alpha = true;
        options.quality = 1.0;

        const auto clip = bink2::encode_clip(files.path("p?.tga*1-4"), options);

        CHECK(clip.has_value());
        CHECK_EQ(clip->frame_count, 4u);
        CHECK(clip->warnings.empty());

        bink2::OpenOptions with_alpha;
        with_alpha.open_flags = bink2::OpenFlags::Alpha;
        const auto decoder = bink2::BinkDecoder::open_from_memory(clip->file, with_alpha);

        CHECK(decoder.has_value());
        CHECK((*decoder)->has_alpha());

        for (int number = 1; number <= 4; ++number) {
            CHECK((*decoder)->do_frame().has_value());

            const auto& alpha = (*decoder)->active_frame_planes().alpha;
            const bool is_varying = number == 2 || number == 3;

            CHECK_EQ(alpha.row(12)[4] < 40, is_varying);
            CHECK(alpha.row(12)[36] > 215);
            (*decoder)->next_frame();
        }
    }
}

BINK2_TEST(encode_clip_warns_about_damaged_pictures) {
    const TestFiles files;

    files.write("p1.tga", targa(16, 16, kWhite));
    files.write("p2.tga", damaged_png());

    const auto clip = bink2::encode_clip(files.path("p?.tga*1-2"), {});

    CHECK(clip.has_value());
    CHECK_EQ(clip->frame_count, 2u);
    CHECK_EQ(clip->warnings.size(), size_t{1});
    CHECK(clip->warnings[0].find("frame 2") != std::string::npos);
}

BINK2_TEST(encode_clip_refuses_settings_that_do_not_fit) {
    const TestFiles files;
    const std::string input = files.write("v.y4m", y4m(16, 16, 4));
    const auto error_of = [&](const bink2::ClipEncodeOptions& options) {
        const auto clip = bink2::encode_clip(input, options);

        return clip ? bink2::ErrorCode::Ok : clip.error().code;
    };

    CHECK(error_of({}) == bink2::ErrorCode::Ok);

    bink2::ClipEncodeOptions options;
    options.include = *bink2::FrameList::parse("(9)");

    CHECK(error_of(options) == bink2::ErrorCode::InvalidArgument);

    options = {};
    options.raw_planes.assign(16 * 16 * 3 / 2, 100);
    CHECK(error_of(options) == bink2::ErrorCode::Ok);
    options.raw_alpha.assign(10, 0);
    CHECK(error_of(options) == bink2::ErrorCode::InvalidArgument);
    options.raw_alpha.clear();
    CHECK(options.filters.add("FlipH", ""));
    CHECK(error_of(options) == bink2::ErrorCode::InvalidArgument);

    options = {};
    CHECK(options.filters.add("Scale", "17000,4"));
    CHECK(error_of(options) == bink2::ErrorCode::InvalidArgument);
}

BINK2_TEST(encode_options_from_text) {
    const auto parse = [](const std::vector<std::string>& arguments) {
        return bink2::parse_encode_options(arguments);
    };
    const auto parsed = parse(
        {"--bink1",
         "--alpha",
         "--flip-h",
         "(2-3)",
         "--smooth",
         "30",
         "--quality-value",
         "0.5",
         "--sound-compress",
         "-1",
         "--key-frame-every",
         "-1",
         "--text",
         "-"});

    CHECK(parsed.has_value());
    CHECK(parsed->options.codec.bink1);
    CHECK(parsed->options.use_alpha);
    CHECK_EQ(parsed->options.filters.filters().size(), size_t{2});
    CHECK_EQ(parsed->options.quality, 0.5);
    CHECK(!parsed->options.use_sound);
    CHECK_EQ(parsed->options.key_frame_every, UINT32_MAX);
    CHECK(parsed->text_is_command_line);
    CHECK(parse({"--help"})->wants_help);

    CHECK(parse({"--alpha", "-h"})->wants_help);  // not a file of alpha planes
    for (const std::vector<std::string>& wrong : std::vector<std::vector<std::string>>{
             {"--no-such-option"},
             {"--nits"},
             {"--nits", "x"},
             {"--slices", "2.5"},
             {"--crop"},
             {"--sound-compress", "100"},
             {"--loop"},
             {"--input-skip", "0"},
             {"--start-frame", "0"},
             {"stray"},
             {"--bink1", "--bink1"},
             {"--track-id", "1", "--track-id", "2"},
             {"--include", "(1)", "--include-frames", "(1)"}}) {
        const auto refused = parse(wrong);

        CHECK(!refused.has_value());
        CHECK(refused.error().code == bink2::ErrorCode::InvalidArgument);
    }

    CHECK(parse({"--gamma",
                 "2",
                 "--gamma",
                 "2",
                 "--data-rate",
                 "5(1)",
                 "--data-rate",
                 "6(2)",
                 "--bink1",
                 "--bink2"})
              .has_value());
    CHECK(parse({"--audio", "/no/such/file.wav"}).error().code == bink2::ErrorCode::IOError);

    // RAD sees negative qualities as huge ones.
    CHECK_EQ(parse({"--quality-value", "-1"})->options.quality, 4294967296.0);
    CHECK_EQ(parse({"--quality-value", "-1.5"})->options.quality, 2147483648.0);
}

BINK2_TEST(encode_through_the_c_interface) {
    const TestFiles files;
    const std::string input = files.write("v.y4m", y4m(16, 16, 4));
    const char* const options[] = {"--bink1", "--quality-value", "0.5", "--scale", "24,20"};
    Bink2EncodedClip* const clip = bink2_encode(input.c_str(), options, 5);

    CHECK(clip != nullptr);
    CHECK_EQ(bink2_encoded_width(clip), 24u);
    CHECK_EQ(bink2_encoded_height(clip), 20u);
    CHECK_EQ(bink2_encoded_total_frames(clip), 4u);
    CHECK(bink2_encoded_warning(clip, 0) == nullptr);

    const auto parsed = bink2::parse_encode_options(
        std::vector<std::string>(std::begin(options), std::end(options)));
    const auto same = bink2::encode_clip(input, parsed->options);
    const auto* const data = static_cast<const uint8_t*>(bink2_encoded_data(clip));

    CHECK((same->file == Bytes(data, data + bink2_encoded_size(clip))));
    bink2_encoded_free(clip);

    CHECK(bink2_encode(files.path("missing.y4m").c_str(), nullptr, 0) == nullptr);
    CHECK(std::string(bink2_encode_get_error()) != "");
    CHECK(bink2_encode(nullptr, nullptr, 0) == nullptr);
    CHECK(bink2_encode(input.c_str(), nullptr, 1) == nullptr);

    const char* const unknown[] = {"--no-such-option"};

    CHECK(bink2_encode(input.c_str(), unknown, 1) == nullptr);
    CHECK(std::string(bink2_encode_get_error()).find("--no-such-option") != std::string::npos);

    CHECK(bink2_encoded_data(nullptr) == nullptr);
    bink2_encoded_free(nullptr);
}

BINK2_TEST(encode_clip_adjusts_the_frame_rate) {
    const TestFiles files;
    const std::string input = files.write("v.y4m", y4m(16, 16, 12));
    bink2::ClipEncodeOptions options;

    options.adjust_rate = {12, 1};
    auto clip = bink2::encode_clip(input, options);
    CHECK(clip.has_value());
    CHECK_EQ(clip->frame_count, 6u);

    options.adjust_rate = {48, 1};
    clip = bink2::encode_clip(input, options);
    CHECK(clip.has_value());
    CHECK_EQ(clip->frame_count, 24u);

    options.include = *bink2::FrameList::parse("(1-3)");
    clip = bink2::encode_clip(input, options);
    CHECK(clip.has_value());
    CHECK_EQ(clip->frame_count, 6u);

    // The clip keeps its rate when nothing would be left of it.
    options.adjust_rate = {1, 1};
    clip = bink2::encode_clip(input, options);
    CHECK(clip.has_value());
    CHECK_EQ(clip->frame_count, 3u);

    options.adjust_rate = {1'000'000'000, 1};
    clip = bink2::encode_clip(input, options);
    CHECK(!clip.has_value());
    CHECK(clip.error().code == bink2::ErrorCode::InvalidArgument);
}

BINK2_TEST(encode_clip_loses_frames_at_huge_rates) {
    const TestFiles files;
    const std::string input = files.write("v.y4m", y4m(16, 16, 12));
    bink2::ClipEncodeOptions options;
    options.force_rate = {2'000'000'000, 1'999'999'999};

    // 12 * 2000000000 * 1999999999 wraps at 64 bits.
    const auto clip = bink2::encode_clip(input, options);

    CHECK(clip.has_value());
    CHECK_EQ(clip->frame_count, 2u);
}

BINK2_TEST(encode_clip_with_long_deblocking_masks) {
    // RAD overwrites the start of the first slice when the mask is long and irregular,
    // and predicts the second frame from what a decoder makes of that.
    constexpr uint32_t kWidth = 16384;
    constexpr uint32_t kHeight = 32;
    uint32_t state = 1;

    const auto next_byte = [&] {
        return (state = state * 1103515245u + 12345u) >> 24;
    };

    Bytes file = y4m(kWidth, kHeight, 2, "25:1");
    const size_t frame_size = 6 + size_t{kWidth} * kHeight * 3 / 2;
    const size_t head = file.size() - 2 * frame_size;

    for (size_t frame = 0; frame < 2; ++frame) {
        std::vector<uint32_t> levels(size_t{kWidth / 8} * (kHeight / 8));

        for (uint32_t& level : levels) {
            level = next_byte() / 4;
        }

        uint8_t* luma = file.data() + head + frame * frame_size + 6;
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                *luma++ = static_cast<uint8_t>(
                    80 + levels[size_t{y / 8} * (kWidth / 8) + x / 8] + next_byte() / 16);
            }
        }
    }

    const TestFiles files;
    bink2::ClipEncodeOptions options;
    options.quality = 0.5;
    const auto clip = bink2::encode_clip(files.write("v.y4m", file), options);

    CHECK(clip.has_value());
    CHECK_EQ(clip->file.size(), size_t{112560});

    uint64_t hash = 0xcbf29ce484222325u;
    for (const uint8_t b : clip->file) {
        hash = (hash ^ b) * 0x100000001b3u;
    }

    CHECK_EQ(hash, 0xc47138efede3202du);  // of RAD's file
}
