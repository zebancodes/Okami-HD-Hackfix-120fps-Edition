#!/usr/bin/env python3
"""Exercise the installed VariableDt stubs against real main.dll in Unicorn.

The DLL maps the image, installs the hooks, and records pool inputs from the
real tick hook and F9's rate setter. Replay those inputs against the original
instruction sequences, including their branches, stores, and arithmetic.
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


def header_from_tick(row):
    active = row["vdt"] and row["active"] and not row["passthrough"]
    live = active and row["hook"] and not row["stranded"]
    flag = bool(live and not row["phase_muted"])
    mult = bool(live and row["mult_enabled"] and not row["timer_muted"])
    skip = not row["pulse"] or row["dup"]
    return (flag, flag and skip, mult, mult and skip,
            row["scale"] if flag else 1.0, row["vfc"] if flag else row["fc"])


def read_ticks(path):
    with path.open(newline="") as f:
        ticks = [{k: v if k == "case" else float(v) if k in ("scale", "pool_scale") else int(v)
                  for k, v in row.items()} for row in csv.DictReader(f)]
    freq = {"variable60": 60, "variable144": 144, "variable165": 165,
            "variable240": 240, "vrr": 165}
    last = None
    pulses = dict.fromkeys(freq, 0)
    dup = dict.fromkeys(freq, 0)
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
        if name in freq:
            # Independently model the shipped hook's seed, clamp, and 60 Hz
            # phase accumulator, including an unchanged duplicate sample.
            if name != last:
                scale, pulse, vfc, accum = 60 / freq[name], True, 1, 0.0
            elif not row["dup"]:
                scale = min(row["dt"] / FREQ * 60, 1.0)
                accum += scale
                pulse = accum >= 1.0 - 1e-9
                if pulse:
                    accum = max(0.0, accum - 1.0)
                    vfc += 1
            if row["pulse"] != pulse or row["vfc"] != vfc or abs(row["scale"] - scale) > 6e-8:
                raise ValueError(f"{name} frame {row['fc']}: cadence differs")
            pulses[name] += pulse and not row["dup"]
            dup[name] += row["dup"]
        last = name
    if (not all(58 <= p <= 62 for p in pulses.values()) or not all(dup.values())
            or sum(r["case"] == "f9_off" for r in ticks) != 2
            or sum(r["case"] == "f9_on" for r in ticks) != 1):
        raise ValueError(f"incomplete rate or F9 coverage: {pulses}, {dup}")
    print(f"Clock: {len(ticks)} rows, per-rate pulses {pulses}, pulse duplicates {dup}")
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
    if rva == 0x4B9D5B:
        regs[16 + 8] = (regs[16 + 8] & ~0xFFFFFFFF) | 0x40C00000  # xmm8 = 6
    return regs, bytes(mem)


def compare(orig, patched, rva, raw, regs, mem, row, i, constants):
    resume = rva + len(raw)
    stops = STOPS.get(rva, (resume,))
    active, skip, _, skip_mult, scale, vfc = header_from_tick(row)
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
        nonzero = struct.unpack_from("<I", mem, 0xF50)[0] != 0
        count = nonzero and not gate
        orig.set_state(expected_regs, mem, fps, int_n)
        expected = orig.run(rva, (resume, 0x4B9D89))
        if nonzero and gate:
            orig.stop = 0x4B9D91
        elif nonzero:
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
        expected = orig.run(start, stops)
    if ignore_flags:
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
    ap.add_argument("--break", dest="broken", choices=("gate", "scale"))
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
    for name in ("variable60", "variable144", "variable165", "variable240", "vrr"):
        if sounds.get(name) != 4:
            raise ValueError(f"{name}: expected two half-second events per audio site, got {sounds.get(name)}")
    print("Unicorn states: " + ", ".join(f"{k}={v}" for k, v in checks.items()))
    print(f"variable consumers verified: {sum(checks.values())} cases across all 16 sites")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError) as exc:
        print(f"FAIL {exc}")
        raise SystemExit(1)

