[← Documentation home](../../README.md) · [Decoding](../guides/decoding/README.md#get-rgb-pixels)

# Pixel formats

`copy_to_buffer` and `copy_to_buffer_rect` write one of eight formats. In C++, they are values of
`bink2::SurfaceFormat`. In C, use the number.

| Format | Number | Bytes | Order in memory |
|---|---|---|---|
| `BGRx32` | 3 | 4 | Blue, green, red, 255 |
| `RGBx32` | 4 | 4 | Red, green, blue, 255 |
| `BGRA32` | 5 | 4 | Blue, green, red, alpha |
| `RGBA32` | 6 | 4 | Red, green, blue, alpha |
| `ARGB32` | 12 | 4 | Alpha, red, green, blue |
| `RGB565` | 10 | 2 | A 16-bit number: red in the highest 5 bits, green in 6, blue in the lowest 5 |
| `RGB555` | 9 | 2 | A 16-bit number: 1 unused bit, then 5 bits each for red, green and blue |
| `RGB5551` | 8 | 2 | The same as `RGB555`. The highest bit is meant for alpha, but is always 0 |

In the formats with 4 bytes, alpha is 255 when the file has no alpha plane, or when it was opened
without the flag `Alpha`.

There are no formats with 24 bits, 10 bits per color or floats. For
[HDR files](../guides/encoding/alpha-and-hdr.md#show-an-hdr-file), the functions write nothing.

## Flags for copying

They go into the last argument, `copy_flags`. In C, add them to the number of the format.

| Flag | Number | Effect |
|---|---|---|
| `Grayscale` | `0x20000` | Leaves the colors out |
| `SwapCrCb` | `0x20` | Exchanges Cr and Cb |

`NoSkip` and `CopyAll` have no effect.

## Conversion

The blitter uses the matrix of the file, or one of [two standard ones](../specifications/container.md#color).
It scales Cr and Cb up with weights of 3 and 1, and rounds with a pattern of 2×2 pixels. The SSE2 code
and the portable code give the same pixels.
