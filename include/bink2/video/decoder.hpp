#pragma once

#include "bink2/core/async_pool.hpp"
#include "bink2/audio/audio.hpp"
#include "bink2/video/bink1/decoder.hpp"
#include "bink2/video/bink2/decoder.hpp"
#include "bink2/video/blitter.hpp"
#include "bink2/video/frame_buffer.hpp"
#include "bink2/core/io.hpp"
#include "bink2/video/subtitles.hpp"
#include "bink2/core/types.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bink2 {

struct TrackInfo {
    uint32_t index{0};
    uint32_t track_id{0};
    uint32_t max_size{0};         // most bytes of samples in a frame, not above what the
                                  // frames can hold
    uint32_t stated_max_size{0};  // the same as the file has it
    uint32_t raw_type{0};
    uint32_t frequency{0};
    uint32_t channels{1};
    uint32_t audio_flags{0};
    bool valid{false};
};

// Independent raw PCM track extractor mirroring `BinkOpenTrack` / `BinkGetTrackData`.
class AudioTrackStream {

public:
    AudioTrackStream() = default;

    [[nodiscard]] bool is_open() const noexcept {
        return decoder_.is_open();
    }

    [[nodiscard]] uint32_t max_size() const noexcept {
        return info_.max_size;
    }

    [[nodiscard]] uint32_t frequency() const noexcept {
        return info_.frequency;
    }

    [[nodiscard]] uint32_t channels() const noexcept {
        return info_.channels;
    }

    [[nodiscard]] uint32_t bits() const noexcept {
        return 16;
    }

    [[nodiscard]] uint32_t track_id() const noexcept {
        return info_.track_id;
    }

    // The size that RAD gives the buffer for the samples of a frame. Only for
    // files with a wrong header, the samples of a frame can be more.
    [[nodiscard]] uint32_t buffer_size() const noexcept;

    // Decodes this track's audio chunk from the currently loaded compressed frame into `dst`.
    // Packets behind the one that fills it are not decoded, as in RAD's player, and up to 15
    // bytes at its end keep their value then.
    // Returns number of PCM bytes, with those.
    [[nodiscard]] uint32_t decode_current_frame(std::span<uint8_t> dst);

private:
    friend class BinkDecoder;

    const class BinkDecoder* owner_{nullptr};
    TrackInfo info_{};
    AudioDecoder decoder_{};
    AudioRing ring_{};
};

using SoundBackendFactory =
    std::function<std::unique_ptr<ISoundBackend>(uint32_t freq, uint32_t channels, uint32_t flags)>;

// Complete, modern C++23 Bink 1 & Bink 2 decoder & playback engine.
class BinkDecoder {

public:
    BinkDecoder();
    ~BinkDecoder();

    BinkDecoder(const BinkDecoder&) = delete;
    BinkDecoder& operator=(const BinkDecoder&) = delete;

    // Opens a `.bik` or `.bk2` file from disk (using FileIO or custom OSFileCallbacks).
    [[nodiscard]] static Expected<std::unique_ptr<BinkDecoder>> open(
        std::string_view path,
        const OpenOptions& options = {},
        SoundBackendFactory sound_factory = {});

    // Opens a `.bik` or `.bk2` directly from a caller-owned memory buffer (zero-copy).
    [[nodiscard]] static Expected<std::unique_ptr<BinkDecoder>> open_from_memory(
        std::span<const uint8_t> data,
        const OpenOptions& options = {},
        SoundBackendFactory sound_factory = {});

    // Closes the decoder, waits for any in-flight async work, and releases resources.
    void close();

    // ---- Stream Metadata ----
    [[nodiscard]] const Header& header() const noexcept {
        return header_;
    }

    [[nodiscard]] uint32_t width() const noexcept {
        return width_;
    }

    [[nodiscard]] uint32_t height() const noexcept {
        return height_;
    }

    [[nodiscard]] uint32_t total_frames() const noexcept {
        return header_.frames;
    }

    [[nodiscard]] uint32_t current_frame() const noexcept {
        return frame_num_;
    }  // 1-based

    [[nodiscard]] uint32_t last_decoded_frame() const noexcept {
        return last_frame_num_;
    }

    [[nodiscard]] uint32_t frame_rate() const noexcept {
        return frame_rate_;
    }

    [[nodiscard]] uint32_t frame_rate_div() const noexcept {
        return frame_rate_div_;
    }

    [[nodiscard]] uint32_t open_flags() const noexcept {
        return open_flags_;
    }

    [[nodiscard]] uint32_t bink_type_flags() const noexcept {
        return header_.flags;
    }

    [[nodiscard]] bool is_bink2() const noexcept {
        return is_binkv2_or_later(header_.marker);
    }

    [[nodiscard]] bool has_alpha() const noexcept {
        return (open_flags_ & static_cast<uint32_t>(OpenFlags::Alpha)) != 0;
    }

    [[nodiscard]] bool has_hdr() const noexcept {
        return (open_flags_ & static_cast<uint32_t>(OpenFlags::Hdr)) != 0;
    }

    [[nodiscard]] bool is_keyframe(uint32_t frame_1based) const noexcept;

    // Of every frame and of the end; bit 0 marks key frames.
    [[nodiscard]] std::span<const uint64_t> frame_offsets() const noexcept {
        return frame_offsets_;
    }

    // As the header has it, which can differ from the size of the file.
    [[nodiscard]] uint64_t total_file_size() const noexcept {
        return total_file_size_;
    }

    // The number of bytes in the header, the track tables and the frame table.
    [[nodiscard]] uint64_t tables_end() const noexcept {
        return tables_end_;
    }

    [[nodiscard]] const std::array<float, 16>& colorspace() const noexcept {
        return colorspace_;
    }

    [[nodiscard]] const Slices& slices() const noexcept {
        return slices_;
    }

    [[nodiscard]] std::span<const TrackInfo> tracks() const noexcept {
        return tracks_;
    }

    [[nodiscard]] std::string_view last_error() const noexcept {
        return last_error_;
    }

    [[nodiscard]] bool read_error() const noexcept {
        return read_error_;
    }

    // ---- Frame Buffer & GPU Data Buffer Management ----
    [[nodiscard]] FrameBuffers get_frame_buffers_info() const noexcept;
    [[nodiscard]] Expected<void> allocate_frame_buffers(uint32_t minimum_alignment = 64);
    [[nodiscard]] Expected<void> register_frame_buffers(const FrameBuffers& external_fb);

    [[nodiscard]] Expected<GPUDataBuffers> get_gpu_data_buffers_info() const;
    [[nodiscard]] Expected<void> register_gpu_data_buffers(GPUDataBuffers* gpu_bufs);

    [[nodiscard]] const FramePlaneSet& active_frame_planes() const noexcept;

    [[nodiscard]] const FrameBuffers& frame_buffers() const noexcept {
        return frame_buffers_;
    }

    // ---- Frame Decoding (Sync & Async Multi-Slice) ----
    [[nodiscard]] Expected<void> do_frame();
    [[nodiscard]] Expected<void> do_frame_plane(uint32_t plane_flags);
    [[nodiscard]] Expected<void> do_frame_async(uint32_t y_thread, uint32_t c_thread);
    [[nodiscard]] Expected<void> do_frame_async_multi(std::span<const uint32_t> threads);
    // Returns true if completed (or no async job active), false if timed out.
    [[nodiscard]] Expected<bool> do_frame_async_wait(int32_t timeout_us);

    void next_frame();

    // ---- Seeking & Keyframes ----
    [[nodiscard]] uint32_t get_key_frame(
        uint32_t frame,
        KeyFrameFlags flags = KeyFrameFlags::Previous) const noexcept;
    [[nodiscard]] Expected<void> goto_frame(uint32_t frame, GotoFlags flags = GotoFlags::Accurate);

    // ---- Timing, Skipping, Playback Control ----
    [[nodiscard]] bool wait();
    [[nodiscard]] bool should_skip() noexcept;
    bool pause(bool paused) noexcept;
    bool set_video_on_off(bool on) noexcept;
    bool set_sound_on_off(bool on) noexcept;
    void set_volume(uint32_t track_id, int32_t volume) noexcept;
    void set_pan(uint32_t track_id, int32_t pan) noexcept;
    void set_speaker_volumes(uint32_t track_id, std::span<const uint32_t> volumes) noexcept;
    void set_will_loop(bool will_loop) noexcept;
    int32_t control_background_io(BGIOControl control) noexcept;

    // ---- Blitting & Dirty Rects ----
    [[nodiscard]] Expected<bool> copy_to_buffer(
        uint8_t* dst,
        int32_t dst_pitch,
        uint32_t dst_height,
        uint32_t dst_x,
        uint32_t dst_y,
        SurfaceFormat format,
        uint32_t copy_flags = 0);
    [[nodiscard]] Expected<bool> copy_to_buffer_rect(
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
        uint32_t copy_flags = 0);
    [[nodiscard]] std::span<const Rect> get_rects() const noexcept;

    // ---- Audio Track Direct Access & Software PCM Pulling ----
    [[nodiscard]] Expected<std::unique_ptr<AudioTrackStream>> open_track(
        uint32_t track_index) const;
    [[nodiscard]] ISoundBackend* sound_backend(uint32_t playing_slot = 0) noexcept;
    [[nodiscard]] const ISoundBackend* sound_backend(uint32_t playing_slot = 0) const noexcept;

    // ---- Subtitles ----
    [[nodiscard]] Expected<void> load_subtitles_from_file(std::string_view path);
    [[nodiscard]] Expected<void> load_subtitles_from_memory(std::span<const uint8_t> srt_bytes);
    [[nodiscard]] std::optional<SubtitleCue> current_subtitle(
        int32_t* overlap_index = nullptr) const noexcept;
    [[nodiscard]] std::optional<SubtitleCue> subtitle_by_index(uint32_t idx) const noexcept;

    [[nodiscard]] const SubtitleTrack& subtitles() const noexcept {
        return subtitles_;
    }

    // ---- Telemetry & Diagnostics ----
    [[nodiscard]] Summary get_summary() const noexcept;
    [[nodiscard]] Realtime get_realtime(uint32_t run_length = 0) const noexcept;

    [[nodiscard]] static uint32_t platform_info(PlatformInfoKind kind) noexcept;
    [[nodiscard]] static std::span<const uint8_t> logo_address() noexcept;

private:
    friend class AudioTrackStream;

    struct ActiveAudioTrack {
        uint32_t track_index{0};
        TrackInfo info{};
        AudioDecoder decoder{};
        AudioRing ring{};
        std::unique_ptr<ISoundBackend> backend{};
    };

    struct FrameTimingSample {
        uint32_t frame_bytes{0};
        uint32_t decode_ms{0};
        uint32_t blit_ms{0};
        uint32_t io_ms{0};
        uint32_t sound_ms{0};
    };

    [[nodiscard]] Expected<void> initialize_from_io(
        std::unique_ptr<IBinkIO> io,
        const OpenOptions& options,
        SoundBackendFactory sound_factory);
    [[nodiscard]] Expected<void> load_current_frame_bytes();
    void decode_audio_tracks_for_current_frame(
        std::span<const uint8_t> frame_bytes,
        size_t& video_offset);
    [[nodiscard]] std::span<const uint8_t> extract_track_chunk(
        std::span<const uint8_t> frame_bytes,
        uint32_t track_index) const noexcept;
    void seek_to_frame_internal(uint32_t frame_1based) noexcept;
    void advance_frame_index() noexcept;
    [[nodiscard]] int32_t compute_lateness_ms() const noexcept;

    Header header_{};
    uint32_t width_{0};
    uint32_t height_{0};
    uint32_t frame_rate_{30};
    uint32_t frame_rate_div_{1};
    uint32_t file_frame_rate_{30};
    uint32_t file_frame_rate_div_{1};
    uint32_t open_flags_{0};
    uint32_t video_scale_{0x10000u};  // Q16.16

    std::array<float, 16> colorspace_{};
    std::vector<uint8_t> opt_extra_header_;

    // Frame offset table: [0..frames] with 64-bit >4GB wraparound promotion (bit 0 = keyframe,
    // bits [2..] = offset).
    std::vector<uint64_t> frame_offsets_;
    uint64_t total_file_size_{0};
    uint64_t tables_end_{0};
    bool all_keyframes_{false};
    uint32_t highest_1sec_rate_{0};
    uint32_t highest_1sec_frame_{1};

    // Audio tracks
    std::vector<TrackInfo> tracks_;
    std::vector<ActiveAudioTrack> active_tracks_;

    // I/O & compressed frame buffer
    std::unique_ptr<IBinkIO> io_;
    std::vector<uint8_t> io_ring_storage_;
    std::vector<uint8_t> comp_frame_buf_;
    std::span<const uint8_t> current_frame_view_;
    size_t bytes_behind_frame_{0};  // see bink1_decode_frame()
    uint32_t loaded_frame_num_{0};
    bool need_io_{true};
    bool read_error_{false};
    bool exact_errors_{false};  // see OpenOptions
    uint32_t rad_threads_{1};

    // Playback state
    uint32_t frame_num_{1};
    uint32_t last_frame_num_{0};
    uint32_t played_frames_{0};
    uint32_t skipped_frames_{0};
    uint32_t skipped_blits_{0};
    uint32_t skipped_in_a_row_{0};
    bool paused_{false};
    bool video_on_{true};
    bool sound_on_{true};
    bool very_delayed_{false};
    bool do_resync_{false};

    // Sync clock
    uint32_t open_time_ms_{0};
    uint32_t start_sync_time_ms_{0};
    uint32_t start_sync_frame_{0};
    uint32_t last_resync_time_ms_{0};
    uint32_t two_frames_time_ms_{66};

    // Frame buffers (CPU) and optional GPU data buffers (mutually exclusive)
    FrameBuffers frame_buffers_{};
    std::vector<uint8_t> owned_fb_storage_;
    bool cpu_buffers_registered_{false};
    GPUDataBuffers* gpu_buffers_{nullptr};

    // Video codec contexts & slicing
    Slices slices_{};
    Bink1DecodeContext bink1_ctx_{};
    Bink2DecodeContext bink2_ctx_{};
    std::shared_ptr<AsyncJobBatch> active_async_batch_;

    // Cached blitter
    Blitter blitter_{};
    SurfaceFormat cached_blit_fmt_{SurfaceFormat::BGRx32};
    uint32_t cached_blit_flags_{0xFFFFFFFFu};

    // Dirty rects
    std::array<Rect, 2> dirty_rects_{};
    uint32_t num_dirty_rects_{0};

    // Subtitles
    SubtitleTrack subtitles_{};

    // Telemetry
    uint32_t total_decode_ms_{0};
    uint32_t total_blit_ms_{0};
    uint32_t total_io_ms_{0};
    uint32_t total_sound_ms_{0};
    uint32_t total_open_ms_{0};
    std::deque<FrameTimingSample> realtime_history_;

    std::string last_error_;
};

}  // namespace bink2
