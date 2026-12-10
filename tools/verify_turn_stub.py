#!/usr/bin/env python
"""Decode the turn-rate stub before it ever runs.

installTurnRate() emits its bytes one at a time with hand-computed rip
displacements and rel8 branch fixups. A wrong fixup does not fail to build
and does not fail to install -- it crashes inside the angular approach,
which runs for every actor every tick, so the game dies instantly and the log
says the patch installed fine.

This mirrors the emitter, lays the result out at a plausible address and
disassembles it, then checks:

  * every instruction decodes and the sequence is the intended one,
  * each rip operand lands on the constant it was meant to,
  * each branch lands on an instruction boundary inside the stub,
  * the three "leave k alone" exits converge on the displaced prologue,
  * count 1 and 2 take one and two square roots, count 3 calls the helper and
    rejoins at the store,
  * the tail is the relocated prologue followed by a jump back to the resume,
  * the pow helper after it is 16-byte aligned, its wrapper moves xmm3 through
    xmm0 and keeps rax, and its core is byte for byte the world animations'
    helper (gen_world_anims.emit_pow_helper) laid out at the same address.

    python tools/verify_turn_stub.py
"""
import os
import struct
import sys

try:
    import capstone
except ImportError:
    sys.exit("needs capstone: pip install capstone")

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_world_anims as gwa  # noqa: E402

MAIN = 0x00007FFEF7050000
CAVE = MAIN + 0x00A00000    # a cave allocNear would plausibly hand back
TURN_RVA = 0x2DA510
TURN_RESUME = 0x2DA519
TURN_ORIG = bytes([0x48, 0x83, 0xEC, 0x58, 0x0F, 0x29, 0x74, 0x24, 0x40])

ONE = CAVE - 0x40      # stand-ins for the cave data slots
ZERO = CAVE - 0x3C
COUNT = CAVE - 0x38
SCALE = CAVE - 0x34

WRAPPER = bytes([0x50, 0x48, 0x83, 0xEC, 0x10, 0xF3, 0x0F, 0x7F, 0x04, 0x24,
                 0xF3, 0x0F, 0x10, 0xC3, 0xE8, 0x0F, 0x00, 0x00, 0x00,
                 0xF3, 0x0F, 0x10, 0xD8, 0xF3, 0x0F, 0x6F, 0x04, 0x24,
                 0x48, 0x83, 0xC4, 0x10, 0x58, 0xC3])


class Pool:
    """gen_world_anims' pool interface, its offsets measured from CAVE."""

    def __init__(self, off):
        self.code = bytearray()
        self.code_off = off

    def here(self):
        return self.code_off + len(self.code)

    def emit(self, b):
        self.code += b

    def pool_rel32(self, prefix, pool_off, trailing=b""):
        self.code += prefix
        nxt = self.here() + 4 + len(trailing)
        self.code += struct.pack("<i", pool_off - nxt) + trailing


def reference_core(at):
    gwa.ZERO_OFFSET = ZERO - CAVE
    gwa.ONE_OFFSET = ONE - CAVE
    pool = Pool(at)
    gwa.emit_pow_helper(pool)
    return bytes(pool.code)


def emit():
    code = bytearray()

    def rip(target, trailing=0):
        d = target - (CAVE + len(code) + 4 + trailing)
        code.extend(struct.pack("<i", d))

    code.extend([0xF3, 0x0F, 0x10, 0x1D]); rip(ONE)          # movss xmm3,[one]
    code.extend([0xF3, 0x0F, 0x5C, 0xDA])                    # subss xmm3,xmm2
    code.extend([0x0F, 0x2F, 0x1D]); rip(ZERO)               # comiss xmm3,[zero]
    code.append(0x76); fix1 = len(code); code.append(0)      # jbe done
    code.extend([0xF3, 0x0F, 0x10, 0x25]); rip(ONE)          # movss xmm4,[one]
    code.extend([0x0F, 0x2F, 0xE3])                          # comiss xmm4,xmm3
    code.append(0x76); fix2 = len(code); code.append(0)      # jbe done
    code.extend([0x80, 0x3D]); rip(COUNT, 1); code.append(0x00)  # cmp byte [cnt],0
    code.append(0x74); fix3 = len(code); code.append(0)      # je done
    code.extend([0x80, 0x3D]); rip(COUNT, 1); code.append(0x03)  # cmp byte [cnt],3
    code.append(0x75); fix5 = len(code); code.append(0)      # jne roots
    code.append(0x50)                                        # push rax
    code.extend([0x8B, 0x05]); rip(SCALE)                    # mov eax,[scale]
    code.append(0xE8); call_at = len(code); code.extend(b"\0" * 4)  # call pow_helper
    code.append(0x58)                                        # pop rax
    code.append(0xEB); fix6 = len(code); code.append(0)      # jmp store
    code[fix5] = len(code) - fix5 - 1                        # roots:
    code.extend([0xF3, 0x0F, 0x51, 0xDB])                    # sqrtss xmm3,xmm3
    code.extend([0x80, 0x3D]); rip(COUNT, 1); code.append(0x01)  # cmp byte [cnt],1
    code.append(0x74); fix4 = len(code); code.append(0)      # je store
    code.extend([0xF3, 0x0F, 0x51, 0xDB])                    # sqrtss xmm3,xmm3
    code[fix4] = len(code) - fix4 - 1                        # store:
    code[fix6] = len(code) - fix6 - 1
    code.extend([0xF3, 0x0F, 0x10, 0x15]); rip(ONE)          # movss xmm2,[one]
    code.extend([0xF3, 0x0F, 0x5C, 0xD3])                    # subss xmm2,xmm3
    done = len(code)
    code[fix1] = done - fix1 - 1
    code[fix2] = done - fix2 - 1
    code[fix3] = done - fix3 - 1
    code.extend(TURN_ORIG)
    code.append(0xE9)
    back = (MAIN + TURN_RESUME) - (CAVE + len(code) + 4)
    code.extend(struct.pack("<i", back))
    stub_end = len(code)
    while len(code) % 16:
        code.append(0xCC)
    helper = len(code)
    struct.pack_into("<i", code, call_at, helper - (call_at + 4))
    code.extend(WRAPPER)
    core = len(code)
    code.extend(reference_core(core))
    return bytes(code), done, stub_end, helper, core


WANT = [
    ("movss", "xmm3", ONE), ("subss", None, None), ("comiss", "xmm3", ZERO),
    ("jbe", None, None), ("movss", "xmm4", ONE), ("comiss", None, None),
    ("jbe", None, None), ("cmp", None, COUNT), ("je", None, None),
    ("cmp", None, COUNT), ("jne", None, None), ("push", "rax", None),
    ("mov", "eax", SCALE), ("call", None, None), ("pop", "rax", None),
    ("jmp", None, None),
    ("sqrtss", None, None), ("cmp", None, COUNT), ("je", None, None),
    ("sqrtss", None, None), ("movss", "xmm2", ONE), ("subss", None, None),
    ("sub", None, None), ("movaps", None, None), ("jmp", None, None),
]
WANT_WRAPPER = ["push", "sub", "movdqu", "movss", "call", "movss", "movdqu", "add", "pop",
                "ret"]


def main():
    code, done_off, stub_end, helper_off, core_off = emit()
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    ins = list(md.disasm(code[:stub_end], CAVE))
    consumed = sum(i.size for i in ins)
    if consumed != stub_end:
        sys.exit("FAIL: %d of %d bytes decoded -- a malformed instruction"
                 % (consumed, stub_end))
    if len(ins) != len(WANT):
        for i in ins:
            print("  %s %s" % (i.mnemonic, i.op_str))
        sys.exit("FAIL: %d instructions, expected %d" % (len(ins), len(WANT)))

    bounds = {i.address for i in ins}
    done_addr = CAVE + done_off
    helper_addr = CAVE + helper_off
    problems = []
    for n, (i, (mn, reg, target)) in enumerate(zip(ins, WANT)):
        if i.mnemonic != mn:
            problems.append("%d: %s, expected %s" % (n, i.mnemonic, mn))
            continue
        if reg and not i.op_str.startswith(reg):
            problems.append("%d: %s writes %s, expected %s" % (n, mn, i.op_str, reg))
        if target is not None:
            got = None
            if "rip" in i.op_str:
                tail = i.op_str.split("rip")[1].split("]")[0].replace(" ", "")
                got = i.address + i.size + int(tail, 16)
            if got != target:
                problems.append("%d: %s reads %s, expected %X"
                                % (n, mn, hex(got) if got else "nothing", target))
        if mn in ("jbe", "je", "jne") or (mn == "jmp" and n < len(WANT) - 1):
            dst = int(i.op_str, 16)
            if dst not in bounds and dst != CAVE + stub_end:
                problems.append("%d: %s lands at %X, not an instruction boundary"
                                % (n, mn, dst))

    # the count compares: 0, 3, 1, in that order
    for n, imm in ((7, 0), (9, 3), (17, 1)):
        if ins[n].bytes[-1] != imm:
            problems.append("%d: compares the count with %d, expected %d"
                            % (n, ins[n].bytes[-1], imm))
    # the three bail-outs must all reach the relocated prologue
    for e in (ins[3], ins[6], ins[8]):
        dst = int(e.op_str, 16)
        if dst != done_addr:
            problems.append("bail at %X goes to %X, expected the prologue at %X"
                            % (e.address, dst, done_addr))
    # counts 1 and 2 go to the roots; 1 skips exactly one sqrtss
    if int(ins[10].op_str, 16) != ins[16].address:
        problems.append("count != 3 lands at %s, expected the roots at %X"
                        % (ins[10].op_str, ins[16].address))
    if int(ins[18].op_str, 16) != ins[20].address:
        problems.append("the 60 fps path lands at %s, expected the store at %X"
                        % (ins[18].op_str, ins[20].address))
    # count 3 calls the helper and rejoins at the store
    if int(ins[13].op_str, 16) != helper_addr:
        problems.append("the call goes to %s, expected the helper at %X"
                        % (ins[13].op_str, helper_addr))
    if int(ins[15].op_str, 16) != ins[20].address:
        problems.append("the helper path rejoins at %s, expected the store at %X"
                        % (ins[15].op_str, ins[20].address))
    # tail: prologue bytes verbatim, then a jump to the resume
    if code[done_off:done_off + len(TURN_ORIG)] != TURN_ORIG:
        problems.append("the relocated prologue does not match the original bytes")
    if int(ins[-1].op_str, 16) != MAIN + TURN_RESUME:
        problems.append("the jump back goes to %s, expected %X"
                        % (ins[-1].op_str, MAIN + TURN_RESUME))
    # the helper: aligned, its wrapper, then the shared core
    if helper_addr % 16:
        problems.append("the helper at %X is not 16-byte aligned" % helper_addr)
    wrap = list(md.disasm(code[helper_off:core_off], helper_addr))
    if [i.mnemonic for i in wrap] != WANT_WRAPPER or \
            sum(i.size for i in wrap) != core_off - helper_off:
        problems.append("the wrapper decodes as %s" % " ; ".join(
            "%s %s" % (i.mnemonic, i.op_str) for i in wrap))
    else:
        if wrap[3].op_str != "xmm0, xmm3" or wrap[5].op_str != "xmm3, xmm0":
            problems.append("the wrapper does not move xmm3 through xmm0")
        if int(wrap[4].op_str, 16) != CAVE + core_off:
            problems.append("the wrapper calls %s, expected the core at %X"
                            % (wrap[4].op_str, CAVE + core_off))
    if len(code) % 16:
        problems.append("the helper does not end 16-byte aligned")

    for n, i in enumerate(ins):
        mark = "  <- done" if i.address == done_addr else ""
        print("  %2d  %-24s %s %s%s"
              % (n, i.bytes.hex(), i.mnemonic, i.op_str, mark))
    print("  helper at +%X: %d-byte wrapper, %d-byte shared core"
          % (helper_off, core_off - helper_off, len(code) - core_off))
    if problems:
        print()
        for x in problems:
            print("FAIL: %s" % x)
        sys.exit(1)
    print("\nturn stub verified: %d bytes of stub, %d with the helper, decode clean, rip"
          " operands and all six branch fixups land where intended" % (stub_end, len(code)))


if __name__ == "__main__":
    main()
