[← Architecture](README.md) · [Decoder](decoder.md) · [C++ encoder](../reference/cpp-encoder.md)

# Encoder

This page explains how a clip becomes a Bink file, and where the code is. The options are in the
[encoding guides](../guides/encoding/README.md).

## Layers

| Layer | Class or function | Knows about |
|---|---|---|
| Tool | `tools/bink2_encode.cpp` | Command line and files |
| Options | `parse_encode_options`, `encode_with_options` | Names of options |
| Clip | `encode_clip` | Inputs, frame selection, filters, sound |
| Sequence | `encode_bink1_sequence`, `encode_bink2_sequence` | Passes, data rate, key frames |
| Frame | `Bink1Encoder`, `Bink2Encoder` | One picture and its size |
| Container | `build_bink_container` | Header, tables and chunks |

Each layer uses only the ones below it. The lower three are in `bink2::dec`.

## A clip

`src/encoder/clip_encoder.cpp`

1. Open the input. A `ClipSource` gives pictures and sound, whatever the format.
2. Choose the frames (`--include`) and decide which input frame each output frame shows
   (`--adjust-frame-rate`).
3. Encode the sound. Its size must be known before the pictures get their share.
4. Encode the pictures, in one or two passes. Each pass reads the input again, so the clip is never in
   memory as a whole.
5. Write the container.

A picture that cannot be read does not stop the encoder. It adds a warning and goes on.

## Pictures on their way to the encoder

`src/video/frame_converter.cpp`, `src/video/input_normalize/`

The filters run in the order of the command line. A picture stays in 8 bits as long as possible, and
changes to floats in linear light for filters such as `--scale`. At the end, it becomes Y, Cr and Cb
planes, plus alpha and HDR planes if the file has them.

## Data rate

`src/encoder/rate_control.cpp`, `src/encoder/sequence_encoder.cpp`

With two passes, the first one encodes everything with the same quality. The sizes show how hard each
frame is, and the second pass shares the bytes accordingly. In one pass, the encoder looks at how much
the pixels of a frame differ from the last one.

`RateBudget` turns this into a number of bytes for each frame. It always plans two frames together, so
that the first can borrow from the second. The sound of the frames is subtracted before.

## One Bink 2 frame

`src/video/bink2/encoder/`

1. `transform.cpp` calculates the frequencies of all blocks once.
2. For each superblock, the encoder tries the possible types: new, copied, moved, or moved with changes.
   `motion.cpp` searches for motion, and `coefficients.cpp` tries quantizers and drops coefficients that
   cost more than they help.
3. It keeps the cheapest in the sense of size and error together. A number called lambda says how many
   bits an error is worth.
4. If the frame is too large or too small, `rate.cpp` changes lambda and steps 2 and 3 run again, up to
   16 times.
5. If more than 90% of the superblocks are new, the encoder tries a key frame too.
6. `sb.cpp` writes the packet, with the information which edges to smooth.
7. The decoder of this library decodes the packet. The result is the reference for the next frame.

## One Bink 1 frame

`src/video/bink1/encoder/`

1. `analysis.cpp` tries the block types for each block of 8×8 pixels and notes size and error of each.
2. `encoder.cpp` spends the bytes of the frame where they lower the error most, over all planes at once.
3. `serialize.cpp` writes the values into the nine lists of the format, in the order in which the decoder
   reads them.
4. `bitstream.cpp` chooses the Huffman tables and writes the bits.

## Sound

`src/encoder/clip_sound.cpp`, `src/audio/audio_encoder.cpp`

The sound is cut, resampled and mixed first, then encoded in blocks. The blocks are spread over the
video frames so that a player always has 0.75 seconds in advance.

`src/audio/sound_mixer.cpp` works on finished files. It copies the pictures as they are and writes a new
container around them.

## Threads

`src/core/parallel_grid.cpp`, `src/encoder/frame_queue.cpp`

A Bink 2 superblock depends on its neighbors to the left and above. The encoder therefore works on
several rows at once, each a little behind the one above it. Slices are independent, so each has its own
first row that can start. In Bink 1, the analysis of a block needs no other block, and only that step
uses threads.

Another thread reads the next pictures. The order of the calculations within a superblock is always the
same, so the number of threads cannot change the result.
