#include "support/test_harness.hpp"
#include "bink2/core/cpu_features.hpp"

#include <iostream>

int main() {
    const auto& cpu = bink2::cpu_features();
    std::cout << "Running bink2dec test suite (" << bink2_test::registry().size() << " tests) "
              << "[SSE2=" << cpu.sse2 << " SSSE3=" << cpu.ssse3 << " SSE4.1=" << cpu.sse41
              << " AVX2=" << cpu.avx2 << " CPUs=" << cpu.logical_cpus << "]\n";

    int passed = 0;
    for (const auto& t : bink2_test::registry()) {
        const int before = bink2_test::failures();
        t.fn();

        if (bink2_test::failures() == before) {
            std::cout << "  [PASS] " << t.name << "\n";
            ++passed;
        } else {
            std::cout << "  [FAIL] " << t.name << "\n";
        }
    }

    std::cout << "\nSummary: " << passed << "/" << bink2_test::registry().size()
              << " tests passed (" << bink2_test::failures() << " assertion failures).\n";

    return bink2_test::failures() == 0 ? 0 : 1;
}
