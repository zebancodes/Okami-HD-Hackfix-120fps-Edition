#!/usr/bin/env python3
"""Prove the engine limiter's cap offline (dinput8_proxy.cpp, applyEngineCap).

The engine paces itself in sub_4B6BF0: GXPacket::update calls the wait
callback 4B52B0 each frame, which loads the frame-skip setting and the
limiter at main+B6C4B8 and jumps there; the cap `mov r8d, 60` (4B6BFD),
divided by the setting when it is above 1, becomes a period through
OSFPSToTicks, and the limiter spins on OSGetTick until that long has passed
since it last returned, then stores now as its start. Its +28 flag would
skip the wait; the other callback, 4B57F0, clears it every frame.

At 60 and 120, while the patch paces, the patch sets the cap half again above
the rate so that the engine's spin never binds; at 30 it is the shipped 60.

1. The code: 4B52B0, 4B57F0 and the limiter's opening, flag test, yield and
   start store decode as described; main+4B64F0/4B64F7 hand the two callbacks
   to GXPacket::update; the source's kEngineCapRva and kFpsImms row name the
   same instruction with the shipped 60.
2. The decision (OkamiEngineCapSelfTest, all 32 states of fps60, fast, fix,
   muted, hooked): the shipped 60 at 30 fps; the rate unless the fix is on,
   not muted and the hook in; then the rate * 3 / 2.
3. The margin: at 60 and 120 the engine's period at the patch's cap is
   shorter than the shortest frame start the patch's grid allows (the period
   less the tolerance it keeps a late frame within, max(period / 4, 0.5 ms),
   paceNext's rule), by 0.25 ms at least; at the rate it is not (so the cap
   matters).

    .venv/Scripts/python tools/verify_engine_limiter.py
    --break loose   expects a quarter above the rate and must FAIL (at 120
                    a quarter above still binds after a late frame)
"""
import argparse
import ctypes
import os
import re
import shutil
import struct
import sys
import tempfile

import capstone
import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from gamedir import GAME  # noqa: E402
import xrefs  # noqa: E402

ROOT = os.path.dirname(HERE)
PROXY = os.path.join(ROOT, "src", "dinput8_proxy.cpp")
LIMITER, WAIT_CB, CLEAR_CB, CAP = 0x4B6BF0, 0x4B52B0, 0x4B57F0, 0x4B6BFD
OBJECT, FLAG = 0xB6C4B8, 0xB6C4E0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--break", dest="broken", choices=("loose",))
    args = ap.parse_args()
    problems = []
    pe, base, img, _text = xrefs.load_bin("main.dll")
    imports = xrefs.import_names(pe)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)

    def lines(at, count):
        out = []
        for i in md.disasm(bytes(img[at:at + 16 * count]), base + at):
            text = ("%s %s" % (i.mnemonic, i.op_str)).strip()
            m = re.search(r"\[rip ([+-]) 0x([0-9a-f]+)\]", i.op_str)
            if m:
                d = int(m.group(2), 16)
                t = i.address + i.size + (d if m.group(1) == "+" else -d)
                name = imports.get(t)
                text = re.sub(r"\[rip [+-] 0x[0-9a-f]+\]",
                              "[%s]" % (name.split("!")[1] if name else "%X" % (t - base)), text)
            if i.mnemonic in ("jmp", "call") and i.op_str.startswith("0x"):
                text = "%s %X" % (i.mnemonic, int(i.op_str, 16) - base)
            out.append(text)
            if len(out) == count:
                break
        return out

    # 1. the code
    want = {
        WAIT_CB: ["movzx edx, byte ptr [rcx + 0x25]", "lea rcx, [%X]" % OBJECT,
                  "jmp %X" % LIMITER],
        CLEAR_CB: ["mov dword ptr [%X], 0" % FLAG, "xor eax, eax", "ret"],
        LIMITER + 0xA: ["mov r9d, edx", "mov r8d, 0x3c", "xor edx, edx", "mov eax, r8d",
                        "div r9d", "cmp r9d, 1", "mov rdi, rcx", "lea rcx, [rbp + 0x30]",
                        "cmova r8d, eax", "mov edx, r8d"],
    }
    for at, expect in want.items():
        got = lines(at, len(expect))
        if got != expect:
            problems.append("main+%X decodes to %s, want %s" % (at, got, expect))
    call = lines(LIMITER + 0x2D, 1)[0]
    if "OSFPSToTicks" not in call:
        problems.append("main+%X is %s, not the call to OSFPSToTicks" % (LIMITER + 0x2D, call))
    if lines(LIMITER + 0x60, 1)[0] != "cmp dword ptr [rdi + 0x28], 0":
        problems.append("main+%X is not the no-wait flag's test" % (LIMITER + 0x60))
    if "OSYieldThread" not in lines(0x4B6CCD, 1)[0]:
        problems.append("main+4B6CCD is not the yield")
    if lines(0x4B6CAB, 1)[0] != "mov edx, 0x10":
        problems.append("main+4B6CAB does not load the 16 ms the limiter yields above")
    if lines(0x4B6D5B, 1)[0] != "mov qword ptr [rdi], rdx":
        problems.append("main+4B6D5B is not the store of the limiter's new start")
    reg = lines(0x4B64F0, 2)
    if reg != ["lea r9, [%X]" % WAIT_CB, "lea r8, [%X]" % CLEAR_CB]:
        problems.append("main+4B64F0 does not hand GXPacket::update the two callbacks: %s" % reg)
    if bytes(img[CAP:CAP + 6]) != b"\x41\xb8\x3c\x00\x00\x00":
        problems.append("main+%X is not 41 B8 3C 00 00 00" % CAP)
    src = open(PROXY, encoding="utf-8").read()
    if not re.search(r"kEngineCapRva = 0x%X;" % CAP, src):
        problems.append("the source's kEngineCapRva is not %X" % CAP)
    if not re.search(r"\{0x%X, 6, 2, 4, 0x3C, 0x78, \"frame limiter cap\"\}" % CAP, src):
        problems.append("the source's kFpsImms has no cap row at %X with 60 / 120" % CAP)
    print("1. code: the callbacks, the limiter's cap / divider / OSFPSToTicks, its flag, "
          "yield and start store, and the cap's bytes and the source's rows")

    # 2. the decision
    work = tempfile.mkdtemp(prefix="okami_engine_cap_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    fn = ctypes.WinDLL(dll).OkamiEngineCapSelfTest
    fn.argtypes, fn.restype = [ctypes.c_char_p], ctypes.c_int
    out = os.path.join(work, "caps.txt")
    if fn(out.encode("mbcs")):
        sys.exit("the self-test failed")
    caps = {}
    for line in open(out):
        fps60, fast, fix, muted, hooked, cap = (int(v) for v in line.split())
        caps[(fps60, fast, fix, muted, hooked)] = cap
        rate = 120 if fast else 60
        loose = rate + rate // 4 if args.broken == "loose" else rate * 3 // 2
        expect = 60 if not fps60 else (loose if fix and not muted and hooked else rate)
        if cap != expect:
            problems.append("state fps60=%d fast=%d fix=%d muted=%d hooked=%d: cap %d, want %d"
                            % (fps60, fast, fix, muted, hooked, cap, expect))
    print("2. decision: %d states" % len(caps))

    # 3. the margin
    for fast, rate in ((0, 60), (1, 120)):
        period = 1000.0 / rate
        shortest = period - max(period / 4.0, 0.5)
        cap = caps.get((1, fast, 1, 0, 1), 0)
        if args.broken == "loose":
            cap = rate + rate // 4
        engine = 1000.0 / cap if cap else 1e9
        if not engine <= shortest - 0.25:
            problems.append("at %d the engine's period at cap %d is %.2f ms, not under the "
                            "patch's shortest frame %.2f ms by 0.25" % (rate, cap, engine,
                                                                       shortest))
        if 1000.0 / rate <= shortest:
            problems.append("at %d the rate itself would not bind: the check proves nothing"
                            % rate)
        print("3. margin at %d: the engine's period %.2f ms against the patch's shortest frame "
              "%.2f ms" % (rate, engine, shortest))
    if caps.get((0, 0, 1, 0, 1)) != 60 or caps.get((0, 1, 1, 0, 1)) != 60:
        problems.append("30 fps does not get the shipped 60")

    for p in problems[:20]:
        print("   PROBLEM " + p)
    print("\n%s" % ("FAILED: %d problems" % len(problems) if problems else
                    "engine limiter verified"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
