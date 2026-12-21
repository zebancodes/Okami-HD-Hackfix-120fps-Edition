"""Check the variable frame clock and limiter on synthetic QPC ticks.

The mode stream (ticks60, lastTicks60, sMode60, virtualFcMode60) is modelled
apart: in a 30 Hz context every 60 Hz end counts (two a frame below 60 fps)
and its share is min(dt * 60, 2); in a 60 Hz one it is the 60 Hz stream. Two
more checks: while every frame of a run has been at most 1/60 s, the mode
stream is the 60 Hz stream bit for bit (the DLL's own printed values); and in a
30 Hz context it never falls behind the 30 Hz stream (virtualFcMode60 is twice
virtualFc30, or one less). --break mode puts the mode stream on the 60 Hz
stream in every context and must fail.
"""

import argparse
import ctypes
import math
from fractions import Fraction
from pathlib import Path
import shutil
import tempfile


ROOT = Path(__file__).resolve().parent.parent
CONSTANT_RATES = {
    "const_30_off": 30, "const_30_on": 30, "const_60_m2": 60, "const_60_m1": 60,
    "const_120_m2": 120, "const_120_m1": 120, "const_144": 144, "const_165": 165,
    "const_240": 240, "const_45_m2": 45, "const_40_m2": 40,
}
SAMPLE_COUNTS = {name: hz + 1 for name, hz in CONSTANT_RATES.items()}
SAMPLE_COUNTS.update(vrr_jitter=129, stutter=97, stall_clamp=4, toggle_dedup_mode=10,
                     vrr_low=97, mixed_ctx_low=97)
# only the 30 Hz context throughout: the mode stream keeps the 30 Hz stream's time
MODE2_ONLY = {"const_30_on", "const_60_m2", "const_120_m2", "const_144", "const_165",
              "const_240", "const_45_m2", "const_40_m2", "stutter", "vrr_low"}
LOOSE_CAPS = {0: 1000, 30: 45, 60: 90, 120: 180, 144: 216, 165: 247, 240: 360, 1000: 1500}
FIELDS = (
    "dt s30 s60 sCtx invSCtx pulse30 pulse60 pulseCtx pulseHalfCtx "
    "virtualFc30 virtualFc60 virtualFcCtx stockMode accum30 accum60 "
    "lastQpc lastFrameCount initialized wasActive halfToggle "
    "last30 last60 lastCtx due60 ends60 ticks60 lastTicks60 sMode60 virtualFcMode60"
).split()
FLOAT_FIELDS = {"dt", "s30", "s60", "sCtx", "invSCtx", "accum30", "accum60", "sMode60"}
HALF = Fraction(1, 2)


class ClockReference:
    """One exact accumulator in stock (30 Hz) ticks; its halves are the 60 Hz
    ticks. The frame a tick ends on is its last; the next frame is the next
    tick's first (the pulse). A 60 Hz end while one is still open is carried
    to the next frame, at most one."""

    def __init__(self):
        self.last = None
        self.active = False
        self.output = {}
        self.counters = [0, 0, 0]
        self.phase = Fraction(0)
        self.due60 = 0
        self.ends = [1, 1]
        self.context_pulses = 0
        self.problems = []
        self.end60 = 1      # the last frame's 60 Hz ends, uncarried
        self.mode_fc = 0    # virtualFcMode60
        self.clean = True   # every active frame so far at most 1/60 s

    def tick(self, now, freq, fc, active, mode, seed_hz):
        context = int(mode == 1)
        if active and self.active and fc == self.last[1]:
            self.output["stockMode"] = 2 - context
            return self.output

        if active:
            elapsed = Fraction(1, seed_hz)
            if self.active and freq > 0 and now > self.last[0]:
                elapsed = Fraction(now - self.last[0], freq)
            dt = min(max(elapsed, Fraction(1, 4000)), Fraction(1, 30))
            scales = [min(dt * hz, 1) for hz in (30, 60)]
            if self.active:
                pulses = list(self.ends)
                start_ticks = self.end60
            else:
                self.phase, self.due60, self.context_pulses = Fraction(0), 0, 0
                pulses = [1, 1]
                start_ticks = 1
                self.clean = True
            self.clean = self.clean and dt <= Fraction(1, 60)
            prev = self.phase
            phase = prev + scales[0]
            end30 = int(phase >= 1)
            end60 = end30 + int(prev < HALF <= phase) + int(phase >= 1 + HALF)
            if end30:
                phase -= 1
            due = min(self.due60 + end60, 2)
            ends = [end30, int(due > 0)]
            self.due60 = due - ends[1]
            self.phase = phase
            # the 30 Hz stream is a subset of the 60 Hz one, ends and starts
            if (pulses[0] and not pulses[1]) or (ends[0] and not ends[1]):
                self.problems.append(f"frame {fc}: a 30 Hz pulse or end without the 60 Hz one")
            self.ends = ends
            pulse_context = pulses[context]
            self.context_pulses += pulse_context
            half = pulse_context * (self.context_pulses % 2)
            self.counters = [total + pulse for total, pulse in
                             zip(self.counters, [*pulses, pulse_context])]
            phase60 = (2 * phase) % 1
            self.end60 = end60
            # the mode stream: the 60 Hz stream in a 60 Hz context; in a 30 Hz
            # one every 60 Hz end, and a share of up to two 60 Hz ticks
            if context:
                mode = (pulses[1], ends[1], scales[1])
            else:
                mode = (start_ticks, end60, 2 * scales[0])
            self.mode_fc += mode[0]
            mode = (end60, *mode, self.mode_fc)
        else:
            self.phase, self.due60, self.context_pulses = Fraction(0), 0, 0
            dt = Fraction(1, 60 if context else 30)
            scales = pulses = ends = [1, 1]
            self.ends = [1, 1]
            pulse_context = 1
            half = 1 - fc % 2
            phase60 = 0
            self.end60 = 1
            self.clean = True
            mode = (1, 1, 1, 1, self.mode_fc)

        self.last = now, fc
        self.active = bool(active)
        scale = scales[context]
        values = (dt, *scales, scale, 1 / scale, *pulses, pulse_context, half,
                  *self.counters, 2 - context, self.phase, phase60, now, fc, 1, active,
                  self.context_pulses % 2, *ends, ends[context], self.due60, *mode)
        self.output = dict(zip(FIELDS, values))
        return self.output


def verify_tick(row, reference, name):
    if len(row) != 6 + len(FIELDS):
        return f"expected {6 + len(FIELDS)} columns, got {len(row)}"
    expected = reference.tick(*map(int, row[:6]))
    got = dict(zip(FIELDS, row[6:]))
    # at 60 fps and above the mode stream is the 60 Hz stream, bit for bit:
    # the DLL's own fields, printed alike
    if reference.clean and int(row[4]) and \
            (got["ticks60"], got["lastTicks60"], got["sMode60"]) != \
            (got["pulse60"], got["last60"], got["s60"]):
        return f"frame {row[2]}: the mode stream differs from the 60 Hz one at dt <= 1/60"
    if name in MODE2_ONLY and int(row[4]) and \
            int(got["virtualFcMode60"]) - 2 * int(got["virtualFc30"]) not in (-1, 0):
        return (f"frame {row[2]}: mode stream {got['virtualFcMode60']} ticks for "
                f"{got['virtualFc30']} at 30 Hz")
    for field, raw in zip(FIELDS, row[6:]):
        want = expected[field]
        if field in FLOAT_FIELDS:
            ok = math.isclose(float(raw), float(want), rel_tol=2e-7, abs_tol=1e-9)
        else:
            ok = int(raw) == want
        if not ok:
            return f"frame {row[2]} {field}={raw}, expected {float(want):.9g}"
    return None


def verify(path):
    clocks = {name: ClockReference() for name in SAMPLE_COUNTS}
    samples = {name: 0 for name in clocks}
    caps = {}
    first_error = {}
    for line in path.read_text(encoding="ascii").splitlines():
        tag, name, *values = line.split()
        if tag == "tick":
            samples[name] += 1
            error = verify_tick(values, clocks[name], name)
            if error:
                first_error.setdefault(name, error)
        elif tag == "cap_rates":
            rate, flags, cap = int(name), *map(int, values)
            key = (rate, flags)
            if key in caps:
                raise ValueError(f"duplicate cap_rates sample {key}")
            caps[key] = cap
        else:
            raise ValueError(f"unknown sample type {tag}")

    for name, clock in clocks.items():
        if clock.problems:
            first_error.setdefault(name, clock.problems[0])
    # a lone long frame loses no 60 Hz tick: 96 frames of 1/144 s plus five
    # of 25 ms carry their 60 Hz ticks, two per 30 Hz one
    stutter = clocks["stutter"].counters
    if stutter[1] < 2 * stutter[0] - 1:
        first_error.setdefault("stutter", f"60 Hz pulses {stutter[1]} for {stutter[0]} at 30 Hz")
    for name, count in samples.items():
        wanted = SAMPLE_COUNTS[name]
        if count != wanted:
            first_error.setdefault(name, f"{count} ticks, expected {wanted}")
        if name in first_error:
            print(f"FAIL {name}: {first_error[name]}")
        else:
            print(f"PASS {name}: {count} ticks")

    expected_caps = {}
    for rate, loose in LOOSE_CAPS.items():
        for flags in range(16):
            if not flags & 1:
                cap = 60
            elif rate == 0 or flags & 14 == 10:
                cap = loose
            else:
                cap = rate
            expected_caps[rate, flags] = cap
    for key in sorted(caps.keys() | expected_caps.keys()):
        if caps.get(key) != expected_caps.get(key):
            rate, flags = key
            first_error["cap_rates"] = (
                f"rate {rate}, flags {flags}: cap {caps.get(key)}, expected {expected_caps.get(key)}"
            )
            break
    if "cap_rates" in first_error:
        print(f"FAIL cap_rates: {first_error['cap_rates']}")
    else:
        print(f"PASS cap_rates: {len(caps)} states")
    if first_error:
        print(f"FAILED ({len(first_error)} scenarios)")
        return 1
    print(f"frame time clock verified ({len(SAMPLE_COUNTS) + 1} scenarios)")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dll", type=Path, default=ROOT / ".build/bin/dinput8.dll")
    parser.add_argument("--break", dest="brk", choices=("clamp", "mode"),
                        help="clamp: disable the upper clamp in the DLL self-test; mode: the "
                             "mode stream on the capped 60 Hz stream (both must fail)")
    args = parser.parse_args()
    work = Path(tempfile.mkdtemp(prefix="okami_frame_time_clock_"))
    try:
        dll = work / "dinput8.dll"
        shutil.copy2(args.dll, dll)
        fn = ctypes.WinDLL(str(dll)).OkamiFrameClockSelfTest
        fn.argtypes = (ctypes.c_char_p, ctypes.c_int)
        fn.restype = ctypes.c_int
        rc = fn(str(work).encode("mbcs"), {None: 0, "clamp": 1, "mode": 2}[args.brk])
        if rc:
            print(f"FAIL OkamiFrameClockSelfTest returned {rc}")
            return 1
        return verify(work / "clock.txt")
    except (AttributeError, KeyError, OSError, ValueError) as exc:
        print(f"FAIL {exc}")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
