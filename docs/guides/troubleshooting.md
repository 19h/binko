[← Documentation home](../../README.md) · [Limits](../reference/limits.md) · [Errors](../reference/errors.md)

# Troubleshooting

Find what you see, then what to do.

## Building

| You see | Reason and solution |
|---|---|
| `no template named 'expected' in namespace 'std'` | Your project compiles the headers with an older standard, or the C++ library is too old. Set `CMAKE_CXX_STANDARD` to 23, see [Building](../getting-started/building.md#use-it-in-another-project) |
| `Could NOT find ZLIB` | Install zlib with its headers. On Debian and Ubuntu, the package is `zlib1g-dev` |
| `ctest` runs fewer than four tests | CMake found no Python 3 or no NumPy, see [Tests](../development/testing.md#what-each-test-needs) |

## Encoding

| You see | Reason and solution |
|---|---|
| `Only PCM and IMA ADPCM sound is supported in QuickTime files.` | The input is an MP4 file or a QuickTime file with compressed sound. [Convert it first](encoding/inputs.md#convert-other-files-first) |
| `Invalid data rate, percentage, peak or frame list.` | The rate is below 1000 and not a percentage, or a frame list has no parentheses. Write `'(1;60)'`, not `'1;60'` |
| `Invalid include list.` | The same: the list must be in parentheses |
| The shell reports `syntax error near unexpected token` or `no matches found` | Put values with `(`, `?`, `*` or `;` in quotes |
| `... is given twice.` | Only options for rates and filters can be repeated |
| A series of pictures plays at the wrong speed | It has 15 frames per second by default. Use `--force-frame-rate` |
| The file has no transparency | Add `--alpha`. In Bink 2, a clip with the same alpha everywhere is also stored without it |
| Encoding is very slow | Build with `-DCMAKE_BUILD_TYPE=Release` |

## Decoding

| You see | Reason and solution |
|---|---|
| `copy_to_buffer` writes nothing and returns `true` | The file is HDR, see [Show an HDR file](encoding/alpha-and-hdr.md#show-an-hdr-file) |
| `copy_to_buffer` returns `false`, and you expected `true` | `false` means that the pixels were written |
| `has_alpha()` is `false` for a file with alpha | Open it with [`OpenFlags::Alpha`](../reference/open-options.md#flags) |
| No sound with `sound_backend()` | The file has Bink Audio 1.0, or its samples were not taken out in time. See [Sound](decoding/sound.md#play-a-track) |
| `Thread number not started.` | Call `AsyncPool::start_thread` for each number first, see [Threads](decoding/threads.md) |
| Threads do not make it faster | The file has one slice, or it is Bink 1. `bink2_info` shows the number of slices |
| `Bink 2.0 (pre-2.2) bitstream missing bit 13 flag.` | The file uses the first version of Bink 2, which is [not supported](../reference/limits.md#decoder) |
| `Error reading file.` at some frame | The file is cut off |
| `This file has bad frame size data.` | The table of frames is damaged |
| Seeking takes long | The file has few key frames. Encode it with [more of them](encoding/quality-and-size.md#key-frames), or [jump to one](decoding/playback.md#seek) |

## Tools

| You see | Reason and solution |
|---|---|
| `bink2_info --to-mp4` fails at once | `ffmpeg` is not in the `PATH`, or the system is Windows |
| `--dump-ppm` writes no files | The directory does not exist, or the file is HDR |
| The colors of a Y4M file look washed out or too strong | Y4M does not say whether the values use the full range. Tell your program. Files from this encoder use it, except for those made with `--bink1-old` |
