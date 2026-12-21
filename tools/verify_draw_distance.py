#!/usr/bin/env python3
"""Prove the draw-distance option offline (dinput8_proxy.cpp, kDrawDistanceSites).

A placed model (cModel and every class under it) is drawn while its view
depth is at most its limit +D72 (a signed word), and fades out over the last
+D74 of that. DrawDistance = k multiplies the limit at the eight places that
decide drawing, fading, updating and gtfe's effect; the source says why the
ten other readers stay as shipped. Auto (DrawDistance = 0) raises a fogged
object's limit to min(fog end + D74, DrawDistanceMax). The factor and the
auto switch are data (DrawDistanceKey changes them in game), so step 4 runs
every k, and auto, from the one install.

1. Census: every instruction in .text that reads a memory operand covering
   +D72 (any base but rip and rsp), or takes the address of the block around
   it, is one of the readers read by hand below, and the eight scaled are the
   source's table, in its order, with its original bytes. No branch, switch
   table destination or code address in data lands inside a site past its
   first byte (tools/gen_tracer.global_pass): a jump there would enter the
   middle of the detour's `jmp rel32`.
2. Calls the DLL's OkamiDrawDistanceSelfTest at k = 3 (main.dll mapped, not
   run; the real install). Each site must hold a jump to its stub and NOP
   padding, and each stub must decode to what the source's comment says: the
   load as shipped and an imul by the factor slot, the auto tail, (movzx's
   capped at 0x7FFF), or push rcx; movsx ecx; imul ecx; the auto tail; the
   clamp to [-0x8000, 0x7FFF]; cmp ax, cx; pop rcx; then a jump back to the
   next instruction. The tail (test L, L; jle; cmp [auto], 0; je; push; push
   ... pop; pop) reads only the auto and max slots and the fog's start, end
   and off flags, and jumps only within the stub.
3. Flags: after each load site, on the straight line, an instruction writing
   all six arithmetic flags comes before any that reads one (the stub's imul
   leaves them different from the shipped load's).
4. Unicorn: each site patched (through its stub, back to the next
   instruction) against the original with only the documented change, for
   random registers, limits (0, 1000, 5000, 32767, negative, random) and k in
   1..6: every register equal; for the compares the six flags equal too. For
   the loads: r32 = sign- or zero-extended limit times k (the movzx's capped
   at 0x7FFF); for the compares: the shipped compare of ax against the limit
   times k, clamped to a signed word. Then auto (k = 1, the auto slot on)
   with a fake object (parts with flags, +D7E, +D74) and fogs written into
   the image (good, off, garbage, end at or below the start, NaN), against
   the reference: a limit above 0 raised to min(trunc(end) + D74, max) when
   the fog is on and sane (trunc(end) > trunc(start), 0 < trunc(end) <= 1e7),
   +D7E is 0, and the object has 1 to 64 parts, at least one of them drawn
   (part flag bit 0 clear), and no part drawn has a flag of 0x10260002 (a
   hidden part's flags don't count).

5. Fog: the two floats the `fog:` log lines read are the area's fog start and
   end. 3E3CD3 and 3E3CDB load them (movss xmm3 / xmm4 from rip) into the fog
   constants, 3E3CE3 subtracts the start from the end, and 20C869, the game's
   own skip of multi-part models past the fog, compares the view depth with
   the second. dinput8_proxy.cpp (findFog) takes the addresses from those two
   loads. 20BC15 (mov eax, [rip+d]; shr eax, 3) reads the fog-off flags.
6. Hidden parts: each part draw the source names (20BBF0, 20C220, 20C4A0,
   20C520, 3E3E90, 3E4030) tests part flag (+70) bit 0 and, when it is set,
   goes straight to its return calling nothing but the stack-cookie check;
   20C5D0's loop goes straight to the next part (+5F8). So a hidden part draws
   nothing, and auto may skip its flags.

    .venv/Scripts/python tools/verify_draw_distance.py
    --break factor   the reference uses k + 1 and must FAIL
    --break fog      expects 20C869 to read 4 bytes past the fog's end; must FAIL
    --break auto     the auto reference leaves out the fade width; must FAIL
    --break hidden   the auto reference lets a hidden part's flags count; must FAIL
    --break draw     step 6 also expects 20C580 (which tests no part flag) to skip; must FAIL
"""
import argparse
import ctypes
import os
import random
import re
import shutil
import struct
import sys
import tempfile

import capstone
from capstone import x86_const as X
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UC_PROT_ALL
from unicorn import x86_const as U

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from gamedir import GAME  # noqa: E402

ROOT = os.path.dirname(HERE)
PROXY = os.path.join(ROOT, "src", "dinput8_proxy.cpp")
LIMIT = 0xD72
PAGE = 0x1000
OBJ = 0x10000000
PARTS = 0x20000000
PART_SIZE = 0x600
NO_AUTO_FLAGS = 0x10260002      # part flags that keep an object off auto, on a part drawn
HIDDEN = 0x1                    # part flag: the part is not drawn
# the part draws that return on HIDDEN (function, its test), and 20C5D0's loop
HIDDEN_SKIPS = ((0x20BBF0, 0x20BC04), (0x20C220, 0x20C233), (0x20C4A0, 0x20C4B3),
                (0x20C520, 0x20C533), (0x3E3E90, 0x3E3EAC), (0x3E4030, 0x3E4052),
                (0x20C5D0, 0x20C5F0))
COOKIE_CHECK = 0x65C8A0         # __security_check_cookie
STACK = 0x7FF000000000
FLAGS = (0x1, 0x4, 0x10, 0x40, 0x80, 0x800)       # CF PF AF ZF SF OF
GPRS = ("RAX", "RBX", "RCX", "RDX", "RSI", "RDI", "RBP", "R8", "R9", "R10", "R11", "R12",
        "R13", "R14", "R15")
# the readers left as shipped, read by hand (dinput8_proxy.cpp, "Draw distance")
KEPT = {
    0x27324C: "a child copies its parent's limit (scaling the read would square k)",
    0x3899AA: "a child copies its parent's limit",
    0x3903F3: "a child copies its parent's limit",
    0x5AB731: "a floor: the limit raised to 2000",
    0x207F21: "the fade width's setup: +D74 = 150 where the limit is 1000 or more",
    0x21BF18: "an ambient sound's timer, run while in range",
    0x21C04F: "an ambient sound's timer, run while in range",
    0x227A45: "ut90's activity range: +110A only starts, switches and kills its effect 0x2A8 "
              "(1989F0 Effect_Spawn, 198670 Effect_KillByTag; scaled until 2026-11-26)",
    0x22C673: "a radius handed to 493980 with a position (+1110): an activity range",
    0x22DA94: "the same radius",
}
# the address of +D70 taken in classes where +D70 is a cVec (constructor,
# copy, assign): not cModel's depth word and limit
VECTORS = {0x167B50, 0x167E4C, 0x168D49}


def table():
    src = open(PROXY, encoding="utf-8").read()
    body = re.search(r"kDrawDistanceSites\[\]\[2\] = \{(.*?)\n\};", src, re.S).group(1)
    sites = [(int(a, 16), int(b, 16)) for a, b in
             re.findall(r"\{0x([0-9A-F]+), 0x([0-9A-F]+)\}", body)]
    body = re.search(r"kDrawDistanceOrig\[\]\[8\] = \{(.*?)\n\};", src, re.S).group(1)
    orig = [bytes(int(x, 16) for x in re.findall(r"0x([0-9A-F]{2})", row))
            for row in re.findall(r"\{([^{}]+)\}", body)]
    return sites, orig


def census(img, secs):
    """[(rva, text)] of every read of a memory operand covering +D72, and
    every lea of an address within 16 bytes below it"""
    lo, hi = secs[".text"]
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    out = []
    pos = lo
    while pos < hi:
        end = min(hi, pos + 0x10000)
        last = pos
        for i in md.disasm(bytes(img[pos:end + 16]), pos):
            if i.address >= end:
                break
            last = i.address + i.size
            for n, op in enumerate(i.operands):
                if op.type != X.X86_OP_MEM or op.mem.base in (0, X.X86_REG_RIP, X.X86_REG_RSP):
                    continue
                d = op.mem.disp
                if i.mnemonic == "lea":
                    if LIMIT - 16 < d <= LIMIT:
                        out.append((i.address, "%s %s" % (i.mnemonic, i.op_str)))
                    continue
                if not d <= LIMIT < d + max(op.size, 1) and not d <= LIMIT + 1 < d + max(op.size, 1):
                    continue
                if not op.access & capstone.CS_AC_READ:
                    continue
                if n == 0 and i.mnemonic.startswith("mov"):
                    continue                    # a plain store (capstone flags some as reads)
                out.append((i.address, "%s %s" % (i.mnemonic, i.op_str)))
        pos = last if last > pos else pos + 1
    return out


def flags_dead_after(md, img, at):
    """None if, on the straight line from `at`, an instruction writing all six
    arithmetic flags comes before any reading one"""
    md.detail = True
    for i in md.disasm(bytes(img[at:at + 64]), at):
        ef = i.eflags
        reads = ef & (X.X86_EFLAGS_TEST_CF | X.X86_EFLAGS_TEST_PF | X.X86_EFLAGS_TEST_AF |
                      X.X86_EFLAGS_TEST_ZF | X.X86_EFLAGS_TEST_SF | X.X86_EFLAGS_TEST_OF)
        if reads:
            return "%X %s %s reads a flag first" % (i.address, i.mnemonic, i.op_str)
        writes = [ef & (getattr(X, "X86_EFLAGS_MODIFY_" + f) | getattr(X, "X86_EFLAGS_RESET_" + f, 0) |
                        getattr(X, "X86_EFLAGS_SET_" + f, 0) | getattr(X, "X86_EFLAGS_UNDEFINED_" + f, 0))
                  for f in ("CF", "PF", "AF", "ZF", "SF", "OF")]
        if all(writes):
            return None
        if i.mnemonic.startswith(("j", "call", "ret", "loop")):
            return "%X %s leaves the line before the flags are written" % (i.address, i.mnemonic)
    return "no flag writer within 64 bytes of %X" % at


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


def emu(image_base, image, extra=()):
    mu = Uc(UC_ARCH_X86, UC_MODE_64)
    size = (len(image) + PAGE - 1) & ~(PAGE - 1)
    mu.mem_map(image_base, size, UC_PROT_ALL)
    mu.mem_write(image_base, bytes(image))
    for base, data in extra:
        mu.mem_map(base, (len(data) + PAGE - 1) & ~(PAGE - 1), UC_PROT_ALL)
        mu.mem_write(base, bytes(data))
    mu.mem_map(OBJ, 0x4000, UC_PROT_ALL)
    mu.mem_map(PARTS, 0x40000, UC_PROT_ALL)
    mu.mem_map(STACK - 0x10000, 0x10000, UC_PROT_ALL)
    return mu


def run(mu, start, stop, regs, limit):
    mu.mem_write(OBJ + LIMIT, struct.pack("<H", limit & 0xFFFF))
    for r, v in regs.items():
        mu.reg_write(getattr(U, "UC_X86_REG_" + r), v)
    mu.reg_write(U.UC_X86_REG_RSP, STACK - 0x1000)
    mu.reg_write(U.UC_X86_REG_EFLAGS, 0x202)
    mu.emu_start(start, stop, count=4000)
    return ({r: mu.reg_read(getattr(U, "UC_X86_REG_" + r)) for r in GPRS + ("RSP",)},
            mu.reg_read(U.UC_X86_REG_EFLAGS),
            struct.unpack("<H", mu.mem_read(OBJ + LIMIT, 2))[0])


def cvtt(x):
    """cvttss2si of a float32"""
    if x != x or x >= 2.0 ** 31 or x < -2.0 ** 31:
        return -2 ** 31
    return int(x)


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def auto_ref(limit, fog, obj, mx, broken):
    """the limit (signed 32-bit, D72 * 1) after auto's tail"""
    start, end, off = fog
    d7e, d74, flags = obj
    if limit <= 0 or off & 8 or not flags or len(flags) > 64 or d7e:
        return limit
    drawn = flags if broken == "hidden" else [f for f in flags if not f & HIDDEN]
    if not drawn or any(f & (NO_AUTO_FLAGS | (HIDDEN if broken == "hidden" else 0))
                        for f in drawn):
        return limit
    e, s = cvtt(f32(end)), cvtt(f32(start))
    if e <= s or e <= 0 or e > 10000000:
        return limit
    v = e + (0 if broken == "auto" else d74)
    return max(limit, min(v, mx))


def put_auto(mu, main_base, fog_at, fog, obj):
    start, end, off = fog
    d7e, d74, flags = obj
    mu.mem_write(main_base + fog_at[0], struct.pack("<f", start))
    mu.mem_write(main_base + fog_at[1], struct.pack("<f", end))
    mu.mem_write(main_base + fog_at[2], bytes([off]))
    mu.mem_write(OBJ + 0xD48, struct.pack("<Q", PARTS if flags else 0))
    mu.mem_write(OBJ + 0xD74, bytes([d74]))
    mu.mem_write(OBJ + 0xD7E, bytes([d7e]))
    for i, f in enumerate(flags):
        at = PARTS + i * PART_SIZE
        mu.mem_write(at + 0x70, struct.pack("<I", f))
        mu.mem_write(at + 0x5F8, struct.pack("<Q", at + PART_SIZE if i + 1 < len(flags) else 0))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--break", dest="broken", choices=("factor", "fog", "auto", "hidden", "draw"))
    args = ap.parse_args()
    problems = []
    sites, orig = table()
    path = os.path.join(GAME, "main.dll")
    raw = open(path, "rb").read()
    pe = pefile.PE(data=raw, fast_load=True)
    img = bytearray(pe.get_memory_mapped_image())
    img.extend(bytes(max(0, pe.OPTIONAL_HEADER.SizeOfImage - len(img))))
    secs = {s.Name.rstrip(b"\0").decode(): (s.VirtualAddress, s.VirtualAddress + s.Misc_VirtualSize)
            for s in pe.sections}
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True

    # 1. every reader of the limit, read by hand
    scaled = [s for s, _r in sites]
    found = census(img, secs)
    known = set(scaled) | set(KEPT) | VECTORS
    for a, text in found:
        if a not in known:
            problems.append("%X %s reads +D72 and was not read by hand" % (a, text))
    missing = known - {a for a, _t in found}
    for a in sorted(missing):
        problems.append("%X was read by hand but the census does not find it" % a)
    for (site, resume), o in zip(sites, orig):
        if resume - site != len(o) or bytes(img[site:resume]) != o:
            problems.append("main+%X: the table's bytes are not the game's instruction" % site)
    import gen_tracer as tr
    lo, hi = secs[".text"]
    starts, targets, switch, _tables = tr.global_pass(img, lo, hi)
    ways_in = targets | switch | tr.data_references(img, secs, lo, hi, starts)
    for site, resume in sites:
        inside = sorted(t for t in ways_in if site < t < resume)
        if inside:
            problems.append("main+%X: control can arrive at %s, inside the detour" % (
                site, ", ".join("%X" % t for t in inside)))
    print("1. census: %d reads of +D72 (and addresses near it) in .text: %d scaled, %d kept, "
          "%d another class's vector; no way into a site past its first byte" % (
              len(found), len(scaled), len(KEPT), len(VECTORS)))

    # 2. the DLL's own install at k = 3, and its bytes
    work = tempfile.mkdtemp(prefix="okami_draw_distance_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    fn = ctypes.WinDLL(dll).OkamiDrawDistanceSelfTest
    fn.argtypes, fn.restype = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int], ctypes.c_int
    rc = fn(path.encode("mbcs"), work.encode("mbcs"), 3)
    rep = open(os.path.join(work, "report.txt")).read()
    if rc:
        print(rep)
        sys.exit("DLL self-test failed (rc %d)" % rc)
    vals = dict(ln.split(None, 1) for ln in rep.splitlines() if len(ln.split()) == 2)
    main_base, cave_base = int(vals["main"], 16), int(vals["cave"], 16)
    cave = bytearray(open(os.path.join(work, "cave.bin"), "rb").read())
    patched = open(os.path.join(work, "sites.bin"), "rb").read()
    if struct.unpack_from("<i", cave, 0)[0] != 3:
        problems.append("the factor slot holds %d, not 3" % struct.unpack_from("<i", cave, 0)[0])
    def rip_at(at, n):
        return at + n + struct.unpack_from("<i", img, at + n - 4)[0]

    # the fog's start, end and off flags, as findFog takes them
    fog_at = (rip_at(0x3E3CD3, 8), rip_at(0x3E3CDB, 8), rip_at(0x20BC15, 6))
    names = {cave_base: "[k]", cave_base + 4: "[auto]", cave_base + 8: "[max]",
             main_base + fog_at[0]: "[fog start]", main_base + fog_at[1]: "[fog end]",
             main_base + fog_at[2]: "[fog off]"}
    if struct.unpack_from("<i", cave, 4)[0] != 0 or struct.unpack_from("<i", cave, 8)[0] != 32767:
        problems.append("the auto and max slots hold %d and %d, not 0 and 32767" % (
            struct.unpack_from("<i", cave, 4)[0], struct.unpack_from("<i", cave, 8)[0]))
    reg64 = {"eax": "rax", "ecx": "rcx", "edx": "rdx", "r8d": "r8", "r9d": "r9"}
    for i, ((site, resume), o) in enumerate(zip(sites, orig)):
        n = resume - site
        got = patched[8 * i:8 * i + n]
        if got[0] != 0xE9 or got[5:] != b"\x90" * (n - 5):
            problems.append("main+%X is not a jump and NOP padding" % site)
            continue
        stub = main_base + site + 5 + struct.unpack_from("<i", got, 1)[0]
        ins = list(md.disasm(bytes(cave[stub - cave_base:stub - cave_base + 400]), stub))
        end = next((j.address for j in ins if j.mnemonic == "jmp" and
                    j.operands[0].type == X.X86_OP_IMM and j.operands[0].imm == main_base + resume),
                   None)
        if end is None:
            problems.append("stub for %X has no jump back" % site)
            continue
        texts = []
        for j in ins:
            if j.address > end:
                break
            op = next((x for x in j.operands if x.type == X.X86_OP_MEM), None)
            t = "%s %s" % (j.mnemonic, j.op_str)
            if op is not None and op.mem.base == X.X86_REG_RIP:
                target = j.address + j.size + op.mem.disp
                if target not in names:
                    problems.append("stub for %X reads %X, not a slot or the fog" % (site, target))
                t = re.sub(r"\[rip [+-] 0x[0-9a-f]+\]", names.get(target, "[%X]" % target), t)
            if j.mnemonic.startswith("j") and j.operands[0].type == X.X86_OP_IMM:
                target = j.operands[0].imm
                if target == main_base + resume:
                    t = "%s back" % j.mnemonic
                else:
                    if not stub <= target <= end:
                        problems.append("stub for %X jumps out to %X" % (site, target))
                    t = "%s +%d" % (j.mnemonic, target - j.address - j.size)
            texts.append(t)
        first = next(md.disasm(o, site))
        orig_text = "%s %s" % (first.mnemonic, first.op_str)
        mem = next(x for x in first.operands if x.type == X.X86_OP_MEM)
        base = first.reg_name(mem.mem.base)
        if o[:2] == b"\x66\x3b":
            reg = "ecx"
            head = ["push rcx", "movsx ecx, %s" % orig_text.split(", ", 1)[1],
                    "imul ecx, dword ptr [k]"]
            tailx = ["cmp ecx, 0x7fff", "jle +5", "mov ecx, 0x7fff",
                     "cmp ecx, 0xffff8000", "jge +5", "mov ecx, 0xffff8000",
                     "cmp ax, cx", "pop rcx", "jmp back"]
        else:
            reg = first.reg_name(first.operands[0].reg)
            head = [orig_text, "imul %s, dword ptr [k]" % reg]
            tailx = (["cmp eax, 0x7fff", "jbe +5", "mov eax, 0x7fff"]
                     if first.mnemonic == "movzx" else []) + ["jmp back"]
        tail = texts[len(head):len(texts) - len(tailx)]
        if texts[:len(head)] != head or texts[len(texts) - len(tailx):] != tailx:
            problems.append("stub for %X decodes to %s, want %s ... %s" % (site, texts, head, tailx))
            continue
        ok = (len(tail) > 10 and tail[0] == "test %s, %s" % (reg, reg) and
              tail[1].startswith("jle ") and tail[2] == "cmp dword ptr [auto], 0" and
              tail[3].startswith("je ") and tail[4].startswith("push ") and
              tail[5].startswith("push ") and tail[-2] == "pop " + tail[5][5:] and
              tail[-1] == "pop " + tail[4][5:] and
              not {tail[4][5:], tail[5][5:]} & {reg64.get(reg, reg), base})
        if not ok:
            problems.append("stub for %X: the auto tail is not test, jle, cmp [auto], je, two "
                            "pushes of free registers ... their pops: %s" % (site, tail))
        if any("[k]" in t for t in tail):
            problems.append("stub for %X: the auto tail reads the factor" % site)
    print("2. DLL self-test at k = 3: %s of %d sites installed; jumps, padding, stubs and "
          "their auto tails decoded" % (vals.get("done"), len(sites)))

    # 3. the flags a load stub leaves
    for (site, resume), o in zip(sites, orig):
        if o[:2] == b"\x66\x3b":
            continue
        why = flags_dead_after(md, img, resume)
        if why:
            problems.append("after main+%X: %s" % (site, why))
    print("3. flags: dead after each of the %d load sites" %
          sum(1 for o in orig if o[:2] != b"\x66\x3b"))

    # 4. every site under Unicorn, patched against the original
    im = bytearray(img)
    for i, (site, resume) in enumerate(sites):
        im[site:resume] = patched[8 * i:8 * i + resume - site]
    rnd = random.Random(11)
    runs = 0
    limits = [0, 1, 100, 1000, 5000, 32767, -1, -100, -32768, 0x7FFF]
    for (site, resume), o in zip(sites, orig):
        first = next(md.disasm(o, site))
        mem = next(x for x in first.operands if x.type == X.X86_OP_MEM)
        base = first.reg_name(mem.mem.base).upper()
        compare = o[:2] == b"\x66\x3b"
        cave[4:8] = struct.pack("<i", 0)
        for k in (1, 2, 3, 4, 5, 6):
            cave[0:4] = struct.pack("<i", k)
            patched_mu = emu(main_base, im, [(cave_base, cave)])
            orig_mu = emu(main_base, img)
            kk = k + 1 if args.broken == "factor" else k
            for trial in range(24):
                limit = limits[trial] if trial < len(limits) else rnd.randrange(-32768, 32768)
                regs = {r: rnd.getrandbits(64) for r in GPRS}
                regs[base] = OBJ
                got_regs, got_flags, got_mem = run(patched_mu, main_base + site,
                                                   main_base + resume, regs, limit)
                if compare:
                    v = max(-0x8000, min(0x7FFF, sx16(limit & 0xFFFF) * kk))
                    ref_regs, ref_flags, _m = run(orig_mu, main_base + site, main_base + resume,
                                                  regs, v)
                else:
                    ref_regs, ref_flags, _m = run(orig_mu, main_base + site, main_base + resume,
                                                  regs, limit)
                    reg = first.reg_name(first.operands[0].reg)
                    name = {"eax": "RAX", "ecx": "RCX", "edx": "RDX", "r8d": "R8",
                            "r9d": "R9"}[reg]
                    if first.mnemonic == "movzx":
                        v = min((limit & 0xFFFF) * kk, 0x7FFF)
                    else:
                        v = (sx16(limit & 0xFFFF) * kk) & 0xFFFFFFFF
                    ref_regs[name] = v
                runs += 1
                bad = [r for r in GPRS + ("RSP",) if got_regs[r] != ref_regs[r]]
                if compare:
                    bad += ["flag %X" % f for f in FLAGS if (got_flags ^ ref_flags) & f]
                if got_mem != limit & 0xFFFF:
                    bad.append("the limit in memory")
                if bad:
                    problems.append("main+%X k=%d limit %d: %s differ" % (site, k, limit,
                                                                         ", ".join(bad)))
                    break
    # auto: k = 1 and the auto slot on, against auto_ref
    nan = float("nan")
    fogs = [(500.0, 3000.0, 0), (0.0, 12000.5, 0), (800.0, 1500.0, 0x10), (500.0, 3000.0, 8),
            (500.0, 3000.0, 0xFF), (2000.0, 1999.0, 0), (100.2, 100.7, 0), (-50.0, -10.0, 0),
            (0.0, 2.0e7, 0), (0.0, 1.0e7, 0), (nan, 3000.0, 0), (0.0, nan, 0), (-3.0e9, 50.0, 0),
            (1000.0, 40000.0, 0)]
    auto_runs = 0
    for (site, resume), o in zip(sites, orig):
        first = next(md.disasm(o, site))
        mem = next(x for x in first.operands if x.type == X.X86_OP_MEM)
        base = first.reg_name(mem.mem.base).upper()
        compare = o[:2] == b"\x66\x3b"
        movzx = first.mnemonic == "movzx"
        cave[0:4] = struct.pack("<i", 1)
        cave[4:8] = struct.pack("<i", 1)
        for mx in (32767, 5000, 1200):
            cave[8:12] = struct.pack("<i", mx)
            patched_mu = emu(main_base, im, [(cave_base, cave)])
            orig_mu = emu(main_base, img)
            for trial in range(90):
                fog = fogs[trial % len(fogs)] if trial < 2 * len(fogs) else (
                    rnd.uniform(-100, 5000), rnd.uniform(-100, 40000), rnd.choice((0, 8, 0x10)))
                nparts = rnd.choice((0, 1, 1, 2, 2, 3, 64, 65))
                flags = [rnd.choice((0, 0x1080, 0x40001000)) for _ in range(nparts)]
                if nparts and rnd.random() < 0.3:
                    flags[rnd.randrange(nparts)] = rnd.choice(
                        (1, 2, 1 << 17, 1 << 18, 1 << 21, 1 << 28, 4, 0x100, 1 << 30))
                if nparts and rnd.random() < 0.4:
                    # hidden parts: one (Kamiki's trees: 0x1080, 0x1081), with
                    # a no-auto flag of its own, or all of them
                    how = rnd.randrange(3)
                    for i in (range(nparts) if how == 2 else [rnd.randrange(nparts)]):
                        flags[i] |= HIDDEN | (rnd.choice((2, 1 << 21, 1 << 28)) if how == 1 else 0)
                obj = (rnd.choice((0, 0, 0, 1, 0x80)), rnd.choice((20, 150, 0, 255)), flags)
                limit = limits[trial % len(limits)] if trial < len(limits) else \
                    rnd.randrange(-32768, 32768)
                put_auto(patched_mu, main_base, fog_at, fog, obj)
                regs = {r: rnd.getrandbits(64) for r in GPRS}
                regs[base] = OBJ
                got_regs, got_flags, got_mem = run(patched_mu, main_base + site,
                                                   main_base + resume, regs, limit)
                lim = (limit & 0xFFFF) if movzx else sx16(limit & 0xFFFF)
                v = auto_ref(lim, fog, obj, mx, args.broken)
                if compare:
                    v = max(-0x8000, min(0x7FFF, v))
                    ref_regs, ref_flags, _m = run(orig_mu, main_base + site, main_base + resume,
                                                  regs, v)
                else:
                    ref_regs, ref_flags, _m = run(orig_mu, main_base + site, main_base + resume,
                                                  regs, limit)
                    reg = first.reg_name(first.operands[0].reg)
                    name = {"eax": "RAX", "ecx": "RCX", "edx": "RDX", "r8d": "R8",
                            "r9d": "R9"}[reg]
                    ref_regs[name] = (min(v, 0x7FFF) if movzx else v) & 0xFFFFFFFF
                auto_runs += 1
                bad = [r for r in GPRS + ("RSP",) if got_regs[r] != ref_regs[r]]
                if compare:
                    bad += ["flag %X" % f for f in FLAGS if (got_flags ^ ref_flags) & f]
                if got_mem != limit & 0xFFFF:
                    bad.append("the limit in memory")
                if bad:
                    problems.append("main+%X auto, max %d, limit %d, fog %s, object %s: %s "
                                    "differ" % (site, mx, limit, fog, obj[:2] + (
                                        len(flags), ["%x" % f for f in flags[:4]]),
                                                ", ".join(bad)))
                    break
    print("4. emulation: %d runs over the %d sites (k = 1..6), %d under auto (fogs good, off, "
          "garbage; objects with 0 to 65 parts, flagged, overridden)" % (runs, len(sites),
                                                                         auto_runs))

    # 5. the fog the log lines read
    def one(at):
        return next(md.disasm(bytes(img[at:at + 16]), at))

    def rip_target(i, n):
        op = i.operands[n] if len(i.operands) > n else None
        if op is None or op.type != X.X86_OP_MEM or op.mem.base != X.X86_REG_RIP:
            return None
        return i.address + i.size + op.mem.disp

    fog = {}
    for at, reg in ((0x3E3CD3, "xmm3"), (0x3E3CDB, "xmm4")):
        i = one(at)
        t = rip_target(i, 1)
        if i.mnemonic != "movss" or i.reg_name(i.operands[0].reg) != reg or t is None:
            problems.append("main+%X is %s %s, not movss %s, [rip+d]" % (at, i.mnemonic, i.op_str,
                                                                        reg))
            continue
        if bytes(img[at:at + 4]) != (b"\xf3\x0f\x10\x1d" if reg == "xmm3" else b"\xf3\x0f\x10\x25"):
            problems.append("main+%X: not the bytes findFog checks" % at)
        fog[reg] = t
    if len(fog) == 2:
        start, end = fog["xmm3"], fog["xmm4"]
        if end != start + 4:
            problems.append("the fog's end (%X) is not the float after its start (%X)" % (end, start))
        i = one(0x3E3CE3)
        if "%s %s" % (i.mnemonic, i.op_str) != "subss xmm4, xmm3":
            problems.append("main+3E3CE3 is %s %s, not the fog's end - start" % (i.mnemonic,
                                                                                 i.op_str))
        i = one(0x20C869)
        want = end + 4 if args.broken == "fog" else end
        if i.mnemonic != "comiss" or rip_target(i, 1) != want:
            problems.append("main+20C869 (%s %s) does not compare the view depth with %X" % (
                i.mnemonic, i.op_str, want))
        # the colour, for the scene control's `fog`: the three bytes before
        # the start's float, each loaded by a movzx eax, byte [rip+d]
        for n, at in enumerate((0x3E3CCC, 0x3E3D03, 0x3E3D1A)):
            i = one(at)
            if (bytes(img[at:at + 3]) != b"\x0f\xb6\x05" or
                    rip_target(i, 1) != start - 12 + n):
                problems.append("main+%X (%s %s) is not the fog colour's byte %d at %X" % (
                    at, i.mnemonic, i.op_str, n, start - 12 + n))
        i, i2 = one(0x20BC15), one(0x20BC1B)
        if (bytes(img[0x20BC15:0x20BC17]) != b"\x8b\x05" or
                bytes(img[0x20BC1B:0x20BC1E]) != b"\xc1\xe8\x03" or
                "%s %s" % (i.mnemonic, i.op_str.split(",")[0]) != "mov eax"):
            problems.append("main+20BC15 is not mov eax, [rip+d]; shr eax, 3")
        print("5. fog: start main+%X, end main+%X, loaded at 3E3CD3/3E3CDB, end - start at "
              "3E3CE3, the end compared at 20C869, the colour's bytes at %X..%X; the fog-off "
              "flags main+%X (20BC15)" % (start, end, start - 12, start - 10, fog_at[2]))

    # 6. a hidden part draws nothing
    skips = HIDDEN_SKIPS + (((0x20C580, 0x20C594),) if args.broken == "draw" else ())
    for fn, at in skips:
        ins = list(md.disasm(bytes(img[fn:at + 16]), fn))
        test = next((i for i in ins if i.address == at), None)
        why = None
        if test is None or test.mnemonic != "test" or test.operands[1].type != X.X86_OP_IMM or \
                test.operands[1].imm != 1:
            why = "%X is not a test of bit 0" % at
        else:
            op = test.operands[0]
            if op.type == X.X86_OP_MEM:
                ok = op.mem.disp == 0x70
            else:
                # the register was loaded from the part's +70 in this function
                full = {"al": "eax", "cl": "ecx", "dl": "edx", "r8b": "r8d"}.get(
                    test.reg_name(op.reg), test.reg_name(op.reg))
                ok = any(i.mnemonic == "mov" and i.op_str.startswith(full + ", dword ptr [") and
                         i.op_str.endswith("+ 0x70]") for i in ins if i.address < at)
            # the branch on it: the next instruction but movs (which leave the flags)
            j = None
            for j in md.disasm(bytes(img[at + test.size:at + test.size + 48]), at + test.size):
                if j.mnemonic != "mov":
                    break
            if not ok:
                why = "%X does not test the part's +70" % at
            elif j.mnemonic != "jne":
                why = "%X is not followed by jne" % at
            else:
                t = j.operands[0].imm
                for i in md.disasm(bytes(img[t:t + 0x60]), t):
                    if i.mnemonic == "call" and (i.operands[0].type != X.X86_OP_IMM or
                                                 i.operands[0].imm != COOKIE_CHECK):
                        why = "%X: a hidden part reaches a call at %X" % (at, i.address)
                        break
                    if i.mnemonic == "ret":
                        break
                    if i.mnemonic == "mov" and i.op_str.endswith("+ 0x5f8]") and fn == 0x20C5D0:
                        break
                    if i.mnemonic.startswith("j"):
                        why = "%X: a hidden part's path branches at %X" % (at, i.address)
                        break
                else:
                    why = "%X: a hidden part's path does not end" % at
        if why:
            problems.append("hidden parts: " + why)
    print("6. hidden parts: %d part draws return (or 20C5D0 moves on) on part flag bit 0, "
          "calling nothing" % len(skips))

    for p in problems[:20]:
        print("   PROBLEM " + p)
    print("\n%s" % ("FAILED: %d problems" % len(problems) if problems else "draw distance verified"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
