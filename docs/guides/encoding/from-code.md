[← Encoding](README.md) · [C++ encoder reference](../../reference/cpp-encoder.md)

# Encoding from code

There are three ways to encode in C++. They go from the simplest to the one with the most
control. For C, see [C interface](../c-interface.md#encode).

| You have | Use | Library |
|---|---|---|
| A file, and options as for the tool | `encode_with_options` | `bink2::clip` |
| A file, and settings in your program | `encode_clip` | `bink2::clip` |
| Pictures in memory | `encode_bink2_sequence` or `encode_bink1_sequence` | `bink2::dec` |

All functions return `Expected<T>`, which is `std::expected<T, bink2::Error>`.

## With the options of the tool

```cpp
#include "bink2/encoder/encode_options.hpp"

#include <string>
#include <utility>
#include <vector>

bink2::Expected<bink2::EncodedClip> encode(const std::string& input) {
    const std::vector<std::string> arguments{"--bink1", "--data-rate", "250000"};

    auto options = bink2::parse_encode_options(arguments);
    if (!options) {
        return std::unexpected(options.error());
    }

    return bink2::encode_with_options(input, std::move(*options));
}
```

The [reference](../../reference/bink2-encode.md) lists the options. `EncodedClip::file` holds the
complete Bink file, and `EncodedClip::warnings` says what was wrong with the input.

## With settings

```cpp
#include "bink2/encoder/clip_encoder.hpp"

bink2::ClipEncodeOptions options;
options.quality = 0.5;
options.use_alpha = true;

auto clip = bink2::encode_clip("movie.mov", std::move(options));
```

## From memory

`encode_bink2_sequence` asks a function for one picture after the other. You give it the number
of bytes for each frame, and then put the encoded frames into a file:

```cpp
#include "bink2/container/container_writer.hpp"
#include "bink2/container/sequence_encoder.hpp"

#include <cstdint>
#include <utility>
#include <vector>

using namespace bink2;

Expected<std::vector<uint8_t>> encode_pictures() {
    constexpr uint32_t kWidth = 320;
    constexpr uint32_t kHeight = 180;
    constexpr uint32_t kFrames = 30;
    constexpr uint32_t kFps = 30;
    constexpr uint32_t kDataRate = 200'000;  // bytes per second

    std::vector<uint8_t> y(kWidth * kHeight);
    std::vector<uint8_t> cr(kWidth / 2 * (kHeight / 2), 128);
    std::vector<uint8_t> cb(kWidth / 2 * (kHeight / 2), 128);

    const FrameReader read = [&](size_t index) -> Expected<VideoFrameView> {
        for (uint32_t row = 0; row < kHeight; ++row) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                y[row * kWidth + x] = static_cast<uint8_t>(x + row + 4 * index);
            }
        }

        VideoFrameView frame;
        frame.y = {y.data(), kWidth, kHeight, kWidth};
        frame.cr = {cr.data(), kWidth / 2, kHeight / 2, kWidth / 2};
        frame.cb = {cb.data(), kWidth / 2, kHeight / 2, kWidth / 2};

        return frame;
    };

    Bink2SequenceOptions options;
    options.fps_num = kFps;
    options.fps_den = 1;
    options.targets.assign(kFrames, kDataRate / kFps);
    options.peaks.assign(kFrames, 3 * kDataRate / kFps);
    options.video.slice_count = 4;

    auto sequence = encode_bink2_sequence(options, kWidth, kHeight, kFrames, read);
    if (!sequence) {
        return std::unexpected(sequence.error());
    }

    ContainerOptions container;
    container.marker = options.video.marker;
    container.width = kWidth;
    container.height = kHeight;
    container.frame_rate = options.fps_num;
    container.frame_rate_div = options.fps_den;
    container.flags = static_cast<uint32_t>(OpenFlags::YCrCbNew)
        | bink2_container_slice_flags(options.video.slice_count, kHeight);
    container.extended_header = std::move(sequence->extended_header);

    return build_bink_container(container, sequence->frames);
}
```

Rules for the reader function:

- There are normally two passes. Each asks for all frames, in order, starting at 0.
- The planes must stay valid until the next call.
- The function may be called on another thread, but never by two threads at once.

Rules for the pictures:

- The planes are 8-bit Y, Cr and Cb, with half the width and height for Cr and Cb. Round odd sizes
  up.
- The flag `YCrCbNew` says that the values use the full range from 0 to 255. Leave it out for
  the limited range of BT.601.

`rate_control.hpp` has the function `automatic_data_rate`, which gives the rate that the tool uses
by default. To add sound, encode it with `BinkAudioEncoder`, put its chunks into
`ContainerFrame::audio_chunks`, and describe the tracks in `ContainerOptions::tracks`. The easier
way is `mix_sound`, which adds sound to a finished file.
