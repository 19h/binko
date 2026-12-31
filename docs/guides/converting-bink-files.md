[← Documentation home](../../README.md) · [`bink2_info` reference](../reference/bink2-info.md)

# Converting Bink files

`bink2_info` turns Bink files into other formats. This page shows the usual conversions. The
[reference](../reference/bink2-info.md) has every option and exit code.

## To MP4

```sh
./build/bink2_info movie.bk2 --to-mp4 movie.mp4
```

The tool decodes the file and starts `ffmpeg`, which must be in the `PATH`. ffmpeg encodes the
pictures as H.264 and every sound track as AAC. Two options control the H.264 encoder:

```sh
./build/bink2_info movie.bk2 --to-mp4 movie.mp4 --crf 23 --preset slow
```

`--srt subtitles.srt` adds a subtitle track.

While it runs, the tool keeps a silent video and one WAV file per track next to the output.
This conversion does not work on Windows. Use a Y4M file and a WAV file there.

## To Y4M

```sh
./build/bink2_info movie.bk2 --dump-y4m movie.y4m
```

Y4M keeps the decoded pictures without loss, as 8-bit 4:2:0. With `-` for the file name, the
pictures go to the standard output and the information goes to the standard error output:

```sh
./build/bink2_info movie.bk2 --dump-y4m - | ffmpeg -f yuv4mpegpipe -i - -c:v libx265 movie.mkv
```

## To WAV

```sh
./build/bink2_info movie.bk2 --dump-wav movie.wav
```

This writes the first sound track as 16-bit PCM. To get another track, use `--to-mp4`, which
keeps them all, or read the track [in a program](decoding/sound.md#read-a-track).

## To pictures

```sh
mkdir -p frames
./build/bink2_info movie.bk2 --dump-ppm frames/movie_ --frames 10
```

This writes `frames/movie_00001.ppm` and so on, in 24-bit RGB. The directory must exist.
`--frames` stops after that many frames and works with every conversion.

## What is lost

| In the Bink file | In the result |
|---|---|
| Alpha plane | Left out of all formats |
| HDR | MP4 and Y4M get the Y, Cr and Cb planes without the plane for bright parts, so the colors are wrong. No PPM files are written |
| Range and matrix of the colors | MP4 files are converted to BT.709 with the limited range. Y4M files get the planes as they are, and do not say whether these use the [full range](../specifications/container.md#flags) |
| Sound tracks after the first | Kept in MP4 only |

## Faster

For Bink 2 files with several slices, `--threads` decodes on up to seven threads:

```sh
./build/bink2_info movie.bk2 --dump-y4m movie.y4m --threads 4
```

The result is the same. `--to-mp4` uses one thread per slice by itself. The other conversions
use one thread unless you ask for more.

## Measure the decoder

With only `--frames`, the tool decodes and writes nothing. It then prints the time:

```sh
./build/bink2_info movie.bk2 --frames 100000
```

A number above the length of the clip means all frames.
