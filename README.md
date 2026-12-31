<h1 align="center">binko</h1>

<p align="center">
  A C++23 library and two command line tools for Bink video. It decodes and encodes Bink 1,
  Bink 2 and Bink Audio, plays files with sound, seeking and subtitles, prepares Bink 2
  frames for a GPU decoder, and has a C interface. The encoder writes the same bytes as
  RAD's encoder for every input in its test set.
</p>

## Build and try it

You need CMake 3.25, zlib and a compiler with the C++23 standard library. Build the project,
encode a clip that comes with the tests, and look at the result:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/bink2_encode tests/encoder/oracle/b2_rates/in/seq15.y4m clip.bk2
./build/bink2_info clip.bk2
```

```text
Wrote 20 frame(s), 1152 bytes (KB2n, 32x24).
File:          clip.bk2
Format:        KB2n (Bink 2)
Resolution:    32x24
Frames:        20
Frame Rate:    15/1 (15 fps)
Alpha / HDR:   No / No
Slices:        1
Audio Tracks:  0
CPU Features:  SSE2=1 SSSE3=1 AVX2=1 CPUs=32
```

[Building](docs/getting-started/building.md) has the requirements in detail, and
[First steps](docs/getting-started/first-steps.md) continues from here.

## Use

| To | Do |
|---|---|
| See what is in a Bink file | `bink2_info movie.bk2` |
| [Convert it to MP4](docs/guides/converting-bink-files.md) with ffmpeg | `bink2_info movie.bk2 --to-mp4 movie.mp4` |
| [Encode a video](docs/guides/encoding/README.md) with a sound file | `bink2_encode movie.y4m movie.bk2 --audio movie.wav` |
| Encode for Bink 1 at a fixed data rate | `bink2_encode movie.y4m movie.bik --bink1 --data-rate 250000` |
| [Replace the sound](docs/guides/encoding/sound.md#change-the-sound-of-a-finished-file) of a finished file | `bink2_encode movie.bk2 new.bk2 --mix sound.wav` |
| [Decode in a program](docs/guides/decoding/README.md) | Link `bink2::dec` and use `bink2::BinkDecoder` |
| [Encode in a program](docs/guides/encoding/from-code.md) | Link `bink2::clip` and call `bink2::encode_clip` |
| [Do either from C](docs/guides/c-interface.md) | Include `bink2/c_api.h` or `bink2/c_encoder.h` |

A decode loop in C++:

```cpp
#include "bink2/bink2.hpp"

#include <vector>

int main() {
    auto opened = bink2::BinkDecoder::open("movie.bk2");
    if (!opened) {
        return 1;
    }
    bink2::BinkDecoder& movie = **opened;
    std::vector<uint8_t> pixels(size_t{movie.width()} * movie.height() * 4);

    for (uint32_t i = 0; i < movie.total_frames(); ++i) {
        if (!movie.do_frame()) {
            return 1;
        }
        (void)movie.copy_to_buffer(
            pixels.data(), static_cast<int32_t>(movie.width() * 4), movie.height(),
            0, 0, bink2::SurfaceFormat::BGRA32);
        movie.next_frame();
    }
}
```

## What it supports

| | Decoder | Encoder |
|---|---|---|
| Bink 1 | `BIKf`, `BIKg`, `BIKh`, `BIKi`, `BIKk` | `BIKk` and `BIKi`; the three older ones [without a comparison](docs/reference/limits.md#encoder) |
| Bink 2 | `KB2g` to `KB2n`; `KB2f` only [with newer frames](docs/reference/limits.md#decoder) | `KB2n`, `KB2m`, `KB2j` |
| Bink Audio | 1.0, 1.1 and 2 | 1.0, 1.1 and 2 |
| Alpha plane | Yes | Yes |
| HDR | Planes or [linear floats](docs/guides/encoding/alpha-and-hdr.md#show-an-hdr-file), no pixel formats | Yes |
| Several threads | Bink 2 files with slices | Yes, with the same result |
| Input | Files and memory | Bink, Smacker, QuickTime, Y4M, AVI, WAV and [picture files](docs/guides/encoding/inputs.md) |
| Output | 8 [pixel formats](docs/reference/surface-formats.md), planes, [GPU buffers](docs/guides/decoding/gpu.md), 16-bit PCM | Files and memory |

The encoder does not read MP4, H.264 or compressed sound.
[Convert such files](docs/guides/encoding/inputs.md#convert-other-files-first) with ffmpeg first.
[Limits](docs/reference/limits.md) lists everything else that is missing or refused.

## Documentation

Begin with the first group. The others are for looking things up.

- **Getting started**
  - [Building](docs/getting-started/building.md): requirements, tests, use from another CMake project
  - [First steps](docs/getting-started/first-steps.md): encode, inspect, convert and decode one clip
- **Guides**
  - [Converting Bink files](docs/guides/converting-bink-files.md): MP4, Y4M, WAV and pictures
  - [Encoding](docs/guides/encoding/README.md)
    - [Inputs](docs/guides/encoding/inputs.md): files, picture series, lists
    - [Quality and size](docs/guides/encoding/quality-and-size.md): data rates, peaks, key frames
    - [Filters](docs/guides/encoding/filters.md): size, frame rate, color, noise
    - [Sound](docs/guides/encoding/sound.md): codecs, levels, tracks, finished files
    - [Alpha and HDR](docs/guides/encoding/alpha-and-hdr.md)
    - [Encoding from code](docs/guides/encoding/from-code.md): whole files and frames in memory
  - [Decoding](docs/guides/decoding/README.md)
    - [Playback](docs/guides/decoding/playback.md): timing, seeking, looping, subtitles
    - [Sound](docs/guides/decoding/sound.md): track data and sound backends
    - [Threads](docs/guides/decoding/threads.md)
    - [GPU decoding](docs/guides/decoding/gpu.md)
  - [C interface](docs/guides/c-interface.md)
  - [Troubleshooting](docs/guides/troubleshooting.md)
- **[Architecture](docs/architecture/README.md)**: the libraries, and the way of a frame through them
  - [Decoder](docs/architecture/decoder.md)
  - [Encoder](docs/architecture/encoder.md)
  - [Source map](docs/architecture/source-map.md): which directory does what
- **Reference**
  - Tools: [`bink2_info`](docs/reference/bink2-info.md), [`bink2_encode`](docs/reference/bink2-encode.md), [numbers, frame lists and file lists](docs/reference/value-syntax.md)
  - Libraries: [C++ decoder](docs/reference/cpp-decoder.md), [C++ encoder](docs/reference/cpp-encoder.md), [C functions](docs/reference/c-functions.md)
  - Values: [open options and flags](docs/reference/open-options.md), [pixel formats](docs/reference/surface-formats.md), [errors](docs/reference/errors.md)
  - [Build options](docs/reference/build-options.md)
  - [Limits](docs/reference/limits.md)
- **[Specifications](docs/specifications/README.md)** of the file format: versions and conventions
  - [Container](docs/specifications/container.md)
  - [Bink 1 video](docs/specifications/bink1-video.md)
  - [Bink 2 video](docs/specifications/bink2-video.md)
  - [Bink Audio](docs/specifications/audio.md)
  - [GPU buffers](docs/specifications/gpu-buffers.md)
- **Development**
  - [Contributing](CONTRIBUTING.md)
  - [Rules for every change](AGENTS.md): review of the documentation, format and size of files
  - [Tests](docs/development/testing.md): how to run them and what each one needs
  - [Verification](docs/development/verification.md): what is compared, and what is not
  - [Writing documentation](docs/development/documentation.md)

## License

This repository does not state a license. Two of its files are ported from musl and keep the
terms of their authors: see [Third-party notices](THIRD_PARTY_NOTICES.md).

## Trademarks

*Bink* and *Bink 2* are trademarks of RAD Game Tools / Epic Games, Inc. This project is
independent. It is not affiliated with them or endorsed by them.
