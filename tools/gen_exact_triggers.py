#!/usr/bin/env python3
"""Generate the exact trigger detours (src/exact_triggers.h) from main.dll.

A fractional tick step can pass over a value that the game tests for
equality. These 15 sites keep each tested event to exactly one firing:

  EventVm_StepCut 135537   the event script's cut clock, nextTime = time + 1.
      It replaces world_anims.h's objects `lin` literal and installs at every
      rate. At a fixed rate the C helper adds the same 1/N step. Under
      VariableDt it lands on every integer keyframe, carrying the remainder.
  SysOverlay close/open    the overlay's slide ends when its clock equals 6.0.
      48A300, 48AF4D       Clamp an overshoot to 6.0 under VariableDt.
  et99 599766              `old - s == 20.0` starts an action. Under
      VariableDt it becomes `old > 20 && new <= 20`.
  em59 2A8172              the motion frame `== 23.0`. Under VariableDt the
      tick that crosses it hits once.
  em4d 28E4A9              the window `6 <= frame <= 10` ends with a `>= 10`
      action. Under VariableDt the crossing tick may still enter it once.
  nine boss sub-objects    each age (+0xC) gains the actor step and is tested
      for equality with integers. Under VariableDt the C helper lands on every
      integer and carries the remainder.

At ACTIVE = 0, every site except the cut clock runs its displaced
instructions unchanged. The pool holds data, constants and stubs:
  [0]     ACTIVE: VariableDt is pacing the tick (set per tick)
  [8]     the cut helper's address, [0x10] the age helper's address
  [0x18]  the half step that the motion advance 4B9C80 multiplies before
          [B6ACC0] (set per tick from the select's current target)
  [0x20]  6.0, 20.0, 0.0 (generated)
  [0x40]  the stubs
"""
import contextlib
import io
import struct
import sys
from pathlib import Path

import capstone
from capstone import x86_const as X

import check_patch_sites as cps
from gen_day_clock import BASE, Fail, decode, load, need, rip_target

SRC = Path(__file__).resolve().parents[1] / "src"
FRAME_SHA1 = "703d292ab2cb50cc9e237e44722dec51d956b79c"
LABEL = "exact_triggers.h"
ACTIVE, FN_CUT, FN_AGE, MOTION, DATA, CODE, POOL_SIZE = 0, 8, 0x10, 0x18, 0x20, 0x40, 0x1000
SIX, TWENTY, ZERO = DATA, DATA + 4, DATA + 8
MAX_BYTES = 9
MOTION_SCALE = 0xB6ACC0  # 4B9CBE: mulss xmm7, [B6ACC0]
MODE_BYTE = 0xB6AC45
ONE, SIX_RVA, TWENTY_RVA, TWENTY_THREE, TEN = 0x671C08, 0x675A7C, 0x672EDC, 0x67996C, 0x672ED8
REG = {"rdi": 7, "rsi": 6, "rcx": 1, "rbx": 3}

# rva, original bytes, mnemonics, kind, register or extra
SITES = (
    (0x135537, "f3 0f 58 05 c9 c6 53 00", "addss", "cut", "rbx"),
    (0x48A300, "0f 57 c0 ba 06 00 00 00", "xorps mov", "close", None),
    (0x48AF4D, "0f 2e 1d 28 ab 1e 00", "ucomiss", "open", None),
    (0x599766, "0f 2e 05 6f 97 0d 00", "ucomiss", "et99", "rbx"),
    (0x2A8172, "0f 2e 87 48 0f 00 00", "ucomiss", "em59", "rdi"),
    (0x28E4A9, "0f 2f f8 0f 82 0f 02 00 00", "comiss jb", "em4d", "rbx"),
    (0x26B18E, "f3 0f 58 47 0c", "addss", "age", "rdi"),   # em16
    (0x281B21, "f3 0f 58 46 0c", "addss", "age", "rsi"),   # em2d
    (0x29B327, "f3 0f 58 41 0c", "addss", "age", "rcx"),   # em52
    (0x2B482F, "f3 0f 58 41 0c", "addss", "age", "rcx"),   # em60
    (0x5CC4FE, "f3 0f 58 46 0c", "addss", "age", "rsi"),   # em85
    (0x5D3DB1, "f3 0f 58 41 0c", "addss", "age", "rcx"),   # em86
    (0x5DBBA9, "f3 0f 58 46 0c", "addss", "age", "rsi"),   # em87
    (0x5E959C, "f3 0f 58 46 0c", "addss", "age", "rsi"),   # em88
    (0x5F31E0, "f3 0f 58 41 0c", "addss", "age", "rcx"),   # em89
)
KINDS = ("cut", "close", "open", "et99", "em59", "em4d", "age")
EM4D_OUT = 0x28E6C1

# Verified false positives: equality tests that must stay stock. Each is
# inside a Task_WaitFrames loop, a world_anims count byte or menu count, or a
# floored/latched integer. None of them may become an exact trigger site.
UNTOUCHED = (0x4D5D16, 0x4D6E9D, 0x4D7CD4, 0x606B36, 0x606BB4, 0x48AD2C, 0x293643,
             0x5EFA4B, 0x5EFA98, 0x5CB6AD, 0x5E33DE, 0x5E36A2, 0x5E4876, 0x28274D)

# Code that the stubs' arguments rest on: (rva, bytes).
EVIDENCE = (
    # 1354D0: rbx = vm, xmm0 = [vm+0x1C] (time), cut index [vm+0x18], nextTime +0x24
    (0x1354DC, "48 8b d9"),
    (0x135532, "f3 0f 10 43 1c"),
    (0x13553F, "48 63 4b 18 48 8b 43 08 48 03 c9 f3 0f 11 43 24"),
    # StepCloseAnim: xmm3 = clock + step (phase_steps.h's literal), the end test == 6.0
    (0x48A2F0, "f3 0f 10 59 1c 0f 57 d2 f3 0f 58 1d 08 79 1e 00"),
    (0x48A308, "f3 48 0f 2c c3 f3 0f 11 59 1c 2b d0"),
    (0x48A319, "0f 2e 1d 5c b7 1e 00"),
    # StepOpenAnim: the same clock, its end test is the displaced ucomiss
    (0x48AF40, "f3 0f 10 59 1c f3 0f 58 1d bb 6c 1e 00"),
    (0x48AF54, "0f 28 d3 f3 0f 11 59 1c"),
    # et99: xmm0 = old = [rbx+0x13C0] > 0, new = old - s (world_anims.h literal)
    (0x599673, "f3 0f 10 83 c0 13 00 00 0f 29 74 24 60 0f 57 f6 0f 2f f0 0f 82 d2 00 00 00"),
    (0x59975E, "f3 0f 5c 05 a2 84 0d 00"),
    (0x59976D, "f3 0f 11 83 c0 13 00 00 7a 34 75 32"),
    # em59: the motion advance runs before the test; xmm0 = 23.0
    (0x2A8130, "48 8b cf"),
    (0x2A813B, "e8 e0 12 f9 ff"),
    (0x2A816A, "f3 0f 10 05 fa 17 3d 00"),
    (0x2A8179, "0f 8a 6b 01 00 00 0f 85 65 01 00 00"),
    # em4d: the motion advance runs before the window; xmm0 = frame, xmm7 = 10.0
    (0x28E443, "48 8b cb e8 d5 af fa ff"),
    (0x28E484, "f3 0f 10 83 48 0f 00 00 0f 2f 05 e9 75 3e 00 0f 82 30 02 00 00"),
    (0x28E4A1, "f3 0f 10 3d 2f 4a 3e 00"),
    (0x28E4CE, "f3 0f 10 83 48 0f 00 00 0f 2f c7 0f 82 8b 00 00 00"),
    # 239420: [f54] *= [1080] around the advance 4B9C80
    (0x239420, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 f3 0f 10 b1 54 0f 00 00 0f 28 c6"
               " f3 0f 59 81 80 10 00 00 f3 0f 11 81 54 0f 00 00 e8 32 08 28 00"),
    # 4B9C80: xmm7 = (mode byte == 1 ? [select] : 1.0) * [B6ACC0]; frame += xmm7 * [f54]
    (0x4B9C89, "80 3d b5 0f 6b 00 01"),
    (0x4B9C9E, "f3 44 0f 10 05 61 7f 1b 00 75 0a"),
    (0x4B9CB1, "eb 04 41 0f 28 f8 48 8b 81 38 0f 00 00 f3 0f 59 3d fa 0f 6b 00"),
    (0x4B9F0F, "0f 28 c7 f3 0f 59 85 54 0f 00 00 f3 0f 58 85 48 0f 00 00"
               " f3 0f 11 85 48 0f 00 00"),
)
SELECT = 0x4B9CA9  # movss xmm7, [rip+d]: mode_constants.h retargets it
SELECT_ORIG = "f3 0f 10 3d 57 81 1b 00"

# The world_anims.h window before each boss age: movss xmm0, [actor+0x1080]
# (`actor step`); the site's stock comparisons follow.
AGE_WINDOWS = {
    0x26B18E: (0x26B186, "f3 0f 10 82 80 10 00 00"),
    0x281B21: (0x281B18, "f3 41 0f 10 86 80 10 00 00"),
    0x29B327: (0x29B31F, "f3 0f 10 82 80 10 00 00"),
    0x2B482F: (0x2B4827, "f3 0f 10 82 80 10 00 00"),
    0x5CC4FE: (0x5CC4F5, "f3 41 0f 10 86 80 10 00 00"),
    0x5D3DB1: (0x5D3DA9, "f3 0f 10 82 80 10 00 00"),
    0x5DBBA9: (0x5DBBA0, "f3 41 0f 10 86 80 10 00 00"),
    0x5E959C: (0x5E9593, "f3 41 0f 10 86 80 10 00 00"),
    0x5F31E0: (0x5F31D8, "f3 0f 10 82 80 10 00 00"),
}


def flags_dead(md, img, at, bound=24):
    """Every path from `at` writes all six status flags (or calls) before it
    reads one. Follows unconditional jumps; a conditional branch is a read."""
    status = (X.X86_EFLAGS_MODIFY_CF | X.X86_EFLAGS_MODIFY_PF | X.X86_EFLAGS_MODIFY_ZF |
              X.X86_EFLAGS_MODIFY_SF | X.X86_EFLAGS_MODIFY_OF | X.X86_EFLAGS_MODIFY_AF)
    reset = {X.X86_EFLAGS_RESET_CF: X.X86_EFLAGS_MODIFY_CF,
             X.X86_EFLAGS_RESET_PF: X.X86_EFLAGS_MODIFY_PF,
             X.X86_EFLAGS_RESET_ZF: X.X86_EFLAGS_MODIFY_ZF,
             X.X86_EFLAGS_RESET_SF: X.X86_EFLAGS_MODIFY_SF,
             X.X86_EFLAGS_RESET_OF: X.X86_EFLAGS_MODIFY_OF,
             X.X86_EFLAGS_RESET_AF: X.X86_EFLAGS_MODIFY_AF}
    tests = (X.X86_EFLAGS_TEST_CF | X.X86_EFLAGS_TEST_PF | X.X86_EFLAGS_TEST_ZF |
             X.X86_EFLAGS_TEST_SF | X.X86_EFLAGS_TEST_OF | X.X86_EFLAGS_TEST_AF)
    # (DF is left out: capstone reports SSE moves as reading it, and no stub
    # changes DF.)
    for _ in range(bound):
        ins = decode(md, img, at, at + 16)[0]
        if ins.mnemonic in ("call", "ret"):
            return True
        if ins.mnemonic == "jmp" and ins.operands[0].type == X.X86_OP_IMM:
            at = ins.operands[0].imm - BASE
            continue
        if ins.eflags & tests or ins.group(capstone.CS_GRP_JUMP):
            return False
        written = ins.eflags
        for bit, mod in reset.items():
            if written & bit:
                written |= mod
        if written & status == status:
            return True
        at += ins.size
    return False


def prove_sites(md, img, text, funcs):
    # Overlaps with every other family, including world_anims.h after 135537
    # left it. The checker's view of this family is left out.
    with contextlib.redirect_stdout(io.StringIO()):
        others, _detours, _loads = cps.all_sites(img)
    spans = [(rva, length, label) for rva, (label, length, _raw) in others.items()
             if label != LABEL]
    for rva, length, label in spans:
        for at, hex_bytes, *_ in SITES:
            end = at + len(bytes.fromhex(hex_bytes))
            need(end <= rva or rva + length <= at,
                 f"{label} at main+{rva:X} overlaps main+{at:X}")
    labels = {rva: (label, length) for rva, length, label in spans}
    need(0x135537 not in labels, "world_anims.h still patches the cut clock main+135537")
    need(labels.get(0x48A2F8, ("", 0))[0] == "phase_steps.h" and
         labels.get(0x48AF45, ("", 0))[0] == "phase_steps.h",
         "the overlay clocks' phase step literals moved")
    need(labels.get(0x59975E, ("", 0))[0] == cps.WORLD_LITERAL,
         "et99's step is no longer a world_anims.h literal")
    for site, (window, hex_bytes) in AGE_WINDOWS.items():
        raw = bytes.fromhex(hex_bytes)
        need(labels.get(window) == ("world_anims.h", len(raw)) and window + len(raw) == site and
             img[window:site] == raw, f"world_anims.h's actor step no longer ends at main+{site:X}")
    need(img[SELECT:SELECT + 8] == bytes.fromhex(SELECT_ORIG) and SELECT in labels,
         "the motion advance's half-step select changed")
    for rva, hex_bytes in EVIDENCE:
        raw = bytes.fromhex(hex_bytes)
        need(img[rva:rva + len(raw)] == raw, f"evidence changed at main+{rva:X}")
    for rva in UNTOUCHED:
        need(all(not (at <= rva < at + len(bytes.fromhex(h))) for at, h, *_ in SITES),
             f"verified false positive main+{rva:X} would be patched")
    for rva, want in ((ONE, 1.0), (SIX_RVA, 6.0), (TWENTY_RVA, 20.0),
                      (TWENTY_THREE, 23.0), (TEN, 10.0)):
        need(struct.unpack_from("<f", img, rva)[0] == want, f"constant at main+{rva:X} changed")
    for at, target in ((0x2A813B, 0x239420), (0x28E446, 0x239420), (0x239449, 0x4B9C80)):
        ins = decode(md, img, at, at + 5)[0]
        need(ins.mnemonic == "call" and ins.operands[0].imm - BASE == target,
             f"main+{at:X} no longer calls main+{target:X}")
    for at, want in ((0x2A816A, TWENTY_THREE), (0x28E4A1, TEN), (0x48A319, SIX_RVA),
                     (0x4B9C89, MODE_BYTE), (0x4B9C9E, ONE), (0x4B9CBE, MOTION_SCALE),
                     (0x28E48C, SIX_RVA)):
        ins = decode(md, img, at, at + 16)[0]
        mem = [op for op in ins.operands if op.type == X.X86_OP_MEM]
        need(mem and mem[0].mem.base == X.X86_REG_RIP and rip_target(ins, mem[0]) == want,
             f"main+{at:X} no longer reads main+{want:X}")
    # The continuations whose flags a stub synthesizes or leaves changed.
    for at in (0x599779, 0x5997AB, 0x2A8185, 0x2A82EA, 0x28E4B2, 0x48A308, 0x13553F):
        need(flags_dead(md, img, at), f"flags are live at main+{at:X}")

    insns = cps.disassemble(img, *text)
    _, targets = cps.switch_destinations(img, insns, *text)
    for at, mnemonic, operand, size in insns:
        flow = mnemonic.removeprefix("bnd ")
        if (flow.startswith(("j", "loop")) or flow == "call") and operand.startswith("0x"):
            targets.add(int(operand, 16) - BASE)
        elif mnemonic == "lea" and "[rip " in operand:
            ins = decode(md, img, at, at + size)[0]
            targets.add(rip_target(ins, ins.operands[1]))
    targets.update(lo for lo, _ in funcs)
    decoded = {at: size for at, _, _, size in insns}
    for at, hex_bytes, mnemonics, kind, _reg in SITES:
        raw = bytes.fromhex(hex_bytes)
        end = at + len(raw)
        need(5 <= len(raw) <= MAX_BYTES and img[at:end] == raw, f"unexpected bytes at main+{at:X}")
        body = decode(md, img, at, end)
        need(sum(i.size for i in body) == len(raw) and
             [i.mnemonic for i in body] == mnemonics.split() and
             all(decoded.get(i.address - BASE) == i.size for i in body),
             f"instruction boundaries or decode changed at main+{at:X}")
        for inner in range(at + 1, end):
            need(inner not in targets and struct.pack("<Q", BASE + inner) not in img,
                 f"branch or code pointer enters main+{at:X} at main+{inner:X}")
        for i in body:
            for op in i.operands:
                if op.type == X.X86_OP_MEM and op.mem.base == X.X86_REG_RIP:
                    want = {"cut": ONE, "open": SIX_RVA, "et99": TWENTY_RVA}.get(kind)
                    need(rip_target(i, op) == want, f"unexpected RIP operand at main+{at:X}")
            if i.group(capstone.CS_GRP_JUMP):
                need(kind == "em4d" and i.operands[0].imm - BASE == EM4D_OUT,
                     f"unexpected displaced branch at main+{at:X}")
        if kind == "age":
            # xmm0 holds the step; the sum is compared with the lifetime and stored
            nxt = decode(md, img, end, end + 40)
            reg = _reg
            stores = [i for i in nxt[:5] if i.mnemonic == "movss" and
                      i.op_str == f"dword ptr [{reg} + 0xc], xmm0"]
            compares = [i for i in nxt[:5] if i.mnemonic == "comiss" and "xmm0" in i.op_str]
            need(stores and compares, f"age at main+{at:X} is not compared and stored")


class Pool:
    def __init__(self):
        self.code = bytearray()
        self.fixups = []

    @property
    def pos(self):
        return DATA + len(self.code)

    def emit(self, data):
        self.code.extend(bytes.fromhex(data) if isinstance(data, str) else data)

    def rel(self, opcode, target, suffix=b"", image=False):
        self.emit(opcode)
        field = self.pos
        end = field + 4 + len(suffix)
        self.emit(struct.pack("<i", 0 if image else target - end) + suffix)
        if image:
            self.fixups.append((field, end, target))
        return field, end

    def branch(self, opcode):
        return self.rel(bytes.fromhex(opcode), self.pos + len(bytes.fromhex(opcode)) + 4)

    def land(self, *refs):
        for field, end in refs:
            struct.pack_into("<i", self.code, field - DATA, self.pos - end)

    def jump(self, target):
        self.rel(b"\xe9", target, image=True)

    def active_test(self):
        self.rel(b"\x80\x3d", ACTIVE, b"\x00")  # cmp byte [ACTIVE], 0

    def save(self, n):
        self.emit({1: "48 8d 64 24 f0 f3 0f 7f 0c 24",
                   2: "48 8d 64 24 e0 f3 0f 7f 0c 24 f3 0f 7f 54 24 10"}[n])

    def restore(self, n):
        self.emit({1: "f3 0f 6f 0c 24 48 8d 64 24 10",
                   2: "f3 0f 6f 0c 24 f3 0f 6f 54 24 10 48 8d 64 24 20"}[n])

    def ccall(self, slot, args):
        """Call a C helper. Every volatile register except xmm0's low lane
        survives, and the return value replaces that lane only, like addss."""
        self.emit("9c 50 51 52 41 50 41 51 41 52 41 53 55 48 89 e5 48 83 e4 f0"
                  " 48 81 ec 80 00 00 00")
        for k in range(6):
            self.emit(f"f3 0f 7f {0x44 + 8 * k:02x} 24 {0x20 + 16 * k:02x}")
        self.emit(args)
        self.rel(b"\xff\x15", slot)
        self.emit("f3 0f 11 44 24 20")
        for k in range(6):
            self.emit(f"f3 0f 6f {0x44 + 8 * k:02x} 24 {0x20 + 16 * k:02x}")
        self.emit("48 89 ec 5d 41 5b 41 5a 41 59 41 58 5a 59 58 9d")

    def motion_step(self, reg):
        """xmm1 = step = [obj+f54] * [obj+1080] * ([MOTION] * [B6ACC0]), in
        4B9C80's order; xmm2 is clobbered."""
        r = REG[reg]
        self.rel(b"\xf3\x0f\x10\x15", MOTION)                        # movss xmm2, [MOTION]
        self.rel(b"\xf3\x0f\x59\x15", MOTION_SCALE, image=True)     # mulss xmm2, [B6ACC0]
        self.emit(bytes([0xF3, 0x0F, 0x10, 0x88 | r]) + struct.pack("<I", 0xF54))
        self.emit(bytes([0xF3, 0x0F, 0x59, 0x88 | r]) + struct.pack("<I", 0x1080))
        self.emit("f3 0f 59 ca")                                     # mulss xmm1, xmm2
        self.rel(b"\x0f\x2f\x0d", ZERO)                             # comiss xmm1, [0.0]

    def make_stub(self, rva, raw, kind, reg):
        resume = rva + len(raw)
        if kind == "cut":
            # rcx = vm, xmm1 = t, r8d = cut
            self.ccall(FN_CUT, "48 89 d9 0f 28 c8 44 8b 43 18")
            self.jump(resume)
        elif kind == "age":
            r = REG[reg]
            self.emit("9c")
            self.active_test()
            active = self.branch("0f 85")
            self.emit(b"\x9d" + raw)
            self.jump(resume)
            self.land(active)
            self.emit("9d")
            # xmm1 = t = [obj+0xC], xmm2 = step, rcx = obj
            args = bytes([0xF3, 0x0F, 0x10, 0x48 | r, 0x0C]) + bytes.fromhex("0f 28 d0")
            if reg != "rcx":
                args += bytes([0x48, 0x89, 0xC1 | (r << 3)])
            self.ccall(FN_AGE, args)
            self.jump(resume)
        elif kind in ("close", "open"):
            self.emit("9c")
            self.active_test()
            stock = self.branch("0f 84")
            self.rel(b"\x0f\x2e\x1d", SIX)                          # ucomiss xmm3, [6.0]
            keep = self.branch("0f 86")                              # <= 6 or NaN
            self.rel(b"\xf3\x0f\x5d\x1d", SIX)                      # minss xmm3, [6.0]
            self.land(stock, keep)
            self.emit("9d")
            if kind == "close":
                self.emit(raw)
            else:
                self.rel(b"\x0f\x2e\x1d", SIX_RVA, image=True)      # the displaced ucomiss
            self.jump(resume)
        elif kind == "et99":
            self.active_test()
            stock = self.branch("0f 84")
            self.save(1)
            self.emit("f3 0f 10 8b c0 13 00 00")                     # movss xmm1, [rbx+13C0]
            self.rel(b"\x0f\x2f\x0d", TWENTY_RVA, image=True)       # comiss old, 20
            miss1 = self.branch("0f 86")                             # old <= 20 or NaN
            self.rel(b"\x0f\x2f\x05", TWENTY_RVA, image=True)       # comiss new, 20
            miss2 = self.branch("0f 87")                             # new > 20
            miss3 = self.branch("0f 8a")                             # NaN
            self.emit("0f 2e c9")                                    # hit: ZF=1 PF=0 CF=0
            self.restore(1)
            self.jump(resume)
            self.land(miss1, miss2, miss3)
            self.rel(b"\xf3\x0f\x10\x0d", TWENTY)                   # miss: 20 vs 0
            self.rel(b"\x0f\x2e\x0d", ZERO)                         # ZF=0 PF=0 CF=0
            self.restore(1)
            self.jump(resume)
            self.land(stock)
            self.rel(b"\x0f\x2e\x05", TWENTY_RVA, image=True)
            self.jump(resume)
        elif kind == "em59":
            self.active_test()
            stock = self.branch("0f 84")
            self.save(2)
            self.motion_step(reg)
            plain1 = self.branch("0f 86")                            # step <= 0 or NaN
            self.emit("f3 0f 10 97 48 0f 00 00")                     # movss xmm2, [rdi+F48]
            self.emit("0f 2f d0")                                    # comiss frame, 23
            plain2 = self.branch("0f 82")                            # frame < 23 or NaN
            self.emit("f3 0f 5c d1")                                 # prev = frame - step
            self.emit("0f 2f c2")                                    # comiss 23, prev
            plain3 = self.branch("0f 86")                            # prev >= 23
            self.restore(2)
            self.emit("0f 2e c0")                                    # hit: ZF=1 PF=0 CF=0
            self.jump(resume)
            self.land(plain1, plain2, plain3)
            self.restore(2)
            self.land(stock)
            self.emit(raw)                                           # ucomiss xmm0, [rdi+F48]
            self.jump(resume)
        elif kind == "em4d":
            self.emit(raw[:3])                                       # comiss xmm7, xmm0
            self.rel(b"\x0f\x83", resume, image=True)               # frame <= 10: stock path
            self.active_test()
            out = self.branch("0f 84")
            self.save(2)
            self.motion_step(reg)
            out1 = self.branch("0f 86")                              # step <= 0 or NaN
            self.emit("0f 28 d0 f3 0f 5c d1")                        # prev = frame - step
            self.emit("0f 2f fa")                                    # comiss 10, prev
            out2 = self.branch("0f 86")                              # prev >= 10 or NaN
            self.restore(2)
            self.emit(raw[:3])                                       # the crossing tick enters
            self.jump(resume)
            self.land(out1, out2)
            self.restore(2)
            self.land(out)
            self.emit(raw[:3])
            self.jump(EM4D_OUT)
        else:
            raise Fail(kind)


def check_code(md, pool, stubs):
    """Each stub decodes, and every internal branch lands on an instruction."""
    starts = set()
    ends = sorted(stubs) + [pool.pos]
    for a, b in zip(ends, ends[1:]):
        b0 = a
        for i in md.disasm(bytes(pool.code[a - DATA:b - DATA]), a):
            starts.add(i.address)
            b0 = i.address + i.size
        need(b0 == b or all(x == 0xCC for x in pool.code[b0 - DATA:b - DATA]),
             f"stub at {a:X} does not decode")
    image_fields = {f for f, _, _ in pool.fixups}
    for i in md.disasm(bytes(pool.code[CODE - DATA:]), CODE):
        if i.group(capstone.CS_GRP_JUMP) and i.operands[0].type == X.X86_OP_IMM:
            field = i.address + i.size - 4
            need(field in image_fields or i.operands[0].imm in starts,
                 f"pool branch at {i.address:X} lands mid-instruction")


def emit_header():
    sha, _pe, img, text, funcs = load()
    need(sha == FRAME_SHA1, f"unsupported main.dll SHA-1 {sha}")
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    prove_sites(md, img, text, funcs)
    pool = Pool()
    pool.emit(struct.pack("<fff", 6.0, 20.0, 0.0))
    pool.emit(b"\x00" * (CODE - pool.pos))
    rows, stubs = [], []
    for rva, hex_bytes, _, kind, reg in SITES:
        pool.emit(b"\xcc" * (-pool.pos % 16))
        stub = pool.pos
        stubs.append(stub)
        raw = bytes.fromhex(hex_bytes)
        pool.make_stub(rva, raw, kind, reg)
        rows.append(f"    {{0x{rva:X}, 0x{stub:X}, {len(raw)}, {KINDS.index(kind)}, "
                    f"{{{hex_list(raw)}}}}},  // {kind}")
    need(pool.pos <= POOL_SIZE, "stubs exceed their pool")
    check_code(md, pool, stubs)
    for field, end, target in pool.fixups:
        need(CODE <= field < end <= pool.pos and 0 <= target < len(img), "invalid image fixup")
    print(f"{len(rows)} sites, {len(pool.fixups)} image fixups, {pool.pos - CODE} bytes of code")
    lines = [
        "// Generated by tools/gen_exact_triggers.py. Do not edit by hand.",
        "#pragma once",
        "#include <cstdint>",
        "",
        f'#define EXACT_TRIGGERS_MAIN_SHA1 "{sha}"',
    ]
    for name, val in (("Active", ACTIVE), ("FnCut", FN_CUT), ("FnAge", FN_AGE),
                      ("Motion", MOTION), ("DataOffset", DATA), ("CodeOffset", CODE),
                      ("PoolSize", POOL_SIZE), ("SelectRva", SELECT),
                      ("ModeByteRva", MODE_BYTE)):
        lines.append(f"static constexpr uint32_t kExactTriggers{name} = 0x{val:X};")
    lines += [
        "",
        "// kind: 0 cut clock (C helper at every rate), 1 overlay close, 2 overlay open,",
        "// 3 et99 crossing, 4 em59 crossing, 5 em4d window, 6 boss age (C helper)",
        "struct ExactTriggerSite {",
        "    uint32_t rva;",
        "    uint16_t stub;",
        "    uint8_t len, kind;",
        f"    uint8_t orig[{MAX_BYTES}];",
        "};",
        "static constexpr ExactTriggerSite kExactTriggerSites[] = {",
        *rows,
        "};",
        "",
        "struct ExactTriggerFixup {",
        "    uint16_t field, next;",
        "    uint32_t target;",
        "};",
        "static constexpr ExactTriggerFixup kExactTriggerFixups[] = {",
        *(f"    {{0x{f:X}, 0x{n:X}, 0x{t:X}}}," for f, n, t in pool.fixups),
        "};",
        "",
        "// From kExactTriggersDataOffset: the constants, then the stubs.",
        "static constexpr uint8_t kExactTriggerCode[] = {",
        *(f"    {hex_list(pool.code[i:i + 16])}," for i in range(0, len(pool.code), 16)),
        "};",
        "",
    ]
    (SRC / "exact_triggers.h").write_text("\n".join(lines), encoding="ascii", newline="\n")


def hex_list(raw):
    return ", ".join(f"0x{b:02X}" for b in raw)


if __name__ == "__main__":
    try:
        emit_header()
    except Fail as exc:
        sys.exit(str(exc))
