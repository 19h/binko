[← Specifications](README.md) · [GPU decoding](../guides/decoding/gpu.md) · [Bink 2 video](bink2-video.md)

# GPU buffers

In GPU mode, the decoder reads the bits of a Bink 2 frame and stores the results in buffers. This page
describes them. [GPU decoding](../guides/decoding/gpu.md) shows how to get them, and
[Bink 2 video](bink2-video.md) explains the calculations that are left to do.

The structure is `bink2::GPUDataBuffers` in `bink2/video/frame_buffer.hpp`.

## Sizes

*W* is `buffer_width`, the width rounded up to a multiple of 32. *H* is `buffer_height`, the height rounded
up to a multiple of 16. *S* is the number of superblocks: (*W* / 32) × ((*H* + 31) / 32), rounded down.

| Buffer | For | Elements | Size of one |
|---|---|---|---|
| `dc[p]` | Y, alpha, HDR | 16 *S* | 2 bytes |
| | Cr, Cb | 4 *S* | 2 bytes |
| `ac[p]` | Y, alpha, HDR | 2184 *S* | 1 byte |
| | Cr, Cb | 552 *S* | 1 byte |
| `ac_ranges[p]` | Each plane | Number of slices | 8 bytes |
| `motion` | The picture | 4 *S* | 4 bytes |
| `top_flag` | The picture | (rows of superblocks + 7) / 8 | 1 byte |
| `deblock_ud_flag` | The picture | (*W* / 8 + 7) / 8 | 1 byte |
| `deblock_lr_flag` | The picture | (*H* / 8 + 7) / 8 | 1 byte |

The planes *p* are 0 for Y, 1 for Cr, 2 for Cb, 3 for alpha and 4 for HDR. `ac_buf_size[p]` holds the size
of `ac[p]`, and 0 if the file has no such plane.

## DCs

`dc[p]` has the words of all superblocks from left to right and top to bottom. In a superblock, the
blocks have the [order by quarters](bink2-video.md#picture).

| Bits | Meaning |
|---|---|
| 0–12 | The DC with its sign |
| 13–14 | Number of coefficients: 0 for 8 or more, 1 for 4 to 7, 2 for 1 to 3, 3 for none |
| 15 | The block is new |

For new blocks, the DC is only the difference to the prediction. The shader calculates the prediction. For
changed blocks, the DC is complete.

A superblock that is only copied or moved has zeros here, and one that is copied also has zeros in
`motion`.

## Coefficients

`ac[p]` starts with one dword for each superblock: where its list starts, in dwords from the start of the
buffer. 0 means that it has none. A list contains:

1. One dword with a bit for each block that has coefficients.
2. For each of these blocks, 8 bytes with a bit for each position that has one. The positions are in the
   order of `scan_order_table`.
3. All coefficients as 16-bit signed numbers, block after block. They are already multiplied.
4. 2 bytes of padding if needed.

The lists of a slice follow each other. `ac_ranges[p]` says for each slice where the bytes that changed
start and how many there are, so that you upload only those. The range of the first slice includes the
dwords at the start of the buffer, for all slices.

## Motion

`motion` has four vectors for each superblock, one per quarter: top left, top right, bottom left, bottom
right. Each has two 16-bit signed numbers in half pixels, first horizontal and then vertical. The
vectors are relative to the place of their quarter and not limited yet.

`motion_x_clamp` and `motion_y_clamp` contain the limits for the position in half pixels: smallest and
largest even position, smallest and largest odd one.

## Flags for the frame

| Member | Contents |
|---|---|
| `flags` | 1: smooth edges between columns. 2: smooth edges between rows. 4: new limits for motion. 8: rules of version 2.5. 16: constant alpha |
| `fill_alpha_value` | The value for constant alpha |
| `dc_threshold` | Threshold for smooth areas |
| `top_flag` | One bit per row of superblocks: 1 if it is the first of a slice, where prediction starts anew |
| `deblock_ud_flag` | One bit per edge between columns of blocks: 1 if it is not smoothed |
| `deblock_lr_flag` | The same for edges between rows of blocks |
| `has_data_been_decoded` | 1 after a frame |

In all of these, the lowest bit of the first byte comes first. Bit 0 of the two masks is the edge after
the first block.
