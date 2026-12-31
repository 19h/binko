[← Documentation home](../../README.md) · [First steps](first-steps.md)

# Building

This page has the requirements, the build and the tests, and shows how to use the libraries
from another CMake project.

## Requirements

| Needed | For |
|---|---|
| CMake 3.25 or newer | Everything |
| A C++23 compiler whose library has `std::expected`, and a C17 compiler | Everything |
| zlib with its headers | Everything |
| Python 3 | One of the tests |
| Python 3 with NumPy | One more test |
| ffmpeg in the `PATH` | Only `bink2_info --to-mp4` |

The build and all tests were run on x86-64 Linux with Clang 23 and with GCC 15. The sources
and the CMake file also have code for Windows, MSVC and other processors. Those builds were
not run for this documentation.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

The result is in `build/`:

| File | What it is |
|---|---|
| `bink2_info` | Shows, decodes and converts Bink files |
| `bink2_encode` | Encodes files and changes the sound of Bink files |
| `libbink2dec.a` | The decoder and the encoders for frames and sound |
| `libbink2clip.a` | Encodes whole files. It needs `libbink2dec.a` |
| `bink2_tests`, `check_corpus` | Test programs |

Always set `CMAKE_BUILD_TYPE`. Without it, CMake builds without optimization, and the
encoder becomes very slow.

[Build options](../reference/build-options.md) lists the switches for tests, tools, SIMD and
sanitizers.

## Test

```sh
ctest --test-dir build --output-on-failure
```

There are four tests. The slowest encodes 7,998 generated clips, so the time depends mostly on
the number of processors. [Tests](../development/testing.md) says what each one does.

## Use it in another project

The CMake file has no install rules. Add the source directory to your project:

```cmake
cmake_minimum_required(VERSION 3.25)
project(player LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(BINK2_BUILD_TESTS OFF)
set(BINK2_BUILD_TOOLS OFF)
add_subdirectory(bink2dec)

add_executable(player player.cpp)
target_link_libraries(player PRIVATE bink2::dec)
```

| Target | Link it to |
|---|---|
| `bink2::dec` | Decode, or encode frames and sound that you have in memory |
| `bink2::clip` | Encode files. It includes `bink2::dec` |

Three things to know:

- **Set the C++ standard yourself.** The targets do not pass it on, and the headers do not
  compile as C++20. A project that only uses the C interface still needs a C++ compiler to
  build and link the library.
- **Your code gets one compiler option.** The targets pass on `-ffp-contract=off`
  (`/fp:precise` with MSVC). The encoder's results change when the compiler joins a
  multiplication and an addition into one operation.
- **CMake must find zlib and threads.** `bink2::dec` links both.

## Next

Continue with [First steps](first-steps.md).
