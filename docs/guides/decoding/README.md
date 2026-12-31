[← Documentation home](../../../README.md) · [C++ decoder reference](../../reference/cpp-decoder.md)

# Decoding

This page explains how to open a file and get its pictures in C++. The chapters below build on
it.

| Chapter | Subject |
|---|---|
| [Playback](playback.md) | Timing, late frames, seeking, looping, subtitles |
| [Sound](sound.md) | The samples of a track, and output to a sound device |
| [Threads](threads.md) | Decoding the slices of a frame on several threads |
| [GPU decoding](gpu.md) | Buffers for a decoder that runs in shaders |

[First steps](../../getting-started/first-steps.md#decode-it-in-a-program) has a complete program.
The snippets here assume an open file in `movie`, and leave out some error checks.

## Open a file

```cpp
#include "bink2/bink2.hpp"

auto opened = bink2::BinkDecoder::open("movie.bk2");
if (!opened) {
    // opened.error().code and opened.error().message
}
bink2::BinkDecoder& movie = **opened;
```

`open` reads the header and the table of frames. It does not decode anything yet.

Data in memory works the same way. The decoder does not copy it, so it must stay valid until the
decoder is closed:

```cpp
auto opened = bink2::BinkDecoder::open_from_memory(bytes);
```

Settings go into [`OpenOptions`](../../reference/open-options.md). The most important one is
alpha, which the decoder leaves out unless you ask:

```cpp
bink2::OpenOptions options;
options.open_flags = bink2::OpenFlags::Alpha;
auto opened = bink2::BinkDecoder::open("logo.bk2", options);
```

## Decode frames

```cpp
for (uint32_t i = 0; i < movie.total_frames(); ++i) {
    if (auto ok = movie.do_frame(); !ok) {
        break;  // ok.error()
    }
    // use the frame
    movie.next_frame();
}
```

`do_frame` decodes the current frame, and `next_frame` goes to the next one. After the last frame,
`next_frame` returns to the first. Frame numbers start at 1.

Each frame builds on the one before. Decode all of them in order, or
[seek](playback.md#seek).

## Get RGB pixels

```cpp
const auto pitch = static_cast<int32_t>(movie.width() * 4);
std::vector<uint8_t> pixels(size_t{movie.width()} * movie.height() * 4);

auto skipped = movie.copy_to_buffer(
    pixels.data(), pitch, movie.height(), 0, 0, bink2::SurfaceFormat::BGRA32);
```

The arguments are the target, the bytes per row, the number of rows, the position in the target,
and one of eight [pixel formats](../../reference/surface-formats.md). A negative pitch draws
bottom-up; the pointer then points to the last row in memory. `copy_to_buffer_rect` draws a part
of the picture.

Read the result with care: it is `false` when the pixels were written and `true` when they were
not. The second case is an [HDR file](../encoding/alpha-and-hdr.md#show-an-hdr-file).

## Get the planes

A shader can convert the colors faster. `active_frame_planes` gives the decoded planes without a
copy:

```cpp
const bink2::FramePlaneSet& planes = movie.active_frame_planes();
// planes.y, planes.cr, planes.cb, planes.alpha, planes.hdr:
// each with buffer, pitch, width and height
```

- The planes are larger than the picture, because they are rounded up to whole blocks. Use
  `movie.width()` and `movie.height()` for the visible part. Cr and Cb have half of both.
- The planes stay valid until the next `do_frame`.
- `movie.colorspace()` has the matrix for the conversion. In its 16 numbers, row 0 has the weights
  of Cr, row 1 those of Cb, row 2 what to add, and row 3 the weights of Y, each for red, green and
  blue.
- In `BIKf` and `BIKg` files, the planes `cr` and `cb` are swapped. The matrix takes care of that.

## Errors

Functions that can fail return `Expected<T>`. Its error has a [code](../../reference/errors.md)
and a message in English.

After a damaged Bink 2 frame, you can go on with `next_frame`. The picture stays damaged until the
next key frame. The Bink 1 decoder does not report damaged frames.

## Threads and lifetime

One `BinkDecoder` belongs to one thread at a time. Several decoders can run on different threads.
The destructor waits for work in progress and closes the file.
