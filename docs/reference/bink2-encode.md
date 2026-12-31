[← Documentation home](../../README.md) · [Encoding](../guides/encoding/README.md) · [Value syntax](value-syntax.md)

# `bink2_encode`

```text
bink2_encode <input> <output> [options]
```

This page lists every option. The [guide](../guides/encoding/README.md) explains when to use which.
`bink2_encode --help` prints a short list.

- The first two arguments are always the [input](../guides/encoding/inputs.md) and the output.
- Messages go to the standard error output.
- Only options for rates and filters can appear more than once.
- The column *RAD switch* has the name of the same setting in RAD's command line encoder.

Marks in the tables: **L** means that a [frame list](value-syntax.md#frame-lists) can follow the
value. **M** means that the option also works with `--mix`.

## Version

| Option | Effect | RAD switch |
|---|---|---|
| `--bink2` | Bink 2, `KB2n`. This is the default | `/Bink2` |
| `--bink2-hdr` | Bink 2 with HDR | `/Bink2HDR` |
| `--bink1` | Bink 1, `BIKk` | `/Bink1` |
| `--bink1-old` | Bink 1, `BIKi` | `/Bink1Old` |
| `--bink1-marker <k\|i\|f\|g\|h>` | One of the five Bink 1 versions. Ignored for Bink 2 | None |
| `--v <n>` | Version number: 1 or 101 for `BIKk`, 100 for `BIKi`, 2 or 200 for Bink 2, 3 or 270 for HDR | `/V` |

The order of these options does not matter. When several are given, the strongest wins:
`--bink2-hdr`, `--bink2`, `--bink1-old`, `--bink1`, `--v`.

Old sound changes the version of a Bink 2 file from `KB2n` to `KB2j`, or to `KB2m` with HDR.

## Bink 2 pictures

| Option | Effect | RAD switch |
|---|---|---|
| `--slices <2\|3\|4\|8>` | [Number of slices](#number-of-slices). Default: 4 | `/Slices` |
| `--no-deblock` | No smoothing of block edges | `/NoDeblock` |
| `--no-deblock-up-down` | The same, only for edges that run from top to bottom | `/NoDeblockUpDown` |
| `--no-deblock-left-right` | The same, only for edges that run from left to right | `/NoDeblockLeftRight` |
| `--no-vaq` | The same quality for all blocks of a frame | `/NoVAQ` |
| `--light-vaq`, `--heavy-vaq` | Less or more difference between blocks | `/LightVAQ`, `/HeavyVAQ` |
| `--nits <80..10000>` | Brightest value of an HDR file. Default: measured | `/Nits` |
| `--force-rec709-input` | Takes the colors of HDR input for Rec. 709 | `/ForceRec709Input` |

In Bink 1 files, the options for slices, edges and VAQ change only the automatic data rate: it is
then calculated as for Bink 2.

### Number of slices

The height of the picture limits the number:

| Height | Most slices |
|---|---|
| Up to 96 | 1 |
| Up to 160 | 2 |
| Up to 224 | 3 |
| Up to 480 | 4 |
| Above | 8 |

Other numbers than 2, 3, 4 and 8 are ignored.

## Rate and quality

Rates are in bytes per second.

| Option | Effect | RAD switch |
|---|---|---|
| `--data-rate <n>` **L** | Average rate of video and sound, from 1000. 1 to 200 is a percentage of the input file's rate. 0 is automatic | `/D` |
| `--data-rate-long <n>` **L** | The same without percentages | `/DataRate` |
| `--data-rate-percent <1..200>` **L** | Percentage of the input file's rate | `/DataRateByPercent` |
| `--data-rate-automatic` **L** | [Rate by picture size](../guides/encoding/quality-and-size.md#the-automatic-rate). This is the default | `/DataRateAutomatic` |
| `--quality-value <0.001..1>` | Fixed quality in one pass. Data rates are ignored | `/DataRateByQuality` |
| `--peak-mult <1..10>` **L** | Highest rate as a multiple of the data rate. Default: 3 | `/PeakDataRateMult` |
| `--peak-rate <n>` **L** | Highest rate, from 1000 | `/PeakDataRate` |
| `--m <n>` **L** | `--peak-rate` for numbers above 1000, otherwise `--peak-mult` | `/M` |
| `--key-rate <n>` | Gives each key frame extra bytes: this number divided by the frame rate. One pass | `/KeyRate` |
| `--key-frame-every <n>` | A key frame at the latest after this many frames | `/KeyFrameEvery` |
| `--key-frames [n]` **L** | Every *n*th frame of the list is a key frame. Without a number, every one | `/KeyFrames` |
| `--include <list>` | Frames of the input to encode | `/Include` |

When options with frame lists overlap, the later one wins.

## Filters

Filters run in the order of the command line. The guide has
[examples](../guides/encoding/filters.md).

| Option | Effect | RAD switch |
|---|---|---|
| `--crop <x>[,y[,w[,h]]]` **L** | Keeps a part. 0 for width or height keeps the full size | `/Crop` |
| `--crop-x`, `--crop-y`, `--crop-w`, `--crop-h` | The same values one by one | `/X`, `/Y`, `/W`, `/H` |
| `--scale <w>[,h]` **L** | New size. 0: keep the shape. −1: size of the input. Other negative numbers: factor | `/Scale` |
| `--point-scale <w>[,h]` **L** | The same without blending | `/PointScale` |
| `--point-sample` | All `--scale` options work without blending | `/PointSample` |
| `--pad <w>[,h]` **L** | Centers the picture on black | `/Pad` |
| `--flip-h`, `--flip-v` **L** | Mirrors the picture | `/FlipH`, `/FlipV` |
| `--rotate-left`, `--rotate-right` | Turns the picture by 90° | `/RotateLeft`, `/RotateRight` |
| `--smooth <percent>` **L** | Blurs | `/Smooth` |
| `--denoise [strength][,radius]` **L** | Strength 0 to 1, default 0.05. Radius 1 to 8, default 2 | `/Denoise` |
| `--temporal-denoise [strength]` **L** | Strength 0 to 1, default 0.03 | `/TemporalDenoise` |
| `--deinterlace <1\|2\|9\|10>` **L** | Keeps one field. 9 and 10 blend | `/Deinterlace` |
| `--gamma <x>` **L** | Gamma curve. 1 changes nothing | `/Gamma` |
| `--black-clamp <0..1>` **L** | Turns dark values black | `/BlackClamp` |
| `--contrast <0..0.499>` **L** | Raises the contrast | `/Contrast` |
| `--brightness <x>[,y]` **L** | Factor, or a change from *x* to *y* over the frames of the list | `/Brightness` |
| `--saturation <x>` **L** | Factor. 1 changes nothing | `/Saturation` |
| `--force-frame-rate <rate>` **M** | Plays the frames at this [rate](value-syntax.md#frame-rates) | `/ForceFrameRate` |
| `--adjust-frame-rate <rate>` | Drops or repeats frames to get this rate | `/AdjustFrameRate` |

The two options for frame rates are not filters. Their place in the command line does not matter,
and each can be given once.

## Alpha and text

| Option | Effect | RAD switch |
|---|---|---|
| `--alpha` | Encodes the alpha of the input | `/Alpha` |
| `--alpha <file>`, `--alpha-raw <file>` | Takes alpha from a raw file, one byte per pixel of the input | None |
| `--no-alpha` | Undoes the options above | None |
| `--alpha-premul-in` | The colors of the input are multiplied by alpha | `/AlphaPremulIn` |
| `--alpha-premul-out` | Multiplies the colors of the output by alpha | `/AlphaPremulOut` |
| `--no-alpha-weight` | Encodes transparent areas as carefully as others | `/NoAlphaWeight` |
| `--no-alpha-warn` | Accepted without effect | `/NoAlphaWarn` |
| `--text <text>` | Stores a text in the header. `-` stores the command line. Not in `BIKi` and older files | `/Text` |

## Sound

| Option | Effect | RAD switch |
|---|---|---|
| `--audio <file>` | Uses the sound of this file | None |
| `--mix <file>` **M** | Changes the sound of a finished Bink file, see [below](#mix) | A program of its own |
| `--no-audio` | No sound | `/NoSound` |
| `--sound-compress <-1..99>` **M** | Compression. Default: 4. Higher is smaller. −1 is no sound | `/SoundCompress` |
| `--bink-audio-2` | Bink Audio 2, the default for Bink 2 | `/BinkAudio2` |
| `--bink-audio-11` | Bink Audio 1.1, the default for Bink 1 | `/BinkAudio11Deprecated` |
| `--bink-audio-v1` | Bink Audio 1.0 | `/BinkAudio1Deprecated` |
| `--track-id <n>` **M** | ID of the new track. Default: 0 | `/TrackID` |
| `--input-track <n>` **M** | Track ID to read from Bink and Smacker input, or the first channel of sound with 6 or 8 channels | `/InputTrack` |
| `--output-rate <n>` **M** | Samples per second | `/OutputSndRate` |
| `--audio-start-offset <ms>` **M** | Drops the beginning. A negative number inserts silence | `/AudioStartOffset` |
| `--normalize-peak [dB]` **M** | Sets the peak this far below the maximum. Default: 1 | `/NormalizePeak` |
| `--normalize-loudness [LUFS]` **M** | Sets the loudness, without the minus sign. Default: 16. Wins over the peak | `/NormalizeLoudness` |

These work only together with `--audio` or `--mix`:

| Option | Effect | RAD switch |
|---|---|---|
| `--loop` **M** | Repeats the sound until the video ends | `/Loop` |
| `--start-frame <n>` **M** | Frame at which the sound starts. Negative numbers are milliseconds | `/StartFrame` |
| `--input-force-type <1..4>` **M** | Reads a raw file: 1 is 8-bit mono, 2 is 8-bit stereo, 3 is 16-bit mono, 4 is 16-bit stereo. Needs the next option | `/InputForceType` |
| `--input-force-rate <n>` **M** | Samples per second of the raw file | `/InputForceRate` |
| `--input-skip <bytes>` **M** | Bytes to skip at its start | `/InputSkip` |

### Mix

```sh
./build/bink2_encode movie.bk2 new.bk2 --mix sound.wav
./build/bink2_encode movie.bk2 new.bk2 --mix - --track-id 1
```

With `--mix`, the input is a Bink file whose pictures stay as they are. The new track replaces the
one with the same ID or is added. `-` removes that track.

- Only options with the mark **M** are accepted.
- `--sound-compress` goes up to 199. In Bink 1 files and those with old sound, levels from 100 on
  select Bink Audio 1.0.
- `<file>|<offset>` as input reads a Bink file inside another file, from this byte on.

## Other

| Option | Effect | RAD switch |
|---|---|---|
| `--cpus <n>` **M** | Most threads. Default: one per processor | `/CPUs` |
| `--raw-rad <file>` | Replaces the pictures of the input with raw Y, Cr and Cb planes. For tests of the codec. Filters are not possible | None |
| `--help`, `-h` | Prints the options | None |

These other names mean the same: `--include-frames`, `--force-rate`, `--adjust-rate`, `--keyframes`,
`--crop-window`, `--x`, `--y`, `--w` and `--h`.

## Exit codes

| Code | Meaning |
|---|---|
| 0 | Success. There may be warnings |
| 1 | Encoding or writing failed, or a file named by an option cannot be read |
| 2 | Wrong options, or the input cannot be used |

## Environment

`BINK2_RAD_COMMANDLINE` replaces the text that `--text -` stores.
