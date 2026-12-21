#!/usr/bin/env python3
"""Exercise the installed VariableDt stubs against real main.dll in Unicorn.

The DLL maps the image, installs the hooks, and records pool inputs from the
real tick hook and F9's rate setter. Replay those inputs against the original
instruction sequences, including their branches, stores, and arithmetic.

The pool follows the frame clock's mode stream, modelled here apart from the
60 Hz stream: below 60 fps in a 30 Hz context two 60 Hz ticks can start on one
frame. Then the layout counters step twice, the screen fade's elapsed count a
second time while short of its length, the motion blend's F50 counts down by
the ticks that ended (never below 0), and the audio's count reads the multiple
of 30 it passed. While every frame of a case has been at most 1/60 s, the pool
must hold exactly what the 60 Hz stream gives. --break again never asks for
the second step (must fail).
"""
import argparse
import csv
import ctypes
import hashlib
import os
from pathlib import Path
import random
import re
import shutil
import struct
import tempfile

import pefile
from unicorn import Uc, UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64, UcError
from unicorn import x86_const as X

from gamedir import GAME
import verify_world_anims as world

ROOT = Path(__file__).resolve().parents[1]
PAGE = 0x1000
OBJ, STACK = 0x1000000, 0x2000000
RSP = STACK + PAGE
FREQ = 600000000
FLOATS = {"scale", "pool_scale", "fade_step", "fade_phase", "one", "smode"}
FPS = 0xB6AC44

GPRS = X.UC_X86_REG_RAX, X.UC_X86_REG_RCX, X.UC_X86_REG_RDX, X.UC_X86_REG_RBX
GPRS += (X.UC_X86_REG_RSP, X.UC_X86_REG_RBP, X.UC_X86_REG_RSI, X.UC_X86_REG_RDI)
GPRS += tuple(getattr(X, f"UC_X86_REG_R{i}") for i in range(8, 16))
XMMS = tuple(getattr(X, f"UC_X86_REG_XMM{i}") for i in range(16))
REGS = GPRS + XMMS + (X.UC_X86_REG_EFLAGS, X.UC_X86_REG_MXCSR)

# Fields to vary and continuations to run through for each of the 16 sites.
# Stop before unrelated code or external calls. At the two dot exits the
# original path has already done its decrement or advance/reload.
FIELDS = {
    0x14C46A: (0xB0, "I"),
    0x14C677: (0xB0, "I"),
    0x1BECCF: (0x6C, "I"),
    0x3AAD63: (0x1144, "B"),
    0x1C0BA9: (0x284, "i"),
    0x1C1156: (0x284, "i"),
    0x1C7FCA: (0xA8, "f"),
    0x1C8084: (0xA8, "f"),
    0x3E2C34: (0xE, "H"),
    0x1B2587: (0x8E, "H"),
    0x1B2736: (0x88, "H"),
    0x1B2897: (0x8C, "H"),
    0x1B2997: (0x8A, "H"),
    0x4B9D5B: (0xF50, "I"),
}
MULT = {0x1B2587, 0x1B2736, 0x1B2897, 0x1B2997, 0x4B9D5B}
LAYOUT = {0x1B2587, 0x1B2736, 0x1B2897, 0x1B2997}   # step twice for two ticks
FADE_INC = 0x3E2C34                                 # again while short of +C
TWO_TICKS = {}                                      # site: cases checked with two ticks
SCALE = {0x1C7FCA, 0x1C8084}
AUDIO = {0x3B35EA, 0x3B3943}
DOT_EXITS = {0x1C0BA9: 0x1C0BD0, 0x1C1156: 0x1C15BC}
STOPS = {
    0x14C677: (0x14C68D,),
    0x3AAD63: (0x3AADCA,),
    **{rva: (end,) for rva, end in DOT_EXITS.items()},
    0x3B35EA: (0x3B35FB, 0x3B361E),
    0x3B3943: (0x3B3954, 0x3B3977),
    0x4B9D5B: (0x4B9D82, 0x4B9D89, 0x4B9D91),
}


def align(n):
    return (n + PAGE - 1) & -PAGE


def parse_header():
    text = (ROOT / "src" / "variable_consumers.h").read_text(encoding="ascii")

    def code(name):
        return re.search(rf"\b{name}\[\] = \{{(.*?)\n\}};", text, re.S).group(1)

    def raw(s):
        return bytes(int(b, 16) for b in re.findall(r"0x([0-9A-F]{2})\b", s))

    sites = []
    for rva, stub, n, bs in re.findall(r"\{(0x\w+), (0x\w+), (\d+), \{([^{}]+)\}\}",
                                       code("kVariableConsumerSites")):
        data = raw(bs)
        if len(data) != int(n):
            raise ValueError(f"{rva}: original bytes differ from length {n}")
        sites.append((int(rva, 16), int(stub, 16), data))
    constants = {name: int(n, 16) for name, n in re.findall(
        r"kVariableConsumers(\w+) = 0x([0-9A-F]+);", text)}
    fixups = [tuple(int(n, 16) for n in row.split(", ")) for row in re.findall(
        r"\{([^{}]+)\}", code("kVariableConsumerFixups"))]
    sha = re.search(r'VARIABLE_CONSUMERS_MAIN_SHA1 "([0-9a-f]+)"', text).group(1)
    if len(sites) != 16 or {rva for rva, _, _ in sites} != set(FIELDS) | AUDIO:
        raise ValueError("consumer site coverage changed")
    return dict(sha=sha, sites=sites, constants=constants, fixups=fixups,
                code=raw(code("kVariableConsumerCode")))


def runtime_test(dll, main, out):
    local = out / "dinput8.dll"
    shutil.copy2(dll, local)
    lib = ctypes.WinDLL(str(local))
    fn = lib.OkamiVariableConsumersSelfTest
    fn.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
    fn.restype = ctypes.c_int
    rc = fn(str(main).encode("mbcs"), str(out).encode("mbcs"))
    report = (out / "report.txt").read_text(encoding="ascii")
    print(report.rstrip())
    if rc:
        raise ValueError(f"DLL self-test failed ({rc})")
    return [int(re.search(rf"^{name} (\w+)$", report, re.M).group(1), 16)
            for name in ("main", "pool")]


def audio_count(v, ticks):
    """the audio's count: the multiple of 30 a frame of two ticks passed"""
    crossed = ticks and v // 30 != (v - ticks) // 30
    return v - v % 30 if crossed else v


def header_from_tick(row):
    """the pool's header from the clock's mode stream as the DLL printed it"""
    active = row["vdt"] and row["active"] and not row["passthrough"]
    live = active and row["hook"] and not row["stranded"]
    flag = bool(live and not row["phase_muted"])
    mult = bool(live and row["mult_enabled"] and not row["timer_muted"])
    ticks = 0 if row["dup"] else row["ticks"]
    skip = not ticks
    return (flag, flag and skip, mult, mult and skip,
            row["smode"] if flag else 1.0, audio_count(row["vfcm"], ticks) if flag else row["fc"])


def again_from_tick(row):
    flag, _, mult, *_ = header_from_tick(row)
    two = not row["dup"] and row["ticks"] == 2
    return int(flag and two), int(mult and two)


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def twice_frac(a):
    """accum60 from accum30, as the clock derives it."""
    t = 2.0 * a
    return max(t - 1.0, 0.0) if t >= 1.0 - 1e-9 else t


def clock_advance(prev, due60, step30):
    """frameTimeClockAdvance: returns the phase, this frame's 60 Hz end, the
    carry, and its 60 Hz ends uncarried (0..2)"""
    eps = 1e-9
    a = prev + step30
    end30 = a >= 1.0 - eps
    end60 = end30 + (prev < 0.5 - eps and a >= 0.5 - eps) + (a >= 1.5 - eps)
    if end30:
        a = max(a - 1.0, 0.0)
    due = min(due60 + end60, 2)
    return a, due > 0, due - (due > 0), end60


def read_ticks(path):
    with path.open(newline="") as f:
        ticks = [{k: v if k == "case" else float(v) if k in FLOATS else int(v)
                  for k, v in row.items()} for row in csv.DictReader(f)]
    freq = {"variable60": 60, "variable144": 144, "variable165": 165,
            "variable240": 240, "vrr": 165, "variable45": 45, "variable40": 40, "vrr_low": 40}
    last = None
    pulses = dict.fromkeys(freq, 0)
    seconds = dict.fromkeys(freq, 0.0)
    dup = dict.fromkeys(freq, 0)
    doubles = dict.fromkeys(freq, 0)
    identical = 0
    for row in ticks:
        name = row["case"]
        running = row["vdt"] and row["active"] and not row["passthrough"]
        expected_pin = (2, 1, 60, 1) if running or row["stock"] == 1 else (4, 0, 30, 2)
        pin = tuple(row[k] for k in ("divider", "shift", "fps", "mode"))
        if pin != expected_pin or row["stock"] != row["clock_stock"]:
            raise ValueError(f"{name} frame {row['fc']}: pin or stock context differs")
        if row["mult"] != (4 if name == "fixed120" else 2):
            raise ValueError(f"{name}: unexpected mode multiplier {row['mult']}")
        actual = tuple(row[k] for k in
                       ("active_flag", "skip_flag", "active_mult", "skip_mult", "pool_scale", "pool_vfc"))
        if actual != header_from_tick(row):
            raise ValueError(f"{name} frame {row['fc']}: pool header differs: {actual}")
        if (row["again_flag"], row["again_mult"]) != again_from_tick(row):
            raise ValueError(f"{name} frame {row['fc']}: again bytes differ")
        mult = header_from_tick(row)[2]
        fade = (row["fade_hold"], row["fade_step"], row["fade_phase"], row["one"])
        if row["fade_end"] and not (mult and not row["dup"]):
            raise ValueError(f"{name} frame {row['fc']}: fade end outside the clock")
        if row["one"] != 1.0 or fade[0] != int(mult and row["dup"]) or (
                not mult and fade[1:3] != (2.0, 0.0)) or (
                mult and not (0.0 <= fade[2] < 1.0 and 0.0 < fade[1] <= 2.0)):
            raise ValueError(f"{name} frame {row['fc']}: fade fields differ: {fade}")
        if name in freq:
            # Independently model the shipped hook's seed, clamp, and 60 Hz
            # phase accumulator, including an unchanged duplicate sample.
            # The clock's one accumulator counts 30 Hz ticks; the 60 Hz ones
            # are its halves. A tick's last frame is the one its time runs out
            # on and its pulse fires on the next; one 60 Hz end is carried.
            # The mode stream: in a 30 Hz context every 60 Hz end of the frame
            # before starts a tick (up to two) and its share is 2 x step30; in
            # a 60 Hz one it is the 60 Hz stream.
            if name != last:
                scale, pulse, vfc = min(60 / freq[name], 1.0), True, 1
                step30, start = min(30 / freq[name], 1.0), 0.0
                phase, ends60, due60, raw60 = clock_advance(0.0, 0, step30)
                mticks, vfcm = 1, 1
                clean = freq[name] >= 60
                seconds[name] = 1 / freq[name]
            elif not row["dup"]:
                dt = min(max(row["dt"] / FREQ, 1 / 4000), 1 / 30)
                clean = clean and dt <= 1 / 60
                seconds[name] += dt
                scale = min(dt * 60, 1.0)
                pulse = ends60
                vfc += pulse
                mticks = pulse if row["clock_stock"] == 1 else raw60
                vfcm += mticks
                step30, start = min(dt * 30, 1.0), twice_frac(phase)
                phase, ends60, due60, raw60 = clock_advance(phase, due60, step30)
            smode = scale if row["clock_stock"] == 1 else 2 * step30
            last_ticks = ends60 if row["clock_stock"] == 1 else raw60
            if row["pulse"] != pulse or row["vfc"] != vfc or abs(row["scale"] - scale) > 6e-8:
                raise ValueError(f"{name} frame {row['fc']}: cadence differs")
            if row["ticks"] != mticks or row["vfcm"] != vfcm or \
                    abs(row["smode"] - smode) > 1.2e-7 or row["last_ticks"] != last_ticks:
                raise ValueError(f"{name} frame {row['fc']}: mode stream differs")
            if header_from_tick(row)[2] and (f32(row["fade_step"]) != f32(2 * f32(step30))
                                             or f32(row["fade_phase"]) != f32(start)
                                             or row["fade_end"] != (0 if row["dup"] else
                                                                    last_ticks)):
                raise ValueError(f"{name} frame {row['fc']}: fade step, phase or end differs")
            if clean:
                # at 60 fps and above the pool is what the 60 Hz stream gives,
                # bit for bit: the stream's printed values, and the old header
                flag, _, mult, *_ = header_from_tick(row)
                old_skip = not row["pulse"] or row["dup"]
                old = (flag, flag and old_skip, mult, mult and old_skip,
                       row["scale"] if flag else 1.0, row["vfc"] if flag else row["fc"])
                if (row["ticks"], row["smode"], row["last_ticks"], row["vfcm"]) != \
                        (row["pulse"], row["scale"], row["last60"], row["vfc"]) or \
                        actual != old or row["again_flag"] or row["again_mult"] or \
                        row["fade_end"] != (mult and not row["dup"] and row["last60"]):
                    raise ValueError(f"{name} frame {row['fc']}: at dt <= 1/60 the pool "
                                     f"differs from the 60 Hz stream's")
                identical += 1
            pulses[name] += 0 if row["dup"] else mticks
            doubles[name] += not row["dup"] and mticks == 2
            dup[name] += row["dup"]
        last = name
    # the 30 Hz-context cases below 60 fps lose no 60 Hz tick (two a frame)
    if (not all(abs(pulses[n] - 60 * seconds[n]) <= 2 for n in freq) or not all(dup.values())
            or not all(doubles[n] for n in ("variable45", "variable40", "vrr_low"))
            or any(doubles[n] for n in ("variable60", "variable144", "variable165",
                                        "variable240", "vrr"))
            or sum(r["case"] == "f9_off" for r in ticks) != 2
            or sum(r["case"] == "f9_on" for r in ticks) != 1):
        raise ValueError(f"incomplete rate or F9 coverage: {pulses}, {seconds}, {dup}, "
                         f"{doubles}")
    print(f"Clock: {len(ticks)} rows, per-rate 60 Hz ticks {pulses}, two-tick frames "
          f"{doubles}, pulse duplicates {dup}")
    print(f"At dt <= 1/60: {identical} rows hold exactly the 60 Hz stream's pool")
    print("Pin, stock-context sampling, F9 and multiplier state verified in the DLL")
    return ticks


class Emu:
    def __init__(self, image, main_base, pool_base, world_base, world_header, patches=(), pool=b""):
        self.mu = Uc(UC_ARCH_X86, UC_MODE_64)
        self.base = main_base
        self.pool = pool_base
        self.world_base = world_base
        self.flag_n = world_header["intn"] + 4 * world_header["names"].index("flag")
        self.mu.mem_map(main_base, align(len(image)))
        self.mu.mem_write(main_base, image)
        self.mu.mem_map(OBJ, 2 * PAGE)
        self.mu.mem_map(STACK, 2 * PAGE)
        wa = world.relocated_pool(world_header, main_base, world_base)
        self.mu.mem_map(world_base, align(len(wa)))
        self.mu.mem_write(world_base, bytes(wa))
        # Compose with the two world-animation DIV stubs directly downstream.
        for rva, stub, _, n in world_header["windows"]:
            if rva in (0x3B35F5, 0x3B394E):
                rel = world_base + stub - (main_base + rva + 5)
                jump = b"\xe9" + struct.pack("<i", rel) + b"\xcc" * (n - 5)
                self.mu.mem_write(main_base + rva, jump)
        for rva, jump in patches:
            self.mu.mem_write(main_base + rva, jump)
        if pool:
            self.mu.mem_map(pool_base, align(len(pool)))
            self.mu.mem_write(pool_base, pool)
        self.stop = None
        self.mu.hook_add(UC_HOOK_CODE, self.on_code)

    def on_code(self, mu, address, _size, _data):
        if address - self.base in self.stops:
            self.stop = address - self.base
            mu.emu_stop()

    def set_state(self, regs, obj, fps, int_n):
        self.mu.mem_write(OBJ, obj)
        self.mu.mem_write(RSP, bytes(range(0xC0)))
        self.mu.mem_write(self.base + FPS, bytes([fps]))
        self.mu.mem_write(self.world_base + self.flag_n, struct.pack("<I", int_n))
        for reg, val in zip(REGS, regs):
            self.mu.reg_write(reg, val)

    def run(self, start, stops):
        self.stop = None
        self.stops = stops
        if start not in stops:
            self.mu.emu_start(self.base + start, 0, count=100)
        else:
            self.stop = start
        if self.stop is None:
            raise ValueError(f"main+{start:X} did not reach a continuation")
        return [self.mu.reg_read(reg) for reg in REGS]

    def memory(self):
        return bytes(self.mu.mem_read(OBJ, 0x1160)) + bytes(self.mu.mem_read(RSP, 0xC0))

    def counters(self, offset):
        return struct.unpack("<II", self.mu.mem_read(self.pool + offset, 8))


def test_state(rng, rva, variant):
    regs = [rng.getrandbits(64) for _ in GPRS] + [rng.getrandbits(128) for _ in XMMS]
    regs += [rng.choice([0x202, 0x203, 0x246, 0xAD7, 0x286]), 0x1F80]
    for i in (1, 3, 5, 6, 7):  # rcx, rbx, rbp, rsi, rdi
        regs[i] = OBJ
    regs[4] = RSP
    regs[0] = (regs[0] & ~0xFFFFFFFF) | (0, 1, 30, 59, 60, 90)[variant % 6]
    if rva in SCALE:
        bits = struct.unpack("<I", struct.pack("<f", rng.uniform(-18, 18)))[0]
        regs[17] = (regs[17] & ~0xFFFFFFFF) | bits
    mem = bytearray(0x1160)
    field = FIELDS.get(rva)
    if field:
        offset, fmt = field
        values = {
            "i": (0, 1, 5, -1),
            "B": (0, 1, 2, 255),
            "H": (0, 1, 65535),
            "I": (0, 1, 8, 30),
            "f": (-0.5, 0.125, 12.75, 700.25),
        }[fmt]
        struct.pack_into("<" + fmt, mem, offset, values[variant % len(values)])
    if rva in DOT_EXITS:
        for at in (0xC, 0x10):
            struct.pack_into("<I", mem, at, (0, 10, 29, 30)[(variant // 4) % 4])
        struct.pack_into("<I", mem, 0x288, 18)
    if rva == 0x14C677:
        regs[0] = struct.unpack_from("<I", mem, 0xB0)[0] | (regs[0] & ~0xFFFFFFFF)
    if rva == FADE_INC:
        # the fade's length +C and its elapsed count in r10w: short by two, by
        # one, at the start, and wrapping
        struct.pack_into("<H", mem, 0xC, 40)
        regs[10] = (regs[10] & ~0xFFFF) | (38, 39, 0, 65535)[variant % 4]
    if rva == 0x4B9D5B:
        regs[16 + 8] = (regs[16 + 8] & ~0xFFFFFFFF) | 0x40C00000  # xmm8 = 6
    return regs, bytes(mem)


def compare(orig, patched, rva, raw, regs, mem, row, i, constants, broken=None):
    resume = rva + len(raw)
    stops = STOPS.get(rva, (resume,))
    active, skip, _, skip_mult, scale, vfc = header_from_tick(row)
    again_flag, again_mult = again_from_tick(row)
    gate = skip_mult if rva in MULT else skip
    if rva in SCALE:
        gate = False
    fps = row["fps"]
    int_n = 2 if row["case"] == "fixed120" and row["mode"] == 1 else 1
    count_offset = constants["CounterOffset"] + 8 * i
    before = patched.counters(count_offset)
    patched.set_state(regs, mem, fps, int_n)
    actual = patched.run(rva, stops)
    after = patched.counters(count_offset)

    # The reference runs the original instructions. Set up the operand the
    # original would see at a virtual tick, or start at its chosen continuation.
    expected_regs = regs.copy()
    start = rva
    ignore_flags = False
    count = not gate
    if rva == 0x4B9D5B:
        # Inactive: the stock blend. Active: held on a repeated frame, else
        # the pose moves step / (F50 - phase) of the way (1 once that is
        # reached) and F50 counts down on the frame a 60 Hz tick ends on.
        n = struct.unpack_from("<I", mem, 0xF50)[0]
        mult = header_from_tick(row)[2]
        hold, step, phase = row["fade_hold"], f32(row["fade_step"]), f32(row["fade_phase"])
        count = n != 0 and not (mult and hold)
        orig.set_state(expected_regs, mem, fps, int_n)
        expected = orig.run(rva, (resume, 0x4B9D89))
        if n and mult and hold:
            orig.stop = 0x4B9D91
        elif n and mult:
            r = f32(f32(float(n)) - phase)
            w = 1.0 if step >= r else f32(step / r)
            if row["fade_end"] > 1:
                TWO_TICKS[rva] = TWO_TICKS.get(rva, 0) + 1
            if row["fade_end"] > n:
                TWO_TICKS["F50 floor"] = TWO_TICKS.get("F50 floor", 0) + 1
            if row["fade_end"]:
                # the 60 Hz ticks that ended (two can), never below 0
                n = max(n - row["fade_end"], 0)
                orig.mu.mem_write(OBJ + 0xF50, struct.pack("<I", n))
            xmm = lambda x: struct.unpack("<I", struct.pack("<f", x))[0]
            expected[0] = n                      # mov eax, ecx
            expected[1] = OBJ                    # mov rcx, rbp
            expected[16] = xmm(step if step >= r else w)
            expected[17] = xmm(w)
            orig.stop = 0x4B9D82
        elif n:
            expected = orig.run(resume, stops)
    else:
        if rva in SCALE and active:
            x = struct.unpack("<f", struct.pack("<I", regs[17] & 0xFFFFFFFF))[0]
            s60 = struct.unpack("<f", struct.pack("<f", scale))[0]
            scaled = struct.unpack("<I", struct.pack("<f", x * s60))[0]
            expected_regs[17] = (regs[17] & ~0xFFFFFFFF) | scaled
        elif rva in AUDIO and active:
            expected_regs[0] = 1 if gate else vfc
        elif gate:
            if rva == 0x14C677:
                start = rva + 2
            elif rva == 0x3AAD63:
                start = resume
                expected_regs[-2] &= ~0x40  # make the stock JNE take the skip exit
                ignore_flags = True
            else:
                start = DOT_EXITS.get(rva, resume)
        orig.set_state(expected_regs, mem, fps, int_n)
        again = not gate and (rva in LAYOUT and again_mult or rva == FADE_INC and again_flag)
        if again:
            TWO_TICKS[rva] = TWO_TICKS.get(rva, 0) + 1
        if again and rva in LAYOUT:
            orig.run(start, (resume,))          # the inc, then the inc and on
        elif again:
            # inc r10w and its store, then once more while short of the length
            orig.run(start, (resume,))
            if orig.mu.reg_read(X.UC_X86_REG_R10) & 0xFFFF < \
                    struct.unpack_from("<H", mem, 0xC)[0]:
                orig.run(start, (resume,))
            ignore_flags = True                 # dead: test al rewrites them
        expected = orig.run(resume if again and rva == FADE_INC else start, stops)
    if ignore_flags and rva == FADE_INC:
        expected[-2] = actual[-2]
    elif ignore_flags:
        if actual[-2] & 0x40:
            raise ValueError("skipped vibration left ZF set")
        expected[-2] = actual[-2]
    if actual != expected or patched.stop != orig.stop or patched.memory() != orig.memory():
        diff = [j for j, (a, b) in enumerate(zip(actual, expected)) if a != b]
        raise ValueError(f"main+{rva:X}: registers {diff}, exit {patched.stop:X}/{orig.stop:X}, "
                         f"memory equal {patched.memory() == orig.memory()}")
    if after != (before[0] + 1, before[1] + int(count)):
        raise ValueError(f"main+{rva:X}: counter transition {before} -> {after}")
    return rva in AUDIO and patched.stop == stops[0]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dll", type=Path, default=ROOT / ".build" / "bin" / "dinput8.dll")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--break", dest="broken", choices=("gate", "scale", "again"))
    args = ap.parse_args()
    h = parse_header()
    c = h["constants"]
    main_path = Path(GAME) / "main.dll"
    raw = main_path.read_bytes()
    if hashlib.sha1(raw).hexdigest() != h["sha"]:
        raise ValueError("main.dll SHA-1 differs from the generated header")
    work = args.out or Path(tempfile.mkdtemp(prefix="okami_variable_consumers_"))
    work.mkdir(parents=True, exist_ok=True)
    base, pool_base = runtime_test(args.dll.resolve(), main_path.resolve(), work.resolve())
    ticks = read_ticks(work / "ticks.csv")

    pool = bytearray(c["PoolSize"])
    co = c["CodeOffset"]
    pool[co:co + len(h["code"])] = h["code"]
    for field, nxt, target in h["fixups"]:
        struct.pack_into("<i", pool, field, base + target - (pool_base + nxt))
    if pool != (work / "pool.bin").read_bytes():
        raise ValueError("loaded pool differs from independently relocated header")
    patches = []
    pe = pefile.PE(data=raw)
    pe.relocate_image(base)
    img = bytes(pe.get_memory_mapped_image())
    for rva, stub, bs in h["sites"]:
        if img[rva:rva + len(bs)] != bs:
            raise ValueError(f"patched at main+{rva:X}, but the original bytes differ")
        jmp = b"\xe9" + struct.pack("<i", pool_base + stub - (base + rva + 5))
        patches.append((rva, jmp + b"\xcc" * (len(bs) - 5)))
    if b"".join(j for _, j in patches) != (work / "sites.bin").read_bytes():
        raise ValueError("loaded detours differ from independently calculated jumps")
    if args.broken == "scale":
        start = next(stub for rva, stub, _ in h["sites"] if rva == 0x1C7FCA)
        mul = pool.index(b"\xf3\x0f\x59\x0d", start, start + 48)
        pool[mul:mul + 8] = b"\x90" * 8

    wa = world.parse_header()
    world_base = base + 0x10000000
    if abs(world_base - pool_base) < 2 * wa["pool_size"]:
        world_base = base + 0x20000000
    orig = Emu(img, base, pool_base, world_base, wa)
    patched = Emu(img, base, pool_base, world_base, wa, patches, bytes(pool))
    rng = random.Random(args.seed)
    checks = {}
    sounds = {}
    for j, row in enumerate(ticks):
        name = row["case"]
        header = list(header_from_tick(row))
        if args.broken == "gate":
            header[1] = False  # remove the flag group's pulse and duplicate gate
        patched.mu.mem_write(pool_base, struct.pack("<BBBBfI", *header))
        again_flag, again_mult = again_from_tick(row)
        if args.broken == "again":
            again_flag = again_mult = 0  # the second 60 Hz tick never asked for
        patched.mu.mem_write(pool_base + c["FadeHold"], struct.pack(
            "<BBBBfff", row["fade_hold"], row["fade_end"], again_flag, again_mult,
            row["fade_step"], row["fade_phase"], row["one"]))
        for i, (rva, _, raw) in enumerate(h["sites"]):
            cases = range(16) if name.startswith("fixed") else (j % 16,)
            for v in cases:
                regs, mem = test_state(rng, rva, v)
                try:
                    heard = compare(orig, patched, rva, raw, regs, mem, row, i, c)
                except (ValueError, UcError) as exc:
                    raise ValueError(f"{name} fc={row['fc']} dup={row['dup']}: {exc}") from exc
                if heard:
                    sounds[name] = sounds.get(name, 0) + 1
                checks[name] = checks.get(name, 0) + 1
    for name in ("variable60", "variable144", "variable165", "variable240", "vrr",
                 "variable45", "variable40", "vrr_low"):
        if sounds.get(name) != 4:
            raise ValueError(f"{name}: expected two half-second events per audio site, got {sounds.get(name)}")
    if set(TWO_TICKS) != LAYOUT | {FADE_INC, 0x4B9D5B, "F50 floor"}:
        raise ValueError(f"two-tick coverage incomplete: {TWO_TICKS}")
    print("Two-tick cases: " + ", ".join(f"{k:X}={v}" if isinstance(k, int) else f"{k}={v}"
                                      for k, v in TWO_TICKS.items()))
    print("Unicorn states: " + ", ".join(f"{k}={v}" for k, v in checks.items()))
    print(f"variable consumers verified: {sum(checks.values())} cases across all 16 sites")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError) as exc:
        print(f"FAIL {exc}")
        raise SystemExit(1)

