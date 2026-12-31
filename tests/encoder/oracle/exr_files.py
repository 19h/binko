"""OpenEXR files in many variants, including broken ones that no library writes.

write_random() picks a variant from a random.Random, so that a file is a pure function
of the pixels and the seed. PIZ is written like OpenEXR does it: a bitmap of the values
that occur, Haar wavelets and a Huffman code with runs.
"""
import heapq
import struct

import numpy as np

import picture_files

UINT, HALF, FLOAT = 0, 1, 2
NONE, RLE, ZIPS, ZIP, PIZ = range(5)
LINES = {ZIP: 16, PIZ: 32}
DTYPES = {UINT: "<u4", HALF: "<f2", FLOAT: "<f4"}


# --------------------------------------------------------------------------
# Compression
# --------------------------------------------------------------------------
def predict(raw):
    """Puts the even bytes before the odd ones and takes differences."""
    b = np.frombuffer(raw, np.uint8)
    r = np.concatenate([b[0::2], b[1::2]]).astype(np.int32)
    d = r.copy()
    d[1:] = (r[1:] - r[:-1] + 128) & 255
    return d.astype(np.uint8).tobytes()


def rle(raw):
    out, i, literals = bytearray(), 0, 0
    data = predict(raw)

    def flush(end):
        start = end - literals
        while start < end:
            n = min(127, end - start)
            out.append(256 - n)
            out.extend(data[start:start + n])
            start += n

    while i < len(data):
        n = 1
        while n < 128 and i + n < len(data) and data[i + n] == data[i]: n += 1
        if n < 3:
            i, literals = i + n, literals + n
            continue
        flush(i)
        literals = 0
        out += bytes([n - 1, data[i]])
        i += n
    flush(len(data))
    return bytes(out)


def wavelet(v, highest):
    """One plane of 16-bit values (OpenEXR's wav2Encode)."""
    v = v.astype(np.int64)
    ny, nx = v.shape

    def both(a, b):
        if highest < 1 << 14:
            a, b = [(x ^ 0x8000) - 0x8000 for x in (a, b)]
            return (a + b) >> 1 & 0xffff, (a - b) & 0xffff
        a = (a + 0x8000) & 0xffff
        mean, difference = (a + b) >> 1, a - b
        return np.where(difference < 0, (mean + 0x8000) & 0xffff, mean), difference & 0xffff

    p = 1
    while 2 * p <= min(nx, ny):
        ys, xs = np.arange(0, ny - 2 * p + 1, 2 * p), np.arange(0, nx - 2 * p + 1, 2 * p)
        at = [np.ix_(ys + dy, xs + dx) for dy in (0, p) for dx in (0, p)]
        i00, i01 = both(v[at[0]], v[at[1]])
        i10, i11 = both(v[at[2]], v[at[3]])
        v[at[0]], v[at[2]] = both(i00, i10)
        v[at[1]], v[at[3]] = both(i01, i11)
        if nx & p:
            x = len(xs) * 2 * p
            v[ys, x], v[ys + p, x] = both(v[ys, x], v[ys + p, x])
        if ny & p:
            y = len(ys) * 2 * p
            v[y, xs], v[y, xs + p] = both(v[y, xs], v[y, xs + p])
        p *= 2
    return v.astype(np.uint16)


class Bits:
    """From the highest bit on."""

    def __init__(self):
        self.value, self.count = 0, 0
        self.out = bytearray()

    def put(self, value, bits):
        self.value = self.value << bits | value
        self.count += bits
        while self.count >= 8:
            self.count -= 8
            self.out.append(self.value >> self.count & 255)
        self.value &= (1 << self.count) - 1

    def finish(self):
        size = 8 * len(self.out) + self.count
        if self.count: self.out.append(self.value << (8 - self.count) & 255)
        return bytes(self.out), size


def code_lengths(counts):
    """{symbol: count} to {symbol: length}, with a Huffman tree."""
    heap = [(n, s, (s,)) for s, n in counts.items()]
    heapq.heapify(heap)
    lengths = dict.fromkeys(counts, 0)
    while len(heap) > 1:
        n, s, a = heapq.heappop(heap)
        m, t, b = heapq.heappop(heap)
        for symbol in a + b: lengths[symbol] += 1
        heapq.heappush(heap, (n + m, min(s, t), a + b))
    return lengths


def huffman(values):
    symbols, counts = np.unique(values, return_counts=True)
    counts = dict(zip(symbols.tolist(), counts.tolist()))
    first, run_symbol = min(counts), max(counts) + 1
    counts[run_symbol] = 1
    lengths = code_lengths(counts)
    per_length = [0] * 60
    for n in lengths.values(): per_length[n] += 1
    code, following = 0, [0] * 60
    for n in range(58, 0, -1): following[n], code = code, (code + per_length[n]) >> 1
    codes = {}
    for s in sorted(lengths):
        codes[s] = (following[lengths[s]], lengths[s])
        following[lengths[s]] += 1

    table, s = Bits(), first
    while s <= run_symbol:
        zeros = 0
        while s + zeros <= run_symbol and s + zeros not in lengths and zeros < 261: zeros += 1
        if zeros >= 6:
            table.put(63, 6)
            table.put(zeros - 6, 8)
        elif zeros >= 2: table.put(57 + zeros, 6)
        else: table.put(lengths.get(s, 0), 6)
        s += max(zeros, 1)
    table, _ = table.finish()

    data, i, values = Bits(), 0, values.tolist()
    while i < len(values):
        n = 0
        while n < 255 and i + n + 1 < len(values) and values[i + n + 1] == values[i]: n += 1
        code, length = codes[values[i]]
        data.put(code, length)
        if length + codes[run_symbol][1] + 8 < length * n:
            data.put(*codes[run_symbol])
            data.put(n, 8)
        else:
            for _ in range(n): data.put(code, length)
        i += n + 1
    data, size = data.finish()
    return struct.pack("<5I", first, run_symbol, len(table), size, 0) + table + data


def piz(planes):
    """Rows of the channels as arrays of 16-bit values with shape (lines, width, values per pixel)."""
    flat = np.concatenate([p.reshape(-1) for p in planes])
    used = np.zeros(65536, bool)
    used[flat] = True
    used[0] = False
    bitmap = np.packbits(used, bitorder="little")
    present = np.flatnonzero(bitmap)
    low, high = (int(present[0]), int(present[-1])) if len(present) else (8191, 0)
    used[0] = True
    table = np.cumsum(used) - 1
    highest = int(table[-1])
    out = [wavelet(table[p[:, :, i]], highest) for p in planes for i in range(p.shape[2])]
    # The two halves of a 32-bit value lie next to each other.
    values, at = [], 0
    for p in planes:
        values.append(np.stack(out[at:at + p.shape[2]], axis=-1).reshape(-1))
        at += p.shape[2]
    data = huffman(np.concatenate(values))
    return struct.pack("<HH", low, high) + bitmap[low:high + 1].tobytes() + struct.pack("<i", len(data)) + data


@np.errstate(over="ignore", invalid="ignore")  # some values are too large on purpose
def compress(channels, compression):
    """channels: (type, rows) pairs."""
    rows = len(channels[0][1])
    arrays = [a.astype(DTYPES[t], copy=False) for t, a in channels]
    raw = b"".join(a[y].tobytes() for y in range(rows) for a in arrays)
    if compression == RLE: return raw, rle(raw)
    if compression in (ZIPS, ZIP): return raw, picture_files.zlib_stream(predict(raw))
    if compression == PIZ:
        return raw, piz([np.frombuffer(a.tobytes(), "<u2").reshape(rows, a.shape[1], -1) for a in arrays])
    return raw, raw


# --------------------------------------------------------------------------
# Files
# --------------------------------------------------------------------------
def attribute(name, kind, value):
    return name.encode() + b"\0" + kind.encode() + b"\0" + struct.pack("<I", len(value)) + value


def exr_bytes(channels, compression, origin=(0, 0), line_order=0, tile=None, sampling=1, others=(), chunk_count=None,
              has_table=True, keeps_larger=False, flags=0):
    """channels: (name, type, plane) triples in the order of the file.

    keeps_larger: store a chunk as it is if compression makes it larger, as OpenEXR does."""
    h, w = channels[0][2].shape
    x0, y0 = origin
    box = struct.pack("<4i", x0, y0, x0 + w - 1, y0 + h - 1)
    header = struct.pack("<II", 20000630, 2 | flags | (0x200 if tile else 0))
    header += attribute("channels", "chlist", b"".join(
        n.encode() + b"\0" + struct.pack("<iB3xii", t, 0, sampling, sampling) for n, t, _ in channels) + b"\0")
    header += attribute("compression", "compression", bytes([compression]))
    header += attribute("dataWindow", "box2i", box) + attribute("displayWindow", "box2i", box)
    header += attribute("lineOrder", "lineOrder", bytes([line_order]))
    header += attribute("pixelAspectRatio", "float", struct.pack("<f", 1))
    header += attribute("screenWindowCenter", "v2f", bytes(8)) + attribute("screenWindowWidth", "float", struct.pack("<f", 1))
    if tile: header += attribute("tiles", "tiledesc", struct.pack("<iiB", *tile, 0))
    if chunk_count is not None: header += attribute("chunkCount", "int", struct.pack("<i", chunk_count))
    for o in others: header += attribute(*o)
    header += b"\0"

    chunks = []
    if tile:
        for ty in range(0, h, tile[1]):
            for tx in range(0, w, tile[0]):
                raw, data = compress([(t, p[ty:ty + tile[1], tx:tx + tile[0]]) for _, t, p in channels], compression)
                chunks.append(struct.pack("<4i", tx // tile[0], ty // tile[1], 0, 0) + chunk(raw, data, keeps_larger))
    else:
        step = LINES.get(compression, 1)
        for y in range(0, h, step):
            raw, data = compress([(t, p[y:y + step]) for _, t, p in channels], compression)
            chunks.append(struct.pack("<i", y0 + y) + chunk(raw, data, keeps_larger))
    at, offsets = len(header) + 8 * len(chunks), [0] * len(chunks)
    order = list(range(len(chunks)))
    if line_order == 1: order.reverse()  # the table goes from top to bottom all the same
    for i in order:
        offsets[i] = at
        at += len(chunks[i])
    if not has_table: offsets = [0] * len(chunks)
    return header + struct.pack("<%dQ" % len(offsets), *offsets) + b"".join(chunks[i] for i in order)


def chunk(raw, data, keeps_larger):
    if keeps_larger and len(data) >= len(raw): data = raw
    return struct.pack("<I", len(data)) + data


PRIMARIES = {
    "rec709": (0.64, 0.33, 0.3, 0.6, 0.15, 0.06, 0.3127, 0.329),
    "rec2020": (0.708, 0.292, 0.17, 0.797, 0.131, 0.046, 0.3127, 0.329),
    "p3": (0.68, 0.32, 0.265, 0.69, 0.15, 0.06, 0.3127, 0.329),
    "aces": (0.7347, 0.2653, 0.0, 1.0, 0.0001, -0.077, 0.32168, 0.33767),
}


@np.errstate(over="ignore", invalid="ignore")
def write_random(path, planes, r):
    """planes: red, green, blue and alpha as float32. Returns what kind of file it is."""
    h, w = planes[0].shape
    planes = dict(zip("RGBA", planes))
    names = r.choice(["ABGR", "BGR", "BGR"])
    layout = r.choice(["usual"] * 6 + ["more", "missing", "twice", "shuffled", "many"])
    if layout == "missing": names = names.replace(r.choice(names), "")
    names = list(names)
    if layout == "more": names += r.sample(["V", "X", "Z", "ZBack", "r", "a", "RY", "Y"], r.randint(1, 4))
    if layout == "many": names += ["L%02d" % i for i in range(r.randint(8, 20))]
    if layout == "twice": names.append(r.choice(names))
    names = r.sample(names, len(names)) if layout == "shuffled" else sorted(names)
    kinds = r.choice([[HALF]] * 5 + [[FLOAT], [FLOAT], [UINT], [HALF, FLOAT], [HALF, FLOAT, UINT]])
    channels = []
    for name in names:
        kind, plane = r.choice(kinds), planes.get(name)
        if plane is None: plane = planes[r.choice("RGB")] * r.choice([0.25, 0.5, 2])
        if kind == UINT and r.random() < 0.5: plane = plane.astype("<f4").view("<u4")  # RAD takes them for floats
        elif kind == UINT: plane = np.clip(plane * 1000, 0, 4e9)
        channels.append((name, kind, plane))
    compression = r.choice([NONE, RLE, ZIPS, ZIP, PIZ, PIZ])
    options = {}
    if r.random() < 0.15: options["origin"] = (r.randint(-50, 50), r.randint(-50, 50))
    if r.random() < 0.15: options["line_order"] = r.choice([1, 1, 2])
    if r.random() < 0.15:
        options["tile"] = r.choice([(w, h), (w, h), (w + r.randint(1, 40), h + r.randint(0, 40)),
                                    (w, h + r.randint(1, 40)), (max(1, w // 2), h), (16, 16)])
    if r.random() < 0.05: options["sampling"] = 2
    if r.random() < 0.05: options["has_table"] = False
    if r.random() < 0.2: options["keeps_larger"] = True
    if r.random() < 0.05: options["flags"] = r.choice([0x400, 0x800, 0x1000])
    if r.random() < 0.05: options["chunk_count"] = r.choice([0, 1, (h + LINES.get(compression, 1) - 1) // LINES.get(compression, 1)])
    others = []
    if r.random() < 0.3:
        name = r.choice(sorted(PRIMARIES))
        options["primaries"] = name
        others.append(("chromaticities", "chromaticities", struct.pack("<8f", *PRIMARIES[name])))
    if r.random() < 0.1: others.append(("comments", "string", b"of no use"))
    used = {k: v for k, v in options.items() if k != "primaries"}
    data = exr_bytes(channels, compression, others=others, **used)
    with open(path, "wb") as f:
        f.write(data)
    return dict(options, compression=compression, channels=" ".join("%s%d" % (n, t) for n, t, _ in channels))
