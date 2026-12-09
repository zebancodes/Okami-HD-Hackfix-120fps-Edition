#!/usr/bin/env python3
"""Prove the scene control's screenshots offline (dinput8_proxy.cpp, shotConvert).

Calls the DLL's OkamiShotSelfTest: a 64x32 frame with a white, a BT.709 red,
a linear grey 0.18 and a black quarter, in every format a back buffer can
have (B8G8R8A8 and R8G8B8A8 sRGB, R10G10B10A2 as PQ and as sRGB, half float
as scRGB; HDR at 203 nits white), converted to 32x16 and written as PNGs,
then the same PQ frame through the real D3D11 path on a WARP device (copy,
read back) and a 4x multisampled texture cleared to white (resolve, copy,
read back). Checks:

1. every quarter comes out at its sRGB value: white 255, red (255, 0, 0),
   grey 118 (sRGB of 0.18), black 0, each within 2;
2. every PNG decodes (a stdlib decoder: no PIL in the suite), has the size
   asked for, and holds the reported values at the four quarter centres;
3. the self-test reports no failure.

    .venv/Scripts/python tools/verify_shots.py
    --break white   expects white at 250 and must FAIL
"""
import argparse
import ctypes
import os
import shutil
import struct
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

EXPECT = {"white": (255, 255, 255), "red": (255, 0, 0), "grey": (118, 118, 118),
          "black": (0, 0, 0)}
CASES = ("bgra8", "rgba8srgb", "pq", "sdr10", "scrgb", "d3d_pq", "d3d_msaa")
TOL = 2


def read_png(path):
    """(width, height, rows of RGB bytes) of an 8-bit RGB or RGBA PNG"""
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    pos, idat, ihdr = 8, b"", None
    while pos < len(data):
        n = struct.unpack(">I", data[pos:pos + 4])[0]
        typ, body = data[pos + 4:pos + 8], data[pos + 8:pos + 8 + n]
        pos += 12 + n
        if typ == b"IHDR":
            ihdr = struct.unpack(">IIBBBBB", body)
        elif typ == b"IDAT":
            idat += body
        elif typ == b"IEND":
            break
    w, h, depth, ctype, _comp, _filt, inter = ihdr
    if depth != 8 or ctype not in (2, 6) or inter:
        raise ValueError("depth %d colour type %d interlace %d not handled" % (depth, ctype, inter))
    bpp = 3 if ctype == 2 else 4
    raw = zlib.decompress(idat)
    stride = w * bpp
    rows, prev, i = [], bytearray(stride), 0
    for _y in range(h):
        f = raw[i]
        line = bytearray(raw[i + 1:i + 1 + stride])
        i += 1 + stride
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1:
                line[x] = (line[x] + a) & 255
            elif f == 2:
                line[x] = (line[x] + b) & 255
            elif f == 3:
                line[x] = (line[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(bytes(line) if bpp == 3 else
                    bytes(v for k in range(w) for v in line[4 * k:4 * k + 3]))
        prev = line
    return w, h, rows


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--break", dest="broken", choices=("white",))
    args = ap.parse_args()
    expect = dict(EXPECT)
    if args.broken == "white":
        expect["white"] = (250, 250, 250)
    work = tempfile.mkdtemp(prefix="okami_shots_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    fn = ctypes.WinDLL(dll).OkamiShotSelfTest
    fn.argtypes, fn.restype = [ctypes.c_char_p], ctypes.c_int
    rc = fn(work.encode("mbcs"))
    rep = open(os.path.join(work, "report.txt")).read().splitlines()
    problems = [ln for ln in rep if ln.startswith("FAIL")]
    if rc:
        problems.append("the self-test returned %d" % rc)

    # 1. the values
    got = {}
    for ln in rep:
        parts = ln.split()
        if parts[:1] == ["convert"] and len(parts) == 6:
            case, quarter = parts[1], parts[2]
            rgb = tuple(int(v) for v in parts[3:6])
            got.setdefault(case, {})[quarter] = rgb
            want = expect[quarter]
            if any(abs(g - w) > TOL for g, w in zip(rgb, want)):
                problems.append("%s %s is %s, want %s" % (case, quarter, rgb, want))
    for case in CASES:
        if case not in got:
            problems.append("%s: no values reported" % case)
    print("1. values: %d cases, %d quarters, each within %d of its sRGB value" % (
        len(got), sum(len(v) for v in got.values()), TOL))

    # 2. the PNGs
    dw, dh = 32, 16
    centres = {"white": (dw // 4, dh // 4), "red": (dw * 3 // 4, dh // 4),
               "grey": (dw // 4, dh * 3 // 4), "black": (dw * 3 // 4, dh * 3 // 4)}
    decoded = 0
    for case in CASES:
        path = os.path.join(work, case + ".png")
        if not os.path.exists(path):
            problems.append("%s.png was not written" % case)
            continue
        try:
            w, h, rows = read_png(path)
        except (ValueError, zlib.error) as e:
            problems.append("%s.png: %s" % (case, e))
            continue
        decoded += 1
        if (w, h) != (dw, dh):
            problems.append("%s.png is %dx%d, want %dx%d" % (case, w, h, dw, dh))
            continue
        for quarter, rgb in got.get(case, {}).items():
            x, y = centres[quarter] if case != "d3d_msaa" else centres["white"]
            px = tuple(rows[y][3 * x:3 * x + 3])
            if px != rgb:
                problems.append("%s.png at %s holds %s, the report says %s" % (case, quarter, px,
                                                                               rgb))
    print("2. PNGs: %d of %d decoded at %dx%d, the reported values in place" % (
        decoded, len(CASES), dw, dh))
    print("3. self-test: %s" % (rep[-1] if rep else "no report"))

    for p in problems[:20]:
        print("   PROBLEM " + p)
    print("\n%s" % ("FAILED: %d problems" % len(problems) if problems else "shots verified"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
