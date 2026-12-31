#include "support/test_harness.hpp"
#include "bink2/core/bitstream.hpp"
#include "bink2/core/io.hpp"
#include "bink2/core/memory.hpp"
#include "bink2/video/subtitles.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

BINK2_TEST(bitstream_lsb_words_and_alignment) {
    bink2_test::BitWriter bw;
    bw.write_bits(0b10110, 5);
    bw.write_bits(0x1234567, 25);
    bw.write_bits(0xDEAD, 16);
    bw.write_bits(0xBEEF, 16);
    bw.write_bits(7, 3);
    auto data = bw.finish();

    bink2::BitReader br(data);
    CHECK_EQ(br.peek_bits(5), 0b10110u);
    CHECK_EQ(br.read_bits(5), 0b10110u);
    CHECK_EQ(br.read_bits(25), 0x1234567u);
    CHECK_EQ(br.read_bits(16), 0xDEADu);
    CHECK_EQ(br.read_bits(16), 0xBEEFu);
    CHECK_EQ(br.read_bits(3), 7u);
    br.align32();
    CHECK_EQ(br.aligned_offset32(), data.size());

    // Reading past EOF safely yields zero.
    CHECK_EQ(br.read_bits(17), 0u);
}

BINK2_TEST(rle_bit_decode_raw_and_compressed) {
    // 1. Raw mode (leading 0 bit)
    {
        bink2_test::BitWriter bw;
        bw.write_bit(0);  // raw

        const uint32_t pattern = 0b10110010101u;
        bw.write_bits(pattern, 11);
        auto data = bw.finish();

        bink2::BitReader br(data);
        uint8_t out[4]{};
        bink2::rle_bit_decode(out, 0, br, 11);

        const uint32_t got = static_cast<uint32_t>(out[0]) | (static_cast<uint32_t>(out[1]) << 8);
        CHECK_EQ(got, pattern);
    }

    // 2. RLE mode: run of 10 ones, then literal switch (0) + 4 raw bits (1010), then run of 5 zeros
    {
        bink2_test::BitWriter bw;
        bw.write_bit(1);  // RLE mode

        // rem=19 -> nb=5, prev_mode=0 -> min_run=7
        bw.write_bit(1);      // Run
        bw.write_bit(1);      // bit = 1
        bw.write_bits(3, 5);  // extra = 3 -> total run = 10, rem=9, prev_mode=3 (non-max run)

        // Literal: prev_mode==3 -> switches to 0 automatically + up to 4 raw bits
        bw.write_bit(0);           // Literal
        bw.write_bits(0b1010, 4);  // bits: 0 (switched), 0, 1, 0, 1 -> rem=4, prev_mode=2

        // Remaining 4 bits: rem=4 -> nb=4, prev_mode=2 -> min_run=6 -> clamped to 4!
        bw.write_bit(1);  // Run
        bw.write_bit(0);  // bit = 0 (fills remaining 4 bits)
        auto data = bw.finish();

        bink2::BitReader br(data);
        uint8_t out[4]{};
        bink2::rle_bit_decode(out, 0, br, 19);

        // Expected bits 0..18: [1x10, 0, 0, 1, 0, 1, 0, 0, 0, 0]
        for (int i = 0; i < 10; ++i) {
            CHECK_EQ((out[i >> 3] >> (i & 7)) & 1, 1);
        }

        const int exp_tail[9] = {0, 0, 1, 0, 1, 0, 0, 0, 0};
        for (int i = 0; i < 9; ++i) {
            const int bit_i = 10 + i;
            CHECK_EQ((out[bit_i >> 3] >> (bit_i & 7)) & 1, exp_tail[i]);
        }
    }
}

BINK2_TEST(memory_batch_allocator_and_alignment) {
    void* p = bink2::util_malloc(1024);
    CHECK(p != nullptr);
    CHECK_EQ(reinterpret_cast<uintptr_t>(p) % 32u, 0u);
    bink2::util_free(p);

    bink2::BatchAllocator batch;
    void* a = nullptr;
    void* b = nullptr;
    void* c = nullptr;

    batch.push(&a, 100);
    batch.push(&b, 256);
    batch.push(&c, 512);
    const uint64_t total = batch.queued_bytes();
    CHECK(total >= 100 + 256 + 512);

    auto mem = batch.commit(0);
    CHECK(mem != nullptr);
    CHECK(a != nullptr && b != nullptr && c != nullptr);
    CHECK_EQ(reinterpret_cast<uintptr_t>(a) % 32u, 0u);
    CHECK_EQ(reinterpret_cast<uintptr_t>(b) % 32u, 0u);
    CHECK_EQ(reinterpret_cast<uintptr_t>(c) % 32u, 0u);
    CHECK(static_cast<uint8_t*>(b) >= static_cast<uint8_t*>(a) + 100);
    CHECK(static_cast<uint8_t*>(c) >= static_cast<uint8_t*>(b) + 256);
}

BINK2_TEST(subtitles_srt_parse_sort_overlap_and_bom) {
    // UTF-8 BOM + out-of-order cues + overlapping cues
    std::string srt = "\xEF\xBB\xBF"
                      "2\r\n00:00:02,000 --> 00:00:05,000\r\nSecond line\r\n\r\n"
                      "1\r\n00:00:01,500 --> 00:00:03,500\r\nFirst line\r\nline 2\r\n\r\n";

    bink2::SubtitleTrack track;
    auto r = track.load_from_memory(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(srt.data()), srt.size()));
    CHECK(r.has_value());
    CHECK_EQ(track.count(), 2u);
    CHECK(track.encoding() == bink2::SubtitleEncoding::Utf8);

    // Should be sorted by start_ms!
    auto c0 = track.by_index(0);
    auto c1 = track.by_index(1);
    CHECK(c0.has_value() && c1.has_value());
    CHECK_EQ(c0->start_ms, 1500u);
    CHECK_EQ(c0->end_ms, 3500u);
    CHECK(c0->text.find("First line") != std::string_view::npos);
    CHECK_EQ(c1->start_ms, 2000u);
    CHECK_EQ(c1->end_ms, 5000u);

    // Overlap iteration at t = 2500 ms (both cues active!)
    int32_t ov = 0;
    auto hit0 = track.current(2500, &ov);
    CHECK(hit0.has_value());
    CHECK_EQ(hit0->start_ms, 1500u);

    auto hit1 = track.current(2500, &ov);
    CHECK(hit1.has_value());
    CHECK_EQ(hit1->start_ms, 2000u);

    auto hit2 = track.current(2500, &ov);
    CHECK(!hit2.has_value());

    // UTF-16 BOM must be rejected!
    const uint8_t utf16_bom[4] = {0xFF, 0xFE, '1', 0};
    auto r16 = track.load_from_memory(utf16_bom);
    CHECK(!r16.has_value());
}

BINK2_TEST(file_io_ring_buffer_and_seek) {
    // Create a temporary 300 KB test file and exercise FileIO ring caching + seeks.
    const std::string tmp_path = "/tmp/bink2dec_io_test.bin";
    std::vector<uint8_t> payload(300 * 1024);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
    }

    {
        std::ofstream ofs(tmp_path, std::ios::binary);
        ofs.write(
            reinterpret_cast<const char*>(payload.data()),
            static_cast<std::streamsize>(payload.size()));
    }

    bink2::FileIO fio;
    CHECK(fio.open(tmp_path, 0, bink2::OpenFlags::None).has_value());
    const uint64_t ring_sz = fio.get_buffer_size(266240);
    std::vector<uint8_t> ring_mem(static_cast<size_t>(ring_sz));
    fio.set_info(ring_mem.data(), ring_sz, payload.size(), 0);
    CHECK(fio.buf_size.load() >= 262144u);

    uint8_t hdr[64]{};
    CHECK_EQ(fio.read_header(0, hdr, sizeof(hdr)), sizeof(hdr));
    CHECK_EQ(std::memcmp(hdr, payload.data(), sizeof(hdr)), 0);

    // Idle fill + sequential frame reads + out-of-order seek
    CHECK(fio.idle() > 0);
    std::vector<uint8_t> out(4096);
    CHECK_EQ(fio.read_frame(1, 1000, out.data(), out.size()), out.size());
    CHECK_EQ(std::memcmp(out.data(), payload.data() + 1000, out.size()), 0);

    CHECK_EQ(fio.read_frame(2, 200000, out.data(), out.size()), out.size());
    CHECK_EQ(std::memcmp(out.data(), payload.data() + 200000, out.size()), 0);

    // BGIO suspend / resume
    CHECK_EQ(fio.bg_control(bink2::BGIOControl::Suspend), 1);
    CHECK_EQ(fio.idle(), 0u);
    CHECK_EQ(fio.bg_control(bink2::BGIOControl::Resume), 0);

    fio.close();
    std::remove(tmp_path.c_str());
}
