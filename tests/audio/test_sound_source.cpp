#include "support/test_harness.hpp"
#include "bink2/video/frame_list.hpp"
#include "bink2/audio/sound_source.hpp"

#include <cmath>
#include <cstring>
#include <vector>

using namespace bink2;

namespace {

SoundClip clip16(uint32_t rate, uint32_t channels, const std::vector<int16_t>& pcm) {
    SoundClip clip;
    clip.rate = rate;
    clip.channels = channels;
    clip.bits = 16;
    clip.data.resize(pcm.size() * 2);

    if (!pcm.empty()) {
        std::memcpy(clip.data.data(), pcm.data(), clip.data.size());
    }

    clip.total_bytes = clip.data.size();

    return clip;
}

std::vector<int16_t> ramp(size_t n) {
    std::vector<int16_t> out(n);

    for (size_t i = 0; i < n; ++i) {
        out[i] = static_cast<int16_t>(i + 1);
    }

    return out;
}

std::vector<uint8_t> wav(
    uint16_t format,
    uint16_t channels,
    uint32_t rate,
    uint16_t bits,
    const std::vector<uint8_t>& data) {
    std::vector<uint8_t> out;
    const auto text = [&](const char* t) {
        out.insert(out.end(), t, t + 4);
    };
    const auto put = [&](uint32_t v, size_t n) {
        while (n-- != 0) {
            out.push_back(static_cast<uint8_t>(v));
            v >>= 8;
        }
    };

    text("RIFF");
    put(static_cast<uint32_t>(data.size() + 36), 4);
    text("WAVE");

    text("fmt ");
    put(16, 4);
    put(format, 2);
    put(channels, 2);
    put(rate, 4);
    put(rate * channels * bits / 8u, 4);
    put(channels * bits / 8u, 2);
    put(bits, 2);

    text("data");
    put(static_cast<uint32_t>(data.size()), 4);
    out.insert(out.end(), data.begin(), data.end());

    return out;
}

}  // namespace

BINK2_TEST(sound_source_wav_formats) {
    const auto first = [](uint16_t format, uint16_t bits, const std::vector<uint8_t>& data) {
        const auto clip = read_wav(wav(format, 1, 8000, bits, data));
        if (!clip) {
            return -99999;
        }

        const auto track = make_sound_track(*clip, {});

        return track && !track->pcm.empty() ? int{track->pcm[0]} : -99999;
    };

    CHECK_EQ(first(1, 8, {0x80}), 0);
    CHECK_EQ(first(1, 8, {0xFF}), 127 * 256);
    CHECK_EQ(first(1, 16, {0x34, 0x12}), 0x1234);
    CHECK_EQ(first(1, 24, {0x80, 0x01, 0x00}), 2);  // 1.5 rounds to even
    CHECK_EQ(first(1, 24, {0x80, 0x02, 0x00}), 2);  // 2.5 too
    CHECK_EQ(first(1, 32, {0, 0, 0xFE, 0xFF}), -2);
    CHECK_EQ(first(3, 32, {0, 0, 0x80, 0xBF}), -32767);
    CHECK_EQ(first(3, 64, {0, 0, 0, 0, 0, 0, 0xF0, 0x3F}), 32767);
    CHECK_EQ(first(1, 12, {0, 0, 0}), -99999);
    CHECK_EQ(first(2, 4, {0, 0, 0}), -99999);
}

BINK2_TEST(sound_source_wav_truncated) {
    const auto whole = wav(1, 2, 8000, 16, std::vector<uint8_t>(64, 1));

    for (size_t n = 0; n < whole.size(); ++n) {
        const auto clip = read_wav(std::span(whole).first(n));
        if (!clip) {
            continue;
        }

        CHECK_EQ(clip->total_bytes, uint64_t{n - 44});
        CHECK_EQ(make_sound_track(*clip, {})->samples(), (n - 44) / 4);
    }
}

BINK2_TEST(sound_source_raw_types) {
    const std::vector<uint8_t> file = {1, 2, 3, 4, 5, 6, 7, 8};
    const auto type = [&](uint32_t t) {
        return *read_raw_sound(file, t, 8000, 2);
    };

    CHECK_EQ(type(1).block_bytes(), 1u);
    CHECK_EQ(type(2).block_bytes(), 2u);
    CHECK_EQ(type(3).block_bytes(), 2u);
    CHECK_EQ(type(4).block_bytes(), 4u);
    CHECK_EQ(type(5).block_bytes(), 1u);
    CHECK_EQ(type(4).channels, 2u);
    CHECK_EQ(type(1).samples(), 6u);
    CHECK_EQ(
        read_raw_sound(file, 1, 8000, 100)->samples(),
        1u);  // a skip past the end leaves one byte
    CHECK(!read_raw_sound(file, 6, 8000, 0).has_value());
    CHECK(!read_raw_sound(file, 1, 0, 0).has_value());
}

BINK2_TEST(sound_source_ranges) {
    const auto ranges = [](const char* text, int32_t frames, uint64_t samples) {
        std::vector<uint64_t> flat;
        for (const auto& r : FrameList::parse(text)->sample_ranges(frames, 10, 1, 100, samples)) {
            flat.push_back(r.begin);
            flat.push_back(r.end);
        }

        return flat;
    };

    using V = std::vector<uint64_t>;

    CHECK(ranges("", 5, 1000) == V({0, 50}));  // no more than the picture lasts
    CHECK(ranges("", 5, 33) == V({0, 33}));
    CHECK(ranges("(2)", 5, 1000) == V({10, 20}));
    CHECK(ranges("(4;1-2)", 5, 1000) == V({0, 20, 30, 40}));
    CHECK(ranges("(1-2;3)", 5, 1000) == V({0, 30}));
    CHECK(ranges("(t0.25)", 5, 1000) == V({25, 35}));
    CHECK(ranges("(t0.05-t0.31)", 5, 1000) == V({5, 31}));
    CHECK(ranges("(te0.2-e)", 5, 1000) == V({30, 50}));
    CHECK(ranges("(5)", 5, 40).empty());

    const auto pcm = ramp(100);
    SoundTrackOptions options;
    options.ranges = {{10, 12}, {40, 41}};
    CHECK(
        make_sound_track(clip16(8000, 1, pcm), options)->pcm == std::vector<int16_t>({11, 12, 41}));
    options.ranges = std::vector<SampleRange>{};
    CHECK(make_sound_track(clip16(8000, 1, pcm), options)->pcm.empty());
}

BINK2_TEST(sound_source_missing_data_is_silent) {
    SoundClip clip = clip16(8000, 1, ramp(10));
    clip.total_bytes = 300 * 2;
    clip.buffer_bytes = 0x10000;
    clip.silence_bytes = 128;

    const auto track = make_sound_track(clip, {});

    CHECK_EQ(track->samples(), 300u);
    CHECK_EQ(int{track->pcm[9]}, 10);
    CHECK_EQ(int{track->pcm[10]}, 0);
    CHECK_EQ(int{track->pcm[299]}, 0);
}

BINK2_TEST(sound_source_floats) {
    // Values that aren't numbers become -32768, but 0 where fewer than eight of a request are left.
    const float nan = std::nanf("");
    const float infinity = HUGE_VALF;
    const std::vector<float>
        values{0.5f, nan, 2.0f, -2.0f, infinity, -infinity, 1e-40f, nan, -nan, 1.0f};

    SoundClip clip;
    clip.rate = 8000;
    clip.channels = 1;
    clip.bits = 32;
    clip.is_float = true;
    clip.data.resize(values.size() * sizeof(float));
    std::memcpy(clip.data.data(), values.data(), clip.data.size());
    clip.total_bytes = clip.data.size();

    auto track = *make_sound_track(clip, {});
    const auto read = [&track](uint64_t at, size_t count) {
        std::vector<int16_t> out(count, 99);
        out.resize(track.read(at, out));

        return out;
    };

    CHECK(
        read(0, 16)
        == std::vector<int16_t>(
            {16384, -32768, 32767, -32768, 32767, -32768, 0, -32768, 0, 32767}));
    CHECK(read(0, 3) == std::vector<int16_t>({16384, 0, 32767}));
    CHECK(
        read(1, 9)
        == std::vector<int16_t>({-32768, 32767, -32768, 32767, -32768, 0, -32768, -32768, 32767}));
    track.offset = -3;  // silence comes first, and the request to the file is shorter
    CHECK(read(0, 8) == std::vector<int16_t>({0, 0, 0, 16384, 0, 32767, -32768, 32767}));
}

BINK2_TEST(sound_source_surround_tracks) {
    const auto tracks = [](uint32_t channels, uint32_t first) {
        return sound_track_channels(clip16(8000, channels, {}), first);
    };

    CHECK(tracks(2, 0) == std::vector<uint32_t>({0}));
    CHECK(tracks(6, 0) == std::vector<uint32_t>({0, 1, 2, 3, 4, 5}));
    CHECK(tracks(8, 2) == std::vector<uint32_t>({2, 3, 4, 5, 6, 7}));
    CHECK(tracks(6, 1) == std::vector<uint32_t>({1}));
    CHECK(tracks(6, 6).empty());
    CHECK(tracks(6, UINT32_MAX).empty());
    CHECK(tracks(5, 6) == std::vector<uint32_t>({6}));

    const auto clip = clip16(8000, 6, ramp(12));
    SoundTrackOptions options;
    options.channel = 4;
    CHECK(make_sound_track(clip, options)->pcm == std::vector<int16_t>({5, 11}));
    options.channel = 6;
    CHECK(!make_sound_track(clip, options).has_value());

    // The place in the block has 32 bits, which some huge numbers wrap around.
    CHECK(tracks(6, 0x80000000u) == std::vector<uint32_t>({0x80000000u}));
    CHECK(tracks(6, 0x10000006u).empty());
    options.channel = 0x10000004u;
    CHECK(make_sound_track(clip, options)->pcm == std::vector<int16_t>({5, 11}));

    // Any other count keeps the first two channels.
    CHECK(
        make_sound_track(clip16(8000, 4, ramp(8)), {})->pcm == std::vector<int16_t>({1, 2, 5, 6}));
}

BINK2_TEST(sound_source_resample_length) {
    for (const uint32_t rate : {8000u, 11025u, 22050u, 44100u, 48000u}) {
        for (const size_t n : {1u, 2u, 5u, 100u, 40000u}) {
            const uint64_t step = ((uint64_t{22050} << 23) + (rate >> 1)) / rate;
            const uint64_t expected = rate == 22050 ? n : ((uint64_t{n} << 23) + step - 1) / step;

            SoundTrackOptions options;
            options.rate = rate;
            const auto track =
                make_sound_track(clip16(22050, 2, std::vector<int16_t>(n * 2, 1000)), options);

            CHECK_EQ(track->samples(), expected);
            CHECK_EQ(track->rate, rate);
            if (n == 40000) {
                CHECK(std::abs(track->pcm[2 * (expected / 2)] - 1000) <= 1);
            }
        }
    }

    SoundTrackOptions options;
    options.rate = 100;

    CHECK(!make_sound_track(clip16(51100, 1, ramp(10)), options).has_value());
    CHECK(make_sound_track(clip16(51099, 1, ramp(10)), options).has_value());
}

BINK2_TEST(sound_source_gain) {
    SoundTrack track{8000, 1, {100, -200, 50}};
    const auto gain = [&](SoundNormalize mode, float level) {
        return sound_gain(std::span(&track, 1), mode, level);
    };

    CHECK_EQ(gain(SoundNormalize::kNone, 3.0f), 1.0f);
    const float target = static_cast<float>(std::pow(10.0, -0.05) * 32767.0);
    CHECK_EQ(gain(SoundNormalize::kPeak, 0.0f), target / 200.0f);
    CHECK_EQ(gain(SoundNormalize::kPeak, 0.0f), gain(SoundNormalize::kPeak, -1.0f));
    CHECK_EQ(gain(SoundNormalize::kLoudness, 16.0f), 1.0f);  // too short to measure
    bink2::apply_sound_gain(track.pcm, 200.0f);
    CHECK(track.pcm == std::vector<int16_t>({20000, -32768, 10000}));
    track.pcm = {0, 0};
    CHECK_EQ(gain(SoundNormalize::kPeak, 0.0f), 1.0f);

    // -6 dB on a 997 Hz sine: a loudness a little under -9 LUFS.
    track = {48000, 1, std::vector<int16_t>(48000 * 2)};
    for (size_t i = 0; i < track.pcm.size(); ++i) {
        track.pcm[i] = static_cast<int16_t>(std::lrint(
            16384.0 * std::sin(6.283185307179586 * 997.0 * static_cast<double>(i) / 48000.0)));
    }

    CHECK(
        std::fabs(
            20.0 * std::log10(static_cast<double>(gain(SoundNormalize::kLoudness, 23.0f))) + 23.0
            - 9.03)
        < 0.05);
}

BINK2_TEST(sound_source_start_offset) {
    using V = std::vector<int16_t>;
    const auto shifted = [](float ms, uint64_t length) {
        SoundTrack track{1000, 1, {1, 2, 3, 4}};
        track.length = length;
        track.set_start_offset(ms);
        V all;
        V part(3);  // in short reads
        while (const size_t n = track.read(all.size(), part)) {
            all.insert(all.end(), part.begin(), part.begin() + static_cast<ptrdiff_t>(n));
        }

        return all;
    };

    CHECK(shifted(0.0f, 4) == V({1, 2, 3, 4}));
    CHECK(shifted(1.0f, 4) == V({2, 3, 4, 0}));
    CHECK(shifted(1.5f, 4) == V({3, 4, 0, 0}));
    CHECK(shifted(-1.5f, 4) == V({0, 0, 1, 2}));
    CHECK(shifted(0.4f, 4) == V({1, 2, 3, 4}));
    CHECK(shifted(10.0f, 4) == V({0, 0, 0, 0}));
    CHECK(shifted(-10.0f, 4) == V({0, 0, 0, 0}));

    // A damaged file that should have six samples.
    CHECK(shifted(0.0f, 6) == V({1, 2, 3, 4}));
    CHECK(shifted(0.4f, 6) == V({1, 2, 3, 4, 0, 0}));
    CHECK(shifted(-1.0f, 6) == V({0, 1, 2, 3, 4, 0}));
    CHECK(shifted(-3.0f, 6) == V({0, 0, 0, 1, 2, 3}));
}

BINK2_TEST(sound_source_read_errors) {
    // Reads of 4, 2 and 2 samples, the last of which fails.
    auto clip = clip16(1000, 1, ramp(8));
    clip.pieces = {8, 4, 4};

    CHECK(!make_sound_track(clip, {})->fails_at.has_value());

    clip.failing_piece = 2;
    const auto fails_at = [&](std::optional<std::vector<bink2::SampleRange>> ranges) {
        SoundTrackOptions options;
        options.ranges = std::move(ranges);

        return make_sound_track(clip, options)->fails_at;
    };

    CHECK(fails_at(std::nullopt) == 6u);
    CHECK(fails_at({{{3, 8}}}) == 3u);
    CHECK(fails_at({{{0, 6}}}) == 6u);
    CHECK(!fails_at({{{0, 5}}}));
    CHECK(!fails_at(std::vector<bink2::SampleRange>{}));

    clip.failing_piece = 3;  // the read after them
    CHECK(fails_at(std::nullopt) == 8u);

    // Bink files can have more sound than announced, which is used without ranges.
    clip.total_bytes = 10;
    CHECK_EQ(make_sound_track(clip, {})->samples(), 8u);
    CHECK_EQ(make_sound_track(clip, {})->length, 5u);
    clip.total_bytes = 16;

    auto track = *make_sound_track(clip, {});

    CHECK(!track.fails_within(7));
    CHECK(track.fails_within(8));

    track.offset = 3;
    CHECK(!track.fails_within(0));
    CHECK(!track.fails_within(4));
    CHECK(track.fails_within(5));

    track.offset = -3;  // then the end is never reached
    CHECK(!track.fails_within(100));

    track.length = 11;
    CHECK(track.fails_within(100));
    CHECK(!track.fails_within(10));
}
