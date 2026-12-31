[← Specifications](README.md) · [Bink 1 video](bink1-video.md) · [Bink 2 video](bink2-video.md) · [Bink Audio](audio.md)

# Container

This page describes a Bink file without the contents of its packets. Bink 1 and Bink 2 use the same
container.

```text
header              44 bytes
extended header     only BIKk, and KB2i and newer
track tables        12 bytes per track
frame table         4 bytes per frame, and 4 more
frames
```

## Header

| Offset | Size | Contents |
|---|---|---|
| 0 | 4 | [Marker](README.md#versions) |
| 4 | 4 | Size of the file minus 8 |
| 8 | 4 | Number of frames |
| 12 | 4 | Size of the largest frame in bytes, without padding |
| 16 | 4 | Number of entries in the frame table, usually the number of frames |
| 20 | 4 | Width |
| 24 | 4 | Height |
| 28 | 4 | Frame rate |
| 32 | 4 | Divisor of the frame rate |
| 36 | 4 | [Flags](#flags) |
| 40 | 4 | Number of tracks. Bit `0x40000000` does not count |

Special cases that readers must know:

- A negative width stands for the same positive number.
- A negative height needs `0x7F000000` added.
- A negative frame rate is the time per frame. The rate is then the divisor over the positive number.

## Flags

| Bits | Mask | Meaning |
|---|---|---|
| 0–1 | `0x3` | Number of slices from `KB2h` on: 0 means 2, 1 means 3, 2 means 4, 3 means 8 |
| 2 | `0x4` | The file has an HDR plane |
| 4 | `0x10` | Colors use the full range |
| 16 | `0x10000` | The extended header has a color matrix |
| 17 | `0x20000` | Gray pictures. Only Y is decoded |
| 18 | `0x40000` | The sound is Bink Audio 2 |
| 20 | `0x100000` | The file has an alpha plane |
| 24–31 | `0xFF000000` | Length of the extended header in dwords, minus one |

Bits 2 and 16 are only allowed in files with an extended header. This encoder sets bit 4 in every
version except `BIKi` and older ones.

## Color

Pixels are calculated from Y, Cr and Cb with one of these. *R*, *G* and *B* go from 0 to 255.

Without bit 4 (limited range):

```text
R = 1.164124 Y + 1.595795 Cr                - 222.8877
G = 1.164124 Y - 0.813477 Cr - 0.391449 Cb  + 135.6045
B = 1.164124 Y               + 2.017822 Cb  - 276.9072
```

With bit 4 (full range):

```text
R = Y + 1.402 Cr                - 179.456
G = Y - 0.71414 Cr - 0.34414 Cb + 135.460
B = Y              + 1.772 Cb   - 226.816
```

`colorspace()` returns such a matrix as 16 numbers in rows of four: the factors of Cr, those of Cb, the
constants divided by 255, and those of Y. In a row, the numbers are for R, G and B, and the fourth has no
meaning.

[HDR pictures](bink2-video.md#hdr-pictures) have their own formula.

## Extended header

It starts at byte 44 and has up to four parts:

1. With flag bit 2: six 16-bit signed numbers about the [HDR picture](bink2-video.md#hdr-pictures). The
   first five are divided by 32767, and the sixth is the brightest value in nits.
   Without bit 2, but with bit 16: a color matrix as twelve 16-bit signed numbers, divided by 4096. The
   order is that of `colorspace()`, without the fourth numbers.
2. The bytes `00 0C EA 87`.
3. Optionally a text. The encoder's `--text` puts it here, with at least one zero after it, up to a full
   dword.
4. In Bink 2 files, a [table of limits](#table-of-limits).

The length in the flags counts the dwords of parts 2 to 4, minus one. Part 1 is not counted.

### Table of limits

This table tells a decoder how much memory it needs for coefficients. This decoder reports a frame that
needs more as damaged. Without the table, there is no limit. It is at the very end of the extended
header:

| Size | Contents |
|---|---|
| 4 | `0x05000000`, plus the number of planes × 65536, plus the number of slices × 256 |
| 2 each | For each slice, one number for each of its planes |
| 0 or 2 | Padding to a full dword |
| 4 | `ACMX` |

A number times 32 is the most bytes of coefficients that a row of superblocks needs in that slice and
plane. `0xFFFF` means no limit. The encoder always writes at least two slices, the second with zeros if
the picture has only one.

## Track tables

There are three tables, one after the other, each with one dword per track:

1. The most bytes of decoded samples in a frame.
2. The kind of sound, see below.
3. The ID of the track.

| Bits | Mask | Meaning of the second dword |
|---|---|---|
| 0–15 | `0xFFFF` | Samples per second |
| 28 | `0x10000000` | Bink Audio 1.1, if bit 31 is not set |
| 29 | `0x20000000` | Stereo |
| 31 | `0x80000000` | Bink Audio 1.0 |

A track with neither bit 28 nor bit 31 is not valid. If the file has flag bit 18, all its tracks are
Bink Audio 2, whatever these bits say.

More than two channels are stored as several tracks, usually with consecutive IDs.

## Frame table

One dword for each frame, and one more for the end of the last frame. The number is the position of the
frame in the file, and its lowest two bits do not belong to it:

- Bit 0 is set for a key frame.
- Bit 1 has no known meaning.

In a file with more than 4 GiB, the positions start again at 0. Whenever a number is not larger than the
one before it, add 4 GiB to it and all that follow.

If the header has more entries than frames, the rest points to the end of the file.

## Frame

```text
for each track:   4 bytes   size of the chunk
                  …         sound chunk, may be empty
video packet      …         up to the end of the frame
padding           0–3 bytes to a multiple of 4
```

A [sound chunk](audio.md#chunk) belongs to the track at the same place in the tables. The video packet
has no size of its own.
