#include "corpus.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

namespace corpus {
namespace {

// "0-99,200" as single numbers.
std::vector<uint64_t> parse_seeds(const std::string& text) {
    std::vector<uint64_t> seeds;
    std::istringstream parts(text);

    for (std::string part; std::getline(parts, part, ',');) {
        const size_t dash = part.find('-');
        const uint64_t first = std::strtoull(part.c_str(), nullptr, 10);
        const uint64_t last =
            dash == std::string::npos ? first : std::strtoull(part.c_str() + dash + 1, nullptr, 10);

        for (uint64_t seed = first; seed <= last; ++seed) {
            seeds.push_back(seed);
        }
    }

    return seeds;
}

}  // namespace

bool write(const std::string& path, std::string_view kind, std::span<const Entry> entries) {
    std::vector<std::string> others;

    {
        std::ifstream in(path);
        for (std::string line; std::getline(in, line);) {
            if (line.substr(0, line.find(' ')) != kind) {
                others.push_back(line);
            }
        }
    }

    std::ofstream out(path);
    for (const std::string& line : others) {
        out << line << '\n';
    }
    for (const Entry& e : entries) {
        if (!e.has_result()) {
            continue;
        }
        char line[80];

        std::snprintf(
            line,
            sizeof(line),
            " %" PRIu64 " %016" PRIx64 " %016" PRIx64 "\n",
            e.seed,
            e.input,
            e.output);
        out << kind << line;
    }

    if (!out.flush()) {
        std::fprintf(stderr, "Can't write %s.\n", path.c_str());
    }

    return static_cast<bool>(out);
}

std::vector<Entry> read(const std::string& path, std::string_view kind) {
    std::vector<Entry> entries;
    std::ifstream in(path);

    for (std::string line; std::getline(in, line);) {
        std::istringstream fields(line);
        std::string of;
        Entry e;

        if (fields >> of >> e.seed >> std::hex >> e.input >> e.output && of == kind) {
            entries.push_back(e);
        }
    }

    return entries;
}

Arguments::Arguments(int argc, char** argv, const char* usage)
    : jobs(std::max(1u, std::thread::hardware_concurrency())) {
    std::string list = "0-99";
    bool is_valid = argc > 1;

    if (is_valid) {
        input = argv[1];
    }
    for (int i = 2; i < argc; i += 2) {
        const std::string option = argv[i];
        const std::string value = i + 1 < argc ? argv[i + 1] : "";

        if (value.empty()) {
            is_valid = false;
        } else if (option == "--seeds") {
            list = value;
        } else if (option == "--jobs") {
            jobs = static_cast<unsigned>(std::max(1, std::atoi(value.c_str())));
        } else if (option == "--save") {
            save = value;
        } else if (option == "--record") {
            record = value;
        } else {
            is_valid = false;
        }
    }

    seeds = parse_seeds(list);
    if (is_valid) {
        return;
    }

    std::fprintf(
        stderr,
        "%s [--seeds 0-99,200] [--jobs N] [--save folder] [--record file]\n",
        usage);
    std::exit(2);
}

}  // namespace corpus
