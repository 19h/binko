[← Specifications](README.md) · [Container](container.md) · [GPU buffers](gpu-buffers.md)

# Bink 2 video

This page describes the video packets of `KB2f` to `KB2n`. The code is in
`src/video/bink2/decoder/`, with its tables in `src/video/bink2/decoder_tables.hpp`.

## Picture

| Plane | Size | Blocks per superblock |
|---|---|---|
| Y | Full | 16 |
| Cr, Cb | Half the width and height | 4 each |
| Alpha, HDR | Full, only if the file has them | 16 each |

A *superblock* is 32×32 pixels of the picture, and a *block* is 8×8 pixels of a plane. The planes are
extended to a multiple of 32 pixels in width and 16 in height. A last row of superblocks can thus be
half outside the picture.

The 16 blocks of a superblock are ordered by quarters: the four blocks at the top left first, then the
top right, bottom left and bottom right quarter. Within a quarter, the order is the same.

## Slices

A picture is cut into slices, which are groups of whole rows of superblocks. Nothing in a slice is
predicted from another slice of the same picture. *H* is the height, and *A* is the height rounded up to
a multiple of 32.

| Version | Slices | End of the first slice |
|---|---|---|
| `KB2f` | 2 | (*H* + 32) / 2, rounded down to a multiple of 32 |
| `KB2g` | 2, or 1 if *A* < 128 | *A* / 2, rounded down to a multiple of 32 |
| `KB2h` and newer | *n* from the [flags](container.md#flags), or 1 if *A* < 128 | (32*n* + *A* − 1) / *n*, rounded down to a multiple of 32 |

The rest of the picture is shared out by the same rule among the other slices.

## Packet

The packet starts with one dword per slice, but at least two. The first contains flags, and the others
contain the position of their slice in the packet. The first slice follows directly. Each slice starts
at a multiple of 4 bytes.

| Bits | Mask | Meaning |
|---|---|---|
| 0–7 | `0xFF` | Threshold for smooth areas, divided by 8 |
| 13 | `0x2000` | Format of version 2.2 and newer. This decoder needs it |
| 14 | `0x4000` | Edges between columns of blocks are not smoothed |
| 15 | `0x8000` | Edges between rows of blocks are not smoothed |
| 16 | `0x10000` | Masks with exceptions come before the first slice |
| 17 | `0x20000` | New limits for motion vectors |
| 18 | `0x40000` | Rules of version 2.5 |
| 19 | `0x80000` | All alpha pixels have the value in bits 24–31, and the superblocks have no alpha |

The masks have one bit per edge, first for the edges between rows, then for those between columns. A
bit of 1 means that this edge is not smoothed anywhere. A direction that is off has no mask. A mask
starts with one bit that tells if it is stored plainly (0) or as runs (1).

## Superblocks

A superblock has these parts, in this order:

1. The type, except in key frames.
2. Motion vectors, for the types 2 and 3.
3. The quantizer, for the types 0 and 3.
4. Y coefficients, for the types 0 and 3.
5. Type 3 only: one bit that tells if there are coefficients for Cr and Cb.
6. Cr, Cb, alpha and HDR coefficients.

| Type | Meaning |
|---|---|
| 0 | New pixels, without the last picture. The only type in key frames |
| 1 | The same as in the last picture |
| 2 | Moved from the last picture |
| 3 | Moved, with changes |

The code for a type is its place in a list, which starts as 2, 3, 1, 0 in each row. The codes are `1`,
`01`, `000` and `001` for the first to fourth place. After its use, a type changes places with the one
before it.

### Quantizer

There are two series of quantizers, for type 0 and for type 3. Both start at 16. The prediction is the
median of the values to the left, above, and above to the left. In the first row of a slice it is the
left one, and in the first column the one above.

The difference is stored as a number of zeros: `1` for 0, `01` for 1, `001` for 2, `0001` and one bit for
3 or 4, `0000` and 5 bits for 5 to 36. A sign bit follows unless it is 0. The result is at most 36.

### Motion

One bit tells if the superblock has one vector (1) or one for each quarter (0). Then come the
horizontal differences and after them the vertical ones, as signed Exp-Golomb codes. The prediction is
the median of three neighbors, and which ones depends on the quarter.

The unit is half a pixel in Y, alpha and HDR, and a quarter of a pixel in Cr and Cb. Values between
pixels are calculated with the filter [1, −4, 19, 19, −4, 1] / 32 in the large planes and linearly in
the small ones. Vectors that point outside the picture are moved to its edge.

## Coefficients

For each plane:

1. **Which blocks have coefficients.** One bit tells if this is as predicted from the last superblock of
   the same kind: all if most blocks had some, else none. Otherwise a mask with one bit per block
   follows, stored in a shorter form if few bits differ. One more bit chooses between two code tables.
2. **DCs.** One bit tells if there are any. Then each block has a count of ones, more bits for large
   values, and a sign.
3. **AC.** For each block with coefficients: codes for the number of zeros to skip, each followed by a
   value. One code ends the block, and one says that the next seven values follow without skips.

The values are multiplied with a table that depends on the quantizer modulo 4, and shifted by the
quantizer divided by 4. There are separate tables for new Y, new Cr and Cb, and changes. DCs have
their own factors, and their quantizer is at least 8.

DCs of new blocks are predicted from the blocks to the left, above, and above to the left: left plus
above minus the third, limited to the range of the three. Where a neighbor is not new, the average of its
pixels takes the place of its DC. The first prediction in a slice is 1024. The result is limited to 0 to
2047. Changes are predicted within their superblock only, and limited to ±2047, or ±1023 before
version 2.5.

The inverse transform works in whole numbers with a final shift by 6. The result is limited to 0 to 255.

## Smoothing

After drawing, the decoder changes pixels near the edges of blocks. The next picture is predicted from
the changed pixels.

1. **Smooth areas.** New blocks without coefficients get a gradient between the DCs of their neighbors,
   if these differ by less than the threshold. This happens in all planes.
2. **Edges between columns**, then **edges between rows**, in Y, Cr and Cb. Up to two pixels on each side
   are moved towards the other side.
   - If at least one of the two blocks is new, each side counts its coefficients: two pixels change with
     fewer than 4, one with fewer than 8, and none with more. If neither has any, nothing happens.
   - Otherwise, two pixels change on each side if the motion of the blocks differs by at least one pixel
     in Y, or half a pixel in Cr and Cb.

Before version 2.5, the changes of type 3 are also smoothed within the superblock before they are added
to the moved pixels.

## HDR pictures

An HDR file has the fifth plane *H*. Six numbers in the [extended header](container.md#extended-header)
describe the colors: *c0* to *c4* and the brightest value in nits. Pixels are calculated as follows, with
Cr and Cb taken from the pixel at half the position:

```text
i = (H + Y) / 255 × c0
t = Cr / 255 × c1 + c3
p = Cb / 255 × c2 + c4

l = i + 0.008609037 t + 0.111029625 p
m = i - 0.008609037 t - 0.111029625 p
s = i + 0.56003135 t  - 0.32062718 p
```

*l*, *m* and *s* are values of the PQ curve. The inverse curve makes them linear. Multiplied by 125, 1.0
stands for 80 nits. This matrix gives linear light with the colors of Rec. 709:

```text
R =  3.4366066 l  - 2.506452 m    + 0.06984542 s
G = -0.79132956 l + 1.9836005 m   - 0.19227089 s
B = -0.0259499 l  - 0.098913714 m + 1.1248636 s
```

Colors outside of Rec. 709 have negative parts. The function `rad_hdr_bink_to_float` does all of this;
[Alpha and HDR](../guides/encoding/alpha-and-hdr.md#show-an-hdr-file) shows how to use it.
