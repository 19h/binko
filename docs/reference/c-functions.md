[← Documentation home](../../README.md) · [C interface](../guides/c-interface.md)

# C functions

This page lists the functions of `bink2/c_api.h` and `bink2/c_encoder.h`. Each works like the C++
function named next to it, which [C++ decoder](cpp-decoder.md) describes.

`h` is a `Bink2HBINK`. Unless a table says something else, `int32_t` results are 1 for success and 0 for
failure. All functions accept a null handle and then fail or do nothing.

## Open and close

| Function | Purpose |
|---|---|
| `bink2_open(path, open_flags)` | Opens a file. Returns `NULL` on failure |
| `bink2_open_with_options(path, options)` | The same with [options](open-options.md#options) |
| `bink2_open_from_memory(data, size, options)` | Uses data in memory, which must stay valid |
| `bink2_close(h)` | Closes the file |
| `bink2_get_error()` | The last error message of this thread. A successful call to a function that opens a file clears it |

## Information

| Function | Result |
|---|---|
| `bink2_get_width(h)`, `bink2_get_height(h)` | Size of the picture |
| `bink2_get_total_frames(h)`, `bink2_get_current_frame(h)` | Number of frames, and the current one from 1 |
| `bink2_get_frame_rate(h)`, `bink2_get_frame_rate_div(h)` | Frame rate as a fraction |
| `bink2_is_bink2(h)`, `bink2_has_alpha(h)`, `bink2_has_hdr(h)` | 1 for yes, 0 for no |

## Decode and play

| Function | C++ | Result |
|---|---|---|
| `bink2_do_frame(h)` | `do_frame` | 1 or 0 |
| `bink2_do_frame_plane(h, flags)` | `do_frame_plane` | 1 or 0. The flags have no effect |
| `bink2_do_frame_async(h, a, b)` | `do_frame_async` | 1 or 0 |
| `bink2_do_frame_async_multi(h, threads, count)` | `do_frame_async_multi` | 1 or 0 |
| `bink2_do_frame_async_wait(h, microseconds)` | `do_frame_async_wait` | 1 when ready, 0 when not ready or failed |
| `bink2_next_frame(h)` | `next_frame` | |
| `bink2_wait(h)` | `wait` | 1 while it is too early |
| `bink2_should_skip(h)` | `should_skip` | 1 when it is too late to draw |
| `bink2_pause(h, on)` | `pause` | 1 while paused |
| `bink2_goto(h, frame, flags)` | `goto_frame` | 1 or 0. Flags: 1 `Quick`, 2 `QuickSound` |
| `bink2_get_key_frame(h, frame, which)` | `get_key_frame` | The frame. `which`: 0 previous, 1 next, 2 closest |
| `bink2_set_will_loop(h, on)` | `set_will_loop` | |
| `bink2_set_video_on_off(h, on)`, `bink2_set_sound_on_off(h, on)` | `set_video_on_off`, `set_sound_on_off` | The new state |
| `bink2_control_background_io(h, what)` | `control_background_io` | 1 while reading is suspended |

## Get pictures

| Function | Result |
|---|---|
| `bink2_copy_to_buffer(h, target, pitch, rows, x, y, format)` | **0 when written**, 1 when skipped or failed |
| `bink2_copy_to_buffer_rect(h, target, pitch, rows, x, y, src_x, src_y, src_w, src_h, format)` | The same |

`format` is the number of a [pixel format](surface-formats.md), plus
[flags for copying](surface-formats.md#flags-for-copying).

## Sound

| Function | Purpose |
|---|---|
| `bink2_open_track(h, index)` | Opens a track by its position, from 0. Returns `NULL` on failure |
| `bink2_get_track_max_size(track)` | Most bytes of samples in a frame. Add 16,384 for the size of your buffer |
| `bink2_get_track_data(track, target, bytes)` | Decodes the samples of the current frame. Returns the number of bytes |
| `bink2_close_track(track)` | Closes it. Do this before `bink2_close` |
| `bink2_set_volume(h, track_id, volume)`, `bink2_set_pan(h, track_id, position)` | Change the built-in sound output, which C programs cannot read |

## Threads

| Function | Purpose |
|---|---|
| `bink2_start_async_thread(n)` | Starts worker *n*, from 0 to 6 |
| `bink2_request_stop_async_thread(n)` | Tells it to stop |
| `bink2_wait_stop_async_thread(n)` | Waits until it has stopped |

## Subtitles

| Function | Purpose |
|---|---|
| `bink2_load_subtitles_file(h, path)`, `bink2_load_subtitles_memory(h, data, size)` | Reads SRT text |
| `bink2_current_subtitle(h, &index, &cue)` | Fills `cue` with the text for the current frame. Start with `index` 0 and call it until it returns 0 |
| `bink2_get_subtitle_by_index(h, n, &cue)` | The *n*th text, from 0 |

`cue.text` stays valid until the next call of one of the last two functions.

## Statistics and memory

| Function | Purpose |
|---|---|
| `bink2_get_summary(h, &summary)` | Times and data rates since the file was opened |
| `bink2_get_realtime(h, &realtime, frames)` | The same for the last frames |
| `bink2_get_platform_info(0)` | Number of processors |
| `bink2_set_memory(allocate, free)` | Memory functions for GPU buffers, which only C++ programs have |
| `bink2_logo_address()` | A placeholder of 16 bytes, not a picture |

## Encode

Header `bink2/c_encoder.h`, library `bink2::clip`.

| Function | Purpose |
|---|---|
| `bink2_encode(input, options, count)` | Encodes a file with the options of [`bink2_encode`](bink2-encode.md). Returns `NULL` on failure |
| `bink2_encode_get_error()` | The last error message of this thread |
| `bink2_encode_help()` | The list of options as text |
| `bink2_encoded_data(clip)`, `bink2_encoded_size(clip)` | The Bink file |
| `bink2_encoded_width(clip)`, `bink2_encoded_height(clip)`, `bink2_encoded_total_frames(clip)` | Its size |
| `bink2_encoded_warning(clip, n)` | The *n*th warning from 0, or `NULL` after the last one |
| `bink2_encoded_free(clip)` | Frees everything, including the data |
