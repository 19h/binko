// Checks our encoders, and how they read valid and damaged Bink files and ProRes frames,
// against recorded results of RAD's:
//
//   check_corpus <corpus.txt> [--jobs 8]
//
// The clips, streams, files and frames come from their seeds. Where the C library makes
// other ones, they are skipped.
#include "corpus.hpp"
#include "random.hpp"
#include "random_clip.hpp"
#include "random_file.hpp"
#include "random_prores.hpp"
#include "random_sound.hpp"

#include "bink2/encoder/clip_source.hpp"
#include "formats/mov/codecs.hpp"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Totals {
    std::atomic<size_t> next{0};
    std::atomic<size_t> matching{0};
    std::atomic<size_t> different{0};
    std::atomic<size_t> skipped{0};
};

struct Result {
    uint64_t input{0};
    uint64_t output{0};
    std::string description;
};

Result encode_clip(uint64_t seed) {
    const clips::Clip clip = clips::make(seed);
    Hash file;

    file.add(clips::encode(clip));

    return {clips::hash(clip), file.value(), clip.settings.description()};
}

Result encode_stream(uint64_t seed) {
    const sounds::Stream stream = sounds::make(seed);
    Hash packets;
    for (const auto& packet : sounds::encode(stream)) {
        packets.add(packet.size()), packets.add(packet);
    }

    return {sounds::hash(stream), packets.value(), stream.description()};
}

uint64_t read_clip(const std::string& path, uint32_t threads) {
    const auto clip = bink2::open_clip(path);
    if (!clip) {
        return files::kRefused;
    }

    (*clip)->use_rad_threads(threads);

    const bink2::ClipInfo& info = (*clip)->info();
    Hash shown = files::hash_start(info);

    for (const uint32_t id : files::track_ids(path)) {
        if (const auto sound = files::read_track(**clip, id)) {
            shown.add(*sound);
        }
    }

    for (uint32_t f = 0; f < std::min(info.frame_count, files::kFramesShown); ++f) {
        const auto picture = (*clip)->read(f);
        if (!picture) {
            return 0;
        }

        shown.add(files::pixels(*picture));
    }

    return shown.value();
}

Result read_file(uint64_t seed) {
    static const std::string folder = [] {
        const auto path = std::filesystem::temp_directory_path()
            / ("check_corpus_" + std::to_string(std::random_device()()));
        std::filesystem::create_directory(path);

        return path.string();
    }();

    static const struct Cleaner {
        ~Cleaner() {
            std::error_code ignored;
            std::filesystem::remove_all(folder, ignored);
        }
    } cleaner;

    const files::File file = files::make(seed);
    Hash bytes;
    bytes.add(file.bytes);
    const std::string path = folder + "/" + std::to_string(seed) + ".bik";
    std::ofstream(path, std::ios::binary)
        .write(
            reinterpret_cast<const char*>(file.bytes.data()),
            static_cast<std::streamsize>(file.bytes.size()));

    const uint64_t shown = read_clip(path, file.threads);
    std::filesystem::remove(path);

    return {bytes.value(), shown, file.description};
}

Result decode_frame(uint64_t seed) {
    const prores::Frame frame = prores::make(seed);
    Hash bytes;
    bytes.add(frame.bytes);
    std::vector<uint16_t> picture = prores::background(frame);
    const bool is_read =
        bink2::mov::decode_prores_frame(frame.bytes, frame.width, frame.height, picture);

    return {bytes.value(), is_read ? prores::hash(picture) : prores::kRefused, frame.description()};
}

// True if nothing differs and something could be compared.
bool check(const std::string& path, const char* kind, Result encode(uint64_t), unsigned jobs) {
    const std::vector<corpus::Entry> entries = corpus::read(path, kind);
    Totals totals;
    std::vector<std::thread> workers;

    for (unsigned job = 0; job < jobs; ++job) {
        workers.emplace_back([&] {
            for (size_t i; (i = totals.next++) < entries.size();) {
                const corpus::Entry& entry = entries[i];
                const Result ours = encode(entry.seed);

                if (ours.input != entry.input) {
                    ++totals.skipped;
                } else if (ours.output == entry.output) {
                    ++totals.matching;
                } else {
                    ++totals.different;
                    std::printf(
                        "%s %" PRIu64 " differs: %s\n",
                        kind,
                        entry.seed,
                        ours.description.c_str());
                }
            }
        });
    }

    for (std::thread& worker : workers) {
        worker.join();
    }

    std::printf(
        "%s: %zu match RAD, %zu differ, %zu skipped\n",
        kind,
        totals.matching.load(),
        totals.different.load(),
        totals.skipped.load());

    return totals.different == 0 && totals.matching != 0;
}

}  // namespace

int main(int argc, char** argv) {
    const corpus::Arguments arguments(argc, argv, "check_corpus <corpus.txt>");
    const bool video = check(arguments.input, "video", encode_clip, arguments.jobs);
    const bool audio = check(arguments.input, "audio", encode_stream, arguments.jobs);
    const bool input = check(arguments.input, "input", read_file, arguments.jobs);
    const bool frames = check(arguments.input, "prores", decode_frame, arguments.jobs);

    return video && audio && input && frames ? 0 : 1;
}
