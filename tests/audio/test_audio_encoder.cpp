#include "support/test_harness.hpp"
#include "bink2/audio/audio.hpp"
#include "bink2/audio/audio_encoder.hpp"
#include "bink2/encoder/clip_sound.hpp"
#include "bink2/encoder/rate_control.hpp"
#include "bink2/audio/sound_source.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

void check_audio_roundtrip(
    uint32_t rate,
    uint32_t channels,
    uint32_t flags,
    uint32_t frames,
    uint32_t level = 4) {
    bink2::BinkAudioEncoderOptions eo;
    eo.sample_rate = rate;
    eo.channels = channels;
    eo.flags = flags;
    eo.level = level;

    auto enc = bink2::BinkAudioEncoder::create(eo);
    CHECK(enc.has_value());
    const uint32_t n = enc->frame_samples();
    const uint32_t hop = enc->hop_samples();

    const size_t total_samples = static_cast<size_t>(frames) * hop * channels + 512u * channels;
    std::vector<int16_t> pcm(total_samples);

    for (size_t i = 0; i < total_samples; ++i) {
        const double t = static_cast<double>(i) / (channels ? channels : 1);
        const double v = 5000.0 * std::sin(2.0 * 3.141592653589793 * 440.0 * t / rate)
            + 1800.0 * std::sin(2.0 * 3.141592653589793 * 1300.0 * t / rate);
        double cv = v;

        if (channels == 2 && (i & 1u)) {
            cv *= 0.7;
        }

        pcm[i] = static_cast<int16_t>(std::lrint(cv));
    }

    bink2::AudioDecoder dec;
    CHECK(dec.open(rate, channels, flags).has_value());
    CHECK_EQ(dec.frame_len(), enc->effective_frame_samples());

    bink2::AudioRing ring;
    ring.init(1u << 18);

    uint64_t total_abs = 0;
    uint64_t total_count = 0;
    int max_diff = 0;

    for (uint32_t f = 0; f < frames; ++f) {
        std::vector<int16_t> window(static_cast<size_t>(n) * channels, 0);
        const size_t start = static_cast<size_t>(f) * hop * channels;

        for (size_t i = 0; i < window.size(); ++i) {
            if (start + i < pcm.size()) {
                window[i] = pcm[start + i];
            }
        }

        const auto packet = enc->encode_frame(window);
        CHECK(packet.has_value());

        const size_t used = dec.decode_frame(*packet, ring);
        CHECK(used > 0);

        const uint32_t emit_bytes = enc->output_bytes_per_frame();
        std::vector<int16_t> decoded(emit_bytes / 2);
        const size_t got =
            ring.read(std::span<uint8_t>(reinterpret_cast<uint8_t*>(decoded.data()), emit_bytes));
        CHECK_EQ(got, emit_bytes);

        const size_t expected_start = static_cast<size_t>(f) * hop;
        for (uint32_t s = 0; s < hop; ++s) {
            for (uint32_t c = 0; c < channels; ++c) {
                const size_t target_index = (expected_start + s) * channels + c;
                const int target = target_index < pcm.size() ? pcm[target_index] : 0;
                const int value = decoded[static_cast<size_t>(s) * channels + c];
                const int diff = std::abs(value - target);

                total_abs += static_cast<uint64_t>(diff);
                total_count++;
                max_diff = std::max(max_diff, diff);
            }
        }
    }

    const double mae = static_cast<double>(total_abs) / static_cast<double>(total_count);

    // RAD's default /SoundCompress4 quantizer is intentionally coarse
    // (ATH/deadzone at level 4); lossless-ish packing still has ~300 MAE on
    // this test tone. Exact bytes are covered by the oracle test below.
    // Without DCT, the difference between the channels sits in the highest
    // frequencies, which are lost at these rates.
    const bool is_lossy = channels == 2 && rate >= 44100 && flags == 0;
    CHECK(mae < (is_lossy ? 600.0 : 400.0));
    CHECK(max_diff < 2000);
}

// ---------------------------------------------------------------------------
// Minimal RAD container / WAV readers for the optional exact-byte oracle.
// ---------------------------------------------------------------------------

uint32_t rd32(const std::vector<uint8_t>& b, size_t off) {
    return static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1]) << 8)
        | (static_cast<uint32_t>(b[off + 2]) << 16) | (static_cast<uint32_t>(b[off + 3]) << 24);
}

uint16_t rd16(const std::vector<uint8_t>& b, size_t off) {
    return static_cast<uint16_t>(
        static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1]) << 8));
}

bool read_file(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        return false;
    }

    out.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());

    return true;
}

struct WavInfo {
    uint32_t rate{0};
    uint32_t channels{0};
    std::vector<int16_t> pcm;  // includes RAD/AVI dword padding sample when needed
};

bool read_wav_padded(const std::filesystem::path& path, WavInfo& w) {
    std::vector<uint8_t> b;

    if (!read_file(path, b)) {
        return false;
    }
    if (b.size() < 12 || std::memcmp(b.data(), "RIFF", 4) != 0
        || std::memcmp(b.data() + 8, "WAVE", 4) != 0) {
        return false;
    }

    bool have_fmt = false;
    size_t pos = 12;

    while (pos + 8 <= b.size()) {
        const uint32_t len = rd32(b, pos + 4);
        const size_t body = pos + 8;

        if (body + len > b.size()) {
            return false;
        }

        if (std::memcmp(b.data() + pos, "fmt ", 4) == 0) {
            if (len < 16) {
                return false;
            }
            const uint16_t format = rd16(b, body);
            w.channels = rd16(b, body + 2);
            w.rate = rd32(b, body + 4);
            const uint16_t bits = rd16(b, body + 14);

            if (format != 1 || (w.channels != 1 && w.channels != 2) || bits != 16 || w.rate == 0) {
                return false;
            }
            have_fmt = true;
        } else if (std::memcmp(b.data() + pos, "data", 4) == 0) {
            if (!have_fmt) {
                return false;
            }
            const size_t padded = (static_cast<size_t>(len) + 3u) & ~size_t{3u};
            w.pcm.assign(padded / 2u, 0);
            std::memcpy(w.pcm.data(), b.data() + body, len);

            return true;
        }
        pos = body + len + (len & 1u);
    }

    return false;
}

struct RadProbe {
    std::vector<std::vector<uint8_t>> chunks;  // exact chunk payloads (including unpacked dword)
    uint32_t fps_num{0};
    uint32_t fps_den{0};
    uint32_t video_frames{0};
    uint32_t audio_flags{0};
};

bool read_rad_probe(const std::filesystem::path& path, RadProbe& p) {
    std::vector<uint8_t> b;
    if (!read_file(path, b) || b.size() < 44) {
        return false;
    }

    const char* marker = reinterpret_cast<const char*>(b.data());
    const uint32_t frames = rd32(b, 8);
    const uint32_t internal = rd32(b, 16);
    p.fps_num = rd32(b, 28);
    p.fps_den = rd32(b, 32);
    const uint32_t flags = rd32(b, 36);
    const uint32_t nt = rd32(b, 40) & ~0x40000000u;

    if (nt != 1) {
        return false;
    }

    p.video_frames = frames;
    size_t pos = 44;
    const bool has_ext =
        (std::memcmp(marker, "BIKk", 4) == 0) || (marker[0] == 'K' && marker[1] == 'B');
    if (has_ext) {
        const uint32_t extra = (flags >> 24) & 0xffu;
        size_t nbytes = static_cast<size_t>(extra) * 4u + 4u;

        if ((flags & 0x4u) != 0) {
            nbytes += 12u;
        } else if ((flags & 0x10000u) != 0) {
            nbytes += 24u;
        }
        pos += nbytes;
    }
    if (pos + 12u * nt > b.size()) {
        return false;
    }

    const uint32_t type = rd32(b, pos + 4u * nt);
    pos += 12u * nt;
    if (pos + 4u * (internal + 1u) > b.size()) {
        return false;
    }

    std::vector<uint32_t> offs(internal + 1u);
    for (uint32_t i = 0; i <= internal; ++i) {
        offs[i] = rd32(b, pos + 4u * i);
    }
    if (frames > internal || frames == 0) {
        return false;
    }

    if ((flags & 0x40000u) != 0) {
        p.audio_flags = bink2::audio_flags::kDCT | bink2::audio_flags::kVersion2;
    } else if ((type & 0x80000000u) != 0 || (type & 0x10000000u) == 0) {
        p.audio_flags = 0;
    } else {
        p.audio_flags = bink2::audio_flags::kDCT;
    }

    p.chunks.clear();
    p.chunks.reserve(frames);
    for (uint32_t fi = 0; fi < frames; ++fi) {
        const size_t off = offs[fi] & ~3u;
        const size_t nxt = offs[fi + 1u] & ~3u;

        if (off > b.size() || nxt > b.size() || nxt < off) {
            return false;
        }

        std::vector<uint8_t> chunk;
        if (nxt - off >= 4u) {
            const uint32_t clen = rd32(b, off);
            if (4u + clen <= nxt - off) {
                chunk.assign(
                    b.begin() + static_cast<std::ptrdiff_t>(off + 4u),
                    b.begin() + static_cast<std::ptrdiff_t>(off + 4u + clen));
            }
        }

        p.chunks.push_back(std::move(chunk));
    }

    return true;
}

struct OracleCase {
    const char* probe;
    const char* wav;
    uint32_t level;
};

constexpr std::array<OracleCase, 70> kOracleCases = {{
    {"b1_dc_mo.bik", "dc_44100_mo.wav", 4},
    {"b1_dep10_11025st.bik", "sine_11025_st.wav", 4},
    {"b1_dep10_22050mo.bik", "sine_22050_mo.wav", 4},
    {"b1_dep10_44100mo.bik", "sine_44100_mo.wav", 4},
    {"b1_dep10_48000st.bik", "sine_48000_st.wav", 4},
    {"b1_dep10_st.bik", "sine_44100_st.wav", 4},
    {"b1_dep11_st.bik", "sine_44100_st.wav", 4},
    {"b1_dur2.bik", "sine_44100_st.wav", 4},
    {"b1_fps10.bik", "sine_44100_st.wav", 4},
    {"b1_fps30.bik", "sine_44100_st.wav", 4},
    {"b1_imp_mo.bik", "imp_44100_mo.wav", 4},
    {"b1_l0.bik", "sine_44100_mo.wav", 0},
    {"b1_l1.bik", "sine_44100_mo.wav", 1},
    {"b1_l2.bik", "sine_44100_mo.wav", 2},
    {"b1_l3.bik", "sine_44100_mo.wav", 3},
    {"b1_l4.bik", "sine_44100_mo.wav", 4},
    {"b1_l5.bik", "sine_44100_mo.wav", 5},
    {"b1_l6.bik", "sine_44100_mo.wav", 6},
    {"b1_loud_mo.bik", "loud_44100_mo.wav", 4},
    {"b1_lowfreq_mo.bik", "lowfreq_44100_mo.wav", 4},
    {"b1_lsilR_st.bik", "lsilenceR_44100_st.wav", 4},
    {"b1_multi2_st.bik", "multi2_44100_st.wav", 4},
    {"b1_multi_mo.bik", "multi_44100_mo.wav", 4},
    {"b1_noise_mo.bik", "noise_44100_mo.wav", 4},
    {"b1_noise_st.bik", "noise_44100_st.wav", 4},
    {"b1_opp_st.bik", "opp_44100_st.wav", 4},
    {"b1_quiet_mo.bik", "quiet_44100_mo.wav", 4},
    {"b1_rsilL_st.bik", "RsilenceL_44100_st.wav", 4},
    {"b1_same_st.bik", "same_44100_st.wav", 4},
    {"b1_sine11025mo.bik", "sine_11025_mo.wav", 4},
    {"b1_sine11025st.bik", "sine_11025_st.wav", 4},
    {"b1_sine22050mo.bik", "sine_22050_mo.wav", 4},
    {"b1_sine22050st.bik", "sine_22050_st.wav", 4},
    {"b1_sine441mo.bik", "sine_44100_mo.wav", 4},
    {"b1_sine441st.bik", "sine_44100_st.wav", 4},
    {"b1_sine48000mo.bik", "sine_48000_mo.wav", 4},
    {"b1_sine48000st.bik", "sine_48000_st.wav", 4},
    {"b2_dc_mo.bk2", "dc_44100_mo.wav", 4},
    {"b2_dep10_st.bk2", "sine_44100_st.wav", 4},
    {"b2_dep11_st.bk2", "sine_44100_st.wav", 4},
    {"b2_dur2.bk2", "sine_44100_st.wav", 4},
    {"b2_imp_mo.bk2", "imp_44100_mo.wav", 4},
    {"b2_l0.bk2", "sine_44100_st.wav", 0},
    {"b2_l1.bk2", "sine_44100_st.wav", 1},
    {"b2_l2.bk2", "sine_44100_st.wav", 2},
    {"b2_l3.bk2", "sine_44100_st.wav", 3},
    {"b2_l4.bk2", "sine_44100_st.wav", 4},
    {"b2_l5.bk2", "sine_44100_st.wav", 5},
    {"b2_l6.bk2", "sine_44100_st.wav", 6},
    {"b2_loud_mo.bk2", "loud_44100_mo.wav", 4},
    {"b2_lowfreq_mo.bk2", "lowfreq_44100_mo.wav", 4},
    {"b2_lsilR_st.bk2", "lsilenceR_44100_st.wav", 4},
    {"b2_multi2_l0.bk2", "multi2_44100_st.wav", 0},
    {"b2_multi2_l4.bk2", "multi2_44100_st.wav", 4},
    {"b2_multi2_l6.bk2", "multi2_44100_st.wav", 6},
    {"b2_multi2_st.bk2", "multi2_44100_st.wav", 4},
    {"b2_multi_mo.bk2", "multi_44100_mo.wav", 4},
    {"b2_noise_mo.bk2", "noise_44100_mo.wav", 4},
    {"b2_noise_st.bk2", "noise_44100_st.wav", 4},
    {"b2_opp_st.bk2", "opp_44100_st.wav", 4},
    {"b2_quiet_mo.bk2", "quiet_44100_mo.wav", 4},
    {"b2_rsilL_st.bk2", "RsilenceL_44100_st.wav", 4},
    {"b2_same_st.bk2", "same_44100_st.wav", 4},
    {"b2_sine11025st.bk2", "sine_11025_st.wav", 4},
    {"b2_sine22050mo.bk2", "sine_22050_mo.wav", 4},
    {"b2_sine22050st.bk2", "sine_22050_st.wav", 4},
    {"b2_sine441mo.bk2", "sine_44100_mo.wav", 4},
    {"b2_sine441st.bk2", "sine_44100_st.wav", 4},
    {"b2_sine48000mo.bk2", "sine_48000_mo.wav", 4},
    {"b2_sine48000st.bk2", "sine_48000_st.wav", 4},
}};

// ---------------------------------------------------------------------------
// Self-contained exact-byte regression vectors.
//
// The expected FNV-1a hashes below were taken from RAD's output chunks
// for these exact integer-only PCM generators and encoder settings. They cover
// the 8000/32000 rates, all /SoundCompress levels, RDFT v1 and DCT v1/v2
// syntax, stereo RDFT with 2048/4096-point transforms, quantizer qidx 96/97
// with the extended-undecibel zero entry and the 32767 magnitude cap.
// ---------------------------------------------------------------------------

uint64_t fnv64_update(uint64_t h, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }

    return h;
}

void hash_u32(uint64_t& h, uint32_t v) {
    const uint8_t b[4] = {
        static_cast<uint8_t>(v),
        static_cast<uint8_t>(v >> 8),
        static_cast<uint8_t>(v >> 16),
        static_cast<uint8_t>(v >> 24)};

    h = fnv64_update(h, b, 4);
}

uint64_t hash_audio_chunks(const std::vector<bink2::BinkAudioChunk>& chunks) {
    uint64_t h = 14695981039346656037ull;

    hash_u32(h, static_cast<uint32_t>(chunks.size()));
    for (const auto& c : chunks) {
        hash_u32(h, c.unpacked_bytes);
        hash_u32(h, static_cast<uint32_t>(c.data.size()));

        if (!c.data.empty()) {
            h = fnv64_update(h, c.data.data(), c.data.size());
        }
    }

    return h;
}

enum class RegSignal {
    kLcgFull,
    kLcgQuiet,
    kSparse,
    kAlternating,
    kImpulse,
    kBand24,
    kSilence
};

std::vector<int16_t> reg_pcm(
    RegSignal sig,
    uint32_t rate,
    uint32_t channels,
    size_t frames,
    uint32_t k0 = 1438,
    uint32_t k1 = 1439) {
    const size_t total = frames * channels;
    std::vector<int16_t> out(total, 0);
    uint32_t s = 0x12345678u;
    auto next = [&]() -> uint32_t {
        s = s * 1664525u + 1013904223u;
        return s;
    };
    const uint32_t N = rate < 22050u ? 512u : (rate < 44100u ? 1024u : 2048u);

    for (size_t i = 0; i < total; ++i) {
        const size_t n = i / channels;
        const uint32_t c = static_cast<uint32_t>(i % channels);

        switch (sig) {
            case RegSignal::kLcgFull:
                out[i] = static_cast<int16_t>((next() >> 16) - 32768u);
                break;
            case RegSignal::kLcgQuiet:
                out[i] = static_cast<int16_t>(((next() >> 16) % 21u) - 10u);
                break;
            case RegSignal::kSparse: {
                const uint32_t v = next();

                if (((v >> 16) % 100u) < 3u) {
                    out[i] = static_cast<int16_t>((next() >> 16) - 32768u);
                }
                break;
            }
            case RegSignal::kAlternating:
                out[i] = ((i & 1u) == 0) ? 32767 : -32768;
                break;
            case RegSignal::kImpulse:
                if (i == total / 3) {
                    out[i] = 32767;
                } else if (i == (2 * total) / 3) {
                    out[i] = -32768;
                }
                break;
            case RegSignal::kBand24: {
                const uint32_t k = (c == 0) ? k0 : k1;
                const uint64_t r = (static_cast<uint64_t>(k) * (2ull * n + 1ull)) % (4ull * N);

                out[i] = ((r < N) || (r >= 3ull * N)) ? 32767 : -32768;
                break;
            }
            case RegSignal::kSilence:
                break;
        }
    }

    return out;
}

struct RegStreamCase {
    const char* name;
    uint32_t rate;
    uint32_t channels;
    uint32_t flags;
    uint32_t level;
    RegSignal signal;
    uint32_t k0;
    uint32_t k1;
    uint64_t expected_hash;
};

constexpr std::array<RegStreamCase, 19> kRegStreamCases = {{
    {"reg_rdft_8000mo_lcg", 8000, 1, 0, 4, RegSignal::kLcgFull, 0, 0, 0xb71276d6c4e7eb2aull},
    {"reg_rdft_11025st_lcg", 11025, 2, 0, 4, RegSignal::kLcgFull, 0, 0, 0x703594f1981e6406ull},
    {"reg_rdft_22050mo_sparse_l0", 22050, 1, 0, 0, RegSignal::kSparse, 0, 0, 0x76cea17602ec5f32ull},
    {"reg_rdft_44100st_lcg", 44100, 2, 0, 4, RegSignal::kLcgFull, 0, 0, 0xfba5bd4cecc3888full},
    {"reg_rdft_48000st_quiet_l6",
     48000,
     2,
     0,
     6,
     RegSignal::kLcgQuiet,
     0,
     0,
     0xc887c2377216c7a2ull},
    {"reg_rdft_22050st_alt", 22050, 2, 0, 4, RegSignal::kAlternating, 0, 0, 0x96d6306efad5be4eull},
    {"reg_rdft_44100mo_imp", 44100, 1, 0, 4, RegSignal::kImpulse, 0, 0, 0x27f428e9abaf22b8ull},
    {"reg_dct_8000mo_lcg_l6", 8000, 1, 1, 6, RegSignal::kLcgFull, 0, 0, 0xcb18830fa761b70bull},
    {"reg_dct_8000st_quiet_b2_l0",
     8000,
     2,
     5,
     0,
     RegSignal::kLcgQuiet,
     0,
     0,
     0x46a82d0388ff54e9ull},
    {"reg_dct_11025st_sparse", 11025, 2, 1, 4, RegSignal::kSparse, 0, 0, 0x9c0c55823352caaeull},
    {"reg_dct_22050mo_lcg_b2", 22050, 1, 5, 4, RegSignal::kLcgFull, 0, 0, 0x792ff27eb9aa911full},
    {"reg_dct_32000st_alt_b2_l0",
     32000,
     2,
     5,
     0,
     RegSignal::kAlternating,
     0,
     0,
     0x86241a9f88c5a8b0ull},
    {"reg_dct_44100st_band24_l6",
     44100,
     2,
     1,
     6,
     RegSignal::kBand24,
     1438,
     1439,
     0x125d85a053172701ull},
    {"reg_dct_44100st_band24_b2_l6",
     44100,
     2,
     5,
     6,
     RegSignal::kBand24,
     1438,
     1439,
     0x9e758b802fdd1858ull},
    {"reg_dct_44100mo_imp_l0", 44100, 1, 1, 0, RegSignal::kImpulse, 0, 0, 0x14c86ac97a79cb03ull},
    {"reg_dct_48000st_band24_b2_l6",
     48000,
     2,
     5,
     6,
     RegSignal::kBand24,
     1322,
     1323,
     0x901edc68199b8c5eull},
    {"reg_dct_48000mo_lcg_b2", 48000, 1, 5, 4, RegSignal::kLcgFull, 0, 0, 0xfe577812d1e20384ull},
    {"reg_dct_32000mo_quiet_l6", 32000, 1, 1, 6, RegSignal::kLcgQuiet, 0, 0, 0xf905fc2b08a2c7b2ull},
    {"reg_dct_44100mo_silence_l6",
     44100,
     1,
     1,
     6,
     RegSignal::kSilence,
     0,
     0,
     0x9f9a2172cbcfafd2ull},
}};

}  // namespace

BINK2_TEST(audio_encoder_v1_mono_roundtrip) {
    check_audio_roundtrip(11025, 1, bink2::audio_flags::kDCT, 3);
}

BINK2_TEST(audio_encoder_v1_stereo_roundtrip) {
    check_audio_roundtrip(22050, 2, bink2::audio_flags::kDCT, 2);
}

BINK2_TEST(audio_encoder_v2_mono_roundtrip) {
    check_audio_roundtrip(44100, 1, bink2::audio_flags::kVersion2, 2);
}

BINK2_TEST(audio_encoder_v2_stereo_roundtrip) {
    check_audio_roundtrip(22050, 2, bink2::audio_flags::kVersion2, 2);
}

BINK2_TEST(audio_encoder_all_rates_roundtrip) {
    using namespace bink2;

    for (const uint32_t rate : {8000u, 11025u, 22050u, 32000u, 44100u, 48000u}) {
        for (const uint32_t channels : {1u, 2u}) {
            for (const uint32_t flags :
                 {0u, audio_flags::kDCT, audio_flags::kDCT | audio_flags::kVersion2}) {
                check_audio_roundtrip(rate, channels, flags, 3, 0);
            }
        }
    }
}

BINK2_TEST(audio_encoder_stream_scheduling) {
    using namespace bink2;

    // 44100 stereo 1 s (15 fps): RAD schedule is [18,1,2,1,1,0,...].
    {
        BinkAudioEncoderOptions o;
        o.sample_rate = 44100;
        o.channels = 2;
        o.flags = audio_flags::kDCT;
        o.level = 4;

        auto enc = BinkAudioEncoder::create(o);
        CHECK(enc.has_value());

        std::vector<int16_t> pcm(44100u * 2u, 0);
        for (size_t i = 0; i < pcm.size(); ++i) {
            const double t = static_cast<double>(i / 2) / 44100.0;
            pcm[i] = static_cast<int16_t>(
                std::lrint(6000.0 * std::sin(2.0 * 3.141592653589793 * 440.0 * t)));
        }

        auto chunks = enc->encode_stream(pcm, 15, 1, 15);
        CHECK(chunks.has_value());
        CHECK_EQ(chunks->size(), 15u);

        const std::array<uint32_t, 15> expected_unpacked = {
            {138240, 7680, 15360, 7680, 7440, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};
        for (size_t i = 0; i < expected_unpacked.size(); ++i) {
            CHECK_EQ((*chunks)[i].unpacked_bytes, expected_unpacked[i]);
            CHECK_EQ((*chunks)[i].data.empty(), expected_unpacked[i] == 0u);
        }

        // sum of unpacked bytes must equal source PCM bytes
        uint64_t sum = 0;
        for (const auto& c : *chunks) {
            sum += c.unpacked_bytes;
        }
        CHECK_EQ(sum, 176400ull);

        // Data chunks carry the unpacked dword and non-empty frame bytes.
        CHECK((*chunks)[0].data.size() > 4u);
        CHECK_EQ(
            static_cast<uint32_t>((*chunks)[0].data[0])
                | (static_cast<uint32_t>((*chunks)[0].data[1]) << 8)
                | (static_cast<uint32_t>((*chunks)[0].data[2]) << 16)
                | (static_cast<uint32_t>((*chunks)[0].data[3]) << 24),
            138240u);
    }
    // 11025 mono with AVI dword padding (22052 PCM bytes, 11026 samples).
    {
        BinkAudioEncoderOptions o;
        o.sample_rate = 11025;
        o.channels = 1;
        o.flags = audio_flags::kDCT;
        o.level = 4;

        auto enc = BinkAudioEncoder::create(o);
        CHECK(enc.has_value());

        std::vector<int16_t> pcm(11026u, 0);
        auto chunks = enc->encode_stream(pcm, 15, 1, 15);
        CHECK(chunks.has_value());
        const std::array<uint32_t, 5> expected = {{17280, 960, 1920, 960, 932}};

        uint64_t sum = 0;
        for (size_t i = 0; i < chunks->size(); ++i) {
            const uint32_t got = (*chunks)[i].unpacked_bytes;

            if (i < expected.size()) {
                CHECK_EQ(got, expected[i]);
            } else {
                CHECK_EQ(got, 0u);
            }
            sum += got;
        }
        CHECK_EQ(sum, 22052ull);
    }
}

BINK2_TEST(audio_encoder_very_slow_clips) {
    using namespace bink2;

    BinkAudioEncoderOptions o;
    o.sample_rate = 8000;
    o.channels = 1;
    o.flags = audio_flags::kDCT;
    o.level = 4;

    const auto encoder = BinkAudioEncoder::create(o);
    CHECK(encoder.has_value());

    // All products have 64 bits.
    CHECK_EQ(encoder->stream_bytes(1, 0x80000000u, 4), uint64_t{16000} << 33);
    CHECK_EQ(encoder->stream_bytes(1, 100, 3), 4800000ull);

    // Silence up to the end of the clip, but not if a frame would need more than 4 GB.
    const auto slow = encoder->encode_stream(std::span<const int16_t>{}, 1, 100, 3);
    CHECK(slow.has_value());
    CHECK_EQ((*slow)[1].unpacked_bytes / 1600000u, 1u);
    CHECK(!encoder->encode_stream(std::span<const int16_t>{}, 1, 0x80000000u, 4).has_value());
}

BINK2_TEST(clip_sound_of_the_first_pass) {
    using namespace bink2;

    SoundClip quiet;
    quiet.rate = 22050;
    quiet.channels = 1;
    quiet.bits = 16;

    for (uint32_t i = 0; i < 44100; ++i) {
        const auto v = static_cast<int16_t>(900.0 * std::sin(0.05 * i));
        quiet.data.push_back(static_cast<uint8_t>(v));
        quiet.data.push_back(static_cast<uint8_t>(v >> 8));
    }
    quiet.total_bytes = quiet.data.size();

    ClipSoundOptions options;
    options.fps_num = 4;
    options.frame_count = 8;
    options.two_pass = true;

    const auto sizes = [](const RateAudioTrack& track) {
        std::vector<uint32_t> all;
        for (const RateAudioStep& step : track.steps) {
            all.push_back(step.block_bytes);
        }

        return all;
    };

    // The level is measured during the first pass, which decides the data rate.
    const auto plain = encode_clip_sound(quiet, options);

    options.normalize = SoundNormalize::kPeak;
    options.normalize_level = 1.0f;
    const auto louder = encode_clip_sound(quiet, options);

    options.two_pass = false;
    const auto one_pass = encode_clip_sound(quiet, options);

    CHECK(plain.has_value() && louder.has_value() && one_pass.has_value());
    CHECK(plain->chunks[0][0].data != louder->chunks[0][0].data);
    CHECK(louder->chunks[0][0].data == one_pass->chunks[0][0].data);
    CHECK(sizes(louder->budget[0]) == sizes(plain->budget[0]));
    CHECK(sizes(one_pass->budget[0]) != sizes(plain->budget[0]));
    CHECK_EQ(louder->analysis_bytes, plain->analysis_bytes);
}

BINK2_TEST(audio_encoder_reset_and_state) {
    using namespace bink2;

    BinkAudioEncoderOptions o;
    o.sample_rate = 44100;
    o.channels = 1;
    o.flags = audio_flags::kDCT;
    o.level = 4;

    auto enc = BinkAudioEncoder::create(o);
    CHECK(enc.has_value());

    const uint32_t n = enc->frame_samples();
    std::vector<int16_t> win(static_cast<size_t>(n), 0);

    for (uint32_t i = 0; i < n; ++i) {
        win[i] = static_cast<int16_t>(
            std::lrint(4000.0 * std::sin(2.0 * 3.141592653589793 * 523.25 * i / 44100.0)));
    }

    auto f0a = enc->encode_frame(win);
    CHECK(f0a.has_value());
    auto f1a = enc->encode_frame(win);
    CHECK(f1a.has_value());

    enc->reset();

    auto f0b = enc->encode_frame(win);
    auto f1b = enc->encode_frame(win);
    CHECK(f0b.has_value());
    CHECK(f1b.has_value());

    CHECK(*f0a == *f0b);
    CHECK(*f1a == *f1b);  // frame 1 depends on shared tonal state from frame 0
    CHECK(*f0a != *f1a);
}

BINK2_TEST(audio_encoder_regress_exact_streams) {
    using namespace bink2;

    for (const RegStreamCase& c : kRegStreamCases) {
        BinkAudioEncoderOptions o;
        o.sample_rate = c.rate;
        o.channels = c.channels;
        o.flags = c.flags;
        o.level = c.level;

        auto enc = BinkAudioEncoder::create(o);
        CHECK(enc.has_value());

        auto pcm = reg_pcm(c.signal, c.rate, c.channels, c.rate, c.k0, c.k1);
        auto chunks = enc->encode_stream(pcm, 15, 1, 15);
        CHECK(chunks.has_value());
        CHECK_EQ(chunks->size(), 15u);

        const uint64_t got = hash_audio_chunks(*chunks);
        if (got != c.expected_hash) {
            std::fprintf(
                stderr,
                "  [regress] %s got=%016llx expected=%016llx\n",
                c.name,
                static_cast<unsigned long long>(got),
                static_cast<unsigned long long>(c.expected_hash));
            CHECK(false);
        }
    }
}

BINK2_TEST(audio_encoder_regress_stream_fit_and_fractional_schedule) {
    using namespace bink2;

    // /Loop: 0.37 s of stereo audio wrapped into a 2 s video (30 frames).
    {
        BinkAudioEncoderOptions o;
        o.sample_rate = 44100;
        o.channels = 2;
        o.flags = audio_flags::kDCT;
        o.level = 4;

        auto enc = BinkAudioEncoder::create(o);
        CHECK(enc.has_value());

        const auto src = reg_pcm(RegSignal::kLcgFull, 44100, 2, 16317);
        const auto read = [&src, at = size_t{0}](std::span<int16_t> out) mutable {
            for (int16_t& v : out) {
                v = src[at++ % src.size()];
            }

            return out.size();
        };

        auto chunks = enc->encode_stream(read, 15, 1, 30);
        CHECK(chunks.has_value());
        CHECK_EQ(chunks->size(), 30u);
        CHECK_EQ(hash_audio_chunks(*chunks), 0xb5d33eb4c5318788ull);
    }

    // Short stream padded with silence to the video length.
    {
        BinkAudioEncoderOptions o;
        o.sample_rate = 44100;
        o.channels = 2;
        o.flags = audio_flags::kDCT;
        o.level = 4;

        auto enc = BinkAudioEncoder::create(o);
        CHECK(enc.has_value());

        auto chunks = enc->encode_stream(reg_pcm(RegSignal::kLcgFull, 44100, 2, 3), 15, 1, 30);
        CHECK(chunks.has_value());
        CHECK_EQ(chunks->size(), 30u);
        CHECK_EQ(hash_audio_chunks(*chunks), 0x3c30b9a63aa810e1ull);
    }

    // Fractional 30000/1001 fps schedule with the RAD floor target length.
    {
        BinkAudioEncoderOptions o;
        o.sample_rate = 44100;
        o.channels = 2;
        o.flags = audio_flags::kDCT;
        o.level = 4;

        auto enc = BinkAudioEncoder::create(o);
        CHECK(enc.has_value());

        CHECK_EQ(enc->stream_bytes(30000, 1001, 30), 44144ull * 4u);
        auto chunks =
            enc->encode_stream(reg_pcm(RegSignal::kLcgFull, 44100, 2, 44144), 30000, 1001, 30);
        CHECK(chunks.has_value());
        CHECK_EQ(chunks->size(), 30u);
        CHECK_EQ(hash_audio_chunks(*chunks), 0x99ff390a2b8be1bdull);
    }
}

BINK2_TEST(audio_encoder_rad_oracle_exact_chunks) {
    // Optional exact-byte oracle. Point BINK_AUDIO_PROBE_DIR at the probe
    // root containing out/*.bik|*.bk2 and in/*.wav (the bink_audio probe
    // corpus). Every audio chunk payload must match RAD's byte-for-byte.
    const char* root_env = std::getenv("BINK_AUDIO_PROBE_DIR");
    if (root_env == nullptr || *root_env == '\0') {
        return;
    }

    const std::filesystem::path root(root_env);
    size_t matched = 0;

    for (const OracleCase& oc : kOracleCases) {
        const auto probe_path = root / "out" / oc.probe;
        const auto wav_path = root / "in" / oc.wav;

        if (!std::filesystem::exists(probe_path) || !std::filesystem::exists(wav_path)) {
            continue;
        }

        RadProbe rp;
        WavInfo wi;
        if (!read_rad_probe(probe_path, rp) || !read_wav_padded(wav_path, wi)) {
            std::cerr << "  [oracle] failed to read " << oc.probe << " / " << oc.wav << "\n";
            CHECK(false);
        }

        bink2::BinkAudioEncoderOptions o;
        o.sample_rate = wi.rate;
        o.channels = wi.channels;
        o.flags = rp.audio_flags;
        o.level = oc.level;

        auto enc = bink2::BinkAudioEncoder::create(o);
        if (!enc) {
            std::cerr << "  [oracle] create failed " << oc.probe << "\n";
            CHECK(false);
        }

        auto chunks = enc->encode_stream(wi.pcm, rp.fps_num, rp.fps_den, rp.video_frames);
        if (!chunks) {
            std::cerr << "  [oracle] encode failed " << oc.probe << "\n";
            CHECK(false);
        }
        CHECK_EQ(chunks->size(), rp.chunks.size());

        for (size_t fi = 0; fi < rp.chunks.size(); ++fi) {
            if ((*chunks)[fi].data != rp.chunks[fi]) {
                std::cerr << "  [oracle] mismatch " << oc.probe << " video frame " << fi
                          << " ours=" << (*chunks)[fi].data.size()
                          << " rad=" << rp.chunks[fi].size() << "\n";
                CHECK(false);
            }
        }
        ++matched;
    }

    CHECK(matched > 0u);
    std::cout << "    oracle matched " << matched << " RAD probes byte-for-byte\n";
}
