[← Documentation home](../../README.md) · [Specifications](../specifications/README.md)

# Architecture

This page shows the parts of the project and how data goes through them. The next pages go into the
[decoder](decoder.md) and the [encoder](encoder.md), and the [source map](source-map.md) lists the
directories.

## Two libraries and two tools

```text
bink2_info ─────────────► bink2::dec ◄──── bink2::clip ◄───── bink2_encode
                          │                │
                          ├ decoder        ├ image and QuickTime readers
                          ├ frame encoders ├ filters around a clip
                          ├ Bink Audio     ├ options of the tool
                          ├ container      └ C interface of the encoder
                          └ C interface of
                            the decoder
```

`bink2::dec` works with frames and samples in memory. `bink2::clip` adds what is needed to turn a file
into a Bink file. A player links only `bink2::dec`.

Neither library starts threads for decoding on its own. The encoder starts threads and ends them before
its functions return.

## From a file to pixels

```text
file ► header, track tables, frame table         when the file is opened
     ► one frame: sound chunks + video packet    for each frame
         ├ sound chunks ► audio decoder ► sound backend
         └ video packet ► video decoder ► Y, Cr, Cb, alpha, HDR planes
                                            └► blitter ► RGB pixels
```

## From a clip to a file

```text
input ► clip source ► filters ► planes ► frame encoder ► packets ┐
      └ sound ► conversion ► audio encoder ► chunks ─────────────┴► container ► file
```

With a data rate, the pictures go through this twice. The first pass measures how much each frame needs.

## Rules in the whole code

- **Errors are values.** Functions that can fail return `Expected<T>`. A caller can still see
  `std::bad_alloc` when memory runs out. The C interface of the encoder turns that into an error too.
- **Input is not trusted.** Sizes and positions from a file are checked before they are used.
- **Results do not depend on the machine.** The code for SSE2 and AVX2 gives the same results as the
  portable code, any number of threads gives the same file, and the encoder brings its own versions of
  mathematical functions such as `log` and `pow`.
- **Order matters in floating-point code.** Where the encoder adds floats, the order is part of the
  result. Do not simplify such expressions.
- **One decoder.** The encoder uses the decoder of this library to get its reference pictures, so both
  always agree.
