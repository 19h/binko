#pragma once

// Authoritative C17/C++23 ABI facade mirroring RAD Game Tools' bink.h.
// Define BINK2_ENABLE_COMPAT_ALIASES before including if drop-in `Bink*` macro aliases are desired.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Bink2Handle*       Bink2HBINK;
typedef struct Bink2TrackHandle*  Bink2HBINKTRACK;

typedef struct Bink2OpenOptions {
    uint64_t        file_offset;
    uint64_t        io_buffer_size;
    uint32_t        simulate_rate;
    uint32_t        frame_rate;
    uint32_t        frame_rate_div;
    const uint32_t* track_ids;
    uint32_t        num_track_ids;
    uint32_t        open_flags;
} Bink2OpenOptions;

typedef struct Bink2Summary {
    uint32_t width;
    uint32_t height;
    uint32_t total_time_ms;
    uint32_t file_frame_rate;
    uint32_t file_frame_rate_div;
    uint32_t frame_rate;
    uint32_t frame_rate_div;
    uint32_t total_open_time_ms;
    uint32_t total_frames;
    uint32_t total_played_frames;
    uint32_t skipped_frames;
    uint32_t skipped_blits;
    uint32_t sound_skips;
    uint32_t total_blit_time_ms;
    uint32_t total_read_time_ms;
    uint32_t total_video_decomp_ms;
    uint32_t total_audio_decomp_ms;
    uint32_t average_frame_size;
    uint32_t average_data_rate;
    uint32_t highest_1sec_rate;
    uint32_t highest_1sec_frame;
    uint32_t total_io_memory;
    uint32_t highest_io_used;
    uint32_t highest_mem_amount;
} Bink2Summary;

typedef struct Bink2Realtime {
    uint32_t frame_num;
    uint32_t frame_rate;
    uint32_t frame_rate_div;
    uint32_t frames;
    uint32_t frames_time_ms;
    uint32_t frames_data_rate;
    uint32_t bytes_read;
    uint32_t video_decomp_time_ms;
    uint32_t audio_decomp_time_ms;
    uint32_t read_time_ms;
    uint32_t blit_time_ms;
    uint32_t read_buffer_size;
    uint32_t read_buffer_used;
} Bink2Realtime;

typedef struct Bink2SubtitleCue {
    uint32_t    start_ms;
    uint32_t    end_ms;
    const char* text;
} Bink2SubtitleCue;

// ---- Lifecycle ----
Bink2HBINK bink2_open(const char* path, uint32_t open_flags);
Bink2HBINK bink2_open_with_options(const char* path, const Bink2OpenOptions* options);
Bink2HBINK bink2_open_from_memory(const void* data, size_t size, const Bink2OpenOptions* options);
void       bink2_close(Bink2HBINK h);
const char* bink2_get_error(void);

// ---- Properties ----
uint32_t bink2_get_width(Bink2HBINK h);
uint32_t bink2_get_height(Bink2HBINK h);
uint32_t bink2_get_total_frames(Bink2HBINK h);
uint32_t bink2_get_current_frame(Bink2HBINK h);
uint32_t bink2_get_frame_rate(Bink2HBINK h);
uint32_t bink2_get_frame_rate_div(Bink2HBINK h);
int32_t  bink2_is_bink2(Bink2HBINK h);
int32_t  bink2_has_alpha(Bink2HBINK h);
int32_t  bink2_has_hdr(Bink2HBINK h);

// ---- Decode & Playback ----
int32_t  bink2_do_frame(Bink2HBINK h);
int32_t  bink2_do_frame_plane(Bink2HBINK h, uint32_t plane_flags);
int32_t  bink2_do_frame_async(Bink2HBINK h, uint32_t y_thread, uint32_t c_thread);
int32_t  bink2_do_frame_async_multi(Bink2HBINK h, const uint32_t* threads, uint32_t num_threads);
int32_t  bink2_do_frame_async_wait(Bink2HBINK h, int32_t timeout_us);
void     bink2_next_frame(Bink2HBINK h);
int32_t  bink2_wait(Bink2HBINK h);
int32_t  bink2_should_skip(Bink2HBINK h);
int32_t  bink2_pause(Bink2HBINK h, int32_t pause);
int32_t  bink2_goto(Bink2HBINK h, uint32_t frame, uint32_t flags);
uint32_t bink2_get_key_frame(Bink2HBINK h, uint32_t frame, uint32_t flags);

// ---- Blitting ----
int32_t  bink2_copy_to_buffer(Bink2HBINK h, void* dst, int32_t dst_pitch, uint32_t dst_height,
                              uint32_t dst_x, uint32_t dst_y, uint32_t surface_and_copy_flags);
int32_t  bink2_copy_to_buffer_rect(Bink2HBINK h, void* dst, int32_t dst_pitch, uint32_t dst_height,
                                   uint32_t dst_x, uint32_t dst_y,
                                   uint32_t src_x, uint32_t src_y, uint32_t src_w, uint32_t src_h,
                                   uint32_t surface_and_copy_flags);

// ---- Audio & Control ----
int32_t  bink2_set_video_on_off(Bink2HBINK h, int32_t on);
int32_t  bink2_set_sound_on_off(Bink2HBINK h, int32_t on);
void     bink2_set_volume(Bink2HBINK h, uint32_t track_id, int32_t volume);
void     bink2_set_pan(Bink2HBINK h, uint32_t track_id, int32_t pan);
void     bink2_set_will_loop(Bink2HBINK h, int32_t will_loop);
int32_t  bink2_control_background_io(Bink2HBINK h, uint32_t control);

Bink2HBINKTRACK bink2_open_track(Bink2HBINK h, uint32_t track_index);
void            bink2_close_track(Bink2HBINKTRACK t);
uint32_t        bink2_get_track_data(Bink2HBINKTRACK t, void* dst, size_t dst_bytes);
uint32_t        bink2_get_track_max_size(Bink2HBINKTRACK t);

// ---- Async Worker Pool ----
int32_t  bink2_start_async_thread(uint32_t thread_num);
int32_t  bink2_request_stop_async_thread(uint32_t thread_num);
int32_t  bink2_wait_stop_async_thread(uint32_t thread_num);

// ---- Subtitles ----
int32_t  bink2_load_subtitles_file(Bink2HBINK h, const char* path);
int32_t  bink2_load_subtitles_memory(Bink2HBINK h, const void* data, size_t size);
int32_t  bink2_current_subtitle(Bink2HBINK h, int32_t* overlap_index, Bink2SubtitleCue* out_cue);
int32_t  bink2_get_subtitle_by_index(Bink2HBINK h, uint32_t idx, Bink2SubtitleCue* out_cue);

// ---- Telemetry & Platform ----
void        bink2_get_summary(Bink2HBINK h, Bink2Summary* out_summary);
void        bink2_get_realtime(Bink2HBINK h, Bink2Realtime* out_rt, uint32_t run_length);
uint32_t    bink2_get_platform_info(uint32_t kind);
const void* bink2_logo_address(void);
void        bink2_set_memory(void* (*alloc_fn)(uint64_t), void (*free_fn)(void*));

#ifdef __cplusplus
} // extern "C"
#endif
