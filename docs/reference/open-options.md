[← Documentation home](../../README.md) · [Decoding](../guides/decoding/README.md)

# Open options and flags

This page lists the settings of `BinkDecoder::open` and `BinkDecoder::open_from_memory`, with their
numbers for C.

## Options

`bink2::OpenOptions` in C++, `Bink2OpenOptions` in C. In C, 0 stands for the default.

| C++ | C | Default | Meaning |
|---|---|---|---|
| `open_flags` | `open_flags` | None | [Flags](#flags) |
| `track_ids` | `track_ids`, `num_track_ids` | First track | IDs of the tracks to play. Needs the flag `SoundTrack`. The list must exist only during the call |
| `file_offset` | `file_offset` | 0 | Where the Bink data starts. For files, needs the flag `FileOffset` |
| `force_rate`, `force_rate_div` | `frame_rate`, `frame_rate_div` | From the file | Frame rate as a fraction. Needs the flag `FrameRate` |
| `io_buffer_size` | `io_buffer_size` | Twice the largest frame, at least 266,240 | Bytes to read ahead from a file |
| `simulate_kbps` | `simulate_rate` | Off | Reads the file slowly, to test playback. The number is in bytes per second in spite of the name |
| `exact_errors` | None | `false` | Shows damaged frames exactly as RAD's decoder does. Costs a copy of every frame |
| `rad_threads` | None | 1 | Treats damaged frames as RAD's decoder does with this many threads. Does not start threads |

`exact_errors` and `rad_threads` exist for the encoder, which must read damaged input as RAD's encoder
does. A player does not need them.

## Flags

In C++, these are values of `bink2::OpenFlags`, combined with `|`.

| Flag | Number | Effect |
|---|---|---|
| `Alpha` | `0x100000` | Decodes the alpha plane. Without it, `has_alpha()` is `false` |
| `SoundTrack` | `0x4000` | Plays the tracks in `track_ids`. With no IDs, plays none |
| `FrameRate` | `0x1000` | Uses the frame rate in the options |
| `FileOffset` | `0x20` | Uses the offset in the options |
| `WillLoop` | `0x80` | Reads the start of the file ahead before the end is reached |
| `Gpu` | `0x100` | Fills [GPU buffers](../guides/decoding/gpu.md) instead of pictures |
| `NoFrameBuffers` | `0x400` | Allocates no pictures. Call `allocate_frame_buffers` or `register_frame_buffers` yourself |
| `TripleBuffering` | `0x8` | `get_frame_buffers_info` asks for three pictures instead of two. For your own buffers only |
| `NoYPlane` | `0x200` | Skips the Y plane. Bink 1 only |
| `NoThreadedIO` | `0x8000000` | `wait()` uses the time to read ahead |

### Flags that come from the file

The decoder takes these from the header and ignores what you pass. Read them with `open_flags()`:

| Flag | Number | Meaning |
|---|---|---|
| `Slices2`, `Slices3`, `Slices4`, `Slices8` | 0, 1, 2, 3 | Number of slices |
| `Hdr` | `0x4` | The file has an HDR plane |
| `YCrCbNew` | `0x10` | Colors use the full range |
| `CustomColorSpace` | `0x10000` | The header has its own color matrix |
| `Grayscale` | `0x20000` | The file has no colors |
| `AudioV2` | `0x40000` | The sound is Bink Audio 2 |
| `OldFrameFormat` | `0x8000` | Set by the decoder for `BIKf`, `BIKg` and `BIKh` |

To show a color file in gray, use the [copy flag](surface-formats.md#flags-for-copying) of the same
name.

### Flags without effect

These names exist but do nothing: `DontCloseThreads`, `YAInvert`, `PreloadAll`, `NoSkip`,
`NoFillIOBuf`, `Simulate`, `FileHandle`, `IOSize`, `IOProcessor`, `FromMemory` and
`FileDataLoadOnly`. For data in memory, call `open_from_memory`.
