#!/usr/bin/env python3
"""Run stored RAD-reference CLI oracle manifests against bink2_encode.

Each oracle directory contains manifest.json with cases naming an input path
(relative to the directory), an expected output file, and RAD switch tokens.
The encoder must reproduce each golden file byte-for-byte.

The golden files are not in the repository, goldens.sha256 has their hashes.
Where a golden file exists, it must have its hash, and a difference is located. Cases without their input are skipped; the exit
code is 77 if that leaves none.
"""
import argparse
import glob
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
GOLDENS = os.path.join(HERE, "goldens.sha256")


def read_goldens():
    """The recorded hashes by file name, in the format of sha256sum."""
    if not os.path.exists(GOLDENS):
        return {}
    with open(GOLDENS) as f:
        return {name: digest for digest, name in (line.rstrip("\n").split("  ", 1) for line in f)}


def has_input(base, name):
    if "*" in name:  # f??.png*0-5
        return bool(glob.glob(os.path.join(base, name.split("*")[0])))
    if not os.path.exists(os.path.join(base, name)):
        return False
    if not name.endswith(".lst"):
        return True
    with open(os.path.join(base, name)) as f:
        pictures = re.findall(r"^\s*\"?([^\s\"]+\.(?:png|tga|bmp|jpe?g|tiff?|exr|p[pgn]m))", f.read(), re.I | re.M)
    return all(os.path.exists(os.path.join(base, p.replace("\\", "/"))) for p in pictures)


def map_switches(switches):
    args = []
    for tok in switches:
        if tok == "/Bink1":
            args.append("--bink1")
        elif re.match(r"/V[-0-9]", tok):
            args += ["--v", tok[2:]]
        elif tok == "/Bink2":
            args.append("--bink2")
        elif tok == "/Bink1Old":
            args.append("--bink1-old")
        elif tok == "/NoVAQ":
            args.append("--no-vaq")
        elif tok == "/LightVAQ":
            args.append("--light-vaq")
        elif tok == "/HeavyVAQ":
            args.append("--heavy-vaq")
        elif tok.startswith("/DataRateByQuality"):
            args += ["--quality-value", tok[len("/DataRateByQuality"):]]
        elif tok.startswith("/DataRateByPercent"):
            args += ["--data-rate-percent", tok[len("/DataRateByPercent"):]]
        elif tok.startswith("/DataRateAutomatic"):
            args.append("--data-rate-automatic")
            suffix = tok[len("/DataRateAutomatic"):]
            if suffix:
                args.append(suffix)
        elif tok.startswith("/KeyRate"):
            args += ["--key-rate", tok[len("/KeyRate"):]]
        elif tok.startswith("/KeyFrameEvery"):
            args += ["--key-frame-every", tok[len("/KeyFrameEvery"):]]
        elif tok.startswith("/KeyFrames"):
            args += ["--key-frames", tok[len("/KeyFrames"):]]
        elif tok.startswith("/Include"):
            args += ["--include", tok[len("/Include"):]]
        elif tok.startswith("/PeakDataRateMult"):
            args += ["--peak-mult", tok[len("/PeakDataRateMult"):]]
        elif tok.startswith("/PeakDataRate"):
            args += ["--peak-rate", tok[len("/PeakDataRate"):]]
        elif tok.startswith("/DataRate"):
            args += ["--data-rate-long", tok[len("/DataRate"):]]
        elif re.match(r"/D[-+]?[0-9.]", tok):
            args += ["--data-rate", tok[2:]]
        elif re.match(r"/M[-+]?[0-9.]", tok):
            args += ["--m", tok[2:]]
        elif tok == "/Alpha":
            args.append("--alpha")
        elif tok == "/AlphaPremulIn":
            args.append("--alpha-premul-in")
        elif tok == "/AlphaPremulOut":
            args.append("--alpha-premul-out")
        elif tok == "/NoAlphaWeight":
            args.append("--no-alpha-weight")
        elif tok == "/NoAlphaWarn":
            args.append("--no-alpha-warn")
        elif tok in ("/NoSound", "/NoAudio"):
            args.append("--no-audio")
        elif tok.startswith("/Nits"):
            args += ["--nits", tok[len("/Nits"):]]
        elif tok == "/Bink2HDR":
            args.append("--bink2-hdr")
        elif tok == "/ForceRec709Input":
            args.append("--force-rec709-input")
        elif tok.startswith("/Slices"):
            args += ["--slices", tok[len("/Slices"):]]
        elif tok == "/NoDeblock":
            args.append("--no-deblock")
        elif tok == "/NoDeblockUpDown":
            args.append("--no-deblock-up-down")
        elif tok == "/NoDeblockLeftRight":
            args.append("--no-deblock-left-right")
        elif tok == "/NoAlpha":
            args.append("--no-alpha")
        elif tok == "/BinkAudio1Deprecated":
            args.append("--bink-audio-v1")
        elif tok == "/BinkAudio11Deprecated":
            args.append("--bink-audio-11")
        elif tok == "/BinkAudio2":
            args.append("--bink-audio-2")
        elif tok.startswith("/SoundCompress"):
            args += ["--sound-compress", tok[len("/SoundCompress"):]]
        elif tok.startswith("/L") and tok[2:].isdigit():
            args += ["--sound-compress", tok[2:]]
        elif tok.startswith("/AudioStartOffset"):
            args += ["--audio-start-offset", tok[len("/AudioStartOffset"):]]
        elif tok.startswith("/OutputSndRate"):
            args += ["--output-rate", tok[len("/OutputSndRate"):]]
        elif tok.startswith("/InputForceRate"):
            args += ["--input-force-rate", tok[len("/InputForceRate"):]]
        elif tok.startswith("/InputForceType"):
            args += ["--input-force-type", tok[len("/InputForceType"):]]
        elif tok.startswith("/InputSkip"):
            args += ["--input-skip", tok[len("/InputSkip"):]]
        elif tok.startswith("/NormalizeLoudness"):
            val = tok[len("/NormalizeLoudness"):]
            args += ["--normalize-loudness"] + ([val] if val else [])
        elif tok.startswith("/NormalizePeak"):
            val = tok[len("/NormalizePeak"):]
            args += ["--normalize-peak"] + ([val] if val else [])
        elif tok == "/Loop":
            args.append("--loop")
        elif tok.startswith("/StartFrame"):
            args += ["--start-frame", tok[len("/StartFrame"):]]
        elif tok.startswith("/Deinterlace"):
            args += ["--deinterlace", tok[len("/Deinterlace"):]]
        elif tok.startswith("/TemporalDenoise"):
            val = tok[len("/TemporalDenoise"):]
            args += ["--temporal-denoise"] + ([val] if val else [])
        elif tok.startswith("/Denoise"):
            val = tok[len("/Denoise"):]
            args += ["--denoise"] + ([val] if val else [])
        elif tok.startswith("/Smooth"):
            args += ["--smooth", tok[len("/Smooth"):]]
        elif tok.startswith("/Gamma"):
            args += ["--gamma", tok[len("/Gamma"):]]
        elif tok.startswith("/BlackClamp"):
            args += ["--black-clamp", tok[len("/BlackClamp"):]]
        elif tok.startswith("/Contrast"):
            args += ["--contrast", tok[len("/Contrast"):]]
        elif tok.startswith("/Brightness"):
            args += ["--brightness", tok[len("/Brightness"):]]
        elif tok.startswith("/Saturation"):
            args += ["--saturation", tok[len("/Saturation"):]]
        elif tok.startswith("/Crop"):
            args += ["--crop", tok[len("/Crop"):]]
        elif tok.startswith("/PointScale"):
            args += ["--point-scale", tok[len("/PointScale"):]]
        elif tok.startswith("/Scale"):
            args += ["--scale", tok[len("/Scale"):]]
        elif tok.startswith("/Pad"):
            args += ["--pad", tok[len("/Pad"):]]
        elif tok == "/PointSample":
            args.append("--point-sample")
        elif m := re.match(r"/(flip|rotate)(h|v|left|right)(\(.*)?$", tok, re.I):
            args += [f"--{m[1].lower()}-{m[2].lower()}"] + ([m[3]] if m[3] else [])
        elif m := re.match(r"/([xywh])([-.0-9].*)$", tok, re.I):
            args += [f"--crop-{m[1].lower()}", m[2]]
        elif tok.startswith("/ForceFrameRate"):
            args += ["--force-frame-rate", tok[len("/ForceFrameRate"):]]
        elif tok.startswith("/AdjustFrameRate"):
            args += ["--adjust-frame-rate", tok[len("/AdjustFrameRate"):]]
        elif tok.startswith("/InputTrack"):
            args += ["--input-track", tok[len("/InputTrack"):]]
        elif tok.startswith("/TrackID"):
            args += ["--track-id", tok[len("/TrackID"):]]
        elif tok.startswith("/T") and tok[2:].isdigit():
            args += ["--track-id", tok[2:]]
        elif tok.startswith("/I(") or tok == "/I":
            args += ["--include", tok[2:]]
        elif tok.startswith("/K") and tok[2:3].isdigit():
            args += ["--key-frame-every", tok[2:]]
        elif tok.startswith("/M") and (tok[2:3].isdigit() or tok[2:3] == "."):
            args += ["--peak-mult", tok[2:]]
        elif tok.startswith("/F") and (tok[2:3].isdigit() or tok[2:3] == "."):
            args += ["--force-frame-rate", tok[2:]]
        elif tok.startswith("/A") and (tok[2:3].isdigit() or tok[2:3] == "."):
            args += ["--adjust-frame-rate", tok[2:]]
        elif tok == "/V2":
            args.append("--bink2")
        elif tok in ("/Overwrite", "/O", "/AutoClose", "/#"):
            pass
        elif tok.startswith("/CPUs"):
            args += ["--cpus", tok[len("/CPUs"):]]
        elif tok.startswith("/Text"):
            args += ["--text", tok[len("/Text"):].replace('"', '\\"')]
        else:
            raise SystemExit("Unmapped RAD switch: " + tok)
    return args


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--encoder", default=None)
    ap.add_argument("--only", default=None)
    args = ap.parse_args()

    repo = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
    encoder = args.encoder or os.path.join(repo, "build", "bink2_encode")
    if not os.path.isfile(encoder):
        raise SystemExit("Encoder not found: " + encoder)

    manifests = []
    for dirpath, _, files in os.walk(HERE):
        if "manifest.json" in files:
            mp = os.path.join(dirpath, "manifest.json")
            md = json.load(open(mp))
            cs = md.get("cases") or []
            if cs and all("output" in c and "switches" in c for c in cs):
                manifests.append((dirpath, mp))
    manifests.sort()
    total = ok = skipped = 0
    goldens = read_goldens()
    with tempfile.TemporaryDirectory(prefix="bink-oracle-") as td:
        for base, mf in manifests:
            data = json.load(open(mf))
            for case in data["cases"]:
                name = os.path.basename(case["output"])
                if args.only and args.only not in name and args.only not in os.path.basename(base):
                    continue
                raw_in = case["input"]
                if not all(has_input(base, i) for i in (raw_in, case.get("audio", raw_in))):
                    skipped += 1
                    continue
                total += 1
                inp = os.path.join(base, raw_in)
                ref = os.path.join(base, case["output"])
                golden = os.path.relpath(ref, HERE)
                out = os.path.join(td, name)
                if any(ch in raw_in for ch in "?*"):
                    cmd = [encoder, raw_in.replace("/", "\\"), out] + map_switches(case.get("switches", []))
                else:
                    cmd = [encoder, inp, out] + map_switches(case.get("switches", []))
                if "audio" in case:
                    cmd += ["--audio", os.path.join(base, case["audio"])]
                env = None
                if "text_commandline" in case:
                    env = dict(os.environ)
                    env["BINK2_RAD_COMMANDLINE"] = case["text_commandline"]
                r = subprocess.run(cmd, cwd=base, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   env=env)
                if r.returncode != 0:
                    print("FAIL", golden, r.stderr.decode()[-200:])
                    continue
                refb = open(ref, "rb").read() if os.path.exists(ref) else None
                gotb = open(out, "rb").read()
                expected = goldens.get(golden)
                if expected is None:
                    print("UNKNOWN", golden, "has no hash in", os.path.basename(GOLDENS))
                elif refb is not None and hashlib.sha256(refb).hexdigest() != expected:
                    print("GOLDEN", golden, "is not the file that RAD wrote")
                elif hashlib.sha256(gotb).hexdigest() == expected:
                    ok += 1
                elif refb is None:
                    print("DIFF", golden)
                else:
                    n = min(len(refb), len(gotb))
                    fd = next((i for i in range(n) if refb[i] != gotb[i]), n)
                    print("DIFF", golden, "ref", len(refb), "got", len(gotb), "first", fd)
    print("SUMMARY ok=%d total=%d skipped=%d" % (ok, total, skipped))
    return 77 if skipped and not total else 0 if ok == total else 1


if __name__ == "__main__":
    sys.exit(main())
