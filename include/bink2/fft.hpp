#pragma once

#include <cstddef>
#include <cstdint>

namespace bink2::fft {

// Initializes global radfft twiddle tables, split-radix permutations, and recursion plan.
// Idempotent and thread-safe (std::call_once).
void init() noexcept;

// Computes real inverse FFT of size `n` (power of 2, 2 <= n <= 2048):
// `temp` (size `n` floats, modified in-place) -> `out` (size `n` floats).
void rifft(float* out, float* temp, size_t n) noexcept;

// Exact Bink `radfft_idct_to_S16Bink`:
// Computes scaled unnormalized DCT-III of size `n` (`in[0..n-1]`, destroyed as scratch)
// using `temp[0..n-1]`, writing rounded & saturated int16_t samples into `out[0..n-1]`.
void idct_to_s16(int16_t* out, float scale, float* temp, float* in, size_t n) noexcept;

// Exact Bink `radfft_idct_to_S16_stereo_interleaveBink`:
// Same as `idct_to_s16`, writing with stride 2 (`out[0], out[2], out[4], ...`).
void idct_to_s16_stereo_interleave(int16_t* out, float scale, float* temp, float* in, size_t n) noexcept;

} // namespace bink2::fft
