#!/usr/bin/env python3
"""Verify the task waits (src/task_waits.h) against the game's code.

1. Bytes. The DLL's own installer (OkamiTaskWaitSelfTest, on a mapped
   main.dll) must produce the pool that an independent relocation of the
   header gives; every call it takes over must reach its stub entry (a pause
   or a loop's pass) with its opcode (call or tail jump) unchanged;
   flower_tick's call of the task manager must reach the tick entry, the
   step's call of the fiber setup the start entry; the skip check's two reads
   and the step's countdown must be a jmp to their pool code and int3 to
   their end. Its per-tick update must write the skip byte every tick: 0
   unless the fix is on with a stock context, then at a fixed rate 1 on all
   but one tick in N (N = fps over the context's rate), under VariableDt 1 on
   a tick no stock pulse lands on or a repeated tick; in every fps / context
   / switch / key / hook / rate state. A failed write must leave what stays
   in with the skip byte 0.

2. The stubs, under Unicorn, from random machine states. The wait's two
   entries must reach main+4567C0 with every register, the flags, the stack
   and the return address as they found them (edx the length as called), the
   entry's byte +14 set to 1 and nothing else of the entry changed, and count
   the call (a pause: its stock ticks; a loop: a pass). The start entry
   must clear +14 and reach the fiber setup the same way. The step's
   countdown (run from the patched main+4566C6) over random entries, tags,
   kill flags, skip bytes and lengths (0, 1, 2, 40000, 0xFFFF among them):
   held (on to 456703, the word and the tag as they were) exactly when the
   tag is set, the kill flag clear and the skip byte 1; otherwise the word
   loses 1 (0 becomes 0xFFFF, as stock), on to 456703 while it is not 0, and
   to the wake path 4566D1 with the tag cleared when it is; every register
   but rax as it was.

3. What a pause and a pass last, the step's countdown emulated tick after
   tick at fixed 30, 60 and 120 (in play and in a 60 Hz menu) and under
   VariableDt at 144, 165 and 240 Hz and jittered between 90 and 165 Hz
   (with repeated ticks): a paced pause of n ticks wakes on the n-th stock
   tick after it began, a paced wait(1) loop makes one pass a stock tick, an
   unpaced wait of n wakes after n ticks (also right after a paced one on the
   same entry), and a paced task killed during a held tick (KillAllAndRun:
   kill flag, countdown 1) wakes in the same run.

4. The skip latch, under Unicorn, tick after tick: the tick entry (run where
   flower_tick calls the task manager) must reach main+456530 with rcx, rdx,
   r8, r9, rsp and every callee-saved register as it found them; the two
   windows run in main+13A7D0 (patched) must leave r8 pointing at the press
   words ORed with the accumulator and rax the upper word ORed with it, every
   other register as it was. At fixed 30, 60 and 120 and under VariableDt at
   75 to 360 Hz and jittered, with the skip check arming and disarming: a
   reader on each stock tick sees exactly the presses since the stock tick
   before (so every press once, on the first stock tick at or after it, and
   never twice), less those before a disarm; with the skip byte 0 every tick
   every read is the live words.

5. The selection, from the code: tools/survey_task_waits.py run again and
   gen_task_waits.select must pick exactly the header's calls with the same
   entries, and each must be a call or jump of the wait in the shipped
   main.dll.

    .venv/Scripts/python tools/verify_task_waits.py
    --break tag|kill|clear|hist leaves the entries' tag unset, the gate's kill
    bypass out, the wake's tag clear out, or the accumulator never reset on
    the tick after a stock tick, and must fail.
"""
import argparse
import ctypes
import hashlib
import os
import random
import re
import shutil
import struct
import sys
import tempfile

import pefile
from unicorn import UcError
from unicorn import x86_const as U

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from gamedir import GAME  # noqa: E402
import verify_menu_transitions as vmt  # noqa: E402  (the emulator and state helpers)

ROOT = os.path.dirname(HERE)
HDR = os.path.join(ROOT, "src", "task_waits.h")
BASE, POOL = vmt.BASE, vmt.POOL
RET = 0x7E0000000100
ENTRY = 0x30000000        # the simulated tasks' cTaskEntry array
STRIDE = 0x70
CALLEE_SAVED = ("rbx", "rbp", "rsi", "rdi", "r12", "r13", "r14", "r15")


def parse_header(path=HDR):
    text = open(path, encoding="utf-8").read()

    def const(name):
        return int(re.search(r"\b%s\s*=\s*(-?0x[0-9a-fA-F]+|-?\d+)" % name, text).group(1), 0)

    def block(name):
        return re.search(r"\b%s\[\]\s*=\s*\{(.*?)\n\};" % name, text, re.S).group(1)

    code = bytes(int(x, 16) for x in re.findall(r"0x([0-9A-F]{2})\b", block("kTaskWaitCode")))
    fixups = [tuple(int(v, 0) for v in r.split(","))
              for r in re.findall(r"\{(0x[0-9A-F]+, 0x[0-9A-F]+, 0x[0-9A-F]+)\}",
                                  block("kTaskWaitFixups"))]
    sites = [(int(a, 16), int(rel), int(t), int(op, 16), int(e)) for a, rel, t, op, e in
             re.findall(r"\{0x([0-9A-F]+), (-?\d+), (\d+), 0x([0-9A-F]{2}), (\d)\}",
                        block("kTaskWaitSites"))]
    windows = []
    for a, n, orig, c in re.findall(r"\{0x([0-9A-F]+), (\d+), \{([0-9A-Fx, ]+)\}, 0x([0-9A-F]+)\}",
                                    block("kTaskWaitWindows")):
        raw = bytes(int(x, 16) for x in orig.split(","))
        assert len(raw) == int(n)
        windows.append((int(a, 16), raw, int(c, 16)))
    names = dict(skip_off="kTaskWaitSkipOffset", armed="kTaskWaitArmedOffset",
                 last_skip="kTaskWaitLastSkipOffset", pauses="kTaskWaitPausesOffset",
                 ticks="kTaskWaitTicksOffset", loops="kTaskWaitLoopsOffset",
                 held="kTaskWaitHeldOffset", acc="kTaskWaitAccOffset",
                 scratch="kTaskWaitScratchOffset", code_off="kTaskWaitCodeOffset",
                 pause="kTaskWaitPauseEntry", loop="kTaskWaitLoopEntry",
                 start="kTaskWaitStartEntry", gate="kTaskWaitGateEntry",
                 tick="kTaskWaitTickEntry", size="kTaskWaitPoolSize", wait="kTaskWaitRva",
                 manager="kTaskManagerRva", press="kTaskPressRva", skip="kTaskSkipStateRva",
                 tag="kTaskEntryTagOffset", kill="kTaskEntryKillOffset",
                 hold="kTaskStepHoldRva", wake="kTaskStepWakeRva",
                 tick_call="kTaskWaitTickCallRva", tick_rel="kTaskWaitTickCallRel",
                 start_call="kTaskWaitStartCallRva", fiber="kTaskFiberSetupRva",
                 start_rel="kTaskWaitStartCallRel")
    out = {k: const(v) for k, v in names.items()}
    out.update(sha=re.search(r'TASK_WAITS_MAIN_SHA1\s+"([0-9a-f]+)"', text).group(1),
               code=code, fixups=fixups, sites=sites, windows=windows)
    out["gate_rva"] = next(rva for rva, _o, c in windows if c == out["gate"])
    out["gate_len"] = next(len(o) for rva, o, c in windows if c == out["gate"])
    return out


def relocated_pool(hdr, main_base, pool_base):
    pool = bytearray(hdr["size"])
    co = hdr["code_off"]
    pool[co:co + len(hdr["code"])] = hdr["code"]
    for field, nxt, target in hdr["fixups"]:
        rel = main_base + target - (pool_base + nxt)
        assert -2 ** 31 <= rel < 2 ** 31
        struct.pack_into("<i", pool, field, rel)
    return pool


def on_of(fps, mode, fix, muted, shadow, hook, complete):
    return bool(fix and not muted and shadow and hook and complete and fps != 30 and
                mode in (1, 2))


def want_skip(fps, mode, fix, muted, shadow, hook, complete, var, fc, pulse, dup):
    """updateTaskWaits, as specified"""
    if not on_of(fps, mode, fix, muted, shadow, hook, complete):
        return 0
    if var:
        return 1 if (not pulse or dup) else 0
    n = fps // (60 if mode == 1 else 30)
    return 1 if n > 1 and fc & (n - 1) else 0


def entry_of(hdr, e):
    return hdr["loop"] if e else hdr["pause"]


def check_install(args, hdr, path):
    problems = []
    work = tempfile.mkdtemp(prefix="okami_task_waits_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    lib = ctypes.WinDLL(dll)
    fn = lib.OkamiTaskWaitSelfTest
    fn.argtypes, fn.restype = [ctypes.c_char_p, ctypes.c_char_p], ctypes.c_int
    rc = fn(path.encode("mbcs"), work.encode("mbcs"))
    report = open(os.path.join(work, "report.txt")).read()
    lines = [ln for ln in report.strip().splitlines()]
    print("DLL self-test (rc %d): %s" % (rc, lines[-1]))
    if rc:
        print(report)
        return ["DLL self-test failed"], 0
    vals = dict(ln.split(None, 1) for ln in lines if len(ln.split()) == 2)
    main_base, pool_base = int(vals["main"], 16), int(vals["pool"], 16)
    installed = open(os.path.join(work, "pool.bin"), "rb").read()
    want = relocated_pool(hdr, main_base, pool_base)
    co = hdr["code_off"]
    if installed[co:] != bytes(want[co:]):
        problems.append("installed stub differs from the independently relocated header")
    patched = open(os.path.join(work, "patched.bin"), "rb").read()
    k = 0
    for rva, _rel, _t, op, e in hdr["sites"]:
        b = patched[k:k + 5]
        k += 5
        to = main_base + rva + 5 + struct.unpack_from("<i", b, 1)[0]
        if b[0] != op or to != pool_base + entry_of(hdr, e):
            problems.append("installed main+%X does not reach its stub entry with its opcode" %
                            rva)
    for call, entry, what in ((hdr["tick_call"], hdr["tick"], "flower_tick's call of the "
                               "task manager"),
                              (hdr["start_call"], hdr["start"], "the step's call of the fiber "
                               "setup")):
        b = patched[k:k + 5]
        k += 5
        if b[0] != 0xE8 or main_base + call + 5 + struct.unpack_from("<i", b, 1)[0] != \
                pool_base + entry:
            problems.append("%s does not reach its entry" % what)
    for rva, orig, code in hdr["windows"]:
        n = len(orig)
        b = patched[k:k + n]
        k += n
        if b[0] != 0xE9 or b[5:] != b"\xCC" * (n - 5) or \
                main_base + rva + 5 + struct.unpack_from("<i", b, 1)[0] != pool_base + code:
            problems.append("main+%X is not a jmp to its window and int3 to its end" % rva)
    rows = 0
    for ln in open(os.path.join(work, "modes.csv")).read().splitlines()[1:]:
        v = [int(x) for x in ln.split(",")]
        rows += 1
        w = want_skip(*v[:11])
        if v[11] != w:
            problems.append("mode row %s: skip %d, want %d" % (ln, v[11], w))
    print("1. install: stub, %d calls, the task manager's and the step's calls, %d windows and "
          "%d control states checked; %s" % (len(hdr["sites"]), len(hdr["windows"]), rows,
                                              lines[-2]))
    return problems, rows


def broken_pool(hdr, broken):
    pool = relocated_pool(hdr, BASE, POOL)
    code = bytes(pool)
    if broken == "tag":
        # both entries: mov byte [rcx + 14], 0 instead of 1
        for e in (hdr["pause"], hdr["loop"]):
            assert code[e:e + 4] == b"\xC6\x41" + bytes([hdr["tag"], 1])
            pool[e + 3] = 0
    if broken == "kill":
        # the gate's jne past a set kill flag: two nops
        g = hdr["gate"]
        assert code[g:g + 5] == b"\x80\x7B" + bytes([hdr["kill"], 0, 0x75])
        pool[g + 4:g + 6] = b"\x90\x90"
    if broken == "clear":
        # the wake's mov byte [rbx + 14], 0: four nops
        k = code.find(b"\xC6\x43" + bytes([hdr["tag"], 0]), hdr["gate"])
        assert hdr["gate"] < k < hdr["tick"]
        pool[k:k + 4] = b"\x90" * 4
    if broken == "hist":
        # the tick entry's jne keep after cmp [last skip], 0: always jmp
        k = code.find(b"\x80\x3D", hdr["tick"])
        assert code[k + 7] == 0x75
        pool[k + 7] = 0xEB
    return pool


def emu_regs(emu):
    return {n: emu.reg(n) for n in vmt.GPR_NAMES}


def flags(emu):
    return emu.mu.reg_read(U.UC_X86_REG_EFLAGS) & vmt.FLAG_MASK


def hwrite(emu, addr, data):
    """a host write, its pages mapped first (demand-filled as the code's own)"""
    for pg in range(addr & ~(vmt.PAGE - 1), addr + len(data), vmt.PAGE):
        emu.map_page(pg)
    emu.mu.mem_write(addr, data)


def ptr(rnd):
    return (0x200000000 + rnd.randrange(0, 1 << 32)) & ~0xF


def check_entries(img, hdr, rnd, states, broken):
    """the wait's two entries and the start entry"""
    problems, runs = [], 0
    edges = [0, 1, 2, 3, 30, 470, 40000, 0x7FFF, 0x8000, 0xFFFE, 0xFFFF]
    pool = broken_pool(hdr, broken)
    for name, entry, target, tag_after in (("pause", hdr["pause"], hdr["wait"], 1),
                                            ("loop", hdr["loop"], hdr["wait"], 1),
                                            ("start", hdr["start"], hdr["fiber"], 0)):
        for k in range(states):
            length = edges[k] if k < len(edges) else rnd.randrange(0, 0x10000)
            st = vmt.random_state(rnd)
            st["rcx"] = ptr(rnd)
            emu = vmt.Emu(img, pool, seed=st["mem_seed"])
            vmt.load_state(emu, st, 0x1000)
            emu.set_reg("rdx", (st["rdx"] & ~0xFFFFFFFF) | length)
            rcx = st["rcx"]
            ent = bytearray(rnd.randbytes(STRIDE))
            ent[hdr["tag"]] = rnd.choice((0, 1)) if name != "start" else 1
            hwrite(emu, rcx, bytes(ent))
            rsp = emu.reg("rsp")
            emu.mu.mem_write(rsp, struct.pack("<Q", RET))
            before, fl = emu_regs(emu), flags(emu)
            cnt = {o: struct.unpack_from("<I", pool, hdr[o])[0] for o in ("pauses", "ticks",
                                                                          "loops")}
            emu.stop_outside = (POOL, POOL)
            emu.exit = None
            tag = "%s entry, length %d" % (name, length)
            runs += 1
            try:
                emu.mu.emu_start(POOL + entry, 0, count=64)
            except UcError as e:
                problems.append("%s: fault %s" % (tag, e))
                continue
            if emu.exit != BASE + target:
                problems.append("%s: left the stub at %s" % (tag, emu.exit))
                continue
            after = emu_regs(emu)
            for r in vmt.GPR_NAMES:
                if after[r] != before[r]:
                    problems.append("%s: %s changed" % (tag, r))
            if flags(emu) != fl:
                problems.append("%s: the flags changed" % tag)
            if struct.unpack("<Q", emu.mu.mem_read(after["rsp"], 8))[0] != RET:
                problems.append("%s: the return address is not on top" % tag)
            got = bytearray(emu.mu.mem_read(rcx, STRIDE))
            if got[hdr["tag"]] != tag_after:
                problems.append("%s: +%X is %d, want %d" % (tag, hdr["tag"], got[hdr["tag"]],
                                                             tag_after))
            got[hdr["tag"]] = ent[hdr["tag"]]
            if got != ent:
                problems.append("%s: the entry changed beyond its tag" % tag)
            moved = {o: (struct.unpack("<I", emu.mu.mem_read(POOL + hdr[o], 4))[0] - v) &
                     0xFFFFFFFF for o, v in cnt.items()}
            want = {"pauses": 0, "ticks": 0, "loops": 0}
            if name == "pause":
                want.update(pauses=1, ticks=length)
            elif name == "loop":
                want.update(loops=1)
            if moved != want:
                problems.append("%s: counters moved by %s, want %s" % (tag, moved, want))
    return problems, runs


class Gate:
    """One address space with the step's countdown patched, for gate runs."""

    def __init__(self, img, hdr, pool, seed):
        self.hdr = hdr
        patched = bytearray(img)
        g, n = hdr["gate_rva"], hdr["gate_len"]
        patched[g] = 0xE9
        struct.pack_into("<i", patched, g + 1, POOL + hdr["gate"] - (BASE + g + 5))
        patched[g + 5:g + n] = b"\xCC" * (n - 5)
        self.emu = vmt.Emu(patched, pool, seed=seed)

    def set_skip(self, v):
        self.emu.mu.mem_write(POOL + self.hdr["skip_off"], bytes([v]))

    def run(self, rbx, st=None):
        """the step's state-1 branch for the entry at rbx: 'hold' or 'wake'"""
        emu, hdr = self.emu, self.hdr
        if st is not None:
            vmt.load_state(emu, dict(st, mem_seed=0), 0x1000)
        else:
            emu.set_reg("rsp", vmt.STACK_TOP - 0x1000 - 0x28)
        emu.set_reg("rbx", rbx)
        emu.stop_outside = (BASE + hdr["gate_rva"], BASE + hdr["gate_rva"] + 5)
        emu.exit = None
        emu.mu.emu_start(BASE + hdr["gate_rva"], 0, count=64)
        if emu.exit == BASE + hdr["hold"]:
            return "hold"
        if emu.exit == BASE + hdr["wake"]:
            return "wake"
        return "exit %s" % emu.exit


def check_gate(img, hdr, rnd, states, broken):
    problems, runs = [], 0
    gate = Gate(img, hdr, broken_pool(hdr, broken), rnd.getrandbits(32))
    emu = gate.emu
    words = [0, 1, 2, 3, 40000, 0x7FFF, 0x8000, 0xFFFF]
    combos = [(t, k, s) for t in (0, 1) for k in (0, 1, 0xA7) for s in (0, 1)]
    for i in range(max(states, len(combos) * len(words))):
        if i < len(combos) * len(words):
            (tag_v, kill_v, skip_v), word = combos[i % len(combos)], words[i // len(combos)]
        else:
            tag_v, kill_v, skip_v = rnd.choice((0, 1)), rnd.choice((0, 0, 1, rnd.randrange(256))), \
                rnd.choice((0, 1))
            word = rnd.randrange(0, 0x10000)
        st = vmt.random_state(rnd)
        rbx = ptr(rnd)
        ent = bytearray(rnd.randbytes(STRIDE))
        ent[hdr["tag"]], ent[hdr["kill"]] = tag_v, kill_v
        struct.pack_into("<H", ent, 0x12, word)
        hwrite(emu, rbx, bytes(ent))
        gate.set_skip(skip_v)
        held0 = struct.unpack("<I", emu.mu.mem_read(POOL + hdr["held"], 4))[0]
        st["rbx"] = rbx
        st["rsp"] = vmt.STACK_TOP - 0x1000 - 0x28
        vmt.load_state(emu, dict(st, mem_seed=0), 0x1000)
        before = emu_regs(emu)
        runs += 1
        tagn = "gate tag %d kill %d skip %d word %d" % (tag_v, kill_v, skip_v, word)
        try:
            out = gate.run(rbx)
        except UcError as e:
            problems.append("%s: fault %s" % (tagn, e))
            continue
        after = emu_regs(emu)
        for r in vmt.GPR_NAMES:
            if r != "rax" and after[r] != before[r]:
                problems.append("%s: %s changed" % (tagn, r))
        got = bytearray(emu.mu.mem_read(rbx, STRIDE))
        gw = struct.unpack_from("<H", got, 0x12)[0]
        held = tag_v and not kill_v and skip_v
        exp = bytearray(ent)
        if held:
            want_out = "hold"
        else:
            nw = (word - 1) & 0xFFFF
            struct.pack_into("<H", exp, 0x12, nw)
            want_out = "hold" if nw else "wake"
            if not nw:
                exp[hdr["tag"]] = 0
        if out != want_out:
            problems.append("%s: %s, want %s" % (tagn, out, want_out))
        if got != exp:
            problems.append("%s: entry word %d tag %d, want word %d tag %d" % (
                tagn, gw, got[hdr["tag"]], struct.unpack_from("<H", exp, 0x12)[0],
                exp[hdr["tag"]]))
        held1 = struct.unpack("<I", emu.mu.mem_read(POOL + hdr["held"], 4))[0]
        if (held1 - held0) & 0xFFFFFFFF != (1 if held else 0):
            problems.append("%s: the held count moved by %d" % (tagn, held1 - held0))
    return problems, runs


# ---------------------------------------------------------------------------
# rates: the skip byte tick by tick
# ---------------------------------------------------------------------------

def fixed_rate(fps, ctx, ticks):
    """the skip byte per tick at a fixed rate, as updateTaskWaits writes it"""
    mode = 1 if ctx == 60 else 2
    out = []
    for fc in range(1, ticks + 1):
        s = want_skip(fps, mode, 1, 0, 1, 1, 1, 0, fc, 1, 0)
        out.append(s)
    return out


def variable_rate(rnd, hz_lo, hz_hi, ctx, ticks, dup_p=0.03):
    """skip per tick under VariableDt: a stock pulse lands when the virtual
    clock crosses a 1/ctx boundary; a repeated tick holds"""
    out, t = [], rnd.random() / ctx
    for _ in range(ticks):
        dup = rnd.random() < dup_p
        if dup:
            out.append(want_skip(144, 2 if ctx == 30 else 1, 1, 0, 1, 1, 1, 1, 0, 1, 1))
            continue
        hz = rnd.uniform(hz_lo, hz_hi)
        t2 = t + 1.0 / hz
        pulse = int(t2 * ctx) > int(t * ctx)
        t = t2
        out.append(want_skip(144, 2 if ctx == 30 else 1, 1, 0, 1, 1, 1, 1, 0,
                             1 if pulse else 0, 0))
    return out


def rate_profiles(rnd, ticks):
    profs = []
    for fps in (30, 60, 120):
        profs.append(("fixed %d, play" % fps, fixed_rate(fps, 30, ticks)))
    for fps in (60, 120):
        profs.append(("fixed %d, 60 Hz menu" % fps, fixed_rate(fps, 60, ticks)))
    for hz in (144, 165, 240):
        profs.append(("variable %d Hz" % hz, variable_rate(rnd, hz, hz, 30, ticks)))
    profs.append(("variable 90-165 Hz", variable_rate(rnd, 90, 165, 30, ticks)))
    profs.append(("variable 90-165 Hz, 60 Hz menu", variable_rate(rnd, 90, 165, 60, ticks)))
    return profs


class Task:
    def __init__(self, idx, script):
        self.addr = ENTRY + STRIDE * idx
        self.script = list(script)   # [(kind, n)]: kind pause, loop, plain, kill
        self.cur = None
        self.start = 0
        self.done = []
        self.kill_at = None


def check_durations(img, hdr, rnd, ticks, broken):
    """the step's countdown, tick after tick, under each rate"""
    problems, report = [], []
    pool = broken_pool(hdr, broken)
    lengths = sorted({t for _r, _rel, t, _op, e in hdr["sites"] if t and not e})
    sample = [x for x in (1, 2, 5, 30, 60, 90) if x in lengths] or lengths[:4]
    runs = 0
    for name, skips in rate_profiles(rnd, ticks):
        gate = Gate(img, hdr, pool, rnd.getrandbits(32))
        emu = gate.emu
        hwrite(emu, ENTRY, bytes(STRIDE * 8))
        # four tasks: paced pauses then an unpaced wait on the same entry; a
        # wait(1) loop; unpaced waits; a paced task killed while held
        scripts = [
            [("pause", n) for n in sample] + [("plain", 3), ("pause", 2), ("plain", 1)],
            [("loop", 1)] * 40,
            [("plain", n) for n in (1, 2, 7, 30)],
            [("kill", 500)],
        ]
        tasks = [Task(i, sc) for i, sc in enumerate(scripts)]

        def begin(task, f):
            if not task.script:
                task.cur = None
                return
            kind, n = task.script.pop(0)
            task.cur, task.start = (kind, n), f
            # the wait: the stub's tag (paced kinds), then 4567C0's word
            if kind != "plain":
                st = {r: 0 for r in vmt.GPR_NAMES}
                st.update(rcx=task.addr, rdx=n, rsp=vmt.STACK_TOP - 0x1000 - 8, flags=2,
                          xmm=[0] * 16, mem_seed=0)
                vmt.load_state(emu, st, 0x1000)
                emu.mu.mem_write(st["rsp"], struct.pack("<Q", RET))
                emu.stop_outside = (POOL, POOL)
                emu.exit = None
                emu.mu.emu_start(POOL + (hdr["loop"] if kind == "loop" else hdr["pause"]), 0,
                                 count=64)
                if emu.exit != BASE + hdr["wait"]:
                    problems.append("%s: the entry left at %s" % (name, emu.exit))
            emu.mu.mem_write(task.addr + 0x12, struct.pack("<H", n))

        for t in tasks:
            begin(t, 0)
        pulses = [0]
        on = any(skips)
        for f, skip in enumerate(skips, 1):
            pulses.append(pulses[-1] + (0 if skip else 1))
            gate.set_skip(skip)
            for t in tasks:
                if t.cur is None:
                    continue
                kind, n = t.cur
                if kind == "kill" and t.kill_at is None and f - t.start >= 7 and \
                        (skip or not on):
                    # KillAllAndRun on a held tick (any tick where none is
                    # held): countdown 1 and the kill flag, then a run
                    emu.mu.mem_write(t.addr + 0x12, struct.pack("<H", 1))
                    emu.mu.mem_write(t.addr + hdr["kill"], b"\x01")
                    t.kill_at = f
                runs += 1
                out = gate.run(t.addr)
                if out == "hold":
                    continue
                if out != "wake":
                    problems.append("%s: the gate left %s" % (name, out))
                    t.cur = None
                    continue
                t.done.append((kind, n, t.start, f))
                emu.mu.mem_write(t.addr + hdr["kill"], b"\x00")
                begin(t, f)
        for t in tasks:
            for kind, n, f0, f1 in t.done:
                p = pulses[f1] - pulses[f0]
                wake_pulse = not skips[f1 - 1]
                what = "%s: %s wait(%d) from tick %d" % (name, kind, n, f0)
                if kind in ("pause", "loop"):
                    if p != n or not wake_pulse:
                        problems.append("%s woke at tick %d after %d stock ticks%s" % (
                            what, f1, p, "" if wake_pulse else ", not on a stock tick"))
                elif kind == "plain":
                    if f1 - f0 != n:
                        problems.append("%s woke after %d ticks" % (what, f1 - f0))
                elif kind == "kill":
                    if f1 != t.kill_at:
                        problems.append("%s: killed at tick %s, woke at tick %d" % (
                            what, t.kill_at, f1))
            if t.cur is not None and t.script:
                problems.append("%s: task %d did not finish its script" % (name, tasks.index(t)))
        kill_done = [d for d in tasks[3].done if d[0] == "kill"]
        if not kill_done:
            problems.append("%s: the killed task never woke" % name)
        loops = [d for d in tasks[1].done]
        report.append("%-32s %4d stock ticks in %d ticks: %d pauses, %d loop passes, %d "
                      "unpaced, %d killed" % (name, pulses[-1], len(skips),
                                              sum(1 for d in tasks[0].done if d[0] == "pause"),
                                              len(loops),
                                              sum(1 for t in tasks for d in t.done
                                                  if d[0] == "plain"), len(kill_done)))
    return problems, report, runs


# ---------------------------------------------------------------------------
# the skip latch
# ---------------------------------------------------------------------------

class Latch:
    """One emulated address space, kept from tick to tick: the patched skip
    check's windows in the image, the pool with its skip byte."""

    def __init__(self, img, hdr, pool, seed):
        self.hdr = hdr
        patched = bytearray(img)
        for rva, orig, code in hdr["windows"]:
            if rva == hdr["gate_rva"]:
                continue
            patched[rva] = 0xE9
            struct.pack_into("<i", patched, rva + 1, POOL + code - (BASE + rva + 5))
            patched[rva + 5:rva + len(orig)] = b"\xCC" * (len(orig) - 5)
        self.emu = vmt.Emu(patched, pool, seed=seed)

    def tick(self, lo, hi, armed, skip, st):
        """flower_tick's call of the task manager, from state st"""
        emu, hdr = self.emu, self.hdr
        emu.mu.mem_write(BASE + hdr["press"], struct.pack("<QQ", lo, hi))
        emu.mu.mem_write(BASE + hdr["skip"], bytes([armed]))
        emu.mu.mem_write(POOL + hdr["skip_off"], bytes([skip]))
        vmt.load_state(emu, dict(st, mem_seed=0), 0x1000)
        rsp = emu.reg("rsp")
        emu.mu.mem_write(rsp, struct.pack("<Q", BASE + hdr["tick_call"] + 5))
        before = emu_regs(emu)
        emu.stop_outside = (POOL, POOL)
        emu.exit = None
        emu.mu.emu_start(POOL + hdr["tick"], 0, count=200)
        after = emu_regs(emu)
        top = struct.unpack("<Q", emu.mu.mem_read(after["rsp"], 8))[0]
        return before, after, emu.exit, top

    def window(self, rva, st):
        emu = self.emu
        vmt.load_state(emu, dict(st, mem_seed=0), 0x1000)
        before = emu_regs(emu)
        emu.stop_outside = (BASE + rva, BASE + rva + 5)
        emu.exit = None
        emu.mu.emu_start(BASE + rva, 0, count=64)
        return before, emu_regs(emu), emu.exit

    def read(self, rnd):
        """what main+13A7D0 reads for the press words: (lo via the lea
        window, hi via the lea window, hi via the mov window), and problems"""
        probs = []
        reads = [w for w in self.hdr["windows"] if w[0] != self.hdr["gate_rva"]]
        (lea_rva, _o, _c), (mov_rva, _o2, _c2) = reads
        before, after, exit_ = self.window(lea_rva, vmt.random_state(rnd))
        if exit_ != BASE + lea_rva + 7:
            probs.append("the lea window left at %s" % exit_)
        for r in vmt.GPR_NAMES:
            if r != "r8" and after[r] != before[r]:
                probs.append("the lea window changed %s" % r)
        lo, hi1 = struct.unpack("<QQ", self.emu.mu.mem_read(after["r8"], 16))
        before, after, exit_ = self.window(mov_rva, vmt.random_state(rnd))
        if exit_ != BASE + mov_rva + 7:
            probs.append("the mov window left at %s" % exit_)
        for r in vmt.GPR_NAMES:
            if r != "rax" and after[r] != before[r]:
                probs.append("the mov window changed %s" % r)
        return (lo, hi1, after["rax"]), probs


def latch_profiles(rnd, ticks):
    profs = [("fixed %d" % fps, fixed_rate(fps, 30, ticks)) for fps in (30, 60, 120)]
    for hz in (75, 144, 360):
        profs.append(("variable %d Hz" % hz, variable_rate(rnd, hz, hz, 30, ticks)))
    profs.append(("variable 75-360 Hz", variable_rate(rnd, 75, 360, 30, ticks)))
    profs.append(("variable 90-165 Hz, 60 Hz menu", variable_rate(rnd, 90, 165, 60, ticks)))
    return profs


def check_latch(img, hdr, rnd, ticks, broken):
    problems, runs = [], 0
    saved = {"rcx", "rdx", "r8", "r9", "rsp"} | set(CALLEE_SAVED)
    names = []
    for name, skips in latch_profiles(rnd, ticks):
        names.append(name)
        lt = Latch(img, hdr, broken_pool(hdr, broken), rnd.getrandbits(32))
        live, armed_seq, reads = [], [], []
        armed = 0
        for t, skip in enumerate(skips):
            # a press on about one tick in five; the skip check arms and
            # disarms now and then
            lo = rnd.getrandbits(64) if rnd.random() < 0.2 else 0
            hi = rnd.getrandbits(64) if rnd.random() < 0.2 else 0
            if rnd.random() < 0.08:
                armed = 0 if armed else rnd.choice((1, 1, 0xFF))
            live.append((lo, hi))
            armed_seq.append(armed)
            before, after, exit_, top = lt.tick(lo, hi, armed, skip, vmt.random_state(rnd))
            runs += 1
            if exit_ != BASE + hdr["manager"]:
                problems.append("%s tick %d: the tick entry left at %s" % (name, t, exit_))
                continue
            if top != BASE + hdr["tick_call"] + 5:
                problems.append("%s tick %d: the return address is not on top" % (name, t))
            for r in saved:
                if after[r] != before[r]:
                    problems.append("%s tick %d: the tick entry changed %s" % (name, t, r))
            got, probs = lt.read(rnd)
            problems += ["%s tick %d: %s" % (name, t, p) for p in probs]
            reads.append(got)
        # each stock tick's read: exactly the presses since the stock tick
        # before, less those before a disarm (the tick the armed byte fell)
        prev_reader = -1
        last_disarm = -1
        for t, skip in enumerate(skips):
            if t and armed_seq[t - 1] and not armed_seq[t]:
                last_disarm = t
            lo_r, hi1_r, hi_r = reads[t]
            if hi1_r != hi_r:
                problems.append("%s tick %d: the two windows' upper words differ" % (name, t))
            if skip:
                continue
            want_lo = want_hi = 0
            for u in range(max(prev_reader + 1, last_disarm, 0), t + 1):
                want_lo |= live[u][0]
                want_hi |= live[u][1]
            if (lo_r, hi_r) != (want_lo, want_hi):
                miss = (want_lo & ~lo_r) | (want_hi & ~hi_r)
                extra = (lo_r & ~want_lo) | (hi_r & ~want_hi)
                problems.append("%s stock tick at %d: %s%s" % (
                    name, t, "misses %X " % miss if miss else "",
                    "holds %X it should not (seen before or dropped)" % extra if extra else ""))
            prev_reader = t
        if not any(skips):
            for t in range(len(skips)):
                if (reads[t][0], reads[t][2]) != live[t]:
                    problems.append("%s tick %d: a read differs from the live words" % (name, t))
    return problems, runs, names


def check_selection(img, hdr):
    import survey_task_waits as stw
    import gen_task_waits as gtw
    rows, sproblems = stw.audit()
    want = {(int(r["site"], 16), e) for r, e, _why in gtw.select(rows)}
    got = {(s[0], s[4]) for s in hdr["sites"]}
    problems = ["survey: " + p for p in sproblems]
    problems += ["main+%X (entry %d) should be taken over and is not" % a
                 for a in sorted(want - got)]
    problems += ["main+%X (entry %d) is taken over but the selection does not pick it" % a
                 for a in sorted(got - want)]
    for rva, rel, _t, op, _e in hdr["sites"]:
        b = bytes(img[rva:rva + 5])
        if b[0] != op or struct.unpack_from("<i", b, 1)[0] != rel or \
                rva + 5 + rel != hdr["wait"]:
            problems.append("main+%X is not the call or jump of the wait the header says" % rva)
    b = bytes(img[hdr["tick_call"]:hdr["tick_call"] + 5])
    if b[0] != 0xE8 or struct.unpack_from("<i", b, 1)[0] != hdr["tick_rel"] or \
            hdr["tick_call"] + 5 + hdr["tick_rel"] != hdr["manager"]:
        problems.append("main+%X is not flower_tick's call of the task manager" % hdr["tick_call"])
    b = bytes(img[hdr["start_call"]:hdr["start_call"] + 5])
    if b[0] != 0xE8 or struct.unpack_from("<i", b, 1)[0] != hdr["start_rel"] or \
            hdr["start_call"] + 5 + hdr["start_rel"] != hdr["fiber"]:
        problems.append("main+%X is not the step's call of the fiber setup" % hdr["start_call"])
    for rva, orig, _c in hdr["windows"]:
        if bytes(img[rva:rva + len(orig)]) != orig:
            problems.append("main+%X is not the window the header says" % rva)
    return problems, len(rows)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--states", type=int, default=400)
    ap.add_argument("--ticks", type=int, default=160)
    ap.add_argument("--sim-ticks", type=int, default=2400)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--break", dest="broken", choices=("tag", "kill", "clear", "hist"))
    args = ap.parse_args()
    hdr = parse_header()
    path = os.path.join(GAME, "main.dll")
    raw = open(path, "rb").read()
    if hashlib.sha1(raw).hexdigest() != hdr["sha"]:
        sys.exit("main.dll is not the binary the header describes")
    img = bytearray(pefile.PE(data=raw, fast_load=True).get_memory_mapped_image())
    problems, _rows = check_install(args, hdr, path)
    rnd = random.Random(args.seed)
    eprob, eruns = check_entries(img, hdr, rnd, args.states, args.broken)
    gprob, gruns = check_gate(img, hdr, rnd, args.states, args.broken)
    problems += eprob + gprob
    print("2. stubs: %d entry runs (pause, loop, start), %d gate runs, %d problems" % (
        eruns, gruns, len(eprob) + len(gprob)))
    dprob, drep, druns = check_durations(img, hdr, rnd, args.sim_ticks, args.broken)
    problems += dprob
    print("3. durations: %d gate runs, %d problems" % (druns, len(dprob)))
    for ln in drep:
        print("   " + ln)
    lprob, lruns, lnames = check_latch(img, hdr, rnd, args.ticks, args.broken)
    problems += lprob
    print("4. skip latch: %d ticks run (%s), %d problems" % (lruns, "; ".join(lnames),
                                                             len(lprob)))
    cprob, ncalls = check_selection(img, hdr)
    problems += cprob
    print("5. selection: %d calls surveyed, %d taken over (%d loop waits), %d problems" % (
        ncalls, len(hdr["sites"]), sum(1 for s in hdr["sites"] if s[4]), len(cprob)))
    for p in problems[:25]:
        print("   PROBLEM " + p)
    print("\n%s" % ("FAILED: %d problems" % len(problems) if problems else "all checks passed"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
