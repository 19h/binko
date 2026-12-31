// What RAD does with OpenEXR files that other programs refuse or read in another way. The
// `exr` cases of tests/encoder/oracle compare whole files with its output.
#include "support/test_files.hpp"
#include "support/test_harness.hpp"
#include "bink2/encoder/clip_source.hpp"
#include "bink2/video/frame_converter.hpp"
#include "bink2/video/input_normalize.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using bink2_test::Bytes;
using bink2_test::TestFiles;

constexpr int32_t kUint = 0;
constexpr int32_t kHalf = 1;
constexpr int32_t kFloat = 2;

struct TestChannel {
    std::string name;
    int32_t type;
    uint32_t bits;  // of all of its pixels
    int32_t sampling = 1;

    [[nodiscard]] size_t bytes() const {
        return type == kHalf ? 2 : 4;
    }
};

struct TestFile {
    int32_t width = 4;
    int32_t height = 3;
    int32_t x0 = 0;
    int32_t y0 = 0;
    std::vector<TestChannel> channels;
    int32_t tile = 0;  // width and height of the tiles

    // Changes the line number that is written in front of a line.
    std::function<int32_t(int32_t)> line_number = [](int32_t y) {
        return y;
    };
};

void put(Bytes& out, uint64_t v, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) {
        out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
}

void put_text(Bytes& out, const std::string& s) {
    out.insert(out.end(), s.begin(), s.end());
    out.push_back(0);
}

// An OpenEXR file without compression.
Bytes exr(const TestFile& f) {
    Bytes out;

    put(out, 20000630, 4);
    put(out, f.tile != 0 ? 0x202 : 2, 4);

    const auto attribute =
        [&](const std::string& name, const std::string& type, const Bytes& value) {
            put_text(out, name);
            put_text(out, type);
            put(out, value.size(), 4);
            out.insert(out.end(), value.begin(), value.end());
        };

    Bytes list;
    Bytes window;

    for (const TestChannel& c : f.channels) {
        put_text(list, c.name);
        put(list, static_cast<uint32_t>(c.type), 4);
        put(list, 0, 4);
        put(list, static_cast<uint32_t>(c.sampling), 4);
        put(list, static_cast<uint32_t>(c.sampling), 4);
    }
    list.push_back(0);

    for (const int32_t v : {f.x0, f.y0, f.x0 + f.width - 1, f.y0 + f.height - 1}) {
        put(window, static_cast<uint32_t>(v), 4);
    }

    attribute("channels", "chlist", list);
    attribute("compression", "compression", {0});
    attribute("dataWindow", "box2i", window);
    attribute("displayWindow", "box2i", window);
    attribute("lineOrder", "lineOrder", {0});
    attribute("screenWindowCenter", "v2f", Bytes(8, 0));
    attribute("screenWindowWidth", "float", {0, 0, 0x80, 0x3f});

    if (f.tile != 0) {
        Bytes size;
        put(size, static_cast<uint32_t>(f.tile), 4);
        put(size, static_cast<uint32_t>(f.tile), 4);
        size.push_back(0);
        attribute("tiles", "tiledesc", size);
    }
    out.push_back(0);

    size_t bytes_per_pixel = 0;

    for (const TestChannel& c : f.channels) {
        bytes_per_pixel += c.bytes();
    }

    const auto put_line = [&](int32_t width) {
        for (const TestChannel& c : f.channels) {
            for (int32_t x = 0; x < width; ++x) {
                put(out, c.bits, c.bytes());
            }
        }
    };

    if (f.tile != 0) {
        const auto parts = [&](int32_t whole) {
            return (whole + f.tile - 1) / f.tile;
        };
        size_t at = out.size() + static_cast<size_t>(parts(f.width) * parts(f.height)) * 8;
        const auto side = [&](int32_t i, int32_t whole) {
            return std::min(f.tile, whole - i * f.tile);
        };
        const auto size = [&](int32_t x, int32_t y) {
            return static_cast<size_t>(side(x, f.width) * side(y, f.height)) * bytes_per_pixel;
        };

        for (int32_t y = 0; y < parts(f.height); ++y) {
            for (int32_t x = 0; x < parts(f.width); ++x) {
                put(out, at, 8);
                at += 20 + size(x, y);
            }
        }

        for (int32_t y = 0; y < parts(f.height); ++y) {
            for (int32_t x = 0; x < parts(f.width); ++x) {
                for (const int32_t v : {x, y, 0, 0}) {
                    put(out, static_cast<uint32_t>(v), 4);
                }
                put(out, size(x, y), 4);
                for (int32_t line = 0; line < side(y, f.height); ++line) {
                    put_line(side(x, f.width));
                }
            }
        }

        return out;
    }

    const size_t line_bytes = bytes_per_pixel * static_cast<size_t>(f.width);
    size_t at = out.size() + static_cast<size_t>(f.height) * 8;

    for (int32_t y = 0; y < f.height; ++y, at += 8 + line_bytes) {
        put(out, at, 8);
    }
    for (int32_t y = 0; y < f.height; ++y) {
        put(out, static_cast<uint32_t>(f.line_number(f.y0 + y)), 4);
        put(out, line_bytes, 4);
        put_line(f.width);
    }

    return out;
}

// A picture without size if the file is refused.
bink2::RadExrImage read(const Bytes& file) {
    bink2::RadExrImage image;

    if (!bink2::rad_parse_exr(file.data(), file.size(), image)) {
        return {};
    }

    return image;
}

constexpr uint32_t kHalfOne = 0x3c00;
constexpr uint32_t kHalfTwo = 0x4000;
constexpr uint32_t kHalfHalf = 0x3800;

std::vector<TestChannel> halves(uint32_t blue, uint32_t green, uint32_t red) {
    return {{"B", kHalf, blue}, {"G", kHalf, green}, {"R", kHalf, red}};
}

bink2::Picture picture_of(const Bytes& file) {
    bink2::Picture picture;

    picture.exr = read(file);
    picture.width = picture.exr->width;
    picture.height = picture.exr->height;

    return picture;
}

}  // namespace

BINK2_TEST(exr_lines_with_wrong_numbers) {
    // Lines in front of the picture and right behind it are left out. The rows stay as they were.
    TestFile f;
    f.channels = halves(kHalfOne, kHalfTwo, kHalfHalf);
    f.y0 = 10;
    f.line_number = [](int32_t y) {
        return y == 11 ? 9 : y == 12 ? 13 : y;
    };
    auto image = read(exr(f));

    CHECK(image.is_loaded);
    CHECK((image.has_row == std::vector<uint8_t>{1, 0, 0}));
    CHECK_EQ(image.rgba[0], 0.5f);
    CHECK_EQ(image.rgba[1], 2.0f);
    CHECK_EQ(image.rgba[2], 1.0f);
    CHECK_EQ(image.rgba[3], 1.0f);
    CHECK_EQ(image.rgba[4 * 4], 0.0f);

    // One more is an access violation in RAD, which ends the reading. What was read before stays.
    f.line_number = [](int32_t y) {
        return y == 11 ? 14 : y;
    };
    image = read(exr(f));

    CHECK(!image.is_loaded);
    CHECK((image.has_row == std::vector<uint8_t>{1, 0, 0}));

    // With other channels than halves, all rows first go to planes and none is seen.
    f.channels[0].type = kFloat;
    image = read(exr(f));

    CHECK(!image.is_loaded);
    CHECK(image.has_row.empty());

    // A line that is there twice and one that is missing.
    f.channels = halves(kHalfOne, kHalfTwo, kHalfHalf);
    f.line_number = [](int32_t y) {
        return y == 12 ? 11 : y;
    };
    image = read(exr(f));

    CHECK(image.is_loaded);
    CHECK((image.has_row == std::vector<uint8_t>{1, 1, 0}));
}

BINK2_TEST(exr_files_that_end_early) {
    TestFile f;
    f.channels = halves(kHalfOne, kHalfTwo, kHalfHalf);
    const Bytes whole = exr(f);

    // The last line has lost its end. RAD reads on behind the file.
    Bytes cut = whole;
    cut.resize(cut.size() - 5);
    auto image = read(cut);

    CHECK(image.is_loaded);
    CHECK(image.has_unknown_pixels);
    CHECK_EQ(image.rgba[0], 0.5f);

    // An offset is behind the end of the file: no pixel is read at all.
    cut.resize(whole.size() - (8 + 4 * 6));
    image = read(cut);

    CHECK(!image.is_loaded);
    CHECK(image.has_row.empty());
    CHECK_EQ(image.width, 4u);

    // A table of offsets with a zero is made anew.
    const size_t table = whole.size() - 3 * (8 + 4 * 6) - 3 * 8;
    Bytes zero = whole;
    std::fill_n(zero.begin() + static_cast<ptrdiff_t>(table) + 8, 8, uint8_t{0});
    image = read(zero);

    CHECK(image.is_loaded);
    CHECK(image.has_row.empty());
    CHECK(!image.has_unknown_pixels);
    CHECK((image.rgba == read(whole).rgba));
}

BINK2_TEST(exr_types_of_channels) {
    // The type of the first channel counts for all of them, except for the size of their planes.
    TestFile f;
    f.channels = {
        {"B", kFloat, std::bit_cast<uint32_t>(0.25f)},
        {"G", kUint, std::bit_cast<uint32_t>(0.75f)},
        {"R", kFloat, std::bit_cast<uint32_t>(3.0f)}};
    auto image = read(exr(f));

    CHECK(image.is_loaded);
    CHECK_EQ(image.rgba[0], 3.0f);
    CHECK_EQ(image.rgba[1], 0.75f);
    CHECK_EQ(image.rgba[2], 0.25f);
    CHECK(!image.has_unknown_pixels);

    // Halves that are read as floats: two of them for a pixel, and the end lies behind the plane.
    f.channels[2] = {"R", kHalf, kHalfOne};
    image = read(exr(f));

    CHECK(image.is_loaded);
    CHECK_EQ(image.rgba[0], std::bit_cast<float>(uint32_t{0x3c003c00}));
    CHECK(image.has_unknown_pixels);

    // Floats that are read as halves: the lower half of the first pixel is the first value.
    f.channels = {
        {"B", kHalf, kHalfOne},
        {"G", kHalf, kHalfOne},
        {"R", kFloat, kHalfTwo << 16 | kHalfHalf}};
    image = read(exr(f));

    CHECK_EQ(image.rgba[0], 0.5f);
    CHECK_EQ(image.rgba[4], 2.0f);
    CHECK_EQ(image.rgba[8], 0.5f);
}

BINK2_TEST(exr_names_of_channels) {
    // Of two channels with a name, the last one counts. Others don't matter.
    TestFile f;
    f.channels = {
        {"B", kHalf, kHalfOne},
        {"G", kHalf, kHalfTwo},
        {"R", kHalf, kHalfHalf},
        {"R", kHalf, kHalfTwo},
        {"r", kHalf, kHalfOne},
        {"left.R", kHalf, kHalfOne}};
    auto image = read(exr(f));

    CHECK(image.is_loaded);
    CHECK(!image.has_alpha);
    CHECK_EQ(image.rgba[0], 2.0f);

    // Without one of the colours, nothing is loaded.
    f.channels.erase(f.channels.begin());
    image = read(exr(f));

    CHECK(!image.is_loaded);

    // Sampling isn't looked at, but such files take the way of the planes.
    f.channels = halves(kHalfOne, kHalfTwo, kHalfHalf);
    for (TestChannel& c : f.channels) {
        c.sampling = 2;
    }
    image = read(exr(f));

    CHECK(image.is_loaded);
    CHECK_EQ(image.rgba[1], 2.0f);
}

BINK2_TEST(exr_tiles) {
    TestFile f;
    f.channels = halves(kHalfOne, kHalfTwo, kHalfHalf);
    f.tile = 4;
    auto image = read(exr(f));  // one tile for 4x3 pixels

    CHECK(image.is_loaded);
    CHECK(!image.has_unknown_pixels);
    for (size_t i = 0; i < 12; ++i) {
        CHECK_EQ(image.rgba[4 * i + 1], 2.0f);
    }

    f.tile = 2;
    image = read(exr(f));

    CHECK(!image.is_loaded);
    for (const float v : image.rgba) {
        CHECK_EQ(v, 0.0f);
    }
}

BINK2_TEST(exr_pictures_show_older_ones) {
    // RAD uses the memory of a picture again for one of the next, and where a file gives no
    // pixels, that is what it shows: the picture 33 places before, or in the second pass, the
    // last one of the first pass for the second picture.
    const TestFiles files;
    constexpr uint32_t kPictures = 40;

    for (uint32_t i = 0; i < kPictures; ++i) {
        TestFile f;
        f.channels = halves(0, 0, 0x3000 + 16 * i);
        if (i == 1 || i == 20 || i == 37) {
            f.channels[0].name = "X";
        }
        files.write("f" + std::to_string(100 + i) + ".exr", exr(f));
    }

    auto clip = bink2::open_clip(files.path("f???.exr") + "*100-" + std::to_string(99 + kPictures));

    CHECK(clip.has_value());
    if (!clip) {
        return;
    }
    CHECK_EQ((*clip)->info().frame_count, kPictures);

    const auto level_of = [&](uint32_t index) {
        return read(exr({.channels = halves(0, 0, static_cast<uint16_t>(0x3000 + 16 * index))}))
            .rgba[0];
    };

    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t i = 0; i < kPictures; ++i) {
            auto picture = (*clip)->read(i);
            CHECK(picture.has_value());
            if (!picture) {
                return;
            }

            const bool is_bad = i == 1 || i == 20 || i == 37;
            CHECK_EQ(picture->is_damaged, is_bad);
            CHECK_EQ(picture->older != nullptr, i == 37 || (pass == 1 && i == 1));
            if (picture->older) {
                CHECK_EQ(picture->older->exr->rgba[0], level_of(i == 37 ? 4 : 39));
            }
        }
        (*clip)->start_second_pass();
    }

    // The pictures that aren't used count as well, but not those before the first one.
    for (const uint32_t first : {0u, 2u, 3u}) {
        for (uint32_t i = first; i < kPictures; i = i == first + 1 ? 36 : i + 1) {
            auto picture = (*clip)->read(i);
            CHECK(picture.has_value());
            if (!picture) {
                return;
            }

            CHECK_EQ(picture->older != nullptr, (i == 37 && first != 3) || (i == 1 && first == 0));
            if (picture->older) {
                CHECK_EQ(picture->older->exr->rgba[0], level_of(i == 37 ? 4 : 39));
            }
        }
        (*clip)->start_second_pass();
    }
}

BINK2_TEST(exr_missing_rows_show_the_older_picture) {
    TestFile f;
    f.channels = halves(kHalfHalf, kHalfHalf, kHalfHalf);
    const Bytes bright = exr(f);
    f.channels = halves(0x3000, 0x3000, 0x3000);
    const Bytes dark = exr(f);
    f.line_number = [](int32_t y) {
        return y == 1 ? 3 : y;
    };  // the second line is lost
    const Bytes gap = exr(f);

    bink2::ClipInfo info;
    info.width = 4;
    info.height = 3;
    info.frame_count = 1;
    info.is_float = info.is_hdr = true;

    const auto luma = [&](bink2::Picture picture) {
        bink2::FrameConverter converter(info, 0, {});
        const auto view = converter.convert(std::move(picture), 0, false);

        return std::vector<int>{
            view.y.data[0],
            view.y.data[view.y.stride],
            view.y.data[2 * view.y.stride]};
    };

    f = {};
    f.channels = halves(0, 0, 0);
    const int light = luma(picture_of(bright))[0];
    const int shade = luma(picture_of(dark))[0];
    const int black = luma(picture_of(exr(f)))[0];

    CHECK(light > shade);
    CHECK(shade > black);
    CHECK((luma(picture_of(gap)) == std::vector<int>{shade, black, shade}));

    bink2::Picture picture = picture_of(gap);
    picture.older = std::make_shared<bink2::Picture>(picture_of(bright));

    CHECK((luma(std::move(picture)) == std::vector<int>{shade, light, shade}));
}

BINK2_TEST(exr_special_values_become_bytes) {
    // Not a number is black and has no alpha. In HDR, alpha is a whole number of 32 bits
    // before it is limited to 255, and what doesn't fit becomes 0.
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float kInfinity = std::numeric_limits<float>::infinity();
    const auto bytes = [](float colour, float alpha) {
        const float pixel[4] = {colour, colour, colour, alpha};
        std::array<uint8_t, 4> bgra{};
        bink2::RadSdrFloatConvertOptions options;

        options.has_alpha = true;
        options.skip_color_matrix = true;  // infinity minus infinity isn't a number
        bink2::rad_convert_float_rgb_to_bgra8(pixel, 1, 1, 4, bgra.data(), 4, options);

        return bgra;
    };

    CHECK((bytes(kNaN, kNaN) == std::array<uint8_t, 4>{0, 0, 0, 0}));
    CHECK((bytes(kInfinity, kInfinity) == std::array<uint8_t, 4>{255, 255, 255, 255}));
    CHECK((bytes(-kInfinity, -kInfinity) == std::array<uint8_t, 4>{0, 0, 0, 0}));

    const auto hdr_alpha = [](float alpha) {
        const float pixel[4] = {0.5f, 0.5f, 0.5f, alpha};
        uint8_t y = 0;
        uint8_t h = 0;
        uint8_t cr = 0;
        uint8_t cb = 0;
        uint8_t a = 1;
        bink2::RadHdrConvertOptions options;

        options.nits = 1000;
        options.has_alpha = true;
        bink2::rad_convert_float_rgb_to_hdr(pixel, 1, 1, 4, &y, &cr, &cb, &a, &h, 1, 1, options);

        return int{a};
    };

    CHECK_EQ(hdr_alpha(8000000.0f), 255);  // times 255: just below 2^31
    CHECK_EQ(hdr_alpha(9000000.0f), 0);
    CHECK_EQ(hdr_alpha(kInfinity), 0);
    CHECK_EQ(hdr_alpha(-kInfinity), 0);
    CHECK_EQ(hdr_alpha(kNaN), 0);
}

BINK2_TEST(exr_infinite_values_spread_like_in_rad) {
    // For every output, the scaler reads as many pixels as for the one with the most weights.
    // The others weigh nothing, but zero times infinity isn't zero.
    constexpr uint32_t kFrom = 9;
    constexpr uint32_t kTo = 5;
    std::vector<float> from(kFrom * 4, 0.5f);
    std::vector<float> to(kTo * 4);

    from[4 * 6] = std::numeric_limits<float>::infinity();
    int32_t alpha_state = 0;
    bink2::rad_resize_float(
        from.data(),
        kFrom,
        1,
        kFrom * 4,
        to.data(),
        kTo,
        1,
        kTo * 4,
        false,
        false,
        alpha_state);

    CHECK(std::isnan(to[0]));  // reads the pixels 0 to 7, but uses only 0 to 4
    CHECK(!std::isfinite(to[4 * (kTo - 1)]));
    for (size_t i = 0; i < kTo; ++i) {
        CHECK(std::fabs(to[4 * i + 1] - 0.5f) < 1e-6f);
    }

    // The filter against noise takes what isn't a number for the darkest one.
    std::vector<float> noisy(2 * 2 * 4, 0.25f);
    bink2::RadTemporalDenoiseState state;

    bink2::rad_apply_temporal_denoise_float(
        noisy.data(),
        2,
        2,
        8,
        0.1f,
        false,
        alpha_state,
        state,
        false);

    noisy[0] = std::numeric_limits<float>::quiet_NaN();
    bink2::rad_apply_temporal_denoise_float(
        noisy.data(),
        2,
        2,
        8,
        0.1f,
        false,
        alpha_state,
        state,
        false);

    CHECK(std::isnan(noisy[0]));
    CHECK_EQ(noisy[4], 0.25f);
}
