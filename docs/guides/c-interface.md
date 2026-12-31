[← Documentation home](../../README.md) · [C functions](../reference/c-functions.md)

# C interface

The library has a C interface for decoding and one for encoding. This page shows both. It assumes
that you have read [Decoding](decoding/README.md), because the functions work in the same way.

| Header | Library | For |
|---|---|---|
| `bink2/c_api.h` | `bink2::dec` | Decoding |
| `bink2/c_encoder.h` | `bink2::clip` | Encoding files |

The headers are plain C. The libraries are C++, so link your program with a C++ compiler. CMake
does this by itself when you link the targets.

## Decode

```c
#include "bink2/c_api.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: decode <file>\n");
        return 1;
    }

    Bink2HBINK movie = bink2_open(argv[1], 0);
    if (movie == NULL) {
        fprintf(stderr, "%s\n", bink2_get_error());
        return 1;
    }

    const uint32_t width = bink2_get_width(movie);
    const uint32_t height = bink2_get_height(movie);
    const uint32_t frames = bink2_get_total_frames(movie);
    const uint32_t bgra32 = 5; /* see the pixel formats */
    uint8_t* pixels = malloc((size_t)width * height * 4);

    for (uint32_t i = 0; i < frames; ++i) {
        if (!bink2_do_frame(movie)) {
            fprintf(stderr, "frame %u: %s\n", i + 1, bink2_get_error());
            break;
        }
        /* 0 means that the pixels were written. */
        if (bink2_copy_to_buffer(movie, pixels, (int32_t)width * 4, height, 0, 0, bgra32) != 0) {
            fprintf(stderr, "frame %u was not drawn\n", i + 1);
        }
        bink2_next_frame(movie);
    }

    printf("%u frames of %ux%u\n", frames, width, height);
    free(pixels);
    bink2_close(movie);
    return 0;
}
```

### Results

Most functions return 1 for success and 0 for failure. `bink2_get_error` then has the message for
the calling thread. **Two functions are the other way round:** `bink2_copy_to_buffer` and
`bink2_copy_to_buffer_rect` return 0 when the pixels were written.

`bink2_do_frame_async_wait` returns 0 both when the frame is not ready and when it failed. Wait
with `-1`, and 0 always means a failure.

### Constants

The header has no names for flags and formats. Take the numbers from these tables:

- [Flags for `open_flags`](../reference/open-options.md#flags)
- [Pixel formats](../reference/surface-formats.md), which can be combined with the flags for
  copying in one argument
- [Flags for `bink2_goto`](decoding/playback.md#seek): 1 for `Quick` and 2 for `QuickSound`

### Sound

A C program cannot install a sound backend and cannot read the built-in one. Read the tracks
yourself, and turn automatic sound off with the flag `0x4000` and no track IDs:

```c
Bink2HBINK movie = bink2_open("movie.bk2", 0x4000);
Bink2HBINKTRACK track = bink2_open_track(movie, 0);
size_t size = bink2_get_track_max_size(track) + 16384;
uint8_t* pcm = malloc(size);

/* after each bink2_do_frame: */
uint32_t bytes = bink2_get_track_data(track, pcm, size);

free(pcm);
bink2_close_track(track);
bink2_close(movie);
```

Close the track before the movie. The interface does not tell the rate and the number of channels
of a track, so your program must know them.

## Encode

```c
#include "bink2/c_encoder.h"

#include <stdio.h>

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: encode <input> <output>\n");
        return 2;
    }

    const char* const options[] = {"--bink2", "--data-rate", "250000"};
    Bink2EncodedClip* clip = bink2_encode(argv[1], options, 3);
    if (clip == NULL) {
        fprintf(stderr, "%s\n", bink2_encode_get_error());
        return 1;
    }

    for (uint32_t i = 0; bink2_encoded_warning(clip, i) != NULL; ++i) {
        fprintf(stderr, "warning: %s\n", bink2_encoded_warning(clip, i));
    }

    FILE* out = fopen(argv[2], "wb");
    if (out != NULL) {
        fwrite(bink2_encoded_data(clip), 1, bink2_encoded_size(clip), out);
        fclose(out);
    }

    printf("%u frames, %zu bytes\n", bink2_encoded_total_frames(clip), bink2_encoded_size(clip));
    bink2_encoded_free(clip);
    return 0;
}
```

The options are those of [`bink2_encode`](../reference/bink2-encode.md), one string each. The file
stays in memory until `bink2_encoded_free`.

## What only C++ has

Direct access to the planes, [GPU buffers](decoding/gpu.md), sound backends, information about
tracks, your own file functions, and encoding pictures from memory.
