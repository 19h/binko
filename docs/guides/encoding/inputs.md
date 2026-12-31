[← Encoding](README.md) · [Value syntax](../../reference/value-syntax.md)

# Inputs

This page lists what the encoder reads. It also shows how to use other files, numbered
pictures and lists of files.

## Formats

The encoder looks at the content of a file, not at its name.

| Format | Pictures | Sound |
|---|---|---|
| Bink 1 and Bink 2 | Yes | [One track, or a surround group](sound.md#choose-a-track) |
| Smacker, also inside `.exe` and `.scr` files | Yes | One track |
| QuickTime `.mov` | Uncompressed, Animation, PNG, Photo JPEG, ProRes | PCM, IMA ADPCM |
| Y4M | 8-bit 4:2:0, 4:2:2, and 4:4:4 with alpha; not interlaced | None |
| AVI | Uncompressed only: planar 4:2:0, YUY2, UYVY, RGB24, RGB32, 8-bit palette | PCM, float, A-law, mu-law |
| WAV, also RF64 | A black clip of 4×4 pixels at 15 frames per second | PCM, float, A-law, mu-law |
| PNG, JPEG, BMP, TGA, TIFF, PNM | Single pictures and series | None |
| OpenEXR | Single pictures and series, for [HDR](alpha-and-hdr.md#hdr) | None |

QuickTime files with Photo JPEG, PNG or 8-bit 4:2:2 pictures must have a name that ends in
`.mov`.

## Convert other files first

MP4, MKV, H.264, AAC, MP3 and other compressed formats are refused. Convert them with ffmpeg:

```sh
ffmpeg -i input.mp4 -pix_fmt yuv420p input.y4m
ffmpeg -i input.mp4 -vn -c:a pcm_s16le input.wav
./build/bink2_encode input.y4m output.bk2 --audio input.wav
```

For a source with alpha, use ProRes 4444 in a `.mov` file, which also holds the sound:

```sh
ffmpeg -i input.webm -c:v prores_ks -profile:v 4444 -pix_fmt yuva444p10le -c:a pcm_s16le input.mov
./build/bink2_encode input.mov output.bk2 --alpha
```

## Numbered pictures

Write a `?` for each digit, then `*`, the first number, `-` and the last number:

```sh
./build/bink2_encode 'series/shot????.png*1-120' shot.bk2
```

- Put the name in quotes, because the shell also uses `?` and `*`.
- Always give the numbers, and only numbers whose files exist.
- When the last number is smaller than the first, the pictures run backwards.
- A series has 15 frames per second. `--force-frame-rate` changes that.

## Several files in a row

A `.lst` file joins inputs. It has one file or series per line:

```text
# intro.lst
title.png /Loop30
opening.y4m /Include(1-100)
scene????.png*1-200
credits.mov
```

```sh
./build/bink2_encode intro.lst intro.bk2
```

This shows the title for 30 frames, then the first 100 frames of the opening, then the rest.
The first file decides the size, the frame rate and whether there is alpha.
[Value syntax](../../reference/value-syntax.md#list-files) describes the lines in full.

## A part of the input

`--include` takes the frames to keep, in parentheses:

```sh
./build/bink2_encode movie.y4m part.bk2 --include '(1-100)'
./build/bink2_encode movie.y4m part.bk2 --include '(t20-t30;t60-)'
```

The first line keeps the first 100 frames. The second one keeps the seconds 20 to 30, and
everything from second 60 on. The sound of the same parts is kept.
[Value syntax](../../reference/value-syntax.md#frame-lists) has all forms.
