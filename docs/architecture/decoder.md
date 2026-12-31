[← Architecture](README.md) · [Encoder](encoder.md) · [C++ decoder](../reference/cpp-decoder.md)

# Decoder

This page explains what happens between `BinkDecoder::open` and the finished picture, and where the code
is. The formats themselves are in the [specifications](../specifications/README.md).

## Opening

`src/video/decoder/decoder.cpp`

1. Create the I/O object: `FileIO` with a ring buffer, or `MemoryIO`, which only points into your data.
2. Read the header and check it against the [limits](../reference/limits.md#decoder).
3. Read the track tables, the optional extended header and the table of frames.
4. Calculate the edges of the slices.
5. Open an audio decoder and a backend for each track that plays.
6. Allocate two sets of planes, or one if the file has a single frame.

## One frame

`src/video/decoder/frame_decode.cpp`

1. Load the bytes of the frame, unless they are loaded already.
2. Go through the sound chunks at its start. Decode those of the tracks that play, and give the samples
   to the backend.
3. Decode the video packet into the next set of planes. The set before it holds the last picture, which
   is the reference.
4. Make the new set the active one.

A frame that fails in the Bink 2 decoder still becomes the active one, as in RAD's decoder.

## Bink 1

`src/video/bink1/decoder.cpp`

The planes come one after the other in the packet, and the end of one is the start of the next. That is
why a frame is decoded by one thread.

For each plane, the decoder reads its Huffman tables, then goes through the blocks of 8×8 pixels. The
values are not stored block by block. There are nine lists, for example one with all block types and one
with all colors, and the decoder refills each when a row of blocks needs more of it.

## Bink 2

`src/video/bink2/decoder/`

A picture is cut into slices that do not depend on each other. Within a slice, work is in two stages:

| Stage | Files | Work |
|---|---|---|
| Read | `rows.cpp`, `entropy.cpp` | Reads one row of superblocks from the bits: types, motion vectors, quantizers and coefficients |
| Draw | `decoder.cpp`, `blocks.cpp` | Predicts from the last picture, adds the transformed coefficients and writes the pixels |

After that, `deblock.cpp` smooths the edges between blocks. The edge between two slices is done by
whichever slice finishes last.

[GPU decoding](../guides/decoding/gpu.md) uses the first stage alone. `bink2_gpu_decode_slices` stores
its results in buffers instead of drawing.

## Sound

`src/audio/audio.cpp`, `src/audio/fft.cpp`

`AudioDecoder` turns a chunk into 16-bit samples and keeps the overlap between blocks. The tracks that
play and those from `open_track` have separate decoders, so both can be used at once.

## Pixels

`src/video/blitter.cpp`

The blitter converts one row at a time. It has a version for each pixel format, portable and with SSE2.
It never writes outside the target buffer: the position and size are cut to fit.

## Clock

`src/video/decoder/playback.cpp`

`wait` and `should_skip` compare the time since the first frame with the number of frames decoded. The
clock belongs to the system; the backend's position does not change it. It starts again after a seek and
after a pause. Seeking, pausing and statistics are in the same file.

## Threads

`src/core/async_pool.cpp`

The pool has seven fixed workers, each with its own queue. A frame becomes a batch of jobs, one per
worker, and the last job to finish makes the picture the active one. Without the pool, everything runs in
the calling thread.
