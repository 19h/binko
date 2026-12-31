// The structure of WAV files. All rules were compared with RAD.
#include "support/test_harness.hpp"
#include "bink2/audio/sound_source.hpp"

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;

void put(Bytes& out, uint64_t value, int bytes) {
    for (; bytes != 0; --bytes, value >>= 8) {
        out.push_back(static_cast<uint8_t>(value));
    }
}

Bytes chunk(const std::string& name, const Bytes& content, std::optional<uint32_t> size = {}) {
    Bytes out(name.begin(), name.end());
    put(out, size.value_or(static_cast<uint32_t>(content.size())), 4);
    out.insert(out.end(), content.begin(), content.end());

    if (content.size() % 2 != 0) {
        out.push_back(0);
    }

    return out;
}

struct Format {
    uint32_t tag{1};
    uint32_t channels{1};
    uint32_t rate{8000};
    uint32_t bits{16};

    std::optional<uint32_t> block{};
    std::optional<uint32_t> byte_rate{};
};

Bytes format(const Format& f) {
    const uint32_t block = f.block.value_or(f.channels * f.bits / 8);
    Bytes out;
    put(out, f.tag, 2);
    put(out, f.channels, 2);
    put(out, f.rate, 4);
    put(out, f.byte_rate.value_or(f.rate * block), 4);
    put(out, block, 2);
    put(out, f.bits, 2);

    return chunk("fmt ", out);
}

Bytes large_sizes(uint64_t data, size_t bytes = 28) {
    Bytes out;
    put(out, 0, 8);
    put(out, data, 8);
    out.resize(bytes);

    return chunk("ds64", out);
}

Bytes riff(std::initializer_list<Bytes> chunks, const std::string& name = "RIFF") {
    Bytes out(name.begin(), name.end());
    out.insert(out.end(), {1, 0, 0, 0, 'W', 'A', 'V', 'E'});  // The size doesn't count.
    for (const Bytes& c : chunks) {
        out.insert(out.end(), c.begin(), c.end());
    }

    return out;
}

// How many bytes of PCM a file has, or -1.
int64_t length(const Bytes& file) {
    const auto clip = bink2::read_wav(file);

    return clip ? static_cast<int64_t>(clip->total_bytes) : -1;
}

const Bytes kData(1000, 0x55);

}  // namespace

BINK2_TEST(wav_large_sizes) {
    const Bytes pcm = format({});
    const Bytes open = chunk("data", kData, UINT32_MAX);

    for (const std::string name : {"RIFF", "RF64"}) {
        CHECK_EQ(length(riff({pcm, chunk("data", kData)}, name)), 1000);
        CHECK_EQ(length(riff({pcm, open}, name)), 1000);
        CHECK_EQ(length(riff({large_sizes(600), pcm, open}, name)), 600);
        CHECK_EQ(length(riff({large_sizes(600, 16), pcm, open}, name)), 600);
        CHECK_EQ(length(riff({large_sizes(600, 15), pcm, open}, name)), 1000);
        CHECK_EQ(length(riff({large_sizes(600), large_sizes(400), pcm, open}, name)), 400);
        CHECK_EQ(length(riff({large_sizes(0), pcm, open}, name)), 1000);
        CHECK_EQ(length(riff({large_sizes(uint64_t{1} << 40), pcm, open}, name)), 1000);
        CHECK_EQ(length(riff({pcm, large_sizes(600), open}, name)), 1000);
        CHECK_EQ(length(riff({large_sizes(600), pcm, chunk("data", kData)}, name)), 1000);
    }

    CHECK_EQ(length(riff({pcm, chunk("data", kData)}, "RIFX")), -1);
}

BINK2_TEST(wav_order_of_chunks) {
    const Bytes pcm = format({});
    const Bytes data = chunk("data", kData);
    const Bytes more = chunk("data", Bytes(500));

    CHECK_EQ(length(riff({data, pcm})), -1);
    CHECK_EQ(
        length(riff({data, pcm, more})),
        500);  // The one in front of the format doesn't count.
    CHECK_EQ(length(riff({pcm, more, data})), 500);
    CHECK_EQ(length(riff({pcm, chunk("abcd", Bytes(3)), data})), 1000);
    CHECK_EQ(length(riff({pcm, format({.rate = 0}), data})), 1000);
    CHECK_EQ(length(riff({chunk("abcd", Bytes(3), 5000), pcm, data})), -1);

    // GStreamer reads A-law, and goes through the whole file. The last data counts.
    const Bytes law = format({.tag = 6, .bits = 8});

    CHECK_EQ(length(riff({law, data})), 2000);
    CHECK_EQ(length(riff({law, data, more})), 1000);
    CHECK_EQ(length(riff({law, chunk("data", {})})), -1);
    CHECK_EQ(
        length(riff({law, chunk("data", {}), chunk("abcd", Bytes(92))})),
        200);  // to the end of the file
    CHECK_EQ(length(riff({law, chunk("abcd", Bytes(3), 5000), data})), -1);
    CHECK_EQ(length(riff({law, data, chunk("LIST", Bytes(4))})), 2000);
    CHECK_EQ(length(riff({law, data, chunk("LIST", Bytes(2))})), -1);
    CHECK_EQ(length(riff({law, data, chunk("smpl", Bytes(31))})), -1);
    CHECK_EQ(length(riff({law, data, chunk("cue ", Bytes(4))})), 2000);
    CHECK_EQ(length(riff({law, data, chunk("cue ", {1, 0, 0, 0})})), -1);
    CHECK_EQ(length(riff({large_sizes(0, 23), law, data})), -1);

    // Without a decoder, a file without samples is silence that lasts for no time.
    const Bytes few_bits = format({.bits = 4, .block = 1});
    const Bytes list = chunk("LIST", Bytes(2));
    const Bytes nothing = chunk("data", {});

    CHECK_EQ(length(riff({few_bits, nothing})), 0);
    CHECK_EQ(length(riff({law, nothing})), -1);
    CHECK_EQ(length(riff({format({.tag = 3, .bits = 0, .block = 4}), chunk("data", Bytes(3))})), 0);
    CHECK_EQ(length(riff({few_bits, list, data})), 0);
    CHECK_EQ(length(riff({law, list, data})), -1);
    CHECK_EQ(length(riff({few_bits, data, list})), -1);
    CHECK_EQ(length(riff({large_sizes(500), few_bits, list, data})), -1);
    CHECK_EQ(length(riff({few_bits})), -1);
}

BINK2_TEST(wav_formats_of_gstreamer) {
    const auto of = [](const Format& f) {
        return length(riff({format(f), chunk("data", kData)}));
    };

    // The bits of A-law and mu-law don't count.
    for (const uint32_t bits : {0u, 8u, 16u}) {
        CHECK_EQ(of({.tag = 7, .bits = bits}), 2000);
    }

    CHECK_EQ(of({.tag = 6, .channels = 2, .bits = 8}), 2000);
    CHECK_EQ(of({.tag = 6, .channels = 3, .bits = 8}), -1);
    CHECK_EQ(of({.tag = 6, .rate = 7999, .bits = 8}), -1);
    CHECK_EQ(of({.tag = 6, .rate = 192000, .bits = 8}), 1998);  // 100 ns are the smallest unit
    CHECK_EQ(of({.tag = 6, .rate = 192001, .bits = 8}), -1);

    // The length follows from the bytes a second.
    CHECK_EQ(of({.tag = 6, .bits = 8, .byte_rate = 4000}), 4000);
    CHECK_EQ(of({.tag = 6, .bits = 8, .byte_rate = 8001}), -1);
    CHECK_EQ(of({.tag = 6, .bits = 8, .byte_rate = 0}), 2000);
    CHECK_EQ(
        of({.tag = 6, .bits = 8, .block = 1001, .byte_rate = 8000}),
        -1);  // not even one block

    // PCM with fewer than 8 bits plays like the size of its blocks says.
    CHECK_EQ(of({.bits = 4, .block = 1}), 1000);
    CHECK_EQ(of({.bits = 4, .block = 2}), -1);
    CHECK_EQ(of({.bits = 4, .block = 0}), -1);
    CHECK_EQ(of({.tag = 3, .bits = 0, .block = 4}), 1000);
    CHECK_EQ(of({.tag = 3, .bits = 0, .block = 4, .byte_rate = 0}), 0);  // The length is unknown.
    CHECK_EQ(of({.bits = 12, .block = 2}), -1);
    CHECK_EQ(of({.tag = 0x55, .bits = 0, .block = 1}), -1);
}

// Their decoder stops at a piece of the file without whole samples.
BINK2_TEST(wav_pieces_of_a_law) {
    const auto played = [](uint32_t block, size_t bytes) {
        const auto clip = bink2::read_wav(riff(
            {format({.tag = 6, .channels = 2, .bits = 8, .block = block, .byte_rate = 8000}),
             chunk("data", Bytes(bytes))}));

        return clip ? static_cast<int64_t>(clip->data.size() / 2) : -1;
    };

    CHECK_EQ(played(2, 5001), 5000);
    CHECK_EQ(played(1, 5001), 4096);  // The second piece has 905 bytes.
    CHECK_EQ(played(3, 5001), 0);     // The first one has 4095.
    CHECK_EQ(played(3, 3003), 0);
    CHECK_EQ(played(3, 3000), 3000);
    CHECK_EQ(played(4096, 9000), 8192);
    CHECK_EQ(played(4098, 9000), -1);
}
