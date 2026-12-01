#include "bink2/bink2.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::string fourcc_str(uint32_t m) {
    char s[5] = {
        static_cast<char>(m & 0xFFu),
        static_cast<char>((m >> 8) & 0xFFu),
        static_cast<char>((m >> 16) & 0xFFu),
        static_cast<char>((m >> 24) & 0xFFu),
        '\0'
    };
    return s;
}

bool write_ppm(const std::string& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgba) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    out << "P6\n" << w << " " << h << "\n255\n";
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        out.write(reinterpret_cast<const char*>(&rgba[i * 4]), 3);
    }
    return static_cast<bool>(out);
}

bool write_wav(const std::string& path, uint32_t sample_rate, uint32_t channels,
               const std::vector<int16_t>& samples) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    const uint32_t data_bytes = static_cast<uint32_t>(samples.size() * sizeof(int16_t));
    const uint32_t riff_size  = 36u + data_bytes;
    const uint16_t fmt_pcm    = 1;
    const uint16_t ch         = static_cast<uint16_t>(channels);
    const uint32_t byte_rate  = sample_rate * channels * 2u;
    const uint16_t block_aln  = static_cast<uint16_t>(channels * 2u);
    const uint16_t bps        = 16;
    const uint32_t fmt_sz     = 16;

    out.write("RIFF", 4);
    out.write(reinterpret_cast<const char*>(&riff_size), 4);
    out.write("WAVEfmt ", 8);
    out.write(reinterpret_cast<const char*>(&fmt_sz), 4);
    out.write(reinterpret_cast<const char*>(&fmt_pcm), 2);
    out.write(reinterpret_cast<const char*>(&ch), 2);
    out.write(reinterpret_cast<const char*>(&sample_rate), 4);
    out.write(reinterpret_cast<const char*>(&byte_rate), 4);
    out.write(reinterpret_cast<const char*>(&block_aln), 2);
    out.write(reinterpret_cast<const char*>(&bps), 2);
    out.write("data", 4);
    out.write(reinterpret_cast<const char*>(&data_bytes), 4);
    out.write(reinterpret_cast<const char*>(samples.data()), data_bytes);
    return static_cast<bool>(out);
}

void print_usage() {
    std::cout << "bink2_info - Modern C++23 Bink 1 & Bink 2 decoder CLI\n"
              << "Usage:\n"
              << "  bink2_info <file.bk2|file.bik> [--dump-ppm <prefix>] [--dump-wav <out.wav>]\n"
              << "             [--frames <N>] [--threads <1..7>] [--srt <subs.srt>]\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    std::string input_path = argv[1];
    std::string ppm_prefix;
    std::string wav_path;
    std::string srt_path;
    uint32_t max_frames = 0;
    uint32_t num_threads = 1;

    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--dump-ppm" && i + 1 < argc) {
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

    bink2::OpenOptions opts{};
    opts.open_flags = bink2::OpenFlags::Alpha;
    auto dec_r = bink2::BinkDecoder::open(input_path, opts);
    if (!dec_r) {
        std::cerr << "Error opening '" << input_path << "': " << dec_r.error().message << "\n";
        return 2;
    }

    auto& dec = **dec_r;
    const auto& hdr = dec.header();
    const auto& cpu = bink2::cpu_features();

    std::cout << "File:          " << input_path << "\n"
              << "Format:        " << fourcc_str(hdr.marker)
              << (dec.is_bink2() ? " (Bink 2)" : " (Bink 1)") << "\n"
              << "Resolution:    " << dec.width() << "x" << dec.height() << "\n"
              << "Frames:        " << dec.total_frames() << "\n"
              << "Frame Rate:    " << dec.frame_rate() << "/" << dec.frame_rate_div()
              << " (" << (static_cast<double>(dec.frame_rate()) / dec.frame_rate_div()) << " fps)\n"
              << "Alpha / HDR:   " << (dec.has_alpha() ? "Yes" : "No")
              << " / " << (dec.has_hdr() ? "Yes" : "No") << "\n"
              << "Slices:        " << dec.slices().slice_count << "\n"
              << "Audio Tracks:  " << dec.tracks().size() << "\n"
              << "CPU Features:  SSE2=" << cpu.sse2 << " SSSE3=" << cpu.ssse3
              << " AVX2=" << cpu.avx2 << " CPUs=" << cpu.logical_cpus << "\n";

    for (const auto& t : dec.tracks()) {
        std::cout << "  Track[" << t.index << "]: id=" << t.track_id
                  << " freq=" << t.frequency << "Hz ch=" << t.channels
                  << " flags=0x" << std::hex << t.audio_flags << std::dec
                  << " max_bytes=" << t.max_size << "\n";
    }

    if (!srt_path.empty()) {
        auto sr = dec.load_subtitles_from_file(srt_path);
        if (!sr) {
            std::cerr << "Subtitle load failed: " << sr.error().message << "\n";
            return 3;
        }
        std::cout << "Subtitles:     " << dec.subtitles().count() << " cues loaded.\n";
    }

    if (ppm_prefix.empty() && wav_path.empty() && max_frames == 0) {
        return 0;
    }

    std::vector<uint32_t> worker_ids;
    if (num_threads > 1) {
        num_threads = std::min<uint32_t>(num_threads, bink2::kMaxAsyncThreads);
        for (uint32_t i = 0; i < num_threads; ++i) {
            (void)bink2::AsyncPool::instance().start_thread(i);
            worker_ids.push_back(i);
        }
    }

    const uint32_t decode_count = max_frames > 0 ? std::min(max_frames, dec.total_frames()) : dec.total_frames();
    std::vector<uint8_t> rgba(static_cast<size_t>(dec.width()) * dec.height() * 4u);
    std::vector<int16_t> wav_pcm;

    for (uint32_t f = 0; f < decode_count; ++f) {
        bink2::Expected<void> dr;
        if (!worker_ids.empty()) {
            dr = dec.do_frame_async_multi(worker_ids);
            if (dr) {
                auto wr = dec.do_frame_async_wait(-1);
                if (!wr) dr = std::unexpected(wr.error());
            }
        } else {
            dr = dec.do_frame();
        }
        if (!dr) {
            std::cerr << "Decode error on frame " << (f + 1) << ": " << dr.error().message << "\n";
            return 4;
        }

        if (!ppm_prefix.empty() && !dec.has_hdr()) {
            auto br = dec.copy_to_buffer(rgba.data(), static_cast<int32_t>(dec.width() * 4u),
                                         dec.height(), 0, 0, bink2::SurfaceFormat::RGBA32);
            if (!br) {
                std::cerr << "Blit error: " << br.error().message << "\n";
                return 5;
            }
            char numbuf[32];
            std::snprintf(numbuf, sizeof(numbuf), "%05u.ppm", f + 1);
            (void)write_ppm(ppm_prefix + numbuf, dec.width(), dec.height(), rgba);
        }

        if (!wav_path.empty()) {
            if (auto* sb = dynamic_cast<bink2::SoftwareSoundBackend*>(dec.sound_backend(0))) {
                std::vector<int16_t> chunk(sb->queued_bytes() / sizeof(int16_t));
                const size_t got = sb->pull_pcm(chunk, false);
                wav_pcm.insert(wav_pcm.end(), chunk.begin(), chunk.begin() + static_cast<ptrdiff_t>(got));
            }
        }

        dec.next_frame();
    }

    if (!wav_path.empty() && !dec.tracks().empty()) {
        (void)write_wav(wav_path, dec.tracks()[0].frequency, dec.tracks()[0].channels, wav_pcm);
    }

    bink2::AsyncPool::instance().stop_all();
    const auto sum = dec.get_summary();
    std::cout << "Decoded " << sum.total_played_frames << " frames in "
              << sum.total_video_decomp_time_ms << " ms video, "
              << sum.total_audio_decomp_time_ms << " ms audio, "
              << sum.total_blit_time_ms << " ms blit.\n";
    return 0;
}
