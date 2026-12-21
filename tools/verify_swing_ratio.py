#!/usr/bin/env python3
"""The swing bones' variable-step Verlet, as a model: why vratio multiplies the stored velocity.

1BA350's recurrence in 2D (the model verify_world_anims.check_swing uses): v is the
displacement of the last frame, x += v, then v = (x - x_old) * f^s. With one s that is
stock's step at a finer rate. Under the frame clock s differs from frame to frame, so a v
made on a frame of share s_prev is the wrong displacement for a frame of share s_now: it needs
the factor s_now / s_prev (the pool's ratio slot, which vratio's stub applies before this
frame's gravity and wind are added).

The pendulum starts 1 rad out and swings 3 s. Compared at the same real times with a finely
stepped reference (s = 1/16): constant s, then a VRR-like schedule of s, each with and without
the ratio. With it the jittered bone must stay as near the reference as a constant step does
(+0.01 rad; +0.02 with a stalled frame in every 37), and without the ratio be no nearer
(a mild VRR jitter costs little) and, for the wide and stalled schedules, at least 3x and
0.05 rad further.

    .venv/Scripts/python tools/verify_swing_ratio.py
    --break ratio   applies s_prev / s_now (the wrong way up); the jittered cases must fail
"""
import argparse
import math
import random

L, G = 30.0, 0.4
SECONDS = 3.0


def schedule(kind, seconds, seed=1):
    """the s (stock ticks per frame) of each frame until `seconds` have passed"""
    rnd = random.Random(seed)
    out, t, k = [], 0.0, 0
    while t < seconds * 30:
        if kind == "const":
            s = 0.2
        elif kind == "vrr":      # 152 fps with the frame-time noise of a VRR display
            s = max(0.05, min(1.0, 0.2 * (1 + 0.25 * math.sin(1.7 * k) + rnd.uniform(-0.15, 0.15))))
        elif kind == "wide":     # a stuttering frame pacer: 0.1 to 0.3
            s = 0.2 * (1 + 0.5 * math.sin(2.3 * k) * (1 if k % 5 else -1))
        elif kind == "stall":    # steady, with a long frame now and then
            s = 0.2 if k % 37 else 1.0
        else:
            s = float(kind)
        out.append(s)
        t += s
        k += 1
    return out


def swing(frames, f, wind, ratio_mode):
    """the bob's angle at every stock tick (1/30 s), by linear interpolation in real time"""
    x, y = L * math.sin(1.0), -L * math.cos(1.0)
    vx = vy = 0.0
    prev = None
    t, ang = 0.0, [(0.0, 1.0)]
    for s in frames:
        if prev is not None:
            r = {"on": s / prev, "off": 1.0, "wrong": prev / s}[ratio_mode]
            vx, vy = vx * r, vy * r
        ox, oy = x, y
        vy -= s * G * s           # ts = s (the engine's time scale), x the group's s
        vx += wind * s * s
        x, y = x + vx, y + vy
        d = math.hypot(x, y)
        x, y = x * L / d, y * L / d
        k = f ** s
        vx, vy = (x - ox) * k, (y - oy) * k
        t += s
        ang.append((t, math.atan2(x, -y)))
        prev = s
    return ang


def sample(ang, t):
    lo, hi = 0, len(ang) - 1
    while hi - lo > 1:
        mid = (lo + hi) // 2
        if ang[mid][0] <= t:
            lo = mid
        else:
            hi = mid
    (t0, a0), (t1, a1) = ang[lo], ang[hi]
    return a0 if t1 == t0 else a0 + (a1 - a0) * (t - t0) / (t1 - t0)


def err(ang, ref, seconds=SECONDS):
    top = min(ang[-1][0], ref[-1][0])
    return max(abs(sample(ang, t) - sample(ref, t)) for t in range(1, min(int(top), int(seconds * 30))))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--break", dest="broken", choices=("ratio",))
    args = ap.parse_args()
    on = "wrong" if args.broken else "on"
    problems = []
    for f, wind in ((0.95, 0.0), (0.85, 0.0), (0.85, 0.05), (0.97, 0.02)):
        ref = swing(schedule("0.0625", SECONDS + 1), f, wind, "on")
        const = err(swing(schedule("const", SECONDS + 1), f, wind, "on"), ref)
        line = "f=%.2f wind=%.2f: constant s %.4f" % (f, wind, const)
        for kind, slack in (("vrr", 0.01), ("wide", 0.01), ("stall", 0.02)):
            frames = schedule(kind, SECONDS + 1)
            e_on = err(swing(frames, f, wind, on), ref)
            e_off = err(swing(frames, f, wind, "off"), ref)
            line += " | %s ratio %.4f, none %.4f" % (kind, e_on, e_off)
            if e_on > const + slack:
                problems.append("f=%.2f wind=%.2f %s: with the ratio %.4f rad from the fine "
                                "reference, a constant step is %.4f" % (f, wind, kind, e_on, const))
            if e_off < e_on - 1e-9 and not args.broken:
                problems.append("f=%.2f wind=%.2f %s: the ratio made it worse (%.4f vs %.4f)"
                                % (f, wind, kind, e_on, e_off))
            if kind != "vrr" and (e_off < 0.05 or e_off < 3 * e_on) and not args.broken:
                problems.append("f=%.2f wind=%.2f %s: without the ratio %.4f rad is not 3x and "
                                "0.05 rad worse than with it (%.4f): the test does not see it"
                                % (f, wind, kind, e_off, e_on))
        print(line)
    for p in problems:
        print("PROBLEM " + p)
    print("\n%s" % ("FAILED: %d problems" % len(problems) if problems else "swing ratio model passed"))
    return 1 if problems else 0


if __name__ == "__main__":
    raise SystemExit(main())
