#include "bink2/bink2.hpp"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

std::string fourcc_str(uint32_t m) {
    char s[5] = {
        static_cast<char>(m & 0xFFu),
        static_cast<char>((m >> 8) & 0xFFu),
        static_cast<char>((m >> 16) & 0xFFu),
        static_cast<char>((m >> 24) & 0xFFu),
        '\0'};

    return s;
}

bool write_ppm(const std::string& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgba) {
    std::ofstream out(path, std::ios::binary);

    if (!out) {
        return false;
    }

    out << "P6\n" << w << " " << h << "\n255\n";
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        out.write(reinterpret_cast<const char*>(&rgba[i * 4]), 3);
    }

    return static_cast<bool>(out);
}

// Streaming 16-bit PCM WAV writer (O(1) RAM regardless of stream duration).
class StreamingWavWriter {
public:
    StreamingWavWriter() = default;

    ~StreamingWavWriter() {
        close();
    }

    StreamingWavWriter(const StreamingWavWriter&) = delete;
    StreamingWavWriter& operator=(const StreamingWavWriter&) = delete;

    StreamingWavWriter(StreamingWavWriter&& o) noexcept
        : fp_(o.fp_)
        , sample_rate_(o.sample_rate_)
        , channels_(o.channels_)
        , data_bytes_(o.data_bytes_) {
        o.fp_ = nullptr;
    }

    bool open(const std::string& path, uint32_t sample_rate, uint32_t channels) {
        close();
        fp_ = std::fopen(path.c_str(), "wb");
        if (!fp_) {
            return false;
        }

        sample_rate_ = sample_rate;
        channels_ = channels;
        data_bytes_ = 0;

        return write_header(0);
    }

    bool write_pcm(const uint8_t* data, size_t bytes) {
        if (!fp_ || bytes == 0) {
            return true;
        }
        if (std::fwrite(data, 1, bytes, fp_) != bytes) {
            return false;
        }

        data_bytes_ += bytes;

        return true;
    }

    bool close() {
        if (!fp_) {
            return true;
        }

        const uint32_t clamped =
            static_cast<uint32_t>(std::min<uint64_t>(data_bytes_, 0xFFFFFF00ULL));
        bool ok = (std::fseek(fp_, 0, SEEK_SET) == 0) && write_header(clamped);

        if (std::fclose(fp_) != 0) {
            ok = false;
        }

        fp_ = nullptr;

        return ok;
    }

    [[nodiscard]] uint64_t bytes_written() const noexcept {
        return data_bytes_;
    }

private:
    bool write_header(uint32_t data_bytes) {
        const uint32_t riff_size = 36u + data_bytes;
        const uint16_t fmt_pcm = 1;
        const uint16_t ch = static_cast<uint16_t>(channels_);
        const uint32_t byte_rate = sample_rate_ * channels_ * 2u;
        const uint16_t block_aln = static_cast<uint16_t>(channels_ * 2u);
        const uint16_t bps = 16;
        const uint32_t fmt_sz = 16;

        uint8_t hdr[44];
        std::memcpy(hdr + 0, "RIFF", 4);
        std::memcpy(hdr + 4, &riff_size, 4);
        std::memcpy(hdr + 8, "WAVEfmt ", 8);
        std::memcpy(hdr + 16, &fmt_sz, 4);
        std::memcpy(hdr + 20, &fmt_pcm, 2);
        std::memcpy(hdr + 22, &ch, 2);
        std::memcpy(hdr + 24, &sample_rate_, 4);
        std::memcpy(hdr + 28, &byte_rate, 4);
        std::memcpy(hdr + 32, &block_aln, 2);
        std::memcpy(hdr + 34, &bps, 2);
        std::memcpy(hdr + 36, "data", 4);
        std::memcpy(hdr + 40, &data_bytes, 4);

        return std::fwrite(hdr, 1, sizeof(hdr), fp_) == sizeof(hdr);
    }

    std::FILE* fp_{nullptr};
    uint32_t sample_rate_{0};
    uint32_t channels_{0};
    uint64_t data_bytes_{0};
};

// Packs planar 4:2:0 Y, Cb, Cr planes into a contiguous YUV4MPEG2 frame packet ("FRAME\n" + Y +
// Cb + Cr).
void pack_y4m_frame(
    std::vector<uint8_t>& out,
    const bink2::FramePlaneSet& planes,
    uint32_t w,
    uint32_t h,
    bool swap_crcb) {
    const uint32_t w_even = (w + 1u) & ~1u;
    const uint32_t h_even = (h + 1u) & ~1u;
    const uint32_t cw = w_even >> 1;
    const uint32_t ch = h_even >> 1;
    const size_t y_bytes = static_cast<size_t>(w_even) * h_even;
    const size_t c_bytes = static_cast<size_t>(cw) * ch;

    out.resize(6u + y_bytes + 2u * c_bytes);

    uint8_t* dst = out.data();
    std::memcpy(dst, "FRAME\n", 6);
    dst += 6;

    // Y plane (replicate right/bottom edge if odd dimensions)
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* src = planes.y.row(y);
        std::memcpy(dst, src, w);
        if (w_even > w) {
            dst[w] = src[w - 1];
        }
        dst += w_even;
    }
    if (h_even > h) {
        std::memcpy(dst, dst - w_even, w_even);
        dst += w_even;
    }

    // Y4M C420 expects Cb (U) first, then Cr (V).
    const auto& u_plane = swap_crcb ? planes.cr : planes.cb;
    const auto& v_plane = swap_crcb ? planes.cb : planes.cr;

    for (uint32_t cy = 0; cy < ch; ++cy) {
        const uint32_t sy = std::min(cy, u_plane.height > 0 ? u_plane.height - 1u : 0u);
        std::memcpy(dst, u_plane.row(sy), cw);
        dst += cw;
    }

    for (uint32_t cy = 0; cy < ch; ++cy) {
        const uint32_t sy = std::min(cy, v_plane.height > 0 ? v_plane.height - 1u : 0u);
        std::memcpy(dst, v_plane.row(sy), cw);
        dst += cw;
    }
}

#if !defined(_WIN32)

bool write_all_fd(int fd, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);

    while (len > 0) {
        const ssize_t n = ::write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }

            return false;
        }
        p += static_cast<size_t>(n);
        len -= static_cast<size_t>(n);
    }

    return true;
}

// Shell-free POSIX child process with optional stdin pipe.
class ChildProcess {
public:
    ChildProcess() = default;

    ~ChildProcess() {
        (void)wait();
    }

    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    bool spawn(const std::vector<std::string>& args, bool with_stdin_pipe) {
        int pipefd[2] = {-1, -1};
        if (with_stdin_pipe && ::pipe(pipefd) != 0) {
            return false;
        }

        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& s : args) {
            argv.push_back(const_cast<char*>(s.c_str()));
        }
        argv.push_back(nullptr);

        pid_t pid = ::fork();
        if (pid < 0) {
            if (with_stdin_pipe) {
                ::close(pipefd[0]);
                ::close(pipefd[1]);
            }

            return false;
        }
        if (pid == 0) {
            if (with_stdin_pipe) {
                ::dup2(pipefd[0], STDIN_FILENO);
                ::close(pipefd[0]);
                ::close(pipefd[1]);
            }
            ::execvp(argv[0], argv.data());
            std::perror("execvp");
            ::_exit(127);
        }

        pid_ = pid;
        if (with_stdin_pipe) {
            ::close(pipefd[0]);
            stdin_fd_ = pipefd[1];
        }

        return true;
    }

    bool write_stdin(const void* data, size_t len) {
        return stdin_fd_ >= 0 && write_all_fd(stdin_fd_, data, len);
    }

    void close_stdin() {
        if (stdin_fd_ >= 0) {
            ::close(stdin_fd_);
            stdin_fd_ = -1;
        }
    }

    int wait() {
        close_stdin();
        if (pid_ < 0) {
            return 0;
        }

        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0) {
            if (errno != EINTR) {
                break;
            }
        }

        pid_ = -1;

        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }

private:
    pid_t pid_{-1};
    int stdin_fd_{-1};
};

#endif  // !_WIN32

void print_usage() {
    std::cerr
        << "bink2_info - Modern C++23 Bink 1 & Bink 2 decoder & converter CLI\n"
        << "Usage:\n"
        << "  bink2_info <file.bk2|file.bik> [options]\n\n"
        << "Options:\n"
        << "  --to-mp4 <out.mp4>     Convert directly to H.264/AAC MP4 via ffmpeg (zero temp "
           "video)\n"
        << "  --crf <0..51>          x264 CRF quality for --to-mp4 (default: 18)\n"
        << "  --preset <name>        x264 preset for --to-mp4 (default: fast)\n"
        << "  --dump-y4m <path|->    Write raw YUV4MPEG2 4:2:0 stream ('-' for stdout)\n"
        << "  --dump-ppm <prefix>    Dump per-frame RGB PPM images (<prefix>00001.ppm, ...)\n"
        << "  --dump-wav <out.wav>   Dump Track 0 audio to 16-bit PCM WAV\n"
        << "  --frames <N>           Limit decoding to first N frames (default: all)\n"
        << "  --threads <1..7>       Async Bink 2 slice worker threads (default: auto for "
           "--to-mp4, 1 otherwise)\n"
        << "  --srt <subs.srt>       Load external SRT subtitles (also muxed into --to-mp4)\n";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();

        return 1;
    }

    std::string input_path = argv[1];
    std::string mp4_path;
    std::string y4m_path;
    std::string ppm_prefix;
    std::string wav_path;
    std::string srt_path;
    std::string x264_preset = "fast";
    int x264_crf = 18;
    uint32_t max_frames = 0;
    uint32_t num_threads = 0;  // 0 = unset

    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--to-mp4" && i + 1 < argc) {
            mp4_path = argv[++i];
        } else if (arg == "--crf" && i + 1 < argc) {
            x264_crf = std::stoi(argv[++i]);
        } else if (arg == "--preset" && i + 1 < argc) {
            x264_preset = argv[++i];
        } else if (arg == "--dump-y4m" && i + 1 < argc) {
            y4m_path = argv[++i];
        } else if (arg == "--dump-ppm" && i + 1 < argc) {
            ppm_prefix = argv[++i];
        } else if (arg == "--dump-wav" && i + 1 < argc) {
            wav_path = argv[++i];
        } else if (arg == "--srt" && i + 1 < argc) {
            srt_path = argv[++i];
        } else if (arg == "--frames" && i + 1 < argc) {
            max_frames = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--threads" && i + 1 < argc) {
            num_threads = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else {
            print_usage();

            return 1;
        }
    }

    const bool y4m_to_stdout = (y4m_path == "-");
    std::ostream& log = y4m_to_stdout ? std::cerr : std::cout;

    // Disable automatic playback audio ring decoding; we open tracks directly via open_track()
    // so multi-track extraction works cleanly without duplicate decoding.
    bink2::OpenOptions opts{};
    opts.open_flags = bink2::OpenFlags::Alpha | bink2::OpenFlags::SoundTrack;
    auto dec_r = bink2::BinkDecoder::open(input_path, opts);
    if (!dec_r) {
        std::cerr << "Error opening '" << input_path << "': " << dec_r.error().message << "\n";

        return 2;
    }

    auto& dec = **dec_r;
    const auto& hdr = dec.header();
    const auto& cpu = bink2::cpu_features();

    log << "File:          " << input_path << "\n"
        << "Format:        " << fourcc_str(hdr.marker)
        << (dec.is_bink2() ? " (Bink 2)" : " (Bink 1)") << "\n"
        << "Resolution:    " << dec.width() << "x" << dec.height() << "\n"
        << "Frames:        " << dec.total_frames() << "\n"
        << "Frame Rate:    " << dec.frame_rate() << "/" << dec.frame_rate_div() << " ("
        << (static_cast<double>(dec.frame_rate()) / dec.frame_rate_div()) << " fps)\n"
        << "Alpha / HDR:   " << (dec.has_alpha() ? "Yes" : "No") << " / "
        << (dec.has_hdr() ? "Yes" : "No") << "\n"
        << "Slices:        " << dec.slices().slice_count << "\n"
        << "Audio Tracks:  " << dec.tracks().size() << "\n"
        << "CPU Features:  SSE2=" << cpu.sse2 << " SSSE3=" << cpu.ssse3 << " AVX2=" << cpu.avx2
        << " CPUs=" << cpu.logical_cpus << "\n";

    for (const auto& t : dec.tracks()) {
        log << "  Track[" << t.index << "]: id=" << t.track_id << " freq=" << t.frequency
            << "Hz ch=" << t.channels << " flags=0x" << std::hex << t.audio_flags << std::dec
            << " max_bytes=" << t.max_size << "\n";
    }

    if (!srt_path.empty()) {
        auto sr = dec.load_subtitles_from_file(srt_path);
        if (!sr) {
            std::cerr << "Subtitle load failed: " << sr.error().message << "\n";

            return 3;
        }
        log << "Subtitles:     " << dec.subtitles().count() << " cues loaded.\n";
    }

    if (mp4_path.empty() && y4m_path.empty() && ppm_prefix.empty() && wav_path.empty()
        && max_frames == 0) {
        return 0;
    }

    if (num_threads == 0) {
        if (!mp4_path.empty() && dec.is_bink2() && dec.slices().slice_count > 1) {
            num_threads = std::min<uint32_t>(dec.slices().slice_count, bink2::kMaxAsyncThreads);
        } else {
            num_threads = 1;
        }
    }

    std::vector<uint32_t> worker_ids;
    if (num_threads > 1 && dec.is_bink2() && dec.slices().slice_count > 1) {
        num_threads = std::min<uint32_t>(num_threads, bink2::kMaxAsyncThreads);
        for (uint32_t i = 0; i < num_threads; ++i) {
            (void)bink2::AsyncPool::instance().start_thread(i);
            worker_ids.push_back(i);
        }
    }

    const uint32_t w = dec.width();
    const uint32_t h = dec.height();
    const uint32_t w_even = (w + 1u) & ~1u;
    const uint32_t h_even = (h + 1u) & ~1u;
    const uint32_t fps_num = dec.frame_rate();
    const uint32_t fps_den = dec.frame_rate_div();
    const bool swap_crcb = bink2::is_binkv1_flipped_rb_chroma(hdr.marker);
    const bool has_custom_cs =
        (hdr.flags & static_cast<uint32_t>(bink2::OpenFlags::CustomColorSpace)) != 0;
    const bool is_full_range =
        (dec.open_flags() & static_cast<uint32_t>(bink2::OpenFlags::YCrCbNew)) != 0;

    // Optional Y4M file/stdout output
    std::FILE* y4m_fp = nullptr;
    if (!y4m_path.empty()) {
        y4m_fp = y4m_to_stdout ? stdout : std::fopen(y4m_path.c_str(), "wb");
        if (!y4m_fp) {
            std::cerr << "Error opening Y4M output '" << y4m_path << "'\n";

            return 3;
        }

        const std::string y4m_hdr = "YUV4MPEG2 W" + std::to_string(w_even) + " H"
            + std::to_string(h_even) + " F" + std::to_string(fps_num) + ":"
            + std::to_string(fps_den) + " Ip A1:1 C420mpeg2\n";
        std::fwrite(y4m_hdr.data(), 1, y4m_hdr.size(), y4m_fp);
    }

    // Optional direct MP4 conversion via ffmpeg
    std::string temp_video_mp4;
    std::vector<std::string> temp_wav_paths;
    std::vector<std::unique_ptr<bink2::AudioTrackStream>> audio_streams;
    std::vector<StreamingWavWriter> wav_writers;
    std::vector<uint8_t> pcm_scratch;

    auto open_audio_writer = [&](uint32_t track_idx, const std::string& out_wav) -> bool {
        auto tr = dec.open_track(track_idx);
        if (!tr) {
            return false;
        }

        const auto& ti = dec.tracks()[track_idx];
        StreamingWavWriter ww;
        if (!ww.open(out_wav, ti.frequency, ti.channels)) {
            return false;
        }

        const size_t need = static_cast<size_t>(ti.max_size) + 16384u;
        if (pcm_scratch.size() < need) {
            pcm_scratch.resize(need);
        }

        audio_streams.push_back(std::move(*tr));
        wav_writers.push_back(std::move(ww));

        return true;
    };

    if (!wav_path.empty() && !dec.tracks().empty()) {
        if (!open_audio_writer(0, wav_path)) {
            std::cerr << "Error opening WAV output '" << wav_path << "'\n";

            return 3;
        }
    }

#if !defined(_WIN32)
    ChildProcess ffmpeg_video;
    bool mp4_uses_rgba_pipe = false;

    if (!mp4_path.empty()) {
        std::signal(SIGPIPE, SIG_IGN);
        const bool need_mux = !dec.tracks().empty() || !srt_path.empty();
        temp_video_mp4 = need_mux ? (mp4_path + ".bink2_vid.mp4") : mp4_path;

        if (!dec.tracks().empty()) {
            for (const auto& t : dec.tracks()) {
                std::string tw = mp4_path + ".bink2_trk" + std::to_string(t.index) + ".wav";
                if (open_audio_writer(t.index, tw)) {
                    temp_wav_paths.push_back(std::move(tw));
                }
            }
        }

        mp4_uses_rgba_pipe = has_custom_cs;
        std::vector<std::string> ff_args = {"ffmpeg", "-y", "-hide_banner", "-loglevel", "error"};
        if (mp4_uses_rgba_pipe) {
            ff_args.insert(
                ff_args.end(),
                {"-f",
                 "rawvideo",
                 "-pix_fmt",
                 "rgba",
                 "-s",
                 std::to_string(w) + "x" + std::to_string(h),
                 "-r",
                 std::to_string(fps_num) + "/" + std::to_string(fps_den),
                 "-i",
                 "-",
                 "-vf",
                 "pad=ceil(iw/2)*2:ceil(ih/2)*2,scale=out_color_matrix=bt709:out_range=tv,"
                 "format=yuv420p"});
        } else {
            const std::string in_range = is_full_range ? "full" : "tv";
            ff_args.insert(
                ff_args.end(),
                {"-f",
                 "yuv4mpegpipe",
                 "-i",
                 "-",
                 "-vf",
                 "scale=in_range=" + in_range
                     + ":in_color_matrix=bt601:out_range=tv:out_color_matrix=bt709,"
                       "format=yuv420p"});
        }
        ff_args.insert(
            ff_args.end(),
            {"-c:v",
             "libx264",
             "-crf",
             std::to_string(x264_crf),
             "-preset",
             x264_preset,
             "-color_range",
             "tv",
             "-colorspace",
             "bt709",
             "-color_primaries",
             "bt709",
             "-color_trc",
             "bt709",
             "-movflags",
             "+faststart",
             temp_video_mp4});

        if (!ffmpeg_video.spawn(ff_args, /*with_stdin_pipe=*/true)) {
            std::cerr << "Error launching ffmpeg for video encoding.\n";

            return 3;
        }
        if (!mp4_uses_rgba_pipe) {
            const std::string y4m_hdr = "YUV4MPEG2 W" + std::to_string(w_even) + " H"
                + std::to_string(h_even) + " F" + std::to_string(fps_num) + ":"
                + std::to_string(fps_den) + " Ip A1:1 C420mpeg2\n";
            if (!ffmpeg_video.write_stdin(y4m_hdr.data(), y4m_hdr.size())) {
                std::cerr << "Failed writing Y4M header to ffmpeg.\n";

                return 3;
            }
        }
    }
#else
    if (!mp4_path.empty()) {
        std::cerr << "--to-mp4 direct ffmpeg pipe is currently supported on POSIX systems; use "
                     "--dump-y4m instead.\n";

        return 3;
    }
#endif

    const uint32_t decode_count =
        max_frames > 0 ? std::min(max_frames, dec.total_frames()) : dec.total_frames();
    std::vector<uint8_t> rgba;
    std::vector<uint8_t> y4m_frame;

    if (!ppm_prefix.empty() || (!mp4_path.empty() && has_custom_cs)) {
        rgba.resize(static_cast<size_t>(w) * h * 4u);
    }

    const auto wall_start = std::chrono::steady_clock::now();
    auto last_report = wall_start;

    for (uint32_t f = 0; f < decode_count; ++f) {
        bink2::Expected<void> dr;

        if (!worker_ids.empty()) {
            dr = dec.do_frame_async_multi(worker_ids);
            if (dr) {
                auto wr = dec.do_frame_async_wait(-1);
                if (!wr) {
                    dr = std::unexpected(wr.error());
                }
            }
        } else {
            dr = dec.do_frame();
        }

        if (!dr) {
            std::cerr << "Decode error on frame " << (f + 1) << ": " << dr.error().message << "\n";

            return 4;
        }

        const bool need_y4m = (y4m_fp != nullptr)
#if !defined(_WIN32)
            || (!mp4_path.empty() && !mp4_uses_rgba_pipe)
#endif
            ;
        if (need_y4m) {
            pack_y4m_frame(y4m_frame, dec.active_frame_planes(), w, h, swap_crcb);

            if (y4m_fp != nullptr) {
                if (std::fwrite(y4m_frame.data(), 1, y4m_frame.size(), y4m_fp)
                    != y4m_frame.size()) {
                    std::cerr << "Error writing Y4M frame " << (f + 1) << "\n";

                    return 5;
                }
            }

#if !defined(_WIN32)
            if (!mp4_path.empty() && !mp4_uses_rgba_pipe) {
                if (!ffmpeg_video.write_stdin(y4m_frame.data(), y4m_frame.size())) {
                    std::cerr << "ffmpeg video pipe closed early on frame " << (f + 1) << "\n";

                    return 5;
                }
            }
#endif
        }

        const bool need_rgba = (!ppm_prefix.empty() && !dec.has_hdr())
#if !defined(_WIN32)
            || (!mp4_path.empty() && mp4_uses_rgba_pipe)
#endif
            ;
        if (need_rgba) {
            auto br = dec.copy_to_buffer(
                rgba.data(),
                static_cast<int32_t>(w * 4u),
                h,
                0,
                0,
                bink2::SurfaceFormat::RGBA32);
            if (!br) {
                std::cerr << "Blit error: " << br.error().message << "\n";

                return 5;
            }

            if (!ppm_prefix.empty()) {
                char numbuf[32];
                std::snprintf(numbuf, sizeof(numbuf), "%05u.ppm", f + 1);
                (void)write_ppm(ppm_prefix + numbuf, w, h, rgba);
            }

#if !defined(_WIN32)
            if (!mp4_path.empty() && mp4_uses_rgba_pipe) {
                if (!ffmpeg_video.write_stdin(rgba.data(), rgba.size())) {
                    std::cerr << "ffmpeg raw RGBA pipe closed early on frame " << (f + 1) << "\n";

                    return 5;
                }
            }
#endif
        }

        for (size_t t = 0; t < audio_streams.size(); ++t) {
            const uint32_t got = audio_streams[t]->decode_current_frame(pcm_scratch);
            if (got > 0 && !wav_writers[t].write_pcm(pcm_scratch.data(), got)) {
                std::cerr << "Error writing audio PCM for track " << t << " on frame " << (f + 1)
                          << "\n";

                return 5;
            }
        }

        dec.next_frame();

        if (!mp4_path.empty() && decode_count >= 120) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_report >= std::chrono::seconds(2) || f + 1 == decode_count) {
                const double sec = std::chrono::duration<double>(now - wall_start).count();
                const double fps = sec > 0.0 ? (static_cast<double>(f + 1) / sec) : 0.0;
                const double pct =
                    100.0 * static_cast<double>(f + 1) / static_cast<double>(decode_count);

                std::fprintf(
                    stderr,
                    "\r[%u/%u] %.1f%% | %.1f fps   ",
                    f + 1,
                    decode_count,
                    pct,
                    fps);
                std::fflush(stderr);
                last_report = now;
            }
        }
    }

    if (!mp4_path.empty() && decode_count >= 120) {
        std::fprintf(stderr, "\n");
    }

    if (y4m_fp != nullptr && !y4m_to_stdout) {
        std::fclose(y4m_fp);
    }
    for (auto& ww : wav_writers) {
        (void)ww.close();
    }

    bink2::AsyncPool::instance().stop_all();

#if !defined(_WIN32)
    if (!mp4_path.empty()) {
        const int enc_rc = ffmpeg_video.wait();
        if (enc_rc != 0) {
            std::cerr << "ffmpeg video encode failed with exit code " << enc_rc << "\n";

            return 6;
        }

        if (temp_video_mp4 != mp4_path) {
            log << "Muxing video + " << temp_wav_paths.size() << " audio track(s) into " << mp4_path
                << "...\n";
            std::vector<std::string> mux_args =
                {"ffmpeg", "-y", "-hide_banner", "-loglevel", "error", "-i", temp_video_mp4};
            for (const auto& tw : temp_wav_paths) {
                mux_args.push_back("-i");
                mux_args.push_back(tw);
            }
            if (!srt_path.empty()) {
                mux_args.push_back("-i");
                mux_args.push_back(srt_path);
            }

            mux_args.insert(mux_args.end(), {"-map", "0:v:0"});
            for (size_t i = 0; i < temp_wav_paths.size(); ++i) {
                mux_args.push_back("-map");
                mux_args.push_back(std::to_string(i + 1) + ":a:0");
            }
            if (!srt_path.empty()) {
                mux_args.push_back("-map");
                mux_args.push_back(std::to_string(temp_wav_paths.size() + 1) + ":s:0");
            }

            mux_args.insert(mux_args.end(), {"-c:v", "copy"});
            if (!temp_wav_paths.empty()) {
                mux_args.insert(mux_args.end(), {"-c:a", "aac", "-b:a", "192k"});
            }
            if (!srt_path.empty()) {
                mux_args.insert(mux_args.end(), {"-c:s", "mov_text"});
            }
            mux_args.insert(mux_args.end(), {"-movflags", "+faststart", mp4_path});

            ChildProcess ffmpeg_mux;
            if (!ffmpeg_mux.spawn(mux_args, /*with_stdin_pipe=*/false) || ffmpeg_mux.wait() != 0) {
                std::cerr << "ffmpeg mux failed.\n";

                return 6;
            }

            std::error_code ec;
            std::filesystem::remove(temp_video_mp4, ec);
            for (const auto& tw : temp_wav_paths) {
                std::filesystem::remove(tw, ec);
            }
        }
    }
#endif

    const auto wall_end = std::chrono::steady_clock::now();
    const double wall_sec = std::chrono::duration<double>(wall_end - wall_start).count();
    const auto sum = dec.get_summary();

    log << "Decoded " << sum.total_played_frames << " frames in " << sum.total_video_decomp_time_ms
        << " ms video, " << sum.total_audio_decomp_time_ms << " ms audio, "
        << sum.total_blit_time_ms << " ms blit"
        << " (wall: " << wall_sec << " s).\n";

    return 0;
}
