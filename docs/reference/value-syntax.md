[← Documentation home](../../README.md) · [`bink2_encode`](bink2-encode.md)

# Value syntax

This page describes how `bink2_encode` reads numbers, frame lists, picture series and list files.

## Numbers

| Kind | Forms | Examples |
|---|---|---|
| Decimal | Digits with an optional fraction, or two of them with a semicolon for a division | `1.5`, `'3;2'` |
| Whole number | Digits, or a sum | `270`, `200+70` |

A leading minus sign makes a number negative. Several values of one option are separated by commas,
without spaces: `--scale 640,360`.

Options for rates, peaks and filters take decimals. Options such as `--track-id`, `--slices` and
`--cpus` take whole numbers.

## Frame rates

| Value | Meaning |
|---|---|
| `25` | 25 frames per second |
| `'30000;1001'` | 29.97 frames per second, exactly |
| `29.97` | 2997/100 frames per second |
| `-40` | 40 milliseconds per frame. For numbers down to −1500 |
| `-4170` | 41.7 milliseconds per frame. Below −1500, the unit is 1/100 millisecond |

With `--mix`, only positive values make sense.

## Frame lists

A frame list is always in parentheses. It contains single frames and ranges, separated by spaces,
commas or semicolons. A range includes both ends.

| Form | Meaning |
|---|---|
| `5` | Frame 5. The first frame is 1 |
| `-5` | The fifth frame from the end. `-1` is the last one |
| `s5` | Five frames after the first one, so frame 6 |
| `e5` | Five frames before the last one |
| `t5`, `ts5`, `t2.5` | The time in seconds from the start |
| `te5` | The time in seconds before the end |
| `10-20` | A range. Both ends can have any of the forms above |
| `10-` | A range up to the end |

Examples:

| List | Frames |
|---|---|
| `'(1-100)'` | The first 100 |
| `'(e9-e)'` | The last 10 |
| `'(t0-t10)'` | The first 10 seconds |
| `'(40-50;80;200-)'` | 40 to 50, 80, and all from 200 on |

The list follows the value directly: `--smooth '30(1-100)'`. Options without a value take the list
alone: `--flip-h '(1-50)'`. Without a list, the option applies to all frames.

The numbers count the frames of the input, before `--include` and `--adjust-frame-rate` change
anything. A list can have 700 entries. Use quotes, because the shell also uses parentheses and
semicolons.

## Picture series

```text
shot????.png*1-120
```

| Part | Meaning |
|---|---|
| `?` | One digit. Shorter numbers are filled with zeros |
| `*1-120` | First and last number. With the larger one first, the series runs backwards |

Without the numbers, a series starts at 1 and has no end, so that opening it fails at the first file
that is missing.

## List files

A file whose name ends in `.lst` joins several inputs. It has one file or series per line.

| On a line | Meaning |
|---|---|
| `/Include(list)` or `/I(list)` | Only these frames of the file |
| `/Loop3` or `/L3` | The file three times |
| `#` at the start | A comment |

```text
# intro.lst
title.png /Loop30
opening.y4m /Include(1-100)
scene????.png*1-200
```

- `/Include` and `/Loop` are for single files. They do not work for a series.
- Do not put names in quotes.
- A name like `music/L1.wav` is read as `music` with `/L1`. Rename such files.
- The first file decides the size, the frame rate and whether there is alpha.
- The result has sound only if every file has sound.
- A list can contain other lists, up to 16 levels deep.
