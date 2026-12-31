[← Encoding](README.md) · [`bink2_encode` reference](../../reference/bink2-encode.md#sound)

# Sound

This page covers the sound of a new file, and how to change the sound of a finished one
without touching its pictures.

## Add sound

The encoder uses the sound of the input if it has any. `--audio` takes another file instead,
and `--no-audio` leaves the sound out:

```sh
./build/bink2_encode movie.y4m movie.bk2 --audio movie.wav
./build/bink2_encode movie.avi silent.bk2 --no-audio
```

`--audio` accepts every [input](inputs.md#formats) that has sound, also a Bink file. Sound that
is longer than the pictures is cut. Shorter sound is followed by silence, or starts again with
`--loop`.

## Choose the codec

| Option | Codec | Bink 2 version |
|---|---|---|
| None, or `--bink-audio-2` | Bink Audio 2 | `KB2n` |
| `--bink-audio-11` | Bink Audio 1.1 | `KB2j`, or `KB2m` with HDR |
| `--bink-audio-v1` | Bink Audio 1.0 | The same |

Bink 1 files use Bink Audio 1.1 unless you ask for 1.0.

## Choose the quality

`--sound-compress` takes a level from 0 to 99. The default is 4. Higher levels are smaller and
worse. `-1` leaves the sound out.

The sound counts towards the [data rate](quality-and-size.md#a-data-rate).

## Change level, rate and start

| Option | Effect |
|---|---|
| `--normalize-peak` | Makes the loudest sample 1 dB below the maximum. A number sets another distance |
| `--normalize-loudness` | Brings the loudness to −16 LUFS. A number sets another level, without the minus sign |
| `--output-rate 24000` | Converts to this number of samples per second |
| `--start-frame 31` | Starts the sound at this frame, with silence before it. A negative number is a time in milliseconds. Only with `--audio` or `--mix` |
| `--audio-start-offset 500` | Skips the first 500 milliseconds of the sound. A negative number inserts silence, and then as much is missing at the end |

## Choose a track

A Bink file can have several tracks, for example one per language. Each has an ID, which
[`bink2_info`](../../reference/bink2-info.md#what-it-prints) shows.

| Option | Effect |
|---|---|
| `--track-id 5` | The ID that the new track gets. The default is 0 |
| `--input-track 2` | The ID of the track to read when the input is a Bink file |

Sound with 6 or 8 channels becomes that many mono tracks. The first one gets the ID from
`--track-id`, and the others follow. When a Bink file has such a group, it is also read as a
group. Of any other file with several tracks, the encoder reads one.

## Change the sound of a finished file

`--mix` copies the pictures as they are and replaces only the sound:

```sh
./build/bink2_encode movie.bk2 new.bk2 --mix french.wav
```

The new track takes the place of the one with the same ID. With a new ID, it is added. This
gives a file two languages:

```sh
./build/bink2_encode movie.bk2 two.bk2 --mix french.wav --track-id 1
```

With `-` in place of the file, the track with that ID is removed:

```sh
./build/bink2_encode two.bk2 one.bk2 --mix - --track-id 1
```

The Bink file decides whether the sound uses Bink Audio 2. Apart from the sound options on this
page, only `--force-frame-rate` and `--cpus` work together with `--mix`.

## Raw sound

For a file without a header, describe the samples:

```sh
./build/bink2_encode movie.y4m movie.bk2 --audio sound.raw --input-force-type 4 --input-force-rate 48000
```

The types are 1 for 8-bit mono, 2 for 8-bit stereo, 3 for 16-bit mono and 4 for 16-bit stereo.
`--input-skip` jumps over a number of bytes at the start.
