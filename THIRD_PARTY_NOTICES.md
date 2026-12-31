[← Documentation home](README.md)

# Third-party notices

This page lists the code of others that this repository contains, and the libraries it links.

## musl

`src/core/runtime_math.cpp` and `src/core/runtime_math_tables.hpp` contain mathematical functions ported from
musl 1.2.5.

The functions `exp`, `log`, `pow`, `expf` and `powf`, with their tables:

```text
Copyright (c) 2017-2018, Arm Limited.
SPDX-License-Identifier: MIT
```

musl as a whole:

```text
Copyright (c) 2005-2020 Rich Felker, et al.

Permission is hereby granted, free of charge, to any person obtaining
a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice shall be
included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

The functions `sin`, `cos`, `tan`, `atan2` and `log10`, which musl has from FreeBSD:

```text
Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.

Developed at SunSoft, a Sun Microsystems, Inc. business.
Permission to use, copy, modify, and distribute this
software is freely granted, provided that this notice
is preserved.
```

If you distribute a program that contains these files, include the notices above.

## Linked libraries

| Library | Used by | Included here |
|---|---|---|
| [zlib](https://zlib.net) | Readers for PNG, OpenEXR and QuickTime | No, CMake finds the one of your system |

If you distribute zlib with your program, follow its license.
