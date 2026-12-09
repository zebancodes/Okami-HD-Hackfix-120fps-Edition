#!/usr/bin/env python3
"""Prove the worker yields offline (dinput8_proxy.cpp, installWorkerYields).

flower_kernel's OSYieldThread takes microseconds and jumps to Sleep with
us / 1000 (the multiply by 0x10624DD3 and the shift by 6 are the division),
so a yield of 10 us is Sleep(0), which returns at once whenever nothing else
waits for the core. Two of main.dll's worker loops yield 10 us between polls
and spin a core each for the whole session; FixWorkerSpin makes it 1000 us,
Sleep(1), the yield the engine's other worker loops use.

1. OSYieldThread: the export jumps to a body that computes us / 1000 and
   jumps to Sleep; its arithmetic gives Sleep(0) for 10 us and Sleep(1) for
   the fix's value (and for 1000 at the other workers' sites).
2. The loops: each site is `mov ecx, 10` then `call [OSYieldThread]` through
   main.dll's import, in the loop described: the request slots' thread
   (OSCreateThread at main+1AF9EF with 1B0040 as its proc; after the slot
   walk, the yield, the exit test 1B0650 and back to the top 1B00A4) and the
   package parser's (OSCreateThread at main+14094A with 140590, which calls
   1417A0; the semaphore taken at 1417D6 and given back, the yield, the
   exit flag +10 and back to 1417D6).
3. The census: every OSYieldThread call in main.dll and its argument, as
   this build has them (two at 10 us, the two sites; two at 1000; four at
   1; one at 0, the engine limiter's; six at 16666).
4. The source: kWorkerYields names the two sites, the stock 10 and the
   1000; no other patched range (check_patch_sites.py's all_sites, the
   frame ladder's rows) touches either site's 11 bytes.

    .venv/Scripts/python tools/verify_worker_spin.py
    --break short   takes the fix's value as 999 us (OSYieldThread makes it
                    Sleep(0) again) and must FAIL
"""
import argparse
import contextlib
import io
import os
import re
import struct
import sys

import capstone
import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from gamedir import GAME  # noqa: E402
import xrefs  # noqa: E402

ROOT = os.path.dirname(HERE)
PROXY = os.path.join(ROOT, "src", "dinput8_proxy.cpp")
SITES = {0x1B0158: "the request slots' thread", 0x141A30: "the package parser's thread"}
STOCK_US, FIX_US = 10, 1000
CENSUS = {0x141A35: 10, 0x142A73: 1000, 0x143035: 1, 0x143065: 1, 0x14F6B8: 16666,
          0x14FC05: 16666, 0x14FD25: 16666, 0x151D1D: 1000, 0x151DE5: 1, 0x151E35: 1,
          0x1B015D: 10, 0x4B6282: 16666, 0x4B634B: 16666, 0x4B6399: 16666, 0x4B6CCD: 0}


def os_yield_ms(us):
    """OSYieldThread's arithmetic: edx:eax = us * 0x10624DD3 (imul, signed),
    sar edx, 6, then edx + (edx >> 31): us / 1000 toward zero."""
    edx = (us * 0x10624DD3) >> 32
    edx >>= 6
    return edx + (1 if edx < 0 else 0)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--break", dest="broken", choices=("short",))
    args = ap.parse_args()
    problems = []
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)

    # 1. OSYieldThread
    fk = pefile.PE(os.path.join(GAME, "flower_kernel.dll"))
    fk_base = fk.OPTIONAL_HEADER.ImageBase
    fk_imports = xrefs.import_names(fk)
    exp = {e.name.decode(): e.address for e in fk.DIRECTORY_ENTRY_EXPORT.symbols if e.name}
    thunk = exp.get("OSYieldThread")
    body_rva = None
    if thunk is not None:
        b = fk.get_data(thunk, 5)
        if b[0] == 0xE9:
            body_rva = thunk + 5 + struct.unpack("<i", b[1:5])[0]
    if body_rva is None:
        problems.append("flower_kernel's OSYieldThread export is not a jump")
    else:
        got = []
        for i in md.disasm(fk.get_data(body_rva, 0x20), fk_base + body_rva):
            text = ("%s %s" % (i.mnemonic, i.op_str)).strip()
            m = re.search(r"\[rip \+ 0x([0-9a-f]+)\]", i.op_str)
            if m:
                name = fk_imports.get(i.address + i.size + int(m.group(1), 16), "?")
                text = re.sub(r"\[rip \+ 0x[0-9a-f]+\]", "[%s]" % name.split("!")[-1], text)
            got.append(text)
            if i.mnemonic == "jmp":
                break
        want = ["mov eax, 0x10624dd3", "imul ecx", "sar edx, 6", "mov ecx, edx",
                "shr ecx, 0x1f", "add ecx, edx", "jmp qword ptr [Sleep]"]
        if got != want:
            problems.append("OSYieldThread's body decodes to %s, want %s" % (got, want))
    fix_us = 999 if args.broken == "short" else FIX_US
    for us, ms in ((0, 0), (1, 0), (STOCK_US, 0), (999, 0), (1000, 1), (16666, 16),
                   (200000, 200)):
        if os_yield_ms(us) != ms:
            problems.append("OSYieldThread(%d) sleeps %d ms, want %d" % (us, os_yield_ms(us), ms))
    if os_yield_ms(fix_us) < 1:
        problems.append("the fix's %d us is Sleep(%d): still a spin" % (fix_us, os_yield_ms(fix_us)))
    print("1. OSYieldThread: Sleep(us / 1000); %d us -> Sleep(%d), %d us -> Sleep(%d)"
          % (STOCK_US, os_yield_ms(STOCK_US), fix_us, os_yield_ms(fix_us)))

    # 2. the loops
    pe, base, img, _text = xrefs.load_bin("main.dll")
    imports = xrefs.import_names(pe)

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
            if i.mnemonic in ("jmp", "call", "je", "jne") and i.op_str.startswith("0x"):
                text = "%s %X" % (i.mnemonic, int(i.op_str, 16) - base)
            out.append(text)
            if len(out) == count:
                break
        return out

    want = {
        0x1AF9E1: ["lea rdx, [1B0040]", "mov rcx, qword ptr [rdi + 0x12f8]",
                   "call qword ptr [OSCreateThread]"],
        0x1B0158: ["mov ecx, 0xa", "call qword ptr [OSYieldThread]", "lea rdx, [rsp + 0x20]",
                   "mov rcx, rdi", "call 1B0650", "cmp dword ptr [rax], 0", "je 1B00A4"],
        0x1B00F8: ["mov rcx, qword ptr [rdi + 0x1300]", "call qword ptr [OSWaitSemaphore]"],
        0x140924: ["lea rdx, [140590]"],
        0x14094A: ["call qword ptr [OSCreateThread]"],
        0x140590: ["sub rsp, 0x28", "call 1417A0"],
        0x1417D6: ["mov rcx, qword ptr [r15 + 8]", "call qword ptr [OSWaitSemaphore]"],
        0x141A26: ["mov rcx, qword ptr [r15 + 8]", "call qword ptr [OSSignalSemaphore]",
                   "mov ecx, 0xa", "call qword ptr [OSYieldThread]",
                   "cmp dword ptr [r15 + 0x10], 0", "je 1417D6"],
    }
    for at, expect in want.items():
        got = lines(at, len(expect))
        if got != expect:
            problems.append("main+%X decodes to %s, want %s" % (at, got, expect))
    for rva in SITES:
        raw = bytes(img[rva:rva + 11])
        if raw[:5] != b"\xb9" + struct.pack("<I", STOCK_US) or raw[5:7] != b"\xff\x15":
            problems.append("main+%X is %s, not B9 0A 00 00 00 FF 15" % (rva, raw.hex()))
    print("2. loops: the two threads' starts, their polls and the yields at %s"
          % ", ".join("main+%X" % r for r in SITES))

    # 3. the census
    yield_iat = [a for a, n in imports.items() if n.endswith("!OSYieldThread")]
    insns = xrefs.cached_insns("main.dll")
    found = {}
    for k, (a, m, o, s) in enumerate(insns):
        if m != "call" or "rip" not in o:
            continue
        g = re.search(r"\[rip ([+-]) 0x([0-9a-f]+)\]", o)
        d = int(g.group(2), 16)
        if a + s + (d if g.group(1) == "+" else -d) not in yield_iat:
            continue
        arg = None
        for j in range(k - 1, max(0, k - 6), -1):
            m2, o2 = insns[j][1], insns[j][2]
            if m2 == "xor" and o2 == "ecx, ecx":
                arg = 0
                break
            if o2.startswith("ecx, "):
                arg = int(o2.split(", ")[1], 0) if m2 == "mov" else None
                break
        found[a - base] = arg
    if found != CENSUS:
        problems.append("OSYieldThread's calls differ from this build's census: %s"
                        % {"%X" % k: v for k, v in sorted(found.items()) if CENSUS.get(k) != v
                           or k not in CENSUS})
    by = {}
    for rva, us in found.items():
        by.setdefault(us, []).append(rva)
    print("3. census: %s" % "; ".join("%s us x%d" % (us, len(v)) for us, v in
                                     sorted(by.items(), key=lambda kv: kv[0] or 0)))

    # 4. the source, and no other patch on the sites
    src = open(PROXY, encoding="utf-8").read()
    for rva in SITES:
        if not re.search(r"\{0x%X, \"" % rva, src):
            problems.append("kWorkerYields has no row for main+%X" % rva)
    if not re.search(r"kWorkerYieldStock = %d;" % STOCK_US, src):
        problems.append("the source's kWorkerYieldStock is not %d" % STOCK_US)
    if not re.search(r"kWorkerYieldSleep = %d;" % FIX_US, src):
        problems.append("the source's kWorkerYieldSleep is not %d" % FIX_US)
    import check_patch_sites  # noqa: E402
    with contextlib.redirect_stdout(io.StringIO()):
        cimg, _lo, _hi = check_patch_sites.load_image()
        sites, _detours, _loads = check_patch_sites.all_sites(cimg)
    ranges = [(rva, rva + n, fam) for rva, (fam, n, _raw) in sites.items()]
    for g in re.finditer(r"\{0x([0-9A-F]+), (\d+), \d+, \d+, 0x[0-9A-F]+, 0x[0-9A-F]+, \"", src):
        ranges.append((int(g.group(1), 16), int(g.group(1), 16) + int(g.group(2)), "kFpsImms"))
    for rva in SITES:
        for lo, hi, fam in ranges:
            if lo < rva + 11 and rva < hi:
                problems.append("main+%X..%X (%s) overlaps main+%X" % (lo, hi, fam, rva))
    print("4. source: two rows, 10 and 1000 us; %d other patched ranges, none on the sites"
          % len(ranges))

    if problems:
        for p in problems:
            print("FAIL: " + p)
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
