[← Documentation home](../../README.md) · [Converting Bink files](../guides/converting-bink-files.md)

# `bink2_info`

```text
bink2_info <file> [options]
```

Shows what is in a Bink file and converts it to other formats. The file name comes first. Without
options, the tool only prints information and decodes nothing.

## Options

| Option | Effect |
|---|---|
| `--to-mp4 <file>` | Writes an MP4 file with `ffmpeg`: H.264 video, AAC sound with 192 kbit/s, all tracks. Not on Windows |
| `--crf <0..51>` | Quality of the H.264 encoder. Lower is better. Default: 18 |
| `--preset <name>` | Speed of the H.264 encoder, such as `slow`. Default: `fast` |
| `--dump-y4m <file>` | Writes the pictures as 8-bit 4:2:0. `-` is the standard output |
| `--dump-ppm <prefix>` | Writes each frame as `<prefix>00001.ppm`, `<prefix>00002.ppm` and so on. Nothing for HDR files |
| `--dump-wav <file>` | Writes the first sound track as 16-bit PCM |
| `--frames <n>` | Decodes at most this many frames |
| `--threads <1..7>` | Threads for Bink 2 files with several slices. Default: one per slice for `--to-mp4`, otherwise 1 |
| `--srt <file>` | Loads subtitles, prints their number and puts them into the MP4 file |

Several conversions can run together. Odd widths and heights are rounded up to even ones in Y4M
and MP4 files.

`--to-mp4` creates `<file>.bink2_vid.mp4` and one `<file>.bink2_trk<n>.wav` per track next to the
output, and deletes them at the end. They stay when the conversion fails.

## What it prints

| Line | Meaning |
|---|---|
| `Format` | [Version](../specifications/README.md#versions) of the file |
| `Resolution`, `Frames` | Size of the picture and number of frames |
| `Frame Rate` | As a fraction and as a number |
| `Alpha / HDR` | Whether the file has these planes |
| `Slices` | Parts of a picture that can be decoded at the same time. Always 1 for Bink 1 |
| `Audio Tracks` | Number of tracks |
| `CPU Features` | What this computer has. It says nothing about the file |
| `Track[n]` | `id`: number that programs use to choose the track. `freq`, `ch`: samples per second and channels. `max_bytes`: most bytes of PCM in one frame |

The `flags` of a track tell its codec:

| Flags | Codec |
|---|---|
| `0x0` | Bink Audio 1.0 |
| `0x1` | Bink Audio 1.1 |
| `0x5` | Bink Audio 2 |

After decoding, the last line has the number of frames and the time for video, sound and conversion
to RGB. `wall` is the whole time, including the time for writing files.

With `--dump-y4m -`, all of this goes to the standard error output.

## Exit codes

| Code | Meaning |
|---|---|
| 0 | Success |
| 1 | Wrong or missing options |
| 2 | The file cannot be opened |
| 3 | An output file, the subtitles or `ffmpeg` cannot be opened |
| 4 | A frame cannot be decoded |
| 5 | Writing failed |
| 6 | `ffmpeg` failed |
