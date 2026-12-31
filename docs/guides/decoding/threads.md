[← Decoding](README.md) · [Playback](playback.md)

# Threads

A Bink 2 picture is cut into horizontal slices that can be decoded at the same time. This page
shows how to do that. The result is the same as with one thread.

## Start the workers

The library has one pool of up to seven worker threads, numbered 0 to 6. It starts none by itself:

```cpp
#include <array>

bink2::AsyncPool& pool = bink2::AsyncPool::instance();
const std::array<uint32_t, 4> workers{0, 1, 2, 3};

for (const uint32_t worker : workers) {
    (void)pool.start_thread(worker);
}
```

## Decode on them

```cpp
for (uint32_t i = 0; i < movie.total_frames(); ++i) {
    if (!movie.do_frame_async_multi(workers)) {
        break;
    }

    // do something else here

    if (!movie.do_frame_async_wait(-1)) {
        break;
    }
    // use the frame
    movie.next_frame();
}
```

`do_frame_async_multi` reads the frame, decodes the sound on the calling thread and hands the
slices to the workers. `do_frame_async_wait` waits for them. Its argument is a time in
microseconds:

| Argument | Meaning |
|---|---|
| `-1` | Wait until the frame is ready |
| `0` | Only ask |
| More | Wait at most this long. The result is `false` when the frame is not ready |

Until it returns `true`, do not call `do_frame`, `next_frame` or `copy_to_buffer`, and do not read
the planes.

## Stop them

```cpp
movie.close();
pool.stop_all();
```

Close the decoder first, or wait for its last frame.

## How many

More threads than slices do nothing. `movie.slices().slice_count` tells the number, and the encoder
sets it with [`--slices`](../../reference/bink2-encode.md#number-of-slices). The default is 4, but
low pictures get fewer.

Bink 1 has no slices. The whole frame is decoded by the first worker in the list, so only your own
thread gets free.

Several decoders can share the pool. A worker finishes its jobs in the order in which they came.
