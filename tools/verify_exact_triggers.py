#!/usr/bin/env python3
"""Check the exact trigger detours against real main.dll.

The DLL maps the image and installs the detours. It drives the real tick hook
and F9 through fixed 30/60/120 and VariableDt at 60/144/165/240, VRR, 100 ms
hitches, slow motion and F9 mid-cutscene, calling the two C helpers the way
the game does. Replay every call against an independent model, bit for bit.
At fixed rates the cut clock must add exactly world_anims.h's old 1/N.
Under VariableDt each clock must land on every integer exactly once.

Then run all 15 stubs in Unicorn against the original instructions, for each
tick's pool state. Every register (rcx, rdx, r8-r15, xmm1-xmm15, the rest)
must match except where a stub changes a result on purpose: the clamp, the
crossings and the helpers' return. The helpers are stubbed in Unicorn. Their
arguments, the stack alignment and the restoration of every volatile
register they clobber are checked.

    --break snap   the DLL's helpers never land on an integer (must fail)
    --break cross  the crossing stubs lose their crossing hit (must fail)
"""
import argparse
import csv
import ctypes
import hashlib
import math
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

ROOT = Path(__file__).resolve().parents[1]
PAGE = 0x1000
OBJ, STACK, FAKE = 0x1000000, 0x2000000, 0x3000000
RSP = STACK + PAGE
FAKE_CUT, FAKE_AGE = FAKE, FAKE + 0x100
MOTION_SCALE = 0xB6ACC0
EM4D_OUT = 0x28E6C1
STATUS = 0x8D5  # CF PF AF ZF SF OF

GPRS = X.UC_X86_REG_RAX, X.UC_X86_REG_RCX, X.UC_X86_REG_RDX, X.UC_X86_REG_RBX
GPRS += (X.UC_X86_REG_RSP, X.UC_X86_REG_RBP, X.UC_X86_REG_RSI, X.UC_X86_REG_RDI)
GPRS += tuple(getattr(X, f"UC_X86_REG_R{i}") for i in range(8, 16))
XMMS = tuple(getattr(X, f"UC_X86_REG_XMM{i}") for i in range(16))
REGS = GPRS + XMMS + (X.UC_X86_REG_EFLAGS, X.UC_X86_REG_MXCSR)
NAMES = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi"] + [f"r{i}" for i in range(8, 16)]
NAMES += [f"xmm{i}" for i in range(16)] + ["eflags", "mxcsr"]
EFL, MXCSR = len(REGS) - 2, len(REGS) - 1
X0 = 16
VOLATILE_GPRS = (0, 1, 2, 8, 9, 10, 11)
KINDS = ("cut", "close", "open", "et99", "em59", "em4d", "age")


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def bits(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def unbits(u):
    return struct.unpack("<f", struct.pack("<I", u))[0]


def align(n):
    return (n + PAGE - 1) & -PAGE


def parse_header():
    text = (ROOT / "src" / "exact_triggers.h").read_text(encoding="ascii")

    def block(name):
        return re.search(rf"\b{name}\[\] = \{{(.*?)\n\}};", text, re.S).group(1)

    def raw(s):
        return bytes(int(b, 16) for b in re.findall(r"0x([0-9A-F]{2})\b", s))

    sites = []
    for rva, stub, n, kind, bs in re.findall(
            r"\{(0x\w+), (0x\w+), (\d+), (\d+), \{([^{}]+)\}\}", block("kExactTriggerSites")):
        data = raw(bs)
        if len(data) != int(n):
            raise ValueError(f"{rva}: original bytes differ from length {n}")
        sites.append((int(rva, 16), int(stub, 16), data, KINDS[int(kind)]))
    constants = {name: int(v, 16) for name, v in re.findall(
        r"kExactTriggers(\w+) = 0x([0-9A-F]+);", text)}
    fixups = [tuple(int(v, 16) for v in row.split(", ")) for row in re.findall(
        r"\{([^{}]+)\}", block("kExactTriggerFixups"))]
    sha = re.search(r'EXACT_TRIGGERS_MAIN_SHA1 "([0-9a-f]+)"', text).group(1)
    if len(sites) != 15 or [k for *_, k in sites].count("age") != 9:
        raise ValueError("exact trigger site coverage changed")
    return dict(sha=sha, sites=sites, constants=constants, fixups=fixups,
                code=raw(block("kExactTriggerCode")))


def runtime_test(dll, main, out, broken):
    local = out / "dinput8.dll"
    shutil.copy2(dll, local)
    lib = ctypes.WinDLL(str(local))
    fn = lib.OkamiExactTriggersSelfTest
    fn.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
    fn.restype = ctypes.c_int
    rc = fn(str(main).encode("mbcs"), str(out).encode("mbcs"), int(broken == "snap"))
    report = (out / "report.txt").read_text(encoding="ascii")
    print(report.rstrip())
    if rc:
        raise ValueError(f"DLL self-test failed ({rc})")
    return [int(re.search(rf"^{name} (\w+)$", report, re.M).group(1), 16)
            for name in ("main", "pool")]


# ---------------------------------------------------------------------------
# The helpers' model
# ---------------------------------------------------------------------------
class Table:
    def __init__(self, n):
        self.rows = [None] * n  # [key, cut, last, r]
        self.next = 0

    def slot(self, key):
        for i, row in enumerate(self.rows):
            if key and row and row[0] == key:
                return i, True
        for i, row in enumerate(self.rows):
            if row is None or not row[0]:
                return i, False
        i = self.next % len(self.rows)
        self.next += 1
        return i, False


def advance(t, r, step, snap=True):
    raw = (t + r) + step
    base = math.floor(t) if math.isfinite(t) else t
    if step > 0.0 and snap and math.isfinite(raw) and math.floor(raw) > base:
        k = base + 1.0
        return f32(k), min(max(raw - k, 0.0), 4.0), True
    return f32(raw), 0.0, False


def check_calls(path):
    with path.open(newline="") as f:
        lines = list(csv.reader(f))
    ticks, problems = [], []
    cuts, ages = Table(4), Table(64)
    state = None
    runs = {}  # (case, kind, key, cut) -> list of (t, out)
    snaps = 0
    for row in lines[1:]:
        tag = row[0]
        if tag == "tick":
            (case, i, vdt, fps60, stock, objhz, s30, s60, cut_active, cut_s, cut_step,
             active, motion, dup) = row[1:]
            state = dict(case=case, i=int(i), vdt=int(vdt), fps60=int(fps60), stock=int(stock),
                         objhz=int(objhz), s30=unbits(int(s30, 16)), s60=unbits(int(s60, 16)),
                         cut_active=int(cut_active), cut_s=unbits(int(cut_s, 16)),
                         cut_step=unbits(int(cut_step, 16)), active=int(active),
                         motion=int(motion, 16), dup=int(dup))
            ticks.append(state)
            problems += check_tick(state)
            continue
        case, i, key = row[1], int(row[2]), int(row[3])
        if tag == "cut":
            cut, t, out = int(row[4]), unbits(int(row[5], 16)), int(row[6], 16)
            if not state["vdt"]:
                want = f32(t + state["cut_step"])
                n = 1.0 / state["cut_step"]
                if want != f32(t + f32(1.0 / n)):
                    problems.append(f"{case} {i}: cut step {state['cut_step']} is not 1/N")
            else:
                slot, match = cuts.slot(key + 1)
                e = cuts.rows[slot] or [0, 0, 0.0, 0.0]
                if not state["cut_active"]:
                    base = math.floor(t)
                    want = f32(base + 1.0) if base != t else f32(t + 1.0)
                    r = 0.0
                else:
                    r = e[3]
                    if not match or cut != e[1] or t != e[2] or t == -1.0:
                        r = 0.0
                    want, r, snapped = advance(t, r, state["cut_s"])
                    snaps += snapped
                cuts.rows[slot] = [key + 1, cut, want, r]
                runs.setdefault((case, "cut", key, cut), []).append((t, unbits(out), state))
            if bits(want) != out:
                problems.append(f"{case} {i}: cut vm{key} t={t!r} -> {unbits(out)!r}, "
                                f"model {want!r}")
        elif tag == "age":
            t, step, out = (unbits(int(v, 16)) for v in row[5:8])
            slot, match = ages.slot(key + 1)
            e = ages.rows[slot] or [0, 0, 0.0, 0.0]
            r = e[3]
            if not match or t != e[2] or t <= 0.0:
                r = 0.0
            want, r, snapped = advance(t, r, step)
            snaps += snapped
            ages.rows[slot] = [key + 1, 0, want, r]
            if not state["active"]:
                problems.append(f"{case} {i}: age helper called while inactive")
            if bits(want) != bits(out):
                problems.append(f"{case} {i}: age {key} t={t!r} step={step!r} -> {out!r}, "
                                f"model {want!r}")
            runs.setdefault((case, "age", key, 0), []).append((t, out, state))
    problems += check_landings(runs)
    return ticks, problems, snaps, runs


def check_tick(s):
    out = []
    case = s["case"]
    fixed = case.startswith("fixed")
    paced = s["vdt"] and s["fps60"]
    hz = (60 if s["stock"] == 1 else 30) if s["fps60"] else 0
    if s["objhz"] != hz:
        out.append(f"{case} {s['i']}: objects context {s['objhz']} Hz, expected {hz}")
    if fixed:
        n = ((120 if case == "fixed120" else 60) // hz) if hz else 1
        if s["vdt"] or s["cut_active"] or s["active"] or s["cut_step"] != f32(1.0 / n):
            out.append(f"{case} {s['i']}: fixed-rate state {s}")
        # the watcher, not the tick hook, moves the half step at a fixed rate,
        # and no stub reads it there (ACTIVE is 0)
        half = unbits(s["motion"]) if s["stock"] == 1 and unbits(s["motion"]) in (0.25, 0.5) \
            else 1.0
    else:
        want_s = (s["s60"] if hz == 60 else s["s30"]) if paced else 1.0
        if (s["active"] != paced or s["cut_active"] != paced or s["cut_s"] != want_s or
                s["cut_step"] != f32(1.0 / ((60 // hz) if hz else 1))):
            out.append(f"{case} {s['i']}: VariableDt state {s}")
        half = s["s30"] if paced else (1.0 if s["stock"] == 2 else 0.5)
    if unbits(s["motion"]) != f32(half):
        out.append(f"{case} {s['i']}: motion half {unbits(s['motion'])}, expected {half}")
    return out


def check_landings(runs):
    """Every clock paced by VariableDt passes each integer once and keeps real
    time; at a fixed rate the cut clock adds 1/N exactly; after F9 to stock
    30 the clock is back on the integer grid."""
    out = []
    landed = {"cut": 0, "age": 0}
    for (case, kind, key, cut), calls in runs.items():
        paced = [(t, o, s) for t, o, s in calls if s["vdt"] and
                 (s["cut_active"] if kind == "cut" else s["active"])]
        if case == "f9_off" and kind == "cut":
            for t, o, s in calls:
                if o != math.floor(o) or o <= t:
                    out.append(f"f9_off: cut clock {t} -> {o} is off the integer grid")
        if len(paced) < 4:
            continue
        # split at respawns / restarts
        segment = [paced[0]]
        segments = [segment]
        for prev, cur in zip(paced, paced[1:]):
            if cur[0] != prev[1]:
                segment = [cur]
                segments.append(segment)
            else:
                segment.append(cur)
        for seg in segments:
            if len(seg) < 3:
                continue
            start, end = seg[0][0], seg[-1][1]
            outs = [o for _, o, _ in seg]
            lo = math.floor(start) + 1
            for k in range(int(lo), int(math.floor(end)) + 1):
                hits = outs.count(float(k))
                landed[kind] += 1
                if hits != 1:
                    out.append(f"{case} {kind} {key}: integer {k} reached {hits} times")
                    break
            if kind == "cut":
                real = sum(s["cut_s"] for _, _, s in seg)
                if abs((end - start) - real) > 4.0 + 1e-3:
                    out.append(f"{case} cut {key}: advanced {end - start}, real time {real}")
                if case != "hitch" and abs((end - start) - real) > 1.0 + 1e-3:
                    out.append(f"{case} cut {key}: carry exceeded one tick")
    if min(landed.values()) < 100:
        out.append(f"too few paced integers checked: {landed}")
    print(f"integers checked once each: {landed}")
    return out


# ---------------------------------------------------------------------------
# The stubs in Unicorn
# ---------------------------------------------------------------------------
class Emu:
    def __init__(self, image, base, pool_base, patches=(), pool=b""):
        self.mu = Uc(UC_ARCH_X86, UC_MODE_64)
        self.base = base
        self.pool = pool_base
        self.mu.mem_map(base, align(len(image)))
        self.mu.mem_write(base, image)
        self.mu.mem_map(OBJ, 2 * PAGE)
        self.mu.mem_map(STACK, 2 * PAGE)
        self.mu.mem_map(FAKE, PAGE)
        self.mu.mem_write(FAKE, b"\xc3" * PAGE)
        for rva, jump in patches:
            self.mu.mem_write(base + rva, jump)
        if pool:
            self.mu.mem_map(pool_base, align(len(pool)))
            self.mu.mem_write(pool_base, pool)
        self.stop = None
        self.call = None
        self.mu.hook_add(UC_HOOK_CODE, self.on_code)

    def on_code(self, mu, address, _size, _data):
        if address in (FAKE_CUT, FAKE_AGE):
            self.helper(mu, address)
        elif address - self.base in self.stops:
            self.stop = address - self.base
            mu.emu_stop()

    def helper(self, mu, address):
        if self.call is not None:
            raise ValueError("helper called twice")
        rsp = mu.reg_read(X.UC_X86_REG_RSP)
        args = dict(rsp_mod=rsp % 16, rcx=mu.reg_read(X.UC_X86_REG_RCX),
                    xmm1=mu.reg_read(X.UC_X86_REG_XMM1) & 0xFFFFFFFF,
                    r8d=mu.reg_read(X.UC_X86_REG_R8) & 0xFFFFFFFF,
                    xmm2=mu.reg_read(X.UC_X86_REG_XMM2) & 0xFFFFFFFF,
                    shadow=rsp + 8 + 0x20 <= mu.reg_read(X.UC_X86_REG_RBP),
                    fn="cut" if address == FAKE_CUT else "age")
        self.call = args
        for i in VOLATILE_GPRS:
            mu.reg_write(GPRS[i], self.rng.getrandbits(64))
        for i in range(6):
            mu.reg_write(XMMS[i], self.rng.getrandbits(128))
        mu.reg_write(X.UC_X86_REG_EFLAGS, 0x202 | (self.rng.getrandbits(12) & STATUS))
        x0 = mu.reg_read(X.UC_X86_REG_XMM0)
        mu.reg_write(X.UC_X86_REG_XMM0, (x0 & ~0xFFFFFFFF) | self.ret)

    def set_state(self, regs, obj, scale):
        self.mu.mem_write(OBJ, obj)
        self.mu.mem_write(RSP, bytes(range(0xC0)))
        self.mu.mem_write(self.base + MOTION_SCALE, struct.pack("<f", scale))
        for reg, val in zip(REGS, regs):
            self.mu.reg_write(reg, val)

    def run(self, start, stops):
        self.stop = None
        self.call = None
        self.stops = stops
        self.mu.emu_start(self.base + start, 0, count=400)
        if self.stop is None:
            raise ValueError(f"main+{start:X} did not reach a continuation")
        return [self.mu.reg_read(reg) for reg in REGS]

    def memory(self):
        return bytes(self.mu.mem_read(OBJ, 0x1400)) + bytes(self.mu.mem_read(RSP, 0xC0))


def lane(v, f):
    return (v & ~0xFFFFFFFF) | bits(f)


def make_state(rng, kind, reg, v, motion):
    """Registers, object memory and [B6ACC0] for one case, with the values
    each site's test turns on."""
    regs = [rng.getrandbits(64) for _ in GPRS] + [rng.getrandbits(128) for _ in XMMS]
    regs += [rng.choice([0x202, 0x203, 0x246, 0xAD7, 0x286, 0x297]), 0x1F80]
    for i in (1, 3, 6, 7):  # rcx, rbx, rsi, rdi
        regs[i] = OBJ
    regs[4] = RSP
    mem = bytearray(0x1400)
    scale = (1.0, 1.0, 0.75)[v % 3]
    nan = float("nan")
    expect = {}
    if kind == "cut":
        t = (0.0, 1.5, 7.0, -1.0, 12.25, 3.0)[v % 6]
        struct.pack_into("<fi", mem, 0x18, 0.0, rng.randrange(-2, 9))
        struct.pack_into("<f", mem, 0x1C, t)
        regs[X0] = lane(regs[X0], t)
    elif kind in ("close", "open"):
        x3 = (5.0, 5.75, 6.0, f32(6.0000005), 6.4, 7.5, nan, -1.0, 6.25)[v % 9]
        regs[X0 + 3] = lane(regs[X0 + 3], x3)
        regs[1] = OBJ
    elif kind == "et99":
        old = (20.5, 21.0, 20.0, 19.5, f32(20.0001), 100.0, nan, 20.25, 20.6)[v % 9]
        s = (0.25, 0.6, 1.0, 0.0, 0.5)[(v // 9) % 5]
        struct.pack_into("<f", mem, 0x13C0, old)
        regs[X0] = lane(regs[X0], f32(old - s))
    elif kind in ("em59", "em4d"):
        k = 23.0 if kind == "em59" else 10.0
        mf = (k - 0.5, k, k + 0.2, k + 0.9, k + 1.6, k + 7.0, nan, 0.5, k - 0.01)[v % 9]
        f54 = (1.0, 0.5, 0.0, -0.5, 2.0, 1.0)[(v // 9) % 6]
        s1080 = (1.0, 0.25)[(v // 54) % 2]
        struct.pack_into("<f", mem, 0xF48, f32(mf))
        struct.pack_into("<f", mem, 0xF54, f54)
        struct.pack_into("<f", mem, 0x1080, s1080)
        if kind == "em59":
            regs[X0] = lane(regs[X0], k)
        else:
            regs[X0] = lane(regs[X0], f32(mf))
            regs[X0 + 7] = lane(regs[X0 + 7], k)
        step = f32(f32(f54 * s1080) * f32(motion * scale))
        expect["step"] = step
        expect["mf"] = f32(mf)
        expect["k"] = k
    elif kind == "age":
        t = (0.0, 0.5, 3.75, 9.0, 14.2)[v % 5]
        step = (0.1, 0.25, 0.6, 1.0)[(v // 5) % 4]
        struct.pack_into("<ff", mem, 8, 40.0, t)
        regs[X0] = lane(regs[X0], step)
    return regs, bytes(mem), scale, expect


def expected(orig, kind, rva, raw, regs, mem, scale, active, ret, exp):
    """The original instructions' result, with each intended change applied.
    Returns (registers, stop, helper argument checks, what was exercised)."""
    resume = rva + len(raw)
    stops = (resume, EM4D_OUT) if kind == "em4d" else (resume,)
    start_regs = list(regs)
    note = None
    x3 = unbits(regs[X0 + 3] & 0xFFFFFFFF)
    if kind in ("close", "open") and active and x3 > 6.0:
        start_regs[X0 + 3] = lane(regs[X0 + 3], 6.0)
        note = "clamp"
    orig.set_state(start_regs, mem, scale)
    want = orig.run(rva, stops)
    stop = orig.stop
    helper = None
    if kind == "cut" or (kind == "age" and active):
        want[X0] = (want[X0] & ~0xFFFFFFFF) | ret
        helper = kind
    elif kind == "et99" and active:
        old = struct.unpack_from("<f", mem, 0x13C0)[0]
        new = unbits(regs[X0] & 0xFFFFFFFF)
        hit = old > 20.0 and new <= 20.0
        want[EFL] = (want[EFL] & ~STATUS) | (0x40 if hit else 0)
        if hit and new != 20.0:
            note = "cross"
    elif kind == "em59" and active:
        step, mf, k = exp["step"], exp["mf"], exp["k"]
        if step > 0.0 and mf >= k and f32(mf - step) < k:
            want[EFL] = (want[EFL] & ~STATUS) | 0x40
            if mf != k:
                note = "cross"
    elif kind == "em4d" and active and stop == EM4D_OUT:
        step, mf, k = exp["step"], exp["mf"], exp["k"]
        if step > 0.0 and f32(mf - step) < k:
            stop = resume
            note = "cross"
    return want, stop, helper, note


def check_stub(orig, patched, site, row, rng, v, ret_bits):
    rva, _stub, raw, kind = site
    reg = {"cut": "rbx", "et99": "rbx", "em59": "rdi", "em4d": "rbx"}.get(kind)
    active = row["active"]
    regs, mem, scale, exp = make_state(rng, kind, reg, v, unbits(row["motion"]))
    patched.rng = rng
    patched.ret = ret_bits
    patched.set_state(regs, mem, scale)
    patched.mu.mem_write(patched.pool, bytes([active]))
    patched.mu.mem_write(patched.pool + 0x18, struct.pack("<I", row["motion"]))
    got = patched.run(rva, (rva + len(raw), EM4D_OUT) if kind == "em4d" else (rva + len(raw),))
    call = patched.call
    want, stop, helper, note = expected(orig, kind, rva, raw, regs, mem, scale, active,
                                        ret_bits, exp)
    got[MXCSR] &= ~0x3F
    want[MXCSR] &= ~0x3F
    diff = [NAMES[j] for j, (a, b) in enumerate(zip(got, want)) if a != b]
    if diff or patched.stop != stop or patched.memory() != orig.memory():
        raise ValueError(f"main+{rva:X} ({kind}, active {active}): registers {diff}, exit "
                         f"{patched.stop:X}/{stop:X}, memory equal "
                         f"{patched.memory() == orig.memory()}")
    if (call is None) != (helper is None):
        raise ValueError(f"main+{rva:X}: helper call {call}, expected {helper}")
    if call:
        t = struct.unpack_from("<f", mem, 0x1C if kind == "cut" else 0xC)[0]
        ok = (call["rsp_mod"] == 8 and call["shadow"] and call["rcx"] == OBJ and
              call["xmm1"] == bits(t) and call["fn"] == kind)
        if kind == "cut":
            ok &= call["r8d"] == struct.unpack_from("<I", mem, 0x18)[0]
        else:
            ok &= call["xmm2"] == regs[X0] & 0xFFFFFFFF
        if not ok:
            raise ValueError(f"main+{rva:X}: helper arguments {call}")
    return note


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dll", type=Path, default=ROOT / ".build" / "bin" / "dinput8.dll")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--break", dest="broken", choices=("snap", "cross"))
    args = ap.parse_args()
    h = parse_header()
    c = h["constants"]
    main_path = Path(GAME) / "main.dll"
    raw = main_path.read_bytes()
    if hashlib.sha1(raw).hexdigest() != h["sha"]:
        raise ValueError("main.dll SHA-1 differs from the generated header")
    work = args.out or Path(tempfile.mkdtemp(prefix="okami_exact_triggers_"))
    work.mkdir(parents=True, exist_ok=True)
    base, pool_base = runtime_test(args.dll.resolve(), main_path.resolve(), work.resolve(),
                                   args.broken)

    # The pool and the jumps, independently relocated.
    loaded = (work / "pool.bin").read_bytes()
    pool = bytearray(c["PoolSize"])
    pool[c["DataOffset"]:c["DataOffset"] + len(h["code"])] = h["code"]
    for field, nxt, target in h["fixups"]:
        struct.pack_into("<i", pool, field, base + target - (pool_base + nxt))
    live = slice(c["Active"], c["DataOffset"])
    if pool[c["DataOffset"]:] != loaded[c["DataOffset"]:]:
        raise ValueError("loaded pool differs from independently relocated header")
    fns = struct.unpack_from("<QQ", loaded, c["FnCut"])
    if not all(fns) or fns[0] == fns[1]:
        raise ValueError(f"helper addresses {fns}")
    pool[live] = loaded[live]
    struct.pack_into("<QQ", pool, c["FnCut"], FAKE_CUT, FAKE_AGE)
    pe = pefile.PE(data=raw)
    pe.relocate_image(base)
    img = bytes(pe.get_memory_mapped_image())
    patches = []
    for rva, stub, bs, _kind in h["sites"]:
        if img[rva:rva + len(bs)] != bs:
            raise ValueError(f"patched at main+{rva:X}, but the original bytes differ")
        jmp = b"\xe9" + struct.pack("<i", pool_base + stub - (base + rva + 5))
        patches.append((rva, jmp + b"\xcc" * (len(bs) - 5)))
    if b"".join(j for _, j in patches) != (work / "sites.bin").read_bytes():
        raise ValueError("loaded detours differ from independently calculated jumps")
    if args.broken == "cross":
        stubs = {kind: stub for _rva, stub, _bs, kind in h["sites"] if kind != "age"}
        for kind, old, new in (("et99", "0f 2e c9", "0f 2e cc"), ("em59", "0f 2e c0", "0f 2e c4"),
                               ("em4d", "0f 2f fa", "0f 2f f8")):
            at = pool.index(bytes.fromhex(old), stubs[kind], stubs[kind] + 0xA0)
            pool[at:at + 3] = bytes.fromhex(new)

    ticks, problems, snaps, runs = check_calls(work / "ticks.csv")
    cut_calls = sum(1 for k in runs if k[1] == "cut")
    print(f"helpers: {len(ticks)} ticks, {sum(len(v) for v in runs.values())} paced or "
          f"recorded calls over {len(runs)} clocks, {snaps} integer landings")
    for p in problems[:12]:
        print("  " + p)
    if problems:
        raise ValueError(f"{len(problems)} helper problems")
    if not snaps or not cut_calls:
        raise ValueError("no integer landings exercised")
    cases = {t["case"] for t in ticks}
    need = {"fixed30", "fixed60", "fixed120", "variable60", "variable144", "variable165",
            "variable240", "vrr", "hitch", "slowmo", "f9_mid", "f9_off", "f9_on"}
    if not need <= cases:
        raise ValueError(f"missing cases {need - cases}")
    print("helpers match the model bit for bit; fixed rates add 1/N; "
          "every paced integer reached once")

    orig = Emu(img, base, pool_base)
    patched = Emu(img, base, pool_base, patches, bytes(pool))
    rng = random.Random(args.seed)
    orig.rng = rng
    checks, notes = {}, {}
    for j, row in enumerate(ticks):
        per = 12 if row["case"].startswith("fixed") or j % 7 == 0 else 2
        for site in h["sites"]:
            for v in range(per):
                variant = rng.randrange(1000) if per == 2 else v + 12 * (j % 9)
                ret_bits = bits(f32(rng.uniform(-50, 50)))
                try:
                    note = check_stub(orig, patched, site, row, rng, variant, ret_bits)
                except (ValueError, UcError) as exc:
                    raise ValueError(f"{row['case']} tick {row['i']}: {exc}") from exc
                checks[row["case"]] = checks.get(row["case"], 0) + 1
                if note:
                    key = f"{site[3]} {note}"
                    notes[key] = notes.get(key, 0) + 1
    for want in ("close clamp", "open clamp", "et99 cross", "em59 cross", "em4d cross"):
        if not notes.get(want):
            raise ValueError(f"{want} never exercised")
    print("Unicorn states: " + ", ".join(f"{k}={v}" for k, v in checks.items()))
    print("intended changes: " + ", ".join(f"{k}={v}" for k, v in sorted(notes.items())))
    print(f"exact triggers verified: {sum(checks.values())} stub runs across all 15 sites")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError) as exc:
        print(f"FAIL {exc}")
        raise SystemExit(1)
