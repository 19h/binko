# binko

A modern **C++23** decoder for **Bink 1** (`BIKf`–`BIKk`) and **Bink 2** (`KB2f`–`KB2n`) video and **Bink Audio v1 / v2**, built for high throughput, modular integration, and bit-exact decoding fidelity, and an [encoder](#encoder) that writes the same bytes as RAD's own.

- **One external dependency** — zlib (for compressed OpenEXR and PNG input of the encoder), besides standard C++23 and POSIX/Win32 threads.
- **Bit-exact video parity** — verified 0-diff byte-for-byte on Y, Cr, Cb, Alpha, and blitted RGBA32 output against RAD's reference runtime across production `KB2j` and `KB2n` streams (from `512×512` alpha loops up to `3840×2160` 4K UHD, odd widths, non-16 heights, and 7-thread async slice decoding).
- **Native Bink Audio v2 (`0x40000000`)** — full DCT-III / split-radix FFT pipeline with SSSE3 split magnitude/sign unpacking, stereo interleaving, planar output, and overlap-add crossfading.
- **Runtime SIMD dispatch + portable scalar fallback** — SSE2, SSSE3, and AVX2 kernels dispatched via CPUID (`BINK2_ENABLE_SIMD=OFF` compiles cleanly as pure portable C++23).
- **Dual API** — idiomatic C++23 (`std::expected`, `std::span`, RAII) plus a clean C17 ABI facade (`include/bink2/c_api.h`).

---

## Architecture

```mermaid
flowchart LR
    A["FileIO / MemoryIO<br/>(Ring Preload & Seeking)"] --> B["BinkDecoder<br/>(Container & Frame Index)"]
    B --> C1["Bink 1 Decoder<br/>(BIKf–BIKk Bundles + IDCT)"]
    B --> C2["Bink 2 Multi-Slice Decoder<br/>(KB2f–KB2n · 1–8 Slices · AsyncPool)"]
    B --> C3["Bink Audio v1 / v2<br/>(Split-Radix FFT · DCT-III · Crossfade)"]
    B --> C4["SRT Subtitles<br/>(UTF-8/16 · Binary Search)"]
    C2 --> D1["3-Pass Deblocker<br/>(DC blur · UandD · LtoR)"]
    C2 --> D2["BinkGPU Export<br/>(DC / AC / MV Buffers)"]
    C1 --> E["SIMD Blitter<br/>(11 Pixel Formats · Custom Colorspace)"]
    D1 --> E
    C3 --> F["ISoundBackend / AudioTrackStream<br/>(16-bit PCM Ring)"]
```

### Feature Summary

| Subsystem | Capabilities |
|---|---|
| **Bink 2 Video** | `KB2f`–`KB2n` (`2.0` through `2.7n+`), Y/Cr/Cb + Alpha (including constant-alpha fast path) + HDR `H` plane, 1–8 slices, MTF block-type coding, Exp-Golomb-0 motion vectors with exact 4-case median prediction & new/legacy clamp, 6-tap half-pel Muratori luma & quarter-pel bilinear chroma motion compensation, partial bottom superblock (`height % 32 == 16`) off-screen DC prediction, 3-pass deblocking (DC blur, `UandD`, `LtoR`) with RLE suppression masks. |
| **Bink 1 Video** | `BIKf`–`BIKk` (including `BIKk` / Bink 1.1 and `BIKf`/`BIKg` R/B chroma swap), all 16 block types, 11-bundle adaptive Huffman/MTF decoders, Bink 1 integer IDCT, alpha plane, and dirty-rect tracking. |
| **BinkGPU Path** | `get_gpu_data_buffers_info` / `register_gpu_data_buffers` + `bink2_gpu_begin_frame` / `bink2_gpu_decode_slices` exporting raw intra DCs, predicted inter DCs, 4-byte-aligned AC streams, per-slice AC ranges, motion vectors, and deblock flags. |
| **Audio (v1 & v2)** | Bink Audio v1 and Bink Audio v2 (`0x40000000`), 29-bit float headers, 96-entry undecibel critical-band quantization, SSSE3 split magnitude/sign unpacker, unnormalized DCT-III via split-radix FFT, SSE2 overlap-add crossfade, multi-track selection, `AudioTrackStream`, and `SoftwareSoundBackend`. |
| **Blitter** | YCbCr(A)→RGB conversion for 11 output formats (`RGBA32`, `BGRA32`, `ARGB32`, `RGB32`, `RGB24`, `BGR24`, `RGB565`, `RGB555`, `RGB4444`, `RGB5551`, `R10G10B10A2`), custom 4×4 colorspace matrices, sub-rect blitting (`copy_to_buffer_rect`), and SSE2/AVX2 fast paths. |
| **Concurrency & I/O** | 7-worker `std::jthread` `AsyncPool`, lock-free slice assignment, race-free per-slice deblocking in RAD's order (the last slice to finish at a seam deblocks it), buffered `FileIO` with ring preloading & bandwidth simulation, zero-copy `MemoryIO`, and custom allocator hooks. |
| **Tooling & Tests** | `bink2_info` CLI (stream inspection, direct zero-temp `--to-mp4` H.264/AAC conversion with multi-track audio & SRT muxing, native `--dump-y4m` pipe, PPM/WAV dumps, multi-threaded benchmarks), `bink2_encode` CLI, a self-contained unit/end-to-end suite (`bink2_tests`), and recorded results of RAD's encoder that the encoder is checked against. |

---

## Verification & Performance

Tested on real production `KB2j` and `KB2n` assets across `512×512`, `1280×720`, `1407×1600` (odd width), `1635×720` (odd width + partial bottom SB), `1920×850`, `1920×1080` (with and without alpha, 1–4 audio tracks), `2048×558`, `2560×1440`, and `3840×2160` (4K UHD):

- **Pixel parity**: **100% bit-exact** (0 differing bytes across Y, Cr, Cb, Alpha, and RGBA32) vs RAD's reference decoder in both single-threaded and multi-threaded (`3`, `4`, `7` async workers) modes.
- **Sanitizers & warnings**: Compiles with **0 warnings** (`-Wall -Wextra -Wpedantic -Wshadow -Wcast-align`) under Clang 23 and GCC 15; passes all unit tests and multi-slice real-video runs under **ASan + LSan + UBSan** as well as `-DBINK2_ENABLE_SIMD=OFF`.
- **Throughput** (Clang 23 `-O3`, x86-64 AVX2/SSE2, `bink2_info` video decode):
  - `1920×1080` (4 slices, 4 threads): **~800 FPS** (60 frames in 75 ms)
  - `1920×1080` (8 slices, 7 threads): **~1,500 FPS** (30 frames in 20 ms)
  - `2560×1440` (8 slices, 7 threads): **~810 FPS** (120 frames in 148 ms)
  - `3840×2160` 4K UHD (4 slices, 4 threads): **~290–640 FPS** (120 frames in 410 ms)

---

## Building

Requires **CMake 3.25+**, **zlib** and a **C++23** compiler (GCC 13+, Clang 17+, or MSVC 19.36+). Two of the encoder tests also need Python 3, one of them with NumPy.

```bash
# Release build with x86-64 SIMD enabled (default)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### Build Options

| Option | Default | Description |
|---|---|---|
| `BINK2_BUILD_TESTS` | `ON` | Build `bink2_tests` unit & end-to-end suite |
| `BINK2_BUILD_TOOLS` | `ON` | Build the `bink2_info` and `bink2_encode` CLI utilities |
| `BINK2_ENABLE_SIMD` | `ON` | Enable x86-64 SSE2/SSSE3/AVX2 runtime-dispatched kernels |
| `BINK2_ENABLE_SANITIZERS` | `OFF` | Enable ASan + UBSan (GCC/Clang development builds) |

```bash
# Pure portable scalar C++23 build (no x86 SIMD intrinsics)
cmake -S . -B build-scalar -DCMAKE_BUILD_TYPE=Release -DBINK2_ENABLE_SIMD=OFF
cmake --build build-scalar -j && ctest --test-dir build-scalar --output-on-failure

# Debug build with AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DBINK2_ENABLE_SANITIZERS=ON
cmake --build build-asan -j && ctest --test-dir build-asan --output-on-failure
```

---

## CLI Usage (`bink2_info`)

```bash
# Inspect container headers, slices, and audio tracks
./build/bink2_info video.bk2

# Convert directly to H.264/AAC MP4 via ffmpeg (zero temp video frames, all audio tracks preserved)
./build/bink2_info video.bk2 --to-mp4 output.mp4 --crf 18 --preset fast --threads 7

# Stream native 4:2:0 YUV4MPEG2 (Y4M) directly into any encoder
./build/bink2_info video.bk2 --threads 7 --dump-y4m - | ffmpeg -f yuv4mpegpipe -i - -c:v libx265 out.mp4

# Decode 60 frames across 7 async worker threads, dumping PPM frames and Track 0 WAV
./build/bink2_info video.bk2 --frames 60 --threads 7 --dump-ppm out/frame_ --dump-wav out/audio.wav

# Load an external UTF-8/UTF-16 .srt subtitle file (also muxed into --to-mp4 as mov_text)
./build/bink2_info video.bk2 --srt subs.srt --to-mp4 output.mp4
```

---

## Quick Start

### C++23 API

```cpp
#include <bink2/bink2.hpp>
#include <array>
#include <cstdint>
#include <iostream>
#include <vector>

int main() {
    bink2::OpenOptions opts{};
    opts.open_flags = bink2::OpenFlags::Alpha;

    auto dec_res = bink2::BinkDecoder::open("movie.bk2", opts);
    if (!dec_res) {
        std::cerr << "Open failed: " << dec_res.error().message << "\n";
        return 1;
    }
    auto& dec = **dec_res;

    // Optional: spin up 4 async slice workers for parallel Bink 2 decoding.
    constexpr std::array<uint32_t, 4> workers = {0, 1, 2, 3};
    for (uint32_t id : workers) {
        (void)bink2::AsyncPool::instance().start_thread(id);
    }

    std::vector<uint8_t> rgba(static_cast<size_t>(dec.width()) * dec.height() * 4u);

    for (uint32_t f = 0; f < dec.total_frames(); ++f) {
        if (auto r = dec.do_frame_async_multi(workers); !r) break;
        if (auto w = dec.do_frame_async_wait(-1); !w) break;

        // Convert YCbCr(A) planes to RGBA32 (or read dec.active_frame_planes() directly for GPU upload).
        (void)dec.copy_to_buffer(
            rgba.data(), static_cast<int32_t>(dec.width() * 4u),
            dec.height(), 0, 0, bink2::SurfaceFormat::RGBA32);

        // Pull decoded 16-bit PCM from Track 0 if present.
        if (auto* snd = dynamic_cast<bink2::SoftwareSoundBackend*>(dec.sound_backend(0))) {
            std::vector<int16_t> pcm(snd->queued_bytes() / sizeof(int16_t));
            const size_t samples = snd->pull_pcm(pcm, /*apply_gain=*/false);
            (void)samples;
        }

        dec.next_frame();
    }

    bink2::AsyncPool::instance().stop_all();
    return 0;
}
```

### C17 ABI (`bink2/c_api.h`)

```c
#include <bink2/c_api.h>
#include <stdlib.h>

void decode_c(const char* path) {
    Bink2HBINK h = bink2_open(path, 0x00100000u /* Alpha */);
    if (!h) return;

    uint32_t w = bink2_get_width(h);
    uint32_t hgt = bink2_get_height(h);
    uint8_t* rgba = (uint8_t*)malloc((size_t)w * hgt * 4u);

    for (uint32_t f = 0; f < bink2_get_total_frames(h); ++f) {
        if (!bink2_do_frame(h)) break;
        bink2_copy_to_buffer(h, rgba, (int32_t)(w * 4u), hgt, 0, 0, 6u /* RGBA32 */);
        bink2_next_frame(h);
    }

    free(rgba);
    bink2_close(h);
}
```

### CMake Integration

```cmake
add_subdirectory(binko) # or FetchContent
target_link_libraries(your_target PRIVATE bink2::dec)  # decoder and packet encoders
target_link_libraries(your_target PRIVATE bink2::clip) # also encodes whole files
```

---

## Encoder

`bink2_encode` and the library `bink2::clip` write Bink 1 (`BIKk`, `BIKi`) and Bink 2 (`KB2n`, `KB2m`, `KB2j`) files with Bink Audio. The aim is not merely a valid file but the one that RAD's own encoder writes from the same input and settings, byte for byte.

```bash
# Bink 2 at RAD's automatic data rate
./build/bink2_encode clip.y4m clip.bk2

# Bink 1 from frame_0001.png to frame_0015.png, with a data rate in bytes per second and a sound file
./build/bink2_encode 'frame_????.png*1-15' clip.bik --bink1 --data-rate 250000 --audio music.wav

# Put a sound into a finished file without touching its pictures (RAD's BinkMix)
./build/bink2_encode clip.bk2 mixed.bk2 --mix music.wav --track-id 1

# All options, each with the RAD switch that it stands for
./build/bink2_encode --help
```

The input can be:

- a Bink file, or a Smacker file, also inside a program (`.exe`, `.scr`)
- a QuickTime file with uncompressed, Animation, PNG, Photo JPEG or ProRes pictures and PCM or IMA ADPCM sound
- `.y4m` (8 bits, 4:2:0, 4:2:2 or 4:4:4 with alpha), or uncompressed `.avi`
- `.wav` (also `RF64`), or an `.avi` without pictures. Such a clip has 4x4 pixels, like RAD's
- PNG, JPEG, BMP, TGA, TIFF, PNM and OpenEXR pictures, or a numbered series of them
- one of RAD's `.lst` lists of such files

As in RAD, the extension says which reader is tried first, and the content counts if that one can't read the file. For `--mix`, `file|offset` opens a Bink file that lies inside another file.

```cpp
#include <bink2/encoder/clip_encoder.hpp>
#include <fstream>
#include <iostream>

int main() {
    bink2::ClipEncodeOptions options;  // RAD's defaults
    options.quality = 0.5;             // like /DataRateByQuality0.5
    const auto clip = bink2::encode_clip("clip.y4m", options);
    if (!clip) {
        std::cerr << clip.error().message << "\n";
        return 1;
    }
    std::ofstream("clip.bk2", std::ios::binary)
        .write(reinterpret_cast<const char*>(clip->file.data()), static_cast<std::streamsize>(clip->file.size()));
}
```

To encode frames from memory, or as they are made, give `encode_bink1_sequence` or `encode_bink2_sequence` (`bink2/container/sequence_encoder.hpp`) a `FrameReader`; both need only a few frames at a time. The C interface is `bink2/c_encoder.h`; it takes the options of the command line tool.

### How the encoder was made

RAD's encoder served as a black box: nothing but its output was used. The same input and settings were given to it and to this encoder, the two files were compared byte for byte, and the first difference was reduced to a small picture, sound or setting that showed the one rule behind it. Varying one parameter at a time (a pixel value, a quantiser, a frame size, a switch) exposed how a rule behaves at its boundaries, which way it rounds, and which candidate wins a tie. Each rule found this way went into the code and was then checked against many more runs, including the generated sets below. This is how all of the encoder was worked out: the input readers and filters, the audio and video analyses, the block and mode decisions, the rate control, and the container.

### How the encoder is checked

The tests generate their input and compare the results with recorded hashes:

| Test | Compares |
|---|---|
| `native_corpus_matches_rad` | 1,004 random clips, 2,000 random sound streams, and what is read from 2,913 Bink files and 3,000 ProRes frames, valid and damaged (`native/corpus.txt`) |
| `fuzz_corpus_matches_rad` | 7,998 runs of the command line with generated files and switches (`fuzz_corpus.json`), with pictures of up to 7680x4320, and up to 16,000 pixels in one direction. RAD rejects 1,274 of them. For 253, its file contains uninitialised memory, and the one that it writes with zeroed memory counts |
| `cli_oracle_byte_exact` | 981 chosen cases (`goldens.sha256`) |

### Limits

- Markers `BIKf`, `BIKg` and `BIKh` can be written, but no encoder was available to compare them with.
- RAD has no readers of its own for MP4 and compressed AVI files, H.264 and similar QuickTime files, compressed sound such as MP3 or AAC, and sound in containers such as AIFF or FLAC. It leaves them to Media Foundation, so the result depends on the Windows version. This encoder refuses them. The same goes for Photo JPEG, PNG and 8-bit 4:2:2 in QuickTime files that are called `.mp4` or `.avi`; as `.mov` they work.
- AVI and WAV files can name the speakers of their channels. Where GStreamer would mix ceiling speakers, or turn silence into noise (8 bits, fewer speakers than channels), this encoder refuses the file.
- Some files of RAD's contain bytes of uninitialised memory. For those, this encoder writes what RAD writes when that memory is zero. This happens in about one of five BinkMix files (the size of the largest sound frame in the header), in small Bink 2 files, and with damaged input. If a picture of a damaged file shows such memory, there is a warning.
- RAD's result varies from run to run where slices of a ProRes 4:2:2 frame are damaged. This encoder shows what RAD shows most of the time. On processors without AVX, RAD decodes ProRes with other arithmetic.
- Damaged Bink files are read as RAD reads them, except where its decoders let old memory into the output: random data in Bink 1 frames, and the chroma of `BIKf` to `BIKh` files, which RAD's encoder takes from another place when it decodes with several threads (`/CPUs1` avoids that). In a Bink 2 file whose only frame isn't a key frame, RAD's picture depends on the processor. After bad data in one slice, RAD skips the slices of threads that haven't started yet, so its result can change from run to run; this encoder does what RAD does when all threads have started.
- The file has 16 bits for the rate of a sound track. RAD writes tracks above 65,535 Hz with a wrong rate, and players turn them into noise. This encoder does the same, and reads such files as RAD does.
- A clip can have up to 100 million frames, and there must be enough memory for the finished file. RAD writes files with more than a million frames, or more than 4 GB, but its player refuses the former.
- RAD takes `pow`, `log` and similar functions from the C runtime and reads Y4M and AVI files, and unusual WAV files, through Media Foundation, so its result depends on the system. This encoder follows Wine 10, whose Media Foundation is GStreamer. On Windows, a rounding difference in the functions can change a file once in a while, and Media Foundation may convert colours differently. This encoder has its own copies of Wine's functions (`src/core/runtime_math.cpp`), so its output does not depend on the system it runs on.
- GStreamer estimates the length of a Y4M file from its size, and this encoder does the same. Clips with tiny pictures get a few more frames, which repeat the last one, and clips with very large pictures can lose the last one. A single 8K picture at 24 frames per second is refused. Interlaced files are refused. For 4:2:2 with an odd width, some 4:4:4 files with only one line, and damage behind the first second and a half, RAD's result varies or isn't known.
- In Bink 2 pictures with more than about 12,000 pixels in one direction, RAD can overwrite the start of a frame's data with its deblocking flags. Such frames are damaged in RAD's file, and in this encoder's as well.
- `/OutputSndRate-1` isn't comparable, because RAD then writes uninitialised memory. Filters may not make pictures of more than 2^31 pixels.
- GStreamer converts tall pictures in slices, one per processor. For AVI files with a palette this shows at the edges of the slices, and the encoder assumes that there are enough processors for slices of 200 lines.

---

## Third-party code

`src/core/runtime_math.cpp` and `src/core/runtime_math_tables.hpp` are ported from [musl](https://musl.libc.org) 1.2.5 (MIT licence). The notices of its authors, Arm Limited and Sun Microsystems are in the first file.

## Disclaimer

This is an independent implementation created for interoperability, tooling, and preservation. RAD's encoder was used as a black box to learn the rules that the encoder here follows (see [How the encoder was made](#how-the-encoder-was-made)). *Bink* and *Bink 2* are trademarks of RAD Game Tools / Epic Games, Inc.; this project is not affiliated with or endorsed by them.
