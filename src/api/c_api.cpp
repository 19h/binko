#include "bink2/c_api.h"
#include "bink2/core/async_pool.hpp"
#include "bink2/video/decoder.hpp"
#include "bink2/core/memory.hpp"

#include <cstring>
#include <memory>
#include <string>

struct Bink2Handle {
    std::unique_ptr<bink2::BinkDecoder> dec;
    std::string subtitle_scratch;
};

struct Bink2TrackHandle {
    std::unique_ptr<bink2::AudioTrackStream> stream;
};

namespace {

thread_local std::string g_last_c_error;

void set_c_err(std::string_view msg) {
    g_last_c_error.assign(msg.data(), msg.size());
}

bink2::OpenOptions to_cpp_options(const Bink2OpenOptions* opts, std::vector<int32_t>& track_buf) {
    bink2::OpenOptions o{};
    if (!opts) {
        return o;
    }

    o.file_offset = opts->file_offset;
    o.io_buffer_size = opts->io_buffer_size ? static_cast<int64_t>(opts->io_buffer_size) : -1;
    o.simulate_kbps = opts->simulate_rate ? static_cast<int32_t>(opts->simulate_rate) : -1;
    o.force_rate = opts->frame_rate ? static_cast<int32_t>(opts->frame_rate) : -1;
    o.force_rate_div = opts->frame_rate_div ? static_cast<int32_t>(opts->frame_rate_div) : -1;
    o.open_flags = static_cast<bink2::OpenFlags>(opts->open_flags);

    if (opts->track_ids && opts->num_track_ids > 0) {
        track_buf.resize(opts->num_track_ids);
        for (uint32_t i = 0; i < opts->num_track_ids; ++i) {
            track_buf[i] = static_cast<int32_t>(opts->track_ids[i]);
        }
        o.track_ids = track_buf;
    }

    return o;
}

}  // namespace

extern "C" {

Bink2HBINK bink2_open(const char* path, uint32_t open_flags) {
    Bink2OpenOptions opts{};
    opts.open_flags = open_flags;

    return bink2_open_with_options(path, &opts);
}

Bink2HBINK bink2_open_with_options(const char* path, const Bink2OpenOptions* options) {
    if (!path) {
        set_c_err("Null path.");
        return nullptr;
    }

    std::vector<int32_t> track_buf;
    auto r = bink2::BinkDecoder::open(path, to_cpp_options(options, track_buf));
    if (!r) {
        set_c_err(r.error().message);
        return nullptr;
    }

    auto* h = new Bink2Handle{std::move(*r), {}};
    g_last_c_error.clear();

    return h;
}

Bink2HBINK bink2_open_from_memory(const void* data, size_t size, const Bink2OpenOptions* options) {
    if (!data || size == 0) {
        set_c_err("Empty memory buffer.");
        return nullptr;
    }

    std::vector<int32_t> track_buf;
    auto r = bink2::BinkDecoder::open_from_memory(
        std::span<const uint8_t>(static_cast<const uint8_t*>(data), size),
        to_cpp_options(options, track_buf));
    if (!r) {
        set_c_err(r.error().message);
        return nullptr;
    }

    auto* h = new Bink2Handle{std::move(*r), {}};
    g_last_c_error.clear();

    return h;
}

void bink2_close(Bink2HBINK h) {
    delete h;
}

const char* bink2_get_error(void) {
    return g_last_c_error.c_str();
}

uint32_t bink2_get_width(Bink2HBINK h) {
    return h ? h->dec->width() : 0u;
}

uint32_t bink2_get_height(Bink2HBINK h) {
    return h ? h->dec->height() : 0u;
}

uint32_t bink2_get_total_frames(Bink2HBINK h) {
    return h ? h->dec->total_frames() : 0u;
}

uint32_t bink2_get_current_frame(Bink2HBINK h) {
    return h ? h->dec->current_frame() : 0u;
}

uint32_t bink2_get_frame_rate(Bink2HBINK h) {
    return h ? h->dec->frame_rate() : 0u;
}

uint32_t bink2_get_frame_rate_div(Bink2HBINK h) {
    return h ? h->dec->frame_rate_div() : 0u;
}

int32_t bink2_is_bink2(Bink2HBINK h) {
    return (h && h->dec->is_bink2()) ? 1 : 0;
}

int32_t bink2_has_alpha(Bink2HBINK h) {
    return (h && h->dec->has_alpha()) ? 1 : 0;
}

int32_t bink2_has_hdr(Bink2HBINK h) {
    return (h && h->dec->has_hdr()) ? 1 : 0;
}

int32_t bink2_do_frame(Bink2HBINK h) {
    if (!h) {
        return 0;
    }

    auto r = h->dec->do_frame();
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return 1;
}

int32_t bink2_do_frame_plane(Bink2HBINK h, uint32_t plane_flags) {
    if (!h) {
        return 0;
    }

    auto r = h->dec->do_frame_plane(plane_flags);
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return 1;
}

int32_t bink2_do_frame_async(Bink2HBINK h, uint32_t y_thread, uint32_t c_thread) {
    if (!h) {
        return 0;
    }

    auto r = h->dec->do_frame_async(y_thread, c_thread);
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return 1;
}

int32_t bink2_do_frame_async_multi(Bink2HBINK h, const uint32_t* threads, uint32_t num_threads) {
    if (!h) {
        return 0;
    }

    auto r = h->dec->do_frame_async_multi(std::span<const uint32_t>(threads, num_threads));
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return 1;
}

int32_t bink2_do_frame_async_wait(Bink2HBINK h, int32_t timeout_us) {
    if (!h) {
        return 0;
    }

    auto r = h->dec->do_frame_async_wait(timeout_us);
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return *r ? 1 : 0;
}

void bink2_next_frame(Bink2HBINK h) {
    if (h) {
        h->dec->next_frame();
    }
}

int32_t bink2_wait(Bink2HBINK h) {
    return (h && h->dec->wait()) ? 1 : 0;
}

int32_t bink2_should_skip(Bink2HBINK h) {
    return (h && h->dec->should_skip()) ? 1 : 0;
}

int32_t bink2_pause(Bink2HBINK h, int32_t p) {
    return h ? (h->dec->pause(p != 0) ? 1 : 0) : 0;
}

int32_t bink2_goto(Bink2HBINK h, uint32_t frame, uint32_t flags) {
    if (!h) {
        return 0;
    }

    auto r = h->dec->goto_frame(frame, static_cast<bink2::GotoFlags>(flags));
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return 1;
}

uint32_t bink2_get_key_frame(Bink2HBINK h, uint32_t frame, uint32_t flags) {
    return h ? h->dec->get_key_frame(frame, static_cast<bink2::KeyFrameFlags>(flags)) : 0u;
}

int32_t bink2_copy_to_buffer(
    Bink2HBINK h,
    void* dst,
    int32_t dst_pitch,
    uint32_t dst_height,
    uint32_t dst_x,
    uint32_t dst_y,
    uint32_t surface_and_copy_flags) {
    if (!h) {
        return 1;
    }

    const auto fmt = static_cast<bink2::SurfaceFormat>(surface_and_copy_flags & 0xFu);
    auto r = h->dec->copy_to_buffer(
        static_cast<uint8_t*>(dst),
        dst_pitch,
        dst_height,
        dst_x,
        dst_y,
        fmt,
        surface_and_copy_flags & ~0xFu);
    if (!r) {
        set_c_err(r.error().message);
        return 1;
    }

    return *r ? 1 : 0;
}

int32_t bink2_copy_to_buffer_rect(
    Bink2HBINK h,
    void* dst,
    int32_t dst_pitch,
    uint32_t dst_height,
    uint32_t dst_x,
    uint32_t dst_y,
    uint32_t src_x,
    uint32_t src_y,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t surface_and_copy_flags) {
    if (!h) {
        return 1;
    }

    const auto fmt = static_cast<bink2::SurfaceFormat>(surface_and_copy_flags & 0xFu);
    auto r = h->dec->copy_to_buffer_rect(
        static_cast<uint8_t*>(dst),
        dst_pitch,
        dst_height,
        dst_x,
        dst_y,
        src_x,
        src_y,
        src_w,
        src_h,
        fmt,
        surface_and_copy_flags & ~0xFu);
    if (!r) {
        set_c_err(r.error().message);
        return 1;
    }

    return *r ? 1 : 0;
}

int32_t bink2_set_video_on_off(Bink2HBINK h, int32_t on) {
    return h ? (h->dec->set_video_on_off(on != 0) ? 1 : 0) : 0;
}

int32_t bink2_set_sound_on_off(Bink2HBINK h, int32_t on) {
    return h ? (h->dec->set_sound_on_off(on != 0) ? 1 : 0) : 0;
}

void bink2_set_volume(Bink2HBINK h, uint32_t tid, int32_t v) {
    if (h) {
        h->dec->set_volume(tid, v);
    }
}

void bink2_set_pan(Bink2HBINK h, uint32_t tid, int32_t p) {
    if (h) {
        h->dec->set_pan(tid, p);
    }
}

void bink2_set_will_loop(Bink2HBINK h, int32_t w) {
    if (h) {
        h->dec->set_will_loop(w != 0);
    }
}

int32_t bink2_control_background_io(Bink2HBINK h, uint32_t c) {
    return h ? h->dec->control_background_io(static_cast<bink2::BGIOControl>(c)) : 0;
}

Bink2HBINKTRACK bink2_open_track(Bink2HBINK h, uint32_t track_index) {
    if (!h) {
        return nullptr;
    }

    auto r = h->dec->open_track(track_index);
    if (!r) {
        set_c_err(r.error().message);
        return nullptr;
    }

    return new Bink2TrackHandle{std::move(*r)};
}

void bink2_close_track(Bink2HBINKTRACK t) {
    delete t;
}

uint32_t bink2_get_track_data(Bink2HBINKTRACK t, void* dst, size_t dst_bytes) {
    if (!t || !dst) {
        return 0;
    }

    return t->stream->decode_current_frame(
        std::span<uint8_t>(static_cast<uint8_t*>(dst), dst_bytes));
}

uint32_t bink2_get_track_max_size(Bink2HBINKTRACK t) {
    return t ? t->stream->max_size() : 0u;
}

int32_t bink2_start_async_thread(uint32_t thread_num) {
    auto r = bink2::AsyncPool::instance().start_thread(thread_num);
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return 1;
}

int32_t bink2_request_stop_async_thread(uint32_t thread_num) {
    auto r = bink2::AsyncPool::instance().request_stop_thread(thread_num);
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return 1;
}

int32_t bink2_wait_stop_async_thread(uint32_t thread_num) {
    auto r = bink2::AsyncPool::instance().wait_stop_thread(thread_num);
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return 1;
}

int32_t bink2_load_subtitles_file(Bink2HBINK h, const char* path) {
    if (!h || !path) {
        return 0;
    }

    auto r = h->dec->load_subtitles_from_file(path);
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return 1;
}

int32_t bink2_load_subtitles_memory(Bink2HBINK h, const void* data, size_t size) {
    if (!h || !data) {
        return 0;
    }

    auto r = h->dec->load_subtitles_from_memory(
        std::span<const uint8_t>(static_cast<const uint8_t*>(data), size));
    if (!r) {
        set_c_err(r.error().message);
        return 0;
    }

    return 1;
}

int32_t bink2_current_subtitle(Bink2HBINK h, int32_t* overlap_index, Bink2SubtitleCue* out_cue) {
    if (!h || !out_cue) {
        return 0;
    }

    auto cue = h->dec->current_subtitle(overlap_index);
    if (!cue) {
        return 0;
    }

    h->subtitle_scratch.assign(cue->text);
    out_cue->start_ms = cue->start_ms;
    out_cue->end_ms = cue->end_ms;
    out_cue->text = h->subtitle_scratch.c_str();

    return 1;
}

int32_t bink2_get_subtitle_by_index(Bink2HBINK h, uint32_t idx, Bink2SubtitleCue* out_cue) {
    if (!h || !out_cue) {
        return 0;
    }

    auto cue = h->dec->subtitle_by_index(idx);
    if (!cue) {
        return 0;
    }

    h->subtitle_scratch.assign(cue->text);
    out_cue->start_ms = cue->start_ms;
    out_cue->end_ms = cue->end_ms;
    out_cue->text = h->subtitle_scratch.c_str();

    return 1;
}

void bink2_get_summary(Bink2HBINK h, Bink2Summary* out) {
    if (!h || !out) {
        return;
    }

    const auto s = h->dec->get_summary();

    out->width = s.width;
    out->height = s.height;
    out->total_time_ms = s.total_time_ms;
    out->file_frame_rate = s.file_frame_rate;
    out->file_frame_rate_div = s.file_frame_rate_div;
    out->frame_rate = s.frame_rate;
    out->frame_rate_div = s.frame_rate_div;
    out->total_open_time_ms = s.total_open_time_ms;
    out->total_frames = s.total_frames;
    out->total_played_frames = s.total_played_frames;
    out->skipped_frames = s.skipped_frames;
    out->skipped_blits = s.skipped_blits;
    out->sound_skips = s.sound_skips;
    out->total_blit_time_ms = s.total_blit_time_ms;
    out->total_read_time_ms = s.total_read_time_ms;
    out->total_video_decomp_ms = s.total_video_decomp_time_ms;
    out->total_audio_decomp_ms = s.total_audio_decomp_time_ms;
    out->average_frame_size = s.average_frame_size;
    out->average_data_rate = s.average_data_rate;
    out->highest_1sec_rate = static_cast<uint32_t>(s.highest_1sec_rate);
    out->highest_1sec_frame = s.highest_1sec_frame;
    out->total_io_memory = static_cast<uint32_t>(s.total_io_memory);
    out->highest_io_used = static_cast<uint32_t>(s.highest_io_used);
    out->highest_mem_amount = static_cast<uint32_t>(s.highest_mem_amount);
}

void bink2_get_realtime(Bink2HBINK h, Bink2Realtime* out, uint32_t run_length) {
    if (!h || !out) {
        return;
    }

    const auto rt = h->dec->get_realtime(run_length);

    out->frame_num = rt.frame_num;
    out->frame_rate = rt.frame_rate;
    out->frame_rate_div = rt.frame_rate_div;
    out->frames = rt.frames;
    out->frames_time_ms = rt.frames_time_ms;
    out->frames_data_rate = static_cast<uint32_t>(rt.frames_data_rate);
    out->bytes_read = 0;
    out->video_decomp_time_ms = rt.frames_video_decomp_time_ms;
    out->audio_decomp_time_ms = rt.frames_audio_decomp_time_ms;
    out->read_time_ms = rt.frames_read_time_ms;
    out->blit_time_ms = rt.frames_blit_time_ms;
    out->read_buffer_size = static_cast<uint32_t>(rt.read_buffer_size);
    out->read_buffer_used = static_cast<uint32_t>(rt.read_buffer_used);
}

uint32_t bink2_get_platform_info(uint32_t kind) {
    return bink2::BinkDecoder::platform_info(static_cast<bink2::PlatformInfoKind>(kind));
}

const void* bink2_logo_address(void) {
    return bink2::BinkDecoder::logo_address().data();
}

void bink2_set_memory(void* (*alloc_fn)(uint64_t), void (*free_fn)(void*)) {
    bink2::set_memory_callbacks(alloc_fn, free_fn);
}

}  // extern "C"
