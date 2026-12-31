"""Picture files in many variants, including ones that the usual libraries do not write.

write_random() picks a variant from a random.Random, so that a file is a pure function
of the pixels and the seed. The deflate coder is part of this module, because the output
of zlib differs between its versions and the fuzzer stores hashes of its inputs.
"""
import struct
import zlib  # checksums only

import numpy as np


# --------------------------------------------------------------------------
# Bits and deflate
# --------------------------------------------------------------------------
def pack_rows(samples, bits):
    """Rows of samples as bytes, most significant bit first, padded per row."""
    shifts = np.arange(bits - 1, -1, -1)
    return [np.packbits(((row.astype(np.int64)[:, None] >> shifts) & 1).astype(np.uint8).reshape(-1)).tobytes()
            for row in samples.reshape(samples.shape[0], -1)]


class LsbBits:
    def __init__(self):
        self.out, self.acc, self.n = bytearray(), 0, 0

    def put(self, value, bits):
        self.acc |= value << self.n
        self.n += bits
        while self.n >= 8:
            self.out.append(self.acc & 255)
            self.acc >>= 8
            self.n -= 8

    def put_code(self, code, bits):  # Huffman codes start with their highest bit
        self.put(int(format(code, "0%db" % bits)[::-1], 2), bits)


LENGTHS = [(3, 0), (4, 0), (5, 0), (6, 0), (7, 0), (8, 0), (9, 0), (10, 0), (11, 1), (13, 1), (15, 1), (17, 1),
           (19, 2), (23, 2), (27, 2), (31, 2), (35, 3), (43, 3), (51, 3), (59, 3), (67, 4), (83, 4), (99, 4),
           (115, 4), (131, 5), (163, 5), (195, 5), (227, 5), (258, 0)]
DISTANCES = [(1, 0), (2, 0), (3, 0), (4, 0)] + [((2 + k % 2 << k // 2) + 1, k // 2) for k in range(2, 28)]


def fixed_code(bits, symbol):
    if symbol < 144: bits.put_code(48 + symbol, 8)
    elif symbol < 256: bits.put_code(400 + symbol - 144, 9)
    elif symbol < 280: bits.put_code(symbol - 256, 7)
    else: bits.put_code(192 + symbol - 280, 8)


def zlib_stream(data, stored=False):
    if stored:
        body = b"".join(struct.pack("<BHH", i + 65535 >= len(data), len(data[i:i + 65535]),
                                    len(data[i:i + 65535]) ^ 0xFFFF) + data[i:i + 65535]
                        for i in range(0, max(1, len(data)), 65535))
    else:
        bits, last, i = LsbBits(), {}, 0
        bits.put(3, 3)  # the last block, with the fixed codes
        while i < len(data):
            key, n = data[i:i + 3], 0
            at = last.get(key, -40000)
            last[key] = i
            if len(key) == 3 and i - at <= 32768:
                while n < 258 and i + n < len(data) and data[at + n] == data[i + n]: n += 1
            if n < 3:
                fixed_code(bits, data[i])
                i += 1
                continue
            k = max(k for k, (base, _) in enumerate(LENGTHS) if base <= n)
            fixed_code(bits, 257 + k)
            bits.put(n - LENGTHS[k][0], LENGTHS[k][1])
            k = max(k for k, (base, _) in enumerate(DISTANCES) if base <= i - at)
            bits.put_code(k, 5)
            bits.put(i - at - DISTANCES[k][0], DISTANCES[k][1])
            i += n
        fixed_code(bits, 256)
        bits.put(0, -bits.n & 7)
        body = bytes(bits.out)
    return b"\x78\x01" + body + struct.pack(">I", zlib.adler32(data))


# --------------------------------------------------------------------------
# PNG
# --------------------------------------------------------------------------
PNG_START = b"\x89PNG\r\n\x1a\n"
PNG_CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
PNG_DEPTHS = {0: (1, 2, 4, 8, 16), 2: (8, 16), 3: (1, 2, 4, 8), 4: (8, 16), 6: (8, 16)}
ADAM7 = ((0, 8, 0, 8), (4, 8, 0, 8), (0, 4, 4, 8), (2, 4, 0, 4), (0, 2, 2, 4), (1, 2, 0, 2), (0, 1, 1, 2))


def png_chunk(name, data):
    return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))


def png_filter(rows, bpp, r):
    out, above = b"", np.zeros(len(rows[0]), np.int32)
    for row in rows:
        row = np.frombuffer(row, np.uint8).astype(np.int32)
        left = np.concatenate([np.zeros(bpp, np.int32), row])[:len(row)]
        corner = np.concatenate([np.zeros(bpp, np.int32), above])[:len(row)]
        p = left + above - corner
        pa, pb, pc = abs(p - left), abs(p - above), abs(p - corner)
        paeth = np.where((pa <= pb) & (pa <= pc), left, np.where(pb <= pc, above, corner))
        kind = r.randrange(5)
        base = (0, left, above, (left + above) // 2, paeth)[kind]
        out += bytes([kind]) + ((row - base) & 255).astype(np.uint8).tobytes()
        above = row
    return out


def png(rgba, r):
    h, w = rgba.shape[:2]
    kind = r.choice([0, 2, 2, 3, 4, 6, 6])
    depth, interlaced = r.choice(PNG_DEPTHS[kind]), r.random() < .3
    channels = PNG_CHANNELS[kind]
    px = (rgba[:, :, [0, 3]] if channels == 2 else rgba[:, :, :channels]).astype(np.int64)
    px = np.minimum(px * 257 + 17 * np.arange(channels), 65535) if depth == 16 else px >> 8 - depth
    bpp = max(1, channels * depth // 8)
    parts = [px[y0::ys, x0::xs] for x0, xs, y0, ys in (ADAM7 if interlaced else ((0, 1, 0, 1),))]
    raw = b"".join(png_filter(pack_rows(p, depth), bpp, r) for p in parts if p.size)
    extra, notes = b"", []
    if r.random() < .15:
        extra += png_chunk(b"gAMA", struct.pack(">I", r.choice([45455, 100000, 55555])))
        notes.append("gama")
    if kind == 3:
        extra += png_chunk(b"PLTE", bytes(r.randrange(256) for _ in range(3 << depth)))
        if r.random() < .5:
            extra += png_chunk(b"tRNS", bytes(r.randrange(256) for _ in range(r.randint(1, 1 << depth))))
            notes.append("trns")
    elif kind in (0, 2) and r.random() < .3:
        extra += png_chunk(b"tRNS", struct.pack(">%dH" % channels, *(int(v) for v in px[h // 2, w // 2])))
        notes.append("trns")
    packed = zlib_stream(raw, r.random() < .2)
    step = r.choice([len(packed), len(packed), 1000])
    idat = b"".join(png_chunk(b"IDAT", packed[i:i + step]) for i in range(0, len(packed), step))
    head = struct.pack(">IIBBBBB", w, h, depth, kind, 0, 0, interlaced)
    return (PNG_START + png_chunk(b"IHDR", head) + extra + idat + png_chunk(b"IEND", b""),
            "png colour %d depth %d%s %s" % (kind, depth, " interlaced" * interlaced, " ".join(notes)))


def plain_png(pixels):
    """RGB or RGBA pixels without compression, for long clips."""
    h, w, channels = pixels.shape
    raw = b"".join(b"\0" + row.tobytes() for row in pixels.astype(np.uint8))
    head = struct.pack(">IIBBBBB", w, h, 8, 6 if channels == 4 else 2, 0, 0, 0)
    return (PNG_START + png_chunk(b"IHDR", head) + png_chunk(b"IDAT", zlib_stream(raw, stored=True))
            + png_chunk(b"IEND", b""))


# --------------------------------------------------------------------------
# BMP
# --------------------------------------------------------------------------
def bmp_run_length(index, bits, r):
    out = b""
    for row in index:
        i = 0
        while i < len(row):
            left = len(row) - i
            if left >= 3 and r.random() < .4:  # literal pixels
                n = min(left, r.randint(3, 40))
                px = row[i:i + n]
                if bits == 4:
                    px = np.pad(px, (0, n & 1))
                    px = px[0::2] << 4 | px[1::2]
                data = px.astype(np.uint8).tobytes()
                out += bytes([0, n]) + data + b"\0" * (len(data) & 1)
            elif bits == 8:
                n = 1
                while n < min(left, 255) and row[i + n] == row[i]: n += 1
                out += bytes([n, row[i]])
            else:  # two colours that take turns
                n = min(left, r.randint(1, 9))
                out += bytes([n, int(row[i]) << 4 | int(row[min(i + 1, len(row) - 1)])])
            i += n
        out += b"\0\0"
    return out + b"\0\1"


def bmp(rgba, r):
    h, w = rgba.shape[:2]
    bits = r.choice([1, 4, 8, 8, 16, 24, 24, 32, 32])
    header = r.choice([40, 40, 40, 108, 124]) if bits > 8 else r.choice([12, 40, 40, 124])
    top_down = header != 12 and r.random() < .3
    compression, masks, palette, notes = 0, b"", b"", []
    bgr = rgba[::1 if top_down else -1, :, [2, 1, 0, 3]]
    if bits <= 8:
        index = (bgr[:, :, 2] >> 8 - bits).astype(np.int64)
        used = 1 << bits
        size = 3 if header == 12 else 4
        palette = bytes(r.randrange(256) if k % size < 3 else 0 for k in range(size * used))
        rows = pack_rows(index, bits)
        if bits > 1 and header != 12 and not top_down and r.random() < .4:
            compression = 1 if bits == 8 else 2
            rows = [bmp_run_length(index, bits, r)]
    elif bits == 24:
        rows = [row.tobytes() for row in bgr[:, :, :3]]
    else:
        px = bgr.astype(np.uint32)
        if bits == 16:
            layout = r.choice([None, (11, 5, 0, 5, 6, 5), (10, 5, 0, 5, 5, 5), (8, 4, 0, 4, 4, 4)])
            shift = layout or (10, 5, 0, 5, 5, 5)
        else:
            layout = r.choice([None, None, (16, 8, 0, 8, 8, 8), (0, 8, 16, 8, 8, 8), (24, 16, 8, 8, 8, 8)])
            shift = layout or (16, 8, 0, 8, 8, 8)
        value = sum(px[:, :, 2 - c] >> 8 - shift[3 + c] << shift[c] for c in range(3))
        if bits == 32: value = value | px[:, :, 3] << (0 if shift[2] == 8 else 24)
        if layout:
            compression = 3
            masks = struct.pack("<3I", *((1 << shift[3 + c]) - 1 << shift[c] for c in range(3)))
            notes.append("masks %s" % (layout,))
        rows = [row.tobytes() for row in value.astype("<u%d" % (bits // 8))]
    data = b"".join(row + b"\0" * (-len(row) % 4) for row in rows) if compression in (0, 3) else rows[0]
    if header == 12:
        info = struct.pack("<IHHHH", 12, w, h, 1, bits)
    else:
        info = struct.pack("<IiiHHIIiiII", header, w, -h if top_down else h, 1, bits, compression, len(data), 0, 0,
                           len(palette) // 4, 0) + masks
        info = info.ljust(header, b"\0")
    start = 14 + len(info) + len(palette)
    return (b"BM" + struct.pack("<IHHI", start + len(data), 0, 0, start) + info + palette + data,
            "bmp %d bits, header %d, compression %d%s %s" % (bits, header, compression, ", top-down" * top_down,
                                                             " ".join(notes)))


# --------------------------------------------------------------------------
# TGA
# --------------------------------------------------------------------------
def tga_run_length(px, r):
    px, out, i = px.reshape(-1, px.shape[-1]), b"", 0
    while i < len(px):
        n = min(len(px) - i, r.randint(1, 128))
        if r.random() < .5:
            out += bytes([n - 1]) + px[i:i + n].tobytes()
        else:
            n = next((k for k in range(1, n) if (px[i + k] != px[i]).any()), n)
            out += bytes([127 + n]) + px[i].tobytes()
        i += n
    return out


def tga(rgba, r):
    h, w = rgba.shape[:2]
    kind, bits = r.choice([(1, 8), (2, 16), (2, 24), (2, 24), (2, 32), (2, 32), (3, 8)])
    origin = r.choice([0, 0, 0x20, 0x20, 0x10, 0x30])
    palette, mapping = b"", (0, 0, 0)
    if bits == 8:
        px = rgba[:, :, :1]
        if kind == 1:
            size = r.choice([24, 32])
            palette, mapping = bytes(r.randrange(256) for _ in range(256 * size // 8)), (0, 256, size)
    elif bits == 16:
        v = rgba.astype("<u2") >> 3
        px = (v[:, :, 0] << 10 | v[:, :, 1] << 5 | v[:, :, 2] | v[:, :, 3] >> 4 << 15).astype("<u2")
        px = px.view(np.uint8).reshape(h, w, 2)
    else:
        px = rgba[:, :, [2, 1, 0, 3]][:, :, :bits // 8]
    px = np.ascontiguousarray(px)
    packed = r.random() < .5
    name = b"name"[:r.choice([0, 0, 4])]
    alpha_bits = {16: 1, 32: 8}.get(bits, 0) if r.random() < .7 else 0
    head = struct.pack("<BBBHHBHHHHBB", len(name), kind == 1, kind + 8 * packed, *mapping, 0, 0, w, h, bits,
                       origin | alpha_bits)
    return (head + name + palette + (tga_run_length(px, r) if packed else px.tobytes()),
            "tga type %d, %d bits, descriptor %x" % (kind + 8 * packed, bits, origin | alpha_bits))


# --------------------------------------------------------------------------
# TIFF
# --------------------------------------------------------------------------
def lzw(data):
    acc, n, out = 0, 0, bytearray()

    def put(code, bits):
        nonlocal acc, n
        acc = acc << bits | code
        n += bits
        while n >= 8:
            n -= 8
            out.append(acc >> n & 255)
        acc &= (1 << n) - 1

    table, following, bits, word = {bytes([k]): k for k in range(256)}, 258, 9, b""
    put(256, 9)
    for byte in data:
        longer = word + bytes([byte])
        if longer in table:
            word = longer
            continue
        put(table[word], bits)
        table[longer] = following
        following += 1
        if following == 4094:
            put(256, 12)
            table, following, bits = {bytes([k]): k for k in range(256)}, 258, 9
        elif following + 1 > 1 << bits:
            bits += 1
        word = bytes([byte])
    put(table[word], bits)
    following += 1
    if following + 1 > 1 << bits and bits < 12: bits += 1
    put(257, bits)
    if n: put(0, 8 - n)
    return bytes(out)


def pack_bits(row):
    out, i = b"", 0
    while i < len(row):
        n = 1
        while i + n < len(row) and n < 128 and row[i + n] == row[i]: n += 1
        if n > 1:
            out += bytes([257 - n, row[i]])
        else:
            while i + n < len(row) and n < 128 and row[i + n] != row[i + n - 1]: n += 1
            out += bytes([n - 1]) + row[i:i + n]
        i += n
    return out


def tiff(rgba, r):
    h, w = rgba.shape[:2]
    photometric, channels, depth = r.choice([(0, 1, 1), (1, 1, 1), (1, 1, 4), (0, 1, 8), (1, 1, 8), (3, 1, 4), (3, 1, 8),
                                             (2, 3, 8), (2, 3, 8), (2, 4, 8), (2, 4, 8), (2, 3, 16), (2, 4, 16)])
    compression = r.choice([1, 5, 5, 8, 32773])
    order = r.choice("<<>")
    predictor = 2 if compression in (5, 8) and depth == 8 and photometric != 3 and r.random() < .4 else 1
    px = rgba[:, :, :channels].astype(np.int64)
    px = px * 257 if depth == 16 else px >> 8 - depth
    if predictor == 2: px[:, 1:] = px[:, 1:] - px[:, :-1] & 255
    rows = [row.astype(order + "u2").tobytes() for row in px] if depth == 16 else pack_rows(px, depth)
    per_strip = r.choice([h, h, 7, 16])
    strips = []
    for y in range(0, h, per_strip):
        part = rows[y:y + per_strip]
        if compression == 32773: strips.append(b"".join(map(pack_bits, part)))
        else: strips.append({1: bytes, 5: lzw, 8: zlib_stream}[compression](b"".join(part)))
    entries, extra = [], b""
    tail = 8 + sum(len(s) + (len(s) & 1) for s in strips)

    def tag(number, kind, values):
        nonlocal extra
        data = struct.pack(order + "%d%s" % (len(values), {3: "H", 4: "I"}[kind]), *values)
        if len(data) > 4:
            data, extra = struct.pack(order + "I", tail + len(extra)), extra + data
        entries.append(struct.pack(order + "HHI", number, kind, len(values)) + data.ljust(4, b"\0"))

    offsets, pos = [], 8
    for s in strips:
        offsets.append(pos)
        pos += len(s) + (len(s) & 1)
    tag(256, 4, [w]); tag(257, 4, [h]); tag(258, 3, [depth] * channels); tag(259, 3, [compression])
    tag(262, 3, [photometric]); tag(273, 4, offsets); tag(277, 3, [channels]); tag(278, 4, [per_strip])
    tag(279, 4, [len(s) for s in strips]); tag(284, 3, [1])
    if predictor == 2: tag(317, 3, [2])
    if photometric == 3: tag(320, 3, [r.randrange(65536) for _ in range(3 << depth)])
    if channels == 4: tag(338, 3, [r.choice([1, 2])])
    directory = struct.pack(order + "H", len(entries)) + b"".join(entries) + b"\0\0\0\0"
    head = (b"II" if order == "<" else b"MM") + struct.pack(order + "HI", 42, tail + len(extra))
    return (head + b"".join(s + b"\0" * (len(s) & 1) for s in strips) + extra + directory,
            "tif photometric %d, %d x %d bits, compression %d, predictor %d, strips of %d, %s" % (
                photometric, channels, depth, compression, predictor, per_strip, order))


# --------------------------------------------------------------------------
# JPEG
# --------------------------------------------------------------------------
ZIGZAG = [0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14,
          21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53,
          60, 61, 54, 47, 55, 62, 63]
# One code length for every symbol keeps the tables simple: 12 DC symbols of 4 bits, and
# the AC symbols (run, size) of 8 bits, with the last code of a length left unused.
DC_BITS, DC_VALUES = [0, 0, 0, 12] + [0] * 12, bytes(range(12))
AC_VALUES = bytes([0, 0xF0] + [run << 4 | size for run in range(16) for size in range(1, 11)])
AC_BITS = [0] * 7 + [len(AC_VALUES)] + [0] * 8
DCT = np.array([[np.cos((2 * x + 1) * u * np.pi / 16) * (np.sqrt(.125) if u == 0 else .5) for x in range(8)]
                for u in range(8)])


class JpegBits:
    def __init__(self):
        self.acc, self.n, self.out = 0, 0, bytearray()

    def put(self, value, bits):
        self.acc = self.acc << bits | value
        self.n += bits
        while self.n >= 8:
            self.n -= 8
            byte = self.acc >> self.n & 255
            self.out += b"\xff\0" if byte == 255 else bytes([byte])
        self.acc &= (1 << self.n) - 1

    def value(self, v, size):
        if size: self.put(v if v >= 0 else v + (1 << size) - 1, size)

    def block(self, coefs, dc_before, first, last):
        if first == 0:
            diff = coefs[0] - dc_before
            size = abs(diff).bit_length()
            self.put(size, 4)
            self.value(diff, size)
            first = 1
        run = 0
        for v in coefs[first:last + 1]:
            if v == 0:
                run += 1
                continue
            while run > 15:
                self.put(1, 8)
                run -= 16
            size = abs(v).bit_length()
            self.put(AC_VALUES.index(run << 4 | size), 8)
            self.value(v, size)
            run = 0
        if run: self.put(0, 8)

    def finish(self):
        if self.n: self.put((1 << 8 - self.n) - 1, 8 - self.n)


def jpeg_segment(marker, data):
    return bytes([255, marker]) + struct.pack(">H", len(data) + 2) + data


def jpeg_blocks(plane, sampling, largest, mcus, quant):
    """Quantized zigzag coefficients [block row][block column][64] of a component."""
    (ch, cv), (mh, mv) = sampling, largest
    h, w = plane.shape
    full = np.pad(plane.astype(np.float64), ((0, mcus[1] * 8 * mv - h), (0, mcus[0] * 8 * mh - w)), "edge")
    y = np.arange(mcus[1] * 8 * cv) * mv // cv
    x = np.arange(mcus[0] * 8 * ch) * mh // ch
    blocks = (full[y][:, x] - 128).reshape(mcus[1] * cv, 8, mcus[0] * ch, 8).transpose(0, 2, 1, 3)
    coefs = np.einsum("ux,abxy,vy->abuv", DCT, blocks, DCT).reshape(mcus[1] * cv, mcus[0] * ch, 64)
    return np.clip(np.rint(coefs / quant), -1023, 1023).astype(np.int64)[:, :, ZIGZAG].tolist()


def jpeg(rgba, r):
    h, w = rgba.shape[:2]
    red, green, blue, alpha = (rgba[:, :, c].astype(np.float64) for c in range(4))
    colour = r.choice(["ycc", "ycc", "ycc", "gray", "rgb", "cmyk"])
    adobe, sampling = None, [(1, 1)]
    if colour == "gray":
        planes = [green]
        sampling = [r.choice([(1, 1), (2, 2), (2, 1)])]
    elif colour == "ycc":
        planes = [.299 * red + .587 * green + .114 * blue, -.168736 * red - .331264 * green + .5 * blue + 128,
                  .5 * red - .418688 * green - .081312 * blue + 128]
        sampling = r.choice([[(1, 1)] * 3, [(2, 2), (1, 1), (1, 1)], [(2, 1), (1, 1), (1, 1)], [(1, 2), (1, 1), (1, 1)],
                             [(4, 1), (1, 1), (1, 1)], [(2, 2), (2, 1), (1, 2)]])
    elif colour == "rgb":
        planes, sampling, adobe = [red, green, blue], [(1, 1)] * 3, 0
    else:
        planes, sampling = [255 - red, 255 - green, 255 - blue, alpha], [(1, 1)] * 4
        adobe = r.choice([None, 0, 2])
    count = len(planes)
    progressive, restart = r.random() < .3, r.choice([0, 0, 0, 1, 4])
    spectrum = [(0, 0), (1, 5), (6, 63)] if progressive else [(0, 63)]
    scans = []
    for first, last in spectrum:
        together = first == 0 and count > 1 and (progressive or r.random() < .8)
        scans += [(tuple(range(count)), first, last)] if together else [((c,), first, last) for c in range(count)]
    scale = r.choice([1, 3, 10])
    quant = np.array([min(255, scale + (u + v) * scale) for u in range(8) for v in range(8)])
    largest = max(s[0] for s in sampling), max(s[1] for s in sampling)
    mcus = -(-w // (8 * largest[0])), -(-h // (8 * largest[1]))
    coefs = [jpeg_blocks(np.clip(np.rint(p), 0, 255), s, largest, mcus, quant) for p, s in zip(planes, sampling)]

    out = b"\xff\xd8"
    if colour != "rgb": out += jpeg_segment(0xE0, b"JFIF\0\1\1\0\0\1\0\1\0\0")
    if adobe is not None: out += jpeg_segment(0xEE, b"Adobe" + struct.pack(">HHHB", 100, 0, 0, adobe))
    out += jpeg_segment(0xDB, b"\0" + bytes(int(quant[k]) for k in ZIGZAG))
    out += jpeg_segment(0xC2 if progressive else 0xC0, struct.pack(">BHHB", 8, h, w, count) + b"".join(
        bytes([c + 1, s[0] << 4 | s[1], 0]) for c, s in enumerate(sampling)))
    out += jpeg_segment(0xC4, b"\0" + bytes(DC_BITS) + DC_VALUES + b"\x10" + bytes(AC_BITS) + AC_VALUES)
    if restart: out += jpeg_segment(0xDD, struct.pack(">H", restart))
    for parts, first, last in scans:
        out += jpeg_segment(0xDA, bytes([len(parts)]) + b"".join(bytes([c + 1, 0]) for c in parts)
                            + bytes([first, last, 0]))
        if len(parts) == 1:  # only the blocks that hold pixels
            c = parts[0]
            across = -(-(w * sampling[c][0]) // (8 * largest[0]))
            down = -(-(h * sampling[c][1]) // (8 * largest[1]))
            units = [[(c, y, x)] for y in range(down) for x in range(across)]
        else:
            units = [[(c, my * sampling[c][1] + y, mx * sampling[c][0] + x) for c in parts
                      for y in range(sampling[c][1]) for x in range(sampling[c][0])]
                     for my in range(mcus[1]) for mx in range(mcus[0])]
        bits, before = JpegBits(), [0] * count
        for k, unit in enumerate(units):
            if restart and k and k % restart == 0:
                bits.finish()
                bits.out += bytes([255, 0xD0 + (k // restart - 1 & 7)])
                before = [0] * count
            for c, y, x in unit:
                bits.block(coefs[c][y][x], before[c], first, last)
                before[c] = coefs[c][y][x][0]
        bits.finish()
        out += bytes(bits.out)
    return out + b"\xff\xd9", "jpg %s %s, restart %d, scans %d%s, adobe %s" % (
        colour, sampling, restart, len(scans), " progressive" * progressive, adobe)


WRITERS = {"png": png, "bmp": bmp, "tga": tga, "tif": tiff, "jpg": jpeg}


def write_random(stem, extension, rgba, r):
    """Writes stem.extension in a random variant; returns the path and a description."""
    data, description = WRITERS[extension](rgba, r)
    path = "%s.%s" % (stem, extension)
    with open(path, "wb") as f:
        f.write(data)
    return path, description.strip()
