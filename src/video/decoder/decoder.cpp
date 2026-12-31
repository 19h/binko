#include "bink2/video/decoder.hpp"
#include "bink2/core/cpu_features.hpp"
#include "video/bink2/decoder_tables.hpp"
#include "video/decoder/detail.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace bink2 {

namespace {

constexpr uint32_t kMaxInternalFrames = 1'000'000u;
constexpr uint32_t kMaxWidthHeight = 32767u;
constexpr uint32_t kMaxAudioTracks = 256u;
constexpr uint32_t kMaxFramesPerSecond = 10'000u;
constexpr uint64_t kMaxSingleFrameSz = 0x10000000ULL;  // 256 MiB
constexpr uint64_t kMaxSoundExpansion = 2048u;         // a sound block of 4 bytes or more plays
                                                       // 8 KB at most

}  // namespace

using decoder_detail::flag_u32;

// ============================================================================
// AudioTrackStream
// ============================================================================

uint32_t AudioTrackStream::buffer_size() const noexcept {
    const uint32_t size = ((info_.stated_max_size + 3u) & ~3u) + 0x2000u + decoder_.overlap_bytes();

    return static_cast<uint32_t>(std::min<uint64_t>(size, uint64_t{info_.max_size} + 0x4000u));
}

uint32_t AudioTrackStream::decode_current_frame(std::span<uint8_t> dst) {
    if (!is_open() || owner_ == nullptr || owner_->current_frame_view_.empty()) {
        return 0;
    }
    const auto chunk = owner_->extract_track_chunk(owner_->current_frame_view_, info_.index);
    if (chunk.size() < 4) {
        return 0;
    }
    uint32_t unpacked_bytes = 0;
    std::memcpy(&unpacked_bytes, chunk.data(), sizeof(uint32_t));
    if (unpacked_bytes == 0) {
        return 0;
    }

    const size_t space =
        std::min(dst.size(), size_t{unpacked_bytes} + decoder_.output_size_bytes());
    if (ring_.capacity() != space) {
        ring_.init(space);
    } else {
        ring_.reset();
    }

    const auto frame_end = owner_->current_frame_view_.data() + owner_->current_frame_view_.size();
    // A bad packet can go on into the picture, and behind it into old frames.
    (void)decoder_.decode_chunk(
        chunk,
        ring_,
        false,
        nullptr,
        static_cast<size_t>(frame_end - (chunk.data() + chunk.size()))
            + owner_->bytes_behind_frame_);

    // RAD only copies whole blocks of 16 bytes, so the last bytes of a buffer that gets full
    // stay as they were.
    const size_t got = std::min<size_t>(ring_.used_bytes, unpacked_bytes);
    const size_t copied = ring_.free_bytes() == 0 ? std::min(got, space & ~size_t{15}) : got;
    (void)ring_.read(dst.first(copied));

    return static_cast<uint32_t>(got);
}

// ============================================================================
// BinkDecoder Lifecycle & Open
// ============================================================================

BinkDecoder::BinkDecoder() = default;

BinkDecoder::~BinkDecoder() {
    close();
}

void BinkDecoder::close() {
    if (active_async_batch_) {
        (void)active_async_batch_->wait(-1);
        active_async_batch_.reset();
    }

    for (auto& at : active_tracks_) {
        if (at.backend) {
            at.backend->close();
        }
    }
    active_tracks_.clear();

    if (io_) {
        io_->close();
        io_.reset();
    }
    io_ring_storage_.clear();
    owned_fb_storage_.clear();
    cpu_buffers_registered_ = false;
    gpu_buffers_ = nullptr;
}

Expected<std::unique_ptr<BinkDecoder>> BinkDecoder::open(
    std::string_view path,
    const OpenOptions& options,
    SoundBackendFactory sound_factory) {
    auto file_io = std::make_unique<FileIO>();
    auto r = file_io->open(path, options.file_offset, options.open_flags);
    if (!r) {
        return std::unexpected(r.error());
    }

    auto dec = std::unique_ptr<BinkDecoder>(new BinkDecoder());
    auto init_r = dec->initialize_from_io(std::move(file_io), options, std::move(sound_factory));
    if (!init_r) {
        return std::unexpected(init_r.error());
    }

    return dec;
}

Expected<std::unique_ptr<BinkDecoder>> BinkDecoder::open_from_memory(
    std::span<const uint8_t> data,
    const OpenOptions& options,
    SoundBackendFactory sound_factory) {
    if (options.file_offset > data.size()) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "File offset exceeds memory buffer size."});
    }

    auto mem_io = std::make_unique<MemoryIO>(data, options.file_offset);
    auto dec = std::unique_ptr<BinkDecoder>(new BinkDecoder());
    auto init_r = dec->initialize_from_io(std::move(mem_io), options, std::move(sound_factory));
    if (!init_r) {
        return std::unexpected(init_r.error());
    }

    return dec;
}

Expected<void> BinkDecoder::initialize_from_io(
    std::unique_ptr<IBinkIO> io,
    const OpenOptions& options,
    SoundBackendFactory sound_factory) {
    const uint32_t t0 = timer_read_ms();
    io_ = std::move(io);

    // 1. Read 44-byte BINKHEADER.
    uint8_t raw_hdr[44]{};
    if (io_->read_header(0, raw_hdr, sizeof(raw_hdr)) != sizeof(raw_hdr)) {
        last_error_ = "Error reading Bink header.";
        return std::unexpected(Error{ErrorCode::IOError, last_error_});
    }

    const auto corrupt_header = [this] {
        last_error_ = "The file has a corrupt header.";
        return std::unexpected(Error{ErrorCode::CorruptHeader, last_error_});
    };
    auto read_u32 = [&](size_t off) noexcept -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, raw_hdr + off, 4);
        return v;
    };

    header_.marker = read_u32(0);
    header_.file_size = read_u32(4);
    header_.frames = read_u32(8);
    header_.largest_frame_size = read_u32(12);
    header_.internal_frames = read_u32(16);
    const int32_t raw_w = static_cast<int32_t>(read_u32(20));
    int32_t raw_h = static_cast<int32_t>(read_u32(24));
    header_.frame_rate = read_u32(28);
    header_.frame_rate_div = read_u32(32);
    header_.flags = read_u32(36);
    header_.num_tracks = read_u32(40) & ~0x40000000u;

    if (!is_bink(header_.marker)) {
        last_error_ = "Not a Bink file.";
        return std::unexpected(Error{ErrorCode::NotABinkFile, last_error_});
    }
    if (header_.frames == 0) {
        last_error_ = "The file doesn't contain any compressed frames yet.";
        return std::unexpected(Error{ErrorCode::NoCompressedFrames, last_error_});
    }

    header_.width = raw_w < 0 ? 0u - static_cast<uint32_t>(raw_w) : static_cast<uint32_t>(raw_w);
    if (raw_h < 0) {
        raw_h += 0x7F000000;
    }
    header_.height = static_cast<uint32_t>(raw_h);

    // A negative rate is the time per frame. RAD also has the checks below.
    if (static_cast<int32_t>(header_.frame_rate) < 0) {
        const uint32_t time = 0u - header_.frame_rate;
        header_.frame_rate = header_.frame_rate_div;
        header_.frame_rate_div = time;
    }

    const bool has_ext_hdr =
        is_binkv23d_or_later(header_.marker) || is_binkv11_or_later_but_not_v2(header_.marker);
    const uint32_t ext_hdr_flags = flag_u32(OpenFlags::Hdr) | flag_u32(OpenFlags::CustomColorSpace);
    if (header_.width == 0 || header_.height == 0 || header_.width > kMaxWidthHeight
        || header_.height > kMaxWidthHeight || header_.frames > header_.internal_frames
        || header_.internal_frames > kMaxInternalFrames
        || header_.largest_frame_size > kMaxSingleFrameSz || header_.frame_rate == 0
        || header_.frame_rate_div == 0
        || header_.frame_rate / header_.frame_rate_div > kMaxFramesPerSecond
        || header_.num_tracks > kMaxAudioTracks
        || (!has_ext_hdr && (header_.flags & ext_hdr_flags) != 0)) {
        return corrupt_header();
    }

    width_ = header_.width;
    height_ = header_.height;
    file_frame_rate_ = header_.frame_rate;
    file_frame_rate_div_ = header_.frame_rate_div;

    if (has_flag(options.open_flags, OpenFlags::FrameRate) && options.force_rate > 0
        && options.force_rate_div > 0) {
        frame_rate_ = static_cast<uint32_t>(options.force_rate);
        frame_rate_div_ = static_cast<uint32_t>(options.force_rate_div);
    } else {
        frame_rate_ = file_frame_rate_;
        frame_rate_div_ = file_frame_rate_div_;
    }

    exact_errors_ = options.exact_errors;
    rad_threads_ = std::max(options.rad_threads, 1u);
    bink1_ctx_.split_planes = rad_threads_ > 1;

    // Merge OpenFlags with Header.Flags exactly as BinkOpenWithOptions specifies.
    uint32_t of = flag_u32(options.open_flags);
    of = (of & ~0x60013u) | (header_.flags & 0x60013u);
    if ((header_.flags & flag_u32(OpenFlags::Hdr)) != 0) {
        of |= flag_u32(OpenFlags::Hdr);
    } else {
        of &= ~flag_u32(OpenFlags::Hdr);
    }
    if ((header_.flags & flag_u32(OpenFlags::Alpha)) == 0) {
        of &= ~flag_u32(OpenFlags::Alpha);
    }
    if (is_binkv1_old_format(header_.marker)) {
        of |= flag_u32(OpenFlags::OldFrameFormat);
    }
    if ((of & flag_u32(OpenFlags::Gpu)) != 0) {
        of = (of & ~(flag_u32(OpenFlags::Gpu) | flag_u32(OpenFlags::NoFrameBuffers)))
            | flag_u32(OpenFlags::NoFrameBuffers);
    }
    open_flags_ = of;

    // 2. Extended Header (KB2i..KB2n and BIKk) & Colorspace Setup.
    size_t hdr_cursor = 44;

    colorspace_ =
        (open_flags_ & flag_u32(OpenFlags::YCrCbNew)) ? kColorSpaceNewYCrCb : kColorSpaceOldBT601;
    if (is_binkv1_flipped_rb_chroma(header_.marker)) {
        for (int i = 0; i < 4; ++i) {
            std::swap(colorspace_[i], colorspace_[4 + i]);
        }
    }

    if (has_ext_hdr) {
        const uint32_t extra_dwords = (header_.flags >> 24) & 0xFFu;
        size_t opt_bytes = static_cast<size_t>(extra_dwords) * 4u + 4u;
        if ((open_flags_ & flag_u32(OpenFlags::Hdr)) != 0) {
            opt_bytes += 12u;
        } else if ((header_.flags & flag_u32(OpenFlags::CustomColorSpace)) != 0) {
            opt_bytes += 24u;
        }

        std::vector<uint8_t> opt_buf(opt_bytes);
        if (io_->read_header(static_cast<int64_t>(hdr_cursor), opt_buf.data(), opt_bytes)
            != opt_bytes) {
            last_error_ = "Error reading Bink header.";
            return std::unexpected(Error{ErrorCode::IOError, last_error_});
        }
        hdr_cursor += opt_bytes;

        size_t pos = 0;
        if ((open_flags_ & flag_u32(OpenFlags::Hdr)) != 0) {
            colorspace_.fill(0.0f);
            for (int i = 0; i < 6; ++i) {
                int16_t v = 0;
                std::memcpy(&v, opt_buf.data() + i * 2, 2);
                colorspace_[i] =
                    (i < 5) ? (static_cast<float>(v) * (1.0f / 32767.0f)) : static_cast<float>(v);
            }
            pos = 12;
        } else if ((header_.flags & flag_u32(OpenFlags::CustomColorSpace)) != 0) {
            colorspace_.fill(0.0f);
            for (int r = 0; r < 4; ++r) {
                for (int c = 0; c < 3; ++c) {
                    int16_t v = 0;
                    std::memcpy(&v, opt_buf.data() + (r * 3 + c) * 2, 2);
                    colorspace_[r * 4 + c] = static_cast<float>(v) * (1.0f / 4096.0f);
                }
                colorspace_[r * 4 + 3] = 0.0f;
            }
            pos = 24;
        }
        opt_extra_header_.assign(opt_buf.begin() + static_cast<ptrdiff_t>(pos), opt_buf.end());
    }

    // 3. Audio Track Headers (`3 * num_tracks * 4` bytes).
    tracks_.clear();
    if (header_.num_tracks > 0) {
        const size_t tbytes = static_cast<size_t>(header_.num_tracks) * 12u;
        std::vector<uint8_t> tbuf(tbytes);
        if (io_->read_header(static_cast<int64_t>(hdr_cursor), tbuf.data(), tbytes) != tbytes) {
            last_error_ = "Error reading Bink header.";
            return std::unexpected(Error{ErrorCode::IOError, last_error_});
        }
        hdr_cursor += tbytes;

        const uint32_t nt = header_.num_tracks;
        tracks_.resize(nt);

        for (uint32_t i = 0; i < nt; ++i) {
            uint32_t max_sz = 0;
            uint32_t ttype = 0;
            uint32_t tid = 0;
            std::memcpy(&max_sz, tbuf.data() + (0 * nt + i) * 4u, 4);
            std::memcpy(&ttype, tbuf.data() + (1 * nt + i) * 4u, 4);
            std::memcpy(&tid, tbuf.data() + (2 * nt + i) * 4u, 4);

            TrackInfo& ti = tracks_[i];
            ti.index = i;
            ti.max_size = max_sz;
            ti.stated_max_size = max_sz;
            ti.raw_type = ttype;
            ti.track_id = tid;
            ti.frequency = ttype & 0xFFFFu;
            ti.channels = (ttype & 0x20000000u) ? 2u : 1u;
            ti.valid = (ttype & 0x90000000u) != 0;
            if (ti.valid && ti.frequency == 0) {
                return corrupt_header();
            }

            if ((open_flags_ & flag_u32(OpenFlags::AudioV2)) != 0) {
                ti.audio_flags = audio_flags::kVersion2 | audio_flags::kDCT;
            } else if ((ttype & 0x80000000u) != 0 || (ttype & 0x10000000u) == 0) {
                ti.audio_flags = 0u;
            } else {
                ti.audio_flags = audio_flags::kDCT;
            }
        }
    }

    // 4. Frame Offset Table (`(InternalFrames + 1) * 4` bytes, promoted to 64-bit for >4GB files).
    const size_t raw_off_count = static_cast<size_t>(header_.internal_frames) + 1u;
    std::vector<uint32_t> raw_offsets(raw_off_count);
    const size_t off_bytes = raw_off_count * sizeof(uint32_t);
    if (io_->read_header(static_cast<int64_t>(hdr_cursor), raw_offsets.data(), off_bytes)
        != off_bytes) {
        last_error_ = "Error reading Bink header.";
        return std::unexpected(Error{ErrorCode::IOError, last_error_});
    }

    // An offset that isn't above the one before it has passed 4 GB.
    frame_offsets_.resize(static_cast<size_t>(header_.frames) + 1u);
    uint64_t high = 0;
    uint64_t largest_frame = 0;
    uint32_t all_keys = 1;

    for (uint32_t i = 0; i < header_.frames; ++i) {
        const uint64_t cur = raw_offsets[i];
        const uint64_t nxt = raw_offsets[i + 1];
        all_keys &= static_cast<uint32_t>(cur & 1u);
        frame_offsets_[i] = cur + high;
        if ((nxt & ~3ULL) <= (cur & ~3ULL)) {
            high += 0x100000000ULL;
        }
        frame_offsets_[i + 1u] = nxt + high;
        largest_frame = std::max<uint64_t>(
            largest_frame,
            (frame_offsets_[i + 1u] & ~3ULL) - (frame_offsets_[i] & ~3ULL));
    }

    all_keyframes_ = (all_keys != 0);
    total_file_size_ = static_cast<uint64_t>(header_.file_size) + 8u + high;
    tables_end_ = hdr_cursor + off_bytes;
    if (largest_frame > header_.largest_frame_size
        || (frame_offsets_[header_.frames] & ~3ULL) > total_file_size_
        || (frame_offsets_[0] & ~3ULL) < tables_end_) {
        last_error_ = "This file has bad frame size data.";
        return std::unexpected(Error{ErrorCode::BadFrameSizeData, last_error_});
    }

    for (TrackInfo& t : tracks_) {
        t.max_size = static_cast<uint32_t>(
            std::min<uint64_t>(t.max_size, largest_frame * kMaxSoundExpansion));
    }

    const uint32_t fps_1s =
        std::max<uint32_t>(1u, (frame_rate_ + (frame_rate_div_ >> 1)) / frame_rate_div_);
    highest_1sec_rate_ = 0;
    highest_1sec_frame_ = 1;

    for (uint32_t i = 0; i < header_.frames; ++i) {
        const uint32_t j = std::min(header_.frames, i + fps_1s);
        const uint64_t bytes = (frame_offsets_[j] & ~3ULL) - (frame_offsets_[i] & ~3ULL);
        if (bytes > highest_1sec_rate_) {
            highest_1sec_rate_ = static_cast<uint32_t>(std::min<uint64_t>(bytes, 0xFFFFFFFFULL));
            highest_1sec_frame_ = i + 1u;
        }
    }

    // 5. Configure I/O Ring Buffer & Compressed Frame Scratch Buffer.
    const uint64_t req_io = (options.io_buffer_size > 0)
        ? static_cast<uint64_t>(options.io_buffer_size)
        : std::max<uint64_t>(largest_frame * 2u, 0x41000u);
    const uint64_t io_buf_bytes = io_->get_buffer_size(req_io);

    if (io_buf_bytes > 0) {
        io_ring_storage_.resize(static_cast<size_t>(io_buf_bytes));
        const uint32_t sim =
            (options.simulate_kbps > 0) ? static_cast<uint32_t>(options.simulate_kbps) : 0u;
        io_->set_info(io_ring_storage_.data(), io_buf_bytes, total_file_size_, sim);
    }

    if ((open_flags_ & flag_u32(OpenFlags::WillLoop)) != 0) {
        if (auto* fio = dynamic_cast<FileIO*>(io_.get())) {
            fio->set_will_loop(true, frame_offsets_[0] & ~3ULL);
        }
    }
    comp_frame_buf_.resize(static_cast<size_t>(largest_frame) + 256u);

    // 6. Initialize Video Slicing / Bundle Context.
    if (is_bink2()) {
        bink2_setup_slices(header_.marker, open_flags_, width_, height_, slices_);
        bink2_ctx_.row_limits = bink2_read_row_limits(
            opt_extra_header_,
            slices_.slice_count,
            (header_.flags & flag_u32(OpenFlags::Alpha)) != 0,
            (header_.flags & flag_u32(OpenFlags::Hdr)) != 0);
    } else {
        slices_.slice_count = 1;
        slices_.slice_pitch = 0;
        slices_.slices[0] = (height_ + 7u) & ~7u;
        bink1_ctx_.prepare(width_);
    }

    // 7. Allocate Default CPU Frame Buffers unless suppressed by OpenFlags::NoFrameBuffers.
    if ((open_flags_ & flag_u32(OpenFlags::NoFrameBuffers)) == 0) {
        auto fb_r = allocate_frame_buffers(64);
        if (!fb_r) {
            return fb_r;
        }
    }

    // 8. Open Selected Audio Tracks.
    if (!tracks_.empty()) {
        std::vector<uint32_t> wanted;

        if ((open_flags_ & flag_u32(OpenFlags::SoundTrack)) != 0) {
            for (int32_t tid : options.track_ids) {
                wanted.push_back(static_cast<uint32_t>(tid));
            }
        } else {
            wanted = {tracks_[0].track_id};
        }

        for (uint32_t tid : wanted) {
            auto it = std::find_if(tracks_.begin(), tracks_.end(), [tid](const TrackInfo& t) {
                return t.valid && t.track_id == tid;
            });
            if (it == tracks_.end()) {
                continue;
            }

            ActiveAudioTrack at;
            at.track_index = it->index;
            at.info = *it;

            if ((it->audio_flags & audio_flags::kDCT) != 0) {
                auto a_r = at.decoder.open(it->frequency, it->channels, it->audio_flags);
                if (!a_r) {
                    continue;
                }
                const size_t ring_sz = std::max<size_t>(
                    65536u,
                    (((5u * static_cast<size_t>(it->max_size)) >> 2) + 255u) & ~size_t{255});
                at.ring.init(ring_sz);

                if (sound_factory) {
                    at.backend = sound_factory(it->frequency, it->channels, it->audio_flags);
                } else {
                    at.backend = std::make_unique<SoftwareSoundBackend>(ring_sz * 2u);
                }

                if (at.backend) {
                    uint32_t play_freq = it->frequency;
                    if (frame_rate_ != file_frame_rate_
                        || frame_rate_div_ != file_frame_rate_div_) {
                        const double scale = (static_cast<double>(frame_rate_) / frame_rate_div_)
                            / (static_cast<double>(file_frame_rate_) / file_frame_rate_div_);
                        play_freq = std::clamp<uint32_t>(
                            static_cast<uint32_t>(std::llround(play_freq * scale)),
                            1000u,
                            256000u);
                    }
                    at.backend->open(play_freq, it->channels, it->audio_flags);
                }

                active_tracks_.push_back(std::move(at));
            }
        }
    }

    // 9. Timing & Initial Position.
    two_frames_time_ms_ =
        frame_rate_ ? static_cast<uint32_t>((2000ULL * frame_rate_div_) / frame_rate_) : 2000u;
    open_time_ms_ = timer_read_ms();
    last_resync_time_ms_ = open_time_ms_;
    total_open_ms_ = open_time_ms_ - t0;

    seek_to_frame_internal(1);

    return {};
}

// ============================================================================
// Frame Buffer & GPU Data Buffer Management
// ============================================================================

bool BinkDecoder::is_keyframe(uint32_t frame_1based) const noexcept {
    if (frame_1based < 1 || frame_1based > header_.frames) {
        return false;
    }

    return (frame_offsets_[frame_1based - 1] & 1ULL) != 0;
}

FrameBuffers BinkDecoder::get_frame_buffers_info() const noexcept {
    FrameBuffers fb{};
    fb.total_frames =
        (header_.frames == 1) ? 1 : ((open_flags_ & flag_u32(OpenFlags::TripleBuffering)) ? 3 : 2);
    fb.frame_num = 0;

    if (is_bink2()) {
        fb.ya_width = align_up(width_, 32u);
        fb.ya_height = align_up(height_, 16u);
        fb.crcb_width = fb.ya_width >> 1;
        fb.crcb_height = fb.ya_height >> 1;
    } else {
        fb.ya_width = align_up(width_, 8u);
        fb.ya_height = align_up(height_, 8u);
        fb.crcb_width = align_up((width_ + 1u) >> 1, 8u);
        fb.crcb_height = align_up((height_ + 1u) >> 1, 8u);
    }

    for (int32_t i = 0; i < fb.total_frames; ++i) {
        auto& f = fb.frames[static_cast<size_t>(i)];
        f.y.allocate = 1;
        f.y.width = fb.ya_width;
        f.y.height = fb.ya_height;
        f.cr.allocate = 1;
        f.cr.width = fb.crcb_width;
        f.cr.height = fb.crcb_height;
        f.cb.allocate = 1;
        f.cb.width = fb.crcb_width;
        f.cb.height = fb.crcb_height;
        if (has_alpha()) {
            f.alpha.allocate = 1;
            f.alpha.width = fb.ya_width;
            f.alpha.height = fb.ya_height;
        }
        if (has_hdr()) {
            f.hdr.allocate = 1;
            f.hdr.width = fb.ya_width;
            f.hdr.height = fb.ya_height;
        }
    }

    return fb;
}

Expected<void> BinkDecoder::allocate_frame_buffers(uint32_t minimum_alignment) {
    if (gpu_buffers_ != nullptr) {
        last_error_ = "Registered CPU buffers, while you have GPU buffers registered!";
        return std::unexpected(Error{ErrorCode::GpuConflictWithCpuBuffers, last_error_});
    }

    FrameBuffers fb = get_frame_buffers_info();
    if (fb.total_frames == 3) {
        fb.total_frames = 2;
    }

    // RAD's pitches. The motion vectors of a damaged Bink 1 frame can point over
    // the right edge, and then they get what follows there: the next row.
    const uint32_t align = std::max<uint32_t>(64u, minimum_alignment);
    const auto pitch_of = [&](uint32_t width) {
        const uint32_t pitch = align_up(width, align);
        return align < 0x1000u && (pitch / align) % 2u == 0u ? pitch + align : pitch;
    };
    const uint32_t ya_pitch = is_bink2() ? pitch_of(fb.ya_width) : fb.ya_width;
    const uint32_t crcb_pitch = is_bink2() ? pitch_of(fb.crcb_width) : align_up(fb.crcb_width, 16u);

    const size_t ya_bytes = static_cast<size_t>(
        align_up(static_cast<uint64_t>(ya_pitch) * fb.ya_height, static_cast<uint64_t>(align)));
    const size_t crcb_bytes = static_cast<size_t>(
        align_up(static_cast<uint64_t>(crcb_pitch) * fb.crcb_height, static_cast<uint64_t>(align)));

    const size_t per_frame =
        ya_bytes + 2u * crcb_bytes + (has_alpha() ? ya_bytes : 0u) + (has_hdr() ? ya_bytes : 0u);
    const size_t total_bytes = per_frame * static_cast<size_t>(fb.total_frames) + align;

    owned_fb_storage_.assign(total_bytes, 0);
    uintptr_t addr = reinterpret_cast<uintptr_t>(owned_fb_storage_.data());
    uint8_t* ptr = reinterpret_cast<uint8_t*>(
        align_up(static_cast<uint64_t>(addr), static_cast<uint64_t>(align)));

    for (int32_t i = 0; i < fb.total_frames; ++i) {
        auto& f = fb.frames[static_cast<size_t>(i)];
        f.y.buffer = ptr;
        f.y.pitch = ya_pitch;
        ptr += ya_bytes;
        f.cr.buffer = ptr;
        f.cr.pitch = crcb_pitch;
        ptr += crcb_bytes;
        f.cb.buffer = ptr;
        f.cb.pitch = crcb_pitch;
        ptr += crcb_bytes;
        if (has_alpha()) {
            f.alpha.buffer = ptr;
            f.alpha.pitch = ya_pitch;
            ptr += ya_bytes;
        }
        if (has_hdr()) {
            f.hdr.buffer = ptr;
            f.hdr.pitch = ya_pitch;
            ptr += ya_bytes;
        }

        if (exact_errors_) {
            continue;
        }
        // Opaque black until there is a frame.
        std::memset(f.cr.buffer, 128, static_cast<size_t>(crcb_pitch) * fb.crcb_height);
        std::memset(f.cb.buffer, 128, static_cast<size_t>(crcb_pitch) * fb.crcb_height);
        if (has_alpha()) {
            std::memset(f.alpha.buffer, 255, static_cast<size_t>(ya_pitch) * fb.ya_height);
        }
    }

    frame_buffers_ = fb;
    cpu_buffers_registered_ = true;

    return {};
}

Expected<void> BinkDecoder::register_frame_buffers(const FrameBuffers& external_fb) {
    if (gpu_buffers_ != nullptr) {
        last_error_ = "Registered CPU buffers, while you have GPU buffers registered!";
        return std::unexpected(Error{ErrorCode::GpuConflictWithCpuBuffers, last_error_});
    }

    owned_fb_storage_.clear();
    frame_buffers_ = external_fb;
    cpu_buffers_registered_ = true;

    return {};
}

Expected<GPUDataBuffers> BinkDecoder::get_gpu_data_buffers_info() const {
    if (!is_binkv22_or_later(header_.marker)) {
        return std::unexpected(
            Error{
                ErrorCode::GpuRequiresBink22,
                "BinkGPU is only supported for Bink 2.2 and later files."});
    }

    GPUDataBuffers g{};
    g.buffer_width = align_up(width_, 32u);
    g.buffer_height = align_up(height_, 16u);
    g.scan_order_table = detail::kBink2ZigzagScan.data();
    const uint32_t sb_cols = g.buffer_width >> 5;
    const uint32_t sb_rows = (g.buffer_height + 31u) >> 5;
    const uint32_t blocks32 = sb_cols * sb_rows;

    g.ac_buf_size[0] = 2184u * blocks32;
    g.ac_buf_size[1] = 552u * blocks32;
    g.ac_buf_size[2] = 552u * blocks32;
    g.ac_buf_size[3] = has_alpha() ? (2184u * blocks32) : 0u;
    g.ac_buf_size[4] = has_hdr() ? (2184u * blocks32) : 0u;

    return g;
}

Expected<void> BinkDecoder::register_gpu_data_buffers(GPUDataBuffers* gpu_bufs) {
    if (!is_binkv22_or_later(header_.marker)) {
        last_error_ = "BinkGPU is only supported for Bink 2.2 and later files.";
        return std::unexpected(Error{ErrorCode::GpuRequiresBink22, last_error_});
    }
    if (cpu_buffers_registered_) {
        last_error_ = "Registered GPU buffers, while you have CPU buffers registered!";
        return std::unexpected(Error{ErrorCode::GpuConflictWithCpuBuffers, last_error_});
    }

    gpu_buffers_ = gpu_bufs;

    return {};
}

const FramePlaneSet& BinkDecoder::active_frame_planes() const noexcept {
    return frame_buffers_.active_frame();
}

}  // namespace bink2
