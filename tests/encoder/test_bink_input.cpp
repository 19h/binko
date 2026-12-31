// Bink files as input: clips that are encoded again, and files that get other
// sound. What RAD makes of the same files is compared by tests/encoder/oracle.
#include "support/test_files.hpp"
#include "support/test_harness.hpp"
#include "bink2/encoder/clip_encoder.hpp"
#include "bink2/encoder/clip_source.hpp"
#include "bink2/video/decoder.hpp"
#include "bink2/encoder/encode_options.hpp"
#include "bink2/audio/sound_mixer.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using bink2::ClipSoundSource;
using bink2_test::Bytes;
using bink2_test::sawtooth;
using bink2_test::TestFiles;
using bink2_test::y4m;

// Eight grey frames that get lighter; no sound unless given.
Bytes grey_clip(
    const TestFiles& files,
    const char* codec,
    const std::optional<ClipSoundSource>& sound = std::nullopt,
    uint32_t track_id = 0,
    bink2::RadFrameRate rate = {}) {
    bink2::ClipEncodeOptions options;
    bink2::CodecSwitches switches;

    if (!switches.add(codec, "")) {
        return {};
    }

    options.codec = switches.choice();
    options.quality = 1.0;
    options.extra_sound = sound;
    options.sound.track_id = track_id;
    options.force_rate = rate;

    const auto clip = bink2::encode_clip(files.write("grey.y4m", y4m(48, 40, 8)), options);

    return clip ? clip->file : Bytes{};
}

Bytes mix(const Bytes& file, const std::optional<ClipSoundSource>& sound, uint32_t track_id) {
    bink2::MixOptions options;
    options.sound.track_id = track_id;

    const auto clip = bink2::mix_sound(file, sound, options);

    return clip ? clip->file : Bytes{};
}

uint32_t get(const Bytes& file, size_t at) {
    uint32_t v = 0;
    std::memcpy(&v, file.data() + at, 4);

    return v;
}

Bytes changed(Bytes file, size_t at, uint32_t value) {
    std::memcpy(file.data() + at, &value, 4);

    return file;
}

Bytes cut(const Bytes& file, uint64_t size) {
    return {file.begin(), file.begin() + static_cast<std::ptrdiff_t>(size)};
}

// The largest sample in the first track of a clip, or -1 without one.
int loudest(const bink2::Expected<bink2::EncodedClip>& clip) {
    if (!clip) {
        return -1;
    }

    const auto decoder = bink2::BinkDecoder::open_from_memory(clip->file);
    if (!decoder) {
        return -1;
    }

    const auto track = (*decoder)->open_track(0);
    if (!track) {
        return -1;
    }

    int most = 0;
    Bytes samples((*track)->buffer_size());

    for (uint32_t frame = 0; frame < clip->frame_count; ++frame, (*decoder)->next_frame()) {
        if (!(*decoder)->do_frame()) {
            return -1;
        }

        const uint32_t size = (*track)->decode_current_frame(samples);
        for (uint32_t i = 0; i + 1 < size; i += 2) {
            int16_t v = 0;
            std::memcpy(&v, &samples[i], 2);
            most = std::max(most, std::abs(int{v}));
        }
    }

    return most;
}

}  // namespace

BINK2_TEST(mix_sound_equals_encoding_with_sound) {
    const TestFiles files;
    const ClipSoundSource stereo(sawtooth(22050, 2, 9000));
    const ClipSoundSource mono(sawtooth(44100, 1, 5000, 911));

    for (const char* codec : {"Bink1", "Bink2"}) {
        const Bytes silent = grey_clip(files, codec);
        const Bytes sounding = grey_clip(files, codec, stereo, 3);

        CHECK(!silent.empty());
        CHECK(sounding.size() > silent.size());
        CHECK(mix(silent, stereo, 3) == sounding);
        // Replaced, removed, and removed where there is none.
        CHECK(mix(sounding, mono, 3) == mix(silent, mono, 3));
        CHECK(mix(sounding, std::nullopt, 3) == silent);
        CHECK(mix(sounding, std::nullopt, 4) == sounding);

        const Bytes both = mix(sounding, mono, 5);
        const auto decoder = bink2::BinkDecoder::open_from_memory(both);

        CHECK(decoder.has_value());
        CHECK_EQ((*decoder)->header().num_tracks, 2u);
        CHECK(mix(both, std::nullopt, 5) == sounding);
        CHECK(mix(both, std::nullopt, 3) == mix(silent, mono, 5));
    }
}

BINK2_TEST(mix_sound_changes_the_frame_rate) {
    const TestFiles files;
    const Bytes clip = grey_clip(files, "Bink2");
    bink2::MixOptions options;

    options.force_rate = {30000, 1001};

    const auto mixed = bink2::mix_sound(clip, std::nullopt, options);
    CHECK(mixed.has_value());
    CHECK_EQ(mixed->file.size(), clip.size());

    const auto differ =
        std::count_if(clip.begin(), clip.end(), [&, i = size_t{0}](uint8_t v) mutable {
            return v != mixed->file[i++];
        });
    CHECK(differ > 0 && differ <= 8);  // the rate and its divisor
}

BINK2_TEST(mix_sound_needs_the_track) {
    const TestFiles files;
    const Bytes clip = grey_clip(files, "Bink2");
    const ClipSoundSource sound(sawtooth(22050, 6, 3000));
    bink2::MixOptions options;

    options.sound.input_track = 5;
    CHECK(bink2::mix_sound(clip, sound, options).has_value());
    options.sound.input_track = 6;
    CHECK(!bink2::mix_sound(clip, sound, options).has_value());

    // 2^31 milliseconds count as a negative number. The 32 bits that are left of the
    // length of the silence are 0 at this rate.
    options.sound.input_track = 5;
    options.sound.rate = 10296;
    const auto file = [&](int32_t start_frame) {
        options.sound.start_frame = start_frame;
        const auto mixed = bink2::mix_sound(clip, sound, options);

        return mixed ? mixed->file : Bytes{};
    };

    CHECK(!file(0).empty());
    CHECK(file(INT32_MIN) == file(0));
    CHECK(file(-INT32_MAX) != file(0));
}

// RAD reads each frame into the same buffer and doesn't check how much came.
BINK2_TEST(mix_sound_fills_files_that_end_early_with_old_data) {
    const TestFiles files;
    const Bytes clip =
        grey_clip(files, "Bink1");  // the offsets of the frames follow the header of 48 bytes
    const uint32_t frames = get(clip, 8);
    const auto offset = [&](uint32_t frame) {
        return size_t{get(clip, 48 + 4 * frame) & ~1u};
    };

    CHECK_EQ(offset(frames), clip.size());

    for (size_t size = offset(0); size < clip.size(); ++size) {
        Bytes buffer(get(clip, 12));
        Bytes expected = cut(clip, offset(0));

        for (uint32_t f = 0; f < frames; ++f) {
            const size_t begin = std::min(offset(f), size);
            const size_t end = std::min(offset(f + 1), size);

            std::copy(
                clip.begin() + static_cast<std::ptrdiff_t>(begin),
                clip.begin() + static_cast<std::ptrdiff_t>(end),
                buffer.begin());
            expected.insert(
                expected.end(),
                buffer.begin(),
                buffer.begin() + static_cast<std::ptrdiff_t>(offset(f + 1) - offset(f)));
        }

        const auto mixed = bink2::mix_sound(cut(clip, size), std::nullopt, {});
        CHECK(mixed.has_value());
        CHECK(mixed->file == expected);
        CHECK_EQ(mixed->warnings.size(), 1u);
    }

    CHECK(bink2::mix_sound(clip, std::nullopt, {})->warnings.empty());

    // The size of a frame comes out negative without the offset of its end. RAD fills up its
    // file with whatever is in its memory, unless it has just written sound.
    CHECK(mix(cut(clip, 48 + 4 * 3), std::nullopt, 0).empty());
    const ClipSoundSource sound(sawtooth(11025, 1, 3000));
    CHECK(!mix(cut(clip, 48 + 4), sound, 0).empty());
}

BINK2_TEST(mix_sound_takes_headers_as_they_are) {
    const TestFiles files;
    const ClipSoundSource sound(sawtooth(11025, 1, 3000));

    // From byte 48 on: the largest size, the type and the ID of the track.
    const Bytes clip = grey_clip(files, "Bink1", sound, 7);

    CHECK_EQ(get(clip, 40), 1u);
    CHECK_EQ(get(clip, 56), 7u);

    // A track without a type counts, but is left out.
    const Bytes untyped = mix(changed(clip, 52, 0), std::nullopt, 0);
    CHECK_EQ(get(untyped, 40), 1u);
    CHECK_EQ(untyped.size(), mix(clip, std::nullopt, 7).size() + 12u);

    // Room for more frames than there are.
    CHECK(mix(changed(clip, 8, 3), std::nullopt, 0).size() < clip.size());
    // RAD divides by the frame rate when the second frame begins, and before the first with new
    // sound.
    CHECK(mix(changed(clip, 32, 0), std::nullopt, 0).empty());
    CHECK(!mix(changed(changed(clip, 32, 0), 8, 1), std::nullopt, 0).empty());
    CHECK(!mix(changed(clip, 28, 0), std::nullopt, 0).empty());
    CHECK(mix(changed(clip, 28, 0), sound, 0).empty());
    // The frames would run over what RAD needs for the sound.
    CHECK(mix(changed(clip, 12, 0), sound, 0).empty());
}

BINK2_TEST(mix_sound_into_a_part_of_a_file) {
    const TestFiles files;
    const Bytes clip = grey_clip(files, "Bink2");
    Bytes pack(100, uint8_t{1});

    pack.insert(pack.end(), clip.begin(), clip.end());

    const std::string path = files.write("pack.bin", pack);
    const auto parsed = bink2::parse_encode_options(std::vector<std::string>{"--mix", "-"});
    CHECK(parsed.has_value());

    const auto reads = [&](const std::string& name) {
        const auto mixed = bink2::encode_with_options(name, *parsed);

        return mixed && mixed->file == clip;
    };

    for (const char* offset : {"|100", "| +100", "|100bytes"}) {
        CHECK(reads(path + offset));
    }

    for (const char* offset : {"", "|", "|99", "|-100", "|4294967396", "|999999"}) {
        CHECK(!reads(path + offset));
    }

    // A file with such a name comes first.
    files.write("pack.bin|7", clip);
    CHECK(reads(path + "|7"));
}

BINK2_TEST(mix_sound_survives_damaged_files) {
    const TestFiles files;
    const ClipSoundSource sound(sawtooth(11025, 1, 3000));
    const Bytes clip = grey_clip(files, "Bink2", sound);

    for (size_t size = 0; size < 44; ++size) {
        CHECK(mix(cut(clip, size), std::nullopt, 0).empty());
    }

    for (size_t size = 44; size < clip.size(); ++size) {
        static_cast<void>(mix(cut(clip, size), std::nullopt, 0));
        static_cast<void>(mix(cut(clip, size), sound, 1));
    }

    // Any result will do, as long as nothing outside of the file is read.
    for (size_t at = 0; at < std::min<size_t>(clip.size(), 160); ++at) {
        for (const uint8_t value : {0x00, 0x7F, 0xFF}) {
            Bytes damaged = clip;
            damaged[at] = value;
            // A long clip of silence is right, but takes its time.
            if (at >= 8 && at < 12) {
                continue;
            }

            static_cast<void>(mix(damaged, std::nullopt, 0));
        }
    }

    CHECK(mix({'R', 'I', 'F', 'F'}, sound, 0).empty());
}

BINK2_TEST(bink_files_as_input) {
    const TestFiles files;
    const ClipSoundSource sound(sawtooth(22050, 1, 7350));

    for (const char* codec : {"Bink1", "Bink2"}) {
        const std::string path = files.write("clip.bik", grey_clip(files, codec, sound, 7));
        const auto clip = bink2::open_clip(path);
        CHECK(clip.has_value());

        const bink2::ClipInfo& info = (*clip)->info();
        CHECK_EQ(info.width, 48u);
        CHECK_EQ(info.height, 40u);
        CHECK_EQ(info.frame_count, 8u);
        CHECK_EQ(info.fps_num / info.fps_den, 24u);
        CHECK(!info.is_float);

        // In any order.
        for (const uint32_t frame : {5u, 0u, 7u}) {
            const auto picture = (*clip)->read(frame);
            CHECK(picture.has_value());
            CHECK_EQ(picture->bgra.size(), size_t{48 * 40 * 4});
            const int expected = std::clamp(static_cast<int>(1.164 * 10 * frame), 0, 255);
            CHECK(std::abs(picture->bgra[4 * (20 * 48 + 24) + 1] - expected) < 24);
        }

        CHECK((*clip)->sound(7).has_value());

        const auto again = bink2::encode_clip(path, {});
        CHECK(again.has_value());
        CHECK_EQ(again->frame_count, 8u);
    }
}

BINK2_TEST(damaged_bink_files_as_input) {
    const TestFiles files;

    for (const char* codec : {"Bink1", "Bink2"}) {
        const Bytes whole = grey_clip(files, codec, ClipSoundSource(sawtooth(22050, 1, 7350)));
        const auto encode = [&](const Bytes& file) {
            bink2::ClipEncodeOptions options;
            options.quality = 0.3;

            const auto clip = bink2::encode_clip(files.write("damaged.bik", file), options);

            return clip ? clip->frame_count : 0u;
        };

        CHECK_EQ(encode(whole), 8u);
        CHECK_EQ(encode(Bytes(whole.begin(), whole.begin() + 40)), 0u);

        for (size_t size = 44; size < whole.size(); size += whole.size() / 23) {
            CHECK(
                encode(Bytes(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(size)))
                <= 8u);
        }

        for (size_t at = whole.size() / 4; at < whole.size(); at += whole.size() / 23) {
            Bytes damaged = whole;
            damaged[at] ^= 0x5A;
            CHECK(encode(damaged) <= 8u);
        }
    }
}

BINK2_TEST(bink_headers_as_input) {
    const TestFiles files;
    const Bytes whole = grey_clip(files, "Bink2", ClipSoundSource(sawtooth(22050, 1, 7350)));
    const auto open = [&](const Bytes& file) {
        auto clip = bink2::open_clip(files.write("header.bk2", file));

        return clip ? std::optional((*clip)->info()) : std::nullopt;
    };
    const auto with = [&](size_t at, uint32_t value) {
        return open(changed(whole, at, value));
    };
    constexpr size_t kFrames = 8;
    constexpr size_t kLargest = 12;
    constexpr size_t kInternal = 16;
    constexpr size_t kWidth = 20;
    constexpr size_t kHeight = 24;
    constexpr size_t kRate = 28;
    constexpr size_t kDivisor = 32;
    constexpr size_t kTracks = 40;

    CHECK(open(whole).has_value());
    CHECK_EQ(with(kWidth, 0u - 48u)->width, 48u);
    CHECK_EQ(with(kFrames, 5)->frame_count, 5u);

    // A negative rate has its parts in the other order.
    const auto slow = with(kRate, 0u - 24u);
    CHECK(slow.has_value());
    CHECK_EQ(slow->fps_num, 1u);
    CHECK_EQ(slow->fps_den, 24u);

    const std::pair<size_t, uint32_t> refused[] = {
        {kFrames, 9},
        {kInternal, 7},
        {kInternal, 1'000'001},
        {kWidth, 0},
        {kWidth, 0x4001},
        {kHeight, 0},
        {kRate, 0},
        {kRate, 10'001},
        {kDivisor, 0},
        {kTracks, 257},
        {kLargest, get(whole, kLargest) - 4},
        {kLargest, 0x10000001}};

    for (const auto& [at, value] : refused) {
        CHECK(!with(at, value).has_value());
    }

    // Stored in a ZIP file, but not compressed in one.
    for (const uint8_t method : {0, 8}) {
        Bytes zip(30 + 5, 'n');
        const uint8_t head[] = {'P', 'K', 3, 4, 20, 0, 0, 0, method, 0};

        std::copy(std::begin(head), std::end(head), zip.begin());
        zip[26] = 5, zip[27] = zip[28] = zip[29] = 0;
        zip.insert(zip.end(), whole.begin(), whole.end());

        CHECK_EQ(open(zip).has_value(), method == 0);
    }
}

BINK2_TEST(bink_files_that_end_early) {
    const TestFiles files;

    for (const char* codec : {"Bink1", "Bink2"}) {
        // The first frame has the sound of 0.75 seconds, and the next ones that of 0.25 each.
        const Bytes whole =
            grey_clip(files, codec, ClipSoundSource(sawtooth(22050, 1, 44100)), 0, {4, 1});
        const auto decoder = bink2::BinkDecoder::open_from_memory(whole);

        CHECK(decoder.has_value());

        // The first three frames, and most of the fourth.
        const std::string path = files.write(
            "early.bik",
            cut(whole, ((*decoder)->frame_offsets()[4] & ~uint64_t{3}) - 4));
        const auto clip = bink2::open_clip(path);
        CHECK(clip.has_value());
        CHECK_EQ((*clip)->info().frame_count, 8u);

        const auto third = (*clip)->read(2);
        const auto last = (*clip)->read(7);
        CHECK(third.has_value());
        CHECK(last.has_value());
        CHECK(third->bgra == last->bgra);

        // RAD goes back for a second pass but still has the read error, so there is no sound.
        bink2::ClipEncodeOptions options;

        CHECK_EQ(loudest(bink2::encode_clip(path, options)), 0);
        options.quality = 0.5;
        CHECK(loudest(bink2::encode_clip(path, options)) > 1000);
    }
}

BINK2_TEST(lists_without_sound) {
    const TestFiles files;
    const std::string clip = files.write(
        "clip.bk2",
        grey_clip(files, "Bink2", ClipSoundSource(sawtooth(22050, 1, 7350))));
    const auto has_sound = [&](const std::string& text) {
        return bink2::open_sound(files.write("in.lst", text), 0).has_value();
    };

    CHECK(has_sound(clip));
    CHECK(has_sound(clip + " /Include(20)\n" + clip));
    CHECK(!has_sound(clip + " /Include(20)\n" + clip + " /Include(30)"));
    CHECK(!has_sound(clip + "\n" + files.path("missing.bk2")));
}

BINK2_TEST(bink_files_that_are_read_twice) {
    // RAD goes back to the first frame without the file as long as its buffer holds all of it.
    // Otherwise it can't read a file any more that ends too early, and the picture stays.
    const TestFiles files;
    const Bytes whole = grey_clip(files, "Bink2");
    const auto decoder = bink2::BinkDecoder::open_from_memory(whole);
    CHECK(decoder.has_value());

    const Bytes early = cut(whole, ((*decoder)->frame_offsets()[4] & ~uint64_t{3}) - 4);

    // The buffer goes by the size that the header claims. A large file is read by two blocks of
    // 128 KB when it is opened, and they must be there.
    constexpr uint32_t kClaimed = 0x1000000;
    const auto longer = [&](size_t size) {
        Bytes file = changed(whole, 4, kClaimed);
        file.resize(size);

        return file;
    };

    const std::pair<Bytes, bool> cases[] = {
        {early, false},
        {changed(early, 4, kClaimed), true},
        {longer(0x20000), true},
        {longer(0x3FFFF), true},
        {longer(0x40000), false}};

    for (const auto& [file, is_large] : cases) {
        const auto clip = bink2::open_clip(files.write("early.bk2", file));
        CHECK(clip.has_value());

        // Neither frame is near the end, so that RAD hasn't seen an error yet.
        const auto first = (*clip)->read(0);
        const auto second = (*clip)->read(1);

        CHECK(first.has_value() && second.has_value());
        CHECK(first->bgra != second->bgra);

        (*clip)->start_second_pass();
        const auto again = (*clip)->read(0);
        CHECK(again.has_value());
        CHECK(again->bgra == (is_large ? second->bgra : first->bgra));
    }
}

BINK2_TEST(sound_of_bink_files_that_end_early) {
    const TestFiles files;

    for (const uint32_t channels : {1u, 6u}) {
        // Six channels become six tracks. The sound of the third frame ends at 1.25 seconds.
        const Bytes whole =
            grey_clip(files, "Bink2", ClipSoundSource(sawtooth(22050, channels, 44100)), 0, {4, 1});
        const auto decoder = bink2::BinkDecoder::open_from_memory(whole);
        CHECK(decoder.has_value());
        CHECK_EQ((*decoder)->header().num_tracks, channels);
        const std::string path = files.write(
            "early.bk2",
            cut(whole, ((*decoder)->frame_offsets()[4] & ~uint64_t{3}) - 4));
        const auto level =
            [&](const char* include, bool two_pass, bink2::SoundNormalize normalize) {
                bink2::ClipEncodeOptions options;
                if (!two_pass) {
                    options.quality = 0.5;
                }
                options.include = *bink2::FrameList::parse(include);
                options.sound.normalize = normalize;

                return loudest(bink2::encode_clip(path, options));
            };

        using enum bink2::SoundNormalize;

        // The read error only matters if the first pass gets there.
        CHECK(level("(1-2)", true, kNone) > 1000);
        CHECK(level("(1-2)", true, kPeak) > 1000);
        CHECK_EQ(level("(1-7)", true, kNone), 0);
        CHECK(level("(1-7)", false, kNone) > 1000);
        // Several tracks are read once more to measure them, a single one from another file handle.
        CHECK_EQ(level("(1-7)", false, kPeak) > 1000, channels == 1);
        CHECK(level("(1-2)", false, kPeak) > 1000);
    }
}

BINK2_TEST(tracks_of_bink_files_that_belong_together) {
    const TestFiles files;
    const Bytes whole = grey_clip(files, "Bink2", ClipSoundSource(sawtooth(22050, 6, 7350)));
    CHECK_EQ(get(whole, 40), 6u);

    const size_t types = 48 + 4 * (get(whole, 36) >> 24) + 4 * 6;
    const size_t ids = types + 4 * 6;
    const auto count = [&](const Bytes& file, uint32_t id) {
        const auto clip = bink2::open_clip(files.write("tracks.bk2", file));
        const auto sound = clip ? (*clip)->sound(id) : std::nullopt;

        return sound ? sound->parts.size() : 0u;
    };

    CHECK_EQ(get(whole, ids + 4 * 5), 5u);
    CHECK_EQ(count(whole, 0), 6u);
    CHECK_EQ(count(whole, 6), 0u);
    // The first track that can't be played ends the group.
    CHECK_EQ(count(changed(whole, types + 4 * 2, 0), 0), 2u);
    CHECK_EQ(count(changed(whole, types, 0), 0), 0u);
    // The last track with an ID is the one that counts, even if it can't be played.
    const Bytes twice = changed(whole, ids + 4 * 5, 0);
    CHECK_EQ(count(twice, 0), 1u);
    CHECK_EQ(count(changed(twice, types, 0), 0), 1u);
    CHECK_EQ(count(changed(twice, types + 4 * 5, 0), 0), 0u);
}

BINK2_TEST(bink_files_with_a_wrong_sound_size) {
    const TestFiles files;
    const Bytes whole = grey_clip(files, "Bink2", ClipSoundSource(sawtooth(44100, 1, 14700)));
    const auto decoder = bink2::BinkDecoder::open_from_memory(whole);
    CHECK(decoder.has_value());

    const uint32_t largest = (*decoder)->tracks()[0].max_size;
    CHECK(largest > 0x4000);

    const size_t at = 48 + 4 * (get(whole, 36) >> 24);
    CHECK_EQ(get(whole, at), largest);

    // The header decides how much of a frame's sound there is room for.
    const auto first_piece = [&](uint32_t size) {
        const auto clip = bink2::open_clip(files.write("sizes.bk2", changed(whole, at, size)));
        const auto sound = clip ? (*clip)->sound(0) : std::nullopt;

        return sound ? sound->parts[0].clip.pieces.value().at(0) : 0u;
    };

    CHECK_EQ(first_piece(largest), largest);
    CHECK_EQ(first_piece(0), 0x4000u);
    CHECK_EQ(first_piece(0xFFFFFFFF), 0x4000u);  // RAD's sum has 32 bits
}

BINK2_TEST(old_bink_files_as_input) {
    const TestFiles files;

    // With several threads, RAD starts the chroma of these files at the luma.
    for (const auto& [marker, is_wrong] :
         {std::pair(bink2::marker::kBink1f, true), std::pair(bink2::marker::kBink1i, false)}) {
        bink2::ClipEncodeOptions options;
        bink2::CodecSwitches switches;

        CHECK(switches.add("Bink1", ""));

        options.codec = switches.choice();
        options.codec.marker = marker;
        options.quality = 1.0;

        const auto encoded = bink2::encode_clip(files.write("grey.y4m", y4m(48, 40, 3)), options);
        CHECK(encoded.has_value());

        const std::string path = files.write("old.bik", encoded->file);
        const auto many = bink2::open_clip(path);
        const auto one = bink2::open_clip(path);
        CHECK(many.has_value() && one.has_value());

        (*one)->use_rad_threads(1);
        const auto a = (*many)->read(0);
        const auto b = (*one)->read(0);
        CHECK(a.has_value() && b.has_value());
        CHECK_EQ(a->bgra != b->bgra, is_wrong);
    }
}

BINK2_TEST(frame_rates_in_lowest_terms) {
    const TestFiles files;
    const auto rate = [&](const char* in, bink2::RadFrameRate force = {}) {
        bink2::ClipEncodeOptions options;
        options.quality = 0.2;
        options.force_rate = force;
        const auto clip = bink2::encode_clip(files.write("rate.y4m", y4m(16, 16, 2, in)), options);

        return clip ? std::pair(get(clip->file, 28), get(clip->file, 32)) : std::pair(0u, 0u);
    };

    CHECK(rate("24000:1002") == std::pair(4000u, 167u));
    CHECK(rate("30:2") == std::pair(15u, 1u));
    CHECK(rate("30:2", {48000, 2000}) == std::pair(24u, 1u));
}

BINK2_TEST(mix_options_from_text) {
    const TestFiles files;
    const std::string clip = files.write("clip.bk2", grey_clip(files, "Bink2"));
    Bytes raw;

    for (int i = 0; i < 6000; ++i) {
        raw.push_back(static_cast<uint8_t>(i * 37));
    }

    const std::string sound = files.write("sound.raw", raw);
    const auto parse = [&](const std::vector<std::string>& arguments) {
        return bink2::parse_encode_options(arguments);
    };

    auto parsed = parse({"--mix", "-", "--track-id", "2"});
    CHECK(parsed.has_value());
    CHECK(parsed->is_mix);
    CHECK_EQ(parsed->options.sound.track_id, 2u);

    parsed = parse(
        {"--mix",
         sound,
         "--input-force-type",
         "1",
         "--input-force-rate",
         "22050",
         "--start-frame",
         "3"});
    CHECK(parsed.has_value());
    CHECK_EQ(parsed->options.sound.start_frame, 3);
    CHECK(parsed->options.extra_sound.has_value());

    const auto mixed = bink2::encode_with_options(clip, *parsed);
    CHECK(mixed.has_value());
    CHECK_EQ(mixed->frame_count, 8u);
    // Without a sound file there is nothing to start.
    CHECK(!parse({"--start-frame", "3"}).has_value());

    // BinkMix takes a negative frame rate for a huge one, the encoder for a duration.
    parsed = parse({"--force-frame-rate", "-45;4", "--mix", "-"});
    CHECK(parsed.has_value());
    CHECK_EQ(parsed->options.force_rate.num, UINT32_MAX - 44u);
    CHECK_EQ(parsed->options.force_rate.den, 4u);

    parsed = parse({"--force-frame-rate", "-45;4"});
    CHECK(parsed.has_value());
    CHECK_EQ(parsed->options.force_rate.num, 800u);
    CHECK_EQ(parsed->options.force_rate.den, 9u);
}
