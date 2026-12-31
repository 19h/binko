[← Decoding](README.md) · [Playback](playback.md)

# Sound

There are two ways to get sound from a file. Read a track yourself when you want its samples, for
example to convert a file. Use a sound backend when you play it.

All sound is 16-bit PCM. Stereo has the left sample first.

## Read a track

```cpp
auto opened_track = movie.open_track(0);
if (!opened_track) {
    return;
}
bink2::AudioTrackStream& track = **opened_track;
std::vector<uint8_t> pcm(track.buffer_size());

for (uint32_t i = 0; i < movie.total_frames(); ++i) {
    if (!movie.do_frame()) {
        break;
    }
    const uint32_t bytes = track.decode_current_frame(pcm);
    // pcm[0 .. bytes) holds the samples of this frame
    movie.next_frame();
}
```

`open_track` takes the position of the track, from 0 to `movie.tracks().size() - 1`, not its ID.
`tracks()` lists the ID, the rate and the channels of each one.

- Call `decode_current_frame` once for every frame, after `do_frame`.
- The first frames hold more sound than others, because the encoder puts it 0.75 seconds ahead of
  the picture. Many files have no sound data in their last frames.
- To get only the sound, call `movie.set_video_on_off(false)` first. Then `do_frame` skips the
  pictures.

## Play a track

By default, `do_frame` also decodes the first track and gives its samples to a sound backend. The
built-in one only stores them. Take them out in your loop or in the callback of your sound library:

```cpp
std::vector<int16_t> samples(4096);

if (auto* out = dynamic_cast<bink2::SoftwareSoundBackend*>(movie.sound_backend())) {
    while (const size_t count = out->pull_pcm(samples, true)) {
        // samples[0 .. count)
    }
}
```

With `true`, volume and position are applied. The buffer has a fixed size. When it is full, new
samples are lost, so empty it at least once per frame.

The built-in backend has no lock. If your sound callback runs on another thread, protect
`pull_pcm` and `do_frame` with a mutex, or write a backend.

Files with Bink Audio 1.0 have no automatic playback. Read their tracks as shown above. In
`tracks()`, these have `audio_flags` without the bit `audio_flags::kDCT`.

## Write a backend

Implement `bink2::ISoundBackend` and give `open` a function that creates it:

```cpp
auto opened = bink2::BinkDecoder::open(
    "movie.bk2", {}, [](uint32_t rate, uint32_t channels, uint32_t) {
        return std::make_unique<MyBackend>(rate, channels);
    });
```

The decoder calls `open` once, `submit_pcm` for each frame that has sound, and `pause`,
`set_volume` and the others when you call the functions of the same purpose. All calls come from
the thread that calls the decoder.

## Choose tracks

```cpp
const std::array<int32_t, 2> ids{0, 3};

bink2::OpenOptions options;
options.open_flags = bink2::OpenFlags::SoundTrack;
options.track_ids = ids;
```

This plays the tracks with the IDs 0 and 3. Each gets its own backend: `sound_backend(0)` and
`sound_backend(1)`. With the flag and no IDs, nothing plays, which saves time when you do not need
sound or use `open_track`.

## Volume and position

```cpp
movie.set_volume(0, 16384);  // half
movie.set_pan(0, 0);         // left
```

The first argument is the ID of the track. For the volume, 32768 is the normal level and 65536 is
double. For the position, 0 is left, 32768 is the middle and 65536 is right.
