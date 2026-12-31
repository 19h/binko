[← Documentation home](../../README.md) · [Tests](testing.md) · [Limits](../reference/limits.md)

# Verification

The encoder is meant to write the same bytes as RAD's encoder. This page says what has been compared,
how, and what has not.

## How it is compared

The repository contains hashes of files that RAD's encoder wrote, together with the inputs or the means to
generate them. The tests encode the same inputs and compare the hashes. One different byte is a failure.

RAD's encoder and its output files are not in the repository. To record new hashes, you need your own
copy.

## Results

All comparisons match in release builds with Clang 23 and GCC 15 on Linux x86-64, and with Clang without
SIMD.

| Test | Cases | What varies |
|---|---|---|
| `native_corpus_matches_rad` | 1,004 clips | Size, contents, quality, data rate, alpha, slices, VAQ |
| | 2,000 sounds | Sample rate, channels, version, compression level |
| | 2,913 Bink files as input | Valid and damaged files |
| | 3,000 ProRes frames | Valid and damaged frames |
| `cli_oracle_byte_exact` | 981 files | Options, filters, sound, picture formats, HDR |
| `fuzz_corpus_matches_rad` | 7,998 files | Random inputs in many formats, partly damaged, with random options |

Two groups within the 7,998 files are different from the rest:

- In 1,274 cases, RAD's encoder refuses the input. The test checks that this encoder refuses it as well.
- In 253 cases, RAD's encoder writes parts of memory that it never filled, so its output is not always the
  same. The recorded hash is from a run in which that memory was zero.

## Not compared

| What | State |
|---|---|
| `BIKf`, `BIKg` and `BIKh` output (`--bink1-marker`) | This decoder reads the files. Nothing else was checked |
| The decoder's pictures | Unit tests check the parts, and the encoder relies on the decoder for its reference pictures. The repository has no recorded pictures of RAD's decoder |
| Decoding with threads | Unit tests compare it with decoding in one thread |
| GPU buffers | Unit tests check single values. No shaders exist to compare whole pictures |
| Windows, macOS, and processors other than x86-64 | Not tested |
| MSVC | `CMakeLists.txt` has options for it. Not tested |
| Input through Windows itself | AVI, Y4M and compressed WAV follow Wine 10, see [Limits](../reference/limits.md#the-same-bytes-as-rads-encoder) |

## What this means for you

- If you replace RAD's encoder in a build, the files should not change. If one does, that is an error in
  this project. Please report it with the input and the options.
- For your own confidence, encode some of your files with both encoders and compare them with `cmp`.
- For the decoder, compare pictures with RAD's player if exact pixels matter to you.
