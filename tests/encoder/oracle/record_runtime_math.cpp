// Prints the hashes for tests/core/test_runtime_math.cpp from the ucrtbase.dll of the
// Windows or Wine it runs on:
//   x86_64-w64-mingw32-g++ -std=c++17 -O2 -static -I../.. record_runtime_math.cpp -o record.exe
//   wine record.exe
#include "support/runtime_math_samples.hpp"

#include <windows.h>

#include <cstdio>
#include <cstdlib>

namespace {

template<typename F> void find(HMODULE library, const char* name, F*& function) {
    function = reinterpret_cast<F*>(reinterpret_cast<void*>(GetProcAddress(library, name)));

    if (function == nullptr) {
        std::fprintf(stderr, "ucrtbase.dll has no %s.\n", name);
        std::exit(1);
    }
}

}  // namespace

int main() {
    const HMODULE library = LoadLibraryA("ucrtbase.dll");

    if (library == nullptr) {
        std::fprintf(stderr, "Cannot load ucrtbase.dll.\n");

        return 1;
    }

    math_samples::Functions f{};
    find(library, "exp", f.exp);
    find(library, "log", f.log);
    find(library, "log10", f.log10);
    find(library, "pow", f.pow);
    find(library, "sin", f.sin);
    find(library, "cos", f.cos);
    find(library, "tan", f.tan);
    find(library, "atan2", f.atan2);
    find(library, "expf", f.expf);
    find(library, "powf", f.powf);

    const auto hashes = math_samples::hashes(f);
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        std::printf(
            "    0x%016llx,  // %s\n",
            static_cast<unsigned long long>(hashes[i]),
            math_samples::kNames[i]);
    }

    return 0;
}
