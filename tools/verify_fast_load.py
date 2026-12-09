#!/usr/bin/env python3
"""Prove fast loading offline (dinput8_proxy.cpp, "Fast loading" and the
loading watch's update hook).

While an area change's loading screen, or the boot's, is up and its loader is
not done, the patch lets the frames run as fast as they can be made, shows one
a slot, and runs the screen's own update once a slot. These are the facts that
rests on.

1. The screen's task (main+437360): each pass calls the screen's update
   (vtable slot 3) and draw (slot 4), leaves when the done byte (B31981, the
   test at 437428) and the open byte (B31980, at 437431) are both set, and
   otherwise waits one frame (4567C0(task, 1)).
2. The bytes: open (437030) sets B31980 = 1 and B31981 = 0, unless the screen
   is already open; done (437110) sets B31981 = 1. Every other write to them
   clears them. So "open and not done" is the window from open to done.
3. The area change: bit 15 of main+B6B2AC is set only by the change's setup
   (4896DE) and cleared only by the area loader once it is done (494A3E). The
   file manager's own NOW LOADING screen (its opens at 1AF6DD and 1AFB9F) is
   only reached with that bit clear. The boot's screen: bit 4 of main+B6B2B0
   is set only by the boot load (4B52ED, just before its open at 4B5310) and
   cleared by the screen's close (43726D) and its task's exit (43749D).
4. The screen's game: bit 18 of main+B217C4, read by the screen's "may it
   close" (43714E).
5. The paws: 4003D0 reads the frame counter at 4003E0 (frame_clocks.h gives
   the read H(10,0)), steps +70 when it reads 0 mod 10 (`inc dword [rbx+70]`
   at 40059A, world_anims.h's count) and stores a qword 0 at +70 once the
   count passes 7; the screen's state 1 update (4005E0) jumps to it while
   bit 18 is clear.
6. The source: the constants and the bytes the install checks, and
   FastLoading on by default.
7. The DLL's own self-test (OkamiFastLoadSelfTest), on main.dll mapped and
   never run: the install, fastLoadFrame's truth table, the once-a-slot
   cadence, and the paw clock against the screen's own step at the rate
   through the real frameClockStep.

    .venv/Scripts/python tools/verify_fast_load.py [--dll .build/bin/dinput8.dll]
    --break bit14   expects the area change on bit 14 and must FAIL
    --break phase   starts the self-test's paw clock without its phase; FAIL
"""
import argparse
import ctypes
import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import xrefs  # noqa: E402
from gamedir import GAME  # noqa: E402

ROOT = os.path.dirname(HERE)
PROXY = os.path.join(ROOT, "src", "dinput8_proxy.cpp")
CLOCKS = os.path.join(ROOT, "src", "frame_clocks.h")
WORLD = os.path.join(ROOT, "src", "world_anims.h")
BASE = 0x180000000
OPEN, DONE, AREA, GAME_FLAGS = 0xB31980, 0xB31981, 0xB6B2AC, 0xB217C4
LOOP, WAIT, OPEN_FN, DONE_FN = 0x437360, 0x4567C0, 0x437030, 0x437110
AREA_SET, AREA_CLEAR = 0x4896DE, 0x494A3E
KIND, BOOT_SET, BOOT_OPEN, KIND_CLEARS = 0xB6B2B0, 0x4B52ED, 0x4B5310, (0x43726D, 0x43749D)
FILE_OPENS = (0x1AF6DD, 0x1AFB9F)
PAWS_FN, PAWS_READ, PAWS_STEP, STATE1_FN = 0x4003D0, 0x4003E0, 0x40059A, 0x4005E0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--break", dest="broken", choices=("bit14", "phase"))
    args = ap.parse_args()
    area_bit = 14 if args.broken == "bit14" else 15

    pe, base, img, text = xrefs.load_bin("main.dll")
    insns = xrefs.cached_insns("main.dll")
    at = {a - base: (m, o, s) for a, m, o, s in insns}
    order = [a - base for a, m, o, s in insns]
    index = {r: i for i, r in enumerate(order)}
    fails = []

    def ok(cond, what):
        print("%s %s" % ("ok  " if cond else "FAIL", what))
        if not cond:
            fails.append(what)

    def target(rva):
        m, o, s = at[rva]
        t = xrefs.rip_target((rva + base, m, o, s))
        return None if t is None else t - base

    def ins(rva):
        m, o, s = at.get(rva, ("?", "?", 0))
        return ("%s %s" % (m, o)).strip()

    def after(rva, n):  # the n instructions from rva on
        i = index[rva]
        return [(order[j],) + at[order[j]] for j in range(i, min(i + n, len(order)))]

    # 1. the screen's task
    loop = after(LOOP, 70)
    calls = [(r, o) for r, m, o, s in loop if m == "call"]
    upd = [r for r, o in calls if o == "qword ptr [rax + 0x18]"]
    drw = [r for r, o in calls if o == "qword ptr [rax + 0x20]"]
    ok(at.get(0x437428, ("",))[0] == "cmp" and target(0x437428) == DONE and
       at.get(0x437431, ("",))[0] == "cmp" and target(0x437431) == OPEN and
       "0" == at[0x437428][1].split(",")[-1].strip() == at[0x437431][1].split(",")[-1].strip(),
       "the task leaves on done (437428) and open (437431): %s; %s" % (ins(0x437428),
                                                                   ins(0x437431)))
    ok(upd == [0x437411] and drw == [0x437425] and ins(0x437446) == "call 0x%x" % (BASE + WAIT)
       and ins(0x437441) == "mov edx, 1",
       "each pass: update (slot 3) at %s, draw (slot 4) at %s, then 4567C0(task, 1)"
       % ([hex(r) for r in upd], [hex(r) for r in drw]))

    # 2. the bytes
    writes = []
    for a, m, o, s in insns:
        t = xrefs.rip_target((a, m, o, s))
        if t is not None and t - base in (OPEN, DONE) and m == "mov" and o.startswith("byte ptr"):
            writes.append((a - base, t - base, int(o.split(",")[-1], 0)))
    sets = [(r, t, v) for r, t, v in writes if v]
    ok(sets == [(0x43707B, OPEN, 1), (DONE_FN, DONE, 1)],
       "only open (43707B) sets B31980 and only done (437110) sets B31981: %s"
       % [("%X" % r, "%X" % t, v) for r, t, v in sets])
    ok((0x437082, DONE, 0) in writes and ins(0x437034).startswith("cmp byte ptr") and
       target(0x437034) == OPEN and at[0x43703B][0] == "jne",
       "open clears done (437082) and returns if the screen is open (437034)")
    ok(all(v == 0 for r, t, v in writes if (r, t, v) not in sets),
       "every other write clears: %s" % ["%X" % r for r, t, v in writes if not v])

    # 3. the area change's bit
    def bit_ops(rva32, bit):
        # `mov edx, [X]; mov ecx, edx; <op> ecx, imm; mov eax, edx; lock
        # cmpxchg [X], ecx`: the ops on the register the cmpxchg stores, back
        # to the copy of the old value
        found = []
        for i, (a, m, o, s) in enumerate(insns):
            t = xrefs.rip_target((a, m, o, s))
            if t is None or t - base != rva32 or not m.endswith("cmpxchg"):
                continue
            reg = o.split(",")[-1].strip()
            for b2, m2, o2, s2 in reversed(insns[max(0, i - 6):i]):
                if o2.split(",")[0].strip() != reg:
                    continue
                if m2 == "mov":
                    break
                mo = re.match(r"\w+, (0x[0-9a-f]+|\d+)$", o2)
                if not mo:
                    continue
                imm = int(mo.group(1), 0)
                if (m2 == "bts" and imm == bit) or (m2 == "or" and imm & (1 << bit)):
                    found.append(("set", a - base))
                elif (m2 == "btr" and imm == bit) or \
                        (m2 == "and" and imm & 0x80000000 and not imm & (1 << bit)):
                    found.append(("clear", a - base))
        return found

    ops = bit_ops(AREA, area_bit)
    ok(ops == [("set", AREA_SET), ("clear", AREA_CLEAR)],
       "bit %d of main+B6B2AC: set only at 4896DE, cleared only at 494A3E: %s"
       % (area_bit, [(k, "%X" % r) for k, r in ops]))
    boot = sorted(bit_ops(KIND, 4), key=lambda x: x[1])
    ok(boot == sorted([("set", BOOT_SET)] + [("clear", r) for r in KIND_CLEARS],
                      key=lambda x: x[1]) and ins(BOOT_OPEN) == "call 0x%x" % (BASE + OPEN_FN),
       "bit 4 of main+B6B2B0: set only by the boot load (4B52ED, then its open at 4B5310), "
       "cleared by the close (43726D) and the task's exit (43749D): %s"
       % [(k, "%X" % r) for k, r in boot])
    for op in FILE_OPENS:
        i = index[op]
        guard = None
        for j in range(i - 1, max(0, i - 40), -1):
            r = order[j]
            m, o, s = at[r]
            if m == "mov" and target(r) == AREA and o.startswith("ecx"):
                guard = r
                break
        seq = after(guard, 5) if guard else []
        good = guard is not None and [x[1] for x in seq[1:5]] == ["mov", "shr", "test", "jne"] \
            and seq[2][2] == "eax, 0x%x" % area_bit and seq[3][2] == "al, 1"
        jumps_past = good and int(seq[4][2], 16) - base > op
        ok(good and jumps_past,
           "the file manager's open at %X is reached only with bit %d clear (%s)"
           % (op, area_bit, "test at %X" % guard if guard else "no test"))

    # 4. the screen's game
    ok(target(0x43714E) == GAME_FLAGS and ins(0x437154) == "shr eax, 0x12" and
       ins(0x437157) == "test al, 1",
       "the screen's game: bit 18 of main+B217C4, read at 43714E")

    # 5. the paws
    clocks = open(CLOCKS).read()
    holds = re.findall(r"\{(\d+), (\d+)\},\s*// slot (\d+): ([0-9A-F ]+)", clocks)
    slot = next((int(sl) for P, e, sl, sites in holds if "4003D6" in sites.split()), None)
    hold = next(((int(P), int(e)) for P, e, sl, sites in holds if "4003D6" in sites.split()),
                None)
    read = re.search(r"\{0x4003E0, 6, 2, (\d+),", clocks)
    ok(target(PAWS_READ) == 0xB6AC20 and ins(PAWS_READ).startswith("mov esi") and read and
       slot is not None and int(read.group(1)) == slot and hold == (10, 0),
       "4003E0 reads the frame counter into esi; frame_clocks.h gives it slot %s, H%s"
       % (slot, hold))
    step = after(0x400596, 3)
    wrap = after(0x40059D, 16)
    ok([x[1:3] for x in step] == [("test", "esi, esi"), ("jne", "0x%x" % (BASE + 0x40059D)),
                                  ("inc", "dword ptr [rbx + 0x70]")],
       "the step: `test esi, esi; jne; inc dword ptr [rbx + 0x70]` at 400596")
    ok(wrap[0][1:3] == ("cmp", "dword ptr [rbx + 0x70], 7") and
       ("xor", "eax, eax") in [x[1:3] for x in wrap] and
       ("mov", "qword ptr [rbx + 0x70], rax") in [x[1:3] for x in wrap],
       "the wrap: past 7, `xor eax, eax; mov qword ptr [rbx + 0x70], rax`")
    world = open(WORLD).read()
    w = re.search(r"\{0x40059A, 0x([0-9A-F]+),", world[world.index("kWorldSites[]"):])
    ok(w is not None and int(w.group(1), 16) == 7,
       "world_anims.h paces the step 40059A as a count (kind 7)")
    ok(ins(0x400700) == "add rsp, 0x40" and ins(0x400705) == "jmp 0x%x" % (BASE + PAWS_FN) and
       ins(0x4005F4) == "je 0x%x" % (BASE + 0x400700),
       "state 1 (4005E0) goes to 4003D0 while bit 18 is clear (4005F4 -> 400705)")

    # 6. the source
    src = open(PROXY, encoding="utf-8").read()
    consts = {k: int(v, 16) for k, v in re.findall(r"(k\w+Rva) = 0x([0-9A-F]+)", src)}
    ok(consts.get("kLoadOpenRva") == OPEN and consts.get("kLoadDoneRva") == DONE and
       consts.get("kAreaChangeRva") == AREA and consts.get("kLoadGameRva") == GAME_FLAGS and
       consts.get("kLoadKindRva") == KIND,
       "the source's constants: open, done, area change, the boot's, the screen's game")
    inst = src[src.index("static void installFastLoad()"):]
    inst = inst[:inst.index("\n}\n")]
    frame = src[src.index("static bool fastLoadFrame()"):][:1400]
    ok(all(s in inst for s in ("0x437428", "0x437431", "0x43714E", "0x4896D0, 0xE9",
                               "0x494A30, 0xF1", "0x4B52E0, kLoadKindRva",
                               "0x437490, kLoadKindRva")) and
       "(*g_areaChange & (1L << %d))" % area_bit in frame and
       "(*g_loadKind & (1L << 4))" in frame and "(1L << 18)" in frame,
       "the install checks 437428, 437431, 43714E, 4896D0 (bts), 494A30 (btr), 4B52E0 (or "
       "0x10) and 437490 (and ~0x10); fastLoadFrame tests bits %d, 4 and 18" % area_bit)
    ok(re.search(r"bool fastLoading = true;", src) is not None and
       re.search(r'"FastLoading", 1, ini\)', src) is not None,
       "FastLoading is on by default (the Config member and loadConfig)")

    # 7. the self-test
    work = tempfile.mkdtemp(prefix="okami_fastload_selftest_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    fn = ctypes.WinDLL(dll).OkamiFastLoadSelfTest
    fn.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
    fn.restype = ctypes.c_int
    rc = fn(os.path.join(GAME, "main.dll").encode("mbcs"), work.encode("mbcs"),
            1 if args.broken == "phase" else 0)
    print(open(os.path.join(work, "report.txt")).read().rstrip())
    ok(rc == 0, "the DLL's self-test (rc %d)" % rc)

    print("fast loading: %s" % ("verified" if not fails else "FAILED (%d)" % len(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
