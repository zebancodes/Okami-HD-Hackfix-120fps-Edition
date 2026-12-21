#!/usr/bin/env python3
"""Run the player camera's follow fix against real main.dll in Unicorn.

The DLL maps the image, runs the real installs of the mode constants and the
camera follow (after a rolled-back and a stranded attempt), and records what
the mode constants' update leaves in the fix's pool in each fps state. Here:

  * the pool and the patched bytes are rebuilt from src/camera_follow.h and
    must equal the installed ones;
  * each state's mirror is the stock blend 2 - (2 - g)^ts while the fix is on
    and the table's value while it is off;
  * every retargeted table read runs and loads that value (the stock slot at
    mode 2), and exactly what the original loads while the fix is off;
  * 4818E0 runs whole: off, bit for bit the original; on, +3AC eased in stock
    units, bit for bit a float32 model of the intended arithmetic, with the
    callee-saved registers and the stack kept;
  * 47A746 loads 1 - (1 - F)^ts on, F off, and changes nothing else;
  * the camera target is then followed in real time, frame by frame through
    the emulated 4818E0 and 47A746, idle, running and dashing, at fixed 30,
    60 and 120 and at variable rates with 20% jitter: its blend per 1/30 s
    must be the stock 30 fps blend. The current code's figures are printed
    beside it.

    .venv/Scripts/python tools/verify_camera_follow.py [--break consumer|speed|mirror]

--break consumer skips 47A746's conversion, --break speed drops the 1/ts of
the speed term, --break mirror checks the mirror as if it held the table's
g^ts; each must fail.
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
import sys
import tempfile

import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UcError
from unicorn import x86_const as X

from gamedir import GAME

ROOT = Path(__file__).resolve().parents[1]
PAGE = 0x1000
CAM, PLAYER, STACK, RET = 0x1000000, 0x1004000, 0x2000000, 0x3000000
TIME_SCALE, MODE, PLAYER_SLOT = 0xB6AC38, 0xB6AC45, 0xB6B2D0
FOLLOW_ENTRY, FOLLOW_RATE, CONSUMER, CONSUMER_END = 0x4818E0, 0x3AC, 0x47A746, 0x47A74E
SPEEDS = {"idle": 0.0, "run": 4.2, "dash": 6.9}   # pl00+E48 per stock tick
CALLEE_SAVED = ("RBX", "RBP", "RSI", "RDI", "R12", "R13", "R14", "R15")
GPRS = ("RAX", "RCX", "RDX", "RBX", "RBP", "RSI", "RDI", "R8", "R9", "R10", "R11",
        "R12", "R13", "R14", "R15")


def reg(name):
    return getattr(X, "UC_X86_REG_" + name)


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def fbits(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def bitsf(b):
    return struct.unpack("<f", struct.pack("<I", b))[0]


def align(n):
    return (n + PAGE - 1) & -PAGE


def parse_header():
    text = (ROOT / "src" / "camera_follow.h").read_text(encoding="ascii")

    def block(name):
        return re.search(rf"\b{name}\[\] = \{{(.*?)\n\}};", text, re.S).group(1)

    def raw(s):
        return bytes(int(b, 16) for b in re.findall(r"0x([0-9A-F]{2})\b", s))

    consts = {k: int(v, 16) for k, v in re.findall(r"kCameraFollow(\w+) = 0x([0-9A-F]+);", text)}
    entries = [int(e, 16) for e in re.findall(r"0x([0-9A-F]+),", block("kCameraFollowEntries"))]
    reads = []
    for rva, n, disp, rip, entry, bs in re.findall(
            r"\{0x(\w+), (\d+), (\d+), (\d), (\d), \{([^{}]+)\}\}", block("kCameraFollowReads")):
        reads.append(dict(rva=int(rva, 16), len=int(n), disp=int(disp), rip=int(rip),
                          entry=int(entry), orig=raw(bs)[:int(n)]))
    detours = []
    for rva, stub, n, bs in re.findall(r"\{0x(\w+), 0x(\w+), (\d+), \{([^{}]+)\}\}",
                                       block("kCameraFollowDetours")):
        detours.append(dict(rva=int(rva, 16), stub=int(stub, 16), len=int(n), orig=raw(bs)))
    fixups = [tuple(int(v, 16) for v in row.split(", "))
              for row in re.findall(r"\{([^{}]+)\}", block("kCameraFollowFixups"))]
    sha = re.search(r'CAMERA_FOLLOW_MAIN_SHA1 "([0-9a-f]+)"', text).group(1)
    return dict(consts=consts, entries=entries, reads=reads, detours=detours, fixups=fixups,
                code=raw(block("kCameraFollowCode")), sha=sha)


def runtime_test(dll, main, out):
    local = out / "dinput8.dll"
    shutil.copy2(dll, local)
    lib = ctypes.WinDLL(str(local))
    fn = lib.OkamiCameraFollowSelfTest
    fn.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
    fn.restype = ctypes.c_int
    rc = fn(str(main).encode("mbcs"), str(out).encode("mbcs"))
    report = (out / "report.txt").read_text(encoding="ascii")
    print(report.rstrip())
    if rc:
        raise ValueError(f"DLL self-test failed ({rc})")
    return [int(re.search(rf"^{name} (\w+)$", report, re.M).group(1), 16)
            for name in ("main", "pool")]


class Emu:
    def __init__(self, image, base, pool_base=None, pool=b""):
        self.mu = Uc(UC_ARCH_X86, UC_MODE_64)
        self.base = base
        self.pool_base = pool_base
        self.mu.mem_map(base, align(len(image)))
        self.mu.mem_write(base, bytes(image))
        for at in (CAM, PLAYER):
            self.mu.mem_map(at, PAGE)
        self.mu.mem_map(STACK, 4 * PAGE)
        self.mu.mem_map(RET, PAGE)
        self.mu.mem_write(RET, b"\xF4")
        if pool:
            self.mu.mem_map(pool_base, align(len(pool)))
            self.mu.mem_write(pool_base, bytes(pool))
        self.mu.mem_write(base + PLAYER_SLOT, struct.pack("<Q", PLAYER))

    def wf(self, at, x):
        self.mu.mem_write(at, struct.pack("<f", x))

    def rf(self, at):
        return struct.unpack("<f", bytes(self.mu.mem_read(at, 4)))[0]

    def state(self, table, ts, mode):
        """The table's slots, the engine's time scale and the mode byte."""
        for e, (fast, stock) in table.items():
            self.mu.mem_write(self.base + e, struct.pack("<II", fast, stock))
        self.mu.mem_write(self.base + TIME_SCALE, struct.pack("<I", ts))
        self.mu.mem_write(self.base + MODE, bytes([mode]))

    def pool(self, active, pairs, offset):
        self.mu.mem_write(self.pool_base, bytes([active]))
        self.mu.mem_write(self.pool_base + offset, b"".join(struct.pack("<II", *p) for p in pairs))

    def seed(self, rng):
        regs = {n: rng.getrandbits(64) for n in GPRS}
        xmm = {i: rng.getrandbits(128) for i in range(16)}
        for n, v in regs.items():
            self.mu.reg_write(reg(n), v)
        for i, v in xmm.items():
            self.mu.reg_write(reg("XMM%d" % i), v)
        return regs, xmm

    def xmm(self, i):
        return self.mu.reg_read(reg("XMM%d" % i))

    def follow(self, f, speed, rng):
        """Call 4818E0 on the camera; +3AC afterwards."""
        self.wf(CAM + FOLLOW_RATE, f)
        self.wf(PLAYER + 0xE48, speed)
        regs, xmm = self.seed(rng)
        rsp = STACK + 2 * PAGE - 8
        self.mu.mem_write(rsp, struct.pack("<Q", RET))
        self.mu.reg_write(X.UC_X86_REG_RSP, rsp)
        self.mu.reg_write(X.UC_X86_REG_RCX, CAM)
        self.mu.emu_start(self.base + FOLLOW_ENTRY, RET, count=400)
        if self.mu.reg_read(X.UC_X86_REG_RIP) != RET:
            raise ValueError("4818E0 did not return")
        kept = all(self.mu.reg_read(reg(n)) == regs[n] for n in CALLEE_SAVED)
        kept &= all(self.xmm(i) == xmm[i] for i in range(6, 16))
        kept &= self.mu.reg_read(X.UC_X86_REG_RSP) == rsp + 8
        if not kept:
            raise ValueError("4818E0 changed a callee-saved register or the stack")
        return self.rf(CAM + FOLLOW_RATE)

    def consumer(self, f, rng):
        """Run 47A746 with rdi = camera: (xmm3 low, everything else unchanged?)."""
        self.wf(CAM + FOLLOW_RATE, f)
        regs, xmm = self.seed(rng)
        regs["RDI"] = CAM
        self.mu.reg_write(X.UC_X86_REG_RDI, CAM)
        rsp = STACK + 2 * PAGE - 0x48
        self.mu.reg_write(X.UC_X86_REG_RSP, rsp)
        before = bytes(self.mu.mem_read(STACK + 2 * PAGE - 0x40, 0x40))
        self.mu.emu_start(self.base + CONSUMER, self.base + CONSUMER_END, count=600)
        if self.mu.reg_read(X.UC_X86_REG_RIP) != self.base + CONSUMER_END:
            raise ValueError("47A746 did not reach 47A74E")
        same = all(self.mu.reg_read(reg(n)) == regs[n] for n in GPRS)
        same &= all(self.xmm(i) == xmm[i] for i in range(16) if i != 3)
        same &= self.mu.reg_read(X.UC_X86_REG_RSP) == rsp
        same &= bytes(self.mu.mem_read(STACK + 2 * PAGE - 0x40, 0x40)) == before
        x3 = self.xmm(3)
        return bitsf(x3 & 0xFFFFFFFF), same and (x3 >> 32) == 0

    def read(self, r, mode):
        """What a retargeted read (or 482B40's reads through rsi) loads."""
        self.mu.reg_write(X.UC_X86_REG_RAX, self.base)
        self.mu.reg_write(X.UC_X86_REG_RCX, mode - 1)
        at = self.base + r["rva"]
        self.mu.emu_start(at, at + r["len"], count=1)
        if r["rip"]:
            rsi = self.mu.reg_read(X.UC_X86_REG_RSI)
            return [struct.unpack("<f", bytes(self.mu.mem_read(rsi + 4 * (mode - 1) + d, 4)))[0]
                    for d in (0x10, 0x18)]
        dst = {0x47A63E: 11, 0x47A790: 2}.get(r["rva"], 6)
        return [bitsf(self.xmm(dst) & 0xFFFFFFFF)]


def follow_model(f, speed, ts, g1, g2, ease):
    """The follow stub's arithmetic in float32, operation by operation."""
    k1 = f32(g1 - 1.0)
    thr = f32(ts * f32(3.9))
    t = k1
    if speed > thr:
        t = f32(f32(f32(f32(speed - thr) / ts) * k1) + f32(g2 - 1.0))
    return f32(f32(f32(t - f) * f32(ease - 1.0)) + f)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dll", type=Path, default=ROOT / ".build" / "bin" / "dinput8.dll")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--break", dest="broken", choices=("consumer", "speed", "mirror"))
    args = ap.parse_args()
    h = parse_header()
    c = h["consts"]
    main_path = Path(GAME) / "main.dll"
    raw = main_path.read_bytes()
    if hashlib.sha1(raw).hexdigest() != h["sha"]:
        raise ValueError("main.dll SHA-1 differs from the generated header")
    work = args.out or Path(tempfile.mkdtemp(prefix="okami_camera_follow_"))
    work.mkdir(parents=True, exist_ok=True)
    base, pool_base = runtime_test(args.dll.resolve(), main_path.resolve(), work.resolve())

    # the pool and the patched bytes, rebuilt independently
    shipped = pefile.PE(data=raw).get_memory_mapped_image()
    pe = pefile.PE(data=raw)
    pe.relocate_image(base)
    img = bytearray(pe.get_memory_mapped_image())
    pool = bytearray(c["PoolSize"])
    struct.pack_into("<fff", pool, c["Zero"], 0.0, 1.0, -1.0)
    for i, e in enumerate(h["entries"]):
        pool[c["Pairs"] + 8 * i:c["Pairs"] + 8 * i + 8] = shipped[e:e + 8]
    co = c["CodeOffset"]
    pool[co:co + len(h["code"])] = h["code"]
    for field, nxt, target in h["fixups"]:
        struct.pack_into("<i", pool, field, base + target - (pool_base + nxt))
    if pool != (work / "pool.bin").read_bytes():
        raise ValueError("installed pool differs from the independently relocated header")
    sites = bytearray()
    patched_img = bytearray(img)
    for r in h["reads"]:
        if img[r["rva"]:r["rva"] + r["len"]] != r["orig"]:
            raise ValueError(f"main+{r['rva']:X}: original bytes differ")
        pair = pool_base + c["Pairs"] + 8 * r["entry"]
        d = pair - (base + r["rva"] + r["len"]) if r["rip"] else pair - base
        b = bytearray(r["orig"])
        struct.pack_into("<i", b, r["disp"], d)
        sites += b
        patched_img[r["rva"]:r["rva"] + r["len"]] = b
    for dt in h["detours"]:
        if img[dt["rva"]:dt["rva"] + dt["len"]] != dt["orig"]:
            raise ValueError(f"main+{dt['rva']:X}: original bytes differ")
        b = b"\xE9" + struct.pack("<i", pool_base + dt["stub"] - (base + dt["rva"] + 5))
        b += b"\xCC" * (dt["len"] - 5)
        sites += b
        patched_img[dt["rva"]:dt["rva"] + dt["len"]] = b
    if sites != (work / "sites.bin").read_bytes():
        raise ValueError("installed site bytes differ from the independently computed ones")
    print(f"pool ({len(h['code'])} bytes of code, {len(h['fixups'])} fixups) and "
          f"{len(h['reads'])} reads + {len(h['detours'])} detours match the header")

    code = bytearray(pool)
    if args.broken == "consumer":
        stub = next(d["stub"] for d in h["detours"] if d["rva"] == CONSUMER)
        call = code.index(b"\xE8", stub + 8)
        code[call:call + 5] = b"\x90" * 5
    elif args.broken == "speed":
        stub = next(d["stub"] for d in h["detours"] if d["rva"] != CONSUMER)
        div = code.index(b"\xF3\x0F\x5E\xE5", stub)
        code[div:div + 4] = b"\x0F\x1F\x40\x00"
    orig = Emu(img, base)
    patched = Emu(patched_img, base, pool_base, code)
    rng = random.Random(args.seed)
    entries = h["entries"]
    stock_g = {e: struct.unpack_from("<f", shipped, e + 4)[0] for e in entries}

    with (work / "states.csv").open(newline="") as f:
        rows = list(csv.DictReader(f))
    problems = []
    cases = 0
    for row in rows:
        name = row["state"]
        fps, muted, enabled = int(row["fps"]), int(row["muted"]), int(row["enabled"])
        ts_bits = int(row["ts"], 16)
        ts = bitsf(ts_bits)
        mode = 2 if fps == 30 else 1
        want_active = enabled and fps != 30 and not muted and 0.0 < ts < 1.0
        active = int(row["active"])
        if active != want_active:
            problems.append(f"{name}: active {active}, want {int(want_active)}")
        pairs, table = [], {}
        for i, e in enumerate(entries):
            fast, stock, tab = (int(row[f"{k}{i}"], 16) for k in ("fast", "stock", "table"))
            table[e] = (tab, fbits(stock_g[e]))
            if args.broken == "mirror" and want_active:
                fast = tab
            pairs.append((fast, stock))
            g = stock_g[e]
            if stock != fbits(g):
                problems.append(f"{name}: {e:X} mirror's stock slot {bitsf(stock)}")
            want = f32(2.0 - f32(math.pow(f32(2.0 - g), ts))) if want_active else bitsf(tab)
            if abs(bitsf(fast) - want) > (3e-7 if want_active else 0.0):
                problems.append(f"{name}: {e:X} mirror {bitsf(fast)!r}, want {want!r}")
        for emu in (orig, patched):
            emu.state(table, ts_bits, mode)
        patched.pool(active, pairs, c["Pairs"])

        # the reads, at the live mode and at mode 2 (the stock slot)
        for r in h["reads"]:
            for m in (mode, 2):
                got, was = patched.read(r, m), orig.read(r, m)
                if r["rip"]:
                    want = [bitsf(pairs[2 + k][m - 1]) for k in range(2)]
                else:
                    want = [bitsf(pairs[r["entry"]][m - 1])]
                if got != want or (not active and got != was):
                    problems.append(f"{name}: main+{r['rva']:X} mode {m} loads {got}, "
                                    f"want {want} (original {was})")
                if active and m == 1:
                    for k, v in enumerate(got):
                        g = stock_g[entries[2 + k] if r["rip"] else entries[r["entry"]]]
                        per_tick = 1.0 - (1.0 - (v - 1.0)) ** (1.0 / ts)
                        if abs(per_tick - (g - 1.0)) > 2e-5:
                            problems.append(f"{name}: main+{r['rva']:X} blend {per_tick:.6f} "
                                            f"a stock tick, stock {g - 1.0:.6f}")
                cases += 1

        # the follow rate, every speed regime around the 3.9 threshold
        g1, g2 = stock_g[entries[0]], stock_g[entries[1]]
        for v in (0.0, 1.0, 3.9, 3.95, 4.2, 6.9, 8.2, 15.0):
            for fr in (0.0, 0.1, 0.18, 0.45, 0.9):
                speed = f32(v * ts)
                got = patched.follow(fr, speed, rng)
                was = orig.follow(fr, speed, rng)
                if active:
                    want = follow_model(f32(fr), speed, ts, g1, g2, bitsf(pairs[0][0]))
                else:
                    want = was
                if fbits(got) != fbits(want):
                    problems.append(f"{name}: 4818E0 v={v} F={fr}: {got!r}, want {want!r}")
                cases += 1
        # the consumer
        for fr in (0.0, 0.05, 0.1, 0.18, 0.45, 0.99, 1.0, 1.3, -0.1):
            got, same = patched.consumer(fr, rng)
            was, _ = orig.consumer(fr, rng)
            if not same:
                problems.append(f"{name}: 47A746 F={fr} changed another register or the stack")
            if active:
                # F >= 1 is left alone, as the turn hook leaves a snap
                one_minus = f32(1.0 - f32(fr))
                want = 1.0 - one_minus ** ts if one_minus > 0.0 else f32(fr)
                ok = abs(got - want) <= 3e-6
            else:
                want, ok = was, fbits(got) == fbits(was)
            if not ok:
                problems.append(f"{name}: 47A746 F={fr}: {got!r}, want {want!r}")
            cases += 1
    print(f"{len(rows)} states, {cases} emulated cases of the reads, 4818E0 and 47A746")

    # the target followed in real time, frame by frame
    def pairs_at(ts, active):
        out = []
        for e in entries:
            g = stock_g[e]
            fast = f32(2.0 - f32(math.pow(f32(2.0 - g), ts))) if active else f32(g ** ts)
            out.append((fbits(fast), fbits(g)))
        return out

    def run(emu, frames, speed, fixed):
        """Per-stock-tick blend of the target, after +3AC settles."""
        f = 0.1
        rem, span = 1.0, 0.0
        for n, ts in enumerate(frames):
            mode = 2 if ts == 1.0 else 1
            table = {e: (fbits(f32(stock_g[e] ** ts)) if mode == 1 else fbits(stock_g[e]),
                         fbits(stock_g[e])) for e in entries}
            emu.state(table, fbits(ts), mode)
            if emu.pool_base:
                emu.pool(int(fixed and ts < 1.0), pairs_at(ts, fixed and ts < 1.0), c["Pairs"])
            f = emu.follow(f, f32(speed * ts), rng)
            w, _ = emu.consumer(f, rng)
            if n >= len(frames) // 2:
                rem *= 1.0 - w
                span += ts
        return 1.0 - rem ** (1.0 / span)

    jitter = random.Random(args.seed + 1)
    # 4 s each: +3AC settles in the first 2 (0.9^60 of its start left)
    seqs = [("30", [1.0] * 120), ("60", [0.5] * 240), ("120", [0.25] * 480),
            ("150", [0.2] * 600), ("182", [0.165] * 728)]
    for hz in (150, 182):
        s0 = 30.0 / hz
        seqs.append((f"{hz}+-20%", [f32(s0 * jitter.uniform(0.8, 1.2)) for _ in range(4 * hz)]))
    print("target follow, blend per stock tick (stock 30 fps / current / fixed):")
    for label, speed in SPEEDS.items():
        stock = run(orig, [1.0] * 120, speed, False)
        line = [f"  {label:5} stock {stock:.4f}"]
        for name, frames in seqs:
            current = run(orig, frames, speed, False)
            fixed = run(patched, frames, speed, True)
            line.append(f"{name} {current:.4f}/{fixed:.4f}")
            if abs(fixed - stock) > 2e-4:
                problems.append(f"follow {label} at {name}: {fixed:.5f} a stock tick, "
                                f"stock {stock:.5f}")
        print("  ".join(line))
    for e, what in ((0x7A82C0, "distance"), (0x7A8330, "yaw"), (0x7A82D0, "pitch"),
                    (0x7A82D8, "height/pitch")):
        g = stock_g[e]
        line = [f"  {what:12} g={g:.2f} stock {g - 1:.4f}"]
        for ts in (0.5, 0.25, 0.2, 0.165):
            cur = 1.0 - (1.0 - (f32(g ** ts) - 1.0)) ** (1.0 / ts)
            fix = 1.0 - (2.0 - f32(2.0 - f32(math.pow(f32(2.0 - g), ts)))) ** (1.0 / ts)
            line.append(f"ts {ts} {cur:.4f}/{fix:.4f}")
        print("  ".join(line))

    for p in problems[:20]:
        print("  PROBLEM " + p)
    if problems:
        raise ValueError(f"{len(problems)} problem(s)")
    print("camera follow verified")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError, UcError) as exc:
        print(f"FAIL {exc}")
        raise SystemExit(1)
