#!/usr/bin/env python3
"""Check the frame grid and the wake margin (paceNext and wakeMarginFor in
dinput8_proxy.cpp) in a built DLL.

Calls the DLL's OkamiPacingSelfTest export, which runs the grid on simulated
frames (each case a work time per frame, the waits added to a simulated clock)
and the margin on given timer-lateness samples, then checks what they did:

  * frames that fit hold the rate exactly, at 120 and at 60, with no restart
    and no wait longer than a period;
  * a PC that needs a little more than a period runs at its own rate (9 ms a
    frame at 120: at least 110 fps), not at half of it;
  * small overruns cost no time (5 to 9 ms a frame at 120: 120 fps, also with
    an odd QPC frequency);
  * a 200 ms stall restarts the grid once, and the frame after it is not held
    a period more: the stall's own gap is the only long one;
  * a grid left stale by a rate change restarts instead of waiting: no wait is
    longer than two periods;
  * the margin is the 99th percentile of the newest 128 wakes' lateness plus
    150 us, from 0.5 to 2 ms.

    .venv/Scripts/python tools/verify_pacing.py [--break old]

`--break old` runs the rules before 2026-11-26 (a restart a period ahead, no
stale check, a fixed 0.5 ms margin) and must fail.

Exits non-zero on any failure.
"""
import argparse
import ctypes
import os
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))

PERIOD_120_US = 8334   # 1/120 s, rounded up
PERIOD_60_US = 16667

# case: [(field, test, wanted, what it means)]
CASE_CHECKS = {
    "steady6": [("fps", "within", (119.95, 120.05), "6 ms frames hold 120"),
                ("restarts", "==", 0, "no restart"), ("kept", "==", 0, "none late"),
                ("long", "==", 0, "no long gap"),
                ("short", "starts", None, "a short gap only at the grid's start"),
                ("maxwait_us", "<=", PERIOD_120_US, "no wait over a period")],
    "steady9": [("fps", ">=", 110.0, "9 ms frames run at about 111, not half the rate"),
                ("stale", "==", 0, "no stale grid"), ("long", "==", 0, "no gap over a period"),
                ("maxwait_us", "<=", PERIOD_120_US, "no wait over a period")],
    "steady11": [("fps", ">=", 90.0, "11 ms frames run at about 91"),
                 ("maxwait_us", "<=", PERIOD_120_US, "no wait over a period")],
    "uniform5_9": [("fps", ">=", 119.9, "5 to 9 ms frames hold 120"),
                   ("maxwait_us", "<=", PERIOD_120_US, "no wait over a period")],
    "uniform6_10": [("fps", ">=", 117.0, "6 to 10 ms frames run at about 118"),
                    ("maxwait_us", "<=", PERIOD_120_US, "no wait over a period")],
    "stall": [("restarts", "==", 1, "one restart, at the stall"),
              ("long", "==", 1, "the stall's gap the only long one"),
              ("short", "starts", None, "one short gap per grid start, no burst"),
              ("fps", ">=", 119.5, "the stall costs only its own time")],
    "steady6_at60": [("fps", "within", (59.97, 60.03), "6 ms frames hold 60"),
                     ("restarts", "==", 0, "no restart"), ("kept", "==", 0, "none late"),
                     ("short", "starts", None, "a short gap only at the grid's start"),
                     ("maxwait_us", "<=", PERIOD_60_US, "no wait over a period")],
    "oddfreq_uniform5_9": [("fps", ">=", 119.9, "5 to 9 ms frames hold 120 at 3.58 MHz"),
                           ("maxwait_us", "<=", PERIOD_120_US, "no wait over a period")],
    "stale": [("stale", "==", 1, "the stale grid restarts once"),
              ("maxwait_us", "<=", 2 * PERIOD_60_US, "no wait over two periods")],
}
MARGIN_CHECKS = {
    "few": (500, "under 4 samples: the 0.5 ms floor"),
    "ontime": (500, "a timer 50 us late: the floor"),
    "late": (1050, "2 of 128 wakes 0.9 ms late: 0.9 + 0.15 ms"),
    "tail": (500, "one late wake in 128 is past the 99th percentile"),
    "wild": (2000, "5 ms late: the 2 ms cap"),
    "window": (500, "only the newest 128 wakes count"),
}


def parse(path):
    cases, margins = {}, {}
    with open(path) as f:
        for line in f:
            parts = line.split()
            if parts and parts[0] == "case":
                cases[parts[1]] = {k: float(v) for k, v in (p.split("=") for p in parts[2:])}
            elif parts and parts[0] == "margin":
                margins[parts[1]] = int(parts[2])
    return cases, margins


def met(value, test, wanted, row):
    if test == "within":
        return wanted[0] <= value <= wanted[1]
    if test == "starts":
        # each grid start (the first frame, a restart, a stale grid) releases
        # one frame at once, which is at most one short gap; more is a burst
        return value <= 1 + row["restarts"] + row["stale"]
    return {"==": value == wanted, "<=": value <= wanted, ">=": value >= wanted}[test]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--break", dest="brk", choices=("old",), default=None,
                    help="run the rules before 2026-11-26 (must fail)")
    args = ap.parse_args()
    work = tempfile.mkdtemp(prefix="okami_pacing_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    fn = ctypes.WinDLL(dll).OkamiPacingSelfTest
    fn.argtypes = (ctypes.c_char_p, ctypes.c_int)
    fn.restype = ctypes.c_int
    rc = fn(work.encode("mbcs"), 1 if args.brk == "old" else 0)
    if rc != 0:
        print("FAIL OkamiPacingSelfTest returned %d" % rc)
        return 1
    cases, margins = parse(os.path.join(work, "pacing.txt"))
    fails = 0
    for name, checks in CASE_CHECKS.items():
        row = cases.get(name)
        if row is None:
            print("FAIL %s: no result" % name)
            fails += 1
            continue
        print("%s: %s" % (name, " ".join("%s=%g" % kv for kv in row.items())))
        for field, test, wanted, what in checks:
            ok = met(row[field], test, wanted, row)
            fails += not ok
            shown = "1 + restarts + stale" if test == "starts" else "%s %s" % (test, wanted)
            print("  %s %s %s (%s)" % ("ok  " if ok else "FAIL", field, shown, what))
    for name, (wanted, what) in MARGIN_CHECKS.items():
        got = margins.get(name)
        ok = got == wanted
        fails += not ok
        print("%s margin %s: %s us, want %d (%s)" % ("ok  " if ok else "FAIL", name, got, wanted,
                                                    what))
    print("\n%s" % ("FAILED (%d)" % fails if fails else "pacing verified"))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
