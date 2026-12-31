[← Decoding](README.md) · [Sound](sound.md) · [Threads](threads.md)

# Playback

This page shows how to play a file at the right speed, and how to seek, loop, pause and show
subtitles.

## Keep the time

The decoder measures time but starts no thread and no timer. Your loop asks it whether the next
frame is due:

```cpp
#include <chrono>
#include <thread>

for (uint32_t i = 0; i < movie.total_frames(); ++i) {
    if (!movie.do_frame()) {
        break;
    }
    while (movie.wait()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!movie.should_skip()) {
        // draw the frame
    }
    movie.next_frame();
}
```

| Function | Meaning |
|---|---|
| `wait()` | `true` while it is too early for the decoded frame |
| `should_skip()` | `true` when playback is so late that you should not draw this frame |

In a game loop, do not sleep. Call `wait()` once per game frame, and decode the next Bink frame
only when it returns `false`.

`should_skip` works only while a sound track plays. It asks for at most four skipped frames in a
row, and never for the last three frames of the file. Without sound, a clip that is more than four
frames late starts its clock again instead of catching up.

## Seek

```cpp
if (movie.goto_frame(600)) {
    (void)movie.do_frame();
}
```

`goto_frame` prepares the frame but does not decode it. Call `do_frame` afterwards.

To reach a frame, the decoder must start at the key frame before it and decode everything in
between. It also begins at least one second earlier, so that the sound is right. This takes long in
files with [few key frames](../encoding/quality-and-size.md#key-frames). For a fast preview, jump
to the key frame itself:

```cpp
using bink2::GotoFlags;

(void)movie.goto_frame(movie.get_key_frame(600), GotoFlags::Quick | GotoFlags::QuickSound);
(void)movie.do_frame();
```

| Flag | Effect |
|---|---|
| None | The right picture and the right sound |
| `QuickSound` | The right picture. The sound can have a short fault |
| `Quick` | Does not look for the key frame. Use it only when the target is one |

## Loop

After the last frame, `next_frame` goes to frame 1. To loop, do not stop there. `set_will_loop(true)`
lets the reader load the start of the file early.

## Pause

```cpp
movie.pause(true);
movie.pause(false);
```

While paused, `wait` returns `false` at once, so stop calling `do_frame` yourself. After a pause,
the clock starts again at the current frame.

## Another speed

```cpp
bink2::OpenOptions options;
options.open_flags = bink2::OpenFlags::FrameRate;
options.force_rate = 60;
options.force_rate_div = 1;
```

This plays the file at 60 frames per second. The sound output is opened with a rate that fits, so
the pitch changes too.

## Subtitles

The decoder reads SRT files and finds the text for the current frame. Drawing it is up to you:

```cpp
if (movie.load_subtitles_from_file("movie.srt")) {
    // later, for each frame:
    int32_t index = 0;
    while (const auto cue = movie.current_subtitle(&index)) {
        // cue->text, cue->start_ms, cue->end_ms
    }
}
```

The loop is for cues that overlap. The file must be ASCII, ANSI or UTF-8 and smaller than 1 MiB.
UTF-16 is refused. `load_subtitles_from_memory` takes the same data from a buffer.
