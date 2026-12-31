// The sound of lists and series, some of whose files have less of it than they
// announce. The rules are RAD's; tests/encoder/oracle compares whole files with its.
#include "support/test_harness.hpp"
#include "bink2/audio/sound_list.hpp"

#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using bink2::ClipSoundSource;
using bink2::InputEntry;
using bink2::InputWalker;
using bink2::SoundList;
using bink2::SoundListReader;

struct Sound {
    std::vector<int16_t> samples;
    size_t announced;
};

using Sounds = std::map<std::string, Sound>;

const Sounds kSounds{
    {"a", {{1, 2, 3, 4}, 6}},
    {"b", {{11, 12, 13, 14}, 4}},
    {"s1", {{21, 22}, 6}},
    {"s2", {{31, 32}, 2}},
    {"s4", {{51, 52, 53}, 3}},
    {"none", {{}, 5}}};

ClipSoundSource::Part part_of(const Sound& sound) {
    ClipSoundSource::Part part;
    bink2::SoundClip& clip = part.clip;

    clip.rate = 8000;
    clip.channels = 1;
    clip.bits = 16;
    clip.data.resize(sound.samples.size() * 2);

    if (!sound.samples.empty()) {
        std::memcpy(clip.data.data(), sound.samples.data(), clip.data.size());
    }

    clip.pieces = {static_cast<uint32_t>(clip.data.size())};
    clip.total_bytes = sound.announced * 2;

    return part;
}

// Twelve samples that aren't numbers.
ClipSoundSource::Part not_numbers() {
    ClipSoundSource::Part part;
    bink2::SoundClip& clip = part.clip;

    clip.rate = 8000;
    clip.channels = 1;
    clip.bits = 32;
    clip.is_float = true;
    clip.data.assign(48, 0xFF);
    clip.total_bytes = 48;

    return part;
}

// A source as clip_source.cpp makes it.
ClipSoundSource source_of(InputWalker walker, const ClipSoundSource* inner = nullptr) {
    ClipSoundSource source;
    source.layout = ClipSoundSource::Layout::kList;

    const auto open = [inner](const InputEntry& entry) -> std::optional<ClipSoundSource::Part> {
        if (entry.name == "nan") {
            return not_numbers();
        }

        if (inner != nullptr && entry.name == "inner") {
            return ClipSoundSource::Part{
                {},
                std::nullopt,
                std::make_shared<const ClipSoundSource>(*inner)};
        }

        const auto found = kSounds.find(entry.name);

        return found != kSounds.end() ? std::optional(part_of(found->second)) : std::nullopt;
    };

    ClipSoundSource::Files files{{}, {}, std::move(walker), open};

    while (const auto entry = files.walker.next()) {
        files.order.push_back(files.names.size());
        files.names.push_back(*entry);
        source.parts.push_back(open(*entry).value());

        if (files.walker.is_endless()) {
            break;
        }
    }

    files.walker.restart_file();
    source.files = std::move(files);

    return source;
}

SoundList list_of(const std::string& text) {
    return SoundList::open(
               source_of(InputWalker::list(text, InputWalker::Purpose::kSound)),
               8000,
               1)
        .value();
}

// What the next reads of up to `most` samples return.
std::string reads(SoundListReader& reader, int count, size_t most) {
    std::string out;

    for (int i = 0; i < count; ++i) {
        std::vector<int16_t> samples(most);

        samples.resize(reader.read(samples));
        out += i == 0 ? "" : "|";

        for (size_t k = 0; k < samples.size(); ++k) {
            out += (k == 0 ? "" : " ") + std::to_string(samples[k]);
        }
    }

    return out;
}

std::string reads(
    SoundList list,
    int count,
    size_t most,
    std::optional<std::vector<bink2::SampleRange>> ranges = {},
    std::optional<int64_t> offset = {}) {
    SoundListReader reader(
        list,
        ranges.value_or(std::vector<bink2::SampleRange>{{0, list.length()}}),
        offset);

    return reads(reader, count, most);
}

}  // namespace

BINK2_TEST(sound_list_starts_over_when_files_end_early) {
    CHECK_EQ(list_of("a\nb").length(), 10u);

    // A read stops where a file does. One without samples marks the end of the list.
    CHECK_EQ(reads(list_of("a\nb"), 7, 3), std::string("1 2 3|4|11 12 13|14||1 2|"));
    CHECK_EQ(reads(list_of("b\nb"), 3, 9), std::string("11 12 13 14|11 12 13 14|"));

    // From then on, a file without samples and a piece that is cut out are also such reads.
    CHECK_EQ(
        reads(list_of("a\nnone\nb"), 7, 9),
        std::string("1 2 3 4|11 12 13 14||1 2 3 4||11 12 13|"));
    CHECK_EQ(reads(list_of("a\nb"), 6, 3, {{{0, 2}, {5, 10}}}), std::string("1 2|12 13|14||1 2|"));
    CHECK_EQ(reads(list_of("a\nb"), 6, 1, {{{0, 1}, {9, 10}}}), std::string("1|||2||"));
    CHECK_EQ(reads(list_of("a\nb"), 2, 3, std::vector<bink2::SampleRange>{}), std::string("|"));
}

BINK2_TEST(sound_list_with_a_start_offset) {
    // The reads are full, with silence after an empty one.
    CHECK_EQ(
        reads(list_of("a\nb"), 5, 3, std::nullopt, 2),
        std::string("3 4 11|12 13 14|0 0 0|1|"));
    CHECK_EQ(
        reads(list_of("a\nb"), 5, 3, std::nullopt, -2),
        std::string("0 0 1|2 3 4|11 12 13|14|"));
    CHECK_EQ(reads(list_of("a\nb"), 5, 3, std::nullopt, -20), std::string("0 0 0|0 0 0|0 0 0|0|"));
}

BINK2_TEST(sound_list_with_a_repeated_series) {
    // Opening it ends with the empty name that /Loop repeats. Reading goes on from there.
    SoundList list = list_of("s?*1-4 /Loop3\nb");
    CHECK_EQ(list.length(), 6u);
    SoundListReader reader(list, {{0, 6}}, std::nullopt);
    std::vector<int16_t> heard;
    reader.set_listener(&heard);

    CHECK_EQ(reads(reader, 2, 9), std::string("|31 32"));
    reader.read_rest();

    // s3 is missing, and the length of s1 is all that RAD reads.
    CHECK(heard == std::vector<int16_t>({31, 32, 51, 52, 53, 21}));

    // The second pass begins with s1.
    reader.rewind();
    CHECK_EQ(reads(reader, 4, 9), std::string("21 22|||31 32"));
}

BINK2_TEST(sound_list_in_a_list) {
    using enum InputWalker::Purpose;
    const ClipSoundSource inner = source_of(InputWalker::list("a\nb", kSound));
    const ClipSoundSource outer = source_of(InputWalker::list("inner\nb", kSound), &inner);
    auto list = SoundList::open(outer, 8000, 1);

    CHECK(list.has_value());
    CHECK_EQ(list->length(), 14u);

    // Only the outer list starts over.
    CHECK_EQ(reads(*list, 6, 9), std::string("1 2 3 4|11 12 13 14|11 12 13 14||1 2|"));
}

BINK2_TEST(sound_list_with_samples_that_are_not_numbers) {
    using enum InputWalker::Purpose;

    // They become 0 where fewer than eight samples of a request to the file are left.
    const std::string four = "-32768 -32768 -32768 -32768";
    const std::string eight = four + " " + four;

    CHECK_EQ(reads(list_of("nan\nb"), 3, 9), eight + " 0|0 0 0|11 12 13 14");
    CHECK_EQ(reads(list_of("nan\nb"), 2, 16), eight + " 0 0 0 0|11 12 13 14");

    // Samples that are cut out count for this.
    CHECK_EQ(reads(list_of("nan\nb"), 2, 9, {{{4, 9}, {10, 16}}}), four + " 0|0 0");

    // With an offset, the list still ends after 16 samples.
    CHECK_EQ(
        reads(list_of("nan\nb"), 2, 9, std::nullopt, -4),
        std::string("0 0 0 0 0 0 0 0 0|0 0 0 0 0 0 0"));
    CHECK_EQ(reads(list_of("nan\nb"), 2, 12, std::nullopt, -4), "0 0 0 0 " + eight + "|0 0 0 0");

    // Lists in lists only pass requests on.
    const ClipSoundSource inner = source_of(InputWalker::list("b\nnan", kSound));
    auto list = SoundList::open(source_of(InputWalker::list("inner\nb", kSound), &inner), 8000, 1);

    CHECK_EQ(reads(*list, 4, 9), "11 12 13 14|" + eight + " 0|0 0 0|11 12 13 14");
}

BINK2_TEST(sound_series_without_an_end) {
    using enum InputWalker::Purpose;

    CHECK(SoundList::open(source_of(InputWalker::series("s?*1-2", kSound)), 8000, 1).has_value());
    CHECK(!SoundList::open(source_of(InputWalker::series("s?*1-0", kSound)), 8000, 1).has_value());

    // Of a series that counts down, only the first file is found, and nothing after opening it.
    auto down = SoundList::open(source_of(InputWalker::series("s?*2-1", kSound)), 8000, 1);
    CHECK(down.has_value());
    SoundListReader reader(*down, {{0, down->length()}}, std::nullopt);

    CHECK_EQ(reads(reader, 2, 9), std::string("|"));

    reader.rewind();
    CHECK_EQ(reads(reader, 2, 9), std::string("31 32|"));
}
