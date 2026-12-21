#!/usr/bin/env python3
"""Run the audio calls offline (src/audio_runtime.h, src/audio_resampler.h).

tools/test_audio.cpp maps the game's main.dll without starting it, installs
the patch's calls on that copy through their own layout checks and runs the
game's functions around them.

1. The resampler, through criAsrVoiceInt_ReadSamples: CRI's state, the inputs
   it takes and the outputs it gives stay the stock ones at 16 rates, 1 to 8
   channels and packets cut at random; the sinc's output does not depend on
   the cuts, a reset, memory used for a second voice, a pitch change or being
   switched on in mid-play; nothing is read outside a block.
2. The layered music fades, through cBgm_UpdateMode2 and cBgm_UpdateMode6: a
   fade takes its shipped time at 30 to 1000 fps, even or uneven; with a whole
   tick a frame, and switched off, the levels are the stock ones.
3. The pitch sent at a sound's start and the gallery's streams sent to the
   music archive, by their arguments.
4. Tones (here, with numpy): the level and the images of 8 to 32 kHz tones
   played at 48 kHz, for the shipped interpolation and the sinc.

    .venv/Scripts/python tools/verify_audio.py
    --break NAME  builds a copy of the source with one fault, and must FAIL
"""
import argparse
import os
import subprocess
import sys
import tempfile

import numpy as np

from gamedir import GAME

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.normpath(os.path.join(HERE, "..", "src"))
OUT = 48000

BREAKS = {  # file, what it replaces, with what
    # a voice's samples trusted whatever CRI's state says
    "stale": ("audio_resampler.h", "bool same = !fresh && v->channels == channels && v->pos == cri[2];",
              "bool same = v->channels == channels; if (same) return;"),
    # the block CRI plays from its own samples, with no new input
    "empty": ("audio_resampler.h", "channels > kChannels || count >", "channels > kChannels || !count || count >"),
    # taps one sample later: they need input that is not there yet
    "late": ("audio_resampler.h", "constexpr int kBack = 14;", "constexpr int kBack = 13;"),
    # no low-pass: what the images and the kernel's shape depend on
    "window": ("audio_resampler.h", "kBeta = 6.0", "kBeta = 0.0"),
    "perframe": ("audio_runtime.h", "std::clamp(constPoolScale(), 0.f, 4.f)",
                 "std::clamp(constPoolScale() + 4.f, 0.f, 1.f)"),
    "order": ("audio_runtime.h", "if (adx && pitch)", "if (adx && pitch > 0)"),
    "gallery": ("audio_runtime.h", "awb == handles[2] && handles[0]", "handles[0]"),
}


def build(folder, brk):
    """test_audio.exe built from src, or from a copy with one fault."""
    include = SRC
    if brk:
        include = folder
        for name in ("audio_runtime.h", "audio_resampler.h", "gallery_music.h"):
            text = open(os.path.join(SRC, name), encoding="utf-8").read()
            if name == BREAKS[brk][0]:
                if text.count(BREAKS[brk][1]) != 1:
                    print("--break %s: the line to break was not found" % brk)
                    sys.exit(0)  # a break has to fail in the checks, not here
                text = text.replace(BREAKS[brk][1], BREAKS[brk][2])
            open(os.path.join(folder, name), "w", encoding="utf-8").write(text)
    exe = os.path.join(folder, "test_audio.exe")
    r = subprocess.run(["clang++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-I", include,
                        "-o", exe, os.path.join(HERE, "test_audio.cpp")],
                       capture_output=True, text=True)
    if r.returncode:
        print(r.stderr + "\ntools/test_audio.cpp does not build")
        sys.exit(0 if brk else 1)
    return exe


def play(exe, folder, x, rate, cents=0, split=0):
    """x at `rate` through the game's voice: (shipped, sinc) at 48 kHz."""
    path, out = os.path.join(folder, "in.f32"), os.path.join(folder, "out")
    np.asarray(x, dtype="<f4").tofile(path)
    subprocess.run([exe, os.path.join(GAME, "main.dll"), "render", path, str(rate), str(split),
                    str(cents), out], check=True, capture_output=True)
    return [np.fromfile(out + s, dtype="<f4").astype(float) for s in (".linear.f32", ".sinc.f32")]


def level(y, freq):
    """The amplitude of the part of y at freq, in dB."""
    n = len(y)
    w = np.blackman(n)
    c = np.dot(y * w, np.exp(-2j * np.pi * freq / OUT * np.arange(n))) / w.sum() * 2
    return 20 * np.log10(abs(c) + 1e-12)


def tones(exe, folder):
    """Level of a tone and its strongest image, against the limits for the sinc."""
    print("\ntones at 48 kHz: the level lost, and the strongest image (dB)")
    print("  %8s %7s   %16s   %16s" % ("rate", "tone", "shipped", "sinc"))
    bad = 0
    for rate in (8000, 12000, 16000, 24000, 32000):
        real = int(rate * 4096 / OUT) * OUT / 4096  # CRI's ratio has 12 bits after the point
        for part, lost, image in ((0.05, 0.1, -58), (0.2, 0.1, -58), (0.3, 0.1, -55), (0.4, 0.5, -50)):
            f = part * real
            x = np.sin(2 * np.pi * part * np.arange(rate * 2))
            at = [i for i in (k * real + s * f for k in range(1, 4) for s in (-1, 1)) if i < OUT / 2]
            got = []
            for y in play(exe, folder, x, rate):
                y = y[4800:4800 + OUT]
                got.append((level(y, f), max([level(y, i) for i in at], default=-999)))
            ok = abs(got[1][0]) <= lost and got[1][1] <= image
            bad += not ok
            print("  %5d Hz %5.0f Hz   %6.2f  %8s   %6.2f  %8s  %s"
                  % ((rate, f) + tuple(v for g in got for v in (g[0], "%.1f" % g[1] if at else "none"))
                     + ("ok" if ok else "FAIL",)))
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--break", dest="brk", choices=sorted(BREAKS), default=None)
    args = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix="okami_audio_") as folder:
        exe = build(folder, args.brk)
        r = subprocess.run([exe, os.path.join(GAME, "main.dll"), "check"], capture_output=True, text=True)
        print(r.stdout)
        bad = (r.returncode != 0) + tones(exe, folder)
    print("\n%s%s" % ("FAIL" if bad else "OK", " (--break %s)" % args.brk if args.brk else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
