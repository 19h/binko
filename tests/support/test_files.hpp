#pragma once

// Input files for the tests of the encoder.

#include "bink2/audio/sound_source.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace bink2_test {

using Bytes = std::vector<uint8_t>;

// A directory that exists as long as the test.
class TestFiles {
public:
    TestFiles() {
        static std::atomic<int> count{0};
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();

        directory_ = std::filesystem::temp_directory_path()
            / ("bink2_clip_" + std::to_string(now) + "_" + std::to_string(count++));
        std::filesystem::create_directories(directory_);
    }

    ~TestFiles() {
        std::error_code ignored;

        std::filesystem::remove_all(directory_, ignored);
    }

    TestFiles(const TestFiles&) = delete;
    TestFiles& operator=(const TestFiles&) = delete;

    [[nodiscard]] std::string path(const std::string& name) const {
        return (directory_ / name).string();
    }

    std::string write(const std::string& name, const Bytes& bytes) const {
        std::ofstream(path(name), std::ios::binary)
            .write(
                reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));

        return path(name);
    }

    std::string write(const std::string& name, const std::string& text) const {
        return write(name, Bytes(text.begin(), text.end()));
    }

private:
    std::filesystem::path directory_;
};

// A Y4M clip; frame i has the luma 16 + 10 i.
inline Bytes y4m(uint32_t w, uint32_t h, uint32_t frames, const std::string& rate = "24:1") {
    const std::string head =
        "YUV4MPEG2 W" + std::to_string(w) + " H" + std::to_string(h) + " F" + rate + " C420jpeg\n";
    Bytes file(head.begin(), head.end());

    for (uint32_t i = 0; i < frames; ++i) {
        for (const char c : std::string("FRAME\n")) {
            file.push_back(static_cast<uint8_t>(c));
        }
        file.insert(file.end(), size_t{w} * h, static_cast<uint8_t>(16 + 10 * i));
        file.insert(file.end(), size_t{2} * ((w + 1) / 2) * ((h + 1) / 2), 128);
    }

    return file;
}

// A sawtooth of 16-bit samples.
inline bink2::SoundClip sawtooth(uint32_t rate, uint32_t channels, size_t samples, int step = 257) {
    bink2::SoundClip clip;
    clip.rate = rate;
    clip.channels = channels;
    clip.bits = 16;

    for (size_t i = 0; i < samples; ++i) {
        for (uint32_t c = 0; c < channels; ++c) {
            const auto v = static_cast<uint32_t>(i) * static_cast<uint32_t>(step) * (c + 1);
            clip.data.push_back(static_cast<uint8_t>(v));
            clip.data.push_back(static_cast<uint8_t>((v >> 8) & 0x3F));
        }
    }

    clip.total_bytes = clip.data.size();

    return clip;
}

}  // namespace bink2_test
