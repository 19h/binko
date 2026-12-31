// The expected numbers of frames, and which files are refused, are what RAD does under Wine.
#include "support/test_files.hpp"
#include "support/test_harness.hpp"
#include "bink2/encoder/clip_source.hpp"
#include "bink2/video/input_normalize.hpp"
#include "bink2/formats/y4m_reader.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace {

using bink2::Y4mFile;
using bink2_test::Bytes;
using bink2_test::TestFiles;

void put(Bytes& out, const std::string& text) {
    out.insert(out.end(), text.begin(), text.end());
}

// Pictures of equal size, all of them with other bytes.
Bytes y4m(
    const std::string& header,
    size_t pictures,
    size_t picture_bytes,
    const std::string& line = "FRAME") {
    Bytes file;

    put(file, header + "\n");
    for (size_t i = 0; i < pictures; ++i) {
        put(file, line + "\n");
        for (size_t k = 0; k < picture_bytes; ++k) {
            file.push_back(static_cast<uint8_t>(40 + 7 * i + k % 90));
        }
    }

    return file;
}

// "<frames> frames, <pictures> pictures, <rate>", or "refused".
std::string about(const TestFiles& files, const Bytes& bytes) {
    const auto file = Y4mFile::open(files.write("t.y4m", bytes));

    if (!file) {
        return "refused";
    }

    return std::to_string(file->frame_count()) + " frames, " + std::to_string(file->picture_count())
        + " pictures, " + std::to_string(file->fps_num()) + "/" + std::to_string(file->fps_den());
}

}  // namespace

BINK2_TEST(y4m_header_fields) {
    const TestFiles files;
    const auto with = [&](const std::string& fields, size_t bytes = 64 * 48 * 3 / 2) {
        return about(files, y4m("YUV4MPEG2 W64 H48" + fields, 4, bytes));
    };

    for (const char* fields : {" F10:1",           " F10:1 Ip A1:1 C420jpeg",
                               " F10:1 I?",        " F10:1 It Ip",
                               " F10:1 A0:0",      " F10:1 A1:0",
                               " F10:1 A-1:1",     " F10:1 C420",
                               " F10:1 C420mpeg2", " F10:1 C420paldv",
                               " F10:1 C411 C420", " F10:1 C420p10 C420",
                               " F10:1 Ix Ip",     " F-5:1 F10:1",
                               " F20:1 F10:1",     " W-1 W64 F10:1",
                               " F10:0",           " F10:1x",
                               " F10:4294967297",  " F10:1  Ip ",
                               " F10:1 Z5 X",      " F10:1 C420jpeg \r",
                               " F10:1\r",         " F\t10:\v1",
                               " W\r64 F10:1",     " W4294967296 W64 F10:1",
                               " F10:1 A\t1:1",    " F10:1 C444p12 Cmono16 C420"}) {
        CHECK_EQ(with(fields), std::string("4 frames, 4 pictures, 10/1"));
    }

    // Without a rate it's one frame per second.
    for (const char* fields : {"", " C420", " F0:0", " F0:1"}) {
        CHECK_EQ(with(fields), std::string("4 frames, 4 pictures, 1/1"));
    }
    for (const char* fields :
         {" F10",
          " F",
          " F:1",
          " F10:",
          " F10x:1",
          " F-5:1",
          " F10:-1",
          " F2147483648:1",
          " F10:1 A",
          " F10:1 A1",
          " F10:1 Aabc",
          " F10:1 I",
          " F10:1 Ix",
          " F10:1 It",
          " F10:1 Ib",
          " F10:1 Im",
          " F10:1 C",
          " F10:1 C420foo",
          " F10:1 C420p10",
          " F10:1 C420p16",
          " F10:1 C420JPEG",
          " F10:1 C444",
          " F10:1 C411",
          " F10:1 Cmono",
          " W32 F10:1",
          " H-1 F10:1",
          " W0 F10:1",
          " W F10:1",
          " F10 F10:1",
          " A A1:1 F10:1",
          " F10:1 C420jpeg\r",
          " F10:1 C420x C420",
          " F10:1 C C420",
          " F10:1 I Ip",
          " W0 W64 F10:1",
          " H-0 H48 F10:1",
          " W4294967360 F10:1",
          " F10:1 X\xc3\xa9",
          " F0:-1",
          " F-10:0"}) {
        CHECK_EQ(with(fields), std::string("refused"));
    }

    // Two negative numbers are the same rate, but every picture takes a second.
    CHECK_EQ(with(" F-10:-1"), std::string("40 frames, 4 pictures, 10/1"));
    CHECK_EQ(with(" F-1:-1"), std::string("4 frames, 4 pictures, 1/1"));
    CHECK_EQ(with(" F-1:-2147483647"), std::string("refused"));

    CHECK_EQ(with(" F10:1 C422", 64 * 48 * 2), std::string("4 frames, 4 pictures, 10/1"));
    CHECK_EQ(with(" F10:1 C444alpha", 64 * 48 * 4), std::string("4 frames, 4 pictures, 10/1"));
    CHECK_EQ(with(" F10:1 It C422", 64 * 48 * 2), std::string("refused"));

    // The start of the file, and the longest header.
    CHECK_EQ(about(files, y4m("YUV4MPEG W64 H48 F10:1", 4, 4608)), std::string("refused"));
    CHECK_EQ(
        about(files, y4m("YUV4MPEG2 F10:1 H48 W+64", 4, 4608)),
        std::string("4 frames, 4 pictures, 10/1"));
    const std::string longest = "YUV4MPEG2 W64 H48 F10:1 X" + std::string(102, 'c');
    CHECK_EQ(longest.size(), size_t{127});
    CHECK_EQ(about(files, y4m(longest, 4, 4608)), std::string("4 frames, 4 pictures, 10/1"));
    CHECK_EQ(about(files, y4m(longest + "c", 4, 4608)), std::string("refused"));
}

BINK2_TEST(y4m_length_comes_from_the_file_size) {
    const TestFiles files;
    // The header counts as a part of a frame, which is much for small ones.
    const std::string rest = " F10:1 Ip A1:1 C420jpeg";

    CHECK_EQ(
        about(files, y4m("YUV4MPEG2 W4 H4" + rest, 4, 24)),
        std::string("5 frames, 4 pictures, 10/1"));
    CHECK_EQ(
        about(files, y4m("YUV4MPEG2 W2 H2" + rest, 9, 6)),
        std::string("12 frames, 9 pictures, 10/1"));
    CHECK_EQ(
        about(files, y4m("YUV4MPEG2 W4 H6" + rest, 4, 36)),
        std::string("4 frames, 4 pictures, 10/1"));

    // A file needs 128 bytes.
    CHECK_EQ(about(files, y4m("YUV4MPEG2 W1 H1" + rest, 9, 3)), std::string("refused"));
    CHECK_EQ(
        about(files, y4m("YUV4MPEG2 W1 H1" + rest, 10, 3)),
        std::string("14 frames, 10 pictures, 10/1"));

    // The clocks of GStreamer and Media Foundation round the length down.
    const auto at_rate = [&](const char* rate) {
        return about(files, y4m(std::string("YUV4MPEG2 W64 H48 F") + rate, 4, 4608));
    };
    CHECK_EQ(at_rate("30000:1001"), std::string("4 frames, 4 pictures, 30000/1001"));
    CHECK_EQ(at_rate("10000001:1"), std::string("3 frames, 4 pictures, 10000001/1"));
    CHECK_EQ(at_rate("20000001:1"), std::string("2 frames, 4 pictures, 20000001/1"));
    CHECK_EQ(at_rate("100000000:1"), std::string("refused"));
    CHECK_EQ(at_rate("2147483647:1"), std::string("refused"));
    CHECK_EQ(at_rate("1:2147483647"), std::string("4 frames, 4 pictures, 1/2147483647"));

    // More than 292 years are too many for a signed clock, and more than 584 for any.
    const auto small = [&](const char* rate, size_t pictures) {
        return about(
            files,
            y4m(std::string("YUV4MPEG2 W32 H16 F") + rate + " C420", pictures, 768));
    };
    CHECK_EQ(small("1:2147483647", 5), std::string("855 frames, 5 pictures, 1/2147483647"));
    CHECK_EQ(small("1:2147483647", 8), std::string("858 frames, 8 pictures, 1/2147483647"));
    CHECK_EQ(small("1:2147483647", 9), std::string("refused"));
    CHECK_EQ(small("1:2147483647", 10), std::string("1 frames, 10 pictures, 1/2147483647"));
    CHECK_EQ(small("1:1000000000", 12), std::string("1838 frames, 12 pictures, 1/1000000000"));
    CHECK_EQ(small("3:2147483647", 20), std::string("853 frames, 20 pictures, 3/2147483647"));
}

BINK2_TEST(y4m_cut_and_damaged_files) {
    const TestFiles files;
    const std::string header = "YUV4MPEG2 W48 H32 F10:1 Ip A1:1 C420jpeg";  // 41 bytes with its end
    const size_t frame = 2310;

    // What is left behind 3 complete frames when the next one is cut.
    const auto cut = [&](size_t left) {
        Bytes file = y4m(header, 4, frame - 6);

        file.resize(header.size() + 1 + 3 * frame + left);

        return about(files, file);
    };
    const std::string three = "3 frames, 3 pictures, 10/1";
    const std::string four = "4 frames, 3 pictures, 10/1";

    CHECK_EQ(cut(0), three);
    for (size_t left = 1; left < 6; ++left) {
        CHECK_EQ(cut(left), std::string("refused"));
    }
    for (const size_t left : {6, 7, 100, 2266, 2268}) {
        CHECK_EQ(cut(left), three);
    }
    for (const size_t left : {2269, 2300, 2309}) {
        CHECK_EQ(cut(left), four);
    }

    // Behind 1.5 seconds, damage no longer matters, and the length is still that of the whole file.
    const auto damaged = [&](size_t pictures, size_t at) {
        Bytes file = y4m(header, pictures, frame - 6);

        file[header.size() + 1 + at * frame] = 'B';

        return about(files, file);
    };
    CHECK_EQ(damaged(5, 0), std::string("refused"));
    CHECK_EQ(damaged(5, 4), std::string("refused"));
    CHECK_EQ(damaged(100, 14), std::string("refused"));
    CHECK_EQ(damaged(100, 75), std::string("100 frames, 75 pictures, 10/1"));

    // The line before a picture may have parameters, but no more than 128 bytes.
    const auto with_line = [&](const std::string& line) {
        return about(files, y4m(header, 5, frame - 6, line));
    };
    for (const std::string& line :
         {std::string("FRAME Ip"), std::string("FRAMEX"), "FRAME X" + std::string(120, 'a')}) {
        CHECK_EQ(with_line(line), std::string("5 frames, 5 pictures, 10/1"));
    }
    CHECK_EQ(with_line("FRAME X" + std::string(121, 'a')), std::string("refused"));
    CHECK_EQ(
        about(files, y4m(header, 100, frame - 6, "FRAME Xabcdefghijklmnopqrstuvwxyz")),
        std::string("100 frames, 100 pictures, 10/1"));

    // A zero ends a line, too, but what follows it is already the picture or the next line.
    const auto ending = [&](const std::string& end_of_header, const std::string& line) {
        Bytes file;

        put(file, header + end_of_header);
        for (int i = 0; i < 5; ++i) {
            put(file, line);
            file.insert(file.end(), frame - 6, 100);
        }

        return about(files, file);
    };
    const std::string zero(1, '\0');

    CHECK_EQ(ending("\n", "FRAME\n"), std::string("5 frames, 5 pictures, 10/1"));
    CHECK_EQ(ending(zero, "FRAME\n"), std::string("5 frames, 5 pictures, 10/1"));
    CHECK_EQ(ending(zero + "\n", "FRAME\n"), std::string("refused"));
    CHECK_EQ(ending("\n", "FRAME" + zero), std::string("refused"));  // no end of the line is near
    CHECK_EQ(ending("\n", "FRAME" + zero + "\n"), std::string("refused"));

    CHECK_EQ(about(files, Bytes(200, 'x')), std::string("refused"));
    CHECK_EQ(about(files, y4m(header + std::string(20, ' '), 0, 0)), std::string("refused"));
    CHECK(!Y4mFile::open(files.path("missing.y4m")).has_value());
}

BINK2_TEST(y4m_pixels) {
    const TestFiles files;
    constexpr uint32_t kWidth = 10;
    constexpr uint32_t kHeight = 6;
    const auto read = [&](const Bytes& bytes, size_t index) {
        auto file = Y4mFile::open(files.write("t.y4m", bytes));

        return file ? file->read_picture(index).value_or(Bytes{}) : Bytes{};
    };
    const std::string header = "YUV4MPEG2 W10 H6 F10:1 A1:1 Ip ";

    const Bytes half = y4m(header + "C420", 2, 90);
    const uint8_t* const half_planes = half.data() + half.size() - 90;
    Bytes expected(size_t{4} * kWidth * kHeight);

    bink2::convert_i420_to_bgra_rad(
        half_planes,
        half_planes + 60,
        half_planes + 75,
        kWidth,
        kHeight,
        kWidth,
        5,
        expected.data(),
        4 * kWidth);
    CHECK(read(half, 1) == expected);
    CHECK(read(half, 0) != expected);

    const Bytes rows = y4m(header + "C422", 2, 120);
    const uint8_t* const row_planes = rows.data() + rows.size() - 120;
    Bytes packed;

    for (size_t i = 0; i < 30; ++i) {
        packed.push_back(row_planes[2 * i]);
        packed.push_back(row_planes[60 + i]);
        packed.push_back(row_planes[2 * i + 1]);
        packed.push_back(row_planes[90 + i]);
    }

    bink2::convert_packed422_to_bgra_rad(
        packed.data(),
        20,
        false,
        kWidth,
        kHeight,
        expected.data(),
        4 * kWidth);
    CHECK(read(rows, 1) == expected);

    const Bytes full = y4m(header + "C444alpha", 1, 240);
    const uint8_t* const alpha = full.data() + full.size() - 60;
    const Bytes pixels = read(full, 0);

    CHECK_EQ(pixels.size(), size_t{240});
    for (size_t i = 0; i < 60; ++i) {
        CHECK_EQ(pixels[4 * i + 3], alpha[i]);
    }

    // GStreamer keeps the last row of 4:2:2 and 4:4:4, so the first picture with a single row
    // stays.
    const auto row = [&](const std::string& layout, size_t bytes, size_t index) {
        return read(y4m("YUV4MPEG2 W64 H1 F10:1 " + layout, 3, bytes), index);
    };
    CHECK(row("C422", 128, 2) == row("C422", 128, 0));
    CHECK(row("C444alpha", 256, 2) == row("C444alpha", 256, 0));
    CHECK(row("C420", 128, 2) != row("C420", 128, 0));
}

BINK2_TEST(y4m_clip_repeats_the_last_picture) {
    const TestFiles files;
    const auto clip = bink2::open_clip(
        files.write("t.y4m", y4m("YUV4MPEG2 W4 H4 F10:1 Ip A1:1 C420jpeg", 4, 24)));

    CHECK(clip.has_value());
    CHECK_EQ((*clip)->info().frame_count, 5u);

    const auto pixels = [&](uint32_t frame) {
        const auto picture = (*clip)->read(frame);

        return picture ? picture->bgra : Bytes{};
    };
    CHECK(pixels(4).empty());  // nothing was read before
    const Bytes second = pixels(1);
    CHECK(!second.empty());
    CHECK(pixels(4) == second);
    CHECK(pixels(3) != second);
    CHECK(pixels(4) == pixels(3));
}
