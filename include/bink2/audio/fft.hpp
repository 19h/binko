#pragma once

#include <cstddef>
#include <cstdint>

namespace bink2::fft {

// Initializes the global twiddle tables, split-radix permutations, and recursion plan.
// Idempotent and thread-safe (std::call_once).
void init() noexcept;

// Computes real inverse FFT of size `n` (power of 2, 2 <= n <= 4096):
// `temp` (size `n` floats, modified in-place) -> `out` (size `n` floats).
void rifft(float* out, float* temp, size_t n) noexcept;

// The transform of Bink Audio without DCT: a scaled real inverse FFT of `in[0..n-1]`
// (destroyed) through `temp[0..n-1]`, rounded and saturated into `out[0..n-1]`.
void rifft_to_s16(int16_t* out, float scale, float* temp, float* in, size_t n) noexcept;

// Bink Audio's DCT-III to signed 16-bit samples:
// Computes scaled unnormalized DCT-III of size `n` (`in[0..n-1]`, destroyed as scratch)
// using `temp[0..n-1]`, writing rounded & saturated int16_t samples into `out[0..n-1]`.
void idct_to_s16(int16_t* out, float scale, float* temp, float* in, size_t n) noexcept;

// The same transform for interleaved stereo output:
// Same as `idct_to_s16`, writing with stride 2 (`out[0], out[2], out[4], ...`).
void idct_to_s16_stereo_interleave(
    int16_t* out,
    float scale,
    float* temp,
    float* in,
    size_t n) noexcept;

}  // namespace bink2::fft
