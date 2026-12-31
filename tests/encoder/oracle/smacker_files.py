"""Random Smacker files for rad_fuzz.py.

RAD reads Smacker files with its own player. The files made here use everything that this
player understands, not only what RAD's Smacker compressor writes: trees of any shape, every
kind of block and palette command, several tracks in all formats, and damaged data.
"""
import struct

import numpy as np

RUNS = list(range(1, 60)) + [128, 256, 512, 1024, 2048]
MONO, FULL, SKIP, FILL = range(4)
PLAIN, SMALL, FLAT = range(3)  # full blocks: all pixels, 2x2 of them for each one, or pairs of equal rows


class Bits:
    """Bits of a stream, the lowest one of a byte first."""

    def __init__(self):
        self.bits = []

    def put(self, value, count):
        self.bits.extend(value >> i & 1 for i in range(count))

    def bytes(self):
        return np.packbits(np.array(self.bits, dtype=np.uint8), bitorder="little").tobytes()


# --------------------------------------------------------------------------
# Trees: a leaf is an int, another node a pair
# --------------------------------------------------------------------------
def make_tree(r, values):
    """A tree of any shape with these leaves, some of them several times."""
    nodes = list(values)
    if len(nodes) < 200 and r.random() < 0.2:
        nodes += r.choices(nodes, k=r.randint(1, 8))
    r.shuffle(nodes)
    is_chain = len(nodes) < r.choice([10, 60, 66, 70]) and r.random() < 0.3
    while len(nodes) > 1:
        i = 0 if is_chain else r.randrange(len(nodes) - 1)
        nodes[i:i + 2] = [(nodes[i], nodes[i + 1]) if r.random() < 0.5 else (nodes[i + 1], nodes[i])]
    return nodes[0]


def write_tree(bits, tree, write_leaf):
    """Returns the number of nodes."""
    count, todo = 0, [tree]
    while todo:
        node = todo.pop()
        count += 1
        if isinstance(node, tuple):
            bits.put(1, 1)
            todo += [node[1], node[0]]
        else:
            bits.put(0, 1)
            write_leaf(node)
    bits.put(0, 1)
    return count


def paths(tree):
    """The ways to each leaf."""
    out, todo = {}, [(tree, [])]
    while todo:
        node, path = todo.pop()
        if isinstance(node, tuple):
            todo += [(node[0], path + [0]), (node[1], path + [1])]
        else:
            out.setdefault(node, []).append(path)
    return out


class ByteTree:
    """A tree for these bytes. The files can leave it out if 0 is the only one."""

    def __init__(self, r, values, is_optional):
        self.r = r
        self.is_there = not is_optional or set(values) != {0} or r.random() < 0.3
        self.tree = make_tree(r, sorted(set(values) | set(r.sample(range(256), r.choice([0, 0, 1, 5])))))
        self.paths = paths(self.tree)

    def write(self, bits):
        write_tree(bits, self.tree, lambda v: bits.put(v, 8))

    def put(self, bits, value):
        if self.is_there: bits.bits += self.r.choice(self.paths[value])


class CodeTree:
    """One of the four trees with 16-bit codes, some of which can stand for the last three codes."""

    def __init__(self, r, bits, codes):
        self.r = r
        self.paths, self.recent = None, [0, 0, 0]
        codes = set(codes) or {0}
        if codes == {0} and r.random() < 0.8:
            bits.put(0, 1)
            self.bytes = r.choice([0, 0, 12, 1000])
            return
        codes |= {r.randrange(65536) for _ in range(r.choice([0, 0, 1, 10]))}
        self.escapes = []
        while len(self.escapes) < 3:
            code = r.randrange(65536)
            if code not in codes: self.escapes.append(code)
        if r.random() < 0.1: self.escapes[2] = self.escapes[r.randrange(2)]
        leaves = sorted(codes | set(r.sample(self.escapes, r.choice([0, 1, 2, 3, 3, 3]))))
        bits.put(1, 1)
        parts = []
        for shift in (0, 8):
            part = ByteTree(r, [c >> shift & 255 for c in leaves], True)
            bits.put(part.is_there, 1)
            if part.is_there: part.write(bits)
            parts.append(part)
        for code in self.escapes: bits.put(code, 16)

        def write_leaf(code):
            parts[0].put(bits, code & 255)
            parts[1].put(bits, code >> 8)
        tree = make_tree(r, leaves)
        nodes = write_tree(bits, tree, write_leaf)
        self.paths = paths(tree)
        self.bytes = 4 * nodes + r.choice([0, 0, 0, 1, 12, 1000])
        if r.random() < 0.004: self.bytes -= 4  # RAD refuses that

    def start_frame(self):
        self.recent = [0, 0, 0]

    def put(self, bits, code):
        if self.paths is not None:
            ways = list(self.paths.get(code, []))
            for i, escape in enumerate(self.escapes):
                if self.recent[i] == code and self.escapes.index(escape) == i: ways += self.paths.get(escape, [])
            bits.bits += self.r.choice(ways)
        if code != self.recent[0]: self.recent = [code] + self.recent[:2]


# --------------------------------------------------------------------------
# Pictures
# --------------------------------------------------------------------------
def pair(pixels):
    return int(pixels[0]) | int(pixels[1]) << 8


def block_codes(kind, b):
    """The codes for a block of 4x4 pixels, as (tree, code)."""
    if kind == MONO:
        low, high = int(b.min()), int(b.max())
        if (b[0, 0] == high) != (low == high): low, high = high, low
        bits = np.packbits((b != low).ravel(), bitorder="little")
        return [(1, low | high << 8), (0, pair(bits))]
    if kind == (FULL, PLAIN):
        return [(2, code) for row in b for code in (pair(row[2:]), pair(row[:2]))]
    if kind == (FULL, SMALL):
        return [(2, pair(b[y, ::2])) for y in (0, 2)]
    if kind == (FULL, FLAT):
        return [(2, code) for y in (0, 2) for code in (pair(b[y, 2:]), pair(b[y, :2]))]
    return []


def picture_commands(r, old, new, has_modes):
    """(type code, mode, codes) for runs of blocks. The columns and rows beyond the blocks stay as they are."""
    rows, columns = new.shape[0] // 4, new.shape[1] // 4
    kinds, blocks = [], []
    for y in range(rows):
        for x in range(columns):
            at = np.s_[4 * y:4 * y + 4, 4 * x:4 * x + 4]
            b, choices = new[at], [(FULL, PLAIN)]
            if len(np.unique(b)) == 1: choices += [(FILL, int(b[0, 0]))] * 6
            if len(np.unique(b)) <= 2: choices += [MONO] * 3
            if has_modes and (b[::2] == b[1::2]).all():
                choices += [(FULL, FLAT)] * 2
                if (b[:, ::2] == b[:, 1::2]).all(): choices += [(FULL, SMALL)] * 3
            if (b == old[at]).all(): choices = [SKIP] * 40 + choices
            kind = kinds[-1] if kinds and kinds[-1] in choices and r.random() < 0.9 else r.choice(choices)
            kinds.append(kind)
            blocks.append(b)
    out, at = [], 0
    while at < len(kinds):
        end = at
        while end < len(kinds) and kinds[end] == kinds[at]: end += 1
        while at < end:
            fitting = [i for i, run in enumerate(RUNS) if run <= end - at]
            run = fitting[-1] if r.random() < 0.8 else r.choice(fitting)
            if end == len(kinds) and r.random() < 0.3: run = r.randrange(fitting[-1], 64)  # goes past the end
            last = min(end, at + RUNS[run])
            kind, extra = kinds[at] if isinstance(kinds[at], tuple) else (kinds[at], 0)
            colour = extra if kind == FILL else r.choice([0, 0, 0, 7])
            codes = [c for b in blocks[at:last] for c in block_codes(kinds[at], b)]
            out.append((kind | run << 2 | colour << 8, extra if kind == FULL and has_modes else None, codes))
            at = last
    return out


# --------------------------------------------------------------------------
# Palettes
# --------------------------------------------------------------------------
def palette_chunk(r, old, new):
    """The commands that turn one palette of 6-bit colours into another one."""
    out, at = bytearray(), 0
    while at < 256:
        keep = 0
        while at + keep < 256 and keep < 128 and old[at + keep] == new[at + keep]: keep += 1
        if at + keep == 256 and r.random() < 0.5: break
        copies = [i for i in range(256) if old[i] == new[at]] if r.random() < 0.3 else []
        if keep and r.random() < 0.95:
            out.append(0x80 | keep - 1)
            at += keep
        elif copies:
            start, count = r.choice(copies), 1
            while at + count < 256 and start + count < 256 and count < 64 and old[start + count] == new[at + count]:
                count += 1
            # RAD ends a copy at the end of either palette.
            written = r.randint(count, 64) if 256 in (at + count, start + count) else count
            out += bytes([0x40 | written - 1, start])
            at += count
        else:
            out += bytes(c | r.choice([0, 0, 0, 0x40, 0x80, 0xC0]) if i else c for i, c in enumerate(new[at]))
            at += 1
    while len(out) % 4 != 3: out.append(r.randrange(128, 256))
    return bytes([(len(out) + 1) // 4]) + out


def next_palette(r, palette):
    palette = list(palette)
    kind = r.choice(["all", "some", "some", "shift", "same", "gray"])
    if kind == "all":
        palette = [tuple(r.randrange(64) for _ in range(3)) for _ in range(256)]
    elif kind == "gray":
        palette = [(i // 4,) * 3 for i in range(256)]
    elif kind == "some":
        for _ in range(r.randint(1, 40)): palette[r.randrange(256)] = tuple(r.randrange(64) for _ in range(3))
    elif kind == "shift":
        start = r.randrange(256)
        palette = palette[start:] + palette[:start]
    return palette


# --------------------------------------------------------------------------
# Sound
# --------------------------------------------------------------------------
def delta_chunk(r, pcm, bits_per_sample):
    """Sound as differences: pcm has a row per sample, with values of 8 or 16 bits."""
    out = Bits()
    channels, size = pcm.shape[1], bits_per_sample // 8
    out.put(1, 1)
    out.put(channels - 1, 1)
    out.put(size - 1, 1)
    steps = np.diff(pcm.astype(np.int64), axis=0) % (1 << bits_per_sample)
    parts = [[(steps[:, c] >> 8 * i & 255).tolist() for i in range(size)] for c in range(channels)]
    trees = []
    for part in (p for channel in parts for p in channel):
        out.put(r.randrange(2), 1)
        tree = ByteTree(r, part or [0], False)
        tree.write(out)
        trees.append(tree)
    for c in reversed(range(channels)):
        for i in reversed(range(size)): out.put(int(pcm[0, c]) >> 8 * i & 255, 8)
    order = [p for channel in parts for p in channel]
    for i in range(len(steps)):
        for tree, part in zip(trees, order): tree.put(out, part[i])
    data = out.bytes()
    return struct.pack("<I", len(pcm) * channels * size) + data


class Track:
    """A track with what the frames hold of it; packets are None where they hold nothing."""

    def __init__(self, rate, channels, bits, kind, packets):
        self.packets = packets
        self.field = rate | 0x40000000 | (channels == 2) << 28 | (bits == 16) << 29
        self.field |= {"plain": 0, "deltas": 0x80000000, "rdft": 0x88000000, "dct": 0x84000000}[kind]
        self.largest = max([len(p) if kind == "plain" else struct.unpack_from("<I", p)[0] for p in packets if p] + [0])


def make_track(r, pcm, rate, frames, fps, kind):
    """Splits 16-bit sound among the frames, as plain samples or differences."""
    bits, channels = r.choice([8, 16, 16]), pcm.shape[1]
    samples = (pcm.astype(np.int64) >> 8) + 128 if bits == 8 else pcm.astype(np.int64)
    ahead = r.choice([0, 0, rate // 4, rate, rate])
    packets, at = [], 0
    for i in range(frames):
        end = min(len(samples), int((i + 1) * rate / fps) + ahead)
        part, at = samples[at:end], max(at, end)
        if len(part) == 0 or r.random() < 0.05:
            packets.append(None)
        elif kind == "plain":
            data = part.astype(np.uint8 if bits == 8 else "<i2").tobytes()
            packets.append(data + bytes(r.choice([0, 0, 0, 1, 2, 3])))
        else:
            packets.append(delta_chunk(r, part % (1 << bits), bits))
    return Track(rate, channels, bits, kind, packets)


# --------------------------------------------------------------------------
# Files
# --------------------------------------------------------------------------
def write_smacker(path, r, pictures, rate, tracks):
    """pictures are arrays of palette indices; tracks maps numbers from 0 to 6 to tracks. Returns a description."""
    height, width = pictures[0].shape
    version, frames = r.choice("244"), len(pictures)
    has_ring = r.random() < 0.3
    shown = list(pictures) + ([pictures[min(1, frames - 1)]] if has_ring else [])
    # A first frame that leaves out blocks shows what was in RAD's memory before.
    old = np.zeros_like(pictures[0]) if r.random() < 0.05 else 1 - np.minimum(pictures[0], 1)
    commands = []
    for picture in shown:
        commands.append(picture_commands(r, old, picture, version == "4"))
        old = picture
    chunk = Bits()
    used = [[], [], [], [code for frame in commands for code, _, _ in frame]]
    for frame in commands:
        for _, _, codes in frame:
            for tree, code in codes: used[tree].append(code)
    trees = [CodeTree(r, chunk, codes) for codes in used]
    chunk = chunk.bytes() + bytes(r.choice([0, 0, 1, 2, 3, 9]))

    black = [(0, 0, 0)] * 256
    data, kinds, palette = [], [], black
    for i, frame in enumerate(commands):
        out, kind = b"", 0
        if i == 0 or r.random() < 0.3:
            following = next_palette(r, palette)
            out, kind, palette = palette_chunk(r, palette, following), 1, following
        for number, track in sorted(tracks.items()):
            packet = track.packets[i] if i < frames else None
            if packet is None: continue
            packet += bytes(-len(packet) % 4 if r.random() < 0.9 else 0)
            out += struct.pack("<I", len(packet) + 4) + packet
            kind |= 2 << number
        bits = Bits()
        for tree in trees: tree.start_frame()
        for code, mode, codes in frame:
            trees[3].put(bits, code)
            if mode is not None: bits.bits += {PLAIN: [0, 0], SMALL: [1], FLAT: [0, 1]}[mode]
            for tree, value in codes: trees[tree].put(bits, value)
        out += bits.bytes()
        data.append(out + bytes(-len(out) % 4 + r.choice([0, 0, 4])))
        kinds.append(kind)
    flags = has_ring | r.choice([0, 0, 2, 4])
    head = struct.pack("<4s3IiI", b"SMK" + version.encode(), width, height, frames, rate, flags)
    fields = [tracks[i].field if i in tracks else 0 for i in range(7)]
    head += struct.pack("<7I", *[r.choice([tracks[i].largest] * 5 + [0, 100]) if i in tracks else 0 for i in range(7)])
    head += struct.pack("<5I", len(chunk), *[t.bytes for t in trees])
    head += struct.pack("<7I", *fields) + bytes(4)
    sizes = [len(d) | r.choice([0, 0, 1, 2]) for d in data]
    parts = [head, struct.pack("<%dI" % len(sizes), *sizes) + bytes(kinds), chunk] + data
    info = dict(version=version, ring=has_ring, rate=rate, tracks=["%d:%x" % (i, f) for i, f in enumerate(fields) if f])
    b = bytearray(b"".join(parts))
    if r.random() < 0.3:
        info["damage"] = damage(r, b, [len(p) for p in parts])
    with open(path, "wb") as f:
        f.write(b)
    info["bytes"] = len(b)
    return info


def write_program(path, r, movie):
    """A Windows program with a movie behind it, whose string table says where (after a colon)."""
    def strings(offset):
        texts = [""] * 16
        for i in r.sample(range(16), r.randint(1, 5)): texts[i] = r.choice(["RAD Video", "a: b", "::", "12:x", "Ready:"])
        if offset is not None:
            texts[r.randrange(16)] = r.choice(["", " ", "Player "]) + ":%d" % offset + r.choice(["", " ", " /N 5"])
        return b"".join(struct.pack("<H", len(t)) + t.encode("utf-16le") for t in texts)

    def build(offset):
        def directory(entries):
            return struct.pack("<IIHHHH", 0, 0, 0, 0, 0, len(entries)) + b"".join(struct.pack("<II", *e) for e in entries)
        blocks = {number: strings(offset if number in with_offset else None) for number in numbers}
        # Three levels (kind, number, language), then where the data is, then the data.
        count = len(numbers)
        by_language = 24 + 16 + 8 * count
        entries = by_language + 24 * count
        at, places, data = entries + 16 * count, b"", b""
        for number in numbers:
            places += struct.pack("<IIII", 0x1000 + at + len(data), len(blocks[number]), 0, 0)
            data += blocks[number] + bytes(-len(blocks[number]) % 4)
        tree = directory([(6, 0x80000000 | 24)])
        tree += directory([(number, 0x80000000 | by_language + 24 * i) for i, number in enumerate(numbers)])
        tree += b"".join(directory([(0x409, entries + 16 * i)]) for i in range(count))
        section = tree + places + data
        size = len(section)
        section += bytes(-size % 512)
        directories = struct.pack("<4I", 0, 0, 0, 0) + struct.pack("<2I", 0x1000, size) + bytes(8 * 13)
        sizes = struct.pack("<IIHHHHHHIIIIHH", 0x1000, 512, 4, 0, 0, 0, 4, 0, 0, 0x1000 + (size + 4095 & ~4095), 512, 0, 2, 0)
        if is_wide:
            options = struct.pack("<HBBIIIIIQ", 0x20B, 6, 0, 0, len(section), 0, 0, 0x1000, 0x400000) + sizes + struct.pack("<4Q2I", *[4096] * 4, 0, 16)
        else:
            options = struct.pack("<HBBIIIIIII", 0x10B, 6, 0, 0, len(section), 0, 0, 0x1000, 0x1000, 0x400000) + sizes + struct.pack("<4I2I", *[4096] * 4, 0, 16)
        options += directories
        head = b"MZ" + bytes(58) + struct.pack("<I", 64) + b"PE\0\0"
        head += struct.pack("<HHIIIHH", 0x8664 if is_wide else 0x14C, 1, 0, 0, 0, len(options), 0x22 if is_wide else 0x102) + options
        head += struct.pack("<8sIIIIIIHHI", b".rsrc", size, 0x1000, len(section), 512, 0, 0, 0, 0, 0x40000040)
        return head + bytes(512 - len(head)) + section

    is_wide = r.random() < 0.5
    numbers = r.choice([[2], [2], [1], [1, 2], [1, 2, 7], [7]])  # RAD looks at number 2, or at 1 without one
    with_offset = r.choice([numbers, numbers, numbers, numbers[-1:]])
    gap = r.choice([0, 0, 4, 1000])
    offset, state = 0, r.getstate()
    for _ in range(4):  # the number of digits can change the size
        r.setstate(state)
        program = build(offset)
        offset = len(program) + gap
    with open(path, "wb") as f:
        f.write(program + bytes(gap) + movie + bytes(r.choice([0, 0, 500])))
    return dict(strings=numbers, wide=is_wide, gap=gap)


def damage(r, b, sizes):
    """Changes bytes in one part of a file, or cuts the file."""
    starts = [sum(sizes[:i]) for i in range(len(sizes))]
    kind = r.choice(["cut", "cut", "frames", "frames", "frames", "sound", "table", "trees", "header"])
    if kind == "cut":
        at = r.choice([r.randint(starts[3], len(b)), r.choice(starts[3:]) + r.choice([-4, 0, 1, 4, 8]), r.randint(0, len(b))])
        del b[max(0, at):]
        return "cut at %d" % at
    part = {"header": 0, "table": 1, "trees": 2}.get(kind)
    if part is None: part = r.choice([i for i in range(3, len(sizes)) if sizes[i]] or [2])
    changes = []
    for _ in range(r.choice([1, 1, 2, 5])):
        size = sizes[part] if kind != "sound" else min(sizes[part], 60)
        at = starts[part] + (r.choice([24, 28, 52, 56, 60, 64, 68, 72, 76, 12, 16, 20]) + r.randrange(4)
                             if kind == "header" else r.randrange(size))
        b[at] = r.choice([0, 255, r.randrange(256), b[at] ^ 1 << r.randrange(8)])
        changes.append(at)
    return "%s at %s" % (kind, changes)
