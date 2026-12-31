[← Documentation home](../../README.md) · [Encoding from code](../guides/encoding/from-code.md) · [Errors](errors.md)

# C++ encoder

This page lists the functions and settings of the encoder. All names are in the namespace `bink2`.
[Encoding from code](../guides/encoding/from-code.md) has complete examples.

`Expected<T>` is `std::expected<T, Error>`.

## Files

Library: `bink2::clip`.

| Header | Function | Purpose |
|---|---|---|
| `encoder/clip_encoder.hpp` | `encode_clip(input, options)` | Encodes a file with `ClipEncodeOptions` |
| `encoder/encode_options.hpp` | `parse_encode_options(arguments)` | Reads the [options of `bink2_encode`](bink2-encode.md) |
| | `encode_with_options(input, parsed)` | Encodes, or mixes, with the result |
| | `encode_options_help()` | The list of options as text |
| `audio/sound_mixer.hpp` | `mix_sound(file, sound, options)` | Changes the sound of a finished file in memory |
| `encoder/clip_source.hpp` | `open_clip(input)` | Opens an [input](../guides/encoding/inputs.md) as `ClipSource`, to read its pictures |
| | `open_sound(input, track)` | Reads the sound of an input |

The functions for encoding return an `EncodedClip`:

| Member | Meaning |
|---|---|
| `file` | The complete Bink file |
| `marker` | Its [version](../specifications/README.md#versions) |
| `width`, `height`, `frame_count` | Its size |
| `warnings` | What was wrong with the input |

### ClipEncodeOptions

| Member | Default | Option of the tool |
|---|---|---|
| `codec` | Bink 2 | `--bink1`, `--slices`, `--bink-audio-11` and so on. Set it with `CodecSwitches`, or change its members |
| `quality` | 0: use a data rate | `--quality-value` |
| `rates` | Automatic | `--data-rate`, `--peak-mult`, `--key-frames`. Add them with `rates.add("DataRate", "500000")` |
| `key_rate`, `key_frame_every` | 0 | `--key-rate`, `--key-frame-every` |
| `include` | All frames | `--include`. Use `FrameList::parse("(1-100)")` |
| `force_rate`, `adjust_rate` | From the input | `--force-frame-rate`, `--adjust-frame-rate` |
| `filters` | None | All [filters](bink2-encode.md#filters). Add them with `filters.add("Scale", "640,0")` |
| `use_alpha`, `alpha` | `false` | `--alpha`, `--alpha-premul-in` and so on |
| `nits`, `force_rec709` | Measured, `false` | `--nits`, `--force-rec709-input` |
| `use_sound`, `sound` | `true` | `--no-audio` and the options for [sound](bink2-encode.md#sound) |
| `extra_sound` | None | `--audio`. Use `open_sound` |
| `text` | Empty | `--text` |
| `threads` | 0: one per processor | `--cpus` |
| `raw_planes`, `raw_alpha` | Empty | `--raw-rad`, `--alpha-raw` |

The names for `add` are those in the column *RAD switch*, without the slash. `add` returns `false` for
a wrong value.

## Pictures in memory

Library: `bink2::dec`.

| Header | Function | Purpose |
|---|---|---|
| `container/sequence_encoder.hpp` | `encode_bink2_sequence(options, width, height, frames, read)` | Encodes a clip with control of the data rate |
| | `encode_bink1_sequence(...)` | The same for Bink 1 |
| | `read_from(frames)` | Makes a reader for pictures that are all in memory |
| `encoder/encoder.hpp` | `Bink2Encoder::create(options, width, height)`, `encode_frame(frame, params)` | Encodes one frame at a time. You control the size of each |
| | `Bink1Encoder::create(...)`, `encode_frame(...)` | The same for Bink 1 |
| | `bink2_container_slice_flags(slices, height)` | The flags for the file header |
| `encoder/rate_control.hpp` | `automatic_data_rate(...)` | The [rate](../guides/encoding/quality-and-size.md#the-automatic-rate) that the tool uses by default |
| `container/container_writer.hpp` | `build_bink_container(options, frames)` | Puts encoded frames into a file |
| | `add_header_text(header, text)` | Adds a text to the header |

### Sequence options

`Bink1SequenceOptions` and `Bink2SequenceOptions` share these members:

| Member | Default | Meaning |
|---|---|---|
| `fps_num`, `fps_den` | 15, 1 | Frame rate |
| `targets` | Empty | Bytes for each frame: the data rate divided by the frame rate |
| `peaks` | Empty | Most bytes for each frame. The tool uses three times the target |
| `keyframes` | Empty | 1 for each frame that must be a key frame |
| `key_frame_every` | 0: off | Longest distance between key frames |
| `key_rate` | 0: off | Extra rate for key frames |
| `two_pass` | `true` | Measures the clip in a first pass |
| `audio`, `analysis_audio_bytes` | Empty, 0 | Size of the sound, which is taken from the budget |
| `video` | | Options of the encoder for frames, see below |

### Encoder options

| Member | In | Default | Meaning |
|---|---|---|---|
| `marker` | Both | `BIKk`, `KB2n` | Version to write |
| `encode_alpha` | Both | `false` | The frames have an alpha plane |
| `quality_override` | Both | 0 | Fixed quality from 0.001 to 1 |
| `threads` | Both | 0: one per processor | Most threads. The result does not change |
| `slice_count` | Bink 2 | 1: automatic | 2, 3, 4 or 8 |
| `encode_hdr`, `hdr_nits` | Bink 2 | `false`, 0 | The frames have an HDR plane, and the brightest value in nits. 0 stands for 1000 |
| `vaq_mode` | Bink 2 | 0 | 0 is normal, 1 off, 2 light, 3 heavy |
| `alpha_weight_mode` | Bink 2 | `true` | Spends fewer bytes on transparent areas |
| `deb_flags` | Bink 2 | 0 | `0x4000` turns off the smoothing of edges between columns of blocks, `0x8000` of those between rows |
| `data_rate`, `frame_rate`, `frame_rate_div` | Bink 2 | 0, 15, 1 | Only for `encode_frame(frame)` without parameters |

### Frames

`VideoFrameView` has the planes `y`, `cr`, `cb`, `alpha` and `hdr`. Each is a `VideoPlaneView` with
`data`, `width`, `height` and `stride`. Cr and Cb have half the width and height, rounded up. The
encoder does not copy the planes before it returns.

## Sound in memory

Library: `bink2::dec`. Header: `audio/audio_encoder.hpp`.

| Function | Purpose |
|---|---|
| `BinkAudioEncoder::create(options)` | Options: `sample_rate`, `channels` (1 or 2), `flags` and `level` (0 to 199, default 4) |
| `encode_stream(samples, fps_num, fps_den, frames)` | Encodes the sound of a whole clip. Returns one chunk per video frame |
| `encode_frame(samples)` | Encodes one block of `frame_samples()` samples per channel |

The flags are in `audio_flags`: none for Bink Audio 1.0, `kDCT` for 1.1, and `kDCT | kVersion2` for
version 2. Put `BinkAudioChunk::data` into `ContainerFrame::audio_chunks` and describe the track with a
`ContainerTrack`. The [container](../specifications/container.md#track-tables) page explains its
numbers.
