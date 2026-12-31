[← Documentation home](../../README.md) · [Building](building.md)

# First steps

This page takes one clip through both tools and then through a small program. It needs a
[finished build](building.md) and, for its first two steps, ffmpeg.

## Make an input

The encoder reads uncompressed formats. Let ffmpeg turn any video into a Y4M file for the
pictures and a WAV file for the sound:

```sh
ffmpeg -i input.mp4 -pix_fmt yuv420p input.y4m
ffmpeg -i input.mp4 -vn -c:a pcm_s16le input.wav
```

If you have no video at hand, use `tests/encoder/oracle/b2_rates/in/seq15.y4m` and leave out
the sound.

## Encode it

```sh
./build/bink2_encode input.y4m movie.bk2 --audio input.wav
```

```text
Wrote 120 frame(s), 922708 bytes (KB2n, 640x360).
```

`KB2n` is the newest version of Bink 2 and the default. Without other options, the encoder
chooses a data rate from the size of the picture.
[Quality and size](../guides/encoding/quality-and-size.md) shows how to choose it yourself.

## Look at it

```sh
./build/bink2_info movie.bk2
```

```text
File:          movie.bk2
Format:        KB2n (Bink 2)
Resolution:    640x360
Frames:        120
Frame Rate:    30/1 (30 fps)
Alpha / HDR:   No / No
Slices:        4
Audio Tracks:  1
CPU Features:  SSE2=1 SSSE3=1 AVX2=1 CPUs=32
  Track[0]: id=0 freq=48000Hz ch=1 flags=0x5 max_bytes=72960
```

[`bink2_info`](../reference/bink2-info.md#what-it-prints) explains each line.

## Convert it back

```sh
./build/bink2_info movie.bk2 --to-mp4 back.mp4
```

This decodes the file and lets ffmpeg write H.264 and AAC.
[Converting Bink files](../guides/converting-bink-files.md) has the other formats.

## Decode it in a program

Save this as `decode.cpp`:

```cpp
#include "bink2/bink2.hpp"

#include <cstdint>
#include <cstdio>
#include <vector>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: decode <file>\n");
        return 1;
    }

    auto opened = bink2::BinkDecoder::open(argv[1]);
    if (!opened) {
        std::fprintf(stderr, "%s\n", opened.error().message.c_str());
        return 1;
    }
    bink2::BinkDecoder& movie = **opened;

    const uint32_t pitch = movie.width() * 4;
    std::vector<uint8_t> pixels(size_t{pitch} * movie.height());

    for (uint32_t i = 0; i < movie.total_frames(); ++i) {
        if (auto ok = movie.do_frame(); !ok) {
            std::fprintf(stderr, "frame %u: %s\n", i + 1, ok.error().message.c_str());
            return 1;
        }

        auto skipped = movie.copy_to_buffer(
            pixels.data(),
            static_cast<int32_t>(pitch),
            movie.height(),
            0,
            0,
            bink2::SurfaceFormat::BGRA32);
        if (!skipped) {
            std::fprintf(stderr, "%s\n", skipped.error().message.c_str());
            return 1;
        }

        // `pixels` now holds the frame, top row first.

        movie.next_frame();
    }

    std::printf("decoded %u frames of %ux%u\n", movie.total_frames(), movie.width(), movie.height());
}
```

Build it with the CMake file from [Building](building.md#use-it-in-another-project), then run it:

```text
decoded 120 frames of 640x360
```

## Next

| To | Read |
|---|---|
| Play a file at the right speed, with sound | [Playback](../guides/decoding/playback.md) and [Sound](../guides/decoding/sound.md) |
| Get more out of the encoder | [Encoding](../guides/encoding/README.md) |
| Use C | [C interface](../guides/c-interface.md) |
| Understand the format | [Specifications](../specifications/README.md) |
