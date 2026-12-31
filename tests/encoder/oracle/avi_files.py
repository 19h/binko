"""AVI files with unusual structures, for rad_fuzz.py.

RAD reads AVI files through Media Foundation, which is GStreamer under Wine. That finds the
pictures and the sound through several kinds of indexes, or by searching the file, and takes
much that isn't in the specification. Every choice here comes from the random generator that
the caller passes in.
"""
import struct

GUID_TAIL = bytes.fromhex("000000001000800000aa00389b71")

# Spellings of the same format, for the format chunk or, if that has none, the stream header.
CODES = {"I420": [b"I420", b"i420", b"IYUV"], "YV12": [b"YV12", b"yv12"], "YUY2": [b"YUY2", b"yuy2", b"YUNV", b"YUYV"],
         "UYVY": [b"UYVY", b"2vuy", b"HDYC"], "rgb": [bytes(4), bytes(4), b"DIB ", b"RGB ", b"RAW "]}


def chunk(name, data, size=None):
    return name + struct.pack("<I", len(data) if size is None else size) + data + b"\0" * (len(data) & 1)


def chunk_list(kind, data, size=None):
    return chunk(b"LIST", kind + data, size)


def stream_header(kind, handler, scale, rate, sample_size=0, length=0):
    return chunk(b"strh", struct.pack("<4s4sIIIIIIIIIII", kind, handler, 0, 0, 0, scale, rate, 0, length, 0, 0xFFFFFFFF,
                                      sample_size, 0) + bytes(4))


def video_format(w, h, bits, code, colours=0, palette=b""):
    return chunk(b"strf", struct.pack("<IiiHH4sIiiII", 40, w, h, 1, bits, code, 0, 0, 0, colours, 0) + palette)


def sound_format(tag, channels, rate, bits, byte_rate, block, mask=None, sub_tag=None):
    """With a mask, the format is an extensible one."""
    if mask is None:
        return chunk(b"strf", struct.pack("<HHIIHHH", tag, channels, rate, byte_rate, block, bits, 0))
    return chunk(b"strf", struct.pack("<HHIIHHHHIH", 0xFFFE, channels, rate, byte_rate, block, bits, 22, bits, mask, tag) + GUID_TAIL)


class Stream:
    """The chunks of its header list, and its data with the end of their names and their times."""

    def __init__(self, header, chunks=(), ending=b"dc", seconds=1.0):
        self.header, self.chunks, self.ending, self.seconds = header, list(chunks), ending, seconds


def chunk_name(r, number, ending):
    if r.random() < 0.03: return bytes([47, 58 + number]) + ending  # -1 * 10 + 10 + number
    return b"%02d" % number + (r.choice([b"dc", b"db", b"wb", b"xx"]) if r.random() < 0.05 else ending)


def assemble(r, streams, frame_time, notes):
    """A whole file. The structure goes into the list of notes."""
    parts = []  # (time, stream, name, data)
    for number, s in enumerate(streams):
        for i, data in enumerate(s.chunks):
            parts.append((i * s.seconds, number, chunk_name(r, number, s.ending), data))
    order = r.choice(["time", "time", "time", "streams", "backwards", "random"])
    if order == "time": parts.sort(key=lambda p: p[0])
    elif order == "backwards": parts.reverse()
    elif order == "random": r.shuffle(parts)
    index = r.choice(["old"] * 4 + ["absolute", "edited", "edited", "away", "none", "unused", "new", "new"])
    notes += [order, index]

    junk = lambda: chunk(r.choice([b"JUNK", b"JUNQ"]), r.randbytes(r.randint(0, 40))) if r.random() < 0.15 else b""
    # The data, and where each part of it starts behind the name of the list.
    movie, places, group = b"", [], r.random() < 0.15
    for part in parts:
        movie += junk()
        if group and r.random() < 0.4:
            inside = chunk(part[2], part[3])
            places.append(len(movie) + 12)
            movie += chunk_list(b"rec ", inside)
        else:
            places.append(len(movie))
            movie += chunk(part[2], part[3])
    if group: notes.append("groups")

    front, between, gaps = junk(), junk(), [junk() for s in streams]
    if r.random() < 0.1: between += chunk_list(b"INFO", chunk(b"ISFT", b"rad_fuzz"))
    if r.random() < 0.05: between += chunk(b"abcd", r.randbytes(r.randint(0, 9)))
    file_size = r.choice([0, 100, 0x7FFFFFFF, 0xFFFFFFFF]) if r.random() < 0.1 else None
    movie_size = r.choice([0, 4, 1 << 20, 0x7FFFFFF0]) if r.random() < 0.08 else None
    if movie_size is not None: notes.append("list of %d" % movie_size)

    def file_with(super_indexes, sub_indexes, old_index):
        """The file and the place of the list of the data."""
        headers = chunk(b"avih", struct.pack("<14I", frame_time, 0, 0, 0 if index in ("none", "unused") else 0x10, 0, 0,
                                             len(streams), 0, 0, 0, 0, 0, 0, 0))
        for s, gap, more in zip(streams, gaps, super_indexes): headers += gap + chunk_list(b"strl", s.header + more)
        body = b"AVI " + front + chunk_list(b"hdrl", headers) + between
        end = chunk_list(b"movi", movie + sub_indexes, movie_size) + old_index
        return chunk(b"RIFF", body + end, file_size), 8 + len(body)

    if index == "new":
        tops = [b""] * len(streams)
        for _ in range(2):  # The places depend on the sizes only.
            start = file_with(tops, b"", b"")[1]
            subs, tops = b"", []
            for number, s in enumerate(streams):
                own = [(places[i] + 8, len(p[3])) for i, p in enumerate(parts) if p[1] == number]
                pieces = [own] if len(own) < 4 else [own[:len(own) // 2], own[len(own) // 2:]]
                entries = b""
                for piece in pieces:
                    name = b"ix%02d" % number
                    sub = struct.pack("<HBBI4sQI", 2, 0, 1, len(piece), b"%02ddc" % number, start + 12, 0)
                    sub += b"".join(struct.pack("<II", at, size) for at, size in piece)
                    entries += struct.pack("<QII", start + 12 + len(movie) + len(subs), len(sub) + 8, len(piece))
                    subs += chunk(name, sub)
                tops.append(chunk(b"indx", struct.pack("<HBBI4sIII", 4, 0, 0, len(pieces), b"%02ddc" % number, 0, 0, 0) + entries))
        return file_with(tops, subs, b"")[0]

    old = b""
    if index != "none":
        base = file_with([b""] * len(streams), b"", b"")[1] + 8 if index == "absolute" else 0
        entries = [[p[2], 0x10, base + 4 + at, len(p[3])] for p, at in zip(parts, places)]
        if index == "edited" and entries:
            for _ in range(r.randint(1, 3)):
                kind, i = r.choice(["drop", "swap", "twice", "empty", "behind", "other", "group"]), r.randrange(len(entries))
                notes.append(kind)
                if kind == "drop" and len(entries) > 1: del entries[i]
                elif kind == "swap":
                    k = r.randrange(len(entries))
                    entries[i], entries[k] = entries[k], entries[i]
                elif kind == "twice": entries.insert(i, list(entries[i]))
                elif kind == "empty": entries[i][3] = 0
                elif kind == "behind": entries[i][2] += 1 << 28
                elif kind == "other": entries[i][0] = b"%02ddc" % r.randint(0, 20)
                elif kind == "group": entries.insert(i, [b"rec ", 0, 4, 100])
        old = chunk(b"idx1", b"".join(struct.pack("<4sIII", *e) for e in entries) + bytes(r.choice([0, 0, 0, 5])))
        if index == "away": old = chunk(b"JUNK", b"moved") + old
    if r.random() < 0.1: old += chunk(b"tail", r.randbytes(r.randint(0, 50)))
    return file_with([b""] * len(streams), b"", old)[0]
