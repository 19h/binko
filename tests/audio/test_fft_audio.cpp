#include "support/test_harness.hpp"
#include "bink2/audio/audio.hpp"
#include "bink2/audio/fft.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

namespace {

constexpr double kPi = 3.141592653589793238462643383279502884;

// Exact reference unnormalized DCT-III:
// y[n] = sum_{k=0}^{N-1} in[k] * cos(pi*k*(2n+1)/(2N)) * scale.
std::vector<int16_t> ref_dct3_s16(const std::vector<float>& in, float scale) {
    const size_t n = in.size();
    std::vector<int16_t> out(n);

    for (size_t i = 0; i < n; ++i) {
        double sum = 0.0;

        for (size_t k = 0; k < n; ++k) {
            sum += static_cast<double>(in[k])
                * std::cos(
                       kPi * static_cast<double>(k) * (2.0 * static_cast<double>(i) + 1.0)
                       / (2.0 * static_cast<double>(n)));
        }

        const double scaled = sum * static_cast<double>(scale);
        const long r = std::lrint(scaled);
        out[i] = bink2::clamp_i16(static_cast<int32_t>(r));
    }

    return out;
}

void write_bink_float29(bink2_test::BitWriter& bw, float val) {
    const bool neg = val < 0.0f;
    const float mag = std::fabs(val);

    // Find exp in 0..23 such that mant = round(mag / 2^(exp-23)) fits in 23 bits
    int exp = 23;
    uint32_t mant = static_cast<uint32_t>(std::llround(mag));

    while (mant >= (1u << 23) && exp < 31) {
        mant >>= 1;
        ++exp;
    }

    bw.write_bits(static_cast<uint32_t>(exp), 5);
    bw.write_bits(mant, 23);
    bw.write_bit(neg ? 1u : 0u);
}

}  // namespace

BINK2_TEST(fft_idct_matches_reference_dct3_all_sizes) {
    bink2::fft::init();

    const std::array<std::pair<size_t, uint32_t>, 3> configs = {{
        {512, 0x3db504f3u},
        {1024, 0x3d800000u},
        {2048, 0x3d3504f3u},
    }};

    for (auto [n, scale_hex] : configs) {
        const float scale = std::bit_cast<float>(scale_hex);
        std::vector<float> orig(n, 0.0f);

        // Dense multi-frequency test spectrum (DC, low, mid, Nyquist-1, alternating signs)
        orig[0] = 4000.0f;
        orig[1] = -2500.0f;
        orig[2] = 1750.0f;
        orig[7] = -1100.0f;
        orig[n / 4] = 900.0f;
        orig[n / 2] = -1400.0f;
        orig[n - 1] = 850.0f;

        auto ref = ref_dct3_s16(orig, scale);

        std::vector<float> in = orig;
        std::vector<float> temp(n, 0.0f);
        std::vector<int16_t> got(n, 0);

        bink2::fft::idct_to_s16(got.data(), scale, temp.data(), in.data(), n);

        int max_diff = 0;

        for (size_t i = 0; i < n; ++i) {
            const int d = std::abs(static_cast<int>(got[i]) - static_cast<int>(ref[i]));
            if (d > max_diff) {
                max_diff = d;
            }
        }

        CHECK(max_diff <= 1);

        // Verify stereo interleave matches mono bit-for-bit on even slots!
        in = orig;
        std::vector<int16_t> stereo(2 * n, 0x5555);

        bink2::fft::idct_to_s16_stereo_interleave(stereo.data(), scale, temp.data(), in.data(), n);

        for (size_t i = 0; i < n; ++i) {
            CHECK_EQ(stereo[2 * i], got[i]);
            CHECK_EQ(stereo[2 * i + 1], int16_t{0x5555});
        }
    }
}

BINK2_TEST(audio_v2_decode_run_ssse3_vs_scalar_exhaustive) {
    // Exhaustively test all 15 bit widths x all 8 initial bit shifts = 120 combinations!
    std::vector<uint8_t> buf(256);

    for (size_t i = 0; i < buf.size(); ++i) {
        buf[i] = static_cast<uint8_t>((i * 73u + 41u) ^ (i >> 1));
    }

    const float q[2] = {1.5f, 3.25f};
    const uint32_t bands[3] = {1, 8, 64};

    for (uint32_t nbits = 1; nbits <= 15; ++nbits) {
        for (uint32_t shift = 0; shift < 8; ++shift) {
            constexpr size_t kCount = 24;
            const size_t mag_pos = 16u + shift;
            const size_t sign_pos = mag_pos + kCount * nbits;

            float out_simd[kCount]{};
            float out_scal[kCount]{};
            uint32_t b_simd = 1;
            uint32_t b_scal = 1;

            bink2::AudioDecoder::force_scalar().store(false);
            const size_t end_simd = bink2::AudioDecoder::decode_v2_run_to_float(
                out_simd,
                buf.data(),
                mag_pos,
                sign_pos,
                kCount,
                nbits,
                q,
                bands,
                b_simd,
                2);

            bink2::AudioDecoder::force_scalar().store(true);
            const size_t end_scal = bink2::AudioDecoder::decode_v2_run_to_float(
                out_scal,
                buf.data(),
                mag_pos,
                sign_pos,
                kCount,
                nbits,
                q,
                bands,
                b_scal,
                2);
            bink2::AudioDecoder::force_scalar().store(false);

            CHECK_EQ(end_simd, end_scal);
            CHECK_EQ(b_simd, b_scal);

            for (size_t i = 0; i < kCount; ++i) {
                CHECK_EQ(
                    std::bit_cast<uint32_t>(out_simd[i]),
                    std::bit_cast<uint32_t>(out_scal[i]));
            }
        }
    }
}

BINK2_TEST(audio_crossfade_sse2_vs_scalar_bit_exact) {
    for (uint32_t shift : {5u, 6u, 7u, 8u}) {
        const uint32_t k = 1u << shift;
        std::vector<int16_t> prev(k);
        std::vector<int16_t> cur_simd(k);
        std::vector<int16_t> cur_scal(k);

        for (uint32_t i = 0; i < k; ++i) {
            prev[i] = static_cast<int16_t>((static_cast<int32_t>(i * 997u) % 60000) - 30000);
            cur_simd[i] = cur_scal[i] =
                static_cast<int16_t>((static_cast<int32_t>(i * 1301u) % 60000) - 30000);
        }

        bink2::AudioDecoder::force_scalar().store(false);
        bink2::AudioDecoder::crossfade_s16(cur_simd.data(), prev.data(), k, shift);

        bink2::AudioDecoder::force_scalar().store(true);
        bink2::AudioDecoder::crossfade_s16(cur_scal.data(), prev.data(), k, shift);
        bink2::AudioDecoder::force_scalar().store(false);

        for (uint32_t i = 0; i < k; ++i) {
            CHECK_EQ(cur_simd[i], cur_scal[i]);
        }
    }
}

// A chunk always yields the length it announces. Packets that go too far are silent:
// those of version 2 take four bytes then, so every byte of the chunk gets its turn.
BINK2_TEST(audio_damaged_chunks_give_silence) {
    using namespace bink2;

    std::vector<uint8_t> chunk(4 + 40, 0xFF);
    const uint32_t announced = 100000;
    std::memcpy(chunk.data(), &announced, 4);

    for (const uint32_t flags :
         {0u, audio_flags::kDCT, audio_flags::kDCT | audio_flags::kVersion2}) {
        for (const uint32_t channels : {1u, 2u}) {
            AudioDecoder decoder;
            CHECK(decoder.open(44100, channels, flags).has_value());

            AudioRing ring;
            ring.init(1u << 20);

            const uint32_t per_packet = decoder.output_size_bytes() - decoder.overlap_bytes();
            const uint32_t got = decoder.decode_chunk(chunk, ring);

            CHECK_EQ(got % per_packet, 0u);
            CHECK(got >= per_packet);
            if ((flags & audio_flags::kVersion2) == 0) {
                continue;
            }

            CHECK_EQ(got / per_packet, std::min(10u, (announced + per_packet - 1) / per_packet));

            std::vector<uint8_t> pcm(got, 1);

            CHECK_EQ(ring.read(pcm), pcm.size());
            CHECK(std::all_of(pcm.begin(), pcm.end(), [](uint8_t v) {
                return v == 0;
            }));
        }
    }
}

BINK2_TEST(audio_v1_and_v2_end_to_end_decode_with_crossfade) {
    // Construct valid Audio v1 (mono 11025Hz -> frame_len=512) and Audio v2
    // (stereo 22050Hz -> frame_len=1024)
    for (bool is_v2 : {false, true}) {
        bink2::AudioDecoder dec;
        const uint32_t freq = is_v2 ? 22050u : 11025u;
        const uint32_t chans = is_v2 ? 2u : 1u;
        const uint32_t flags = is_v2 ? (bink2::audio_flags::kVersion2 | bink2::audio_flags::kDCT)
                                     : bink2::audio_flags::kDCT;

        CHECK(dec.open(freq, chans, flags).has_value());
        CHECK_EQ(dec.frame_len(), is_v2 ? 1024u : 512u);

        auto encode_frame = [&](float dc_val) {
            bink2_test::BitWriter bw;

            bw.write_bits(0, 2);  // DCT leading 2 bits

            for (uint32_t ch = 0; ch < chans; ++ch) {
                write_bink_float29(bw, dc_val * (ch == 0 ? 1.0f : -1.0f));
                write_bink_float29(bw, 500.0f);

                const uint32_t qbits = is_v2 ? 7u : 8u;

                for (uint32_t b = 0; b < dec.num_bands(); ++b) {
                    bw.write_bits(10u, qbits);
                }

                // Write one run of 8 non-zero 4-bit coeffs, then zero-RLE the rest!
                bw.write_bit(0);      // non-RLE (run=8)
                bw.write_bits(4, 4);  // width=4

                if (!is_v2) {
                    for (int k = 0; k < 8; ++k) {
                        bw.write_bits(static_cast<uint32_t>((k % 7) + 1), 4);
                        bw.write_bit(k & 1);
                    }
                } else {
                    for (int k = 0; k < 8; ++k) {
                        bw.write_bits(static_cast<uint32_t>((k % 7) + 1), 4);
                    }
                    for (int k = 0; k < 8; ++k) {
                        bw.write_bit(k & 1);
                    }
                }

                // Fill remaining coeffs with zero runs (rle_lens[15] = 64 -> 512 coeffs per run)
                uint32_t pos = 10;

                while (pos < dec.frame_len()) {
                    bw.write_bit(1);       // RLE
                    bw.write_bits(15, 4);  // 512
                    bw.write_bits(0, 4);   // width=0 (zeros)
                    pos += 512;
                }
            }

            return bw.finish();
        };

        auto f1 = encode_frame(16000.0f);
        auto f2 = encode_frame(-16000.0f);

        bink2::AudioRing ring;
        ring.init(65536);

        const size_t c1 = dec.decode_frame(f1, ring);
        const size_t c2 = dec.decode_frame(f2, ring);
        CHECK(c1 > 0 && c2 > 0);

        const uint32_t expected_per_frame = dec.output_size_bytes() - dec.overlap_bytes();
        CHECK_EQ(ring.used_bytes, 2u * expected_per_frame);

        std::vector<int16_t> pcm(ring.used_bytes / 2);

        CHECK_EQ(
            ring.read(std::span<uint8_t>(reinterpret_cast<uint8_t*>(pcm.data()), ring.used_bytes)),
            pcm.size() * 2);

        // Frame 1 should have strong positive DC on ch0; frame 2 transitions from positive to
        // negative via crossfade!
        CHECK(pcm[chans * 100] > 500);

        const size_t f2_start = expected_per_frame / 2;

        CHECK(pcm[f2_start] > 0);                   // start of crossfade comes from frame 1 tail!
        CHECK(pcm[f2_start + chans * 200] < -500);  // body of frame 2 is negative!
    }
}
