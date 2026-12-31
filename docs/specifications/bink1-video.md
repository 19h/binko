[← Specifications](README.md) · [Container](container.md) · [Bink 2 video](bink2-video.md)

# Bink 1 video

This page describes the video packets of `BIKf`, `BIKg`, `BIKh`, `BIKi` and `BIKk`. The code is in
`src/video/bink1/decoder.cpp`, with its tables in `decoder_tables.hpp`.

## Picture

A picture has a Y plane and two color planes with half the width and height, rounded up. With alpha,
there is another plane in full size. Each plane is extended to a multiple of 8 pixels. Blocks have 8×8
pixels and are stored from left to right and top to bottom.

A frame that is not a key frame can use the last picture as its reference.

## Packet

| Part | When | Contents |
|---|---|---|
| Alpha plane | The file has flag bit 20 | 4 bytes: position of the Y plane in the packet. Then the plane |
| Y plane | Always | `BIKi`, `BIKk`: 4 bytes with the size of this part, these 4 included. Then the plane |
| First color plane | Unless the file is gray | Cr, or Cb in `BIKf` and `BIKg` |
| Second color plane | Unless the file is gray | Cb, or Cr in `BIKf` and `BIKg` |

A plane ends at a multiple of 4 bytes, and the next one follows. In `BIKf`, `BIKg` and `BIKh`, this is
the only way to find the color planes.

## Plane

A plane is one stream of bits:

1. `BIKk` only: one bit. In an alpha plane, 1 means that all pixels have the value of the next 8 bits,
   and the plane ends. In other planes, the bit has no meaning.
2. The Huffman tables.
3. For each row of blocks: the lists that have run out, then the bits that belong to single blocks.

### Huffman tables

There are 23 tables with 16 symbols each, in this order: block types, types of large blocks, 16 for the
upper half of a color, lower half of a color, patterns, horizontal motion, vertical motion, runs.

A table starts with 4 bits that choose one of 16 fixed trees. For tree 0, the symbols are in order and
nothing follows. For the others, one bit tells how their order is stored:

- **1:** 3 bits with the count minus one, then this many symbols of 4 bits. The other symbols follow in
  rising order.
- **0:** 2 bits with a depth. The symbols are then put in order like in a merge sort: first in pairs,
  then in groups of 4, 8 and 16, as far as the depth says. One bit tells which side the next symbol
  comes from.

### Lists

The values of the blocks are in nine lists. A list that is empty at the start of a row of blocks is
filled again, in this order:

| List | Contents | Coding |
|---|---|---|
| Block types | One number per block | Huffman. Symbols 12 to 15 repeat the last value 4, 8, 12 or 32 times |
| Types of large blocks | One number per large block | The same |
| Colors | 8-bit values | Two symbols. The table for the upper half depends on the last upper half |
| Patterns | 8 pixels with one bit each | Two symbols, the lower half first |
| Horizontal motion, vertical motion | −15 to 15 | One symbol, and a sign bit unless it is 0 |
| Intra DC | First coefficient of a block | See below |
| Inter DC | The same for changes | See below |
| Runs | Length minus one | One symbol |

A list starts with the number of its values. The size of this number is the count of bits needed for the
most values in a row of blocks plus 511. In `BIKk`, the counts of the two lists of types are XORed with
`0xBB`. If the count is 0, nothing is added.

For all lists except the patterns and the DCs, one more bit tells if all values are the same. The value
is then stored once, with 4 plain bits in the lists of types, motion and runs.

`BIKf`, `BIKg` and `BIKh` store colors with a sign: below `0x80`, the pixel is `0x80` plus the number.
From `0x80` on, it is `0x80` minus the lower 7 bits.

**DCs:** The first value has 11 bits, or 10 bits and a sign bit for the inter DCs. The rest comes in
groups of 8: 4 bits give the size of the differences, then each difference follows with a sign bit
unless it is 0.

## Block types

| Type | Name | Pixels |
|---|---|---|
| 0 | Skip | Copy of the same place in the last picture |
| 1 | Large | A block of 16×16 pixels, see below |
| 2 | Motion | Copy from the last picture, moved by whole pixels |
| 3 | Run | Runs of colors along one of 16 paths |
| 4 | Residue | Motion, plus small differences |
| 5 | Intra DCT | Frequencies |
| 6 | Fill | One color |
| 7 | Inter DCT | Motion, plus frequencies |
| 8 | Pattern | Two colors, chosen by one bit per pixel |
| 9 | Raw | 64 colors |

A **large** block appears at an even row and covers four blocks. Its own type can be 3, 5, 6, 8 or 9.
It is decoded like the small one, and every pixel is doubled in both directions. The row below has
type 1 at the same place and skips it.

A **run** block has 4 bits for the path. Each run then has one bit: 1 for a single color, 0 for one color
per pixel. If one pixel is left at the end, it takes a color without a run.

## Frequencies

Types 5 and 7 take their DC from a list. The other coefficients and the quantizer are in the bits of the
block:

1. 4 bits with the size of the largest coefficient. 0 means that there are none.
2. The coefficients, from the highest bit plane down. A tree says in which groups of four something
   starts in this plane. A coefficient has its full value where it first appears.
3. 4 bits with the number of the quantizer.

The coefficients are multiplied with one of 16 tables, separate for the types 5 and 7. The inverse
transform works in whole numbers. For type 7, the result is added to the moved pixels in 8 bits without
a limit, so it can wrap around.

## Residue

Type 4 has 7 bits with a limit, then 3 bits with the highest bit plane. It uses the same tree. Unlike
above, a difference first gets only its highest bit, and later planes add the lower ones. The block ends
when there have been more changes than the limit. The differences are added in 8 bits without a limit as
well.
