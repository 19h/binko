# binko

A modern, zero-dependency **C++23** decoder for **Bink 1** (`BIKf`–`BIKk`) and **Bink 2** (`KB2f`–`KB2n`) video and **Bink Audio v1 / v2**, built for high throughput, modular integration, and bit-exact decoding fidelity.

- **Zero external dependencies** — standard C++23 + POSIX/Win32 threads only.
- **Bit-exact video parity** — verified 0-diff byte-for-byte on Y, Cr, Cb, Alpha, and blitted RGBA32 output against RAD's reference runtime across production `KB2j` and `KB2n` streams (from `512×512` alpha loops up to `3840×2160` 4K UHD, odd widths, non-16 heights, and 7-thread async slice decoding).
- **Native Bink Audio v2 (`0x40000000`)** — full DCT-III / split-radix `radfft` pipeline with SSSE3 split magnitude/sign unpacking, stereo interleaving, planar output, and overlap-add crossfading.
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
    C2 --> D1["3-Pass Deblocker<br/>(new_dc_blur · UandD · LtoR)"]
    C2 --> D2["BinkGPU Export<br/>(DC / AC / MV Buffers)"]
    C1 --> E["SIMD Blitter<br/>(11 Pixel Formats · Custom Colorspace)"]
    D1 --> E
    C3 --> F["ISoundBackend / AudioTrackStream<br/>(16-bit PCM Ring)"]
```

### Feature Summary

| Subsystem | Capabilities |
|---|---|
| **Bink 2 Video** | `KB2f`–`KB2n` (`2.0` through `2.7n+`), Y/Cr/Cb + Alpha (including constant-alpha fast path) + HDR `H` plane, 1–8 slices, MTF block-type coding, Exp-Golomb-0 motion vectors with exact 4-case median prediction & new/legacy clamp, 6-tap half-pel Muratori luma & quarter-pel bilinear chroma motion compensation, partial bottom superblock (`height % 32 == 16`) off-screen DC prediction, 3-pass deblocking (`new_dc_blur`, `UandD`, `LtoR`) with RLE suppression masks. |
| **Bink 1 Video** | `BIKf`–`BIKk` (including `BIKk` / Bink 1.1 and `BIKf`/`BIKg` R/B chroma swap), all 16 block types, 11-bundle adaptive Huffman/MTF decoders, Bink 1 integer IDCT, alpha plane, and dirty-rect tracking. |
| **BinkGPU Path** | `get_gpu_data_buffers_info` / `register_gpu_data_buffers` + `bink2_gpu_begin_frame` / `bink2_gpu_decode_slices` exporting raw intra DCs, predicted inter DCs, 4-byte-aligned AC streams, per-slice AC ranges, motion vectors, and deblock flags. |
| **Audio (v1 & v2)** | Bink Audio v1 and Bink Audio v2 (`0x40000000`), 29-bit float headers, 96-entry undecibel critical-band quantization, SSSE3 split magnitude/sign unpacker, unnormalized DCT-III via split-radix `radfft`, SSE2 overlap-add crossfade, multi-track selection, `AudioTrackStream`, and `SoftwareSoundBackend`. |
| **Blitter** | YCbCr(A)→RGB conversion for 11 output formats (`RGBA32`, `BGRA32`, `ARGB32`, `RGB32`, `RGB24`, `BGR24`, `RGB565`, `RGB555`, `RGB4444`, `RGB5551`, `R10G10B10A2`), custom 4×4 colorspace matrices, sub-rect blitting (`copy_to_buffer_rect`), and SSE2/AVX2 fast paths. |
| **Concurrency & I/O** | 7-worker `std::jthread` `AsyncPool`, lock-free slice assignment, race-free per-slice interior deblocking with watermarked boundary seam completion, buffered `FileIO` with ring preloading & bandwidth simulation, zero-copy `MemoryIO`, and custom allocator hooks. |
| **Tooling & Tests** | `bink2_info` CLI (stream inspection, direct zero-temp `--to-mp4` H.264/AAC conversion with multi-track audio & SRT muxing, native `--dump-y4m` pipe, PPM/WAV dumps, multi-threaded benchmarks) and a 21-test self-contained unit/end-to-end suite (`bink2_tests`). |

---

## Verification & Performance

Tested on real production `KB2j` and `KB2n` assets across `512×512`, `1280×720`, `1407×1600` (odd width), `1635×720` (odd width + partial bottom SB), `1920×850`, `1920×1080` (with and without alpha, 1–4 audio tracks), `2048×558`, `2560×1440`, and `3840×2160` (4K UHD):

- **Pixel parity**: **100% bit-exact** (0 differing bytes across Y, Cr, Cb, Alpha, and RGBA32) vs RAD's reference decoder in both single-threaded and multi-threaded (`3`, `4`, `7` async workers) modes.
- **Sanitizers & warnings**: Compiles with **0 warnings** (`-Wall -Wextra -Wpedantic -Wshadow -Wcast-align`) under Clang 23 and GCC 15; passes **21/21 tests** and multi-slice real-video runs under **ASan + LSan + UBSan** as well as `-DBINK2_ENABLE_SIMD=OFF`.
- **Throughput** (Clang 23 `-O3`, x86-64 AVX2/SSE2, `bink2_info` video decode):
  - `1920×1080` (4 slices, 4 threads): **~800 FPS** (60 frames in 75 ms)
  - `1920×1080` (8 slices, 7 threads): **~1,500 FPS** (30 frames in 20 ms)
  - `2560×1440` (8 slices, 7 threads): **~810 FPS** (120 frames in 148 ms)
  - `3840×2160` 4K UHD (4 slices, 4 threads): **~290–640 FPS** (120 frames in 410 ms)

---

## Building

Requires **CMake 3.25+** and a **C++23** compiler (GCC 13+, Clang 17+, or MSVC 19.36+).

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
| `BINK2_BUILD_TOOLS` | `ON` | Build `bink2_info` CLI utility |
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
target_link_libraries(your_target PRIVATE bink2::dec)
```

---

## Disclaimer

This is an independent, clean-room implementation created for interoperability, tooling, and preservation. *Bink* and *Bink 2* are trademarks of RAD Game Tools / Epic Games, Inc.; this project is not affiliated with or endorsed by them.
