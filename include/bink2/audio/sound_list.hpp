#pragma once

#include "bink2/encoder/clip_sound.hpp"
#include "bink2/encoder/input_list.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace bink2 {

// The files of a list or a series, with their sound converted to one format.
class SoundList {
public:
    struct File {
        std::vector<int16_t> pcm;    // interleaved
        std::vector<uint64_t> ends;  // the sample counts at which a read stops short; the last
                                     // is the end of the file
        uint64_t length{0};          // in samples, as announced
        std::vector<uint64_t> not_numbers{};  // places in pcm, see copy_sound
    };

    [[nodiscard]] static Expected<SoundList> open(
        const ClipSoundSource& source,
        uint32_t rate,
        uint32_t channels);

    // nullptr when RAD can't open the sound of the file.
    [[nodiscard]] const File* find(const InputEntry& entry);

    [[nodiscard]] uint32_t rate() const noexcept {
        return rate_;
    }

    [[nodiscard]] uint32_t channels() const noexcept {
        return channels_;
    }

    [[nodiscard]] uint64_t length() const noexcept {  // that all files announce together
        return length_;
    }

    [[nodiscard]] const InputWalker& walker() const noexcept {
        return walker_;
    }

private:
    SoundList(InputWalker walker, uint32_t rate, uint32_t channels)
        : walker_(std::move(walker))
        , rate_(rate)
        , channels_(channels) {
    }

    [[nodiscard]] Expected<File> convert(const ClipSoundSource::Part& part) const;

    InputWalker walker_;
    uint32_t rate_;
    uint32_t channels_;
    uint64_t length_{0};

    std::function<std::optional<ClipSoundSource::Part>(const InputEntry&)> open_;
    std::deque<std::pair<InputEntry, std::optional<File>>> files_;
    size_t next_{0};  // where the next file is likely to be
};

// Reads a list as RAD does. The encoder pads a read that comes up short with
// silence, so the places where that happens matter.
class SoundListReader {
public:
    SoundListReader(
        SoundList& list,
        std::vector<SampleRange> ranges,
        std::optional<int64_t> offset);

    // Gets everything that RAD measures the sound level of, from now on.
    void set_listener(std::vector<int16_t>* heard) noexcept {
        heard_ = heard;
    }

    // Reads up to out.size() values of the interleaved track.
    size_t read(std::span<int16_t> out) {
        return offset_ ? read_shifted(out, *offset_) : read_files(out);
    }

    // Goes on until there is nothing to read.
    void read_rest();

    // Starts over, as RAD does for its second pass and to repeat the sound.
    void rewind() noexcept;

    // The rest of the list for a list that has it as one of its files.
    [[nodiscard]] SoundList::File as_file();

private:
    size_t read_files(std::span<int16_t> out);
    size_t read_shifted(std::span<int16_t> out, int64_t offset);

    // Reads up to `most` samples. put gets the file, and in it the place of the first value,
    // the number of values, and the place `rest` for copy_sound. Returns how many samples
    // there were.
    template<class Put> uint64_t read_file(uint64_t most, const Put& put);

    SoundList* list_;
    InputWalker walker_;
    std::vector<SampleRange> ranges_;
    std::optional<int64_t> offset_;
    std::vector<int16_t>* heard_{nullptr};
    uint64_t used_{0};  // samples in the ranges

    const SoundList::File* file_{nullptr};
    size_t piece_{0};       // of the file, see File::ends
    uint64_t in_file_{0};   // samples read of the file
    uint64_t at_{0};        // samples read of the list, also those outside of the ranges
    uint64_t returned_{0};  // with an offset
    bool is_done_{false};
    bool has_skipped_{false};
};

}  // namespace bink2
