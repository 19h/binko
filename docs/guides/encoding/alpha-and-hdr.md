[← Encoding](README.md) · [Inputs](inputs.md)

# Alpha and HDR

Bink files can have two more planes next to the picture: alpha for transparency, in Bink 1 and
Bink 2, and one for bright light, in Bink 2 only.

## Alpha

The encoder ignores alpha unless you ask for it:

```sh
./build/bink2_encode logo.mov logo.bk2 --alpha
```

The input must have alpha, for example ProRes 4444, PNG, TGA or a Bink file with alpha. If every
pixel of the clip has the same alpha value, a Bink 2 file is marked as having none.

Alpha can also come from a raw file. It has one byte per pixel, frame after frame, in the size of
the input:

```sh
./build/bink2_encode movie.y4m movie.bk2 --alpha alpha.raw
```

| Option | When to use it |
|---|---|
| `--alpha-premul-in` | The colors of the input are already multiplied by alpha |
| `--alpha-premul-out` | The player expects colors that are multiplied by alpha |
| `--no-alpha-weight` | The colors of transparent areas matter. Otherwise the encoder spends few bytes on them |

To decode alpha, open the file with [`OpenFlags::Alpha`](../../reference/open-options.md#flags)
and use a [pixel format](../../reference/surface-formats.md) that has it. A player that does not
ask for alpha skips the plane.

## HDR

`--bink2-hdr` makes an HDR file:

```sh
./build/bink2_encode 'exr/shot????.exr*1-240' shot.bk2 --bink2-hdr --force-frame-rate 24
```

Only OpenEXR files, HDR Bink files and QuickTime files with more than 8 bits have the range for
this. The encoder reads all other formats with 8 bits. The value 1.0 in an OpenEXR file is
80 nits.

The encoder measures the brightest value in the first pass and stores the clip relative to it.
`--nits 1000` sets this value by hand, from 80 to 10,000. Pictures with 8 bits always count as
80 nits, so an HDR file made from them is not brighter.

`--force-rec709-input` treats the colors of the input as Rec. 709, whatever the file says.

Without `--bink2-hdr`, high-range pictures become a normal file.

### Show an HDR file

The decoder gives you the planes of an HDR file, but `copy_to_buffer` does not convert them. It
reports the frame as skipped and writes nothing. There are two ways to get a picture:

- Convert the planes in a shader. [Bink 2 video](../../specifications/bink2-video.md#hdr-pictures)
  has the formulas.
- Let the library make linear floats:

```cpp
#include "bink2/video/input_normalize.hpp"

const std::vector<float> rgba = bink2::rad_hdr_bink_to_float(
    movie.active_frame_planes(),
    movie.width(),
    movie.height(),
    std::span(movie.colorspace()).first<5>());
```

The result has four floats per pixel: red, green, blue and alpha, linear, with the primaries of
Rec. 709 and 1.0 for 80 nits. `movie.colorspace()[5]` is the brightest value of the clip in nits.
The function belongs to the encoder, which uses it to read HDR files. It works on one thread and
without SIMD, so prefer a shader for playback.
