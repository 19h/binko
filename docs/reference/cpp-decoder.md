[← Documentation home](../../README.md) · [Decoding](../guides/decoding/README.md) · [Errors](errors.md)

# C++ decoder

This page lists the functions of the decoder by purpose. All names are in the namespace `bink2`. The
header `bink2/bink2.hpp` includes everything on this page. The library is `bink2::dec`.

`Expected<T>` is `std::expected<T, Error>`.

## BinkDecoder

An object belongs to one thread at a time. It cannot be copied.

### Open and close

| Function | Result | Purpose |
|---|---|---|
| `open(path, options, sound_factory)` | `Expected<unique_ptr<BinkDecoder>>` | Opens a file. Static |
| `open_from_memory(data, options, sound_factory)` | The same | Uses data in memory without a copy. Static |
| `close()` | | Waits for work in progress and frees everything. The destructor does the same |

[Open options and flags](open-options.md) describes `options`, and
[Sound](../guides/decoding/sound.md#write-a-backend) describes `sound_factory`. Both can be left out.

### Information

| Function | Result |
|---|---|
| `width()`, `height()` | Size of the picture |
| `total_frames()` | Number of frames |
| `current_frame()` | Number of the current frame, from 1 |
| `last_decoded_frame()` | Number of the last decoded frame, or 0 |
| `frame_rate()`, `frame_rate_div()` | Frame rate as a fraction |
| `is_bink2()`, `has_alpha()`, `has_hdr()` | Kind of file. `has_alpha()` needs the flag `Alpha` |
| `is_keyframe(frame)` | Whether this frame is a key frame |
| `tracks()` | A list of `TrackInfo`: `index`, `track_id`, `frequency`, `channels`, `audio_flags`, `max_size` and others |
| `slices()` | `slice_count`, and the lower edge of each slice in `slices` |
| `colorspace()` | 16 numbers for the [conversion to RGB](../specifications/container.md#color) |
| `header()` | The [header](../specifications/container.md#header) as numbers |
| `open_flags()`, `bink_type_flags()` | The flags in use, and those of the file |
| `frame_offsets()`, `tables_end()`, `total_file_size()` | Positions in the file |
| `last_error()`, `read_error()` | The last message, and whether reading failed |

### Decode

| Function | Purpose |
|---|---|
| `do_frame()` | Decodes sound and picture of the current frame |
| `next_frame()` | Goes to the next frame, and from the last one to the first |
| `do_frame_async_multi(workers)` | Starts to decode on [worker threads](../guides/decoding/threads.md) |
| `do_frame_async(a, b)` | The same with one or two workers |
| `do_frame_async_wait(microseconds)` | `Expected<bool>`: whether the frame is ready |
| `do_frame_plane(flags)` | The same as `do_frame()`. The argument has no effect |

### Get pictures

| Function | Purpose |
|---|---|
| `copy_to_buffer(target, pitch, rows, x, y, format, copy_flags)` | Converts the frame to a [pixel format](surface-formats.md). `Expected<bool>`: **`false` means written**, `true` means skipped |
| `copy_to_buffer_rect(target, pitch, rows, x, y, src_x, src_y, src_w, src_h, format, copy_flags)` | The same for a part of the frame |
| `active_frame_planes()` | The planes of the last decoded frame |
| `frame_buffers()` | All sets of planes, with their size in memory |
| `get_rects()` | The changed area. This is always the whole picture |

### Your own buffers

| Function | Purpose |
|---|---|
| `get_frame_buffers_info()` | The number and size of the planes that the decoder needs |
| `allocate_frame_buffers(alignment)` | Allocates them. `open` does this unless the flag `NoFrameBuffers` is set |
| `register_frame_buffers(buffers)` | Uses yours. Fill in `buffer` and `pitch` of each plane first |
| `get_gpu_data_buffers_info()` | The same for [GPU buffers](../guides/decoding/gpu.md) |
| `register_gpu_data_buffers(buffers)` | Uses these GPU buffers from now on. They must stay valid |

### Seek and play

| Function | Purpose |
|---|---|
| `goto_frame(frame, flags)` | Goes to a frame. Call `do_frame` afterwards. See [Seek](../guides/decoding/playback.md#seek) |
| `get_key_frame(frame, which)` | The key frame at or before a frame (`Previous`), at or after it (`Next`), or the nearest (`Closest`) |
| `wait()` | `true` while it is too early for the frame |
| `should_skip()` | `true` when the frame is too late to draw |
| `pause(on)` | Stops and starts the clock and the sound |
| `set_will_loop(on)` | Prepares for a jump to the first frame |
| `set_video_on_off(on)`, `set_sound_on_off(on)` | Leaves out the picture or the sound in `do_frame` |
| `control_background_io(what)` | Suspends and resumes reading, for programs that need the disk for something else |

### Sound

| Function | Purpose |
|---|---|
| `open_track(index)` | `Expected<unique_ptr<AudioTrackStream>>` to read the samples of a track |
| `sound_backend(slot)` | The backend of the first, second, … track that plays, or `nullptr` |
| `set_volume(track_id, volume)` | 0 to 65536, with 32768 as the normal level |
| `set_pan(track_id, position)` | 0 is left, 32768 the middle, 65536 right |
| `set_speaker_volumes(track_id, volumes)` | Passes the numbers to the backend. The built-in one only stores them |

`AudioTrackStream` has `decode_current_frame(target)`, `buffer_size()`, `frequency()`, `channels()`,
`bits()` and `track_id()`. It must not outlive its decoder.

### Subtitles

| Function | Purpose |
|---|---|
| `load_subtitles_from_file(path)`, `load_subtitles_from_memory(data)` | Reads SRT text |
| `current_subtitle(&index)` | The text for the current frame. Call it until it is empty, see [Subtitles](../guides/decoding/playback.md#subtitles) |
| `subtitle_by_index(n)` | The *n*th text, from 0 |
| `subtitles()` | The whole `SubtitleTrack`, for example for `count()` |

### Statistics

| Function | Result |
|---|---|
| `get_summary()` | `Summary`: times, data rates and memory since the file was opened |
| `get_realtime(frames)` | `Realtime`: the same for the last frames |
| `platform_info(kind)` | Number of processors for `NumLogicalCPUs`. Static |

Some members of both are always 0, among them `sound_skips`.

## Other classes

| Class | Purpose |
|---|---|
| `AsyncPool` | The [worker threads](../guides/decoding/threads.md): `instance()`, `start_thread(n)`, `request_stop_thread(n)`, `wait_stop_thread(n)`, `stop_all()`, `is_running(n)` |
| `Blitter` | Converts planes to a pixel format, without a decoder |
| `SubtitleTrack` | Reads SRT text, without a decoder |
| `AudioDecoder` | Decodes Bink Audio packets, without a decoder |
| `ISoundBackend` | Interface for [your own sound output](../guides/decoding/sound.md#write-a-backend) |
| `SoftwareSoundBackend` | The built-in backend. `pull_pcm(samples, with_volume)` takes samples out |
| `OwnedGPUDataBuffers` | Allocates [GPU buffers](../specifications/gpu-buffers.md) |

## Settings for the whole program

Call these before you open a file.

| Function | Purpose |
|---|---|
| `set_os_file_callbacks(callbacks)` | Your own functions to open, read, seek and close files. All four are needed |
| `set_memory_callbacks(allocate, free)` | Your own memory functions. Used for GPU buffers. Pictures and other memory come from the standard library |
