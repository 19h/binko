[← Documentation home](../../README.md) · [Verification](verification.md) · [Contributing](../../CONTRIBUTING.md)

# Tests

This page explains how to run the tests, what each one needs, and how to look at a failure.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Use a release build. The tests encode thousands of clips and take one to two minutes on a fast desktop
computer.

## What each test needs

| Test in CTest | Checks | Needs |
|---|---|---|
| `bink2_full_suite` | 252 unit tests of all parts | Nothing |
| `native_corpus_matches_rad` | Both encoders and the readers of Bink and ProRes, against 8,917 recorded hashes | Nothing |
| `cli_oracle_byte_exact` | 981 runs of `bink2_encode` with input files from the repository | Python 3, `BINK2_BUILD_TOOLS` |
| `fuzz_corpus_matches_rad` | 7,998 runs of `bink2_encode` with generated input files | The same, and NumPy |

CMake adds the last two only if it finds what they need. They are then missing from the list, and
nothing says so. If `ctest -N` shows fewer than four tests, install Python 3 with NumPy and run CMake again.

None of the tests needs RAD's encoder. They compare with hashes that were recorded from it.

## Run a part

### Unit tests

```sh
./build/bink2_tests
```

The program always runs all tests. It prints one line for each and a summary at the end.

### Recorded hashes in C++

```sh
./build/check_corpus tests/encoder/oracle/native/corpus.txt --jobs 8
```

The program makes clips, sounds and damaged files from numbers, encodes or reads them, and compares the
hashes. An entry counts as skipped if the C library of your system produces another input for it.

### Recorded files

```sh
python3 tests/encoder/oracle/run_cli_oracle.py --encoder build/bink2_encode --only filters
```

`--only` takes a part of the name of a directory or of an output file. `DIFF` marks a file with another
hash.

### Generated files

```sh
python3 tests/encoder/oracle/rad_fuzz.py --encoder build/bink2_encode \
    --check tests/encoder/oracle/fuzz_corpus.json
```

This takes the longest. `--jobs` sets the number of parallel runs; the default is 16.

## When a test fails

1. Build again without SIMD, see [Build options](../reference/build-options.md#simd). If the test passes
   then, the error is in the SIMD code.
2. Run the encoder with `--cpus 1`. If the result changes, the error is in the code for threads.
3. Build with [sanitizers](../reference/build-options.md#sanitizers) and run the unit tests.
4. Look at the first test that fails, not the last. A wrong pixel in an input reader changes everything
   after it.

If all comparisons fail but the unit tests pass, check the compiler options. `-ffast-math` and similar
options change the output.

## Add a test

Unit tests are in `tests/`, in directories named like those in `src/`. A test looks like this:

```cpp
#include "support/test_harness.hpp"

BINK2_TEST(short_name_of_what_is_true) {
    CHECK(1 + 1 == 2);
    CHECK_EQ(3 * 3, 9);
}
```

`CHECK` ends the test when it fails. Add new files to the list in `CMakeLists.txt`.

New recorded hashes need RAD's encoder, which is not part of this repository. The start of
`tests/encoder/oracle/rad_fuzz.py` explains the environment variables and the options `--record` and
`--check`. Do not record hashes from this encoder instead: they would only prove that nothing changed.
