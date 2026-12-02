#include "bink2/decoder.hpp"
#include "bink2/cpu_features.hpp"
#include "bink2/memory.hpp"
#include "bink2_tables.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace bink2 {

namespace {

constexpr uint32_t kMaxInternalFrames = 1'000'000u;
constexpr uint32_t kMaxWidthHeight    = 32767u;
constexpr uint32_t kMaxAudioTracks    = 256u;
constexpr uint64_t kMaxSingleFrameSz  = 0x10000000ULL; // 256 MiB

constexpr std::array<uint8_t, 16> kBinkLogoStub = {
    'B', 'I', 'N', 'K', '2', 'D', 'E', 'C', ' ', 'C', '+', '+', '2', '3', 0, 0
};

[[nodiscard]] constexpr uint32_t flag_u32(OpenFlags f) noexcept {
    return static_cast<uint32_t>(f);
}

} // namespace

// ============================================================================
// AudioTrackStream
// ============================================================================

uint32_t AudioTrackStream::decode_current_frame(std::span<uint8_t> dst) {
    if (!is_open() || owner_ == nullptr || owner_->current_frame_view_.empty()) return 0;
    const auto chunk = owner_->extract_track_chunk(owner_->current_frame_view_, info_.index);
    if (chunk.size() < 4) return 0;
    uint32_t unpacked_bytes = 0;
    std::memcpy(&unpacked_bytes, chunk.data(), sizeof(uint32_t));
    if (unpacked_bytes == 0) return 0;
    ring_.reset();
    (void)decoder_.decode_chunk(chunk, ring_, false);
    const size_t want = std::min<size_t>(dst.size(), unpacked_bytes);
    return static_cast<uint32_t>(ring_.read(dst.subspan(0, want)));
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
        if (at.backend) at.backend->close();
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
    if (!r) return std::unexpected(r.error());

    auto dec = std::unique_ptr<BinkDecoder>(new BinkDecoder());
    auto init_r = dec->initialize_from_io(std::move(file_io), options, std::move(sound_factory));
    if (!init_r) return std::unexpected(init_r.error());
    return dec;
}

Expected<std::unique_ptr<BinkDecoder>> BinkDecoder::open_from_memory(
    std::span<const uint8_t> data,
    const OpenOptions& options,
    SoundBackendFactory sound_factory) {
    if (options.file_offset > data.size()) {
        return std::unexpected(Error{ErrorCode::InvalidArgument, "File offset exceeds memory buffer size."});
    }
    auto mem_io = std::make_unique<MemoryIO>(data, options.file_offset);
    auto dec = std::unique_ptr<BinkDecoder>(new BinkDecoder());
    auto init_r = dec->initialize_from_io(std::move(mem_io), options, std::move(sound_factory));
    if (!init_r) return std::unexpected(init_r.error());
    return dec;
}

Expected<void> BinkDecoder::initialize_from_io(std::unique_ptr<IBinkIO> io,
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

    auto read_u32 = [&](size_t off) noexcept -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, raw_hdr + off, 4);
        return v;
    };

    header_.marker             = read_u32(0);
    header_.file_size          = read_u32(4);
    header_.frames             = read_u32(8);
    header_.largest_frame_size = read_u32(12);
    header_.internal_frames    = read_u32(16);
    int32_t raw_w              = static_cast<int32_t>(read_u32(20));
    int32_t raw_h              = static_cast<int32_t>(read_u32(24));
    header_.frame_rate         = read_u32(28);
    header_.frame_rate_div     = read_u32(32);
    header_.flags              = read_u32(36);
    header_.num_tracks         = read_u32(40) & ~0x40000000u;

    if (!is_bink(header_.marker)) {
        last_error_ = "Not a Bink file.";
        return std::unexpected(Error{ErrorCode::NotABinkFile, last_error_});
    }
    if (header_.frames == 0) {
        last_error_ = "The file doesn't contain any compressed frames yet.";
        return std::unexpected(Error{ErrorCode::NoCompressedFrames, last_error_});
    }

    if (raw_w < 0) raw_w = -raw_w;
    if (raw_h < 0) raw_h += 0x7F000000;
    header_.width  = static_cast<uint32_t>(raw_w);
    header_.height = static_cast<uint32_t>(raw_h);

    if (header_.width == 0 || header_.height == 0 ||
        header_.width > kMaxWidthHeight || header_.height > kMaxWidthHeight ||
        header_.frames > header_.internal_frames || header_.internal_frames > kMaxInternalFrames ||
        header_.frame_rate == 0 || header_.frame_rate_div == 0 ||
        header_.num_tracks > kMaxAudioTracks) {
        last_error_ = "The file has a corrupt header.";
        return std::unexpected(Error{ErrorCode::CorruptHeader, last_error_});
    }

    width_  = header_.width;
    height_ = header_.height;
    file_frame_rate_     = header_.frame_rate;
    file_frame_rate_div_ = header_.frame_rate_div;

    if (has_flag(options.open_flags, OpenFlags::FrameRate) &&
        options.force_rate > 0 && options.force_rate_div > 0) {
        frame_rate_     = static_cast<uint32_t>(options.force_rate);
        frame_rate_div_ = static_cast<uint32_t>(options.force_rate_div);
    } else {
        frame_rate_     = file_frame_rate_;
        frame_rate_div_ = file_frame_rate_div_;
    }

    // Merge OpenFlags with Header.Flags exactly as BinkOpenWithOptions specifies.
    uint32_t of = flag_u32(options.open_flags);
    of = (of & ~0x60013u) | (header_.flags & 0x60013u);
    if ((header_.flags & flag_u32(OpenFlags::Hdr)) != 0) of |= flag_u32(OpenFlags::Hdr);
    else                                                 of &= ~flag_u32(OpenFlags::Hdr);
    if ((header_.flags & flag_u32(OpenFlags::Alpha)) == 0) {
        of &= ~flag_u32(OpenFlags::Alpha);
    }
    if (is_binkv1_old_format(header_.marker)) {
        of |= flag_u32(OpenFlags::OldFrameFormat);
    }
    if ((of & flag_u32(OpenFlags::Gpu)) != 0) {
        of = (of & ~(flag_u32(OpenFlags::Gpu) | flag_u32(OpenFlags::NoFrameBuffers))) |
             flag_u32(OpenFlags::NoFrameBuffers);
    }
    open_flags_ = of;

    // 2. Extended Header (KB2i..KB2n and BIKk) & Colorspace Setup.
    size_t hdr_cursor = 44;
    const bool has_ext_hdr = is_binkv23d_or_later(header_.marker) || is_binkv11_or_later_but_not_v2(header_.marker);

    colorspace_ = (open_flags_ & flag_u32(OpenFlags::YCrCbNew)) ? kColorSpaceNewYCrCb : kColorSpaceOldBT601;
    if (is_binkv1_flipped_rb_chroma(header_.marker)) {
        for (int i = 0; i < 4; ++i) std::swap(colorspace_[i], colorspace_[4 + i]);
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
        if (io_->read_header(static_cast<int64_t>(hdr_cursor), opt_buf.data(), opt_bytes) != opt_bytes) {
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
                colorspace_[i] = (i < 5) ? (static_cast<float>(v) * (1.0f / 32767.0f)) : static_cast<float>(v);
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
            uint32_t max_sz = 0, ttype = 0, tid = 0;
            std::memcpy(&max_sz, tbuf.data() + (0 * nt + i) * 4u, 4);
            std::memcpy(&ttype,  tbuf.data() + (1 * nt + i) * 4u, 4);
            std::memcpy(&tid,    tbuf.data() + (2 * nt + i) * 4u, 4);

            TrackInfo& ti = tracks_[i];
            ti.index     = i;
            ti.max_size  = max_sz;
            ti.raw_type  = ttype;
            ti.track_id  = tid;
            ti.frequency = ttype & 0xFFFFu;
            ti.channels  = (ttype & 0x20000000u) ? 2u : 1u;
            ti.valid     = ((ttype & 0x90000000u) != 0) && ti.frequency > 0;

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
    if (io_->read_header(static_cast<int64_t>(hdr_cursor), raw_offsets.data(), off_bytes) != off_bytes) {
        last_error_ = "Error reading Bink header.";
        return std::unexpected(Error{ErrorCode::IOError, last_error_});
    }

    frame_offsets_.resize(static_cast<size_t>(header_.frames) + 1u);
    uint64_t high = 0;
    uint32_t all_keys = 1;
    for (uint32_t i = 0; i < header_.frames; ++i) {
        const uint64_t cur = raw_offsets[i];
        const uint64_t nxt = raw_offsets[i + 1];
        all_keys &= static_cast<uint32_t>(cur & 1u);
        frame_offsets_[i] = cur + high;
        const int64_t delta = static_cast<int64_t>(nxt & ~3ULL) - static_cast<int64_t>(cur & ~3ULL);
        if (delta > static_cast<int64_t>(kMaxSingleFrameSz)) {
            last_error_ = "This file has bad frame size data.";
            return std::unexpected(Error{ErrorCode::BadFrameSizeData, last_error_});
        }
        if (delta <= 0) {
            high += 0x100000000ULL;
        }
    }
    frame_offsets_[header_.frames] = static_cast<uint64_t>(raw_offsets[header_.frames]) + high;
    all_keyframes_   = (all_keys != 0);
    total_file_size_ = static_cast<uint64_t>(header_.file_size) + 8u + high;

    const uint32_t fps_1s = std::max<uint32_t>(
        1u, (frame_rate_ + (frame_rate_div_ >> 1)) / frame_rate_div_);
    highest_1sec_rate_  = 0;
    highest_1sec_frame_ = 1;
    for (uint32_t i = 0; i < header_.frames; ++i) {
        const uint32_t j = std::min(header_.frames, i + fps_1s);
        const uint64_t bytes = (frame_offsets_[j] & ~3ULL) - (frame_offsets_[i] & ~3ULL);
        if (bytes > highest_1sec_rate_) {
            highest_1sec_rate_  = static_cast<uint32_t>(std::min<uint64_t>(bytes, 0xFFFFFFFFULL));
            highest_1sec_frame_ = i + 1u;
        }
    }

    // 5. Configure I/O Ring Buffer & Compressed Frame Scratch Buffer.
    const uint64_t req_io = (options.io_buffer_size > 0)
        ? static_cast<uint64_t>(options.io_buffer_size)
        : std::max<uint64_t>(static_cast<uint64_t>(header_.largest_frame_size) * 2u, 0x41000u);
    const uint64_t io_buf_bytes = io_->get_buffer_size(req_io);
    if (io_buf_bytes > 0) {
        io_ring_storage_.resize(static_cast<size_t>(io_buf_bytes));
        const uint32_t sim = (options.simulate_kbps > 0) ? static_cast<uint32_t>(options.simulate_kbps) : 0u;
        io_->set_info(io_ring_storage_.data(), io_buf_bytes, total_file_size_, sim);
    }
    if ((open_flags_ & flag_u32(OpenFlags::WillLoop)) != 0) {
        if (auto* fio = dynamic_cast<FileIO*>(io_.get())) {
            fio->set_will_loop(true, frame_offsets_[0] & ~3ULL);
        }
    }
    comp_frame_buf_.resize(static_cast<size_t>(header_.largest_frame_size) + 256u);

    // 6. Initialize Video Slicing / Bundle Context.
    if (is_bink2()) {
        bink2_setup_slices(header_.marker, open_flags_, width_, height_, slices_);
    } else {
        slices_.slice_count = 1;
        slices_.slice_pitch = 0;
        slices_.slices[0]   = (height_ + 7u) & ~7u;
        bink1_ctx_.prepare(width_);
    }

    // 7. Allocate Default CPU Frame Buffers unless suppressed by OpenFlags::NoFrameBuffers.
    if ((open_flags_ & flag_u32(OpenFlags::NoFrameBuffers)) == 0) {
        auto fb_r = allocate_frame_buffers(64);
        if (!fb_r) return fb_r;
    }

    // 8. Open Selected Audio Tracks.
    if (!tracks_.empty()) {
        std::vector<uint32_t> wanted;
        if ((open_flags_ & flag_u32(OpenFlags::SoundTrack)) != 0) {
            for (int32_t tid : options.track_ids) wanted.push_back(static_cast<uint32_t>(tid));
        } else {
            wanted = {tracks_[0].track_id};
        }

        for (uint32_t tid : wanted) {
            auto it = std::find_if(tracks_.begin(), tracks_.end(),
                                   [tid](const TrackInfo& t) { return t.valid && t.track_id == tid; });
            if (it == tracks_.end()) continue;

            ActiveAudioTrack at;
            at.track_index = it->index;
            at.info        = *it;
            if ((it->audio_flags & audio_flags::kDCT) != 0) {
                auto a_r = at.decoder.open(it->frequency, it->channels, it->audio_flags);
                if (!a_r) continue;
                const size_t ring_sz = std::max<size_t>(
                    65536u, (((5u * static_cast<size_t>(it->max_size)) >> 2) + 255u) & ~size_t{255});
                at.ring.init(ring_sz);
                if (sound_factory) {
                    at.backend = sound_factory(it->frequency, it->channels, it->audio_flags);
                } else {
                    at.backend = std::make_unique<SoftwareSoundBackend>(ring_sz * 2u);
                }
                if (at.backend) {
                    uint32_t play_freq = it->frequency;
                    if (frame_rate_ != file_frame_rate_ || frame_rate_div_ != file_frame_rate_div_) {
                        const double scale = (static_cast<double>(frame_rate_) / frame_rate_div_) /
                                             (static_cast<double>(file_frame_rate_) / file_frame_rate_div_);
                        play_freq = std::clamp<uint32_t>(static_cast<uint32_t>(std::llround(play_freq * scale)), 1000u, 256000u);
                    }
                    at.backend->open(play_freq, it->channels, it->audio_flags);
                }
                active_tracks_.push_back(std::move(at));
            }
        }
    }

    // 9. Timing & Initial Position.
    two_frames_time_ms_  = frame_rate_
        ? static_cast<uint32_t>((2000ULL * frame_rate_div_) / frame_rate_)
        : 2000u;
    open_time_ms_        = timer_read_ms();
    last_resync_time_ms_ = open_time_ms_;
    total_open_ms_       = open_time_ms_ - t0;

    seek_to_frame_internal(1);
    return {};
}

// ============================================================================
// Frame Buffer & GPU Data Buffer Management
// ============================================================================

bool BinkDecoder::is_keyframe(uint32_t frame_1based) const noexcept {
    if (frame_1based < 1 || frame_1based > header_.frames) return false;
    return (frame_offsets_[frame_1based - 1] & 1ULL) != 0;
}

FrameBuffers BinkDecoder::get_frame_buffers_info() const noexcept {
    FrameBuffers fb{};
    fb.total_frames = (header_.frames == 1)
        ? 1
        : ((open_flags_ & flag_u32(OpenFlags::TripleBuffering)) ? 3 : 2);
    fb.frame_num = 0;

    if (is_bink2()) {
        fb.ya_width    = align_up(width_, 32u);
        fb.ya_height   = align_up(height_, 16u);
        fb.crcb_width  = fb.ya_width >> 1;
        fb.crcb_height = fb.ya_height >> 1;
    } else {
        fb.ya_width    = align_up(width_, 8u);
        fb.ya_height   = align_up(height_, 8u);
        fb.crcb_width  = align_up((width_ + 1u) >> 1, 8u);
        fb.crcb_height = align_up((height_ + 1u) >> 1, 8u);
    }

    for (int32_t i = 0; i < fb.total_frames; ++i) {
        auto& f = fb.frames[static_cast<size_t>(i)];
        f.y.allocate  = 1; f.y.width  = fb.ya_width;    f.y.height  = fb.ya_height;
        f.cr.allocate = 1; f.cr.width = fb.crcb_width;  f.cr.height = fb.crcb_height;
        f.cb.allocate = 1; f.cb.width = fb.crcb_width;  f.cb.height = fb.crcb_height;
        if (has_alpha()) {
            f.alpha.allocate = 1; f.alpha.width = fb.ya_width; f.alpha.height = fb.ya_height;
        }
        if (has_hdr()) {
            f.hdr.allocate = 1; f.hdr.width = fb.ya_width; f.hdr.height = fb.ya_height;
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
    if (fb.total_frames == 3) fb.total_frames = 2;

    const uint32_t align      = std::max<uint32_t>(64u, minimum_alignment);
    const uint32_t ya_pitch   = align_up(fb.ya_width, align);
    const uint32_t crcb_pitch = align_up(fb.crcb_width, is_bink2() ? align : std::max<uint32_t>(16u, align));

    const size_t ya_bytes   = static_cast<size_t>(align_up(static_cast<uint64_t>(ya_pitch) * fb.ya_height, static_cast<uint64_t>(align)));
    const size_t crcb_bytes = static_cast<size_t>(align_up(static_cast<uint64_t>(crcb_pitch) * fb.crcb_height, static_cast<uint64_t>(align)));

    const size_t per_frame = ya_bytes + 2u * crcb_bytes
        + (has_alpha() ? ya_bytes : 0u)
        + (has_hdr()   ? ya_bytes : 0u);
    const size_t total_bytes = per_frame * static_cast<size_t>(fb.total_frames) + align;

    owned_fb_storage_.assign(total_bytes, 0);
    uintptr_t addr = reinterpret_cast<uintptr_t>(owned_fb_storage_.data());
    uint8_t* ptr   = reinterpret_cast<uint8_t*>(align_up(static_cast<uint64_t>(addr), static_cast<uint64_t>(align)));

    for (int32_t i = 0; i < fb.total_frames; ++i) {
        auto& f = fb.frames[static_cast<size_t>(i)];
        f.y.buffer  = ptr; f.y.pitch  = ya_pitch;   ptr += ya_bytes;
        f.cr.buffer = ptr; f.cr.pitch = crcb_pitch; ptr += crcb_bytes;
        f.cb.buffer = ptr; f.cb.pitch = crcb_pitch; ptr += crcb_bytes;
        std::memset(f.cr.buffer, 128, static_cast<size_t>(crcb_pitch) * fb.crcb_height);
        std::memset(f.cb.buffer, 128, static_cast<size_t>(crcb_pitch) * fb.crcb_height);
        if (has_alpha()) {
            f.alpha.buffer = ptr; f.alpha.pitch = ya_pitch;
            std::memset(f.alpha.buffer, 255, static_cast<size_t>(ya_pitch) * fb.ya_height);
            ptr += ya_bytes;
        }
        if (has_hdr()) {
            f.hdr.buffer = ptr; f.hdr.pitch = ya_pitch; ptr += ya_bytes;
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
        return std::unexpected(Error{ErrorCode::GpuRequiresBink22,
                                     "BinkGPU is only supported for Bink 2.2 and later files."});
    }
    GPUDataBuffers g{};
    g.buffer_width     = align_up(width_, 32u);
    g.buffer_height    = align_up(height_, 16u);
    g.scan_order_table = detail::kBink2ZigzagScan.data();
    const uint32_t sb_cols  = g.buffer_width >> 5;
    const uint32_t sb_rows  = (g.buffer_height + 31u) >> 5;
    const uint32_t blocks32 = sb_cols * sb_rows;
    g.ac_buf_size[0] = 2184u * blocks32;
    g.ac_buf_size[1] = 552u  * blocks32;
    g.ac_buf_size[2] = 552u  * blocks32;
    g.ac_buf_size[3] = has_alpha() ? (2184u * blocks32) : 0u;
    g.ac_buf_size[4] = has_hdr()   ? (2184u * blocks32) : 0u;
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

// ============================================================================
// I/O & Audio Packet Extraction
// ============================================================================

void BinkDecoder::seek_to_frame_internal(uint32_t frame_1based) noexcept {
    frame_num_ = std::clamp(frame_1based, 1u, header_.frames);
    need_io_   = true;
    if (frame_num_ == 1) {
        const uint32_t now = timer_read_ms();
        if (now - last_resync_time_ms_ > 300'000u) {
            do_resync_ = true;
            last_resync_time_ms_ = now;
        }
    }
}

Expected<void> BinkDecoder::load_current_frame_bytes() {
    if (!need_io_ && loaded_frame_num_ == frame_num_) return {};

    const uint32_t idx  = frame_num_ - 1u;
    const uint64_t off  = frame_offsets_[idx] & ~3ULL;
    const uint64_t next = frame_offsets_[idx + 1] & ~3ULL;
    const size_t   sz   = (next > off) ? static_cast<size_t>(next - off) : 0u;

    if (sz == 0) {
        current_frame_view_ = {};
        loaded_frame_num_   = frame_num_;
        need_io_            = false;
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
        if (comp_frame_buf_.size() < sz + 16u) comp_frame_buf_.resize(sz + 16u);
        const uint64_t got = io_->read_frame(frame_num_, static_cast<int64_t>(off), comp_frame_buf_.data(), sz);
        if (got < sz) {
            read_error_ = true;
            last_error_ = "Error reading file.";
            return std::unexpected(Error{ErrorCode::IOError, last_error_});
        }
        std::memset(comp_frame_buf_.data() + sz, 0, 16);
        current_frame_view_ = std::span<const uint8_t>(comp_frame_buf_.data(), sz);
    }
    total_io_ms_ += timer_read_ms() - t0;

    loaded_frame_num_ = frame_num_;
    need_io_          = false;
    return {};
}

std::span<const uint8_t> BinkDecoder::extract_track_chunk(std::span<const uint8_t> frame_bytes,
                                                          uint32_t target_track_index) const noexcept {
    size_t pos = 0;
    for (uint32_t t = 0; t < header_.num_tracks; ++t) {
        if (pos + 4 > frame_bytes.size()) return {};
        uint32_t chunk_len = 0;
        std::memcpy(&chunk_len, frame_bytes.data() + pos, 4);
        pos += 4;
        if (pos + chunk_len > frame_bytes.size()) return {};
        if (t == target_track_index) {
            return frame_bytes.subspan(pos, chunk_len);
        }
        pos += chunk_len;
    }
    return {};
}

void BinkDecoder::decode_audio_tracks_for_current_frame(std::span<const uint8_t> frame_bytes,
                                                        size_t& video_offset) {
    const uint32_t t0 = timer_read_ms();
    size_t pos = 0;
    for (uint32_t t = 0; t < header_.num_tracks; ++t) {
        if (pos + 4 > frame_bytes.size()) break;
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
                    (void)at.decoder.decode_chunk(chunk, at.ring, true);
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
        frame_buffers_.frame_num = (frame_buffers_.frame_num + 1u < tf)
            ? (frame_buffers_.frame_num + 1u)
            : 0u;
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
        return std::unexpected(Error{ErrorCode::AsyncAlreadyInProgress,
                                     "There is already an async decompression in progress on this HBINK."});
    }

    if (do_resync_) {
        do_resync_ = false;
        (void)set_sound_on_off(false);
        start_sync_time_ms_ = 0;
        (void)set_sound_on_off(true);
    }

    auto io_r = load_current_frame_bytes();
    if (!io_r) return io_r;

    if (start_sync_time_ms_ == 0) {
        start_sync_time_ms_ = timer_read_ms();
        start_sync_frame_   = played_frames_;
    }

    size_t video_off = 0;
    decode_audio_tracks_for_current_frame(current_frame_view_, video_off);

    const uint32_t t0 = timer_read_ms();
    if (video_on_ && video_off < current_frame_view_.size()) {
        const auto video_pkt = current_frame_view_.subspan(video_off);
        const bool key = is_keyframe(frame_num_);

        if (is_bink2()) {
            if (gpu_buffers_ != nullptr) {
                auto bg = bink2_gpu_begin_frame(*gpu_buffers_, video_pkt, slices_, has_alpha(), has_hdr());
                if (!bg) return bg;
                auto dg = bink2_gpu_decode_slices(*gpu_buffers_, video_pkt, slices_,
                                                  0, slices_.slice_count, key, has_alpha(), has_hdr());
                if (!dg) return dg;
            } else if (cpu_buffers_registered_) {
                const uint32_t tf       = static_cast<uint32_t>(frame_buffers_.total_frames);
                const uint32_t prev_idx = frame_buffers_.frame_num;
                const uint32_t dst_idx  = (prev_idx + 1u < tf) ? (prev_idx + 1u) : 0u;
                auto r = bink2_decode_frame(bink2_ctx_, video_pkt, slices_, key,
                                            frame_buffers_.ya_width, frame_buffers_.ya_height,
                                            has_alpha(), has_hdr(),
                                            frame_buffers_.frames[dst_idx],
                                            frame_buffers_.frames[prev_idx]);
                if (!r) return r;
            }
        } else if (cpu_buffers_registered_) {
            const uint32_t tf       = static_cast<uint32_t>(frame_buffers_.total_frames);
            const uint32_t prev_idx = frame_buffers_.frame_num;
            const uint32_t dst_idx  = (prev_idx + 1u < tf) ? (prev_idx + 1u) : 0u;
            auto r = bink1_decode_frame(bink1_ctx_, video_pkt, header_.marker, header_.flags, open_flags_,
                                        frame_buffers_.frames[dst_idx], frame_buffers_.frames[prev_idx]);
            if (!r) return std::unexpected(r.error());
        }
    }

    const uint32_t dec_ms = timer_read_ms() - t0;
    total_decode_ms_ += dec_ms;
    advance_frame_index();

    realtime_history_.push_back(FrameTimingSample{
        static_cast<uint32_t>(current_frame_view_.size()), dec_ms, 0, 0, 0
    });
    if (realtime_history_.size() > 128) realtime_history_.pop_front();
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
        return std::unexpected(Error{ErrorCode::AsyncAlreadyInProgress,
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
    if (!io_r) return io_r;

    if (start_sync_time_ms_ == 0) {
        start_sync_time_ms_ = timer_read_ms();
        start_sync_frame_   = played_frames_;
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
    const uint32_t tf       = static_cast<uint32_t>(std::max(1, frame_buffers_.total_frames));
    const uint32_t prev_idx = frame_buffers_.frame_num;
    const uint32_t dst_idx  = (prev_idx + 1u < tf) ? (prev_idx + 1u) : 0u;

    if (is_bink2()) {
        std::atomic_ref<uint32_t>(slices_.slice_inc).store(0, std::memory_order_release);
        const bool is_gpu = (gpu_buffers_ != nullptr);
        if (is_gpu) {
            auto bg = bink2_gpu_begin_frame(*gpu_buffers_, video_pkt, slices_, has_alpha(), has_hdr());
            if (!bg) return bg;
        } else if (cpu_buffers_registered_) {
            auto bg = bink2_begin_frame(bink2_ctx_, video_pkt, slices_,
                                        frame_buffers_.ya_width, frame_buffers_.ya_height,
                                        has_alpha(), has_hdr());
            if (!bg) return bg;
        }

        const uint32_t n_workers = static_cast<uint32_t>(std::min<size_t>(threads.size(), slices_.slice_count));
        const bool is_split = (n_workers > 1 && slices_.slice_count > 1);

        batch->on_finish = [this, is_gpu, is_split, dst_idx, t0]() {
            if (!is_gpu && is_split && cpu_buffers_registered_) {
                bink2_finish_split(bink2_ctx_, slices_, frame_buffers_.frames[dst_idx]);
            }
            total_decode_ms_ += timer_read_ms() - t0;
            advance_frame_index();
        };

        for (uint32_t w = 0; w < n_workers; ++w) {
            const uint32_t packed = bink2_get_slice_range(slices_, 1, n_workers);
            if (packed == 0) break;
            const uint32_t first_s = packed & 0xFu;
            const uint32_t cnt_s   = packed >> 4;

            auto sub_r = pool.submit(threads[w], batch, [=, this]() {
                if (is_gpu) {
                    auto r = bink2_gpu_decode_slices(*gpu_buffers_, video_pkt, slices_,
                                                     first_s, cnt_s, key, has_alpha(), has_hdr());
                    if (!r) batch->mark_failed(r.error());
                } else if (cpu_buffers_registered_) {
                    auto r = bink2_decode_slices(bink2_ctx_, video_pkt, slices_,
                                                 first_s, cnt_s, key, is_split,
                                                 frame_buffers_.frames[dst_idx],
                                                 frame_buffers_.frames[prev_idx]);
                    if (!r) batch->mark_failed(r.error());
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
            auto r = bink1_decode_frame(bink1_ctx_, video_pkt, header_.marker, header_.flags, open_flags_,
                                        frame_buffers_.frames[dst_idx], frame_buffers_.frames[prev_idx]);
            if (!r) batch->mark_failed(r.error());
        });
        if (!sub_r) return sub_r;
    }

    active_async_batch_ = std::move(batch);
    return {};
}

Expected<bool> BinkDecoder::do_frame_async_wait(int32_t timeout_us) {
    if (!active_async_batch_) return true;
    const bool done = active_async_batch_->wait(timeout_us);
    if (!done) return false;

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

// ============================================================================
// Keyframes & Seeking (`BinkGetKeyFrame`, `BinkGoto`)
// ============================================================================

uint32_t BinkDecoder::get_key_frame(uint32_t frame, KeyFrameFlags flags) const noexcept {
    frame = std::clamp(frame, 1u, header_.frames);
    if (all_keyframes_) return frame;

    auto find_prev = [&](uint32_t f) noexcept -> uint32_t {
        for (uint32_t i = f; i >= 1; --i) {
            if (is_keyframe(i)) return i;
        }
        return 1u;
    };
    auto find_next = [&](uint32_t f) noexcept -> uint32_t {
        for (uint32_t i = f; i <= header_.frames; ++i) {
            if (is_keyframe(i)) return i;
        }
        return 0u;
    };

    const uint32_t mode = static_cast<uint32_t>(flags) & 3u;
    if (mode == 0) return find_prev(frame);
    if (mode == 1) {
        const uint32_t nxt = find_next(frame);
        return (nxt != 0) ? nxt : find_prev(frame);
    }
    if (mode == 2) {
        const uint32_t prv = find_prev(frame);
        const uint32_t nxt = find_next(frame);
        if (nxt == 0) return prv;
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
        1u, (file_frame_rate_ + file_frame_rate_div_ - 1u) / file_frame_rate_div_);
    const uint32_t preroll = ((raw_flags & 2u) != 0)
        ? frame
        : (frame > fps_ceil ? (frame - fps_ceil) : 1u);
    const uint32_t key = ((raw_flags & 1u) != 0)
        ? frame
        : get_key_frame(frame, KeyFrameFlags::Previous);

    const uint32_t start = std::min(key, preroll);
    const bool saved_video = video_on_;
    const bool saved_sound = sound_on_;

    if (start < key) video_on_ = false;
    (void)set_sound_on_off(false);

    seek_to_frame_internal(start);
    while (frame_num_ < frame) {
        if (frame_num_ == key) video_on_ = saved_video;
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
    if (start_sync_time_ms_ == 0 || frame_rate_ == 0) return 0;
    const uint32_t delta_frames = played_frames_ - start_sync_frame_;
    const uint32_t base_ms = static_cast<uint32_t>(
        (1000ULL * frame_rate_div_ * delta_frames) / frame_rate_);
    const uint32_t target_ms = static_cast<uint32_t>(
        (static_cast<uint64_t>(video_scale_) * base_ms) >> 16);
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
    if (frame_num_ + 2u >= header_.frames) return false;
    if (paused_ || read_error_ || active_tracks_.empty() || start_sync_time_ms_ == 0) {
        return false;
    }
    const int32_t late = compute_lateness_ms();
    if (late <= static_cast<int32_t>(two_frames_time_ms_)) {
        skipped_in_a_row_ = 0;
        return false;
    }
    if (late > 725) very_delayed_ = true;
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
        if (at.backend) (void)at.backend->pause(paused);
    }
    if (!paused_) start_sync_time_ms_ = 0;
    return paused_;
}

bool BinkDecoder::set_video_on_off(bool on) noexcept {
    video_on_ = on;
    return video_on_;
}

bool BinkDecoder::set_sound_on_off(bool on) noexcept {
    sound_on_ = on;
    for (auto& at : active_tracks_) {
        if (at.backend) (void)at.backend->set_on_off(on);
    }
    return sound_on_;
}

void BinkDecoder::set_volume(uint32_t track_id, int32_t volume) noexcept {
    for (auto& at : active_tracks_) {
        if (at.info.track_id == track_id && at.backend) at.backend->set_volume(volume);
    }
}

void BinkDecoder::set_pan(uint32_t track_id, int32_t pan) noexcept {
    for (auto& at : active_tracks_) {
        if (at.info.track_id == track_id && at.backend) at.backend->set_pan(pan);
    }
}

void BinkDecoder::set_speaker_volumes(uint32_t track_id, std::span<const uint32_t> volumes) noexcept {
    for (auto& at : active_tracks_) {
        if (at.info.track_id == track_id && at.backend) at.backend->set_speaker_volumes(volumes);
    }
}

void BinkDecoder::set_will_loop(bool will_loop) noexcept {
    if (will_loop) open_flags_ |= flag_u32(OpenFlags::WillLoop);
    else           open_flags_ &= ~flag_u32(OpenFlags::WillLoop);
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

Expected<bool> BinkDecoder::copy_to_buffer(uint8_t* dst, int32_t dst_pitch, uint32_t dst_height,
                                           uint32_t dst_x, uint32_t dst_y,
                                           SurfaceFormat format, uint32_t copy_flags) {
    return copy_to_buffer_rect(dst, dst_pitch, dst_height, dst_x, dst_y,
                               0, 0, width_, height_, format, copy_flags);
}

Expected<bool> BinkDecoder::copy_to_buffer_rect(uint8_t* dst, int32_t dst_pitch, uint32_t dst_height,
                                                uint32_t dst_x, uint32_t dst_y,
                                                uint32_t src_x, uint32_t src_y,
                                                uint32_t src_w, uint32_t src_h,
                                                SurfaceFormat format, uint32_t copy_flags) {
    if (has_hdr()) {
        return true;
    }
    if (!cpu_buffers_registered_ || dst == nullptr) {
        return std::unexpected(Error{ErrorCode::InvalidState, "No CPU frame buffers available for blitting."});
    }

    uint32_t bflags = 0;
    if ((open_flags_ & flag_u32(OpenFlags::Grayscale)) != 0 ||
        (copy_flags & static_cast<uint32_t>(CopyFlags::Grayscale)) != 0) {
        bflags |= blit_flags::kGrayscale;
    }
    if ((copy_flags & static_cast<uint32_t>(CopyFlags::SwapCrCb)) != 0) {
        bflags |= blit_flags::kSwapCrCb;
    }

    if (!blitter_.is_initialized() || cached_blit_fmt_ != format || cached_blit_flags_ != bflags) {
        auto r = blitter_.init(format, bflags, colorspace_);
        if (!r) return std::unexpected(r.error());
        cached_blit_fmt_   = format;
        cached_blit_flags_ = bflags;
    }

    const uint32_t t0 = timer_read_ms();
    const uint32_t abs_pitch = static_cast<uint32_t>(dst_pitch < 0 ? -dst_pitch : dst_pitch);
    const uint32_t dst_w = blitter_.bytes_per_pixel() ? (abs_pitch / blitter_.bytes_per_pixel()) : width_;
    blitter_.blit_rect(active_frame_planes(), width_, height_,
                       src_x, src_y, src_w, src_h,
                       dst, dst_pitch, std::max(dst_w, dst_x + src_w), dst_height, dst_x, dst_y);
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
    stream->info_  = tracks_[track_index];
    auto r = stream->decoder_.open(stream->info_.frequency, stream->info_.channels, stream->info_.audio_flags);
    if (!r) return std::unexpected(r.error());
    stream->ring_.init(std::max<size_t>(65536u, stream->info_.max_size * 2u));
    return stream;
}

ISoundBackend* BinkDecoder::sound_backend(uint32_t playing_slot) noexcept {
    return (playing_slot < active_tracks_.size()) ? active_tracks_[playing_slot].backend.get() : nullptr;
}

const ISoundBackend* BinkDecoder::sound_backend(uint32_t playing_slot) const noexcept {
    return (playing_slot < active_tracks_.size()) ? active_tracks_[playing_slot].backend.get() : nullptr;
}

Expected<void> BinkDecoder::load_subtitles_from_file(std::string_view path) {
    auto r = subtitles_.load_from_file(path);
    if (!r) last_error_ = r.error().message;
    return r;
}

Expected<void> BinkDecoder::load_subtitles_from_memory(std::span<const uint8_t> srt_bytes) {
    auto r = subtitles_.load_from_memory(srt_bytes);
    if (!r) last_error_ = r.error().message;
    return r;
}

std::optional<SubtitleCue> BinkDecoder::current_subtitle(int32_t* overlap_index) const noexcept {
    const uint32_t cur_ms = frame_rate_
        ? static_cast<uint32_t>((1000ULL * frame_rate_div_ * (frame_num_ > 0 ? frame_num_ - 1u : 0u)) / frame_rate_)
        : 0u;
    return subtitles_.current(cur_ms, overlap_index);
}

std::optional<SubtitleCue> BinkDecoder::subtitle_by_index(uint32_t idx) const noexcept {
    return subtitles_.by_index(idx);
}

Summary BinkDecoder::get_summary() const noexcept {
    Summary s{};
    s.width                       = width_;
    s.height                      = height_;
    s.total_time_ms               = timer_read_ms() - open_time_ms_;
    s.file_frame_rate             = file_frame_rate_;
    s.file_frame_rate_div         = file_frame_rate_div_;
    s.frame_rate                  = frame_rate_;
    s.frame_rate_div              = frame_rate_div_;
    s.total_open_time_ms          = total_open_ms_;
    s.total_frames                = header_.frames;
    s.total_played_frames         = played_frames_;
    s.skipped_frames              = skipped_frames_;
    s.skipped_blits               = skipped_blits_;
    s.sound_skips                 = 0;
    s.total_blit_time_ms          = total_blit_ms_;
    s.total_read_time_ms          = total_io_ms_;
    s.total_video_decomp_time_ms  = total_decode_ms_;
    s.total_audio_decomp_time_ms  = total_sound_ms_;
    s.total_idle_read_time_ms     = io_ ? io_->idle_time_ms.load(std::memory_order_relaxed) : 0u;
    s.total_back_read_time_ms     = io_ ? io_->thread_time_ms.load(std::memory_order_relaxed) : 0u;
    s.total_read_speed            = (total_io_ms_ > 0 && io_)
        ? ((io_->bytes_read.load(std::memory_order_relaxed) * 1000ULL) / total_io_ms_)
        : 0ULL;
    if (header_.frames > 0 && frame_offsets_.size() > header_.frames) {
        const uint64_t total_data = (frame_offsets_[header_.frames] & ~3ULL) - (frame_offsets_[0] & ~3ULL);
        s.average_frame_size = static_cast<uint32_t>(total_data / header_.frames);
        s.average_data_rate  = static_cast<uint32_t>((total_data * frame_rate_) /
                                                     (static_cast<uint64_t>(header_.frames) * frame_rate_div_));
    }
    s.highest_1sec_rate   = highest_1sec_rate_;
    s.highest_1sec_frame  = highest_1sec_frame_;
    s.total_io_memory     = io_ ? io_->buf_size.load(std::memory_order_relaxed) : 0ULL;
    s.highest_io_used     = io_ ? io_->buf_high_used.load(std::memory_order_relaxed) : 0ULL;
    s.highest_mem_amount  = owned_fb_storage_.size() + comp_frame_buf_.size() + s.total_io_memory;
    return s;
}

Realtime BinkDecoder::get_realtime(uint32_t run_length) const noexcept {
    Realtime rt{};
    const uint32_t fps_1s = std::max<uint32_t>(1u, (frame_rate_ + (frame_rate_div_ >> 1)) / frame_rate_div_);
    const uint32_t n = std::clamp(run_length == 0 ? fps_1s : run_length, 1u,
                                  static_cast<uint32_t>(std::max<size_t>(1, realtime_history_.size())));
    rt.frame_num        = frame_num_;
    rt.frame_rate       = frame_rate_;
    rt.frame_rate_div   = frame_rate_div_;
    rt.frames           = static_cast<uint32_t>(std::min<size_t>(n, realtime_history_.size()));
    rt.read_buffer_size = io_ ? io_->buf_size.load(std::memory_order_relaxed) : 0ULL;
    rt.read_buffer_used = io_ ? io_->cur_buf_used.load(std::memory_order_relaxed) : 0ULL;

    uint64_t bytes = 0;
    const size_t start = realtime_history_.size() > rt.frames ? (realtime_history_.size() - rt.frames) : 0u;
    for (size_t i = start; i < realtime_history_.size(); ++i) {
        const auto& s = realtime_history_[i];
        bytes += s.frame_bytes;
        rt.frames_video_decomp_time_ms += s.decode_ms;
        rt.frames_blit_time_ms         += s.blit_ms;
        rt.frames_read_time_ms         += s.io_ms;
        rt.frames_audio_decomp_time_ms += s.sound_ms;
    }
    rt.frames_time_ms = (frame_rate_ > 0)
        ? static_cast<uint32_t>((1000ULL * frame_rate_div_ * rt.frames) / frame_rate_)
        : 0u;
    rt.frames_data_rate = (rt.frames_time_ms > 0)
        ? ((bytes * 1000ULL) / rt.frames_time_ms)
        : 0ULL;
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

} // namespace bink2
