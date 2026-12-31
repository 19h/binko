[← Documentation home](../../README.md) · [Contributing](../../CONTRIBUTING.md)

# Writing documentation

This page explains how the documentation is organized and written, so that new pages fit in.

## Where things go

| Directory | Answers | Reader |
|---|---|---|
| `README.md` | What is this, and does it do what I need? | Everyone |
| `docs/getting-started/` | How do I get a first result? | New users |
| `docs/guides/` | How do I do this task? | Users of the tools and the library |
| `docs/reference/` | What exactly does this option or function do? | Users who know what they look for |
| `docs/architecture/` | How does the code work? | Contributors |
| `docs/specifications/` | What do the bytes mean? | Authors of readers and writers |
| `docs/development/` | How do I test and change the project? | Contributors |

The README has the only list of all pages. A new page needs a line there. A directory with chapters, such as
`docs/guides/encoding/`, also has a `README.md` of its own.

## One place for each fact

A number, a default value or a limit is on one page. Other pages link to it. If you find the same fact
twice, keep the one in the reference.

## Pages

- The first line has links. The first goes one level up: to the `README.md` of the directory, or to the
  documentation home if there is none. Related pages follow.
- Code blocks name their language. Output, layouts and diagrams use `text`.
- One title, then one to three sentences that say what the page is about.
- Tables for facts that readers compare, lists for steps, and text for reasons.
- At most 1,500 words. Split longer pages.
- Lines are about 100 characters long and never longer than 110, except in tables.

## Sentences

- Use short sentences, common words and the present tense.
- Address the reader as *you*. Write what to do, then what happens.
- Name limits where they matter, not only on the page about limits.
- Leave out praise, history and plans.
- Say how something was checked, or that it was not.

## Examples

- Run every command before you write it down, and copy the real output.
- Commands start in the root directory of the repository, or use names like `movie.bk2` that clearly stand
  for the reader's own files.
- C++ examples must compile. They can leave out `main` and the includes if the page has shown them.
- Check the results of `Expected` in examples. Readers copy them.

## When something changes

Every change to the repository requires a [review of all pages](../../AGENTS.md#review-all-documentation).
The table shows where to begin. It does not replace the review.

| Change | Pages |
|---|---|
| Option of `bink2_encode` | [bink2_encode](../reference/bink2-encode.md), and the guide for the topic |
| Public function | [C++ decoder](../reference/cpp-decoder.md), [C++ encoder](../reference/cpp-encoder.md) or [C functions](../reference/c-functions.md) |
| Error or limit | [Errors](../reference/errors.md), [Limits](../reference/limits.md) |
| Source file moved or added | [Source map](../architecture/source-map.md) |
| Number of test cases | [Tests](testing.md), [Verification](verification.md) |
