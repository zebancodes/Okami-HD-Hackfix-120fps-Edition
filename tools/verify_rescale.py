#!/usr/bin/env python3
"""The stored per-frame velocities' rescale (rescaleObjects + waTickRatio), on a fake world vector.

A wp1c rolling, a villager partner in action 0xC (pushVec -4 s, damping 0.8^s) and decoys: a
wp1b past its states (state 2), a partner in action 0xD (its +E14 is an angle), an object of
another class, a null entry. The DLL walks them frame by frame over a jittered schedule of s,
scaling by s_now / s_prev as the per-tick hook does, and applies the game's own damping k^s each
frame. Each live velocity must then equal K * s_now * k^(the stock ticks gone since it was
written): a displacement for THIS frame, whatever the frames before were. The decoys must not
move, the partner's w stays 1.0, and exactly the three live objects are scaled.

    .venv/Scripts/python tools/verify_rescale.py
    --break none    never rescales; must fail
    --break guard   drops the state and action tests; must fail
"""
import argparse
import ctypes
import math
import os
import shutil
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import verify_swing_ratio as vsr  # noqa: E402  (the schedules)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--break", dest="broken", choices=("none", "guard"))
    args = ap.parse_args()
    work = tempfile.mkdtemp(prefix="okami_rescale_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    fn = ctypes.WinDLL(dll).OkamiRescaleSelfTest
    fn.argtypes = [ctypes.POINTER(ctypes.c_float), ctypes.c_int, ctypes.POINTER(ctypes.c_double),
                   ctypes.c_int]
    fn.restype = ctypes.c_int
    problems = []
    for kind in ("const", "vrr", "wide", "stall"):
        sched = vsr.schedule(kind, 2.0)
        n = len(sched)
        arr = (ctypes.c_float * n)(*sched)
        out = (ctypes.c_double * (8 * n))()
        rc = fn(arr, n, out, {None: 0, "none": 1, "guard": 2}[args.broken])
        if rc:
            problems.append("%s: self-test returned %d" % (kind, rc))
            continue
        gone = 0.0   # stock ticks since the velocities were written (frame 0)
        worst = 0.0
        f32 = lambda v: float(ctypes.c_float(v).value)
        for k, s in enumerate(sched):
            o = out[8 * k:8 * k + 8]
            s = f32(s)
            want = (2.0 * s * 0.94 ** gone, -1.0 * s * 0.94 ** gone, -4.0 * s * 0.8 ** gone,
                    1.0, 7.0, 0.37, 5.0, 3.0)
            for i, (a, b) in enumerate(zip(o, want)):
                tol = 2e-4 * max(abs(b), 1e-3) if i < 3 else 1e-6
                if abs(a - b) > tol:
                    problems.append("%s frame %d field %d: %.7g, wanted %.7g (s %.3f)"
                                    % (kind, k, i, a, b, s))
                    break
            else:
                worst = max(worst, abs(o[0] - want[0]) / want[0])
                gone += s
                continue
            break
        print("%-6s %3d frames, worst velocity error %.1e" % (kind, n, worst))
    for p in problems[:12]:
        print("PROBLEM " + p)
    print("\n%s" % ("FAILED: %d problems" % len(problems) if problems else "rescale passed"))
    return 1 if problems else 0


if __name__ == "__main__":
    raise SystemExit(main())
