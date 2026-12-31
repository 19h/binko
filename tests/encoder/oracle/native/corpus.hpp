#pragma once

// Recorded results of RAD's encoders, and of its player for Bink files as input: a text
// file with a line for every seed, "video|audio|input <seed> <hash of the input> <hash
// of RAD's output>".

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace corpus {

struct Entry {
    uint64_t seed{0};
    uint64_t input{0};
    uint64_t output{0};  // 0 marks a seed without a result

    [[nodiscard]] bool has_result() const {
        return output != 0;
    }
};

// Replaces the entries of one kind.
[[nodiscard]] bool write(
    const std::string& path,
    std::string_view kind,
    std::span<const Entry> entries);

// The entries of one kind.
[[nodiscard]] std::vector<Entry> read(const std::string& path, std::string_view kind);

// The command line of the programs here: an input file and options.
struct Arguments {
    Arguments(int argc, char** argv, const char* usage);

    std::string input;
    std::vector<uint64_t> seeds;
    unsigned jobs{0};
    std::string save;
    std::string record;
};

}  // namespace corpus
