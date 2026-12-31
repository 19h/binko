[← Encoding](README.md) · [`bink2_encode` reference](../../reference/bink2-encode.md#filters)

# Filters

Filters change the pictures before they are encoded. They run in the order in which you write
them, and most can appear more than once.

## Size

| Option | Effect |
|---|---|
| `--scale 640,360` | Scales to this size |
| `--scale 640,0` | Scales to this width and keeps the shape |
| `--scale -0.5,-0.5` | Scales to half the current size. A negative number is a factor |
| `--scale -1,-1` | Scales back to the size of the input |
| `--crop 100,50,320,200` | Keeps 320×200 pixels from the position 100, 50 |
| `--pad 800,600` | Puts the picture into the middle of a black one. A smaller size cuts the edges |
| `--rotate-left`, `--rotate-right` | Turns by 90° |
| `--flip-h`, `--flip-v` | Mirrors left and right, or top and bottom |

Because of the order, these two commands give different pictures:

```sh
./build/bink2_encode movie.y4m a.bk2 --crop 0,0,320,180 --scale 640,0
./build/bink2_encode movie.y4m b.bk2 --scale 640,0 --crop 0,0,320,180
```

`--point-sample` makes all `--scale` options repeat pixels instead of blending them, which
suits pixel art. `--point-scale` does it for one step. Widths and heights of the result must be
between 1 and 16384.

## Frame rate

| Option | Effect |
|---|---|
| `--force-frame-rate 25` | Plays the same frames at another speed. The sound does not change |
| `--adjust-frame-rate 25` | Keeps the speed and drops or repeats frames |

A rate can be a fraction, with a semicolon: `'30000;1001'`. A negative number is the time of a
frame in milliseconds, so `-40` is 25 frames per second.

## Color

| Option | Effect |
|---|---|
| `--brightness 1.2` | Multiplies the brightness |
| `--brightness '0,1(1-30)'` | Fades in from black over 30 frames |
| `--contrast 0.1` | Raises the contrast. The highest value is 0.499 |
| `--gamma 1.2` | Applies a gamma curve |
| `--black-clamp 0.05` | Makes dark noise black, from 0 to 1 |
| `--saturation 0` | Removes the color. 1 changes nothing, higher values give more color |

## Noise and interlacing

Noise costs many bytes. Removing some of it often helps more than a higher data rate.

| Option | Effect |
|---|---|
| `--denoise` | Smooths noise inside each frame. `--denoise 0.1,3` sets the strength (0 to 1, default 0.05) and the radius (1 to 8, default 2) |
| `--temporal-denoise` | Smooths noise between frames. The strength goes from 0 to 1, with 0.03 as default |
| `--smooth 20` | Blurs by a percentage |
| `--deinterlace 1`, `--deinterlace 2` | Rebuilds the picture from one of the two fields. Add 8 to blend them: `9` or `10` |

## For some frames only

Most filters take a list of frames in parentheses, directly after the value:

```sh
./build/bink2_encode movie.y4m movie.bk2 --smooth '30(100-200)' --flip-h '(1-50)'
```

The rotations are the exception. [Value syntax](../../reference/value-syntax.md#frame-lists)
explains the lists.
