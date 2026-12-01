#include "bink2/audio.hpp"
#include "bink2/cpu_features.hpp"
#include "bink2/fft.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

#if BINK2_X86_64_SIMD
#include <emmintrin.h>
#include <tmmintrin.h>
#endif

namespace bink2 {

namespace {

constexpr std::array<uint32_t, 25> kBandTopFreq = {{
    0, 100, 200, 300, 400, 510, 630, 770, 920, 1080, 1270, 1480, 1720,
    2000, 2320, 2700, 3150, 3700, 4400, 5300, 6400, 7700, 9500, 12000, 15500
}};

constexpr std::array<uint8_t, 16> kAudRleLens = {{
    2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15, 16, 32, 64
}};

// Lazy-initialized exact IEEE-754 tables matching Bink2XboxOne.dll / Bink2Scarlett.dll.c.
struct AudioTables {
    std::array<float, 96> undecibel{};
    std::array<float, 24> invertbins{};

    AudioTables() noexcept {
        for (int i = 0; i < 96; ++i) {
            undecibel[i] = static_cast<float>(std::pow(10.0, static_cast<double>(i) * 0.0664));
        }
        for (int i = 0; i < 24; ++i) {
            invertbins[i] = std::ldexp(1.0f, i - 23);
        }
    }
};

const AudioTables& audio_tables() noexcept {
    static const AudioTables t;
    return t;
}

// Bounds-checked LSB-first arbitrary-bit reader over a byte buffer.
[[nodiscard]] inline uint32_t read_bits_at(const uint8_t* data, size_t size_bytes,
                                           size_t& bit_pos, uint32_t nbits) noexcept {
    if (nbits == 0) return 0u;
    const size_t byte_off = bit_pos >> 3;
    const uint32_t bit_sh = static_cast<uint32_t>(bit_pos & 7u);
    bit_pos += nbits;

    uint64_t w = 0;
    if (byte_off < size_bytes) {
        const size_t avail = std::min<size_t>(8, size_bytes - byte_off);
        std::memcpy(&w, data + byte_off, avail);
    }
    const uint64_t shifted = w >> bit_sh;
    if (nbits == 32) return static_cast<uint32_t>(shifted);
    return static_cast<uint32_t>(shifted) & ((1u << nbits) - 1u);
}

[[nodiscard]] inline float read_bink_float29(const uint8_t* data, size_t size_bytes, size_t& bit_pos) noexcept {
    const uint32_t exp  = read_bits_at(data, size_bytes, bit_pos, 5);
    const uint32_t mant = read_bits_at(data, size_bytes, bit_pos, 23);
    const uint32_t sign = read_bits_at(data, size_bytes, bit_pos, 1);
    const auto& tbl = audio_tables();
    const float inv = (exp < 24u) ? tbl.invertbins[exp] : std::ldexp(1.0f, static_cast<int>(exp) - 23);
    float val = static_cast<float>(mant) * inv;
    if (sign != 0) {
        uint32_t bits = std::bit_cast<uint32_t>(val);
        bits ^= 0x80000000u;
        val = std::bit_cast<float>(bits);
    }
    return val;
}

// ============================================================================
// CrossFade (Scalar + SSE2)
// ============================================================================

void crossfade_s16_scalar(int16_t* cur, const int16_t* prev, uint32_t k, uint32_t shift) noexcept {
    for (uint32_t i = 0; i < k; ++i) {
        const int32_t v = (static_cast<int32_t>(cur[i]) * static_cast<int32_t>(i) +
                           static_cast<int32_t>(prev[i]) * static_cast<int32_t>(k - i)) >> shift;
        cur[i] = clamp_i16(v);
    }
}

#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))

__attribute__((target("sse2")))
void crossfade_s16_sse2(int16_t* cur, const int16_t* prev, uint32_t k, uint32_t shift) noexcept {
    const __m128i vk = _mm_set1_epi16(static_cast<int16_t>(k));
    const __m128i vstep = _mm_set1_epi16(8);
    __m128i vi = _mm_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7);
    const __m128i vshift = _mm_cvtsi32_si128(static_cast<int>(shift));

    uint32_t i = 0;
    for (; i + 8 <= k; i += 8) {
        const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cur + i));
        const __m128i p = _mm_loadu_si128(reinterpret_cast<const __m128i*>(prev + i));
        const __m128i wk = _mm_sub_epi16(vk, vi);

        // Interleave (cur, prev) and (i, k - i) -> _mm_madd_epi16 computes cur*i + prev*(k-i) in 32-bit!
        const __m128i cp_lo = _mm_unpacklo_epi16(c, p);
        const __m128i cp_hi = _mm_unpackhi_epi16(c, p);
        const __m128i iw_lo = _mm_unpacklo_epi16(vi, wk);
        const __m128i iw_hi = _mm_unpackhi_epi16(vi, wk);

        const __m128i sum_lo = _mm_sra_epi32(_mm_madd_epi16(cp_lo, iw_lo), vshift);
        const __m128i sum_hi = _mm_sra_epi32(_mm_madd_epi16(cp_hi, iw_hi), vshift);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(cur + i), _mm_packs_epi32(sum_lo, sum_hi));

        vi = _mm_add_epi16(vi, vstep);
    }
    if (i < k) {
        crossfade_s16_scalar(cur + i, prev + i, k - i, shift);
    }
}

// ============================================================================
// Bink Audio v2 Split Mag/Sign Run Unpacker (SSSE3 + Scalar)
// ============================================================================

struct V2UnpackTables {
    alignas(16) std::array<std::array<uint8_t, 16>, 16> shuf{};
    alignas(16) std::array<std::array<uint16_t, 8>, 16> mul{};

    constexpr V2UnpackTables() noexcept {
        for (int nb = 1; nb <= 15; ++nb) {
            for (int i = 0; i < 8; ++i) {
                const int bit = i * nb;
                const uint8_t b = static_cast<uint8_t>(bit >> 3);
                shuf[nb][2 * i]     = b;
                shuf[nb][2 * i + 1] = static_cast<uint8_t>(b + 1);
                mul[nb][i]          = static_cast<uint16_t>(0x8080u >> (bit & 7));
            }
        }
    }
};

constexpr V2UnpackTables kV2UnpackTables{};

// Unpacks 8 consecutive `nbits`-bit unsigned values starting at `(base, mag_bit_pos)` into `out_mag[8]`.
__attribute__((target("ssse3")))
inline void unpack8_ssse3(const uint8_t* base, size_t mag_bit_pos, uint32_t nbits, uint16_t out_mag[8]) noexcept {
    const uint32_t sh = static_cast<uint32_t>(mag_bit_pos & 7u);
    const __m128i vmask  = _mm_set1_epi16(static_cast<int16_t>((1u << nbits) - 1u));
    const __m128i vff    = _mm_set1_epi16(0x00FF);
    const __m128i v01    = _mm_set1_epi8(1);

    const __m128i base_shuf = _mm_load_si128(reinterpret_cast<const __m128i*>(kV2UnpackTables.shuf[nbits].data()));
    const __m128i base_mul  = _mm_load_si128(reinterpret_cast<const __m128i*>(kV2UnpackTables.mul[nbits].data()));

    // Shift multipliers right by `sh`; lanes where high byte becomes 0 wrapped into next byte!
    const __m128i shifted_mul = _mm_srl_epi16(base_mul, _mm_cvtsi32_si128(static_cast<int>(sh)));
    const __m128i lo_mul      = _mm_and_si128(shifted_mul, vff);
    const __m128i wrapped     = _mm_cmpeq_epi16(lo_mul, shifted_mul); // 0xFFFF if high byte was 0
    // Subtracting 0xFF (-1) adds +1 to both shuffle bytes of wrapped lanes!
    const __m128i shuf_lo     = _mm_sub_epi8(base_shuf, wrapped);
    const __m128i shuf_hi     = _mm_add_epi8(shuf_lo, v01);
    const __m128i mul_adj     = _mm_add_epi16(lo_mul, lo_mul); // 2 * (0x80 >> rem) = 0x100 >> rem

    const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + (mag_bit_pos >> 3)));
    const __m128i w0  = _mm_shuffle_epi8(raw, shuf_lo);
    __m128i val = _mm_srli_epi16(_mm_mullo_epi16(w0, mul_adj), 8);
    if (nbits > 8) {
        const __m128i w1 = _mm_shuffle_epi8(raw, shuf_hi);
        const __m128i hi = _mm_and_si128(_mm_mullo_epi16(w1, mul_adj), _mm_set1_epi16(static_cast<int16_t>(0xFF00)));
        val = _mm_or_si128(val, hi);
    }
    val = _mm_and_si128(val, vmask);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out_mag), val);
}

#endif // BINK2_X86_64_SIMD

} // namespace

// ============================================================================
// AudioRing Implementation
// ============================================================================

void AudioRing::write(std::span<const uint8_t> data) noexcept {
    if (data.empty() || storage.empty()) return;
    const uint8_t* src = data.data();
    size_t len = data.size();

    if (skip_bytes > 0) {
        const size_t skip = std::min<size_t>(len, skip_bytes);
        src += skip;
        len -= skip;
        skip_bytes -= static_cast<uint32_t>(skip);
    }

    const size_t cap = storage.size();
    const size_t to_copy = std::min(len, free_bytes());
    if (to_copy == 0) return;

    const size_t first = std::min(to_copy, cap - write_pos);
    std::memcpy(storage.data() + write_pos, src, first);
    if (to_copy > first) {
        std::memcpy(storage.data(), src + first, to_copy - first);
    }
    write_pos = (write_pos + to_copy) % cap;
    used_bytes += to_copy;
    written_bytes += static_cast<uint32_t>(to_copy);
}

size_t AudioRing::read(std::span<uint8_t> dst) noexcept {
    if (dst.empty() || used_bytes == 0 || storage.empty()) return 0;
    const size_t cap = storage.size();
    const size_t to_read = std::min(dst.size(), used_bytes);
    const size_t first = std::min(to_read, cap - read_pos);
    std::memcpy(dst.data(), storage.data() + read_pos, first);
    if (to_read > first) {
        std::memcpy(dst.data() + first, storage.data(), to_read - first);
    }
    read_pos = (read_pos + to_read) % cap;
    used_bytes -= to_read;
    return to_read;
}

void AudioRing::write_silence(size_t count) noexcept {
    if (count == 0 || storage.empty()) return;
    const size_t cap = storage.size();
    const size_t to_fill = std::min(count, free_bytes());
    const size_t first = std::min(to_fill, cap - write_pos);
    std::memset(storage.data() + write_pos, 0, first);
    if (to_fill > first) {
        std::memset(storage.data(), 0, to_fill - first);
    }
    write_pos = (write_pos + to_fill) % cap;
    used_bytes += to_fill;
}

void AudioRing::discard(size_t count) noexcept {
    if (storage.empty()) return;
    const size_t drop = std::min(count, used_bytes);
    read_pos = (read_pos + drop) % storage.size();
    used_bytes -= drop;
}

// ============================================================================
// AudioDecoder Implementation
// ============================================================================

std::atomic<bool>& AudioDecoder::force_scalar() noexcept {
    static std::atomic<bool> flag{false};
    return flag;
}

void AudioDecoder::crossfade_s16(int16_t* cur, const int16_t* prev,
                                 uint32_t k_samples, uint32_t shift) noexcept {
#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
    if (!force_scalar().load(std::memory_order_relaxed) && cpu_features().sse2 && k_samples >= 8) {
        crossfade_s16_sse2(cur, prev, k_samples, shift);
        return;
    }
#endif
    crossfade_s16_scalar(cur, prev, k_samples, shift);
}

size_t AudioDecoder::decode_v2_run_to_float(float* out, const uint8_t* base,
                                            size_t mag_bit_pos, size_t sign_bit_pos,
                                            size_t count, uint32_t nbits,
                                            const float* band_quant, const uint32_t* bands,
                                            uint32_t& band_idx, uint32_t coeff_start) noexcept {
    const size_t total_dummy_bytes = ((sign_bit_pos + count + 64u) >> 3) + 16u;
    size_t idx = 0;

#if BINK2_X86_64_SIMD && (defined(__GNUC__) || defined(__clang__))
    const bool use_ssse3 = !force_scalar().load(std::memory_order_relaxed) && cpu_features().ssse3;
    if (use_ssse3) {
        for (; idx + 8 <= count; idx += 8) {
            alignas(16) uint16_t mags[8];
            unpack8_ssse3(base, mag_bit_pos, nbits, mags);
            mag_bit_pos += 8u * nbits;

            for (size_t k = 0; k < 8; ++k) {
                const uint32_t j = coeff_start + static_cast<uint32_t>(idx + k);
                while (2u * bands[band_idx] <= j) ++band_idx;
                const float q = band_quant[band_idx - 1u];
                const uint16_t m = mags[k];
                if (m == 0) {
                    out[idx + k] = 0.0f;
                } else {
                    const uint32_t sign = read_bits_at(base, total_dummy_bytes, sign_bit_pos, 1);
                    const int32_t sm = sign ? -static_cast<int32_t>(m) : static_cast<int32_t>(m);
                    out[idx + k] = static_cast<float>(sm) * q;
                }
            }
        }
    }
#endif

    for (; idx < count; ++idx) {
        const uint32_t j = coeff_start + static_cast<uint32_t>(idx);
        while (2u * bands[band_idx] <= j) ++band_idx;
        const float q = band_quant[band_idx - 1u];
        const uint32_t m = read_bits_at(base, total_dummy_bytes, mag_bit_pos, nbits);
        if (m == 0) {
            out[idx] = 0.0f;
        } else {
            const uint32_t sign = read_bits_at(base, total_dummy_bytes, sign_bit_pos, 1);
            const int32_t sm = sign ? -static_cast<int32_t>(m) : static_cast<int32_t>(m);
            out[idx] = static_cast<float>(sm) * q;
        }
    }

    return sign_bit_pos;
}

Expected<void> AudioDecoder::open(uint32_t sample_rate, uint32_t channels, uint32_t flags) {
    if (sample_rate == 0 || (channels != 1 && channels != 2)) {
        return std::unexpected(Error{ErrorCode::InvalidArgument, "Invalid audio sample rate or channel count."});
    }

    fft::init();

    // Bink Audio v2 forces DCT mode; mono clears planar stereo.
    if ((flags & audio_flags::kVersion2) != 0) flags |= audio_flags::kDCT;
    if (channels == 1) flags &= ~audio_flags::kPlanarStereo;

    uint32_t flen = 2048;
    float scale   = std::bit_cast<float>(0x3d3504f3u); // 2 / sqrt(2048)
    if (sample_rate < 22050u) {
        flen  = 512;
        scale = std::bit_cast<float>(0x3db504f3u);     // 2 / sqrt(512)
    } else if (sample_rate < 44100u) {
        flen  = 1024;
        scale = std::bit_cast<float>(0x3d800000u);     // 2 / sqrt(1024)
    }

    const uint32_t out_bytes = 2u * channels * flen;
    const uint32_t ov_bytes  = out_bytes >> 4;
    if (ov_bytes != 64u && ov_bytes != 128u && ov_bytes != 256u && ov_bytes != 512u) {
        return std::unexpected(Error{ErrorCode::UnsupportedFeature, "Unsupported audio overlap size."});
    }

    uint32_t eff_freq  = sample_rate;
    uint32_t eff_flen  = flen;
    uint32_t eff_chans = channels;

    if ((flags & audio_flags::kDCT) == 0) {
        eff_freq  *= channels;
        eff_flen  *= channels;
        eff_chans  = 1;
        if (channels == 2) {
            if (eff_flen == 2048)      scale = std::bit_cast<float>(0x3d3504f3u);
            else if (eff_flen == 4096) scale = std::bit_cast<float>(0x3d000000u);
        }
        if (eff_flen > 2048u) {
            return std::unexpected(Error{ErrorCode::UnsupportedFeature, "RDFT frame length > 2048 not supported."});
        }
    }

    sample_rate_   = sample_rate;
    orig_channels_ = channels;
    num_channels_  = eff_chans;
    flags_         = flags;
    frame_len_     = eff_flen;
    output_bytes_  = out_bytes;
    overlap_bytes_ = ov_bytes;
    overlap_shift_ = static_cast<uint32_t>(std::countr_zero(ov_bytes >> 1));
    idct_scale_    = scale;
    first_frame_   = true;

    // Build critical bands matching BinkAudioDecompressOpenBink.
    const uint32_t half_freq = (eff_freq + 1u) >> 1;
    uint32_t nb = 0;
    while (nb < 25u && kBandTopFreq[nb] < half_freq) {
        ++nb;
    }
    num_bands_ = nb;
    for (uint32_t i = 0; i < nb; ++i) {
        const uint32_t b = static_cast<uint32_t>((static_cast<uint64_t>(kBandTopFreq[i]) * (eff_flen >> 1)) / half_freq);
        bands_[i] = std::max<uint32_t>(1u, b);
    }
    bands_[nb] = eff_flen >> 1;

    overlap_buf_.assign(ov_bytes / sizeof(int16_t), 0);
    work_coeffs_.assign(eff_flen, 0.0f);
    work_temp_.assign(eff_flen, 0.0f);
    work_pcm_.assign(out_bytes / sizeof(int16_t), 0);

    return {};
}

void AudioDecoder::reset() noexcept {
    first_frame_ = true;
    std::fill(overlap_buf_.begin(), overlap_buf_.end(), int16_t{0});
}

void AudioDecoder::decode_channel_v1(float* coeffs, const uint8_t* data,
                                     size_t size_bytes, size_t& bit_pos) noexcept {
    const auto& tbl = audio_tables();
    coeffs[0] = read_bink_float29(data, size_bytes, bit_pos);
    coeffs[1] = read_bink_float29(data, size_bytes, bit_pos);

    std::array<float, 26> q{};
    for (uint32_t b = 0; b < num_bands_; ++b) {
        const uint32_t raw = read_bits_at(data, size_bytes, bit_pos, 8);
        q[b] = tbl.undecibel[std::min(raw, 95u)];
    }

    uint32_t band_idx = 1;
    uint32_t i = 2;
    const size_t total_bits = size_bytes * 8u;
    while (i < frame_len_) {
        const uint32_t is_rle = read_bits_at(data, size_bytes, bit_pos, 1);
        uint32_t run_len = 8;
        if (is_rle != 0) {
            run_len = 8u * kAudRleLens[read_bits_at(data, size_bytes, bit_pos, 4)];
        }
        const uint32_t width = read_bits_at(data, size_bytes, bit_pos, 4);
        const uint32_t end   = std::min(i + run_len, frame_len_);
        const uint32_t count = end - i;

        if (width == 0) {
            std::fill_n(coeffs + i, count, 0.0f);
            while (band_idx < num_bands_ && 2u * bands_[band_idx] <= end) ++band_idx;
            i = end;
            continue;
        }

        // Exact v1 overflow guard matching read_channel_data
        if ((bit_pos >> 3) + (((width + 1u) * count + 9u) >> 3) > size_bytes && bit_pos >= total_bits) {
            std::fill_n(coeffs + i, frame_len_ - i, 0.0f);
            return;
        }

        for (uint32_t j = i; j < end; ++j) {
            while (band_idx < num_bands_ && 2u * bands_[band_idx] <= j) ++band_idx;
            const float cur_q = q[band_idx - 1u];
            const uint32_t mag = read_bits_at(data, size_bytes, bit_pos, width);
            if (mag == 0) {
                coeffs[j] = 0.0f;
            } else {
                const uint32_t sign = read_bits_at(data, size_bytes, bit_pos, 1);
                coeffs[j] = static_cast<float>(mag) * (sign ? -cur_q : cur_q);
            }
        }
        i = end;
    }
}

void AudioDecoder::decode_channel_v2(float* coeffs, const uint8_t* data,
                                     size_t size_bytes, size_t& bit_pos) noexcept {
    const auto& tbl = audio_tables();
    coeffs[0] = read_bink_float29(data, size_bytes, bit_pos);
    coeffs[1] = read_bink_float29(data, size_bytes, bit_pos);

    std::array<float, 26> q{};
    for (uint32_t b = 0; b < num_bands_; ++b) {
        const uint32_t raw = read_bits_at(data, size_bytes, bit_pos, 7);
        q[b] = tbl.undecibel[std::min(raw, 95u)];
    }

    uint32_t band_idx = 1;
    uint32_t i = 2;
    const size_t total_bits = size_bytes * 8u;
    while (i < frame_len_) {
        const uint32_t is_rle = read_bits_at(data, size_bytes, bit_pos, 1);
        uint32_t run_len = 8;
        if (is_rle != 0) {
            run_len = 8u * kAudRleLens[read_bits_at(data, size_bytes, bit_pos, 4)];
        }
        const uint32_t width = read_bits_at(data, size_bytes, bit_pos, 4);
        const uint32_t end   = std::min(i + run_len, frame_len_);
        const uint32_t count = end - i;

        if (width == 0) {
            std::fill_n(coeffs + i, count, 0.0f);
            while (band_idx < num_bands_ && 2u * bands_[band_idx] <= end) ++band_idx;
            i = end;
            continue;
        }

        const size_t mag_pos  = bit_pos;
        const size_t sign_pos = mag_pos + static_cast<size_t>(count) * width;
        // Guard: ensure reading magnitudes + worst-case signs (plus SSSE3 16-byte load window) stays in bounds.
        if (sign_pos > total_bits) {
            std::fill_n(coeffs, frame_len_, 0.0f);
            return;
        }

        // Copy tail to a small padded stack buffer if near end of packet so SSSE3 16B load never overreads!
        const size_t mag_start_byte = mag_pos >> 3;
        const size_t needed_end_byte = ((sign_pos + count + 7u) >> 3);
        if (needed_end_byte + 16u <= size_bytes) {
            bit_pos = decode_v2_run_to_float(coeffs + i, data, mag_pos, sign_pos, count, width,
                                             q.data(), bands_.data(), band_idx, i);
        } else {
            const size_t copy_len = (mag_start_byte < size_bytes) ? (size_bytes - mag_start_byte) : 0u;
            std::vector<uint8_t> padded(std::max(copy_len, (needed_end_byte - mag_start_byte)) + 32u, 0);
            if (copy_len > 0) std::memcpy(padded.data(), data + mag_start_byte, copy_len);
            const size_t rel_mag  = mag_pos - mag_start_byte * 8u;
            const size_t rel_sign = sign_pos - mag_start_byte * 8u;
            const size_t end_rel  = decode_v2_run_to_float(coeffs + i, padded.data(), rel_mag, rel_sign, count, width,
                                                           q.data(), bands_.data(), band_idx, i);
            bit_pos = mag_start_byte * 8u + end_rel;
        }
        i = end;
    }
}

size_t AudioDecoder::decode_frame(std::span<const uint8_t> packet,
                                  AudioRing& ring,
                                  AudioRing* ring_r) noexcept {
    if (!is_open() || packet.empty()) return 0;

    size_t bit_pos = 0;
    if ((flags_ & audio_flags::kDCT) != 0) {
        bit_pos += 2; // DCT frames always skip 2 LSB bits before channel 0.
    }

    const bool is_v2     = (flags_ & audio_flags::kVersion2) != 0;
    const bool is_planar = (flags_ & audio_flags::kPlanarStereo) != 0 && orig_channels_ == 2;
    const bool is_dct    = (flags_ & audio_flags::kDCT) != 0;

    std::fill(work_pcm_.begin(), work_pcm_.end(), int16_t{0});

    if (num_channels_ == 1) {
        if (is_v2) decode_channel_v2(work_coeffs_.data(), packet.data(), packet.size(), bit_pos);
        else       decode_channel_v1(work_coeffs_.data(), packet.data(), packet.size(), bit_pos);
        if (is_dct) {
            fft::idct_to_s16(work_pcm_.data(), idct_scale_, work_temp_.data(), work_coeffs_.data(), frame_len_);
        }
    } else if (is_planar) {
        // Channel 0 into first half of work_pcm_, channel 1 into second half.
        for (uint32_t ch = 0; ch < 2; ++ch) {
            if (is_v2) decode_channel_v2(work_coeffs_.data(), packet.data(), packet.size(), bit_pos);
            else       decode_channel_v1(work_coeffs_.data(), packet.data(), packet.size(), bit_pos);
            if (is_dct) {
                fft::idct_to_s16(work_pcm_.data() + ch * frame_len_, idct_scale_,
                                 work_temp_.data(), work_coeffs_.data(), frame_len_);
            }
        }
    } else {
        // Interleaved stereo: ch0 -> even samples, ch1 -> odd samples.
        for (uint32_t ch = 0; ch < 2; ++ch) {
            if (is_v2) decode_channel_v2(work_coeffs_.data(), packet.data(), packet.size(), bit_pos);
            else       decode_channel_v1(work_coeffs_.data(), packet.data(), packet.size(), bit_pos);
            if (is_dct) {
                fft::idct_to_s16_stereo_interleave(work_pcm_.data() + ch, idct_scale_,
                                                   work_temp_.data(), work_coeffs_.data(), frame_len_);
            }
        }
    }

    // Overlap-add crossfade & ring emission.
    if (is_planar) {
        const uint32_t ch_bytes    = output_bytes_ >> 1;
        const uint32_t ch_ov_bytes = overlap_bytes_ >> 1;
        const uint32_t ch_k        = ch_ov_bytes / sizeof(int16_t);
        const uint32_t ch_shift    = overlap_shift_ - 1u;
        const uint32_t emit_bytes  = ch_bytes - ch_ov_bytes;

        int16_t* pcm_l = work_pcm_.data();
        int16_t* pcm_r = work_pcm_.data() + frame_len_;
        int16_t* ov_l  = overlap_buf_.data();
        int16_t* ov_r  = overlap_buf_.data() + ch_k;

        if (!first_frame_) {
            crossfade_s16(pcm_l, ov_l, ch_k, ch_shift);
            crossfade_s16(pcm_r, ov_r, ch_k, ch_shift);
        }
        std::memcpy(ov_l, reinterpret_cast<const uint8_t*>(pcm_l) + emit_bytes, ch_ov_bytes);
        std::memcpy(ov_r, reinterpret_cast<const uint8_t*>(pcm_r) + emit_bytes, ch_ov_bytes);

        ring.write(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(pcm_l), emit_bytes));
        if (ring_r != nullptr) {
            ring_r->write(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(pcm_r), emit_bytes));
        }
    } else {
        const uint32_t k_samples  = overlap_bytes_ / sizeof(int16_t);
        const uint32_t emit_bytes = output_bytes_ - overlap_bytes_;

        if (!first_frame_) {
            crossfade_s16(work_pcm_.data(), overlap_buf_.data(), k_samples, overlap_shift_);
        }
        std::memcpy(overlap_buf_.data(),
                    reinterpret_cast<const uint8_t*>(work_pcm_.data()) + emit_bytes,
                    overlap_bytes_);
        ring.write(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(work_pcm_.data()), emit_bytes));
    }

    first_frame_ = false;
    const size_t consumed = ((bit_pos + 31u) >> 5) * 4u;
    return std::min(consumed, packet.size());
}

uint32_t AudioDecoder::decode_chunk(std::span<const uint8_t> chunk,
                                    AudioRing& ring,
                                    bool mask_unpacked,
                                    AudioRing* ring_r) noexcept {
    if (!is_open() || chunk.size() < 4) return 0;

    uint32_t unpacked_bytes = 0;
    std::memcpy(&unpacked_bytes, chunk.data(), sizeof(uint32_t));
    if (mask_unpacked) unpacked_bytes &= 0xFFFFFFF0u;
    if (unpacked_bytes == 0) return 0;

    const uint32_t before = ring.written_bytes;
    size_t pos = 4;
    while (pos < chunk.size()) {
        const uint32_t emitted = ring.written_bytes - before;
        if (emitted >= unpacked_bytes) break;
        const size_t used = decode_frame(chunk.subspan(pos), ring, ring_r);
        if (used == 0) break;
        pos += used;
    }
    return ring.written_bytes - before;
}

// ============================================================================
// SoftwareSoundBackend Implementation
// ============================================================================

SoftwareSoundBackend::SoftwareSoundBackend(size_t buffer_bytes)
    : buffer_capacity_(buffer_bytes) {}

bool SoftwareSoundBackend::open(uint32_t freq, uint32_t channels, uint32_t /*flags*/) {
    freq_     = freq;
    channels_ = channels;
    ring_.init(buffer_capacity_);
    on_     = true;
    paused_ = false;
    return true;
}

void SoftwareSoundBackend::close() {
    ring_.reset();
    freq_     = 0;
    channels_ = 0;
}

void SoftwareSoundBackend::set_volume(int32_t volume) {
    volume_ = std::clamp(volume, 0, 65536);
}

void SoftwareSoundBackend::set_pan(int32_t pan) {
    pan_ = std::clamp(pan, 0, 65536);
}

void SoftwareSoundBackend::set_speaker_volumes(std::span<const uint32_t> volumes) {
    speaker_volumes_.assign(volumes.begin(), volumes.end());
}

bool SoftwareSoundBackend::set_on_off(bool on) {
    on_ = on;
    return on_;
}

bool SoftwareSoundBackend::pause(bool paused) {
    paused_ = paused;
    return paused_;
}

void SoftwareSoundBackend::submit_pcm(std::span<const uint8_t> pcm_s16) {
    if (!on_) return;
    ring_.write(pcm_s16);
}

size_t SoftwareSoundBackend::pull_pcm(std::span<int16_t> out_samples, bool apply_gain) noexcept {
    const size_t bytes_read = ring_.read(std::span<uint8_t>(
        reinterpret_cast<uint8_t*>(out_samples.data()),
        out_samples.size() * sizeof(int16_t)));
    const size_t count = bytes_read / sizeof(int16_t);
    if (apply_gain && count > 0) {
        const float vol = static_cast<float>(volume_) / 32768.0f;
        if (channels_ == 2) {
            const float gain_l = vol * std::min(1.0f, static_cast<float>(65536 - pan_) / 32768.0f);
            const float gain_r = vol * std::min(1.0f, static_cast<float>(pan_) / 32768.0f);
            for (size_t i = 0; i + 1 < count; i += 2) {
                out_samples[i]     = clamp_i16(static_cast<int32_t>(std::lrintf(out_samples[i]     * gain_l)));
                out_samples[i + 1] = clamp_i16(static_cast<int32_t>(std::lrintf(out_samples[i + 1] * gain_r)));
            }
        } else {
            for (size_t i = 0; i < count; ++i) {
                out_samples[i] = clamp_i16(static_cast<int32_t>(std::lrintf(out_samples[i] * vol)));
            }
        }
    }
    return count;
}

} // namespace bink2
