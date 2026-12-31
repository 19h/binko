[← Documentation home](../../README.md) · [Errors](errors.md) · [Verification](../development/verification.md)

# Limits

This page lists what the project does not do, and the largest values it accepts.

## Decoder

### Not supported

| What | Details |
|---|---|
| The first version of Bink 2 | Bink 2 frames without the flag of version 2.2 are refused. This is the case for `KB2f` files, unless their frames have that flag |
| HDR to RGB | `copy_to_buffer` writes nothing for HDR files. See [Show an HDR file](../guides/encoding/alpha-and-hdr.md#show-an-hdr-file) |
| Pixel formats with 24 bits, 10 bits per color or floats | Only [these eight](surface-formats.md) |
| Shaders for GPU decoding | The library fills [buffers](../specifications/gpu-buffers.md), and you write the shaders |
| Sound devices | The library gives you samples. See [Sound](../guides/decoding/sound.md) |
| Reading files in the background | The thread that calls `do_frame` or `wait` reads the file |
| Threads for Bink 1 | A Bink 1 frame is decoded by one thread |
| Subtitles in UTF-16 | Convert them to UTF-8 |
| `do_frame_plane` | Always decodes the whole frame, whatever its argument says |

### Largest values

| What | Limit |
|---|---|
| Width and height | 32,767 pixels each |
| Frames | 1,000,000 |
| Compressed size of a frame | 256 MiB |
| Frames per second | 10,000 |
| Sound tracks | 256 |
| Worker threads | 7 |
| Subtitles | Files below 1 MiB. A text is shown for at most 65.5 seconds |

### Damaged files

Damaged Bink 2 frames give an error. Damaged Bink 1 frames and sound do not, and you get a wrong
picture or noise.

## Encoder

### Not supported

| What | Details |
|---|---|
| Compressed input | No MP4, MKV, H.264, AAC or MP3. [Convert it first](../guides/encoding/inputs.md#convert-other-files-first) |
| Interlaced Y4M, and Y4M with more than 8 bits | Convert it to progressive 8-bit video |
| Alpha that differs from the size of the input | Raw alpha files must fit the input exactly |
| `BIKf`, `BIKg` and `BIKh` output | `--bink1-marker` writes such files, and this decoder plays them. They were not compared with those of another encoder |

### Largest values

| What | Limit |
|---|---|
| Width and height of the output | 16,384 pixels each |
| Frames | 100 million. Files with more than 1,000,000 do not play |
| Size of the output | It must fit into memory |
| Samples per second | A Bink file stores this number with 16 bits. Rates above 65,535 are written wrong, so use `--output-rate` |

### When the result depends on the number of threads

The encoder writes the same file for any number of threads. There are two exceptions, both with Bink
files as input:

- damaged files, and
- `BIKf`, `BIKg` and `BIKh` files. Use `--cpus 1` for them, because only then are their colors right.

RAD's encoder behaves in the same way.

### The same bytes as RAD's encoder

The project aims at the output of RAD's encoder, bit for bit.
[Verification](../development/verification.md) says how this is tested. Two things to know:

- RAD's encoder reads some formats through a part of Windows: AVI, Y4M and compressed WAV. This encoder
  follows the version of that part in Wine 10. On Windows itself, RAD's encoder can read such files
  differently.
- For damaged pictures, RAD's encoder can write whatever its memory holds. This encoder writes zeros and
  prints a warning.
