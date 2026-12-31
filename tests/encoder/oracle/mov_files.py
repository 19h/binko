"""Random QuickTime files for rad_fuzz.py.

RAD reads QuickTime files with a reader of its own. The files made here use what this reader
understands: all of its codecs, PCM in every arrangement and IMA ADPCM, atoms in any order,
every kind of sample table, several tracks, and damaged data.
"""
import struct

import numpy as np

import picture_files


def atom(name, data, is_long=False):
    if is_long: return struct.pack(">I", 1) + name + struct.pack(">Q", 16 + len(data)) + data
    return struct.pack(">I", 8 + len(data)) + name + data


def full_atom(name, data, version=0):
    return atom(name, bytes([version, 0, 0, 0]) + data)


# --------------------------------------------------------------------------
# Pictures: rgba is an array of bytes, height x width x 4
# --------------------------------------------------------------------------
def deeper(values, bits, rng):
    """Bytes with random bits below them."""
    more = bits - 8
    return values.astype(np.uint32) << more | rng.integers(0, 1 << more, values.shape, dtype=np.uint32)


def rgb555(rgba):
    red, green, blue = (rgba[:, :, c].astype(np.uint16) >> 3 for c in range(3))
    return (red << 10 | green << 5 | blue).astype(">u2")


def packed_422(rgba, order, flip):
    """Two pixels in four bytes; order names Y, Cb, second Y, Cr or another arrangement."""
    even = np.concatenate([rgba, rgba[:, -1:]], 1) if rgba.shape[1] & 1 else rgba
    parts = dict(y=even[:, ::2, 1], z=even[:, 1::2, 1], b=even[:, ::2, 2] ^ flip, r=even[:, ::2, 0] ^ flip)
    return np.stack([parts[c] for c in order], -1).tobytes()


def v210(rgba, rng):
    h, w = rgba.shape[:2]
    padded = np.zeros((h, -(-w // 48) * 48, 4), np.uint8)
    padded[:, :w] = rgba
    deep = deeper(padded, 10, rng)
    values = np.empty(deep.shape[:2] + (2,), np.uint32)
    values[:, ::2, 0], values[:, 1::2, 0], values[:, :, 1] = deep[:, ::2, 2], deep[:, ::2, 0], deep[:, :, 1]
    v = values.reshape(h, -1, 3)
    return (v[:, :, 0] | v[:, :, 1] << 10 | v[:, :, 2] << 20).astype("<u4").tobytes()


def rgb10(rgba, rng, shift, order, multiple):
    h, w = rgba.shape[:2]
    padded = np.zeros((h, -(-w // multiple) * multiple, 4), np.uint8)
    padded[:, :w] = rgba
    deep = deeper(padded, 10, rng)
    return ((deep[:, :, 0] << 20 | deep[:, :, 1] << 10 | deep[:, :, 2]) << shift).astype(order + "u4").tobytes()


def run_lengths(r, new, old):
    """Animation. Without an old picture it is a key frame, with one it may skip what is the same."""
    h = len(new)
    first, last = 0, h
    if old is not None:
        changed = np.flatnonzero((new != old).any((1, 2)))
        if len(changed) == 0: return r.choice([bytes(4), struct.pack(">I", 8) + bytes(4)])
        if r.random() < 0.8: first, last = int(changed[0]), int(changed[-1]) + 1
    has_lines = old is not None or r.random() < 0.3
    out = bytearray(struct.pack(">HHHH", first, 0, last - first, 0) if has_lines else b"")
    longest = r.choice([1, 5, 127, 127])
    for y in range(first, last):
        row = new[y]
        w = len(row)
        same = (row == old[y]).all(1) if old is not None else np.zeros(w, bool)
        # Where a run of equal pixels, or of ones to skip, ends.
        changes = (row[1:] != row[:-1]).any(1)
        x = 0
        while x < w and same[x] and x < 254: x += 1
        out.append(x + 1)
        while x < w:
            n = 0
            while x + n < w and same[x + n] and n < 254: n += 1
            if n:
                if x + n == w and r.random() < 0.9: break
                out += bytes([0, n + 1])
                x += n
                continue
            n = 1
            while x + n < w and n < 128 and not changes[x + n - 1]: n += 1
            if n > 1 and r.random() < 0.95:
                out.append(256 - n)
                out += row[x].tobytes()
            else:
                n = 1
                while x + n < w and n < longest and not same[x + n] and changes[x + n - 1]: n += 1
                out.append(n)
                out += row[x:x + n].tobytes()
            x += n
        out.append(255)
    body = struct.pack(">H", 8 if has_lines else 0) + bytes(out) + b"\0" * r.choice([0, 1])
    return struct.pack(">I", 4 + len(body)) + body


def animation(r, pictures, depth):
    """The frames, and which of them are key frames."""
    if depth == 16: rows = [rgb555(p)[:, :, None].view(np.uint8) for p in pictures]
    else: rows = [p[:, :, [0, 1, 2] if depth == 24 else [3, 0, 1, 2]] for p in pictures]
    rows = [np.ascontiguousarray(p) for p in rows]
    keys = [i == 0 or r.random() < 0.25 for i in range(len(rows))]
    return [run_lengths(r, p, None if key else rows[i - 1]) for i, (p, key) in enumerate(zip(rows, keys))], keys


def swizzle(order):
    return lambda rgba, r, rng: rgba[:, :, order].tobytes()


class Bits:
    """The bits of a part of a ProRes slice."""

    def __init__(self): self.value = self.count = 0

    def put(self, value, count):
        self.value = self.value << count | value
        self.count += count

    def code(self, book, value):
        """Rice codes for small values, exponential Golomb codes for others."""
        rice, golomb, switch = book >> 5, book >> 2 & 7, (book & 3) + 1
        if value < switch << rice: return self.put(1 << rice | value & (1 << rice) - 1, (value >> rice) + 1 + rice)
        value += (1 << golomb) - (switch << rice)
        self.put(value, 2 * value.bit_length() - golomb + switch - 1)

    def data(self): return (self.value << -self.count % 8).to_bytes(-(-self.count // 8), "big")


def prores_plane(r, means, scale):
    """The mean values of blocks, between -512 and 511, and random bits for the other coefficients."""
    bits, old, change = Bits(), 0, 3
    for i, mean in enumerate(means):
        value = int(mean) * 8 // scale
        if i == 0: bits.code(184, value * 2 if value >= 0 else -2 * value - 1)
        else:
            step, book = value - old, (4, 40, 77, 112)[min(abs(change), 3)]
            signed = -step if change < 0 else step
            bits.code(book, signed * 2 if signed >= 0 else -2 * signed - 1)
            change = step
        old = value
    ones = r.choice([0, 0.02, 0.1, 0.3, 0.5, 0.7])
    if ones:
        for _ in range(r.choice([0, 10, 100, 600])): bits.put(r.random() < ones, 1)
    return bits.data()


def prores(rgba, r, chroma, alpha):
    """A frame of red, green and blue used as Cr, Y and Cb; chroma 2 stands for 4:2:2 and 3 for 4:4:4."""
    h, w = rgba.shape[:2]
    interlace = r.choice([0, 0, 0, 1, 2])
    scales = r.choice([0, 0, 3, 3, 1, 2])
    matrices = bytes(r.randint(2, 63) for _ in range(64 * bin(scales).count("1")))
    header = (struct.pack(">HH4sHHBBBBBBBB", 20 + len(matrices), 0, b"test", w, h, chroma << 6 | interlace << 2, 0, 1, 1,
                          r.choice([0, 1, 1, 6, 9]), 32 | alpha, 0, scales) + matrices)
    fields = [rgba] if interlace == 0 else [rgba[0::2], rgba[1::2]] if interlace == 1 else [rgba[1::2], rgba[0::2]]
    pictures = b""
    for field in fields:
        table, slices, shift = [], [], r.choice([0, 1, 2, 3, 3, 3])
        rows, columns = -(-field.shape[0] // 16), -(-w // 16)
        full = np.zeros((rows * 16, columns * 16, 4), np.int64)
        full[:field.shape[0], :w] = field
        blocks = full.reshape(rows * 2, 8, columns * 2, 8, 4).sum((1, 3)) // 16 - 512
        for y in range(rows):
            x = 0
            while x < columns:
                size = 1 << shift
                while size > columns - x: size //= 2
                scale = r.choice([1, 2, 4, 8, 20, 200])
                step = 4 * (scale if scale <= 128 else 4 * scale - 384)
                units = blocks[2 * y:2 * y + 2, 2 * x:2 * (x + size)].reshape(2, size, 2, 4).transpose(1, 0, 2, 3)
                parts = [prores_plane(r, units[:, :, :, 1].reshape(-1), step)]
                for c in (2, 0):
                    values = units[:, :, :, c].transpose(0, 2, 1).reshape(-1) if chroma == 3 else units[:, :, :, c].mean(2).astype(np.int64).reshape(-1)
                    parts.append(prores_plane(r, values, step))
                if alpha: parts.append(r.randbytes(r.choice([1, 20, 200])))
                sizes = struct.pack(">%dH" % (3 if alpha else 2), *(len(p) for p in parts[:3 if alpha else 2]))
                slices.append(bytes([(2 + len(sizes)) << 3, scale]) + sizes + b"".join(parts))
                table.append(len(slices[-1]))
                x += size
        body = struct.pack(">%dH" % len(table), *table) + b"".join(slices)
        pictures += struct.pack(">BIHB", 64, 8 + len(body), len(table) & 0xFFFF, shift << 4) + body
    data = b"icpf" + header + pictures
    return struct.pack(">I", 4 + len(data)) + data


# (tag, depth) and what makes a frame
CODECS = {
    "raw16": (b"raw ", 16, lambda p, r, rng: rgb555(p).tobytes()),
    "raw24": (b"raw ", 24, swizzle([0, 1, 2])),
    "raw32": (b"raw ", 32, swizzle([3, 0, 1, 2])),
    "RGBA": (b"RGBA", 32, swizzle([0, 1, 2, 3])),
    "ABGR": (b"ABGR", 32, swizzle([3, 2, 1, 0])),
    "ARGB": (b"ARGB", 32, swizzle([3, 0, 1, 2])),
    "BGRA": (b"BGRA", 32, swizzle([2, 1, 0, 3])),
    "2vuy": (b"2vuy", 24, lambda p, r, rng: packed_422(p, "byrz", 0)),
    "yuvs": (b"yuvs", 24, lambda p, r, rng: packed_422(p, "ybzr", 0)),
    "yuv2": (b"yuv2", 24, lambda p, r, rng: packed_422(p, "ybzr", 128)),
    "v308": (b"v308", 24, swizzle([0, 1, 2])),
    "v408": (b"v408", 32, swizzle([2, 1, 0, 3])),
    "v210": (b"v210", 24, lambda p, r, rng: v210(p, rng)),
    "r210": (b"r210", 30, lambda p, r, rng: rgb10(p, rng, 0, ">", 64)),
    "R10k": (b"R10k", 30, lambda p, r, rng: rgb10(p, rng, 2, ">", 1)),
    "R10g": (b"R10g", 30, lambda p, r, rng: rgb10(p, rng, 2, "<", 1)),
    "b48r": (b"b48r", 48, lambda p, r, rng: deeper(p[:, :, :3], 16, rng).astype(">u2").tobytes()),
    "b64a": (b"b64a", 64, lambda p, r, rng: deeper(p[:, :, [3, 0, 1, 2]], 16, rng).astype(">u2").tobytes()),
    "png": (b"png ", 24, lambda p, r, rng: picture_files.png(p, r)[0]),
    "png32": (b"png ", 32, lambda p, r, rng: picture_files.png(p, r)[0]),
    "jpeg": (b"jpeg", 24, lambda p, r, rng: picture_files.jpeg(p, r)[0]),
    "prores422": (b"apcn", 24, lambda p, r, rng: prores(p, r, 2, 0)),
    "prores422hq": (b"apch", 24, lambda p, r, rng: prores(p, r, 2, 0)),
    "prores444": (b"ap4h", 24, lambda p, r, rng: prores(p, r, 3, 0)),
    "prores444a": (b"ap4h", 32, lambda p, r, rng: prores(p, r, 3, r.choice([1, 2, 2]))),
    "rle16": (b"rle ", 16, None),
    "rle24": (b"rle ", 24, None),
    "rle32": (b"rle ", 32, None),
}
WIDE = ("v210", "r210", "R10k", "R10g", "b48r", "b64a", "prores422", "prores422hq", "prores444", "prores444a")


# --------------------------------------------------------------------------
# Sound
# --------------------------------------------------------------------------
IMA_STEPS = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
             107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724,
             796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026,
             4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500,
             20350, 22385, 24623, 27086, 29794, 32767]
IMA_INDEX = [-1, -1, -1, -1, 2, 4, 6, 8]


def ima4(r, pcm):
    """Packets of 34 bytes for 64 samples of every channel. Some start with other values than the last one ended."""
    pcm = np.concatenate([pcm, np.zeros((-len(pcm) % 64, pcm.shape[1]), pcm.dtype)]).tolist()
    state = [[0, 0] for _ in pcm[0]]
    breaks = r.choice([0, 0, 0.1])
    out = bytearray()
    for at in range(0, len(pcm), 64):
        for c, s in enumerate(state):
            if r.random() < breaks: s[:] = [r.randint(-32768, 32767), r.randint(0, 88)]
            value, index = s
            out += struct.pack(">H", value & 0xFF80 | index)
            codes = []
            for sample in pcm[at:at + 64]:
                step, code, change = IMA_STEPS[index], 0, IMA_STEPS[index] >> 3
                difference = sample[c] - value
                if difference < 0: code, difference = 8, -difference
                for bit, part in ((4, step), (2, step >> 1), (1, step >> 2)):
                    if difference >= part:
                        code |= bit
                        difference -= part
                        change += part
                value = max(-32768, min(32767, value - change if code & 8 else value + change))
                index = max(0, min(88, index + IMA_INDEX[code & 7]))
                codes.append(code)
            s[:] = [value, index]
            out += bytes(low | high << 4 for low, high in zip(codes[::2], codes[1::2]))
    return bytes(out)


# Tag of a sound format: (format tag of a WAV file, bits) for the samples
SOUNDS = {b"raw ": [(1, 8)], b"sowt": [(1, 16)], b"twos": [(1, 16)], b"in24": [(1, 24)], b"in32": [(1, 32)],
          b"fl32": [(3, 32)], b"fl64": [(3, 64)], b"lpcm": [(1, 8), (1, 16), (1, 24), (1, 32), (3, 32), (3, 64)],
          b"ima4": [(1, 16)]}


class Sound:
    """A sound track in a random format; encode(pcm, format) gives little-endian samples."""

    def __init__(self, r, pcm, rate, encode):
        self.rate, self.channels, self.samples = rate, pcm.shape[1], len(pcm)
        self.tag = r.choice(sorted(SOUNDS))
        kind = r.choice(SOUNDS[self.tag])
        self.bits, self.is_float = kind[1], kind[0] == 3
        self.version = 2 if self.tag == b"lpcm" else r.choice([0, 0, 1])
        self.enda = r.choice([None, None, 0, 1]) if self.tag not in (b"lpcm", b"ima4") else None
        swaps = self.tag in (b"twos", b"in24", b"in32", b"fl32", b"fl64") and self.enda != 1
        if self.tag == b"lpcm": swaps = r.random() < 0.5
        self.is_big = swaps
        size = self.bits // 8
        if self.tag == b"ima4":
            self.data, self.block, self.samples = ima4(r, pcm), 34 * self.channels, -(-len(pcm) // 64)
        else:
            self.data, self.block = encode(pcm, kind), size * self.channels
            if swaps: self.data = np.frombuffer(self.data, np.uint8).reshape(-1, size)[:, ::-1].tobytes()
        self.stated_bits = self.bits if r.random() < 0.97 else r.choice([8, 16, 24, 32])

    def description(self, r):
        bits = self.stated_bits
        extra = b""
        if self.enda is not None:
            extra = atom(b"enda", struct.pack(">H", self.enda))
            if r.random() < 0.7: extra = atom(b"wave", atom(b"frma", self.tag) + extra + atom(b"\0\0\0\0", b""))
        head = struct.pack(">HHI", self.version, 0, 0)
        if self.version == 2:
            flags = self.is_float | 2 * self.is_big | 4 * (not self.is_float) | 8
            return (head + struct.pack(">HHhHI", 3, 16, -2, 0, 65536) + struct.pack(">IdIIIIII", 72, self.rate,
                    self.channels, 0x7F000000, bits, flags, self.block, 1) + extra)
        head += struct.pack(">HHhHI", self.channels, bits, 0, 0, (self.rate << 16) & 0xFFFFFFFF)
        if self.version == 1:
            samples = 64 if self.tag == b"ima4" else 1
            head += struct.pack(">IIII", samples, 34 if self.tag == b"ima4" else bits // 8, self.block, 2)
        return head + extra


# --------------------------------------------------------------------------
# Tracks
# --------------------------------------------------------------------------
class Track:
    """Samples in chunks, with the tables for them."""

    def __init__(self, r, kind, samples, chunks):
        self.r, self.kind, self.samples = r, kind, samples
        self.per_chunk = chunks  # numbers of samples
        self.chunks, at = [], 0
        for n in chunks:
            self.chunks.append(b"".join(samples[at:at + n]))
            at += n
        self.offsets = [0] * len(chunks)
        self.is_wide = r.random() < 0.15
        self.sizes = [len(s) for s in samples]
        self.is_uniform = len(set(self.sizes)) == 1 and r.random() < 0.8
        self.is_small = max(self.sizes, default=0) < 65536 and r.random() < 0.1
        self.keys = self.times = self.header = None
        self.timescale = 600
        self.size = (0, 0)
        self.descriptions = []
        self.version = r.choice([0, 0, 0, 1])
        self.order = r.sample(range(5), 5) if r.random() < 0.3 else range(5)
        self.stated_count = self.stated_size = None
        self.key_kind = r.choice(["stss"] * 8 + ["stps", "rap", "none"])

    def chunk_runs(self):
        runs = []
        for i, n in enumerate(self.per_chunk):
            if not runs or runs[-1][1] != n: runs.append((i + 1, n))
        return runs

    def tables(self):
        parts = []
        body = b"".join(struct.pack(">I", 8 + len(d)) + tag + d for tag, d in self.descriptions)
        parts.append(full_atom(b"stsd", struct.pack(">I", len(self.descriptions)) + body))
        parts.append(full_atom(b"stts", struct.pack(">I", len(self.times)) + b"".join(struct.pack(">II", *t) for t in self.times)))
        runs = self.chunk_runs()
        parts.append(full_atom(b"stsc", struct.pack(">I", len(runs)) + b"".join(struct.pack(">III", *run, 1) for run in runs)))
        count = self.stated_count if self.stated_count is not None else len(self.sizes)
        if self.stated_size is not None or self.is_uniform:
            size = self.stated_size if self.stated_size is not None else self.sizes[0]
            parts.append(full_atom(b"stsz", struct.pack(">II", size, count)))
        elif self.is_small:
            bits = 8 if max(self.sizes) < 256 else 16
            parts.append(full_atom(b"stz2", struct.pack(">II", bits, count) + b"".join(s.to_bytes(bits // 8, "big") for s in self.sizes)))
        else:
            parts.append(full_atom(b"stsz", struct.pack(">II", 0, count) + struct.pack(">%dI" % len(self.sizes), *self.sizes)))
        if self.is_wide: parts.append(full_atom(b"co64", struct.pack(">I", len(self.offsets)) + struct.pack(">%dQ" % len(self.offsets), *self.offsets)))
        else: parts.append(full_atom(b"stco", struct.pack(">I", len(self.offsets)) + struct.pack(">%dI" % len(self.offsets), *self.offsets)))
        parts = [parts[0]] + [parts[1:][i] for i in self.order if i < len(parts) - 1]
        if self.keys is not None and self.key_kind != "none":
            if self.key_kind == "rap":
                groups = b"".join(struct.pack(">II", 1, int(k)) for k in self.keys)
                parts.append(full_atom(b"sbgp", b"rap " + struct.pack(">I", len(self.keys)) + groups))
            else:
                numbers = [i + 1 for i, k in enumerate(self.keys) if k]
                parts.append(full_atom(self.key_kind.encode(), struct.pack(">%dI" % (len(numbers) + 1), len(numbers), *numbers)))
        return atom(b"stbl", b"".join(parts))

    def atoms(self, number):
        r, long = self.r, self.version == 1
        seconds = sum(c * d for c, d in self.times)
        w, h = self.size
        times = bytes(16 if long else 8)
        length = struct.pack(">Q" if long else ">I", seconds)
        matrix = struct.pack(">9I", 65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
        header = full_atom(b"tkhd", times + struct.pack(">II", number, 0) + length + bytes(8) + struct.pack(">HHHH", 0, 0, 256, 0)
                           + matrix + struct.pack(">II", w << 16, h << 16), self.version)
        media = [full_atom(b"mdhd", times + struct.pack(">I", self.timescale) + length + struct.pack(">HH", 0, 0), self.version),
                 full_atom(b"hdlr", b"mhlr" + self.kind + bytes(12) + b"\x04Test")]
        info = {b"vide": full_atom(b"vmhd", bytes(8)), b"soun": full_atom(b"smhd", bytes(4))}.get(self.kind, b"")
        info += full_atom(b"hdlr", b"dhlrurl " + bytes(12) + b"\0") if self.has_data_handler else b""
        info += atom(b"dinf", full_atom(b"dref", struct.pack(">I", 1) + full_atom(b"url ", b"")))
        media.append(atom(b"minf", info + self.tables()))
        edits = atom(b"edts", full_atom(b"elst", struct.pack(">IIiI", 1, seconds, 0, 65536))) if self.has_edits else b""
        return atom(b"trak", header + edits + atom(b"mdia", b"".join(media)))

    @property
    def has_data_handler(self): return len(self.sizes) % 3 != 0

    @property
    def has_edits(self): return len(self.sizes) % 2 != 0


def split(r, count, choices):
    """Numbers of samples for chunks."""
    out, n = [], r.choice(choices)
    while count > 0:
        if r.random() < 0.2: n = r.choice(choices)
        out.append(min(n, count))
        count -= out[-1]
    return out


def picture_track(r, rng, name, pictures, fps):
    tag, depth, make = CODECS[name]
    h, w = pictures[0].shape[:2]
    keys = None
    if make is None: samples, keys = animation(r, pictures, depth)
    else: samples = [make(p, r, rng) for p in pictures]
    if r.random() < 0.05: samples = [s + bytes(r.choice([1, 4, 100])) for s in samples]
    track = Track(r, b"vide", samples, split(r, len(samples), r.choice([[1], [1, 2, 3], [5], [100]])))
    if keys is not None: track.keys = keys
    track.size = (w, h)
    scale = r.choice([1, 1, 10, 512, 1001])
    track.timescale, delta = fps[0] * scale, fps[1] * scale
    track.times = [(len(samples), delta)]
    info = dict(codec=name, w=w, h=h, n=len(samples), fps="%d/%d" % fps)
    if r.random() < 0.1:  # frames that last longer, or shorter
        track.times = [(1, delta + r.randint(-delta + 1, delta)) if r.random() < 0.3 else (1, delta) for _ in samples]
        info["times"] = [d for _, d in track.times]
    elif r.random() < 0.05:  # the number of frames comes from the times alone
        track.times = [(max(1, len(samples) + r.choice([-1, 1, 3])), delta)]
        info["times"] = track.times

    # The version and the vendor, the quality, the size, 72 dpi, one frame per sample, the name.
    data = struct.pack(">HHIIIHHIIIH", 0, 0, 0, 0, 0, w, h, 72 << 16, 72 << 16, 0, 1) + bytes(32) + struct.pack(">Hh", depth, -1)
    if name in WIDE or r.random() < 0.5:
        colours = [r.choice([1, 1, 5, 6, 9, 9, 11, 12, 2]), r.choice([1, 1, 13, 16, 16, 18, 18, 2]), r.choice([1, 1, 5, 6, 9, 0])]
        full = r.random() < 0.3
        data += r.choice([atom(b"colr", b"nclc" + struct.pack(">HHH", *colours))] * 3
                         + [atom(b"colr", b"nclx" + struct.pack(">HHHB", *colours, full << 7))] * 3
                         + [atom(b"colr", b"prof" + bytes(20)), b""])
        info.update(colours=colours, full=full)
    if r.random() < 0.3: data += atom(b"pasp", struct.pack(">II", 1, 1))
    if r.random() < 0.3: data += atom(b"fiel", b"\1\0")
    track.descriptions = [(tag, bytes(6) + struct.pack(">H", 1) + data)]
    if r.random() < 0.04:  # RAD takes the depth of the first one and the codec of the last one
        other = r.choice(sorted(CODECS))
        track.descriptions.insert(r.randrange(2), (CODECS[other][0], track.descriptions[0][1]))
        info["other"] = other
    return track, info


def sound_track(r, sound):
    """The size of a sample in the file is usually given as 1."""
    track = Track(r, b"soun", [], [])
    counts = split(r, sound.samples, r.choice([[sound.samples], [1000, 1024], [r.randint(1, 5000)], [100, 200, 4000]]))[:3000]
    at = 0
    track.per_chunk, track.chunks = counts, []
    for n in counts:
        track.chunks.append(sound.data[at:at + n * sound.block])
        at += n * sound.block
    track.offsets = [0] * len(counts)
    track.stated_count = sound.samples
    track.stated_size = r.choice([1, 1, sound.block]) if sound.tag != b"ima4" else r.choice([0, sound.block])
    if track.stated_size == 0: track.stated_count = 0
    track.timescale = sound.rate
    track.times = [(sound.samples * (64 if sound.tag == b"ima4" else 1), 1)]
    track.descriptions = [(sound.tag, bytes(6) + struct.pack(">H", 1) + sound.description(r))]
    return track, dict(sound=sound.tag.decode(), rate=sound.rate, ch=sound.channels, bits=sound.bits, version=sound.version,
                       samples=sound.samples, enda=sound.enda, stated=sound.stated_bits)


def write_mov(path, r, tracks, damaged=True):
    """Writes tracks in a random arrangement."""
    chunks = [(i, k) for i, t in enumerate(tracks) for k in range(len(t.chunks))]
    order = r.choice(["tracks", "tracks", "mixed", "random"])
    if order == "mixed": chunks.sort(key=lambda c: c[1] / len(tracks[c[0]].chunks))
    if order == "random": r.shuffle(chunks)
    gap = r.choice([0, 0, 0, 1, 16])

    def junk():
        if r.random() < 0.7: return b""
        return atom(r.choice([b"free", b"skip", b"wide", b"udta", b"abcd", b"uuid"]),
                    b"" if r.random() < 0.5 else bytes(r.choice([8, 30, 500])))

    start = r.choice([b"", atom(b"ftyp", b"qt  \0\0\2\0qt  "), atom(b"ftyp", b"qt  \0\0\2\0qt  "), atom(b"wide", b"")])
    pieces = [start, junk(), junk(), junk()]
    is_first, is_long = r.random() < 0.4, r.random() < 0.1
    version = r.choice([0, 0, 1])
    scale = r.choice([600, 1000, 90000])
    extra = r.choice([b"", b"", atom(b"udta", atom(b"name", b"Test")), atom(b"iods", bytes(8))])

    def movie():
        head = bytes(16 if version else 8) + struct.pack(">I", scale) + bytes(8 if version else 4)
        return atom(b"moov", full_atom(b"mvhd", head + bytes(80), version) + b"".join(t.atoms(i + 1) for i, t in enumerate(tracks)) + extra)

    at = sum(map(len, pieces[:3])) + (len(movie()) if is_first else 0) + (16 if is_long else 8)
    data = bytearray()
    for i, k in chunks:
        tracks[i].offsets[k] = at + len(data)
        data += tracks[i].chunks[k] + bytes(gap)
    media = atom(b"mdat", bytes(data), is_long)
    b = bytearray(pieces[0] + pieces[1] + (movie() if is_first else b"") + pieces[2] + media + pieces[3] + (b"" if is_first else movie()))
    info = dict(order=order, tables_first=is_first, gap=gap)
    if damaged: info["damage"] = damage(r, b)
    with open(path, "wb") as f:
        f.write(b)
    return info


def damage(r, b):
    """Changes bytes in the pictures, the sound or the tables, or cuts the file."""
    kind = r.choice(["cut", "data", "data", "data", "table", "table", "atoms"])
    if kind == "cut":
        at = r.randint(0, len(b))
        del b[at:]
        return "cut at %d" % at
    media, movie = b.find(b"mdat"), b.find(b"moov")
    if kind == "data":
        end = movie if movie > media else len(b)
        places = [r.randrange(media, end) for _ in range(r.choice([1, 2, 10]))]
    elif kind == "table":
        name = r.choice([b"stsd", b"stts", b"stsc", b"stsz", b"stco", b"stss", b"tkhd", b"mdhd", b"mvhd"])
        at = b.find(name, movie)
        if at < 0: at = movie
        places = [min(len(b) - 1, at + 4 + r.randrange(r.choice([12, 12, 80])))]
    else:
        end = media if media > movie else len(b)
        places = [r.randrange(movie, end)]
    for at in places:
        b[at] = r.choice([0, 255, 1, r.randrange(256), b[at] ^ 1 << r.randrange(8)])
    return "%s at %s" % (kind, places)
