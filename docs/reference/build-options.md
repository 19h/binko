[← Documentation home](../../README.md) · [Building](../getting-started/building.md)

# Build options

Pass these to CMake with `-D<name>=<value>`.

| Option | Default | Effect |
|---|---|---|
| `BINK2_BUILD_TESTS` | `ON` | Builds the test programs and adds the tests to CTest |
| `BINK2_BUILD_TOOLS` | `ON` | Builds `bink2_info` and `bink2_encode`. Two of the tests need the encoder |
| `BINK2_ENABLE_SIMD` | `ON` | Compiles the SSE2, SSSE3 and AVX2 code on x86-64. No effect on other processors |
| `BINK2_ENABLE_SANITIZERS` | `OFF` | Adds AddressSanitizer and UndefinedBehaviorSanitizer. GCC and Clang only |

## SIMD

A build with SIMD runs on every x86-64 processor. The library looks at the processor when it starts
and uses only what it has. The portable code gives the same results, which the tests check.

```sh
cmake -S . -B build-portable -DCMAKE_BUILD_TYPE=Release -DBINK2_ENABLE_SIMD=OFF
cmake --build build-portable -j
```

## Sanitizers

```sh
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DBINK2_ENABLE_SANITIZERS=ON
cmake --build build-asan -j
./build-asan/bink2_tests
```

The unit tests pass this way with GCC 15. Clang needs its own runtime libraries for sanitizers, which
some systems have in a separate package. The option also applies to programs that link the targets.

## Floating point

The targets always add `-ffp-contract=off`, or `/fp:precise` with MSVC. Do not remove it, and do not
add `-ffast-math`. The encoder's output depends on every rounding.

## Targets

| Target | File | Contents |
|---|---|---|
| `bink2::dec` | `libbink2dec` | Decoder, encoders for frames and sound, container, C interface of the decoder |
| `bink2::clip` | `libbink2clip` | Readers for pictures and QuickTime, encoding of files, C interface of the encoder |

Both are static libraries, and `bink2::clip` links `bink2::dec`. The
[source map](../architecture/source-map.md) shows which directories belong to which.
