#!/usr/bin/env python3
"""Prove the intro skip offline (dinput8_proxy.cpp, installSkipIntro).

The title, cTitle (a static object at main+B74400), dispatches on its byte
+14 in main+600FF0; the first time in a session main+5FF830 starts it in
state 0, main+601270, the CAPCOM / HEXA DRIVE / CRIWARE logos. State 0's
first test is bit 15 of the flags at main+B6ACC8: set, it clears the bit and
goes to state 2, as its last logo step does. SkipIntro sets the bit at the
install.

1. The title: 600FF0 reads +14 and jumps through the table at main+601110,
   state 0 to a call of 601270 and state 2 to 5FF4C0; the calls into the
   title pass main+B74400.
2. State 0: the test reads the flags and bit 15, the skip clears bit 15 with
   a lock cmpxchg and then does what the last logo step (sub-step 0x20)
   does: main+B6AD40 = 0, state 2 (+14 = 2, +15 = 0), +16 = 0.
3. The first entry: 5FF830 starts state 0 when bit 27 of main+B6ACC4 is
   clear, and sets it.
4. The flags: every write to main+B6ACC8 in main.dll is a one-bit lock
   cmpxchg (a bts or btr), none of them sets bit 15, and the one that clears
   it is the skip's. So the bit the patch sets stays until state 0 takes it.
5. The source: the four constants and the bytes the install checks.

    .venv/Scripts/python tools/verify_skip_intro.py
    --break bit14   expects the skip on bit 14 and must FAIL
"""
import argparse
import os
import re
import struct
import sys

import capstone

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import xrefs  # noqa: E402

ROOT = os.path.dirname(HERE)
PROXY = os.path.join(ROOT, "src", "dinput8_proxy.cpp")
TITLE, FLAGS, FLAGS_A, LOGOS, DISPATCH, TABLE = 0xB74400, 0xB6ACC8, 0xB6ACC4, 0x601270, \
    0x600FF0, 0x601110
END_FLAG = 0xB6AD40


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--break", dest="broken", choices=("bit14",))
    args = ap.parse_args()
    bit = 14 if args.broken == "bit14" else 15
    problems = []
    pe, base, img, _text = xrefs.load_bin("main.dll")
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)

    def lines(at, count):
        out = []
        for i in md.disasm(bytes(img[at:at + 16 * count]), base + at):
            text = ("%s %s" % (i.mnemonic, i.op_str)).strip()
            m = re.search(r"\[rip ([+-]) 0x([0-9a-f]+)\]", i.op_str)
            if m:
                d = int(m.group(2), 16)
                t = i.address + i.size + (d if m.group(1) == "+" else -d)
                text = re.sub(r"\[rip [+-] 0x[0-9a-f]+\]", "[%X]" % (t - base), text)
            if i.mnemonic in ("jmp", "call", "je", "jne") and i.op_str.startswith("0x"):
                text = "%s %X" % (i.mnemonic, int(i.op_str, 16) - base)
            out.append(text)
            if len(out) == count:
                break
        return out

    def expect(at, want):
        got = lines(at, len(want))
        if got != want:
            problems.append("main+%X decodes to %s, want %s" % (at, got, want))

    # 1. the title
    expect(DISPATCH + 6, ["movsx rax, byte ptr [rcx + 0x14]", "mov rbx, rcx", "cmp eax, 0x14"])
    for state, fn in ((0, LOGOS), (2, 0x5FF4C0), (3, 0x6018A0)):
        case = struct.unpack("<I", bytes(img[TABLE + 4 * state:TABLE + 4 * state + 4]))[0]
        if lines(case, 2) != ["mov rcx, rbx", "call %X" % fn]:
            problems.append("state %d's case main+%X does not call main+%X" % (state, case, fn))
    expect(0x602D09, ["lea rcx, [%X]" % TITLE, "add rsp, 0x28", "jmp %X" % DISPATCH])
    print("1. title: the dispatcher on +14, states 0 / 2 / 3, cTitle at main+%X" % TITLE)

    # 2. state 0's skip, against its last logo step
    expect(LOGOS + 6, ["mov edx, dword ptr [%X]" % FLAGS, "mov rbx, rcx", "mov eax, edx",
                       "shr eax, 0x%x" % bit, "test al, 1", "je 6012C3"])
    expect(0x601290, ["mov ecx, edx", "mov eax, edx", "btr ecx, 0x%x" % bit,
                      "lock cmpxchg dword ptr [%X], ecx" % FLAGS])
    expect(0x6012AC, ["mov byte ptr [%X], 0" % END_FLAG, "mov word ptr [rbx + 0x14], 2",
                      "mov byte ptr [rbx + 0x16], 0"])
    expect(0x6017EC, ["mov byte ptr [%X], bpl" % END_FLAG, "mov word ptr [rbx + 0x14], 2",
                      "mov byte ptr [rbx + 0x16], bpl"])
    print("2. state 0: bit %d skips to state 2 as the last logo step does" % bit)

    # 3. the first entry
    expect(0x5FF8C3, ["mov r8d, dword ptr [%X]" % FLAGS_A, "mov eax, r8d", "shr eax, 0x1b",
                      "test al, 1", "je 5FF940"])
    expect(0x5FF940, ["mov ecx, r8d", "mov eax, r8d", "bts ecx, 0x1b",
                      "lock cmpxchg dword ptr [%X], ecx" % FLAGS_A])
    expect(0x5FF981, ["mov word ptr [rdi + 0x14], 0"])
    print("3. first entry: state 0 while bit 27 of main+%X is clear, then set" % FLAGS_A)

    # 4. every write to the flags
    insns = xrefs.cached_insns("main.dll")
    writes, sets15, clears15 = 0, [], []
    for k, (a, m, o, s) in enumerate(insns):
        g = re.search(r"\[rip ([+-]) 0x([0-9a-f]+)\]", o)
        if not g:
            continue
        d = int(g.group(2), 16)
        t = a + s + (d if g.group(1) == "+" else -d) - base
        if not FLAGS <= t < FLAGS + 4:
            continue
        dst = o.split(",")[0].strip()
        if m == "lock cmpxchg":
            writes += 1
            op = [(insns[j][1], insns[j][2]) for j in range(k - 1, max(0, k - 4), -1)
                  if insns[j][1] in ("bts", "btr")]
            if not op:
                problems.append("main+%X: a lock cmpxchg on the flags without a bts/btr" % (a - base))
                continue
            mn, ops = op[0]
            if ops.endswith(", 0x%x" % 15) or ops.endswith(", 15"):
                (sets15 if mn == "bts" else clears15).append(a - base)
        elif dst.startswith(("dword ptr [rip", "word ptr [rip", "byte ptr [rip")) and m not in (
                "cmp", "test"):
            problems.append("main+%X writes the flags outside a one-bit update: %s %s"
                            % (a - base, m, o))
    if sets15:
        problems.append("main.dll sets bit 15 of the flags itself at %s"
                        % ", ".join("main+%X" % x for x in sets15))
    if clears15 != [0x601298]:
        problems.append("bit 15 is cleared at %s, want only the skip's main+601298"
                        % ["main+%X" % x for x in clears15])
    print("4. flags: %d one-bit updates; bit 15 cleared only by the skip, set nowhere" % writes)

    # 5. the source
    src = open(PROXY, encoding="utf-8").read()
    for name, val in (("kTitleRva", TITLE), ("kTitleFlagsRva", FLAGS), ("kTitleLogosRva", LOGOS)):
        if not re.search(r"%s = 0x%X;" % (name, val), src):
            problems.append("the source's %s is not 0x%X" % (name, val))
    if not re.search(r"kTitleSkipBit = %d;" % bit, src):
        problems.append("the source's kTitleSkipBit is not %d" % bit)
    if "\\x48\\x8B\\xD9\\x8B\\xC2\\xC1\\xE8\\x0F\\xA8\\x01\\x74" not in src or \
            bytes(img[LOGOS + 0x0C:LOGOS + 0x17]) != bytes.fromhex("488BD98BC2C1E80FA80174"):
        problems.append("the install's byte check and the binary at main+%X differ" % (LOGOS + 0x0C))
    if "\\x66\\xC7\\x43\\x14\\x02\\x00" not in src or \
            bytes(img[LOGOS + 0x43:LOGOS + 0x49]) != bytes.fromhex("66C743140200"):
        problems.append("the install's byte check and the binary at main+%X differ" % (LOGOS + 0x43))
    print("5. source: the constants and the install's byte checks")

    if problems:
        for p in problems:
            print("FAIL: " + p)
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
