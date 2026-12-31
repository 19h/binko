#pragma once

namespace bink2::runtime {

// The mathematical functions RAD's encoder takes from the C runtime, as Wine's
// ucrtbase computes them, which is the runtime the reference files were made with.
// The C library's own functions won't do: their last bit depends on the library
// and, in glibc, on whether the processor has FMA, and compilers replace calls
// such as pow(2, x) by exp2(x). One such bit in a rate factor or a masking level
// is enough to change a file.
//
// floor, rint, sqrt and the like are exact everywhere and aren't repeated here.

[[nodiscard]] double exp(double x) noexcept;
[[nodiscard]] double log(double x) noexcept;
[[nodiscard]] double log10(double x) noexcept;
[[nodiscard]] double pow(double x, double y) noexcept;

// From an absolute value of 2^20 * pi / 2 on, these three ask the C library.
[[nodiscard]] double sin(double x) noexcept;
[[nodiscard]] double cos(double x) noexcept;
[[nodiscard]] double tan(double x) noexcept;
[[nodiscard]] double atan2(double y, double x) noexcept;

[[nodiscard]] float expf(float x) noexcept;
[[nodiscard]] float powf(float x, float y) noexcept;

}  // namespace bink2::runtime
