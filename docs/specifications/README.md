[← Documentation home](../../README.md) · [Architecture](../architecture/README.md)

# Specifications

These pages describe the file formats as this project reads and writes them. They are for people who
write their own reader or who work on the code. To use the library, you do not need them.

| Page | Contents |
|---|---|
| [Container](container.md) | Header, tables, and how a frame is stored |
| [Bink 1 video](bink1-video.md) | Video packets of `BIKf` to `BIKk` |
| [Bink 2 video](bink2-video.md) | Video packets of `KB2f` to `KB2n`, and HDR pictures |
| [Bink Audio](audio.md) | Sound chunks of all versions |
| [GPU buffers](gpu-buffers.md) | The data for shaders that draw Bink 2 pictures |

There is no official public specification. The pages describe what the code does, and the large tables of
numbers are only in the code: `src/video/bink1/decoder_tables.hpp` and
`src/video/bink2/decoder_tables.hpp`.

## Versions

The first four bytes of a file name its version, for example `KB2n`.

| Marker | Format | This decoder | This encoder |
|---|---|---|---|
| `BIKf` | Bink 1 | Yes | Yes, [not compared](../development/verification.md#not-compared) |
| `BIKg` | Bink 1 | Yes | Yes, not compared |
| `BIKh` | Bink 1 | Yes | Yes, not compared |
| `BIKi` | Bink 1 | Yes | Yes, `--bink1-old` |
| `BIKk` | Bink 1.1 | Yes | Yes, `--bink1` |
| `KB2f` | Bink 2.0 | Only frames with the flag `0x2000` | No |
| `KB2g` | Bink 2.2 | Yes | No |
| `KB2h` | Bink 2.3 | Yes | No |
| `KB2i` | Bink 2.3d | Yes | No |
| `KB2j` | Bink 2.5 | Yes | Yes, with Bink Audio 1 |
| `KB2k` | Bink 2.5k | Yes | No |
| `KB2m` | Bink 2.7 | Yes | Yes, for HDR with Bink Audio 1 |
| `KB2n` | Bink 2.7n and newer | Yes | Yes, by default |

What the versions change:

| From | Change |
|---|---|
| `BIKh` | Cr comes before Cb. In `BIKf` and `BIKg`, Cb comes first |
| `BIKi` | The Y plane states its size. Colors are stored as plain numbers |
| `BIKk` | Extended header. An alpha plane can be a single value |
| `KB2g` | GPU decoding is possible. The rule for the edge of the slices is new |
| `KB2h` | The header says how many slices there are. Before that, there are two |
| `KB2i` | Extended header |
| `KB2n` | Bink Audio 2 |

## Conventions

- All numbers are little-endian.
- *Dword* means 32 bits, *word* 16 bits.
- Bit streams are read in dwords, and the lowest bit comes first. A number with *n* bits has its lowest
  bit first too.
- Bit 0 is the lowest bit of a number.
- Planes are in the order Y, Cr, Cb, alpha, HDR, unless a page says otherwise.
- *Key frame* means a frame that does not need the last picture.
