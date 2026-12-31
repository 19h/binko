[← Documentation home](../../README.md) · [Troubleshooting](../guides/troubleshooting.md)

# Errors

Functions that can fail return `bink2::Expected<T>`, which is `std::expected<T, bink2::Error>`. An
`Error` has a `code` and a `message` in English. Decide by the code; the messages can change.

The C interface gives only the message, through `bink2_get_error` and `bink2_encode_get_error`.

## Opening a file

| Code | Meaning |
|---|---|
| `IOError` | The file cannot be opened or ends inside its header |
| `NotABinkFile` | The first four bytes are not a known [version](../specifications/README.md#versions) |
| `NoCompressedFrames` | The file has no frames |
| `CorruptHeader` | A number in the header is outside of its [limits](limits.md#decoder) |
| `BadFrameSizeData` | The table of frames contradicts the size of the file or of the largest frame in the header |
| `InvalidArgument` | The offset is behind the end of the data in memory |

## Decoding

| Code | Meaning |
|---|---|
| `IOError` | The file ends too early, or reading failed |
| `CorruptBitstream` | The Bink 2 frame is damaged |
| `UnsupportedFeature` | The Bink 2 frame uses the first version of the format, or the pixel format does not exist |
| `InvalidState` | There are no pictures to copy, for example in GPU mode |
| `OutOfRange` | There is no track with this number |
| `GpuRequiresBink22` | GPU buffers need Bink 2.2 or newer |
| `GpuConflictWithCpuBuffers` | A decoder cannot have pictures and GPU buffers at the same time |

The Bink 1 decoder and the sound decoder do not report damaged data.

## Threads

| Code | Meaning |
|---|---|
| `AsyncOutOfRange` | The number of the worker is above 6 |
| `AsyncAlreadyStarted` | The worker runs already |
| `AsyncNotStarted` | The worker does not run |
| `AsyncAlreadyInProgress` | The last frame is not finished. Call `do_frame_async_wait` first |

## Subtitles

| Code | Meaning |
|---|---|
| `IOError` | The file cannot be read |
| `SubtitleParseError` | The text is not SRT, or shorter than 24 bytes |
| `SubtitleUtf16Unsupported` | The text is UTF-16 |
| `SubtitleTooLarge` | The text has 1 MiB or more |

## Encoding

| Code | Meaning |
|---|---|
| `InvalidArgument` | A setting is wrong, or the input is missing, damaged or does not fit the settings |
| `IOError` | A file that an option names cannot be read |
| `UnsupportedFeature` | The input is a kind of file, or has a codec, that the encoder does not read |
| `UnsupportedVersion` | The encoder for frames does not write this version |
| `OutOfRange` | A frame, a plane or a sound chunk is larger than 4 GiB |
| `InvalidState` | The encoder object was not made with `create` |
| `OutOfMemory` | There is not enough memory for the Bink file whose sound changes |

`encode_clip` reports a missing input as `InvalidArgument`, not as `IOError`. An unusual variant of
a known format, such as Y4M with 10 bits, can also be `InvalidArgument`. The message starts with the
name of the file.

## Never returned

`AsyncQueueFull`, `AsyncQueueBroken` and `DecodeError` exist, but no function returns them.
