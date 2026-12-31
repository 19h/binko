#include "support/test_harness.hpp"
#include "bink2/container/container_writer.hpp"
#include "bink2/video/decoder.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace {

constexpr uint8_t kReferenceBik[] = {
    0x42, 0x49, 0x4b, 0x6b, 0x98, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x68, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0xea, 0x87,
    0x39, 0x00, 0x00, 0x00, 0xa0, 0x00, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x22, 0x22, 0xc2, 0x00,
    0x00, 0x00, 0x00, 0x22, 0x10, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x60, 0x13, 0x7a, 0xcf, 0x58,
    0x85, 0x0e, 0x08, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xd8, 0x05, 0x00, 0x00, 0x00,
    0x22, 0x22, 0xc2, 0x00, 0x00, 0x00, 0x00, 0x22, 0x10, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x60,
    0x16, 0x32, 0x7e, 0x01, 0x04, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x0b, 0x00,
    0x22, 0x22, 0xc2, 0x00, 0x00, 0x00, 0x00, 0x22, 0x10, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x60,
    0x16, 0x32, 0x7e, 0x01, 0x04, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x0b, 0x00,
};

constexpr uint8_t kReferenceBk2[] = {
    0x4b, 0x42, 0x32, 0x6e, 0x54, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x10, 0x00, 0x04, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0xea, 0x87,
    0x00, 0x02, 0x03, 0x05, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x41, 0x43, 0x4d, 0x58, 0x4d, 0x00, 0x00, 0x00, 0x5c, 0x00, 0x00, 0x00, 0x00, 0xe0, 0x06, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xb0, 0x0e, 0x00, 0x30, 0x0c, 0xab, 0xd5, 0x0a,
};

}  // namespace

BINK2_TEST(container_writer_reproduces_reference_bikk_file) {
    bink2::ContainerOptions options;
    options.marker = bink2::marker::kBink1k;
    options.width = 64;
    options.height = 64;
    options.frame_rate = 15;
    options.frame_rate_div = 1;
    options.flags = 0x10;
    options.extended_header.assign(kReferenceBik + 44, kReferenceBik + 48);

    bink2::ContainerFrame frame;
    frame.keyframe = true;
    frame.video_packet.assign(kReferenceBik + 56, kReferenceBik + 160);

    const auto built = bink2::build_bink_container(options, std::span(&frame, 1));
    CHECK(built.has_value());
    CHECK_EQ(built->size(), sizeof(kReferenceBik));
    CHECK(std::equal(built->begin(), built->end(), std::begin(kReferenceBik)));
}

BINK2_TEST(container_writer_reproduces_reference_kb2n_file) {
    bink2::ContainerOptions options;
    options.marker = bink2::marker::kBink27n;
    options.width = 64;
    options.height = 64;
    options.frame_rate = 15;
    options.frame_rate_div = 1;
    options.flags = 0x00040010;  // High byte is derived from the extended header.
    options.extended_header.assign(kReferenceBk2 + 44, kReferenceBk2 + 68);

    bink2::ContainerFrame frame;
    frame.keyframe = true;
    frame.video_packet.assign(kReferenceBk2 + 76, kReferenceBk2 + 92);

    const auto built = bink2::build_bink_container(options, std::span(&frame, 1));
    CHECK(built.has_value());
    CHECK_EQ(built->size(), sizeof(kReferenceBk2));
    CHECK(std::equal(built->begin(), built->end(), std::begin(kReferenceBk2)));

    // The exact reference bytes must be accepted and decoded by the decoder.
    auto decoded = bink2::BinkDecoder::open_from_memory(*built);
    CHECK(decoded.has_value());
    CHECK_EQ((*decoded)->width(), 64u);
    CHECK_EQ((*decoded)->height(), 64u);
    CHECK_EQ((*decoded)->total_frames(), 1u);
}

BINK2_TEST(container_writer_interleaves_audio_and_pads_frames) {
    bink2::ContainerOptions options;
    options.marker = bink2::marker::kBink27n;
    options.width = 64;
    options.height = 64;
    options.frame_rate = 30;
    options.frame_rate_div = 1;
    options.extended_header = {0, 0, 0, 0};
    options.tracks = {{5, 0x8000'0000u, 7}};

    bink2::ContainerFrame f0;
    f0.keyframe = true;
    f0.audio_chunks = {{1, 2, 3}};
    f0.video_packet = {9, 8, 7, 6, 5};
    bink2::ContainerFrame f1;
    f1.video_packet = {4, 3, 2, 1};

    const std::array<bink2::ContainerFrame, 2> frames = {f0, f1};
    const auto built = bink2::build_bink_container(options, frames);
    CHECK(built.has_value());

    // Header = 44 + 4 extended + 12 track + 12 offsets = 72.
    CHECK_EQ((*built)[60], uint8_t{0x49});  // first frame offset 0x48 | key
    CHECK_EQ((*built)[64], uint8_t{0x54});  // second frame offset 84
    CHECK_EQ((*built)[72], uint8_t{3});     // audio chunk length (LE)
    CHECK_EQ((*built)[73], uint8_t{0});
    CHECK_EQ((*built)[74], uint8_t{0});
    CHECK_EQ((*built)[75], uint8_t{0});
    CHECK_EQ((*built)[76], uint8_t{1});
    CHECK_EQ((*built)[77], uint8_t{2});
    CHECK_EQ((*built)[78], uint8_t{3});
    CHECK_EQ((*built)[79], uint8_t{9});
    CHECK_EQ((*built)[83], uint8_t{5});
    CHECK_EQ((*built)[84], uint8_t{0});  // zero-length audio chunk length
    CHECK_EQ((*built)[88], uint8_t{4});
    CHECK_EQ((*built).size(), size_t{92});
}

BINK2_TEST(container_writer_header_text) {
    const std::vector<uint8_t> plain(
        std::begin(bink2::kExtendedHeaderEnd),
        std::end(bink2::kExtendedHeaderEnd));

    for (const size_t length : {size_t{0}, size_t{1}, size_t{3}, size_t{4}, size_t{7}, size_t{8}}) {
        const std::string text(length, 'x');
        std::vector<uint8_t> extended = plain;

        bink2::add_header_text(extended, text);

        // Always with at least one zero, up to a multiple of 4 bytes.
        const size_t padded = length == 0 ? 0 : (length / 4 + 1) * 4;
        CHECK_EQ(extended.size(), plain.size() + padded);
        CHECK(std::equal(plain.begin(), plain.end(), extended.begin()));
        CHECK(std::equal(text.begin(), text.end(), extended.begin() + 4));
        CHECK(
            std::all_of(
                extended.begin() + static_cast<std::ptrdiff_t>(4 + length),
                extended.end(),
                [](uint8_t v) {
                    return v == 0;
                }));
    }
}

BINK2_TEST(container_writer_rejects_inconsistent_options) {
    bink2::ContainerOptions options;
    options.marker = bink2::marker::kBink27n;
    options.width = 64;
    options.height = 64;

    bink2::ContainerFrame frame;
    frame.video_packet = {1};
    const std::array<bink2::ContainerFrame, 1> frames = {frame};

    auto bad = options;
    bad.extended_header = {1, 2, 3};  // Missing trailer / not dword aligned.
    CHECK(!bink2::build_bink_container(bad, frames).has_value());

    bad = options;
    bad.extended_header = {0, 0, 0, 0};
    bad.tracks.push_back({});
    bad.tracks.push_back({});
    auto too_many = frame;
    too_many.audio_chunks = {{}, {}, {}};
    const std::array<bink2::ContainerFrame, 1> bad_frames = {too_many};
    CHECK(!bink2::build_bink_container(bad, bad_frames).has_value());
}
