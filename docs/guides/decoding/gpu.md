[← Decoding](README.md) · [GPU buffers](../../specifications/gpu-buffers.md)

# GPU decoding

Decoding a Bink 2 frame has two parts. The first reads the compressed bits, which only a CPU does
well. The second calculates the pixels, which suits a GPU. In this mode, the library does the first
part and fills buffers for the second.

**The library has no shaders.** You need your own for the transform, the motion and the smoothing
of edges. [GPU buffers](../../specifications/gpu-buffers.md) describes the data, and
[Bink 2 video](../../specifications/bink2-video.md) describes the calculations.

## Set up

```cpp
bink2::OpenOptions options;
options.open_flags = bink2::OpenFlags::Gpu;

auto opened = bink2::BinkDecoder::open("movie.bk2", options);
if (!opened) {
    return;
}
bink2::BinkDecoder& movie = **opened;

auto info = movie.get_gpu_data_buffers_info();
if (!info) {
    return;  // older than Bink 2.2
}

bink2::OwnedGPUDataBuffers owned{*info, {}};
if (!owned.allocate(movie.slices().slice_count)) {
    return;
}
if (!movie.register_gpu_data_buffers(&owned.buffers)) {
    return;
}
```

`OwnedGPUDataBuffers` puts all buffers into one block of memory. To write directly into memory that
the GPU can see, set the pointers of `GPUDataBuffers` yourself. The sizes are in the
[specification](../../specifications/gpu-buffers.md#sizes).

## Decode

```cpp
for (uint32_t i = 0; i < movie.total_frames(); ++i) {
    if (!movie.do_frame()) {
        break;
    }
    // upload owned.buffers and start the shaders
    movie.next_frame();
}
```

The buffers are overwritten by the next `do_frame`. For more than one frame in flight, register
another set before each frame. [Threads](threads.md) and sound work as usual.

## Rules

- The mode needs Bink 2.2 or newer. Otherwise `get_gpu_data_buffers_info` returns
  `GpuRequiresBink22`.
- A decoder has either buffers for the GPU or pictures in memory. `copy_to_buffer` and
  `active_frame_planes` do not work in this mode.
- Shaders must keep the last picture, because most blocks are copied from it.
- The C interface does not have this mode.
