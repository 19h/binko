// The movie starts at the number after a colon in the player's string table, which is a
// resource of the program.
#include "formats/player_file.hpp"

#include <cstddef>

namespace bink2 {
namespace {

// Reads a program file; positions outside of it read as 0.
class Program {
public:
    explicit Program(std::span<const uint8_t> bytes)
        : bytes_(bytes) {
    }

    [[nodiscard]] uint32_t word(uint64_t at) const noexcept {
        return byte(at) | byte(at + 1) << 8;
    }

    [[nodiscard]] uint32_t dword(uint64_t at) const noexcept {
        return word(at) | word(at + 2) << 16;
    }

    struct Resource {
        uint64_t at{0};
        uint32_t bytes{0};
    };

    // A block of 16 strings, in whatever language comes first.
    [[nodiscard]] std::optional<Resource> string_block(uint32_t number) const {
        constexpr uint32_t kPe = 0x00004550;
        constexpr uint32_t kStrings = 6;
        const uint64_t pe = dword(0x3C);

        if (word(0) != 0x5A4D || dword(pe) != kPe) {
            return std::nullopt;
        }

        const uint64_t options = pe + 24;
        const uint64_t sections = options + word(pe + 20);
        const uint64_t directories = options + (word(options) == 0x20B ? 112 : 96);
        const auto root = file_offset(sections, word(pe + 6), dword(directories + 8 * 2));

        if (!root) {
            return std::nullopt;
        }

        const auto of_type = find(*root, kStrings);
        const auto of_block = of_type ? find(*root + *of_type, number) : std::nullopt;
        const auto entry = of_block ? find(*root + *of_block, std::nullopt) : std::nullopt;
        const auto data =
            entry ? file_offset(sections, word(pe + 6), dword(*root + *entry)) : std::nullopt;

        if (!data) {
            return std::nullopt;
        }

        return Resource{*data, dword(*root + *entry + 4)};
    }

private:
    [[nodiscard]] uint32_t byte(uint64_t at) const noexcept {
        return at < bytes_.size() ? bytes_[static_cast<size_t>(at)] : 0u;
    }

    [[nodiscard]] std::optional<uint64_t> file_offset(
        uint64_t sections,
        uint32_t count,
        uint32_t address) const {
        for (uint32_t i = 0; address != 0 && i < count; ++i) {
            const uint64_t section = sections + 40 * uint64_t{i};
            const uint32_t start = dword(section + 12);
            const uint32_t bytes = dword(section + 16);

            if (address >= start && address - start < bytes) {
                return uint64_t{dword(section + 20)} + (address - start);
            }
        }

        return std::nullopt;
    }

    // Looks up an ID in a resource directory, or takes the first entry. Returns the
    // position of what it stands for, from the start of the resources.
    [[nodiscard]] std::optional<uint32_t> find(uint64_t directory, std::optional<uint32_t> id)
        const {
        const uint32_t count = word(directory + 12) + word(directory + 14);

        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t entry = directory + 16 + 8 * uint64_t{i};

            if (!id || dword(entry) == *id) {
                return dword(entry + 4) & 0x7FFFFFFFu;
            }
        }

        return std::nullopt;
    }

    std::span<const uint8_t> bytes_;
};

}  // namespace

std::optional<uint32_t> movie_in_program(std::span<const uint8_t> bytes) {
    const Program program(bytes);
    auto strings = program.string_block(2);
    if (!strings) {
        strings = program.string_block(1);
    }

    if (!strings) {
        return std::nullopt;
    }

    const auto digit = [&](uint32_t i) {
        return program.word(strings->at + 2 * uint64_t{i}) - '0';
    };
    const uint32_t count = strings->bytes / 2;

    for (uint32_t i = 0; i < count && strings->at + 2 * uint64_t{i} < bytes.size(); ++i) {
        if (program.word(strings->at + 2 * uint64_t{i}) != ':' || digit(i + 1) > 9) {
            continue;
        }

        uint32_t offset = 0;
        for (++i; digit(i) <= 9; ++i) {
            offset = offset * 10 + digit(i);
        }

        return offset;
    }

    return std::nullopt;
}

}  // namespace bink2
