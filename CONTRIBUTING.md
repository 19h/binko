[← Documentation home](README.md)

# Contributing

This page explains how to report a problem and how to prepare a change.

## Report a problem

Please include:

- the output of `bink2_info` for the file, or a description of the input,
- the exact command or the piece of code,
- the result you expected and the one you got, with the error message,
- the operating system, the compiler and its version.

If the encoder writes other bytes than RAD's encoder, add the options for both. A small input that shows the
difference helps most.

Do not attach files that you may not share. Most problems can be shown with a generated clip.

## Prepare a change

1. Build and run the tests before you start. All four tests should pass, see
   [Tests](docs/development/testing.md).
2. Find the code with the [source map](docs/architecture/source-map.md). The
   [architecture pages](docs/architecture/README.md) explain how the parts work together.
3. Change one thing at a time.
4. Add a unit test that fails without your change.
5. Format the files you changed with `clang-format -i`, except for the [tables](AGENTS.md#tables). Then
   follow the [rules that clang-format does not know](AGENTS.md#what-you-do-by-hand).
6. Build without warnings. Run all tests again, with and without SIMD.
7. [Review all documentation](AGENTS.md#review-all-documentation), whatever you changed, and correct it.

## Rules for the code

[Rules for every change](AGENTS.md) has those for the format, the size of files and shared code. In addition:

- C++23 without extensions. The headers `c_api.h` and `c_encoder.h` must stay valid C17.
- Functions that can fail return `Expected<T>`.
- Check sizes and positions from files before you use them.
- New dependencies need a good reason. The libraries use only zlib and the threads of the system.
- A SIMD version needs a portable version with the same results, and a test that compares them.

## Changes that affect the output

The output of the encoder must not change unless it was wrong before. These things change it easily:

- another order of floating-point operations,
- `double` instead of `float`, or the reverse,
- functions such as `std::pow` and `std::log` instead of those in `core/runtime_math.hpp`,
- the order in which options, frames or blocks are processed,
- results that depend on the number of threads.

If a comparison with a recorded hash fails, the change is wrong until a run of RAD's encoder shows the
opposite. Do not replace hashes to make a test pass.

## What does not belong in the repository

- RAD's programs, libraries or source code
- Files that these programs wrote. Record their hashes instead
- Films, music and pictures of others
- Build directories
