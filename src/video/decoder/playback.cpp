#include "bink2/video/decoder.hpp"
#include "bink2/core/cpu_features.hpp"
#include "video/decoder/detail.hpp"

#include <algorithm>

namespace bink2 {

namespace {

constexpr std::array<uint8_t, 16> kBinkLogoStub =
    {'B', 'I', 'N', 'K', '2', 'D', 'E', 'C', ' ', 'C', '+', '+', '2', '3', 0, 0};

}  // namespace

using decoder_detail::flag_u32;

// ============================================================================
// Keyframes & Seeking (`BinkGetKeyFrame`, `BinkGoto`)
// ============================================================================

uint32_t BinkDecoder::get_key_frame(uint32_t frame, KeyFrameFlags flags) const noexcept {
    frame = std::clamp(frame, 1u, header_.frames);
    if (all_keyframes_) {
        return frame;
    }

    auto find_prev = [&](uint32_t f) noexcept -> uint32_t {
        for (uint32_t i = f; i >= 1; --i) {
            if (is_keyframe(i)) {
                return i;
            }
        }
        return 1u;
    };
    auto find_next = [&](uint32_t f) noexcept -> uint32_t {
        for (uint32_t i = f; i <= header_.frames; ++i) {
            if (is_keyframe(i)) {
                return i;
            }
        }
        return 0u;
    };

    const uint32_t mode = static_cast<uint32_t>(flags) & 3u;
    if (mode == 0) {
        return find_prev(frame);
    }
    if (mode == 1) {
        const uint32_t nxt = find_next(frame);

        return (nxt != 0) ? nxt : find_prev(frame);
    }
    if (mode == 2) {
        const uint32_t prv = find_prev(frame);
        const uint32_t nxt = find_next(frame);
        if (nxt == 0) {
            return prv;
        }

        return ((nxt - frame) < (frame - prv)) ? nxt : prv;
    }

    return find_prev(frame);
}

Expected<void> BinkDecoder::goto_frame(uint32_t frame, GotoFlags flags) {
    if (active_async_batch_) {
        (void)active_async_batch_->wait(-1);
        active_async_batch_.reset();
    }
    frame = std::clamp(frame, 1u, header_.frames);
    const uint32_t raw_flags = static_cast<uint32_t>(flags);

    if ((raw_flags & 3u) == 3u) {
        seek_to_frame_internal(frame);

        return {};
    }

    const uint32_t fps_ceil = std::max<uint32_t>(
        1u,
        (file_frame_rate_ + file_frame_rate_div_ - 1u) / file_frame_rate_div_);
    const uint32_t preroll =
        ((raw_flags & 2u) != 0) ? frame : (frame > fps_ceil ? (frame - fps_ceil) : 1u);
    const uint32_t key =
        ((raw_flags & 1u) != 0) ? frame : get_key_frame(frame, KeyFrameFlags::Previous);

    const uint32_t start = std::min(key, preroll);
    const bool saved_video = video_on_;
    const bool saved_sound = sound_on_;

    if (start < key) {
        video_on_ = false;
    }
    (void)set_sound_on_off(false);

    seek_to_frame_internal(start);

    while (frame_num_ < frame) {
        if (frame_num_ == key) {
            video_on_ = saved_video;
        }
        auto r = do_frame();
        if (!r) {
            video_on_ = saved_video;
            (void)set_sound_on_off(saved_sound);
            return r;
        }

        next_frame();
    }

    video_on_ = saved_video;
    start_sync_time_ms_ = 0;
    (void)set_sound_on_off(saved_sound);

    return {};
}

// ============================================================================
// Timing, Skipping, Playback Controls
// ============================================================================

int32_t BinkDecoder::compute_lateness_ms() const noexcept {
    if (start_sync_time_ms_ == 0 || frame_rate_ == 0) {
        return 0;
    }

    const uint32_t delta_frames = played_frames_ - start_sync_frame_;
    const uint32_t base_ms =
        static_cast<uint32_t>((1000ULL * frame_rate_div_ * delta_frames) / frame_rate_);
    const uint32_t target_ms =
        static_cast<uint32_t>((static_cast<uint64_t>(video_scale_) * base_ms) >> 16);

    return static_cast<int32_t>(timer_read_ms() - target_ms - start_sync_time_ms_);
}

bool BinkDecoder::wait() {
    if (paused_ || read_error_ || start_sync_time_ms_ == 0) {
        return false;
    }

    const int32_t late = compute_lateness_ms();
    if (late < 0) {
        if ((open_flags_ & flag_u32(OpenFlags::NoThreadedIO)) != 0 && io_) {
            (void)io_->idle();
        }

        return true;
    }
    if (active_tracks_.empty() && late > static_cast<int32_t>(2u * two_frames_time_ms_)) {
        start_sync_time_ms_ = 0;
    }

    return false;
}

bool BinkDecoder::should_skip() noexcept {
    if (frame_num_ + 2u >= header_.frames) {
        return false;
    }
    if (paused_ || read_error_ || active_tracks_.empty() || start_sync_time_ms_ == 0) {
        return false;
    }

    const int32_t late = compute_lateness_ms();
    if (late <= static_cast<int32_t>(two_frames_time_ms_)) {
        skipped_in_a_row_ = 0;
        return false;
    }
    if (late > 725) {
        very_delayed_ = true;
    }
    if (skipped_in_a_row_ < 4) {
        ++skipped_in_a_row_;
        ++skipped_blits_;

        return true;
    }
    skipped_in_a_row_ = 0;

    return false;
}

bool BinkDecoder::pause(bool paused) noexcept {
    paused_ = paused;

    for (auto& at : active_tracks_) {
        if (at.backend) {
            (void)at.backend->pause(paused);
        }
    }

    if (!paused_) {
        start_sync_time_ms_ = 0;
    }

    return paused_;
}

bool BinkDecoder::set_video_on_off(bool on) noexcept {
    video_on_ = on;

    return video_on_;
}

bool BinkDecoder::set_sound_on_off(bool on) noexcept {
    sound_on_ = on;

    for (auto& at : active_tracks_) {
        if (at.backend) {
            (void)at.backend->set_on_off(on);
        }
    }

    return sound_on_;
}

void BinkDecoder::set_volume(uint32_t track_id, int32_t volume) noexcept {
    for (auto& at : active_tracks_) {
        if (at.info.track_id == track_id && at.backend) {
            at.backend->set_volume(volume);
        }
    }
}

void BinkDecoder::set_pan(uint32_t track_id, int32_t pan) noexcept {
    for (auto& at : active_tracks_) {
        if (at.info.track_id == track_id && at.backend) {
            at.backend->set_pan(pan);
        }
    }
}

void BinkDecoder::set_speaker_volumes(
    uint32_t track_id,
    std::span<const uint32_t> volumes) noexcept {
    for (auto& at : active_tracks_) {
        if (at.info.track_id == track_id && at.backend) {
            at.backend->set_speaker_volumes(volumes);
        }
    }
}

void BinkDecoder::set_will_loop(bool will_loop) noexcept {
    if (will_loop) {
        open_flags_ |= flag_u32(OpenFlags::WillLoop);
    } else {
        open_flags_ &= ~flag_u32(OpenFlags::WillLoop);
    }

    if (auto* fio = dynamic_cast<FileIO*>(io_.get())) {
        if (!frame_offsets_.empty()) {
            fio->set_will_loop(will_loop, frame_offsets_[0] & ~3ULL);
        }
    }
}

int32_t BinkDecoder::control_background_io(BGIOControl control) noexcept {
    return io_ ? io_->bg_control(control) : 0;
}

// ============================================================================
// Blitting & Dirty Rects
// ============================================================================

Expected<bool> BinkDecoder::copy_to_buffer(
    uint8_t* dst,
    int32_t dst_pitch,
    uint32_t dst_height,
    uint32_t dst_x,
    uint32_t dst_y,
    SurfaceFormat format,
    uint32_t copy_flags) {
    return copy_to_buffer_rect(
        dst,
        dst_pitch,
        dst_height,
        dst_x,
        dst_y,
        0,
        0,
        width_,
        height_,
        format,
        copy_flags);
}

Expected<bool> BinkDecoder::copy_to_buffer_rect(
    uint8_t* dst,
    int32_t dst_pitch,
    uint32_t dst_height,
    uint32_t dst_x,
    uint32_t dst_y,
    uint32_t src_x,
    uint32_t src_y,
    uint32_t src_w,
    uint32_t src_h,
    SurfaceFormat format,
    uint32_t copy_flags) {
    if (has_hdr()) {
        return true;
    }
    if (!cpu_buffers_registered_ || dst == nullptr) {
        return std::unexpected(
            Error{ErrorCode::InvalidState, "No CPU frame buffers available for blitting."});
    }

    uint32_t bflags = 0;
    if ((open_flags_ & flag_u32(OpenFlags::Grayscale)) != 0
        || (copy_flags & static_cast<uint32_t>(CopyFlags::Grayscale)) != 0) {
        bflags |= blit_flags::kGrayscale;
    }
    if ((copy_flags & static_cast<uint32_t>(CopyFlags::SwapCrCb)) != 0) {
        bflags |= blit_flags::kSwapCrCb;
    }

    if (!blitter_.is_initialized() || cached_blit_fmt_ != format || cached_blit_flags_ != bflags) {
        auto r = blitter_.init(format, bflags, colorspace_);
        if (!r) {
            return std::unexpected(r.error());
        }
        cached_blit_fmt_ = format;
        cached_blit_flags_ = bflags;
    }

    const uint32_t t0 = timer_read_ms();
    const uint32_t abs_pitch = static_cast<uint32_t>(dst_pitch < 0 ? -dst_pitch : dst_pitch);
    const uint32_t dst_w =
        blitter_.bytes_per_pixel() ? (abs_pitch / blitter_.bytes_per_pixel()) : width_;

    blitter_.blit_rect(
        active_frame_planes(),
        width_,
        height_,
        src_x,
        src_y,
        src_w,
        src_h,
        dst,
        dst_pitch,
        std::max(dst_w, dst_x + src_w),
        dst_height,
        dst_x,
        dst_y);
    total_blit_ms_ += timer_read_ms() - t0;

    return false;
}

std::span<const Rect> BinkDecoder::get_rects() const noexcept {
    return std::span<const Rect>(dirty_rects_.data(), num_dirty_rects_);
}

// ============================================================================
// Audio Track Direct Access, Subtitles, Telemetry
// ============================================================================

Expected<std::unique_ptr<AudioTrackStream>> BinkDecoder::open_track(uint32_t track_index) const {
    if (track_index >= tracks_.size() || !tracks_[track_index].valid) {
        return std::unexpected(Error{ErrorCode::OutOfRange, "Invalid audio track index."});
    }

    auto stream = std::unique_ptr<AudioTrackStream>(new AudioTrackStream());
    stream->owner_ = this;
    stream->info_ = tracks_[track_index];
    auto r = stream->decoder_.open(
        stream->info_.frequency,
        stream->info_.channels,
        stream->info_.audio_flags);
    if (!r) {
        return std::unexpected(r.error());
    }

    return stream;
}

ISoundBackend* BinkDecoder::sound_backend(uint32_t playing_slot) noexcept {
    return (playing_slot < active_tracks_.size()) ? active_tracks_[playing_slot].backend.get()
                                                  : nullptr;
}

const ISoundBackend* BinkDecoder::sound_backend(uint32_t playing_slot) const noexcept {
    return (playing_slot < active_tracks_.size()) ? active_tracks_[playing_slot].backend.get()
                                                  : nullptr;
}

Expected<void> BinkDecoder::load_subtitles_from_file(std::string_view path) {
    auto r = subtitles_.load_from_file(path);
    if (!r) {
        last_error_ = r.error().message;
    }

    return r;
}

Expected<void> BinkDecoder::load_subtitles_from_memory(std::span<const uint8_t> srt_bytes) {
    auto r = subtitles_.load_from_memory(srt_bytes);
    if (!r) {
        last_error_ = r.error().message;
    }

    return r;
}

std::optional<SubtitleCue> BinkDecoder::current_subtitle(int32_t* overlap_index) const noexcept {
    const uint32_t cur_ms = frame_rate_
        ? static_cast<uint32_t>(
              (1000ULL * frame_rate_div_ * (frame_num_ > 0 ? frame_num_ - 1u : 0u)) / frame_rate_)
        : 0u;

    return subtitles_.current(cur_ms, overlap_index);
}

std::optional<SubtitleCue> BinkDecoder::subtitle_by_index(uint32_t idx) const noexcept {
    return subtitles_.by_index(idx);
}

Summary BinkDecoder::get_summary() const noexcept {
    Summary s{};
    s.width = width_;
    s.height = height_;
    s.total_time_ms = timer_read_ms() - open_time_ms_;
    s.file_frame_rate = file_frame_rate_;
    s.file_frame_rate_div = file_frame_rate_div_;
    s.frame_rate = frame_rate_;
    s.frame_rate_div = frame_rate_div_;
    s.total_open_time_ms = total_open_ms_;
    s.total_frames = header_.frames;
    s.total_played_frames = played_frames_;
    s.skipped_frames = skipped_frames_;
    s.skipped_blits = skipped_blits_;
    s.sound_skips = 0;
    s.total_blit_time_ms = total_blit_ms_;
    s.total_read_time_ms = total_io_ms_;
    s.total_video_decomp_time_ms = total_decode_ms_;
    s.total_audio_decomp_time_ms = total_sound_ms_;
    s.total_idle_read_time_ms = io_ ? io_->idle_time_ms.load(std::memory_order_relaxed) : 0u;
    s.total_back_read_time_ms = io_ ? io_->thread_time_ms.load(std::memory_order_relaxed) : 0u;
    s.total_read_speed = (total_io_ms_ > 0 && io_)
        ? ((io_->bytes_read.load(std::memory_order_relaxed) * 1000ULL) / total_io_ms_)
        : 0ULL;

    if (header_.frames > 0 && frame_offsets_.size() > header_.frames) {
        const uint64_t total_data =
            (frame_offsets_[header_.frames] & ~3ULL) - (frame_offsets_[0] & ~3ULL);

        s.average_frame_size = static_cast<uint32_t>(total_data / header_.frames);
        s.average_data_rate = static_cast<uint32_t>(
            (total_data * frame_rate_) / (static_cast<uint64_t>(header_.frames) * frame_rate_div_));
    }

    s.highest_1sec_rate = highest_1sec_rate_;
    s.highest_1sec_frame = highest_1sec_frame_;
    s.total_io_memory = io_ ? io_->buf_size.load(std::memory_order_relaxed) : 0ULL;
    s.highest_io_used = io_ ? io_->buf_high_used.load(std::memory_order_relaxed) : 0ULL;
    s.highest_mem_amount = owned_fb_storage_.size() + comp_frame_buf_.size() + s.total_io_memory;

    return s;
}

Realtime BinkDecoder::get_realtime(uint32_t run_length) const noexcept {
    Realtime rt{};
    const uint32_t fps_1s =
        std::max<uint32_t>(1u, (frame_rate_ + (frame_rate_div_ >> 1)) / frame_rate_div_);
    const uint32_t n = std::clamp(
        run_length == 0 ? fps_1s : run_length,
        1u,
        static_cast<uint32_t>(std::max<size_t>(1, realtime_history_.size())));

    rt.frame_num = frame_num_;
    rt.frame_rate = frame_rate_;
    rt.frame_rate_div = frame_rate_div_;
    rt.frames = static_cast<uint32_t>(std::min<size_t>(n, realtime_history_.size()));
    rt.read_buffer_size = io_ ? io_->buf_size.load(std::memory_order_relaxed) : 0ULL;
    rt.read_buffer_used = io_ ? io_->cur_buf_used.load(std::memory_order_relaxed) : 0ULL;

    uint64_t bytes = 0;
    const size_t start =
        realtime_history_.size() > rt.frames ? (realtime_history_.size() - rt.frames) : 0u;

    for (size_t i = start; i < realtime_history_.size(); ++i) {
        const auto& s = realtime_history_[i];
        bytes += s.frame_bytes;
        rt.frames_video_decomp_time_ms += s.decode_ms;
        rt.frames_blit_time_ms += s.blit_ms;
        rt.frames_read_time_ms += s.io_ms;
        rt.frames_audio_decomp_time_ms += s.sound_ms;
    }

    rt.frames_time_ms = (frame_rate_ > 0)
        ? static_cast<uint32_t>((1000ULL * frame_rate_div_ * rt.frames) / frame_rate_)
        : 0u;
    rt.frames_data_rate = (rt.frames_time_ms > 0) ? ((bytes * 1000ULL) / rt.frames_time_ms) : 0ULL;

    return rt;
}

uint32_t BinkDecoder::platform_info(PlatformInfoKind kind) noexcept {
    switch (kind) {
        case PlatformInfoKind::NumLogicalCPUs:
            return cpu_features().logical_cpus;
        default:
            return 0;
    }
}

std::span<const uint8_t> BinkDecoder::logo_address() noexcept {
    return kBinkLogoStub;
}

}  // namespace bink2
