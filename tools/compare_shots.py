#!/usr/bin/env python3
"""Compare a draw distance sweep's shots (tools/scene.py sweep).

The sweep shoots each factor k right after a shot at the first factor
(`<prefix>_h<h>_x<k>ref.png`, then `<prefix>_h<h>_x<k>.png`), so the pair
differs by the factor and a few seconds of the scene's own motion: grass
and trees swaying, water, cloud shadows, the day's light, and the ink
outlines' wavering. Two shots at the first factor the same time apart
(`..x<first>a`, `..x<first>b`) give that motion alone, the noise floor.

For each heading and factor: the share of pixels that changed between the
pair (any channel by more than --threshold), over the frame and in its top,
middle and bottom thirds, next to the floor; changes well above the floor
are objects the factor added (or took away). Writes a contact sheet per
heading: each pair side by side with their difference (white = changed).

    .venv/Scripts/python tools/compare_shots.py SHOTS_DIR [--prefix sweep]
        [--threshold 24] [--out DIR]

Needs numpy and Pillow (a dev tool, not the suite's).
"""
import argparse
import glob
import os
import re
import sys

import numpy as np
from PIL import Image, ImageDraw


def load(path):
    return np.asarray(Image.open(path).convert("RGB"), dtype=np.int16)


def changed(a, b, threshold):
    return np.abs(a - b).max(axis=2) > threshold


def bands(mask):
    h = mask.shape[0]
    return [100.0 * t.mean() for t in (mask[:h // 3], mask[h // 3:2 * h // 3], mask[2 * h // 3:])]


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("shots")
    ap.add_argument("--prefix", default="sweep")
    ap.add_argument("--threshold", type=int, default=24)
    ap.add_argument("--out", help="where the sheets go (default: the shots folder)")
    args = ap.parse_args()
    out = args.out or args.shots
    pat = re.compile(re.escape(args.prefix) + r"_h(\d+)_x(\d+)(ref|a|b)?\.png$")
    shots = {}
    for path in glob.glob(os.path.join(args.shots, args.prefix + "_h*_x*.png")):
        m = pat.search(os.path.basename(path))
        if m:
            shots.setdefault(int(m.group(1)), {})[(int(m.group(2)), m.group(3) or "")] = path
    if not shots:
        sys.exit("no %s_h*_x*.png in %s" % (args.prefix, args.shots))
    for h in sorted(shots):
        row = shots[h]
        pairs = []
        floor = None
        noise = [k for (k, tag) in row if tag == "a" and (k, "b") in row]
        if noise:
            k = noise[0]
            a, b = load(row[(k, "a")]), load(row[(k, "b")])
            m = changed(a, b, args.threshold)
            floor = 100.0 * m.mean()
            pairs.append(("x%d, x%d again" % (k, k), a, b, m))
        print("heading %d:" % h)
        if floor is not None:
            t, mid, bot = bands(pairs[0][3])
            print("  x%d vs x%d   %5.2f%% changed (top %5.2f, middle %5.2f, bottom %5.2f): the "
                  "floor" % (noise[0], noise[0], floor, t, mid, bot))
        for k in sorted(k for (k, tag) in row if tag == "" and (k, "ref") in row):
            a, b = load(row[(k, "ref")]), load(row[(k, "")])
            m = changed(a, b, args.threshold)
            pct = 100.0 * m.mean()
            t, mid, bot = bands(m)
            over = "" if floor is None else ", %+.2f over the floor" % (pct - floor)
            print("  x%d vs x1   %5.2f%% changed (top %5.2f, middle %5.2f, bottom %5.2f)%s" % (
                k, pct, t, mid, bot, over))
            pairs.append(("x1 then x%d" % k, a, b, m))
        if not pairs:
            print("  no pairs")
            continue
        tw, th = pairs[0][1].shape[1] // 2, pairs[0][1].shape[0] // 2
        sheet = Image.new("RGB", (3 * tw, th * len(pairs)), (0, 0, 0))
        draw = ImageDraw.Draw(sheet)
        for r, (label, a, b, m) in enumerate(pairs):
            sheet.paste(Image.fromarray(a.astype(np.uint8)).resize((tw, th)), (0, r * th))
            sheet.paste(Image.fromarray(b.astype(np.uint8)).resize((tw, th)), (tw, r * th))
            sheet.paste(Image.fromarray((m * 255).astype(np.uint8)).convert("RGB").resize(
                (tw, th)), (2 * tw, r * th))
            draw.text((6, r * th + 4), label, fill=(255, 255, 0))
        path = os.path.join(out, "%s_h%d_sheet.png" % (args.prefix, h))
        sheet.save(path)
        print("  sheet: %s" % path)


if __name__ == "__main__":
    main()
