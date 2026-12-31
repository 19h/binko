#pragma once

#include <cstdint>

namespace bink2 {

struct CpuFeatures {
    bool sse2{false};
    bool sse3{false};
    bool ssse3{false};
    bool sse41{false};
    bool sse42{false};
    bool popcnt{false};
    bool avx{false};
    bool avx2{false};
    uint32_t logical_cpus{1};
};

// Cached runtime CPU feature detection (CPUID + XGETBV on x86-64).
[[nodiscard]] const CpuFeatures& cpu_features() noexcept;

// High-resolution monotonic millisecond timer (equivalent to RADTimerRead).
[[nodiscard]] uint32_t timer_read_ms() noexcept;

}  // namespace bink2
