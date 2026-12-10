"""Check the variable frame clock and limiter on synthetic QPC ticks."""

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
    "const_240": 240,
}
SAMPLE_COUNTS = {name: hz + 1 for name, hz in CONSTANT_RATES.items()}
SAMPLE_COUNTS.update(vrr_jitter=129, stall_clamp=4, toggle_dedup_mode=10)
LOOSE_CAPS = {0: 1000, 30: 45, 60: 90, 120: 180, 144: 216, 165: 247, 240: 360, 1000: 1500}
FIELDS = (
    "dt s30 s60 sCtx invSCtx pulse30 pulse60 pulseCtx pulseHalfCtx "
    "virtualFc30 virtualFc60 virtualFcCtx stockMode accum30 accum60 "
    "lastQpc lastFrameCount initialized wasActive halfToggle"
).split()
FLOAT_FIELDS = {"dt", "s30", "s60", "sCtx", "invSCtx", "accum30", "accum60"}


class ClockReference:
    """Track exact elapsed fractions of a stock tick for each pulse stream."""

    def __init__(self):
        self.last = None
        self.active = False
        self.output = {}
        self.counters = [0, 0, 0]
        self.phase = [Fraction(0), Fraction(0)]
        self.context_pulses = 0

    def tick(self, now, freq, fc, active, mode, seed_hz):
        context = int(mode == 1)
        if active and self.active and fc == self.last[1]:
            self.output["stockMode"] = 2 - context
            return self.output

        if active:
            elapsed = Fraction(1, seed_hz)
            if self.active and freq > 0 and now > self.last[0]:
                elapsed = Fraction(now - self.last[0], freq)
            dt = min(max(elapsed, Fraction(1, 1000)), Fraction(1, 30))
            scales = [min(dt * hz, 1) for hz in (30, 60)]
            if self.active:
                pending = [phase + scale for phase, scale in zip(self.phase, scales)]
                pulses = [int(ticks >= 1) for ticks in pending]
                self.phase = [ticks % 1 for ticks in pending]
            else:
                pulses = [1, 1]
            pulse_context = pulses[context]
            self.context_pulses += pulse_context
            half = pulse_context * (self.context_pulses % 2)
            self.counters = [total + pulse for total, pulse in
                             zip(self.counters, [*pulses, pulse_context])]
        else:
            self.phase = [Fraction(0), Fraction(0)]
            self.context_pulses = 0
            dt = Fraction(1, 60 if context else 30)
            scales = pulses = [1, 1]
            pulse_context = 1
            half = 1 - fc % 2

        self.last = now, fc
        self.active = bool(active)
        scale = scales[context]
        values = (dt, *scales, scale, 1 / scale, *pulses, pulse_context, half,
                  *self.counters, 2 - context, *self.phase, now, fc, 1, active,
                  self.context_pulses % 2)
        self.output = dict(zip(FIELDS, values))
        return self.output


def verify_tick(row, reference):
    if len(row) != 6 + len(FIELDS):
        return f"expected {6 + len(FIELDS)} columns, got {len(row)}"
    expected = reference.tick(*map(int, row[:6]))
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
            error = verify_tick(values, clocks[name])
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
    print("frame time clock verified (13 scenarios)")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dll", type=Path, default=ROOT / ".build/bin/dinput8.dll")
    parser.add_argument("--break", dest="brk", choices=("clamp",),
                        help="disable the upper clamp in the DLL self-test (must fail)")
    args = parser.parse_args()
    work = Path(tempfile.mkdtemp(prefix="okami_frame_time_clock_"))
    try:
        dll = work / "dinput8.dll"
        shutil.copy2(args.dll, dll)
        fn = ctypes.WinDLL(str(dll)).OkamiFrameClockSelfTest
        fn.argtypes = (ctypes.c_char_p, ctypes.c_int)
        fn.restype = ctypes.c_int
        rc = fn(str(work).encode("mbcs"), int(args.brk == "clamp"))
        if rc:
            print(f"FAIL OkamiFrameClockSelfTest returned {rc}")
            return 1
        return verify(work / "clock.txt")
    except (AttributeError, KeyError, OSError, ValueError) as exc:
        print(f"FAIL {exc}")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
