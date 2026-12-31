[← Documentation home](README.md) · [Contributing](CONTRIBUTING.md)

# Rules for every change

These rules apply to everyone who changes this repository, people and coding agents alike.
[Contributing](CONTRIBUTING.md) explains the steps of a change and what may change the output.

## Review all documentation

**Every change to the repository requires a review of all documentation, without exception.** This includes
changes to tests, build files and formatting, and changes to the documentation itself.

- All documentation means every Markdown file in the repository, this one included. The
  [README](README.md#documentation) has a list.
- Read the pages. A search for a changed name misses pages that describe the same thing in other words.
- Correct every page that the change makes wrong or incomplete, in the same change. Do not leave it for
  later.
- Say in the description of the change which pages you corrected, or that none needed it.

[Writing documentation](docs/development/documentation.md) says how pages are written, and which ones a
change usually affects.

## Format of the code

The C++ code must look planned: each function shows its parts at a glance.

### What clang-format does

`.clang-format` has these rules. The result of `clang-format` must be the file itself, except for the
[tables](#tables).

- Four spaces for each level, no tabs, at most 100 columns.
- The opening brace is on the line of its statement. Every `if`, `else`, `for` and `while` has braces.
- The body of a function, block, lambda or `case` never shares a line with its head.
- A signature or call that does not fit breaks after `(`. Each parameter or argument then has its own line,
  indented by four spaces.
- Long expressions break before the operator: `&&`, `||`, `+`, `?`.
- `*` and `&` belong to the type: `const uint8_t* row`.
- Constructor initializers have one line each, with the comma first.
- Comments at the end of lines are aligned.
- One blank line between definitions, and never two in a row.
- The order of includes stays as written.

### What you do by hand

- **Declarations first.** One variable per statement, then a blank line, then the logic.
- **Blank lines show the phases.** Statements that belong together stay together. A blank line separates
  setup, checks, loops and results. Do not put one after every statement.
- **The result stands alone.** Put a blank line before a last `return` that follows other logic.
- **No blank line** directly after `{` or before `}`.
- **Comments keep their words** when you only format. Wrap them again if they are too long.
- **Break long strings yourself**, between words or entries. Otherwise clang-format cuts them at the last
  column, even inside a four-letter code.

```cpp
int sum_of_pixels(const Plane& plane, int width) noexcept {
    const int height = plane.height;

    if (width <= 0 || height <= 0) {
        return 0;
    }

    int total = 0;
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = plane.row(y);
        for (int x = 0; x < width; ++x) {
            total += row[x];
        }
    }

    return total;
}
```

### Tables

Do not run `clang-format -i` on these files. It would destroy their rows:

- `src/core/runtime_math_tables.hpp`
- `src/video/bink1/decoder_tables.hpp`
- `src/video/bink1/encoder_tables.hpp`
- `src/video/bink2/decoder_tables.hpp`
- `src/video/bink2/encoder_tables.hpp`
- `tests/support/runtime_math_samples.hpp`

Write large tables in aligned rows with a fixed number of values, usually 4, 8 or 16. Put a blank line
between tables, and the comment directly above its table.

## Size and place of files

- **A source file has at most 1,500 lines.** Split it before it grows beyond that.
- **2,000 lines or 150 kB is never acceptable.** Split such a file before you add anything to it. This is
  the case for `tests/encoder/oracle/rad_fuzz.py`.
- Recorded test data, such as `corpus.txt`, has no limit.
- Split by meaning, not by number of lines. Each file has one subject that its name states.
- Use nested directories. Several files about one subject get a directory of their own, such as
  `src/video/bink2/encoder/`. The [source map](docs/architecture/source-map.md) shows what belongs where.

## Shared code

- Code that two files need exists once, in a header in the directory of its subject. Look for an existing
  function before you write a new one.
- Before you merge two functions with the same name, compare what they do with unusual input. Merge them
  only if the results are the same.
- Internal headers are included relative to `src/`, for example `"core/runtime_math.hpp"`.
