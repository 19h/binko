[← Encoding](README.md) · [Filters](filters.md)

# Quality and size

The encoder either aims at a data rate or keeps a fixed quality. This page explains both, and
the settings for peaks and key frames.

All rates are in **bytes** per second, not in bits.

## Which one to use

| You want | Use | Passes |
|---|---|---|
| A sensible file without choosing a number | Nothing | 2 |
| A file of a known size | `--data-rate` | 2 |
| The same quality in every clip, whatever the size | `--quality-value` | 1 |

If you give both, `--quality-value` wins.

## The automatic rate

Without an option, the encoder calculates the rate from the picture size:

| | Up to 1,310,720 pixels | Larger |
|---|---|---|
| Bink 2 | 1 byte per second and pixel | ¾ byte |
| Bink 1 | 1½ bytes | 1⅛ bytes |

From 32 frames per second on, this is multiplied by 1¾, or by 1½ for the larger pictures. A
clip shorter than one second gets three times the rate. A Bink 2 file never gets a higher
automatic rate than its input file has.

A clip of 640×360 pixels therefore gets 230,400 bytes per second in Bink 2.

## A data rate

```sh
./build/bink2_encode movie.y4m movie.bk2 --data-rate 500000
```

This includes the sound. The first pass measures how hard each frame is, and the second pass
divides the bytes between the frames.

- The smallest rate is 1000.
- A number from 1 to 200 is a percentage of the input file's rate. This is useful when you
  encode a Bink file again, but not for Y4M and other uncompressed files.
- Different parts can have different rates:

```sh
./build/bink2_encode movie.y4m movie.bk2 --data-rate '200000(1-600)' --data-rate '500000(601-)'
```

## Peaks

The data rate is an average. `--peak-mult` limits how far single frames may go above it. The
default is 3 times. These two commands do the same:

```sh
./build/bink2_encode movie.y4m movie.bk2 --data-rate 500000 --peak-mult 1.5
./build/bink2_encode movie.y4m movie.bk2 --data-rate 500000 --peak-rate 750000
```

Use a low limit when the file plays from slow storage.

## A fixed quality

```sh
./build/bink2_encode movie.y4m movie.bk2 --quality-value 0.5
```

The value goes from 0.001 to 1. Higher values give better and larger files. Nothing limits the
size, so try some values on a typical clip first.

## Key frames

A player can only start to decode at a key frame. The first frame is always one. In Bink 2, a
frame that can reuse almost nothing of the frame before also becomes one, for example at a
cut. Many clips therefore have a single key frame. For fast
[seeking](../decoding/playback.md#seek), ask for more:

| Option | Key frames |
|---|---|
| `--key-frame-every 60` | At least every 60 frames |
| `--key-frames 60` | Frames 1, 61, 121 and so on |
| `--key-frames '(200;450)'` | The listed frames |

Key frames are larger than other frames. At the same data rate, more of them leave less for the
rest. `--key-rate` gives each one extra bytes instead, but works in one pass only.

## Blocks

Two groups of options change how Bink 2 treats the blocks of a picture:

| Option | Effect |
|---|---|
| `--light-vaq`, `--heavy-vaq`, `--no-vaq` | The quality may differ less, more or not at all between the blocks of a frame |
| `--no-deblock` | The player does not smooth the edges between blocks. Decoding needs less work, and low data rates look worse |
