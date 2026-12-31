#!/usr/bin/env python3
"""Seeded differential fuzzer: RAD's reference encoder versus bink2_encode.

Every case is a pure function of (profile, seed), so a failure is reproduced
with `--profile P --seeds N`. The reference encoder is not distributed with
this repository; point at it with:

  RAD_EXE     path to RAD's encoder
  RAD_WINE    path to Wine (default: wine)
  WINEPREFIX  wine prefix to use
  DISPLAY     X display (Xvfb is fine)
  RAD_ZERO_EXE  optional: an encoder that starts with zeroed memory, used to explain diffs

Outcomes:
  ok       both encoders wrote identical files
  diff     both wrote a file and the bytes differ
  heap     the bytes differ, but RAD writes exactly our file when its memory is
           zeroed: the usual output depends on what was left in memory, not
           only on input and settings. Still not a pass.
  stale    the bytes differ, and bink2_encode has warned that RAD shows old memory there:
           that of Media Foundation, or buffers that RAD itself used before for an
           OpenEXR file. Zeroed memory doesn't help there. Not a pass.
  ours     RAD wrote a file and bink2_encode failed
  rejected neither wrote a file (RAD often ends in a message box that stays open)
  onlyours RAD refused the input and bink2_encode wrote a file
  timeout  RAD did not finish in any of its runs, but bink2_encode did

Regression without RAD: --record FILE stores the hashes of the inputs and of
RAD's output for the outcomes ok, heap and rejected, and --check FILE generates
the same cases again and compares only bink2_encode with these hashes.
"""
import argparse
import collections
import concurrent.futures as cf
import glob
import hashlib
import json
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import avi_files  # noqa: E402
import exr_files  # noqa: E402
import mov_files  # noqa: E402
import picture_files  # noqa: E402
import smacker_files  # noqa: E402
import wav_files  # noqa: E402
from run_cli_oracle import map_switches  # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))

HDR_FLAG = 0x4  # OpenFlags::Hdr: 12 more bytes of extended header


# --------------------------------------------------------------------------
# Content
# --------------------------------------------------------------------------
def spectral(rng, w, h, beta):
    """Natural-image-like 1/f^beta noise, 0..1."""
    fy = np.fft.fftfreq(h)[:, None]
    fx = np.fft.rfftfreq(w)[None, :]
    f = np.sqrt(fy * fy + fx * fx)
    f[0, 0] = 1.0
    spec = np.fft.rfft2(rng.standard_normal((h, w))) / f ** beta
    spec[0, 0] = 0
    out = np.fft.irfft2(spec, s=(h, w))
    lo, hi = out.min(), out.max()
    return (out - lo) / (hi - lo) if hi > lo else np.full((h, w), 0.5)


CONTENT = ["flat", "gradient", "noise", "natural", "pan", "boxes", "cuts",
           "fade", "text", "static", "sine", "mixed"]


def make_planes(rng, kind, w, h, n, nplanes=3):
    """n frames of nplanes uint8 planes at full resolution."""
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    frames = []
    if kind == "flat":
        base = rng.integers(0, 256, nplanes)
        for _ in range(n):
            frames.append([np.full((h, w), int(b), np.uint8) for b in base])
        return frames
    pad = 24
    tex = [spectral(rng, w + 2 * pad, h + 2 * pad, float(rng.uniform(0.7, 2.2)))
           for _ in range(nplanes)]
    vx, vy = float(rng.uniform(-3, 3)), float(rng.uniform(-3, 3))
    amp = float(rng.uniform(40, 255))
    off = float(rng.uniform(0, 255 - min(amp, 255)))
    cut_len = int(rng.integers(2, 8))
    freq = rng.uniform(0.02, 0.6, (nplanes, 2))
    boxes = [(int(rng.integers(1, max(2, w))), int(rng.integers(1, max(2, h))),
              rng.uniform(-4, 4, 2), rng.uniform(0, 1, 2) * [w, h],
              rng.integers(0, 256, nplanes)) for _ in range(int(rng.integers(1, 5)))]
    bits = [rng.integers(0, 2, (h // 2 + 1, w // 2 + 1)) for _ in range(nplanes)]
    grad = rng.uniform(-4, 4, (nplanes, 2))
    noise_amp = float(rng.uniform(1, 128))
    for t in range(n):
        planes = []
        for p in range(nplanes):
            if kind == "gradient":
                a = 128 + grad[p, 0] * (xx + t * vx) + grad[p, 1] * yy
            elif kind == "noise":
                a = 128 + rng.uniform(-noise_amp, noise_amp, (h, w))
            elif kind in ("natural", "static"):
                a = off + amp * tex[p][pad:pad + h, pad:pad + w]
                if kind == "natural":
                    a = a + rng.normal(0, 2.0, (h, w))
            elif kind == "pan":
                sx = int(round(pad + max(-pad, min(pad, vx * t))))
                sy = int(round(pad + max(-pad, min(pad, vy * t))))
                a = off + amp * tex[p][sy:sy + h, sx:sx + w]
            elif kind == "boxes":
                a = off + 0.3 * amp * tex[p][pad:pad + h, pad:pad + w]
                for bw, bh, vel, pos, col in boxes:
                    x0 = int(pos[0] + vel[0] * t) % max(1, w)
                    y0 = int(pos[1] + vel[1] * t) % max(1, h)
                    a[y0:y0 + bh, x0:x0 + bw] = col[p]
            elif kind == "cuts":
                seg = t // cut_len
                a = 255 * np.roll(tex[p], (seg * 7, seg * 13), (0, 1))[:h, :w]
                if seg % 2:
                    a = 255 - a * 0.7
            elif kind == "fade":
                k = 1 - t / max(1, n - 1)
                a = (off + amp * tex[p][pad:pad + h, pad:pad + w]) * k
            elif kind == "text":
                b = np.kron(bits[p], np.ones((2, 2)))[:h, :w]
                a = 255.0 * np.roll(b, int(t * vx), 1)
            elif kind == "sine":
                a = 128 + 120 * np.sin(freq[p, 0] * (xx + vx * t)) * np.cos(
                    freq[p, 1] * (yy + vy * t))
            else:  # mixed: flat / textured / noisy regions side by side
                a = off + amp * tex[p][pad:pad + h, pad:pad + w]
                a[:, : w // 3] = 90
                a[h // 2:, w // 2:] += rng.uniform(-40, 40, a[h // 2:, w // 2:].shape)
                a = np.roll(a, int(t * vx), 1)
            planes.append(np.clip(np.rint(a), 0, 255).astype(np.uint8))
        frames.append(planes)
    return frames


# --------------------------------------------------------------------------
# Input files
# --------------------------------------------------------------------------
def write_y4m(path, frames, w, h, fps):
    cw, ch = (w + 1) // 2, (h + 1) // 2
    with open(path, "wb") as f:
        f.write(b"YUV4MPEG2 W%d H%d F%d:%d Ip A1:1 C420jpeg\n" % (w, h, fps[0], fps[1]))
        for y, u, v in frames:
            f.write(b"FRAME\n" + y.tobytes() + u[::2, ::2][:ch, :cw].tobytes()
                    + v[::2, ::2][:ch, :cw].tobytes())


def write_png(path, planes):
    with open(path, "wb") as f:
        f.write(picture_files.plain_png(np.stack(planes, axis=-1)))


def write_png_seq(directory, frames, alpha):
    for i, planes in enumerate(frames):
        write_png(os.path.join(directory, "f%03d.png" % i), planes[: 4 if alpha else 3])
    return os.path.join(directory, "f???.png*0-%d" % (len(frames) - 1))


def make_pcm(rng, rate, ch, nsamp):
    t = np.arange(nsamp) / rate
    out = np.zeros((nsamp, ch))
    kind = str(rng.choice(["tones", "noise", "sweep", "transient", "silence", "mix"]))
    for c in range(ch):
        if kind in ("tones", "mix"):
            for _ in range(int(rng.integers(1, 6))):
                out[:, c] += rng.uniform(0.02, 0.3) * np.sin(
                    2 * np.pi * rng.uniform(40, rate * 0.45) * t + rng.uniform(0, 6))
        if kind in ("noise", "mix"):
            out[:, c] += rng.normal(0, rng.uniform(0.001, 0.3), nsamp)
        if kind == "sweep":
            out[:, c] = 0.6 * np.sin(2 * np.pi * (50 * t + rate * 0.2 * t * t))
        if kind == "transient" and nsamp:
            for _ in range(5):
                k = int(rng.integers(0, nsamp))
                m = min(400, nsamp - k)
                out[k:k + m, c] += rng.normal(0, 0.6, m) * np.exp(-np.arange(m) / 60)
    if ch == 2 and rng.random() < 0.4:
        out[:, 1] = out[:, 0] * rng.uniform(0, 1) + 0.1 * out[:, 1]
    return np.clip(np.rint(out * 32767), -32768, 32767).astype("<i2")


# Sample formats: (format tag, bits)
FORMATS = [(1, 8), (1, 16), (1, 24), (1, 32), (3, 32), (3, 64)]


def encode_samples(pcm, fmt, rng):
    """int16 samples in another format, with noise in the bits below. Floats stay as they are."""
    tag, bits = fmt
    if pcm.dtype.kind == "f":
        return pcm.astype("<f%d" % (bits // 8)).tobytes()
    if fmt == (1, 16):
        return pcm.tobytes()
    if fmt == (1, 8):
        return ((pcm >> 8) + 128).astype(np.uint8).tobytes()
    if tag == 3:
        x = (pcm + rng.uniform(-0.5, 0.5, pcm.shape)) / 32768.0 * float(rng.choice([1, 1, 1, 1.3]))
        return x.astype("<f%d" % (bits // 8)).tobytes()
    x = (pcm.astype(np.int64) << (bits - 16)) + rng.integers(0, 1 << (bits - 16), pcm.shape)
    b = x.astype("<i8").tobytes()
    return np.frombuffer(b, np.uint8).reshape(-1, 8)[:, :bits // 8].tobytes()


def wave_format(fmt, ch, rate, extensible=False):
    tag, bits = fmt
    ba = ch * bits // 8
    head = struct.pack("<HHIIHH", 0xFFFE if extensible else tag, ch, rate, rate * ba, ba, bits)
    if extensible:
        head += struct.pack("<HHIH", 22, bits, (1 << ch) - 1, tag) + bytes.fromhex("000000001000800000aa00389b71")
    return head


def write_wav(path, data, fmt, ch, rate, extensible=False, extra=b""):
    head = wave_format(fmt, ch, rate, extensible)
    body = (b"WAVEfmt " + struct.pack("<I", len(head)) + head + extra +
            b"data" + struct.pack("<I", len(data)) + data + (b"\0" if len(data) & 1 else b""))
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", len(body)) + body)


AVI_FORMATS = {"I420": 12, "IYUV": 12, "YV12": 12, "YUY2": 16, "UYVY": 16, "pal8": 8, "bgr": 24, "bgrx": 32}


def avi_picture(planes, name, top_down=False):
    """The bytes of a picture in a format of an AVI file. Its planes are Y, Cb and
    Cr or B, G, R and A; the first one also holds the palette indexes."""
    def rows(p):
        # Rows are padded to 4 bytes, and planar pictures have an even number of luma
        # rows. RAD assumes that: with less it reads past the end of each chunk and
        # encodes whatever the heap holds there.
        p = p.reshape(p.shape[0], -1)
        return np.pad(p, ((0, 0), (0, -p.shape[1] & 3)), mode="edge").tobytes()

    if AVI_FORMATS[name] == 12:
        y = np.pad(planes[0], ((0, planes[0].shape[0] & 1), (0, 0)), mode="edge")
        u, v = planes[1][::2, ::2], planes[2][::2, ::2]
        return rows(y) + (rows(v) + rows(u) if name == "YV12" else rows(u) + rows(v))
    if AVI_FORMATS[name] == 16:
        y, u, v = (np.pad(p, ((0, 0), (0, p.shape[1] & 1)), mode="edge") for p in planes[:3])
        packed = [y[:, ::2], u[:, ::2], y[:, 1::2], v[:, ::2]]
        return rows(np.stack(packed if name == "YUY2" else [packed[i] for i in (1, 0, 3, 2)], axis=-1))
    pixels = planes[0] if name == "pal8" else np.stack(planes[:AVI_FORMATS[name] // 8], axis=-1)
    return rows(pixels if top_down else pixels[::-1])


def write_avi(path, frames, w, h, fps, pcm, rate, fmt=(1, 16), rng=None, name="I420", top_down=False, palette=b"",
              colours=0):
    """Uncompressed AVI with optional interleaved PCM."""
    pictures = [avi_picture(f, name, top_down) for f in frames]
    fsize, is_rgb = len(pictures[0]), name in ("pal8", "bgr", "bgrx")
    code, handler = (bytes(4), b"DIB ") if is_rgb else (name.encode(), name.encode())

    def chunk(cc, data):
        return cc + struct.pack("<I", len(data)) + data + (b"\0" if len(data) & 1 else b"")

    def lst(cc, data):
        return chunk(b"LIST", cc + data)

    n = len(frames)
    ach = pcm.shape[1] if pcm is not None else 0
    vstrh = struct.pack("<4s4sIHHIIIIIIIIhhhh", b"vids", handler, 0, 0, 0, 0,
                        fps[1], fps[0], 0, n, fsize, 0xFFFFFFFF, 0, 0, 0, w, h)
    vstrf = struct.pack("<IiiHH4sIiiII", 40, w, -h if top_down else h, 1, AVI_FORMATS[name], code, fsize, 0, 0,
                        colours, 0) + palette
    strl = lst(b"strl", chunk(b"strh", vstrh) + chunk(b"strf", vstrf))
    if pcm is not None:
        ba = fmt[1] // 8 * ach
        sound = encode_samples(pcm, fmt, rng)
        astrh = struct.pack("<4s4sIHHIIIIIIIIhhhh", b"auds", b"\0\0\0\0", 0, 0, 0, 0,
                            ba, rate * ba, 0, len(pcm), rate * ba, 0xFFFFFFFF, ba, 0, 0, 0, 0)
        astrf = wave_format(fmt, ach, rate) + b"\0\0"
        strl += lst(b"strl", chunk(b"strh", astrh) + chunk(b"strf", astrf))
    avih = struct.pack("<IIIIIIIIIIIIII", 1000000 * fps[1] // fps[0], 0, 0, 0x110, n, 0,
                       2 if pcm is not None else 1, fsize, w, h, 0, 0, 0, 0)
    movi, idx, pos, last = b"", b"", 4, 0
    parts = []
    for i, data in enumerate(pictures):
        c = chunk(b"00dc", data)
        idx += struct.pack("<4sIII", b"00dc", 0x10, pos, len(data))
        parts.append(c)
        pos += len(c)
        if pcm is not None:
            end = len(pcm) if i == n - 1 else min(len(pcm), (i + 1) * rate * fps[1] // fps[0])
            a = sound[last * ba:end * ba]
            last = end
            c = chunk(b"01wb", a)
            idx += struct.pack("<4sIII", b"01wb", 0x10, pos, len(a))
            parts.append(c)
            pos += len(c)
    movi = b"".join(parts)
    body = b"AVI " + lst(b"hdrl", chunk(b"avih", avih) + strl) + lst(b"movi", movi) + chunk(b"idx1", idx)
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", len(body)) + body)


def write_exr(path, planes, rng, compression):
    """Scanline HALF EXR. compression: 0 none, 2 ZIPS, 3 ZIP.

    Chunks are always compressed, even when that makes them larger. RAD cannot
    read a chunk that is stored uncompressed in a compressed file: it shows memory
    that was never set, so its output varies between runs. exr_files.py makes such
    files, too.
    """
    h, w = planes[0].shape
    names = ["A", "B", "G", "R"] if len(planes) == 4 else ["B", "G", "R"]
    src = dict(zip(["R", "G", "B", "A"], planes))

    def attr(n, t, d):
        return n + b"\0" + t + b"\0" + struct.pack("<I", len(d)) + d

    chl = b"".join(c.encode() + b"\0" + struct.pack("<iB3xii", 1, 0, 1, 1) for c in names) + b"\0"
    box = struct.pack("<4i", 0, 0, w - 1, h - 1)
    hdr = struct.pack("<II", 20000630, 2)
    hdr += attr(b"channels", b"chlist", chl) + attr(b"compression", b"compression", bytes([compression]))
    hdr += attr(b"dataWindow", b"box2i", box) + attr(b"displayWindow", b"box2i", box)
    hdr += attr(b"lineOrder", b"lineOrder", b"\0") + attr(b"pixelAspectRatio", b"float", struct.pack("<f", 1))
    hdr += attr(b"screenWindowCenter", b"v2f", struct.pack("<2f", 0, 0))
    hdr += attr(b"screenWindowWidth", b"float", struct.pack("<f", 1)) + b"\0"
    step = 16 if compression == 3 else 1
    chunks = []
    for y0 in range(0, h, step):
        raw = b"".join(src[c][y].astype("<f2").tobytes()
                       for y in range(y0, min(h, y0 + step)) for c in names)
        data = raw
        if compression in (2, 3):
            b = np.frombuffer(raw, np.uint8)
            r = np.concatenate([b[0::2], b[1::2]]).astype(np.int32)
            d = r.copy()
            d[1:] = (r[1:] - r[:-1] + 128) & 255
            data = picture_files.zlib_stream(d.astype(np.uint8).tobytes())
        chunks.append(struct.pack("<iI", y0, len(data)) + data)
    pos = len(hdr) + 8 * len(chunks)
    table = b""
    for c in chunks:
        table += struct.pack("<Q", pos)
        pos += len(c)
    with open(path, "wb") as f:
        f.write(hdr + table + b"".join(chunks))


# --------------------------------------------------------------------------
# Cases
# --------------------------------------------------------------------------
FPS = [(15, 1), (30, 1), (24, 1), (25, 1), (60, 1), (10, 1), (12, 1), (50, 1),
       (30000, 1001), (24000, 1001), (60000, 1001)]


def pick_dim(r, top):
    k = r.random()
    if k < 0.35:
        return max(8, min(top, 16 * r.randint(1, top // 16) + r.choice([0, 0, -1, 1, 2, -2])))
    if k < 0.65:
        return 32 * r.randint(1, max(1, top // 32))
    return r.randint(8, top)


def rate_switches(r, w, h, allow_two_pass=True):
    k = r.random()
    out = []
    if k < 0.40:
        out.append("/DataRateByQuality%s" % r.choice(
            ["0.001", "0.01", "0.02", "0.05", "0.1", "0.2", "0.35", "0.5", "0.75", "1.0"]))
    elif k < 0.60:
        out.append("/D%d" % r.choice([300, 1000, 5000, 20000, 60000, 200000, 1000000]))
    elif k < 0.70:
        out.append("/DataRateByPercent%d" % r.choice([1, 5, 10, 25, 50, 100, 200]))
    elif k < 0.78:
        out += ["/D%d" % r.choice([2000, 10000, 50000]), "/KeyRate%d" % r.choice([500, 5000, 20000])]
    if r.random() < 0.25:
        out.append("/KeyFrameEvery%d" % r.choice([1, 2, 3, 5, 10]))
    if r.random() < 0.12:
        out.append("/PeakDataRateMult%s" % r.choice(["1.0", "1.5", "2", "5", "10"]))
    elif r.random() < 0.06:
        out.append("/PeakDataRate%d" % r.choice([2000, 20000, 100000]))
    return out


def b2_switches(r):
    out = []
    if r.random() < 0.35:
        out.append("/Slices%d" % r.choice([2, 3, 4, 8]))
    if r.random() < 0.35:
        out.append(r.choice(["/NoDeblock", "/NoDeblockUpDown", "/NoDeblockLeftRight"]))
    if r.random() < 0.35:
        out.append(r.choice(["/NoVAQ", "/LightVAQ", "/HeavyVAQ"]))
    return out


def alpha_switches(r):
    out = ["/Alpha", "/NoAlphaWarn"]
    if r.random() < 0.25:
        out.append("/AlphaPremulIn")
    if r.random() < 0.25:
        out.append("/AlphaPremulOut")
    if r.random() < 0.25:
        out.append("/NoAlphaWeight")
    return out


CODECS = [["/Bink1"], ["/Bink1", "/Bink1Old"], ["/Bink2"], ["/Bink2"], ["/Bink2", "/Bink2HDR"]]


def linear(planes, peak):
    return [(p.astype(np.float32) / 255.0) ** 2.2 * peak for p in planes]


def picture_case(r, rng, d, top):
    """A series of files in one format and many variants. High qualities show every pixel."""
    w, h, n = pick_dim(r, min(top, 80)), pick_dim(r, min(top, 80)), r.choice([1, 1, 2, 3])
    extension = r.choice(sorted(picture_files.WRITERS))
    variants = []
    for i, planes in enumerate(make_planes(rng, r.choice(CONTENT), w, h, n, 4)):
        variants.append(picture_files.write_random(os.path.join(d, "f%03d" % i), extension,
                                                   np.stack(planes, axis=-1), r)[1])
    sw = r.choice(CODECS) + ["/DataRateByQuality%s" % r.choice(["0.5", "1", "3"])]
    sw += alpha_switches(r) if r.random() < 0.6 else ["/NoAlphaWarn"]
    return os.path.join(d, "f???.%s*0-%d" % (extension, n - 1)), sw, dict(w=w, h=h, n=n, variants=variants)


def list_case(r, rng, d, top):
    """A list file that mixes OpenEXR files, 8-bit pictures and clips, some of another size."""
    w, h = pick_dim(r, min(top, 96)), pick_dim(r, min(top, 96))
    kinds = ["exr", "exr", "exr alpha", "png", "png alpha", "y4m", "other"]
    lines, files = [], []
    for i in range(r.randint(2, 6)):
        kind = r.choice(kinds)
        fw, fh = (w, h) if r.random() < 0.75 else (pick_dim(r, 96), pick_dim(r, 96))
        frames = make_planes(rng, r.choice(CONTENT), fw, fh, r.randint(1, 4) if kind == "y4m" else 1, 4)
        stem, more = os.path.join(d, "f%d" % i), ""
        if kind.startswith("exr"):
            path = stem + ".exr"
            alpha = [frames[0][3].astype(np.float32) / 255.0] if "alpha" in kind else []
            write_exr(path, linear(frames[0][:3], r.choice([0.4, 1.0, 4.0, 60.0])) + alpha, rng, r.choice([0, 0, 3]))
        elif kind.startswith("png"):
            path = stem + ".png"
            write_png(path, frames[0][:4 if "alpha" in kind else 3])
        elif kind == "y4m":
            path = stem + ".y4m"
            write_y4m(path, [f[:3] for f in frames], fw, fh, r.choice(FPS))
            if r.random() < 0.3: more = " /Include(%s)" % r.choice(["1", "2-e", "s-2", "e"])
        else:
            path, kind = picture_files.write_random(stem, r.choice(sorted(picture_files.WRITERS)),
                                                    np.stack(frames[0], axis=-1), r)
        if r.random() < 0.12: more += " /Loop%d" % r.randint(1, 3)
        if r.random() < 0.05: lines.append("# a comment")
        lines.append(winpath(path) + more)
        files.append("%s %dx%d%s" % (kind, fw, fh, more))
    inp = os.path.join(d, "in.lst")
    with open(inp, "w", newline="") as f:
        f.write("".join(line + "\r\n" for line in lines))
    pool = ["/Contrast0.1", "/Gamma1.6", "/Brightness1.4", "/Brightness0.6,1.5", "/Saturation1.7", "/Saturation0.3",
            "/BlackClamp0.3", "/Smooth20", "/Smooth60(2)", "/Denoise0.5,2", "/Denoise0.9", "/TemporalDenoise0.9",
            "/TemporalDenoise0.4", "/Deinterlace1", "/Deinterlace10", "/FlipH", "/FlipV(2-3)", "/RotateLeft",
            "/RotateRight", "/RotateLeft(2)", "/Scale-1,-1", "/Scale%d,%d" % (pick_dim(r, 96), pick_dim(r, 96)),
            "/PointScale%d,%d" % (pick_dim(r, 96), pick_dim(r, 96)), "/Pad%d,%d" % (w + 8, h + 8),
            "/Pad%d,%d" % (max(8, w - 8), max(8, h - 9)), "/Crop4,2,%d,%d" % (max(8, w - 9), max(8, h - 7)),
            "/Crop-4,-6,%d,%d" % (w + 12, h + 16)]
    sw = r.choice(CODECS + [["/Bink2", "/V270+4096"]]) + r.sample(pool, r.choice([0, 1, 1, 1, 2, 2, 3]))
    sw += alpha_switches(r) if r.random() < 0.5 else ["/NoAlphaWarn"]
    sw += rate_switches(r, w, h)
    if r.random() < 0.2: sw.append("/Nits%d" % r.choice([50, 400, 1000, 4000]))
    if r.random() < 0.15: sw.append("/ForceRec709Input")
    if r.random() < 0.1: sw.append("/AdjustFrameRate23")
    if r.random() < 0.1: sw.append("/KeyFrames(2;4)")
    if r.random() < 0.1: sw.append("/Include(2-e)")
    return inp, sw, dict(w=w, h=h, files=files)


def scale_case(r, rng, d):
    """/Scale of noise. /Bink1Old encodes the bytes of float pixels, which shows the
    order and the rounding of the resampler."""
    def side(n):
        k = r.random()
        for limit, factor in ((0.25, 2), (0.4, 3), (0.5, 4)):
            if k < limit and n % factor == 0: return n // factor
        return n * r.randint(2, 4) if k < 0.6 else r.randint(max(1, n // 6), n * 2)

    if r.random() < 0.1:  # more than 32:1
        w, h = r.randint(4, 40), r.randint(1200, 2600)
        new_w, new_h = r.randint(4, 60), r.randint(8, h // 28)
        if r.random() < 0.3: w, h, new_w, new_h = h, w, new_h, new_w
    else:
        w, h = (r.choice([r.randint(4, 130), 2 * r.randint(8, 60), 12 * r.randint(2, 10)]) for _ in "wh")
        new_w, new_h = side(w), side(h)
    is_float = r.random() < 0.7
    inp = os.path.join(d, "in.exr" if is_float else "in.png")
    if is_float: write_exr(inp, [rng.random((h, w)).astype(np.float32) * 2 for _ in range(4)], rng, 0)
    else: write_png(inp, list(rng.integers(0, 256, (4, h, w)).astype(np.uint8)))
    sw = ["/Bink1", "/Bink1Old"] if is_float or r.random() < 0.3 else r.choice([["/Bink1"], ["/Bink2"]])
    sw = sw + ["/DataRateByQuality1", "/Scale%d,%d" % (new_w, new_h)] + r.choice([["/NoAlphaWarn"], ["/Alpha", "/NoAlphaWarn"]])
    return inp, sw, dict(w=w, h=h, new=(new_w, new_h))


def avi_case(r, rng, d, top):
    """AVI files in every uncompressed format that Media Foundation gives RAD."""
    w, h = pick_dim(r, min(top, 100)), pick_dim(r, min(top, 100))
    if top > 576:  # GStreamer has other colours above 576 lines
        h = r.randint(570, top)
    name = r.choice(["IYUV", "YV12", "YUY2", "UYVY", "pal8", "pal8", "bgr", "bgr", "bgrx", "bgrx"])
    n, fps = r.choice([1, 2, 3, 5, 9]), r.choice([(25, 1), (25, 1), (24, 1), (30, 1), (30000, 1001)])
    top_down = name.startswith("bgr") and r.random() < 0.4
    colours = r.choice([256, 256, 0, 200]) if name == "pal8" else 0
    # Media Foundation gives RAD undefined colours unless the palette has all 256.
    palette = rng.integers(0, 256, (256 if name == "pal8" else 0, 4), dtype=np.uint8)
    frames = make_planes(rng, r.choice(CONTENT), w, h, n, 4)
    alpha = r.choice(["opaque", "zero", "varying"])
    if alpha != "varying":
        for f in frames: f[3][:] = 0 if alpha == "zero" else 255
    pcm, rate = None, 0
    if r.random() < 0.3:
        rate = r.choice([8000, 22050, 44100])
        pcm = make_pcm(rng, rate, r.randint(1, 2), int(rate * n * fps[1] / fps[0] * r.uniform(0.5, 1.5)))
    inp = os.path.join(d, "in.avi")
    write_avi(inp, frames, w, h, fps, pcm, rate, name=name, top_down=top_down, palette=palette.tobytes(), colours=colours)
    sw = r.choice(CODECS) + ["/DataRateByQuality%s" % r.choice(["0.5", "1", "3"])]
    sw += alpha_switches(r) if r.random() < 0.6 else ["/NoAlphaWarn"]
    return inp, sw, dict(w=w, h=h, n=n, fps="%d/%d" % fps, format=name, top_down=top_down, colours=colours, alpha=alpha,
                         sound=pcm is not None)


def odd_avi_video(r, rng, w, h, n, fps, notes):
    """A video stream in one of the spellings that GStreamer knows, sometimes with short and empty pictures."""
    name, top_down = r.choice(["I420", "YV12", "YUY2", "UYVY", "pal8", "pal8", "bgr", "bgr", "bgrx"]), r.random() < 0.3
    is_rgb = name not in avi_files.CODES
    pictures = [avi_picture(f, name, top_down and is_rgb) for f in make_planes(rng, r.choice(CONTENT), w, h, n, 4)]
    code, handler = r.choice(avi_files.CODES["rgb" if is_rgb else name]), r.choice([bytes(4), b"DIB ", b"abcd"])
    if not is_rgb and r.random() < 0.3: code, handler = bytes(4), code
    elif is_rgb and code == bytes(4) and handler == b"abcd": handler = b"RGB "
    bits = AVI_FORMATS[name] if is_rgb or r.random() < 0.7 else r.choice([0, 8, 24])
    colours, palette = 0, b""
    if name == "pal8":
        colours, palette = r.choice([256, 0, 200]), r.randbytes(1024)
        if r.random() < 0.1: bits = 0
        if top_down or r.random() < 0.1:  # Then only the end of each picture counts.
            notes.append("palettes")
            pictures = [p + r.randbytes(1024) for p in pictures]
    if r.random() < 0.3:
        kind, first = r.choice(["short", "short", "empty", "long"]), 1 if name == "pal8" else 2
        notes.append(kind)
        for i in r.sample(range(n), r.randint(1, max(1, n // 2))):
            if kind == "empty": pictures[i] = b""
            elif kind == "long": pictures[i] += r.randbytes(r.choice([1, 30, 1024]))
            elif i >= first: pictures[i] = pictures[i][:r.randrange(1, len(pictures[i]))]
    more = r.choice([1, 1, 1, 2, 1000])
    header = avi_files.stream_header(b"vids", handler, fps[1] * more, fps[0] * more, r.choice([0, 0, 1, 99]), r.choice([0, n, 7]))
    header += avi_files.video_format(w, -h if top_down else h, bits, code, colours, palette)
    notes.append("%s %r %r %d" % (name, code, handler, -h if top_down else h))
    return avi_files.Stream(header, pictures, b"dc", fps[1] / fps[0])


def odd_avi_sound(r, rng, seconds, notes):
    """A sound stream whose format chunk may be unusual. Those with which RAD hangs are left out."""
    channels, rate = r.choice([1, 1, 2, 2, 3, 4, 5, 6, 7, 8]), r.choice([8000, 8000, 11025, 22050, 44100])
    tag, bits = r.choice(FORMATS + [(6, 8), (7, 8)])
    count = max(1, int(rate * seconds))
    data = r.randbytes(count * channels) if tag in (6, 7) else \
        encode_samples(make_pcm(rng, rate, channels, count), (tag, bits), rng)
    block = channels * bits // 8
    byte_rate, stated_bits, mask = rate * block, bits, None
    if r.random() < 0.15: byte_rate = r.choice([byte_rate * 2, byte_rate * 2 // 3, byte_rate + 1])
    if r.random() < 0.15: stated_bits = r.choice([bits - 4, 0, 16])
    if r.random() < 0.35:
        places = r.choice([channels, channels, channels, r.randint(0, 18)])
        mask = r.choice([0, (1 << channels) - 1, sum(1 << i for i in r.sample(range(18), places))])
    scale, units, sample_size = r.choice([(block, rate * block, block), (1, rate, 0), (0, rate, 0), (2, rate, 0)])
    if (scale, sample_size) == (2, 0) and block <= 4: scale = r.choice([2, 800, 1152])
    if r.random() < 0.04: tag = 5
    header = avi_files.stream_header(b"auds", bytes(4), scale, units, sample_size, r.choice([0, count]))
    header += avi_files.sound_format(tag, channels, rate, stated_bits, byte_rate, block, mask)
    step = r.choice([len(data), max(1, rate // 10) * block, max(1, rate // 25) * block, r.randint(100, 20000)])
    step = max(step, len(data) // 40 + 1)
    chunks = [data[i:i + step] for i in range(0, len(data), step)]
    if r.random() < 0.1: chunks.insert(r.randint(0, len(chunks)), b"")
    notes.append("sound %d %d/%d of %d Hz, %s, %d/%d/%d" % (tag, stated_bits, channels, rate, "-" if mask is None else hex(mask),
                                                           scale, units, sample_size))
    return avi_files.Stream(header, chunks, b"wb", step / (rate * block))


def odd_avi_case(r, rng, d, top):
    """AVI files with several streams, unusual formats, and all kinds of structures and indexes."""
    def side(): return r.choice([r.randint(3, 20), r.randint(8, min(top, 70)), 16])
    w, h, n = side(), side(), r.randint(1, 10)
    fps = r.choice([(25, 1), (30, 1), (24, 1), (15, 1), (30000, 1001), (10, 1), (4, 1), (1, 1)])
    if fps[0] < 10: n = min(n, 3)
    notes, seconds, streams = [], n * fps[1] / fps[0], []
    if r.random() < 0.92: streams.append(odd_avi_video(r, rng, w, h, n, fps, notes))
    if r.random() < 0.6 or not streams: streams.append(odd_avi_sound(r, rng, seconds * r.uniform(0.3, 1.8), notes))
    for _ in range(r.choice([0, 0, 0, 1, 2])):
        kind = r.choice(["video", "sound", "damaged", "unknown", "text"])
        notes.append("and " + kind)
        if kind == "video":
            streams.append(odd_avi_video(r, rng, side(), side(), r.randint(1, 5), r.choice([(25, 1), (12, 1)]), notes))
        elif kind == "sound": streams.append(odd_avi_sound(r, rng, seconds * r.uniform(0.3, 1.8), notes))
        elif kind == "text":  # RAD refuses the file if there is data.
            streams.append(avi_files.Stream(avi_files.stream_header(b"txts", bytes(4), 1, 25) + avi_files.chunk(b"strf", bytes(4))))
        else:
            header = avi_files.stream_header(b"vids", b"abcd", 1, 25)
            if kind == "unknown": header += avi_files.video_format(8, 8, 24, b"abcd")
            elif r.random() < 0.5: header += avi_files.chunk(b"strf", bytes(39))
            streams.append(avi_files.Stream(header, [r.randbytes(50) for _ in range(r.randint(0, 30))], b"dc", 0.04))
    r.shuffle(streams)
    frame_time = r.choice([1000000 * fps[1] // fps[0], 0, 40000, 40000, r.randint(1, 1000000)])
    data = avi_files.assemble(r, streams, frame_time, notes)
    if r.random() < 0.08:
        notes.append("cut")
        data = data[:r.randrange(len(data) // 2, len(data))]
    inp = os.path.join(d, "in.avi")
    with open(inp, "wb") as f:
        f.write(data)
    sw = r.choice(CODECS) + ["/DataRateByQuality%s" % r.choice(["0.5", "1", "3"])] if r.random() < 0.8 else ["/Bink2"]
    sw += alpha_switches(r) if r.random() < 0.4 else ["/NoAlphaWarn"]
    return inp, sw, dict(w=w, h=h, n=n, fps="%d/%d" % fps, notes=notes)


def make_bink(source, seed, d, top, max_frames, encoder, stem="in"):
    """Our encoder makes a Bink file from a case of another profile."""
    # Pictures of 128 rows and more have several slices, which RAD's threads share.
    top = min(top, 100 if top <= 160 else 400 if top <= 1100 else top)
    for attempt in range(100):  # some cases are meant to be refused
        made = os.path.join(d, "source%d" % attempt)
        os.makedirs(made)
        inp, sw, info = build_case(source, seed + 1000000 * attempt, made, top, min(max_frames, 12))
        name = os.path.join(d, stem + (".bik" if "/Bink1" in sw else ".bk2"))
        if subprocess.run([encoder, inp, name] + map_switches(sw), stdin=subprocess.DEVNULL,
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
            break
    return name, dict(source=source, source_switches=sw,
                      **{k: info[k] for k in ("w", "h", "n", "fps", "rate", "ch") if k in info})


def mix_case(r, seed, rng, d, top, max_frames, encoder):
    """RAD's BinkMix: sound of any kind goes into a Bink file that may already have some."""
    source = r.choice(["b1", "b2", "b1alpha", "b2alpha", "b2hdrpng", "b1audio", "b2audio", "b1sound", "b2sound", "b1wav"])
    inp, info = make_bink(source, seed, d, top, max_frames, encoder)
    made = os.path.join(d, "sound")
    os.makedirs(made)
    kind = r.choice(["wav", "wav", "wav", "avi", "bink", "bink", "list", "raw", "none"])
    sw, sound = [], "-"
    if kind in ("wav", "avi"):
        sound, _, of_sound = build_case("b1wav" if kind == "wav" else "b1sound", seed + 500000, made, 32, 12)
        info.update({"mixed_" + k: of_sound[k] for k in ("rate", "ch", "fmt", "samples")})
    elif kind == "bink":
        sound, of_sound = make_bink(r.choice(["b1sound", "b2sound", "b2audio"]), seed + 500000, made, 32, 12, encoder)
        info["mixed"] = of_sound
    elif kind == "list":
        lines = []
        for i in range(r.randint(2, 4)):
            rate, ch, fmt = r.choice([8000, 22050, 44100]), r.choice([1, 2, 2]), r.choice([(1, 8), (1, 16), (3, 32)])
            path = os.path.join(made, "f%d.wav" % i)
            write_wav(path, encode_samples(make_pcm(rng, rate, ch, r.randint(1, rate)), fmt, rng), fmt, ch, rate)
            lines.append(winpath(path) + "\r\n")
        sound = os.path.join(made, "in.lst")
        with open(sound, "w", newline="") as f:
            f.write("".join(lines))
    elif kind == "raw":
        sound = os.path.join(made, "in.raw")
        with open(sound, "wb") as f:
            f.write(make_pcm(rng, 22050, 1, r.randint(1, 60000)).astype(np.int16).tobytes() + b"\1" * r.randint(0, 3))
        sw += ["/InputForceType%d" % r.randint(1, 5), "/InputForceRate%d" % r.choice([8000, 22050, 44100])]
        if r.random() < 0.4: sw.append("/InputSkip%d" % r.choice([1, 2, 13, 1000]))
    sw += mix_switches(r, info)
    if info.get("mixed_samples") == 0 and "/Loop" in sw: sw.remove("/Loop")  # RAD would never finish
    info.update(kind=kind, mix=os.path.relpath(sound, d) if kind != "none" else "-")
    return inp, sw, info


def short_mix_case(r, seed, d, top, max_frames, encoder):
    """BinkMix with sound that ends early: a list or a damaged Bink file."""
    inp, info = make_bink(r.choice(["b1", "b2", "b1sound", "b2sound"]), seed, d, top, max_frames, encoder)
    made = os.path.join(d, "sound")
    os.makedirs(made)
    make = r.choice([short_list_case, short_list_case, cut_bink_case, odd_bink_case])
    sound, _, of_sound = make(r, seed + 500000, made, 32, 12, encoder)
    info.update(mixed=of_sound, mix=os.path.relpath(sound, d))
    return inp, mix_switches(r, info), info


def damaged_mix_case(r, seed, rng, d, top, max_frames, encoder):
    """BinkMix with a Bink file that ends early or whose tables are wrong. RAD checks none of them."""
    inp, info = make_bink(r.choice(["b1", "b2", "b1sound", "b2sound", "b1audio", "b2hdrpng"]), seed, d, top, max_frames, encoder)
    with open(inp, "rb") as f:
        b = bytearray(f.read())
    if r.random() < 0.3:
        add_zeros(r, b, r.choice([3000, 80000, 300000]))
    table, tracks = track_table(b)
    frames, most = struct.unpack_from("<2I", b, 8)
    offsets = table + 8 * tracks
    first = struct.unpack_from("<I", b, offsets)[0] & ~1
    damage = []
    for _ in range(r.choice([0, 1, 1, 1, 2, 3])):
        kind = r.choice(["most", "frames", "table", "rate", "types", "ids", "offset", "chunk", "size", "tracks", "flags"])
        if kind == "most":
            value = max(0, most + r.choice([-r.randint(1, 2000), r.randint(1, 5000), 1 << 20, -most]))
            struct.pack_into("<I", b, 12, value)
        elif kind == "frames":
            value = max(0, frames + r.choice([-2, -1, 1, 2, -frames]))
            struct.pack_into("<I", b, 8, value)
        elif kind == "table":
            value = max(0, frames + r.choice([-1, 1, 2, 40]))
            struct.pack_into("<I", b, 16, value)
        elif kind == "rate":
            value = r.choice([(24, 0), (0, 1), (0, 0), (1, 1), (24, 65536), (0x7FFFFFFF, 1)])
            struct.pack_into("<2I", b, 28, *value)
        elif kind in ("types", "ids") and tracks:
            value = (r.randrange(tracks), r.choice([0, 0, 1, 2, 77]))
            struct.pack_into("<I", b, table + 4 * value[0] + (4 * tracks if kind == "ids" else 0), value[1])
        elif kind == "offset":
            value = (r.randint(0, frames), r.choice([-4, 4, 1, 400, -400, 5000, r.randint(-3000, 3000)]))
            at = offsets + 4 * value[0]
            struct.pack_into("<I", b, at, struct.unpack_from("<I", b, at)[0] + value[1] & 0xFFFFFFFF)
        elif kind == "chunk" and first + 4 <= len(b):  # the size of the first sound, or the start of a picture
            at = r.choice([first, (struct.unpack_from("<I", b, offsets + 4 * r.randrange(max(frames, 1)))[0] & ~1)])
            value = (at, r.choice([0, 1, 4, 100, 3000, 0xFFFFFFFC, 0xFFFFFFFF, r.randint(0, 20000)]))
            if at + 4 <= len(b): struct.pack_into("<I", b, at, value[1])
        elif kind == "size":
            value = r.choice([0, len(b), r.randrange(1 << 32)])
            struct.pack_into("<I", b, 4, value)
        elif kind == "tracks":
            value = max(0, tracks + r.choice([-1, 1, 2, 30]))
            struct.pack_into("<I", b, 40, value)
        elif kind == "flags":
            value = 1 << r.randrange(32)
            struct.pack_into("<I", b, 36, struct.unpack_from("<I", b, 36)[0] ^ value)
        else:
            continue
        damage.append((kind, value))
    if not damage or r.random() < 0.4:
        cut = r.choice([r.randint(44, len(b)), r.randint(min(first, len(b)), len(b)), r.randint(44, max(44, min(first, len(b))))])
        damage.append(("cut", cut))
        del b[cut:]
    with open(inp, "wb") as f:
        f.write(b)
    sw, sound = [], "-"
    if r.random() < 0.7:
        rate, ch = r.choice([8000, 22050, 44100]), r.choice([1, 2])
        os.makedirs(os.path.join(d, "sound"))
        sound = os.path.join("sound", "in.wav")
        write_wav(os.path.join(d, sound), make_pcm(rng, rate, ch, r.randint(1, rate)).tobytes(), (1, 16), ch, rate)
        sw = mix_switches(r, info)
    elif r.random() < 0.6:
        sw = ["/TrackID%d" % r.choice([0, 1, 2, 5])]
    info.update(damage=damage, mix=sound)
    return inp, sw, info


DAMAGED_SOURCES = ["b1wav", "b2wav", "avi", "avi", "b1sound", "smacker", "mov", "y4m", "picture", "alphaseq",
                   "b2hdrpng", "b2hdrexr", "b2sdrexr", "mix", "mix"]


def damage_bytes(r, b):
    """Changes a few bytes of a file of any kind, mostly near its start. Returns what was done."""
    done = []
    for _ in range(r.choice([1, 1, 1, 2, 4])):
        at = r.randrange(min(len(b), r.choice([48, 64, 256, 1024, 1 << 30])))
        kind = r.choice(["byte", "bit", "word", "word", "out", "in", "copy", "cut"])
        if kind == "byte": b[at] = r.randrange(256)
        elif kind == "bit": b[at] ^= 1 << r.randrange(8)
        elif kind == "word":
            at &= ~3
            b[at:at + 4] = r.choice([b"\xff\xff\xff\xff", bytes(4), b"\xff\xff\xff\x7f", b"\0\0\0\x80", b"\1\0\0\0", b"\0\0\1\0"])
        elif kind == "out": del b[at:at + r.choice([1, 2, 4, 50, 1000])]
        elif kind == "in": b[at:at] = bytes(r.randrange(256) for _ in range(r.choice([1, 2, 4, 30])))
        elif kind == "copy":
            size, source = r.choice([4, 16, 100]), r.randrange(len(b))
            b[at:at + size] = b[source:source + size]
        elif len(b) > 60: del b[at:]
        done.append("%s %d" % (kind, at))
        if not b: break
    return done


def damaged_case(r, seed, d, top, max_frames, encoder):
    """A case of another profile with random damage to one of its files."""
    source = r.choice(DAMAGED_SOURCES)
    inp, sw, info = build_case(source, seed, d, min(top, 64), min(max_frames, 6), encoder)
    sound = mixed_sound(inp, info)
    files = [p for p in (inp, sound) if p and os.path.isfile(p) and not p.endswith(".lst")]
    if not files or r.random() < 0.1:  # one of a sequence or list
        files = [os.path.join(p, f) for p, _, names in sorted(os.walk(d)) for f in sorted(names)
                 if not f.endswith(".lst") and "source" not in os.path.relpath(p, d)]
    name = r.choice(files)
    with open(name, "rb") as f:
        b = bytearray(f.read())
    done = damage_bytes(r, b) if b else []
    with open(name, "wb") as f:
        f.write(b)
    if "/Loop" in sw: sw.remove("/Loop")  # RAD would never finish without sound
    info.update(source=source, damage=done, damaged=os.path.relpath(name, d))
    return inp, sw, info


def exr_case(r, rng, d, top):
    """OpenEXR files of all kinds, one of them often damaged."""
    w, h, n = pick_dim(r, min(top, 96)), pick_dim(r, min(top, 96)), r.choice([1, 1, 2, 3, 5])
    peak, variants = r.choice([0.5, 1.0, 4.0, 60.0]), []
    specials = r.random() < 0.25
    for i, planes in enumerate(make_planes(rng, r.choice(CONTENT), w, h, n, 4)):
        path = os.path.join(d, "f%03d.exr" % i)
        planes = linear(planes[:3], peak) + [planes[3].astype(np.float32) / 255.0]
        if specials:
            for p in planes: put_specials(r, p)
        variants.append(exr_files.write_random(path, planes, r))
    info = dict(w=w, h=h, n=n, variants=variants, specials=specials)
    if r.random() < 0.4:
        path = os.path.join(d, "f%03d.exr" % r.randrange(n))
        with open(path, "rb") as f:
            b = bytearray(f.read())
        info.update(damage=damage_bytes(r, b), damaged=os.path.basename(path))
        with open(path, "wb") as f:
            f.write(b)
    sw = r.choice([["/Bink1"], ["/Bink2"], ["/Bink2"], ["/Bink2", "/Bink2HDR"], ["/Bink2", "/Bink2HDR"]])
    sw = sw + (alpha_switches(r) if r.random() < 0.6 else ["/NoAlphaWarn"])
    sw += ["/DataRateByQuality%s" % r.choice(["0.5", "1", "3"])] if r.random() < 0.6 else rate_switches(r, w, h)
    if r.random() < 0.2: sw.append("/ForceRec709Input")
    if r.random() < (0.7 if specials else 0.2):
        sw += r.sample(["/Gamma0.7", "/FlipV", "/FlipH", "/Brightness1.5", "/Scale40,30", "/Scale100,90", "/PointScale50,20",
                        "/Denoise", "/Denoise0.1,3", "/TemporalDenoise", "/Smooth20", "/Deinterlace1", "/Deinterlace9",
                        "/Saturation1.7", "/Contrast0.1", "/BlackClamp0.1", "/RotateLeft", "/Pad110,100", "/Crop1,2,8,8"],
                       r.choice([1, 1, 2]))
    return os.path.join(d, "f???.exr*0-%d" % (n - 1)), sw, info


def put_specials(r, plane):
    """Values that few files have: not numbers, infinite, negative, huge and tiny ones."""
    h, w = plane.shape
    for _ in range(r.randint(0, 4)):
        value = r.choice([np.nan, -np.nan, np.inf, -np.inf, -0.0, -1.5, -1e-6, 65504, 1e9, -70000, 1e38, 6e-8, 1e-40, 1.0])
        y, x = r.randrange(h), r.randrange(w)
        plane[y:y + r.choice([1, 1, 3, h]), x:x + r.choice([1, 1, 3, w])] = value


def mix_switches(r, info):
    sw = []
    if r.random() < 0.4: sw.append("/SoundCompress%d" % r.choice([0, 1, 3, 6, 15, 40, 99, 100, 104, 115, 199, -1]))
    if r.random() < 0.5: sw.append("/TrackID%d" % r.choice([0, 1, 1, 2, 5]))
    if r.random() < 0.3: sw.append("/InputTrack%d" % r.randint(0, 3))
    if r.random() < 0.25:
        sw.append("/OutputSndRate%d" % r.choice([8000, 11025, 22050, 44100, 48000, r.randint(3000, 96000)]))
    if r.random() < 0.35: sw.append("/StartFrame%d" % r.choice([0, 1, 2, 3, info["n"], 1000, -1, -10, -333, -100000]))
    if r.random() < 0.35: sw.append("/Loop")
    if r.random() < 0.2: sw.append(r.choice(["/ForceFrameRate24", "/ForceFrameRate30000;1001", "/ForceFrameRate7.5"]))
    if r.random() < 0.15: sw.append("/AudioStartOffset%s" % r.choice(["-50", "50", "7.3", "-120.5", "5000"]))
    if r.random() < 0.25:
        sw.append(r.choice(["/NormalizePeak", "/NormalizePeak3", "/NormalizeLoudness", "/NormalizeLoudness23"]))
    return sw


def bink_case(r, seed, d, top, max_frames, encoder, is_hdr=False):
    """Bink files as input. Our encoder makes them from the cases of another profile."""
    source = r.choice(["b2hdrpng", "b2hdrexr", "b2hdrexr"] if is_hdr else
                      ["b1", "b2", "b1alpha", "b2alpha", "b1audio", "b2audio", "b1sound", "b2sound", "b1wav"])
    name, info = make_bink(source, seed, d, top, max_frames, encoder)
    sw = r.choice(CODECS) + ["/DataRateByQuality%s" % r.choice(["0.2", "0.5", "1"])]
    sw += alpha_switches(r) if r.random() < 0.5 else ["/NoAlphaWarn"]
    if "rate" in info:
        if r.random() < 0.4:
            sw.append("/InputTrack%d" % r.randint(0, 3))
        if r.random() < 0.3:
            sw.append("/OutputSndRate%d" % r.choice([8000, 11025, 22050, 44100, 48000, r.randint(3000, 96000)]))
        if r.random() < 0.3:
            sw.append("/SoundCompress%d" % r.randint(0, 9))
    if info["n"] > 1 and r.random() < 0.25:
        a, b = sorted((r.randint(1, info["n"]), r.randint(1, info["n"])))
        sw.append(r.choice(["/Include(%d-%d)" % (a, b), "/Include(%d)" % a, "/Include(%d;1)" % b]))
    if r.random() < 0.1:
        sw.append(r.choice(["/ForceFrameRate24", "/AdjustFrameRate10", "/AdjustFrameRate60"]))
    if is_hdr:
        if r.random() < 0.4:  # the peak is only measured without a fixed quality
            sw = [s for s in sw if not s.startswith("/DataRate")] + rate_switches(r, info["w"], info["h"])
        if r.random() < 0.3:
            sw.append("/Nits%d" % r.choice([50, 80, 100, 400, 1000, 4321, 10000]))
        if r.random() < 0.15:
            sw.append("/ForceRec709Input")
    return name, sw, info


def frame_list(r, n, fps):
    """RAD's lists of frames: numbers from 1, s and e from the start and the end, t and te in seconds."""
    def end():
        k = r.random()
        if k < 0.6: return str(r.randint(1, n + 2))
        if k < 0.7: return "s%d" % r.randint(0, n)
        if k < 0.85: return "e" + r.choice(["", str(r.randint(0, n))])
        return r.choice(["t", "te"]) + "%.3f" % (r.randint(0, n + 1) * fps[1] / fps[0])
    return "(%s)" % r.choice([";", ",", " "]).join(
        r.choice([end(), end() + "-" + end()]) for _ in range(r.choice([1, 1, 1, 2, 3])))


def switches_case(r, seed, d, top, max_frames, encoder):
    """All switches in any combination and order, some of them twice, with odd values and frame lists."""
    w, h, n, fps = pick_dim(r, min(top, 100)), pick_dim(r, min(top, 100)), r.randint(1, 16), r.choice(FPS)
    rng, info, kind = np.random.default_rng([seed, 77]), {}, r.choice(["avi", "avi", "avi", "png", "png", "y4m", "bink"])
    if kind == "bink":
        inp, info = make_bink(r.choice(["b1sound", "b2sound", "b1alpha", "b2alpha", "b2hdrpng"]), seed, d, top, max_frames, encoder)
        w, h, n, fps = info["w"], info["h"], info["n"], tuple(map(int, info["fps"].split("/")))
    elif kind == "avi":
        w, h, rate, ch = 2 * (max(8, w) // 2), 2 * (max(8, h) // 2), r.choice([8000, 11025, 22050, 44100, 48000]), r.choice([1, 2, 2, 6])
        pcm = make_pcm(rng, rate, ch, max(1, int(rate * n * fps[1] / fps[0] * r.choice([1, 1, 0.3, 1.7]))))
        inp = os.path.join(d, "in.avi")
        write_avi(inp, make_planes(rng, r.choice(CONTENT), w, h, n), w, h, fps, pcm, rate)
        info.update(rate=rate, ch=ch, samples=len(pcm))
    elif kind == "png":
        fps, inp = (15, 1), write_png_seq(d, make_planes(rng, r.choice(CONTENT), w, h, n, 4), True)
    else:
        inp = os.path.join(d, "in.y4m")
        write_y4m(inp, make_planes(rng, r.choice(CONTENT), w, h, n), w, h, fps)
    info.update(w=w, h=h, n=n, fps="%d/%d" % fps, kind=kind)

    def size():
        return "%d,%d" % (pick_dim(r, 100), pick_dim(r, 100))

    def value(*choices):
        return lambda: r.choice(choices)

    filters = [("Denoise", value("", "0.1", "0.3,2", "1,8", "0")), ("TemporalDenoise", value("", "0.1", "0.7", "1", "0")),
               ("Smooth", value("10", "20", "75.5", "100", "150", "-10", "0")), ("Deinterlace", value("0", "1", "2", "3", "8", "9", "10")),
               ("Saturation", value("0", "0.5", "1", "1.7", "3")), ("Contrast", value("0", "0.1", "0.5", "0.9", "-0.2")),
               ("BlackClamp", value("0", "0.1", "0.5", "1", "2", "-0.1")), ("Brightness", value("1", "1.5", "0,1", "1,0", "0.5,2", "3")),
               ("Gamma", value("0.7", "1", "1.8", "0", "-1", "5")), ("FlipH", value("")), ("FlipV", value("")),
               ("RotateLeft", value("")), ("RotateRight", value("")), ("Scale", size), ("PointScale", size), ("Pad", size),
               ("Crop", lambda: "%d,%d,%d,%d" % (r.randint(-3, 9), r.randint(-3, 9), r.randint(0, w + 4), r.randint(0, h + 4))),
               ("X", value("0", "3")), ("Y", value("0", "4")), ("W", value("16", "31")), ("H", value("16", "30"))]
    others = [("NoVAQ", None), ("LightVAQ", None), ("HeavyVAQ", None), ("NoDeblock", None), ("NoDeblockUpDown", None),
              ("NoDeblockLeftRight", None), ("Slices", value("1", "2", "3", "4", "8")), ("BinkAudio1Deprecated", None),
              ("BinkAudio11Deprecated", None), ("BinkAudio2", None), ("NoSound", None), ("Alpha", None),
              ("AlphaPremulIn", None), ("AlphaPremulOut", None), ("NoAlphaWeight", None), ("PointSample", None),
              ("ForceRec709Input", None), ("Nits", value("80", "100", "1000", "0", "-5")),
              ("DataRateAutomatic", None), ("DataRateByQuality", value("0.02", "0.3", "1", "1.5", "4", "0", "-1")),
              ("DataRateByPercent", value("10", "60", "100", "150")), ("DataRate", value("0", "3000", "50000", "10000000")),
              ("D", value("0", "2000", "40000")), ("PeakDataRate", value("3000", "100000")),
              ("PeakDataRateMult", value("1", "2", "10")), ("M", value("1", "2.5")), ("KeyRate", value("0", "3000", "100000")),
              ("KeyFrameEvery", value("0", "1", "2", "4", "7", "-1")), ("K", value("2", "5")),
              ("ForceFrameRate", value("24", "12.5", "30000;1001", "60")), ("F", value("20")), ("A", value("20")),
              ("AdjustFrameRate", value("10", "24", "50", "7.5")), ("CPUs", value("1", "2", "5", "16")),
              ("Text", value("-1", ".Hello,_world", "1" * 40)), ("SoundCompress", value("0", "4", "9", "50", "99", "-1")),
              ("L", value("3")), ("OutputSndRate", value("8000", "22050", "48000", "44101")), ("InputTrack", value("0", "1", "2", "3")),
              ("TrackID", value("0", "1", "9")), ("T", value("3")), ("AudioStartOffset", value("-50", "0", "40.5", "3000")),
              ("NormalizePeak", value("", "0", "3", "-3")), ("NormalizeLoudness", value("", "9", "23")),
              ("Loop", None), ("StartFrame", value("0", "3", "-100"))]
    # RAD refuses a second one of the other switches.
    with_lists = [f[0] for f in filters if len(f[0]) > 1] + ["DataRate", "D", "DataRateByPercent", "PeakDataRate", "PeakDataRateMult", "M"]
    names = {"K": "KeyFrameEvery", "F": "ForceFrameRate", "A": "AdjustFrameRate", "L": "SoundCompress", "T": "TrackID"}
    sw, seen = r.choice(CODECS) + ["/NoAlphaWarn"], set()
    for name, make in r.sample(filters, r.choice([0, 0, 1, 2, 3])) + r.sample(others, r.choice([1, 2, 3, 4, 6])):
        if name in ("Loop", "StartFrame") and r.random() < 0.9: continue  # only for BinkMix
        if names.get(name, name) in seen and r.random() < 0.9: continue
        seen.add(names.get(name, name))
        for _ in range(r.choice([1, 1, 1, 2]) if name in with_lists else 1):
            has_list = name in with_lists and r.random() < 0.35
            sw.append("/" + name + (make() if make else "") + (frame_list(r, n, fps) if has_list else ""))
    if r.random() < 0.25: sw.append("/Include" + frame_list(r, n, fps))
    if r.random() < 0.2: sw.append("/KeyFrames" + frame_list(r, n, fps))
    r.shuffle(sw)
    return inp, sw, info


def track_table(b):
    """Where a Bink file has the types of its tracks, which the IDs and the frame table follow, and their number."""
    flags, tracks = struct.unpack_from("<2I", b, 36)
    has_long_header = b[:3] == b"KB2" or b[:4] == b"BIKk"
    extra = 4 + 4 * (flags >> 24) + (12 if flags & HDR_FLAG else 24 if flags & 0x10000 else 0) if has_long_header else 0
    return 44 + extra + 4 * tracks, tracks


def add_zeros(r, b, most):
    """Puts up to `most` zeros behind each frame of a Bink file, which change nothing but the sizes. Returns the offsets."""
    table, tracks = track_table(b)
    frames = struct.unpack_from("<I", b, 8)[0]
    offsets = struct.unpack_from("<%dI" % (frames + 1), b, table + 8 * tracks)
    moved, data = [], bytearray()
    for i in range(frames):
        moved.append(offsets[0] // 4 * 4 + len(data) + (offsets[i] & 1))
        data += b[offsets[i] & ~3:offsets[i + 1] & ~3] + bytes(4 * r.randint(0, most // 4))
    b[offsets[0] & ~3:] = data
    moved.append(len(b))
    struct.pack_into("<%dI" % (frames + 1), b, table + 8 * tracks, *moved)
    struct.pack_into("<I", b, 12, max((y & ~3) - (x & ~3) for x, y in zip(moved, moved[1:])))
    return moved


def cut_bink_case(r, seed, d, top, max_frames, encoder):
    """Bink files of up to a few megabytes that end early, or have another size in the header. RAD's reader
    works with blocks of 128 KB and a buffer that depends on the sizes of the frames and the frame rate."""
    name, info = make_bink(r.choice(["b1", "b2", "b1sound", "b2sound", "b1wav", "b2wav"]), seed, d, top, max_frames,
                           encoder, "f")
    with open(name, "rb") as f:
        b = bytearray(f.read())
    moved = add_zeros(r, b, r.choice([0, 3000, 30000, 80000, 300000]))
    frames = len(moved) - 1
    size, blocks = len(b) - 8, len(b) >> 17
    if r.random() < 0.4:
        size += r.choice([r.randint(1, 64), 0x40000 + r.randint(-64, 64), 0x81000 + r.randint(-64, 64), r.randint(0, 1 << 21)])
        info["size"] = size
    struct.pack_into("<I", b, 4, size)
    if r.random() < 0.5:
        info["fps"] = "%d/1" % r.choice([1, 2, 3, 5, 9])
        struct.pack_into("<2I", b, 28, int(info["fps"][:-2]), 1)
    if r.random() < 0.8:
        info["cut"] = max(moved[0], r.choice([r.randint(0, len(b)), r.randint(0, blocks) * 0x20000 + r.choice([-4, 0, 1, 4]),
                                              (r.choice(moved) & ~3) + r.choice([-4, 0, 1, 4, 5000])]))
        del b[info["cut"]:]
    with open(name, "wb") as f:
        f.write(b)
    sw = r.choice(CODECS) + ["/NoAlphaWarn"] + rate_switches(r, info["w"], info["h"])
    if r.random() < 0.2:
        sw.append(r.choice(["/NormalizePeak", "/NormalizeLoudness"]))
    include = "/Include(%d-%d)" % tuple(sorted(r.randint(1, frames) for _ in range(2))) if r.random() < 0.6 else ""
    if r.random() < 0.25:
        info["files"] = [r.choice(["", "/Loop2", "/Loop3", include]) for _ in range(r.choice([1, 1, 2]))]
        name = write_list(os.path.join(d, "in.lst"), [winpath(name) + " " + more for more in info["files"]])
    if include and r.random() < 0.8:
        sw.append(include)
    return name, sw, info


def write_list(path, lines):
    with open(path, "w", newline="") as f:
        f.write("".join(line + "\r\n" for line in lines))
    return path


def short_list_case(r, seed, d, top, max_frames, encoder):
    """Lists and series of Bink files, most of which have less sound than they announce. RAD starts over then.
    The numbers start at 1 because RAD reads a sound series that ends with 0 again and again."""
    codec, count, made, files = r.choice("12"), r.choice([1, 2, 2, 3]), os.path.join(d, "made"), []
    for i in range(1, count + 1):
        source = "b%s%s" % (codec, r.choice(["sound", "sound", "sound", "audio", "wav"]))
        name, info = make_bink(source, seed + 100000 * i, os.path.join(made, str(i)), top if top > 1100 else min(top, 64),
                               max_frames, encoder, os.path.join("..", "..", "f%d" % i))
        with open(name, "rb") as f:
            b = bytearray(f.read())
        kind = r.choice(["slow", "slow", "cut", "whole"])
        if kind == "slow":  # the sound of the file stays as long as it was
            num, den = struct.unpack_from("<2I", b, 28)
            struct.pack_into("<2I", b, 28, num, den * r.choice([2, 3, 5]))
        elif kind == "cut":
            table, tracks = track_table(b)
            frames = struct.unpack_from("<I", b, 8)[0]
            offsets = [v & ~3 for v in struct.unpack_from("<%dI" % (frames + 1), b, table + 8 * tracks)]
            del b[r.choice(offsets) + r.choice([0, 4]):]
        with open(name, "wb") as f:
            f.write(b)
        files.append("%s %s %dx%d, %d frames" % (kind, source, info["w"], info["h"], info["n"]))
    extension = os.path.splitext(name)[1]
    names, series = ["f%d%s" % (i, extension) for i in range(1, count + 1)], "f?%s*%d-%d" % (extension, *sorted(
        (1, count), reverse=r.random() < 0.2))

    def lines(names):
        a, b = sorted(r.randint(1, 6) for _ in range(2))
        more = ["", "", "", "/Loop2", "/Loop3", "/Loop5", "/Include(%d-%d)" % (a, b), "/Loop4 /Include(%d-%d)" % (a, b)]
        return [winpath(os.path.join(d, name)) + " " + r.choice(more) for name in names]

    kind = r.choice(["list", "list", "series", "series in list", "nested", "nested"])
    if kind == "series":
        inp = os.path.join(d, series)
    else:
        if kind == "series in list":
            names = r.sample([series] + names[1:], count)
        elif kind == "nested":
            inner = write_list(os.path.join(d, "f.lst"), lines(r.choices(names + [series], k=r.randint(1, 2))))
            names = r.sample(names[1:] + [os.path.basename(inner)] * r.choice([1, 1, 2]), k=r.randint(1, count))
        inp = write_list(os.path.join(d, "in.lst"), lines(names))
    sw = r.choice(CODECS) + ["/NoAlphaWarn"] + rate_switches(r, 64, 64)
    if r.random() < 0.4:
        sw.append(r.choice(["/NormalizePeak", "/NormalizePeak6", "/NormalizeLoudness", "/NormalizeLoudness23"]))
    if r.random() < 0.4:
        sw.append("/AudioStartOffset%s" % r.choice(["-700", "-50", "3.7", "40", "700", "3000"]))
    if r.random() < 0.3:
        sw.append("/OutputSndRate%d" % r.choice([8000, 11025, 22050, 44100, 48000]))
    if r.random() < 0.3:
        sw.append("/Include(%d-%d)" % tuple(sorted(r.randint(1, 8 * count) for _ in range(2))))
    return inp, sw, dict(w=info["w"], h=info["h"], kind=kind, files=files)


def odd_bink_case(r, seed, d, top, max_frames, encoder):
    """Bink files that end early, or whose tracks don't belong together or can't be opened."""
    name, info = make_bink(r.choice(["b1sound", "b2sound", "b2sound", "b1audio", "b2audio"]), seed, d, top, max_frames, encoder)
    with open(name, "rb") as f:
        b = bytearray(f.read())
    table, tracks = track_table(b)
    types, ids = ([v for v in struct.unpack_from("<%dI" % tracks, b, at)] for at in (table, table + 4 * tracks))
    if tracks and r.random() < 0.6:
        for _ in range(r.choice([1, 1, 2, 3])):
            t, u, kind = r.randrange(tracks), r.randrange(tracks), r.randrange(5)
            if kind == 0:
                types[t] = r.choice([0, types[t] & ~0xFFFF, types[t] & 0x0FFFFFFF])
            elif kind == 1:
                types[t] = types[t] & ~0xFFFF | r.choice([1, 100, 8000, 44100, 65535, r.randrange(1, 65536)])
            elif kind == 2:
                types[t] ^= 0x20000000  # stereo
            elif kind == 3:
                ids[t] = r.choice(ids + [77])
            else:
                ids[t], ids[u] = ids[u], ids[t]
        struct.pack_into("<%dI" % (2 * tracks), b, table, *types, *ids)
        info["tracks"] = ["%x:%d" % t for t in zip(types, ids)]
    if not tracks or r.random() < 0.7:
        frames = struct.unpack_from("<I", b, 8)[0]
        offsets = [v & ~3 for v in struct.unpack_from("<%dI" % (frames + 1), b, table + 8 * tracks)]
        info["cut"] = r.choice([r.randint(offsets[0], len(b)), max(offsets[0], r.choice(offsets) + r.choice([-4, 0, 4, 8]))])
        del b[info["cut"]:]
    with open(name, "wb") as f:
        f.write(b)
    sw = r.choice(CODECS) + ["/NoAlphaWarn"] + rate_switches(r, info["w"], info["h"])
    if r.random() < 0.3:
        sw.append("/InputTrack%d" % r.choice(ids + [0, 1]))
    if r.random() < 0.3:
        sw.append("/OutputSndRate%d" % r.choice([1, 15, 100, 8000, 22050, 44100, 48000]))
    if r.random() < 0.3:
        sw.append(r.choice(["/NormalizePeak", "/NormalizeLoudness", "/NormalizePeak3", "/NormalizeLoudness23"]))
    if r.random() < 0.3:
        sw.append("/Include(%d-%d)" % tuple(sorted(r.randint(1, max(info["n"], 1)) for _ in range(2))))
    if r.random() < 0.15:
        sw.append("/AudioStartOffset%s" % r.choice(["-50", "50", "7.3", "-120.5", "-700", "1000"]))
    if r.random() < 0.1:
        sw.append(r.choice(["/ForceFrameRate24", "/AdjustFrameRate10", "/AdjustFrameRate60"]))
    return name, sw, info


def bink_audio_packets(r, rng, d, rate, channels, encoder):
    """Sound for a Smacker file that was compressed with Bink Audio: (kind, packets)."""
    wav, name = os.path.join(d, "track.wav"), os.path.join(d, "track.bk2")
    write_wav(wav, make_pcm(rng, rate, channels, r.randint(1, rate)).astype("<i2").tobytes(), (1, 16), channels, rate)
    subprocess.run([encoder, wav, name] + map_switches(r.choice([["/BinkAudio1Deprecated"], ["/BinkAudio11Deprecated"]])),
                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
    with open(name, "rb") as f:
        b = f.read()
    table, _ = track_table(b)
    frames = struct.unpack_from("<I", b, 8)[0]
    packets = []
    for at in struct.unpack_from("<%dI" % frames, b, table + 8):
        size = struct.unpack_from("<I", b, at & ~3)[0]
        packets.append(b[(at & ~3) + 4:(at & ~3) + 4 + size] if size else None)
    return "rdft" if struct.unpack_from("<I", b, table)[0] >> 31 else "dct", packets


def make_smacker(r, rng, path, top, max_frames, encoder):
    """Writes a Smacker file, or a program with one, and returns its name (path with an extension) and a description."""
    w, h = (r.randint(1, 12) if r.random() < 0.05 else pick_dim(r, min(top, 100)) for _ in range(2))
    if r.random() < 0.9:  # RAD never writes the pixels beyond the last block of 4x4
        w, h = 4 * -(-w // 4), 4 * -(-h // 4)
    n = r.choice([1, 1, 2, 3, 5, 9, min(max_frames, 16)])
    colours = r.choice([2, 3, 16, 60, 256])
    pictures = [(planes[0].astype(np.int32) * colours >> 8).astype(np.uint8)
                for planes in make_planes(rng, r.choice(CONTENT), w, h, n, 1)]
    if r.random() < 0.5:
        order = rng.permutation(256).astype(np.uint8)
        pictures = [order[p] for p in pictures]
    if r.random() < 0.4:  # large pixels, for the modes of version 4
        pictures = [np.repeat(np.repeat(p, 2, 0), r.choice([1, 2]), 1)[:h, :w] for p in pictures]
    speed = r.choice([40, 66, 100, 33, -4000, -3333, -6673, -4171, 200, 1000])
    fps, tracks = 1000 / speed if speed > 0 else 100000 / -speed, {}
    for number in r.sample(range(7), r.choice([0, 1, 1, 1, 2, 3])):
        rate, channels = r.choice([8000, 11025, 22050, 44100, 48000, r.randint(4000, 60000)]), r.choice([1, 2])
        kind = r.choice(["plain", "deltas", "deltas", "bink"])
        if kind == "bink":
            kind, packets = bink_audio_packets(r, rng, os.path.dirname(path), rate, channels, encoder)
            tracks[number] = smacker_files.Track(rate, channels, 16, kind, (packets + [None] * n)[:n])
        else:
            pcm = make_pcm(rng, rate, channels, min(40000, max(1, int(rate * n / fps * r.choice([1, 1, 0.3, 1.7])))))
            tracks[number] = smacker_files.make_track(r, pcm, rate, n, fps, kind)
    path += ".smk"
    info = smacker_files.write_smacker(path, r, pictures, speed, tracks)
    if r.random() < 0.12:
        with open(path, "rb") as f:
            movie = f.read()
        os.remove(path)
        path = os.path.splitext(path)[0] + r.choice([".exe", ".scr"])
        info["program"] = smacker_files.write_program(path, r, movie)
    return path, dict(w=w, h=h, n=n, numbers=sorted(tracks), **info)


def make_mov(r, rng, path, top, max_frames, encoder):
    """Writes a QuickTime file and returns its name (path with an extension) and a description."""
    w, h = (r.randint(1, 12) if r.random() < 0.05 else pick_dim(r, min(top, 100)) for _ in range(2))
    n, fps, codec = r.choice([1, 1, 2, 3, 5, 9, min(max_frames, 16)]), r.choice(FPS), r.choice(sorted(mov_files.CODECS))
    if codec.startswith("prores") and r.random() < 0.9: w = -(-w // 16) * 16  # RAD can't read others
    pictures = [np.stack(planes, -1) for planes in make_planes(rng, r.choice(CONTENT), w, h, n, 4)]
    if codec.startswith("rle"): pictures = [p & r.choice([0xE0, 0xC0]) for p in pictures]
    if r.random() < 0.4:
        for p in pictures: p[:, :, 3] = 255
    track, info = mov_files.picture_track(r, rng, codec, pictures, fps)
    tracks = [track]
    if r.random() < 0.6:
        rate, channels = r.choice([8000, 11025, 22050, 44100, 48000, r.randint(4000, 65535)]), r.choice([1, 1, 2, 2, 2, 3, 6, 8])
        seconds = n * fps[1] / fps[0] * r.choice([1, 1, 0.3, 1.7])
        pcm = make_pcm(rng, rate, channels, min(20000, max(1, int(rate * seconds))))
        track, more = mov_files.sound_track(r, mov_files.Sound(r, pcm, rate, lambda p, fmt: encode_samples(p, fmt, rng)))
        tracks.insert(r.choice([0, 1, 1]), track)
        info.update(more)
    if r.random() < 0.08:  # of several video tracks, RAD takes the last one
        other = mov_files.Track(r, b"text", [bytes(12)] * 3, [1, 2])
        other.descriptions, other.times = [(b"text", bytes(40))], [(3, 200)]
        if r.random() < 0.6: other, _ = mov_files.picture_track(r, rng, r.choice(["raw24", "2vuy"]), pictures[:1], fps)
        tracks.insert(r.randint(0, len(tracks)), other)
        info["tracks"] = [t.kind.decode() for t in tracks]
    path += r.choice([".mov"] * 9 + [".qt"])
    written = mov_files.write_mov(path, r, tracks, damaged=r.random() < 0.25)
    return path, dict(info, **written, w=max(w, 8), h=max(h, 8), n=n, numbers=[0])


def mov_case(r, seed, d, top, max_frames, encoder):
    """QuickTime files. Those with more than 8 bits are floats, with HDR or without it, for all filters."""
    name, sw, info = movie_case(r, np.random.default_rng([seed, 79]), seed, d, top, max_frames, encoder, make_mov)
    if "mix" in info: return name, sw, info
    w, h = info["w"], info["h"]
    if r.random() < 0.35:
        sw += r.sample(["/Denoise0.1,3", "/Denoise0.02,1", "/TemporalDenoise0.1", "/Smooth20", "/Deinterlace1", "/Deinterlace10",
                        "/Saturation0.5", "/Saturation1.7", "/Contrast0.1", "/BlackClamp0.1", "/Brightness1.5", "/Gamma0.7",
                        "/FlipH", "/RotateLeft", "/Crop1,2,%d,%d" % (max(8, w - 9), max(8, h - 7)),
                        "/Scale%d,%d" % (pick_dim(r, min(top, 100)), pick_dim(r, min(top, 100)))], r.choice([1, 1, 2]))
    if r.random() < 0.1: sw.append("/ForceRec709Input")
    if "/Bink2HDR" in sw and r.random() < 0.2: sw.append("/Nits%d" % r.choice([100, 500, 2000]))
    return name, sw, info


def smacker_case(r, seed, d, top, max_frames, encoder):
    return movie_case(r, np.random.default_rng([seed, 78]), seed, d, top, max_frames, encoder, make_smacker)


def movie_case(r, rng, seed, d, top, max_frames, encoder, make):
    """Files made by a function, alone, in lists and as the sound for BinkMix."""
    kind = r.choice(["file"] * 8 + ["list", "list", "mix"])
    if kind == "mix":
        name, info = make_bink(r.choice(["b1", "b2", "b1sound", "b2sound"]), seed, d, top, max_frames, encoder)
        os.makedirs(os.path.join(d, "sound"))
        path, info["mixed"] = make(r, rng, os.path.join(d, "sound", "in"), 32, max_frames, encoder)
        info["mix"] = os.path.relpath(path, d)
        return name, mix_switches(r, info), info
    if kind == "list":
        files, lines = [], []
        for i in range(r.choice([1, 2, 3])):
            path, info = make(r, rng, os.path.join(d, "f%d" % i), min(top, 64), max_frames, encoder)
            files.append(info)
            n = info["n"]
            more = r.choice(["", "", " /Loop2", " /Include(%d-%d)" % tuple(sorted((r.randint(1, n), r.randint(1, n))))])
            lines.append(winpath(path) + more)
        name, info = write_list(os.path.join(d, "in.lst"), lines), dict(files[0], files=files)
    else:
        name, info = make(r, rng, os.path.join(d, "in"), top, max_frames, encoder)
    sw = r.choice(CODECS) + (alpha_switches(r) if r.random() < 0.2 else ["/NoAlphaWarn"]) + rate_switches(r, info["w"], info["h"])
    if r.random() < 0.4:
        sw.append("/InputTrack%d" % r.choice(info["numbers"] + [0, 1, 6, 7, 8]))
    if r.random() < 0.2:
        sw.append("/OutputSndRate%d" % r.choice([8000, 11025, 22050, 44100, 48000, r.randint(3000, 96000)]))
    if r.random() < 0.3:
        sw.append(r.choice(["/NormalizePeak", "/NormalizeLoudness", "/NormalizePeak3", "/NormalizeLoudness23"]))
    if r.random() < 0.3:
        sw.append("/Include(%d-%d)" % tuple(sorted(r.randint(1, info["n"] + 1) for _ in range(2))))
    if r.random() < 0.15:
        sw.append("/AudioStartOffset%s" % r.choice(["-50", "50", "7.3", "-120.5", "-700", "1000"]))
    if r.random() < 0.1:
        sw.append(r.choice(["/ForceFrameRate24", "/AdjustFrameRate10", "/AdjustFrameRate60"]))
    return name, sw, dict(info, kind=kind)


def frame_rate_case(r, rng, d, top):
    """Frame rates that aren't in lowest terms, or slow, fast or odd."""
    def rate():
        num, den = r.choice([(24000, 1001), (30000, 1001), (24, 1), (25, 1), (30, 1), (15, 1), (12, 5), (1, 1), (1, 3), (50, 1),
                             (r.randint(1, 100), 1), (r.randint(1, 70000), r.randint(1000, 1100)), (r.randint(1, 9), r.randint(1, 9))])
        k = r.choice([1, 2, 2, 3, 10, 1000, r.randint(1, 5000)])
        return num * k, den * k
    fps, n = rate(), r.randint(1, 20)
    w, h = 2 * r.randint(4, min(top, 64) // 2), 2 * r.randint(4, min(top, 64) // 2)
    frames, seconds = make_planes(rng, r.choice(CONTENT), w, h, n), n * fps[1] / fps[0]
    info, has_sound = dict(w=w, h=h, n=n, fps="%d/%d" % fps), seconds < 20 and r.random() < 0.5
    sw = [r.choice(["/Bink1", "/Bink2"])] + rate_switches(r, w, h)
    if has_sound:
        hz = r.choice([8000, 11025, 22050, 44100])
        pcm = make_pcm(rng, hz, r.randint(1, 2), max(1, int(hz * seconds * r.uniform(0.5, 1.3))))
        info.update(rate=hz, ch=pcm.shape[1], samples=len(pcm))
        inp = os.path.join(d, "in.avi")
        write_avi(inp, frames, w, h, fps, pcm, hz)
    else:
        inp = os.path.join(d, "in.y4m")
        write_y4m(inp, frames, w, h, fps)
    if r.random() < 0.5:
        a, b = sorted((r.randint(1, n), r.randint(1, n)))
        s, e = r.uniform(0, seconds), r.uniform(0, seconds)
        sw.append(r.choice(["/Include(%d-%d)" % (a, b), "/Include(t%.3f-t%.3f)" % (min(s, e), max(s, e)), "/Include(t%.3f)" % s,
                            "/Include(t%.2f-t%.2f;%d)" % (min(s, e), max(s, e), a), "/Include(%d-t%.3f)" % (a, e)]))
    for name in "/ForceFrameRate", "/AdjustFrameRate":
        if r.random() < 0.35:
            num, den = rate()
            sw.append(name + r.choice(["%d;%d" % (num, den), "%d" % max(1, num // den), "%.3f" % max(0.01, num / den)]))
    return inp, sw, info


def y4m_case(r, rng, d, top):
    """Y4M files with all kinds of headers and colors, some of them cut or damaged.

    What depends on GStreamer's timing or on stale memory is left out: lines of different lengths
    before the pictures, damage behind 1.4 seconds, 4:2:2 with an odd width, and a single row of
    4:4:4 with some widths. So are interlaced files, which GStreamer turns into twice as many frames.
    """
    def side(): return r.choice([r.randint(1, 9), r.randint(4, 70), r.randint(4, min(top, 130))])
    colors = r.choice(["420"] * 3 + ["422", "444alpha"])
    w, h, n = side(), side(), r.choice([r.randint(1, 5), r.randint(1, 30)])
    if colors == "422": w += w % 2
    if colors == "444alpha": h = max(h, 2)
    rate = r.choice(["10:1", "25:1", "24:1", "30000:1001", "24000:1001", "60:1", "%d:%d" % (r.randint(1, 90), r.randint(1, 9)),
                     "%d:%d" % (r.randint(1000, 20000000), r.randint(1, 1001)), r.choice(["0:0", "0:1", "10:0", "50:2x"])])
    bad = r.choice(["F-5:1", "F7", "Im", "Ix", "A1", "A", "Ax:1", "C420p10", "C420foo", "C444", "C411", "Cmono", "C"]) if r.random() < 0.08 else ""
    if bad.startswith("F"): rate = bad[1:]
    fields = ["W%d" % w, "H%d" % h, "F" + rate, "I" + r.choice("pppp?"), "A" + r.choice(["1:1", "1:1", "0:0", "4:3", "128:117"]),
              "C" + (colors if colors != "420" else r.choice(["420", "420jpeg", "420mpeg2", "420paldv"]))]
    fields = [bad if bad and f[0] == bad[0] else f for f in fields]
    fields = [f for f in fields if f == bad or f[0] in "WHC" and f != "C420" or r.random() < 0.8]
    if "F" + rate not in fields: rate = "1:1"
    if r.random() < 0.4: r.shuffle(fields)
    header = "YUV4MPEG2 " + " ".join(fields)
    if r.random() < 0.3: header += " X" + "c" * r.choice([r.randint(0, 60), 125 - len(header), 126 - len(header)])
    line = "FRAME" + r.choice(["", "", "", " Ip", " X" + "a" * r.randint(0, 119)])

    planes = make_planes(rng, r.choice(CONTENT), w, h, n, 4)
    cw, ch = (w + 1) // 2, (h + 1) // 2
    chroma = {"420": np.s_[::2, ::2], "422": np.s_[:, ::2], "444alpha": np.s_[:, :]}[colors]
    data = [(header + "\n").encode()]
    for y, u, v, a in planes:
        assert u[chroma].shape == {"420": (ch, cw), "422": (h, cw), "444alpha": (h, w)}[colors]
        data.append((line + "\n").encode() + b"".join(p.tobytes() for p in [y, u[chroma], v[chroma]] + [a] * (colors == "444alpha")))
    info = dict(w=w, h=h, n=n, fps=rate, header=header, line=len(line) + 1)
    frame, seconds = len(data[-1]), n / max(0.001, eval_ratio(rate))
    damage = r.random()
    if damage < 0.25:  # a cut picture, often one that counts nevertheless
        left = r.choice([r.randint(len(line) + 1, frame), max(len(line) + 1, frame - len(data[0]) + r.randint(-2, 2))])
        data[-1], info["cut"] = data[-1][:left], left
    elif damage < 0.28 and seconds < 1.4:
        left = r.randint(1, len(line))
        data[-1], info["cut"] = data[-1][:left], left
    elif damage < 0.31 and seconds < 1.4:
        k = r.randint(1, n)
        data[k], info["bad"] = b"B" + data[k][1:], k
    inp = os.path.join(d, "in.y4m")
    with open(inp, "wb") as f:
        f.write(b"".join(data))

    sw = [r.choice(["/Bink1", "/Bink2"])] + rate_switches(r, w, h)
    if r.random() < 0.3: sw += alpha_switches(r)
    if r.random() < 0.25:
        a, b = sorted((r.randint(1, n + 1), r.randint(1, n + 1)))
        ranges = "/Include(%d-%d)" % (a, b)
        if r.random() < 0.5:
            inp = write_list(os.path.join(d, "in.lst"), [winpath(inp) + " " + ranges, winpath(inp)])
            info["files"] = ranges
        else:
            sw.append(ranges)
    if r.random() < 0.15: sw.append("/AdjustFrameRate%d" % r.choice([5, 10, 30]))
    return inp, sw, info


def large_case(r, rng, d):
    """Pictures with so many pixels that sums over a whole picture leave 32 bits. Files get up to 200 MB."""
    k = r.random()
    if k < 0.45:
        w, h = r.choice([(1920, 1080), (2048, 1152), (2560, 1440), (3840, 2160), (4096, 2160), (5120, 2880),
                         (7680, 4320), (8192, 8192)])
    elif k < 0.6:
        # RAD breaks frames with long and irregular deblocking masks (add_deblock_masks()).
        w, h = r.choice([8192, 16000, 16384, r.randint(11000, 16384)]), r.choice([r.randint(8, 200), r.randint(8, 900)])
    else:
        w, h = r.randint(1100, 5000), r.randint(1100, 4000)
    if r.random() < 0.25: w, h = h, w
    n = r.choice([1, 2, 3, 5]) if w * h < 6000000 else r.choice([1, 1, 2]) if w * h < 20000000 else 1
    alpha = w * h < 20000000 and r.random() < 0.25
    kind = r.choice(["noise", "natural", "natural", "pan", "text", "sine", "mixed", "cuts", "gradient", "boxes"])
    tile = min(1024, w), min(1024, h)
    lots = r.random() < 0.4  # noise that doesn't repeat
    frames = []
    for planes in make_planes(rng, kind, tile[0], tile[1], n, 4 if alpha else 3):
        big = [np.tile(p, (h // tile[1] + 1, w // tile[0] + 1))[:h, :w] for p in planes]
        if lots: big[0] = big[0] ^ rng.integers(0, 32, (h, w), np.uint8)
        frames.append(big)
    info = dict(w=w, h=h, n=n, kind=kind, lots=lots, alpha=alpha)
    if alpha:
        inp = write_png_seq(d, frames, True)
    else:
        inp = os.path.join(d, "in.y4m")
        # At a rate that doesn't divide 10^7, a single picture of 30 MB is too short for a frame.
        write_y4m(inp, frames, w, h, r.choice([(25, 1), (25, 1), (24, 1), (30000, 1001)]))
    sw = r.choice(CODECS) + (alpha_switches(r) if alpha else ["/NoAlphaWarn"])
    k = r.random()
    if k < 0.5:
        sw.append("/DataRateByQuality%s" % r.choice(["0.05", "0.2", "0.5", "0.8", "1", "1", "3"]))
    elif k < 0.75:
        sw.append("/D%d" % r.choice([200000, 2000000, 10000000, 50000000, 200000000]))
    elif k < 0.85:
        sw.append("/DataRateByPercent%d" % r.choice([5, 50, 100, 200]))
    if r.random() < 0.3: sw.append("/KeyFrameEvery%d" % r.choice([1, 2]))
    if "/Bink2" in sw: sw += b2_switches(r)
    if w * h < 10000000 and r.random() < 0.25:
        sw.append(r.choice(["/Scale%d,%d" % (r.randint(1000, 4000), r.randint(1000, 4000)), "/Smooth30", "/Denoise0.1",
                            "/Gamma1.3", "/RotateLeft", "/Pad%d,%d" % (w + 200, h + 100)]))
    return inp, sw, info


def eval_ratio(text):
    """The value of a:b as the reader takes it, for the length of a clip."""
    a, b = (re.findall(r"-?\d+", text) + ["1"])[:2]
    return max(0, int(a)) / max(1, int(b)) or 1.0


class ExtremeNumbers:
    """Numbers near the limits of 32 bits and other odd ones for switches."""
    def __init__(self, r):
        self.r = r

    def whole(self):
        r, k = self.r, self.r.randrange(8)
        if k == 0: return r.choice([2**31, 2**32]) - r.randint(1, 40)
        if k == 1: return 2**31 + r.randint(0, 40)
        if k == 2: return r.randint(2**31, 2**32 - 1)
        if k == 3: return r.randint(2**28, 2**31)
        if k == 4: return 2**32 + r.randint(0, 60000)
        if k == 5: return r.randint(0, 12)
        return r.randint(1000, 200000)

    def signed(self):
        return ("-" if self.r.random() < 0.3 else "") + str(self.whole())

    def fraction(self):
        k = self.r.random()
        if k < 0.5: return self.signed()
        if k < 0.7: return "%s;%d" % (self.signed(), self.whole())
        return self.r.choice(["", "-"]) + self.r.choice(["0.000001", "0.0", ".5", "1.", "0.4294967297", "99999.99999", "3.00000000000000", "7;0", "7;0.01"])

    def of(self, *valid):
        """For switches where RAD rejects most numbers."""
        return lambda: self.fraction() if self.r.random() < 0.3 else self.r.choice(valid)

    def frame_rate(self):
        """Without making a clip much longer or giving it many more frames, for which RAD would take hours."""
        r, num = self.r, self.whole()
        return r.choice(["%d;%d" % (num, max(1, num // r.randint(1, 90))), "-%d;%d" % (num, max(1, num // r.randint(1, 5000))),
                         "-%d" % r.randint(1, 200000), r.choice(["-0.0", "0;5", "1;4294967295", "2000000000;1999999999", "4294967295;4294967294"])])

    def track(self):
        """A channel, possibly by a number that only wraps around to the place of one."""
        if self.r.random() < 0.4: return self.signed()
        size, byte = self.r.choice([1, 2, 3, 4, 8]), self.r.randint(0, 33)
        if size == 3: return str(byte * pow(3, -1, 2**29) % 2**29 + self.r.randrange(4) * 2**29)
        return str(byte // size + self.r.randrange(4 * size) * 2**29 // size)

    def sound_rate(self):
        return self.r.choice(["0", "1", "255", "8000", "65535", "65536", "96000", "1000000", "200+50"])


def mix_limits_case(r, seed, rng, d, top, max_frames, encoder):
    """BinkMix with numbers near the limits of 32 bits."""
    inp, sw, info = mix_case(r, seed, rng, d, top, max_frames, encoder)
    x = ExtremeNumbers(r)
    others = [("/SoundCompress", x.signed), ("/TrackID", x.signed), ("/InputTrack", x.track), ("/StartFrame", x.signed),
              ("/ForceFrameRate", x.frame_rate), ("/AudioStartOffset", x.fraction), ("/NormalizePeak", x.fraction),
              ("/NormalizeLoudness", x.fraction), ("/OutputSndRate", x.sound_rate)]
    if info["kind"] == "raw":
        others += [("/InputForceType", x.signed), ("/InputSkip", x.signed), ("/InputForceRate", x.sound_rate)]
    new = [name + value() for name, value in r.sample(others, r.choice([1, 1, 2, 3]))]
    names = [re.match("/[A-Za-z]+", s)[0] for s in new]
    return inp, [s for s in sw if re.match("/[A-Za-z]+", s)[0] not in names] + new, info


def limits_case(r, rng, d, top):
    """Numbers near the limits of 32 bits, and other extreme ones, in every switch that takes a number."""
    x = ExtremeNumbers(r)
    number, signed, fraction = x.whole, x.signed, x.fraction

    def frames():
        if r.random() < 0.5: return ""
        a = r.randint(1, n)
        k = r.randrange(6)
        if k == 0: return "(%d-%d)" % (a, number())
        if k == 1: return "(%s%d)" % (r.choice(["s", "e", "t", "te", ""]), number())
        if k == 2: return "(%d;%d-e%d)" % (number(), a, number())
        return "(%d-%d)" % (a, r.randint(a, n + 1)) if k < 5 else "(%d)" % a

    n, fps = r.randint(1, 12), r.choice(FPS + [(10, 1), (1, 1)])
    w, h = 2 * r.randint(4, min(top, 96) // 2), 2 * r.randint(4, min(top, 96) // 2)
    pictures, seconds = make_planes(rng, r.choice(CONTENT), w, h, n), n * fps[1] / fps[0]
    info = dict(w=w, h=h, n=n, fps="%d/%d" % fps)
    if r.random() < 0.5:
        hz = r.choice([8000, 11025, 22050, 44100])
        pcm = make_pcm(rng, hz, r.choice([1, 2, 2, 6, 8]), max(1, int(hz * seconds * r.uniform(0.5, 1.3))))
        info.update(rate=hz, ch=pcm.shape[1], samples=len(pcm))
        inp = os.path.join(d, "in.avi")
        write_avi(inp, pictures, w, h, fps, pcm, hz)
    else:
        inp = os.path.join(d, "in.y4m")
        write_y4m(inp, pictures, w, h, fps)
    small, multiple = x.of("1", "200", "200.99", "4294967295;30000000", "0.99", "201"), x.of("1", "10", "10.00001", "4000000000;1000000000", "7;2")
    rates = [name + value() + frames() for name, value in
             [("/DataRate", lambda: str(number()))] * 3 + [("/D", fraction), ("/DataRateAutomatic", signed), ("/DataRateByPercent", small),
              ("/PeakDataRate", lambda: str(number())), ("/M", multiple), ("/PeakDataRateMult", multiple), ("/KeyFrames", signed)]]
    others = [name + value() for name, value in
              [("/KeyRate", signed), ("/KeyFrameEvery", signed), ("/AdjustFrameRate", x.frame_rate),
               ("/ForceFrameRate", x.frame_rate if "rate" in info else r.choice([fraction, x.frame_rate])),
               ("/DataRateByQuality", fraction), ("/Slices", signed), ("/SoundCompress", signed), ("/InputTrack", x.track), ("/TrackID", signed),
               ("/AudioStartOffset", fraction), ("/Nits", signed), ("/CPUs", signed), ("/NormalizePeak", fraction), ("/NormalizeLoudness", fraction),
               ("/StartFrame", signed), ("/OutputSndRate", x.sound_rate)]]
    filters = [name + fraction() + frames() for name in
               ("/Smooth", "/Contrast", "/Saturation", "/BlackClamp", "/Brightness", "/Gamma", "/Denoise", "/TemporalDenoise", "/Deinterlace")]
    sizes = [name + ",".join(r.choice([str(r.randint(-3, 100)), signed()]) for _ in range(4 if name == "/Crop" else 2)) for name in
             ("/Scale", "/PointScale", "/Pad", "/Crop")] + [name + r.choice([str(r.randint(1, 64)), signed()]) for name in ("/X", "/Y", "/W", "/H")]
    sw = [r.choice(["/Bink1", "/Bink2"])] + r.sample(rates, r.choice([0, 1, 1, 2, 3])) + r.sample(others, r.choice([0, 1, 1, 2]))
    if len(sw) == 1 or r.random() < 0.25:
        sw.append(r.choice(filters))
    if r.random() < 0.1:
        sw += r.sample(sizes, r.randint(1, 2))
    if r.random() < 0.15:
        sw.append("/Include" + (frames() or "(1-%d)" % number()))
    return inp, sw, info


def alpha_sequence_case(r, rng, d, top):
    """Alpha that changes between constant, varying, half and repeated planes."""
    w, h = pick_dim(r, min(top, 100)), pick_dim(r, min(top, 100))
    pattern = "".join(r.choice("0123VHS") * r.choice([1, 1, 2, 3, 6]) for _ in range(r.randint(1, 5)))[:14]
    pictures = make_planes(rng, r.choice(CONTENT), w, h, len(pattern))
    alphas = [p[0] for p in make_planes(rng, r.choice(["natural", "cuts", "boxes", "gradient"]), w, h, len(pattern), 1)]
    for i, c in enumerate(pattern):
        alpha = alphas[0 if c == "S" else i].copy()
        if c in "0123": alpha[:] = (0, 1, 254, 255)[int(c)]
        if c == "H": alpha[:h // 2], alpha[h // 2:] = 0, 255
        pictures[i].append(alpha)
    sw = r.choice([["/Bink1"], ["/Bink2"], ["/Bink2", "/Bink2HDR"]]) + alpha_switches(r) + rate_switches(r, w, h)
    return write_png_seq(d, pictures, True), sw, dict(w=w, h=h, n=len(pattern), alpha=pattern)


def odd_wav_case(r, seed, rng, d, top, max_frames, encoder):
    """WAV files with all kinds of structures, as a clip without pictures or the sound of BinkMix."""
    channels, rate = r.choice([1, 1, 2, 2, 3, 4, 5, 6, 7, 8]), r.choice([8000, 8000, 11025, 22050, 44100, r.randint(4000, 200000)])
    tag, bits = r.choice(FORMATS + [(6, 8), (7, 8), (6, 8), (7, 8)])
    count, notes = r.choice([r.randint(0, 50), r.randint(1, rate), r.randint(1, rate)]), []
    data = r.randbytes(count * channels) if tag in (6, 7) else \
        encode_samples(make_pcm(rng, rate, channels, count), (tag, bits), rng)
    data += r.randbytes(r.choice([0, 0, 0, 0, 1, 3]))
    sound = os.path.join(d, "odd.wav")
    with open(sound, "wb") as f:
        f.write(wav_files.assemble(r, tag, channels, rate, bits, data, notes))
    if r.random() < 0.5:
        sw = ["/Bink1"] if r.random() < 0.5 else ["/Bink2"]
        if r.random() < 0.3: sw.append("/InputTrack%d" % r.randint(0, channels))
        if r.random() < 0.2: sw.append("/OutputSndRate%d" % r.choice([8000, 22050, 48000]))
        return sound, sw, dict(w=4, h=4, n=1, fps="15/1", notes=notes)
    inp, info = make_bink(r.choice(["b1", "b1wav"]), seed, d, min(top, 48), min(max_frames, 8), encoder)
    info.update(notes=notes, mix="odd.wav")
    return inp, mix_switches(r, info) if r.random() < 0.5 else [], info


def nan_sound_case(r, seed, rng, d, top, max_frames, encoder):
    """Sound with values that aren't numbers. They show how RAD divides the sound into requests: it converts each one
    in groups of eight values and a rest, which only matters for such values."""
    rate, channels = r.choice([8000, 8000, 11025, 22050, r.randint(4000, 50000)]), r.choice([1, 1, 2, 2, 3, 6, 8])
    fmt, share = (3, r.choice([32, 64])), r.choice([1, 0.5, 0.1, 0.02])
    kind = r.choice(["avi", "avi", "wav", "list", "mix", "mix", "mixed list", "mixed list"])

    def samples(rate, channels, count):
        x = make_pcm(rng, rate, channels, count) / 32768.0
        x[rng.random(x.shape) < share] = np.nan
        return x

    def wav(path, rate, channels):
        count = r.choice([r.randint(1, 50), r.randint(1, rate), r.randint(1, rate)])
        write_wav(path, encode_samples(samples(rate, channels, count), fmt, rng), fmt, channels, rate)
        return path

    def sound_list(folder):
        lines = []
        for i in range(r.randint(1, 4)):
            path = wav(os.path.join(folder, "f%d.wav" % i), *r.choice([(rate, channels), (rate, 2), (2 * rate, 1)]))
            lines.append(winpath(path) + r.choice(["", "", "", " /Loop2", " /Loop3"]))
        if r.random() < 0.25:  # a list in the list
            lines = [winpath(write_list(os.path.join(folder, "f.lst"), lines))] * r.randint(1, 2) + lines[:1]
        return write_list(os.path.join(folder, "in.lst"), lines)

    info = dict(kind=kind, rate=rate, ch=channels, fmt="%d/%d" % fmt, share=share)
    if kind.startswith("mix"):
        inp, made = make_bink(r.choice(["b1", "b1wav"]), seed, d, min(top, 48), min(max_frames, 8), encoder)
        info.update(made, mix="sound/in.lst" if kind == "mixed list" else "sound/in.wav")
        folder = os.path.join(d, "sound")
        os.makedirs(folder)
        if kind == "mixed list": sound_list(folder)
        else: wav(os.path.join(folder, "in.wav"), rate, channels)
        return inp, mix_switches(r, info), info
    if kind == "avi":
        w, h, n, fps = 2 * r.randint(4, 24), 2 * r.randint(4, 24), r.randint(1, min(max_frames, 16)), r.choice(FPS)
        count = max(1, int(rate * n * fps[1] / fps[0] * r.choice([1, 1, 0.3, 1.7])))
        inp = os.path.join(d, "in.avi")
        write_avi(inp, make_planes(rng, "natural", w, h, n), w, h, fps, samples(rate, channels, count), rate, fmt, rng)
    else:
        w, h, n, fps = 4, 4, 1, (15, 1)
        inp = wav(os.path.join(d, "in.wav"), rate, channels) if kind == "wav" else sound_list(d)
    info.update(w=w, h=h, n=n, fps="%d/%d" % fps)
    sw = [r.choice(["/Bink1", "/Bink2"])] + rate_switches(r, w, h)
    if r.random() < 0.5: sw.append(r.choice(["/NormalizePeak", "/NormalizePeak3", "/NormalizeLoudness", "/NormalizeLoudness23"]))
    if r.random() < 0.4: sw.append("/AudioStartOffset%s" % r.choice(["-50", "50", "7.3", "-120.5", "1", "-0.6"]))
    if r.random() < 0.2: sw.append("/OutputSndRate%d" % r.choice([8000, 22050, 48000]))
    if r.random() < 0.2: sw.append("/InputTrack%d" % r.randint(0, channels))
    if r.random() < 0.2: sw.append("/Include(%d-%d)" % (r.randint(1, 3), r.randint(3, 9)))
    if r.random() < 0.15: sw.append("/Loop")
    return inp, sw, info


def build_case(profile, seed, d, top=160, max_frames=24, encoder=None):
    r = random.Random("%s:%d" % (profile, seed))
    rng = np.random.default_rng([seed, sum(map(ord, profile))])
    if profile in ("binkodd", "binkcut", "listcut", "mixcut", "switches", "smacker", "mov", "damaged"):
        make = dict(binkodd=odd_bink_case, binkcut=cut_bink_case, listcut=short_list_case, mixcut=short_mix_case,
                    switches=switches_case, smacker=smacker_case, mov=mov_case, damaged=damaged_case)[profile]
        inp, sw, info = make(r, seed, d, top, max_frames, encoder)
        info["switches"] = sw
        return inp, sw, info
    if profile in ("bink", "binkhdr"):
        inp, sw, info = bink_case(r, seed, d, top, max_frames, encoder, profile == "binkhdr")
        info["switches"] = sw
        return inp, sw, info
    if profile in ("mix", "mixlimits", "mixbink", "wavodd", "nansound"):
        make = {"mix": mix_case, "mixlimits": mix_limits_case, "mixbink": damaged_mix_case, "wavodd": odd_wav_case,
                "nansound": nan_sound_case}[profile]
        inp, sw, info = make(r, seed, rng, d, top, max_frames, encoder)
        info["switches"] = sw
        return inp, sw, info
    make = {"picture": picture_case, "list": list_case, "alphaseq": alpha_sequence_case, "avi": avi_case, "aviodd": odd_avi_case,
            "rate": frame_rate_case, "limits": limits_case, "y4m": y4m_case, "exr": exr_case}.get(profile)
    if make or profile in ("scale", "large"):
        inp, sw, info = make(r, rng, d, top) if make else (scale_case if profile == "scale" else large_case)(r, rng, d)
        info["switches"] = sw
        return inp, sw, info
    w, h = pick_dim(r, top), pick_dim(r, top)
    n = r.choice([1, 2, 3, 5, 8, 12, 16, 20, max_frames])
    fps = r.choice(FPS)
    kind = r.choice(CONTENT)
    info = dict(w=w, h=h, n=n, fps="%d/%d" % fps, kind=kind)
    b1 = profile.startswith("b1")
    sw = ["/Bink1"] if b1 else ["/Bink2"]
    if b1 and r.random() < 0.35:
        sw.append("/Bink1Old")

    if profile in ("b1", "b2"):
        inp = os.path.join(d, "in.y4m")
        write_y4m(inp, make_planes(rng, kind, w, h, n), w, h, fps)
        sw += rate_switches(r, w, h)
        if not b1:
            sw += b2_switches(r)
    elif profile in ("b1alpha", "b2alpha"):
        frames = make_planes(rng, kind, w, h, n, 3)
        akind = r.choice(["const", "const0", "binary", "natural", "pan", "gradient", "perframe"])
        if akind in ("const", "const0"):
            v = 0 if akind == "const0" else r.randint(0, 255)
            al = [np.full((h, w), v, np.uint8)] * n
        elif akind == "perframe":
            al = [np.full((h, w), r.randint(0, 255), np.uint8) for _ in range(n)]
        elif akind == "binary":
            al = [np.where(p[0] > 128, 255, 0).astype(np.uint8)
                  for p in make_planes(rng, "natural", w, h, n, 1)]
        else:
            al = [p[0] for p in make_planes(rng, akind, w, h, n, 1)]
        info["alpha"] = akind
        inp = write_png_seq(d, [f + [a] for f, a in zip(frames, al)], True)
        sw += alpha_switches(r) + rate_switches(r, w, h)
        if not b1:
            sw += b2_switches(r)
    elif profile == "b2hdrpng":
        inp = write_png_seq(d, make_planes(rng, kind, w, h, n), False)
        sw = ["/Bink2", "/Bink2HDR", "/NoAlphaWarn"] + rate_switches(r, w, h) + b2_switches(r)
        if r.random() < 0.4:
            sw.append("/Nits%d" % r.choice([50, 80, 100, 400, 1000, 4321, 10000]))
    elif profile in ("b2hdrexr", "b2sdrexr"):
        n = min(n, 8)
        info["n"] = n
        alpha = r.random() < 0.3
        peak = r.choice([0.5, 1.0, 1.02, 4.0, 12.5, 60.0, 125.0, 300.0])
        comp = r.choice([0, 0, 2, 3])
        info.update(peak=peak, comp=comp, alpha=alpha)
        for i, planes in enumerate(make_planes(rng, kind, w, h, n, 4 if alpha else 3)):
            fl = linear(planes[:3], peak)
            if alpha:
                fl.append(planes[3].astype(np.float32) / 255.0)
            write_exr(os.path.join(d, "f%03d.exr" % i), fl, rng, comp)
        inp = os.path.join(d, "f???.exr*0-%d" % (n - 1))
        sw = ["/Bink2"] + (["/Bink2HDR"] if profile == "b2hdrexr" else [])
        sw += (alpha_switches(r) if alpha else ["/NoAlphaWarn"]) + rate_switches(r, w, h) + b2_switches(r)
        if profile == "b2hdrexr" and r.random() < 0.4:
            sw.append("/Nits%d" % r.choice([50, 80, 100, 400, 1000, 4321, 10000]))
        if r.random() < 0.2:
            sw.append("/ForceRec709Input")
    elif profile in ("b1audio", "b2audio"):
        w, h = 2 * (max(8, w) // 2), 2 * (max(8, h) // 2)
        info.update(w=w, h=h)
        rate = r.choice([8000, 11025, 16000, 22050, 32000, 44100, 48000])
        ch = r.choice([1, 2])
        dur = n * fps[1] / fps[0] * r.choice([1, 1, 1, 0.5, 1.5])
        pcm = make_pcm(rng, rate, ch, max(1, int(rate * dur)))
        info.update(rate=rate, ch=ch, samples=len(pcm))
        inp = os.path.join(d, "in.avi")
        write_avi(inp, make_planes(rng, kind, w, h, n), w, h, fps, pcm, rate)
        sw += rate_switches(r, w, h)
        if r.random() < 0.6:
            sw.append("/SoundCompress%d" % r.randint(0, 6))
        if r.random() < 0.2:
            sw.append("/OutputSndRate%d" % r.choice([11025, 22050, 32000, 44100, 48000]))
        if r.random() < 0.15:
            sw.append("/AudioStartOffset%s" % r.choice(["-50", "50", "7.3", "-120.5"]))
        if r.random() < 0.15:
            sw.append(r.choice(["/NormalizePeak", "/NormalizePeak3", "/NormalizeLoudness",
                                "/NormalizeLoudness23"]))
        if not b1 and r.random() < 0.3:
            sw.append(r.choice(["/BinkAudio1Deprecated", "/BinkAudio11Deprecated"]))
    elif profile in ("b1sound", "b2sound", "b1wav", "b2wav"):
        # Every sample format, channel count and odd rate, with the track switches.
        rate = r.choice([8000, 11025, 22050, 32000, 44100, 48000, r.randint(4000, 100000)])
        ch = r.choice([1, 2, 2, 3, 4, 5, 6, 6, 7, 8, 8])
        fmt = r.choice(FORMATS)
        info.update(rate=rate, ch=ch, fmt="%d/%d" % fmt)
        if profile.endswith("wav"):
            nsamp = r.choice([0, 1, 2, 100, r.randint(1, rate), r.randint(1, rate), r.randint(1, 3 * rate)])
            pcm = make_pcm(rng, rate, ch, nsamp)
            inp = os.path.join(d, "in.wav")
            write_wav(inp, encode_samples(pcm, fmt, rng), fmt, ch, rate, r.random() < 0.3,
                      r.choice([b"", b"", b"LIST\x03\0\0\0abc\0", b"fact\x04\0\0\0\0\0\0\0"]))
            fps, n = (15, 1), nsamp * 15 // rate + 1
            info.update(n=n, fps="15/1")
        else:
            w, h = 2 * (max(8, w) // 2), 2 * (max(8, h) // 2)
            info.update(w=w, h=h)
            pcm = make_pcm(rng, rate, ch, max(1, int(rate * n * fps[1] / fps[0] * r.choice([1, 1, 0.3, 1.7]))))
            inp = os.path.join(d, "in.avi")
            write_avi(inp, make_planes(rng, kind, w, h, n), w, h, fps, pcm, rate, fmt, rng)
        info["samples"] = len(pcm)
        sw += rate_switches(r, w, h)
        if r.random() < 0.4:
            sw.append("/SoundCompress%d" % r.choice([0, 1, 2, 3, 5, 6, 7, 9, 15, 40, 99, -1]))
        if r.random() < 0.3:
            sw.append("/OutputSndRate%d" % r.choice([8000, 11025, 22050, 44100, 48000, r.randint(3000, 96000)]))
        if r.random() < 0.3:
            sw.append("/InputTrack%d" % r.randint(0, ch))
        if r.random() < 0.2:
            sw.append("/TrackID%d" % r.choice([1, 7, 100000]))
        if r.random() < 0.15:
            sw.append("/AudioStartOffset%s" % r.choice(["-50", "50", "7.3", "-120.5", "5000"]))
        if r.random() < 0.3:
            sw.append(r.choice(["/NormalizePeak", "/NormalizePeak3", "/NormalizePeak0", "/NormalizeLoudness",
                                "/NormalizeLoudness23", "/NormalizeLoudness9"]))
        if not b1 and r.random() < 0.3:
            sw.append(r.choice(["/BinkAudio1Deprecated", "/BinkAudio11Deprecated"]))
        if n > 1 and r.random() < 0.3:
            a, b = sorted((r.randint(1, n), r.randint(1, n)))
            sw.append(r.choice(["/Include(%d-%d)" % (a, b), "/Include(%d)" % a, "/Include(%d;1)" % b,
                                "/Include(t%.3f-t%.3f)" % (a * fps[1] / fps[0], (b + 0.4) * fps[1] / fps[0])]))
        if r.random() < 0.15:
            sw.append(r.choice(["/ForceFrameRate24", "/ForceFrameRate30000;1001", "/AdjustFrameRate10",
                                "/AdjustFrameRate60"]))
    elif profile in ("b1filter", "b2filter", "exrfilter"):
        n = min(n, 5)
        info["n"] = n
        if profile == "exrfilter":
            peak = r.choice([1.0, 4.0, 60.0, 125.0, 400.0])
            for i, planes in enumerate(make_planes(rng, kind, w, h, n, 3)):
                write_exr(os.path.join(d, "f%03d.exr" % i), linear(planes, peak), rng, 0)
            inp = os.path.join(d, "f???.exr*0-%d" % (n - 1))
            sw = ["/Bink2", "/NoAlphaWarn"] + r.choice([[], ["/Bink2HDR"]])
        else:
            inp = write_png_seq(d, make_planes(rng, kind, w, h, n), False)
        sw.append("/DataRateByQuality%s" % r.choice(["0.2", "0.5", "1.0"]))
        pool = ["/Denoise", "/Denoise0.1,3", "/Denoise0.02,1", "/TemporalDenoise", "/TemporalDenoise0.1",
                "/Smooth20", "/Smooth75.5", "/Deinterlace1", "/Deinterlace2", "/Deinterlace9", "/Deinterlace10",
                "/Saturation0.5", "/Saturation1.7", "/Contrast0.1", "/BlackClamp0.1", "/Brightness1.5",
                "/Brightness0,1", "/Gamma0.7", "/Gamma1.8", "/FlipH", "/FlipV", "/RotateLeft", "/RotateRight",
                "/Pad%d,%d" % (w + r.randint(0, 40), h + r.randint(0, 40)),
                "/Crop%d,%d,%d,%d" % (r.randint(0, 5), r.randint(0, 5), max(8, w - 9), max(8, h - 7)),
                "/Scale%d,%d" % (pick_dim(r, top), pick_dim(r, top)),
                "/PointScale%d,%d" % (pick_dim(r, top), pick_dim(r, top))]
        sw += r.sample(pool, r.choice([1, 1, 2, 3]))
    else:
        raise SystemExit("unknown profile " + profile)
    info["switches"] = sw
    return inp, sw, info


PROFILES = ["b1", "b2", "b1alpha", "b2alpha", "b2hdrpng", "b2hdrexr", "b2sdrexr",
            "b1audio", "b2audio", "b1sound", "b2sound", "b1wav", "b2wav", "b1filter", "b2filter", "exrfilter",
            "picture", "list", "scale", "alphaseq", "avi", "rate", "bink", "binkhdr", "binkodd", "binkcut",
            "listcut", "mix", "mixcut", "mixbink", "damaged", "exr", "switches", "smacker", "mov", "limits", "mixlimits",
            "y4m", "aviodd", "wavodd", "nansound", "large"]


def winpath(p):
    return "Z:" + p.replace("/", "\\")


def mixed_sound(inp, info):
    """The sound file of a mix case, "-" if it removes a track, None for other cases."""
    mix = info.get("mix")
    return mix if mix in (None, "-") else os.path.join(os.path.dirname(inp), mix)


def output_extension(inp, sw, info):
    return os.path.splitext(inp)[1] if "mix" in info else ".bik" if "/Bink1" in sw else ".bk2"


def our_command(encoder, inp, out, sw, info):
    sound = mixed_sound(inp, info)
    return [encoder, inp, out] + (["--mix", sound] if sound else []) + map_switches(sw)


def run_rad(exe, inp, out, sw, info, timeout):
    # RAD registers its file types at every start. The menu builders that Wine starts
    # for that pile up over many runs until the Wine server hangs. Without the debugger,
    # RAD ends when it crashes.
    env = dict(os.environ, WINEDEBUG="-all", WINEDLLOVERRIDES="winemenubuilder.exe,winedbg.exe=d")
    sound = mixed_sound(inp, info)
    files = [winpath(inp)] + ([sound if sound == "-" else winpath(sound)] if sound else []) + [winpath(out)]
    sw = [part for s in sw for part in s.split(" ")]  # Wine puts quotes around arguments with spaces
    try:
        subprocess.run([os.environ.get("RAD_WINE", "wine"), exe, "BinkMix" if sound else "Bink"] + files + sw +
                       ["/Overwrite", "/AutoClose"],
                       env=env, stdin=subprocess.DEVNULL,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=timeout)
    except subprocess.TimeoutExpired:
        return False
    return True


def run_case(job):
    profile, seed, a = job
    d = os.path.join(a.work, profile, "%06d" % seed)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    inp, sw, info = build_case(profile, seed, d, a.top, a.max_frames, a.encoder)
    ext = output_extension(inp, sw, info)
    ref, our = os.path.join(d, "rad" + ext), os.path.join(d, "our" + ext)
    # RAD's message boxes sometimes stay open despite /AutoClose.
    finished = any(run_rad(os.environ["RAD_EXE"], inp, ref, sw, info, a.timeout) for _ in range(3))
    res = dict(profile=profile, seed=seed, input=input_hash(inp, mixed_sound(inp, info)), **info)
    refused = not os.path.exists(ref) or os.path.getsize(ref) == 0
    try:
        p = subprocess.run(our_command(a.encoder, inp, our, sw, info), stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=a.timeout)
        err = p.stdout.decode("latin1")[-200:] if p.returncode else ""
    except subprocess.TimeoutExpired:
        p, err = None, "timeout"
    if refused:
        res["outcome"] = "rejected" if p and p.returncode else "onlyours" if finished else "timeout"
        if p and p.returncode < 0:
            res.update(outcome="ours", err="signal %d" % -p.returncode)
        return res
    if p is None or p.returncode or not os.path.exists(our):
        res.update(outcome="ours", err=err)
        return res
    x, y = open(ref, "rb").read(), open(our, "rb").read()
    if x == y:
        res["outcome"] = "ok"
        res["sha256"] = hashlib.sha256(x).hexdigest()
        if not a.keep:
            shutil.rmtree(d, ignore_errors=True)
        return res
    is_stale = b"what its memory happens to hold" in p.stdout or b"changes from run to run" in p.stdout
    res.update(outcome="stale" if is_stale else "diff", rad_size=len(x), our_size=len(y))
    res["first"] = next((i for i, (p1, p2) in enumerate(zip(x, y)) if p1 != p2), min(len(x), len(y)))
    res["frame"] = first_frame_diff(x, y)
    if os.environ.get("RAD_ZERO_EXE"):
        zero = os.path.join(d, "zero" + ext)
        finished = run_rad(os.environ["RAD_ZERO_EXE"], inp, zero, sw, info, a.timeout)
        if os.path.exists(zero) and open(zero, "rb").read() == y:
            res["outcome"] = "heap"
            res["sha256"] = hashlib.sha256(y).hexdigest()
        elif not finished:
            res.update(outcome="timeout", err="only with zeroed memory")
    return res


def input_hash(inp, sound=None):
    """Hash of the generated input files."""
    if sound not in (None, "-"):
        return hashlib.sha256((input_hash(inp) + input_hash(sound)).encode()).hexdigest()
    h = hashlib.sha256()
    if inp.endswith(".lst"):  # the names in the file hold the directory
        directory = os.path.dirname(inp)
        with open(inp, newline="") as f:
            h.update(f.read().replace(winpath(directory), "").encode())
        files = [os.path.join(directory, name) for name in sorted(os.listdir(directory))
                 if name.startswith("f")]
    else:
        files = sorted(glob.glob(inp.split("*")[0])) if "*" in inp else [inp]
    for path in files:
        with open(path, "rb") as f:
            data = f.read()
        h.update(data.replace(winpath(os.path.dirname(path)).encode(), b"") if path.endswith(".lst") else data)
    return h.hexdigest()


def check_case(job):
    """Compares our output for a recorded case with the hash of RAD's."""
    case, a = job
    with tempfile.TemporaryDirectory(prefix="rad-check-") as d:
        inp, sw, info = build_case(case["profile"], case["seed"], d, case["top"], case["max_frames"], a.encoder)
        if input_hash(inp, mixed_sound(inp, info)) != case["input"]:
            return case, "the generator made a different input"
        if case.get("switches", sw) != sw:
            return case, "the generator chose different switches"
        out = os.path.join(d, "our" + output_extension(inp, sw, info))
        p = subprocess.run(our_command(a.encoder, inp, out, sw, info), stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if case["sha256"] is None:
            return case, None if p.returncode > 0 else "RAD refuses this case, exit code %d" % p.returncode
        if p.returncode or not os.path.exists(out):
            return case, "failed: " + p.stdout.decode("latin1")[-200:]
        with open(out, "rb") as f:
            same = hashlib.sha256(f.read()).hexdigest() == case["sha256"]
        return case, None if same else "differs from RAD"


def check(a):
    with open(a.check) as f:
        cases = json.load(f)["cases"]
    bad = 0
    with cf.ProcessPoolExecutor(a.jobs) as ex:
        for case, problem in ex.map(check_case, [(c, a) for c in cases]):
            if problem:
                bad += 1
                print(case["profile"], case["seed"], problem, flush=True)
    print("SUMMARY ok=%d total=%d (RAD refuses %d; %d are compared with RAD's file for zeroed memory)" % (
        len(cases) - bad, len(cases), sum(c["sha256"] is None for c in cases), sum("zeroed_memory" in c for c in cases)))
    return 1 if bad else 0


def record(path, results, a):
    """Adds the cases with a known result to the file: RAD's hash, null where both encoders
    refuse the case, and for outcome "heap" the hash of RAD's file with zeroed memory."""
    data = {"reference": "RAD's Bink encoder", "cases": []}
    if os.path.exists(path):
        with open(path) as f:
            data = json.load(f)
    known = {(c["profile"], c["seed"], c["top"], c["max_frames"]): c for c in data["cases"]}
    for r in results:
        if r["outcome"] in ("ok", "heap", "rejected"):
            case = {"profile": r["profile"], "seed": r["seed"], "top": a.top, "max_frames": a.max_frames,
                    "switches": r["switches"], "input": r["input"], "sha256": r.get("sha256")}
            if r["outcome"] == "heap": case["zeroed_memory"] = True
            known[r["profile"], r["seed"], a.top, a.max_frames] = case
    data["cases"] = [known[k] for k in sorted(known)]
    with open(path, "w") as f:
        f.write('{"reference": %s, "cases": [\n%s\n]}\n' % (
            json.dumps(data["reference"]), ",\n".join(json.dumps(c) for c in data["cases"])))


def first_frame_diff(x, y):
    """Index of the first differing frame, -1 if only header/table bytes differ."""
    def frames(b):
        n, flags, ntrk = (struct.unpack_from("<I", b, o)[0] for o in (8, 36, 40))
        # KB2i.. and BIKk carry an extended header: N dwords, a 4-byte trailer
        # and the optional HDR / custom colour-space block.
        ext = 0
        if b[:3] == b"KB2" or b[:4] == b"BIKk":
            ext = 4 * (flags >> 24) + 4 + (12 if flags & HDR_FLAG else 0)
        pos = 44 + ext + 12 * ntrk
        off = [v & ~1 for v in struct.unpack_from("<%dI" % n, b, pos)] + [len(b)]
        return [b[off[i]:off[i + 1]] for i in range(n)] if off == sorted(off) else None
    fx, fy = frames(x), frames(y)
    if fx is None or fy is None:
        return None
    if len(fx) != len(fy):
        return "count %d/%d" % (len(fx), len(fy))
    return next((i for i, (p, q) in enumerate(zip(fx, fy)) if p != q), -1)


def parse_seeds(s):
    out = []
    for part in s.split(","):
        lo, _, hi = part.partition("-")
        out += range(int(lo), int(hi or lo) + 1)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--profile", default="all", help="comma list of: " + ", ".join(PROFILES))
    ap.add_argument("--seeds", default="0-49")
    ap.add_argument("--jobs", type=int, default=16)
    ap.add_argument("--work", help="scratch directory for inputs and outputs")
    ap.add_argument("--encoder", default=os.path.join(REPO, "build", "bink2_encode"))
    ap.add_argument("--report", default=None)
    ap.add_argument("--timeout", type=int, default=30, help="seconds for one run of an encoder")
    ap.add_argument("--record", help="add the passing cases to this file")
    ap.add_argument("--check", help="check the cases of this file without RAD")
    ap.add_argument("--top", type=int, default=160, help="largest width/height")
    ap.add_argument("--max-frames", type=int, default=24)
    ap.add_argument("--keep", action="store_true", help="keep files of passing cases")
    a = ap.parse_args()
    a.encoder = os.path.abspath(a.encoder)
    if a.check:
        return check(a)
    if not a.work:
        raise SystemExit("--work is needed")
    a.work = os.path.abspath(a.work)
    if "RAD_EXE" not in os.environ:
        raise SystemExit("set RAD_EXE to the reference encoder")
    profs = PROFILES if a.profile == "all" else a.profile.split(",")
    jobs = [(p, s, a) for p in profs for s in parse_seeds(a.seeds)]
    results = []
    with cf.ProcessPoolExecutor(a.jobs) as ex:
        for res in ex.map(run_case, jobs):
            results.append(res)
            if res["outcome"] not in ("ok", "rejected"):
                print(json.dumps(res), flush=True)
    if a.record:
        record(a.record, results, a)
    if a.report:
        json.dump(results, open(a.report, "w"), indent=1)
    bad = 0
    for p in profs:
        c = collections.Counter(r["outcome"] for r in results if r["profile"] == p)
        bad += c["diff"] + c["ours"] + c["onlyours"]
        print("%-10s %s" % (p, dict(c)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
