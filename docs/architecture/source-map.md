[← Architecture](README.md) · [Contributing](../../CONTRIBUTING.md)

# Source map

This page says which directory does what. Public headers are in `include/bink2/`, and the directories
there have the same names as those in `src/`. Headers in `src/` are internal.

## bink2::dec

| Path | Contents |
|---|---|
| `src/api/c_api.cpp` | C interface of the decoder |
| `src/core/io.cpp` | Reading files and memory |
| `src/core/async_pool.cpp` | Worker threads of the decoder |
| `src/core/parallel_grid.cpp` | Threads of the encoder |
| `src/core/cpu_features.cpp` | What the processor can do |
| `src/core/memory.cpp` | Memory functions that a program can replace |
| `src/core/runtime_math.cpp` | `log`, `pow` and other functions, ported from musl |
| `src/core/switch_value.cpp` | Numbers in options |
| `src/video/decoder/` | `BinkDecoder`: opening, frames, playback |
| `src/video/bink1/` | Bink 1: decoder, and `encoder/` |
| `src/video/bink2/` | Bink 2: `decoder/` and `encoder/`, with SIMD code and tables next to them |
| `src/video/blitter.cpp` | Planes to RGB |
| `src/video/subtitles.cpp` | SRT text |
| `src/video/input_normalize/` | RGB to planes, resampling, color filters, HDR conversion |
| `src/video/frame_list.cpp` | Lists of frames such as `(1-100)` |
| `src/audio/audio.cpp`, `fft.cpp` | Bink Audio decoder and its transforms |
| `src/audio/audio_encoder.cpp` | Bink Audio encoder |
| `src/audio/sound_source.cpp`, `sound_list.cpp` | Resampling, mixing and joining sounds |
| `src/container/container_writer.cpp` | Writes Bink files |
| `src/encoder/sequence_encoder.cpp` | Passes over a clip |
| `src/encoder/rate_control.cpp` | Bytes for each frame |
| `src/encoder/codec_switch.cpp`, `rate_switch.cpp`, `filter_switch.cpp` | Meaning of the options |
| `src/encoder/clip_sound.cpp` | Sound of a clip |
| `src/encoder/input_list.cpp` | List files and picture series |
| `src/encoder/frame_queue.cpp` | Reads pictures ahead |
| `src/formats/avi/`, `common/` | AVI files |
| `src/formats/wav_reader.cpp`, `y4m_reader.cpp`, `smacker_reader.cpp` | WAV, Y4M and Smacker files |
| `src/formats/image/exr.cpp` | OpenEXR pictures |
| `src/formats/player_file.cpp` | Finds a Bink file inside a Windows program |

## bink2::clip

| Path | Contents |
|---|---|
| `src/api/c_encoder.cpp` | C interface of the encoder |
| `src/encoder/clip_encoder.cpp` | A clip from input to file |
| `src/encoder/clip_source.cpp` | Opens every kind of input |
| `src/encoder/encode_options.cpp` | Options of `bink2_encode` |
| `src/video/frame_converter.cpp` | Runs the filters |
| `src/audio/sound_mixer.cpp` | Changes the sound of a finished file |
| `src/formats/image/` | BMP, JPEG, PNG, TGA and TIFF pictures |
| `src/formats/mov/` | QuickTime files with Animation, PNG, JPEG and ProRes |

## Tools and tests

| Path | Contents |
|---|---|
| `tools/bink2_info.cpp`, `bink2_encode.cpp` | The two programs |
| `tests/audio/`, `core/`, `encoder/`, `formats/`, `video/` | Unit tests |
| `tests/support/` | What the unit tests share |
| `tests/encoder/oracle/` | Comparison with recorded results of RAD's encoder. See [Tests](../development/testing.md) |

## Where to start

| To change | Read |
|---|---|
| A step of decoding | `src/video/bink2/decoder/decoder.cpp` or `src/video/bink1/decoder.cpp` |
| What an option means | `src/encoder/encode_options.cpp`, then the `*_switch.cpp` file |
| How an input is read | `src/encoder/clip_source.cpp`, then the reader in `src/formats/` |
| Pixels before encoding | `src/video/frame_converter.cpp` |
| The file around the frames | `src/container/container_writer.cpp` and `src/video/decoder/decoder.cpp` |
