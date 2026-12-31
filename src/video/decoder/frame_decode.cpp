#include "bink2/video/decoder.hpp"
#include "bink2/core/cpu_features.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

namespace bink2 {

// ============================================================================
// I/O & Audio Packet Extraction
// ============================================================================

void BinkDecoder::seek_to_frame_internal(uint32_t frame_1based) noexcept {
    frame_num_ = std::clamp(frame_1based, 1u, header_.frames);
    need_io_ = true;

    if (frame_num_ == 1) {
        const uint32_t now = timer_read_ms();
        if (now - last_resync_time_ms_ > 300'000u) {
            do_resync_ = true;
            last_resync_time_ms_ = now;
        }
    }
}

Expected<void> BinkDecoder::load_current_frame_bytes() {
    if (!need_io_ && loaded_frame_num_ == frame_num_) {
        return {};
    }

    const uint32_t idx = frame_num_ - 1u;
    const uint64_t off = frame_offsets_[idx] & ~3ULL;
    const uint64_t next = frame_offsets_[idx + 1] & ~3ULL;
    const size_t sz = (next > off) ? static_cast<size_t>(next - off) : 0u;

    if (sz == 0) {
        current_frame_view_ = {};
        loaded_frame_num_ = frame_num_;
        need_io_ = false;

        return {};
    }

    const uint32_t t0 = timer_read_ms();
    if (auto* mem = dynamic_cast<MemoryIO*>(io_.get())) {
        current_frame_view_ = mem->slice_at(off, sz);
        if (current_frame_view_.size() < sz) {
            read_error_ = true;
            last_error_ = "Error reading file.";
            return std::unexpected(Error{ErrorCode::IOError, last_error_});
        }
    } else {
        // RAD puts a frame at this position in its buffer, and leaves the end of a longer
        // one before it in there.
        const size_t at = exact_errors_ ? static_cast<size_t>(off & 0x7Fu) : 0u;
        if (comp_frame_buf_.size() < at + sz + 16u) {
            comp_frame_buf_.resize(at + sz + 16u);
        }
        const uint64_t got =
            io_->read_frame(frame_num_, static_cast<int64_t>(off), comp_frame_buf_.data() + at, sz);
        if (got < sz) {
            read_error_ = true;
            last_error_ = "Error reading file.";
            return std::unexpected(Error{ErrorCode::IOError, last_error_});
        }
        if (!exact_errors_) {
            std::memset(comp_frame_buf_.data() + sz, 0, 16);
        }

        current_frame_view_ = std::span<const uint8_t>(comp_frame_buf_.data() + at, sz);
        bytes_behind_frame_ = exact_errors_ ? comp_frame_buf_.size() - at - sz : 0u;
    }
    total_io_ms_ += timer_read_ms() - t0;

    loaded_frame_num_ = frame_num_;
    need_io_ = false;

    return {};
}

std::span<const uint8_t> BinkDecoder::extract_track_chunk(
    std::span<const uint8_t> frame_bytes,
    uint32_t target_track_index) const noexcept {
    size_t pos = 0;

    for (uint32_t t = 0; t < header_.num_tracks; ++t) {
        if (pos + 4 > frame_bytes.size()) {
            return {};
        }
        uint32_t chunk_len = 0;
        std::memcpy(&chunk_len, frame_bytes.data() + pos, 4);
        pos += 4;
        if (pos + chunk_len > frame_bytes.size()) {
            return {};
        }

        if (t == target_track_index) {
            return frame_bytes.subspan(pos, chunk_len);
        }
        pos += chunk_len;
    }

    return {};
}

void BinkDecoder::decode_audio_tracks_for_current_frame(
    std::span<const uint8_t> frame_bytes,
    size_t& video_offset) {
    const uint32_t t0 = timer_read_ms();
    size_t pos = 0;

    for (uint32_t t = 0; t < header_.num_tracks; ++t) {
        if (pos + 4 > frame_bytes.size()) {
            break;
        }
        uint32_t chunk_len = 0;
        std::memcpy(&chunk_len, frame_bytes.data() + pos, 4);
        pos += 4;
        if (pos + chunk_len > frame_bytes.size()) {
            pos = frame_bytes.size();
            break;
        }

        if (chunk_len > 0 && sound_on_) {
            const auto chunk = frame_bytes.subspan(pos, chunk_len);
            for (auto& at : active_tracks_) {
                if (at.track_index == t && at.decoder.is_open()) {
                    at.ring.reset();
                    (void)at.decoder.decode_chunk(
                        chunk,
                        at.ring,
                        true,
                        nullptr,
                        frame_bytes.size() - pos - chunk_len);
                    if (at.backend && at.ring.used_bytes > 0) {
                        std::vector<uint8_t> pcm(at.ring.used_bytes);
                        const size_t n = at.ring.read(pcm);

                        at.backend->submit_pcm(std::span<const uint8_t>(pcm.data(), n));
                    }
                }
            }
        }
        pos += chunk_len;
    }

    video_offset = pos;
    total_sound_ms_ += timer_read_ms() - t0;
}

void BinkDecoder::advance_frame_index() noexcept {
    if (cpu_buffers_registered_ && frame_buffers_.total_frames > 0) {
        const uint32_t tf = static_cast<uint32_t>(frame_buffers_.total_frames);
        frame_buffers_.frame_num =
            (frame_buffers_.frame_num + 1u < tf) ? (frame_buffers_.frame_num + 1u) : 0u;
    }

    last_frame_num_ = frame_num_;
    ++played_frames_;
    dirty_rects_[0] = {0, 0, static_cast<int32_t>(width_), static_cast<int32_t>(height_)};
    num_dirty_rects_ = 1;
}

// ============================================================================
// Frame Decoding (Synchronous & Async Multi-Slice)
// ============================================================================

Expected<void> BinkDecoder::do_frame() {
    return do_frame_plane(static_cast<uint32_t>(DoFramePlaneFlags::All));
}

Expected<void> BinkDecoder::do_frame_plane(uint32_t /*plane_flags*/) {
    if (active_async_batch_) {
        return std::unexpected(
            Error{
                ErrorCode::AsyncAlreadyInProgress,
                "There is already an async decompression in progress on this HBINK."});
    }

    if (do_resync_) {
        do_resync_ = false;
        (void)set_sound_on_off(false);
        start_sync_time_ms_ = 0;
        (void)set_sound_on_off(true);
    }

    auto io_r = load_current_frame_bytes();
    if (!io_r) {
        return io_r;
    }

    if (start_sync_time_ms_ == 0) {
        start_sync_time_ms_ = timer_read_ms();
        start_sync_frame_ = played_frames_;
    }

    size_t video_off = 0;
    decode_audio_tracks_for_current_frame(current_frame_view_, video_off);

    const uint32_t t0 = timer_read_ms();
    if (video_on_ && video_off < current_frame_view_.size()) {
        const auto video_pkt = current_frame_view_.subspan(video_off);
        const bool key = is_keyframe(frame_num_);

        if (is_bink2()) {
            if (gpu_buffers_ != nullptr) {
                auto bg = bink2_gpu_begin_frame(
                    *gpu_buffers_,
                    video_pkt,
                    slices_,
                    has_alpha(),
                    has_hdr());
                if (!bg) {
                    return bg;
                }
                auto dg = bink2_gpu_decode_slices(
                    *gpu_buffers_,
                    video_pkt,
                    slices_,
                    0,
                    slices_.slice_count,
                    key,
                    has_alpha(),
                    has_hdr());
                if (!dg) {
                    return dg;
                }
            } else if (cpu_buffers_registered_) {
                const uint32_t tf = static_cast<uint32_t>(frame_buffers_.total_frames);
                const uint32_t prev_idx = frame_buffers_.frame_num;
                const uint32_t dst_idx = (prev_idx + 1u < tf) ? (prev_idx + 1u) : 0u;

                auto r = bink2_decode_frame(
                    bink2_ctx_,
                    video_pkt,
                    slices_,
                    key,
                    frame_buffers_.ya_width,
                    frame_buffers_.ya_height,
                    has_alpha(),
                    has_hdr(),
                    frame_buffers_.frames[dst_idx],
                    frame_buffers_.frames[prev_idx],
                    rad_threads_);
                if (!r) {
                    // RAD goes on to the next buffer all the same.
                    advance_frame_index();
                    return r;
                }
            }
        } else if (cpu_buffers_registered_) {
            const uint32_t tf = static_cast<uint32_t>(frame_buffers_.total_frames);
            const uint32_t prev_idx = frame_buffers_.frame_num;
            const uint32_t dst_idx = (prev_idx + 1u < tf) ? (prev_idx + 1u) : 0u;

            bink1_decode_frame(
                bink1_ctx_,
                video_pkt,
                header_.marker,
                header_.flags,
                open_flags_,
                frame_buffers_.frames[dst_idx],
                frame_buffers_.frames[prev_idx],
                bytes_behind_frame_);
        }
    }

    const uint32_t dec_ms = timer_read_ms() - t0;
    total_decode_ms_ += dec_ms;
    advance_frame_index();

    realtime_history_.push_back(
        FrameTimingSample{static_cast<uint32_t>(current_frame_view_.size()), dec_ms, 0, 0, 0});
    if (realtime_history_.size() > 128) {
        realtime_history_.pop_front();
    }

    return {};
}

Expected<void> BinkDecoder::do_frame_async(uint32_t y_thread, uint32_t c_thread) {
    if (y_thread == c_thread) {
        const std::array<uint32_t, 1> t = {y_thread};

        return do_frame_async_multi(t);
    }
    const std::array<uint32_t, 2> t = {y_thread, c_thread};

    return do_frame_async_multi(t);
}

Expected<void> BinkDecoder::do_frame_async_multi(std::span<const uint32_t> threads) {
    if (active_async_batch_) {
        return std::unexpected(
            Error{
                ErrorCode::AsyncAlreadyInProgress,
                "There is already an async decompression in progress on this HBINK."});
    }
    if (threads.empty()) {
        return do_frame();
    }

    auto& pool = AsyncPool::instance();

    for (uint32_t t : threads) {
        if (!pool.is_running(t)) {
            return std::unexpected(Error{ErrorCode::AsyncNotStarted, "Thread number not started."});
        }
    }

    auto io_r = load_current_frame_bytes();
    if (!io_r) {
        return io_r;
    }

    if (start_sync_time_ms_ == 0) {
        start_sync_time_ms_ = timer_read_ms();
        start_sync_frame_ = played_frames_;
    }

    size_t video_off = 0;
    decode_audio_tracks_for_current_frame(current_frame_view_, video_off);

    const uint32_t t0 = timer_read_ms();
    auto batch = std::make_shared<AsyncJobBatch>();

    if (!video_on_ || video_off >= current_frame_view_.size()) {
        advance_frame_index();

        return {};
    }

    const auto video_pkt = current_frame_view_.subspan(video_off);
    const bool key = is_keyframe(frame_num_);
    const uint32_t tf = static_cast<uint32_t>(std::max(1, frame_buffers_.total_frames));
    const uint32_t prev_idx = frame_buffers_.frame_num;
    const uint32_t dst_idx = (prev_idx + 1u < tf) ? (prev_idx + 1u) : 0u;

    if (is_bink2()) {
        std::atomic_ref<uint32_t>(slices_.slice_inc).store(0, std::memory_order_release);
        const bool is_gpu = (gpu_buffers_ != nullptr);
        if (is_gpu) {
            auto bg =
                bink2_gpu_begin_frame(*gpu_buffers_, video_pkt, slices_, has_alpha(), has_hdr());
            if (!bg) {
                return bg;
            }
        } else if (cpu_buffers_registered_) {
            auto bg = bink2_begin_frame(
                bink2_ctx_,
                video_pkt,
                slices_,
                frame_buffers_.ya_width,
                frame_buffers_.ya_height,
                has_alpha(),
                has_hdr());
            if (!bg) {
                return bg;
            }
        }

        const uint32_t n_workers =
            static_cast<uint32_t>(std::min<size_t>(threads.size(), slices_.slice_count));

        batch->on_finish = [this, t0]() {
            total_decode_ms_ += timer_read_ms() - t0;
            advance_frame_index();
        };

        for (uint32_t w = 0; w < n_workers; ++w) {
            const uint32_t packed = bink2_get_slice_range(slices_, 1, n_workers);
            if (packed == 0) {
                break;
            }
            const uint32_t first_s = packed & 0xFu;
            const uint32_t cnt_s = packed >> 4;

            auto sub_r = pool.submit(threads[w], batch, [=, this]() {
                if (is_gpu) {
                    auto r = bink2_gpu_decode_slices(
                        *gpu_buffers_,
                        video_pkt,
                        slices_,
                        first_s,
                        cnt_s,
                        key,
                        has_alpha(),
                        has_hdr());
                    if (!r) {
                        batch->mark_failed(r.error());
                    }
                } else if (cpu_buffers_registered_) {
                    auto r = bink2_decode_slices(
                        bink2_ctx_,
                        video_pkt,
                        slices_,
                        first_s,
                        cnt_s,
                        key,
                        frame_buffers_.frames[dst_idx],
                        frame_buffers_.frames[prev_idx]);
                    if (!r) {
                        batch->mark_failed(r.error());
                    }
                }
            });
            if (!sub_r) {
                (void)batch->wait(-1);

                return sub_r;
            }
        }
    } else if (cpu_buffers_registered_) {
        batch->on_finish = [this, t0]() {
            total_decode_ms_ += timer_read_ms() - t0;
            advance_frame_index();
        };

        auto sub_r = pool.submit(threads[0], batch, [=, this]() {
            bink1_decode_frame(
                bink1_ctx_,
                video_pkt,
                header_.marker,
                header_.flags,
                open_flags_,
                frame_buffers_.frames[dst_idx],
                frame_buffers_.frames[prev_idx],
                bytes_behind_frame_);
        });
        if (!sub_r) {
            return sub_r;
        }
    }

    active_async_batch_ = std::move(batch);

    return {};
}

Expected<bool> BinkDecoder::do_frame_async_wait(int32_t timeout_us) {
    if (!active_async_batch_) {
        return true;
    }
    const bool done = active_async_batch_->wait(timeout_us);
    if (!done) {
        return false;
    }

    auto batch = std::move(active_async_batch_);
    if (batch->failed.load(std::memory_order_acquire)) {
        last_error_ = batch->first_error.message;
        return std::unexpected(batch->first_error);
    }

    return true;
}

void BinkDecoder::next_frame() {
    const uint32_t next = (frame_num_ >= header_.frames) ? 1u : (frame_num_ + 1u);

    seek_to_frame_internal(next);
}

}  // namespace bink2
