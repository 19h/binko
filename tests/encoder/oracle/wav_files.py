"""WAV files with unusual structures, for rad_fuzz.py.

RAD has a reader of its own for PCM and float. What that doesn't take goes to Media
Foundation, which is GStreamer under Wine, with other rules. Every choice here comes from the
random generator that the caller passes in.
"""
import struct

from avi_files import GUID_TAIL, chunk


def format_chunk(r, tag, channels, rate, bits, notes):
    """The format, often with fields that don't fit each other."""
    block = channels * bits // 8
    byte_rate, stated_bits, mask = rate * block, bits, None
    if r.random() < 0.2: stated_bits = r.choice([0, 1, 4, bits - 4, 16])
    if r.random() < 0.12: block = max(0, r.choice([block + 1, block * 2, block // 2, 1, 0, r.randint(1, 9000)]))
    if r.random() < 0.2: byte_rate = r.choice([rate * block, byte_rate * 2, byte_rate * 2 // 3, byte_rate + 1, byte_rate - 1, 0])
    if r.random() < 0.35:
        places = r.choice([channels, channels, channels, r.randint(0, 18)])
        mask = r.choice([0, (1 << channels) - 1, sum(1 << i for i in r.sample(range(18), places))])
    head = struct.pack("<HHIIHH", tag if mask is None else 0xFFFE, channels, rate, byte_rate, block & 0xFFFF, stated_bits)
    if mask is not None: head += struct.pack("<HHIH", 22, bits, mask, tag) + GUID_TAIL
    elif r.random() < 0.3: head += r.choice([bytes(2), bytes(24), b"\1", b"\4\0abcd"])
    if r.random() < 0.03: head = head[:r.randint(12, len(head))]
    notes.append("tag %d, %d channels of %d/%d bits, %d Hz, block %d, %d bytes a second, %s" % (
        tag, channels, stated_bits, bits, rate, block, byte_rate, "-" if mask is None else hex(mask)))
    return chunk(b"fmt ", head)


def other_chunk(r, data, notes):
    """A chunk that has no business to change anything, although some do."""
    kind = r.choice(["LIST", "LIST", "JUNK", "fact", "cue ", "smpl", "id3 ", "bext", "data", "ds64", "fmt ", "none"])
    notes.append(kind)
    name = kind.encode()
    if kind == "LIST": return chunk(name, r.choice([b"INFOISFT\6\0\0\0abcde\0", b"INFO", b"adtl", b"abc", b""]))
    if kind == "fact": return chunk(name, r.choice([struct.pack("<I", r.randint(0, 60000)), b"", bytes(3), bytes(8)]))
    if kind == "cue ": return chunk(name, r.choice([bytes(4), struct.pack("<I", 1) + bytes(24), struct.pack("<I", 2) + bytes(24)]))
    if kind == "smpl": return chunk(name, bytes(r.choice([31, 32, 36, 60])))
    if kind == "data": return chunk(name, data[:r.choice([0, 1, 100, 2001])])
    if kind == "ds64": return large_sizes(r, r.randint(0, len(data)))
    if kind == "fmt ": return chunk(name, struct.pack("<HHIIHH", 1, 1, 8000, 16000, 2, 16))
    if kind == "none": return bytes(r.randint(1, 9))
    return chunk(name, r.randbytes(r.choice([0, 1, 5, 24, 603])))


def large_sizes(r, size):
    return chunk(b"ds64", struct.pack("<QQQI", 0, size, r.choice([0, 0, 1000]), 0)[:r.choice([28, 28, 28, 24, 23, 16, 15])])


def assemble(r, tag, channels, rate, bits, data, notes):
    """A whole file. The structure goes into the list of notes."""
    name = r.choice([b"RIFF"] * 14 + [b"RF64"] * 4 + [b"AVF0", b"RIFX"])
    size = r.choice([len(data)] * 6 + [0xFFFFFFFF, 0xFFFFFFFF, 0, len(data) * 2, len(data) // 2, len(data) - 1])
    notes.append("%s, size %d of %d" % (name.decode(), size, len(data)))
    parts = [format_chunk(r, tag, channels, rate, bits, notes)]
    sound = chunk(b"data", data, max(size, 0))
    if len(data) % 2 != 0 and r.random() < 0.5:
        notes.append("nothing fills up")
        sound = sound[:-1]
    parts.append(sound)
    if name == b"RF64" or r.random() < 0.05: parts.insert(r.choice([0, 0, 0, 1, 2]), large_sizes(r, r.choice([len(data), len(data) // 2, 0])))
    for _ in range(r.choice([0, 0, 0, 1, 1, 2, 3])): parts.insert(r.randint(0, len(parts)), other_chunk(r, data, notes))
    body = b"WAVE" + b"".join(parts)
    whole = name + struct.pack("<I", r.choice([len(body), len(body), 0, 0xFFFFFFFF, len(body) // 2])) + body
    if r.random() < 0.1:
        notes.append("cut")
        whole = whole[:r.randint(min(20, len(whole)), len(whole))]
    return whole
