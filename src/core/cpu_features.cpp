#include "bink2/core/cpu_features.hpp"

#include <chrono>
#include <thread>

#if defined(BINK2_X86_64_SIMD) && BINK2_X86_64_SIMD && (defined(__x86_64__) || defined(_M_X64))
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

namespace bink2 {

namespace {

CpuFeatures detect_cpu_features() noexcept {
    CpuFeatures f{};
    unsigned int hw = std::thread::hardware_concurrency();

    f.logical_cpus = hw > 0 ? static_cast<uint32_t>(hw) : 1u;

#if defined(BINK2_X86_64_SIMD) && BINK2_X86_64_SIMD && (defined(__x86_64__) || defined(_M_X64))
    auto cpuid_ex = [](uint32_t leaf, uint32_t subleaf, uint32_t regs[4]) noexcept {
#if defined(_MSC_VER)
        int tmp[4];
        __cpuidex(tmp, static_cast<int>(leaf), static_cast<int>(subleaf));
        for (int i = 0; i < 4; ++i) {
            regs[i] = static_cast<uint32_t>(tmp[i]);
        }
#else
        __cpuid_count(leaf, subleaf, regs[0], regs[1], regs[2], regs[3]);
#endif
    };

    uint32_t r[4]{};
    cpuid_ex(0, 0, r);
    const uint32_t max_leaf = r[0];

    if (max_leaf >= 1) {
        cpuid_ex(1, 0, r);
        f.sse2 = (r[3] & (1u << 26)) != 0;
        f.sse3 = (r[2] & (1u << 0)) != 0;
        f.ssse3 = (r[2] & (1u << 9)) != 0;
        f.sse41 = (r[2] & (1u << 19)) != 0;
        f.sse42 = (r[2] & (1u << 20)) != 0;
        f.popcnt = (r[2] & (1u << 23)) != 0;

        const bool osxsave = (r[2] & (1u << 27)) != 0;
        const bool hw_avx = (r[2] & (1u << 28)) != 0;
        if (osxsave && hw_avx) {
            uint32_t eax = 0;
            uint32_t edx = 0;
#if defined(_MSC_VER)
            uint64_t xcr0 = _xgetbv(0);
            eax = static_cast<uint32_t>(xcr0);
#else
            __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
#endif
            if ((eax & 0x6u) == 0x6u) {
                f.avx = true;
                if (max_leaf >= 7) {
                    cpuid_ex(7, 0, r);
                    f.avx2 = (r[1] & (1u << 5)) != 0;
                }
            }
        }
    }
#endif

    return f;
}

}  // namespace

const CpuFeatures& cpu_features() noexcept {
    static const CpuFeatures features = detect_cpu_features();

    return features;
}

uint32_t timer_read_ms() noexcept {
    using clock = std::chrono::steady_clock;
    static const auto start = clock::now();
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start);

    return static_cast<uint32_t>(elapsed.count());
}

}  // namespace bink2
