[← Documentation home](../../../README.md) · [`bink2_encode` reference](../../reference/bink2-encode.md)

# Encoding

`bink2_encode` turns pictures and sound into a Bink file. This page covers the common cases.
The chapters below go deeper, one subject each.

| Chapter | Subject |
|---|---|
| [Inputs](inputs.md) | File formats, conversion with ffmpeg, picture series, lists of files |
| [Quality and size](quality-and-size.md) | Data rates, fixed quality, peaks, key frames |
| [Filters](filters.md) | Size, frame rate, color, noise |
| [Sound](sound.md) | Codecs, levels, tracks, the sound of finished files |
| [Alpha and HDR](alpha-and-hdr.md) | Transparent and high dynamic range video |
| [Encoding from code](from-code.md) | The same from C++, and frames in memory |

## The command

```sh
./build/bink2_encode <input> <output> [options]
```

The order is fixed: input, output, options. All messages go to the standard error output.
The exit code is 0 for success, 1 for a failure, and 2 for wrong options or an input that
cannot be used.

## Choose the version

| Option | Result | Use it for |
|---|---|---|
| None, or `--bink2` | `KB2n` | Players with the current Bink 2 |
| `--bink-audio-11` | `KB2j` | Bink 2 players without Bink Audio 2 |
| `--bink2-hdr` | `KB2n` with an HDR plane | [HDR](alpha-and-hdr.md#hdr) |
| `--bink1` | `BIKk` | Bink 1 players |
| `--bink1-old` | `BIKi` | Bink 1 players that do not know `BIKk` |

[Versions](../../specifications/README.md#versions) explains the names.

## Common commands

A video with a separate sound file:

```sh
./build/bink2_encode movie.y4m movie.bk2 --audio movie.wav
```

An average of 500,000 bytes per second:

```sh
./build/bink2_encode movie.y4m movie.bk2 --data-rate 500000
```

A fixed quality, whatever the size:

```sh
./build/bink2_encode movie.y4m movie.bk2 --quality-value 0.5
```

A numbered series of pictures at 30 frames per second:

```sh
./build/bink2_encode 'shot????.png*1-120' shot.bk2 --force-frame-rate 30
```

640 pixels wide, and only the first ten seconds:

```sh
./build/bink2_encode movie.y4m small.bk2 --scale 640,0 --include '(t0-t10)'
```

With transparency:

```sh
./build/bink2_encode logo.mov logo.bk2 --alpha
```

## Speed

By default, the encoder uses one thread per processor and encodes every clip twice. The first
pass measures the pictures, and the second one writes them.

- `--quality-value` and `--key-rate` need only one pass.
- `--cpus 4` limits the threads. The file is the same for any number, with
  [two exceptions](../../reference/limits.md#encoder).

The output is kept in memory until it is complete. If encoding fails, no file is written.
