#!/usr/bin/env python3
"""Generate the residual VariableDt consumer stubs from the supported main.dll.

Each trampoline saves the incoming flags before inspecting the pool or
counting entries. It restores them before running displaced code, including
INC/DEC which leave CF alone. The stack is balanced at every exit. Only the
vibration skip synthesizes flags: the original JNE must take its skip exit.
The two audio divisors consume the virtual 60 Hz count, with a nonzero
remainder on skipped ticks. Their existing world animation detours still
own the DIV and keep its divisor at the stock 60 Hz value in VariableDt.

The pool follows the frame clock's mode stream: in a 30 Hz stock context two
60 Hz ticks can start on one frame below 60 fps. On such a frame the layout
counters (mult) step twice, the screen fade's elapsed count (fadeinc) steps a
second time while it stays short of its length, and the motion blend's F50
counts down by the 60 Hz ticks that ended (FadeEnd is a count, clamped at 0).
"""
import struct
import sys
from pathlib import Path

import capstone
from capstone import x86_const as X

import check_patch_sites as cps
from gen_day_clock import BASE, Fail, decode, load, need, rip_target

SRC = Path(__file__).resolve().parents[1] / "src"
FRAME_SHA1 = "703d292ab2cb50cc9e237e44722dec51d956b79c"
FPS = 0xB6AC44
ACTIVE_FLAG, SKIP_FLAG, ACTIVE_MULT, SKIP_MULT = range(4)
S60, VFC60, COUNTERS, CODE, POOL_SIZE = 4, 8, 0x20, 0xA0, 4096
# the motion blend (fade): hold on a repeated frame; a 60 Hz tick ends on
# this frame; its 60 Hz step and the 60 Hz phase before it; the constant 1.0
# FADE_END is the number of 60 Hz ticks that ended (0..2)
FADE_HOLD, FADE_END, FADE_STEP, FADE_PHASE, ONE = 0xC, 0xD, 0x10, 0x14, 0x18
# a second 60 Hz tick starts on this frame (the flag and mult gates' "again")
AGAIN_FLAG, AGAIN_MULT = 0xE, 0xF
MAX_BYTES = 10

# RVA, original bytes, instruction mnemonics, stub behavior, skip/zero exits.
SITES = (
    (0x14C46A, "ff c8 89 81 b0 00 00 00", "dec mov", "flag", 0, 0),
    (0x14C677, "ff c8 89 b3 b4 00 00 00", "dec mov", "dec_only", 0, 0),
    (0x1BECCF, "ff c8 89 41 6c", "dec mov", "flag", 0, 0),
    (0x3AAD63, "80 86 44 11 00 00 ff", "add", "vibration", 0, 0),
    (0x1C0BA9, "8b 86 84 02 00 00 85 c0", "mov test", "flag", 0x1C0BD0, 0),
    (0x1C1156, "8b 83 84 02 00 00 85 c0", "mov test", "flag", 0x1C15BC, 0),
    (0x1C7FCA, "f3 0f 58 89 a8 00 00 00", "addss", "scale", 0, 0),
    (0x1C8084, "f3 0f 58 8f a8 00 00 00", "addss", "scale", 0, 0),
    (0x3E2C34, "66 41 ff c2 66 44 89 53 0e", "inc mov", "fadeinc", 0, 0),
    (0x3B35EA, "0f b6 0d 53 76 7b 00", "movzx", "audio", 0, 0),
    (0x3B3943, "0f b6 0d fa 72 7b 00", "movzx", "audio", 0, 0),
    (0x1B2587, "66 ff 83 8e 00 00 00", "inc", "mult", 0, 0),
    (0x1B2736, "66 ff 83 88 00 00 00", "inc", "mult", 0, 0),
    (0x1B2897, "66 ff 83 8c 00 00 00", "inc", "mult", 0, 0),
    (0x1B2997, "66 ff 83 8a 00 00 00", "inc", "mult", 0, 0),
    (0x4B9D5B, "8b 8d 50 0f 00 00 85 c9 74 24", "mov test je",
     "fade", 0x4B9D91, 0x4B9D89),
)


def prove_sites(md, img, text, funcs):
    # Check neighbors before composing with other patch families.
    clocks = cps.frame_clocks()
    worlds, literals = cps.world_anims()
    modes = cps.read_mode_tables(img, {})
    spans = clocks + worlds + literals + [(rva, raw, label)
                                          for rva, (label, _, raw) in modes.items()]
    for rva, raw, label in spans:
        for at, hex_bytes, *_ in SITES:
            end = at + len(bytes.fromhex(hex_bytes))
            need(end <= rva or rva + len(raw) <= at,
                 f"{label} at main+{rva:X} overlaps main+{at:X}")
    known = {rva: raw for rva, raw, _ in spans}
    for rva in (0x14C667, 0x1BECC3, 0x3B35CD, 0x3B35F5, 0x3B3926, 0x3B394E, 0x4B651E):
        need(rva in known and img[rva:rva + len(known[rva])] == known[rva],
             f"neighboring patch evidence changed at main+{rva:X}")

    insns = cps.disassemble(img, *text)
    _, targets = cps.switch_destinations(img, insns, *text)
    for at, mnemonic, operand, size in insns:
        flow = mnemonic.removeprefix("bnd ")
        if (flow.startswith(("j", "loop")) or flow == "call") and operand.startswith("0x"):
            targets.add(int(operand, 16) - BASE)
        elif mnemonic == "lea" and "[rip " in operand:
            # A code pointer loaded directly with LEA also cannot enter a stub halfway.
            ins = decode(md, img, at, at + size)[0]
            targets.add(rip_target(ins, ins.operands[1]))
    targets.update(lo for lo, _ in funcs)
    decoded = {at: size for at, _, _, size in insns}
    for at, hex_bytes, mnemonics, kind, _, zero in SITES:
        raw = bytes.fromhex(hex_bytes)
        end = at + len(raw)
        need(img[at:end] == raw, f"unexpected bytes at main+{at:X}")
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
                    need(kind == "audio" and rip_target(i, op) == FPS,
                         f"unexpected RIP operand at main+{at:X}")
            if i.group(capstone.CS_GRP_JUMP):
                need(kind == "fade" and i.operands[0].imm == BASE + zero,
                     f"unexpected displaced branch at main+{at:X}")

    # These are the live-out and consumer assumptions of the alternate paths.
    # The two dot paths enter cookie-check epilogues: reload saved registers,
    # write RCX, set flags with XOR, and call a check that reads only RCX.
    neighbors = {
        0x14C67F: "48 8b b4 24 88 00 00 00 89 83 b0 00 00 00",
        0x1C0BB1: "7e 04 ff c8 eb 13 8b 46 0c 83 f8 1e 7d 05 ff c0 89 46 0c"
                  " 8b 86 88 02 00 00 89 86 84 02 00 00",
        0x1C0BD0: "4c 8b b4 24 88 1a 00 00 48 8b 8d 70 19 00 00 48 33 cc e8 b9 bc 49 00",
        0x1C115E: "7e 0d ff c8 89 83 84 02 00 00 e9 4f 04 00 00",
        0x1C15BC: "48 8b 8d 30 15 00 00 48 33 cc e8 d5 b2 49 00",
        0x3AAD6A: "75 5e 48 89 86 10 11 00 00 eb 55",
        0x3AADCA: "48 8b 86 20 11 00 00 48 85 c0",
        0x3B35D5: "75 13",
        0x3B35E4: "8b 05 36 76 7b 00",
        0x3B35F1: "33 d2 d1 e9 f7 f1 85 d2 75 23",
        0x3B392E: "75 13",
        0x3B393D: "8b 05 dd 72 7b 00",
        0x3B394A: "33 d2 d1 e9 f7 f1 85 d2 75 23",
        0x4B6476: "48 c7 05 bb 47 6b 00 04 00 00 00 c6 05 bc 47 6b 00 1e"
                  " 80 3d b6 47 6b 00 01 75 25",
        0x4B9D89: "48 8b cd e8 cf e3 ff ff",
        0x4B9D91: "f6 85 4c 0f 00 00 08",
        0x65C8A0: "48 3b 0d 99 f7 17 00 f2 75 12 48 c1 c1 10 66 f7 c1 ff ff f2 75 02 f2 c3",
        # the layout counters' continuations: the count goes to a call
        # (flags dead), then `count > length` wraps it to 0, so a count
        # stepped twice past the length wraps on the same frame stock's would
        0x1B258E: "48 8b cf e8 8a 66 00 00 0f bf c8 0f b7 83 8e 00 00 00 3b c1 7e 3b",
        0x1B273D: "48 8b cf e8 0b 65 00 00 0f bf c8 0f b7 83 88 00 00 00 3b c1 7e 47",
        0x1B289E: "48 8b cf e8 da 63 00 00 0f bf c8 0f b7 83 8c 00 00 00 3b c1 7e 38",
        0x1B299E: "48 8b cf e8 0a 63 00 00 0f bf c8 0f b7 83 8a 00 00 00 3b c1 7e 38",
        # the screen fade (3E2B60): rbx = this (mov rbx, rcx), its length
        # +C read before the elapsed count +E; `length == elapsed` ends it;
        # after the store eax is reloaded and the flags rewritten by test
        0x3E2B82: "48 8b d9",
        0x3E2B8D: "0f b7 49 0c 44 0f b7 53 0e",
        0x3E2BAB: "66 41 3b ca 75 23",
        0x3E2C3D: "0f b6 43 10 c7 45 a7 60 00 00 00 a8 10",
    }
    for at, hex_bytes in neighbors.items():
        raw = bytes.fromhex(hex_bytes)
        need(img[at:at + len(raw)] == raw, f"continuation changed at main+{at:X}")
    # the fade's step path (3E2BD4..3E2C34) keeps rbx and writes neither +C nor +E
    for i in decode(md, img, 0x3E2BD4, 0x3E2C34):
        need(not i.group(capstone.CS_GRP_JUMP) and i.mnemonic != "call" and
             "rbx" not in {i.reg_name(r) for r in i.regs_access()[1]} and
             not (i.operands and i.operands[0].type == X.X86_OP_MEM and
                  i.operands[0].mem.base == X.X86_REG_RBX and
                  0xA <= i.operands[0].mem.disp <= 0xF),
             f"screen fade step path changed at {i.address - BASE:X}")
    for start, end in ((0x1C0BD0, 0x1C0BF1), (0x1C15BC, 0x1C15D9)):
        body = decode(md, img, start, end)
        need(body[-1].mnemonic == "ret" and
             not any(i.reg_name(reg) in ("rax", "eax", "ax", "al", "ah")
                     for i in body for reg in i.regs_access()[0]),
             f"dot epilogue at main+{start:X} reads the skipped EAX result")


class Pool:
    def __init__(self):
        self.code = bytearray()
        self.fixups = []

    @property
    def pos(self):
        return CODE + len(self.code)

    def emit(self, data):
        self.code.extend(data)

    def rel(self, opcode, target, suffix=b"", image=False):
        self.emit(opcode)
        field = self.pos
        end = field + 4 + len(suffix)
        self.emit(struct.pack("<i", 0 if image else target - end) + suffix)
        if image:
            self.fixups.append((field, end, target))
        return field, end

    def branch(self, opcode):
        return self.rel(opcode, self.pos + len(opcode) + 4)

    def land(self, ref):
        field, end = ref
        struct.pack_into("<i", self.code, field - CODE, self.pos - end)

    def jump(self, target):
        self.rel(b"\xe9", target, image=True)

    def cmp_zero(self, slot):
        self.rel(b"\x80\x3d", slot, b"\x00")

    def count(self, slot):
        self.rel(b"\xff\x05", slot)

    def make_fade(self, entered, rva, resume, skip):
        # Motion_Advance moves the pose 1/F50 of the way to the motion's each
        # tick (F50 = 60 Hz ticks left, then decremented). Under the frame
        # clock the pose moves every frame by step / R, where R = F50 - phase
        # is the time left from this frame's start, and F50 counts down on the
        # frame a 60 Hz tick ends on, so R runs down continuously, the weight
        # reaches 1 on the blend's last frame and EvalPose takes over at 0 as
        # before. At an even 60 fps this is the stock 1/F50 every frame.
        call = 0x4B9D82
        need(resume == 0x4B9D65 and skip == 0x4B9D91, "fade exits moved")
        self.cmp_zero(ACTIVE_MULT)
        stock = self.branch(b"\x0f\x84")
        self.cmp_zero(FADE_HOLD)
        held = self.branch(b"\x0f\x85")
        self.count(entered + 4)
        self.emit(b"\x0f\x57\xc9")                  # xorps xmm1, xmm1
        self.emit(b"\xf3\x48\x0f\x2a\xc9")          # cvtsi2ss xmm1, rcx
        self.rel(b"\xf3\x0f\x5c\x0d", FADE_PHASE)    # subss xmm1, [phase]: R
        self.rel(b"\xf3\x0f\x10\x05", FADE_STEP)     # movss xmm0, [step]
        self.emit(b"\x0f\x2f\xc1")                  # comiss xmm0, xmm1
        full = self.branch(b"\x0f\x83")             # jae: step >= R
        self.emit(b"\xf3\x0f\x5e\xc1")              # divss xmm0, xmm1
        self.emit(b"\x0f\x28\xc8")                  # movaps xmm1, xmm0
        weighed = self.branch(b"\xe9")
        self.land(full)
        self.rel(b"\xf3\x0f\x10\x0d", ONE)           # movss xmm1, [1.0]
        self.land(weighed)
        # F50 counts down by the 60 Hz ticks that ended on this frame (two
        # can, below 60 fps in a 30 Hz context), never below 0
        self.rel(b"\x0f\xb6\x05", FADE_END)          # movzx eax, byte [ends]
        self.emit(b"\x85\xc0")                      # test eax, eax
        keep = self.branch(b"\x0f\x84")
        self.emit(b"\x29\xc1")                      # sub ecx, eax
        self.emit(b"\x79\x02\x31\xc9")              # jns; xor ecx, ecx
        self.emit(b"\x89\x8d\x50\x0f\x00\x00")      # mov [rbp+F50], ecx
        self.land(keep)
        self.emit(b"\x89\xc8")                      # mov eax, ecx
        self.emit(b"\x48\x89\xe9\x9d")              # mov rcx, rbp; popfq
        self.jump(call)
        self.land(stock)
        self.count(entered + 4)
        self.emit(b"\x9d")
        self.jump(resume)
        self.land(held)
        self.emit(b"\x9d")
        self.jump(skip)

    def make_stub(self, i, rva, raw, kind, skip, zero):
        resume = rva + len(raw)
        entered = COUNTERS + 8 * i
        self.emit(b"\x9c")  # pushfq
        self.count(entered)

        if kind == "fade":
            self.emit(b"\x9d" + raw[:-2])  # popfq; mov/test ECX
            self.rel(b"\x0f\x84", zero, image=True)
            self.emit(b"\x9c")  # the original TEST flags are still live
            self.make_fade(entered, rva, resume, skip)
            return

        if kind == "scale":
            self.count(entered + 4)
            self.cmp_zero(ACTIVE_FLAG)
            inactive = self.branch(b"\x0f\x84")
            self.emit(b"\x9d")
            self.rel(b"\xf3\x0f\x59\x0d", S60)  # mulss xmm1, [s60]
            scaled = self.branch(b"\xe9")
            self.land(inactive)
            self.emit(b"\x9d")
            self.land(scaled)
            self.emit(raw)
            self.jump(resume)
        elif kind == "audio":
            self.cmp_zero(ACTIVE_FLAG)
            inactive = self.branch(b"\x0f\x84")
            self.emit(b"\xb9\x3c\x00\x00\x00")  # mov ecx, 60
            self.cmp_zero(SKIP_FLAG)
            skipped = self.branch(b"\x0f\x85")
            self.rel(b"\x8b\x05", VFC60)  # mov eax, [vfc60]
            self.count(entered + 4)
            self.emit(b"\x9d")
            self.jump(resume)
            self.land(skipped)
            self.emit(b"\x9d\xb8\x01\x00\x00\x00")  # popfq; mov eax, 1
            self.jump(resume)
            self.land(inactive)
            self.count(entered + 4)
            self.emit(b"\x9d")
            self.rel(raw[:3], FPS, image=True)
            self.jump(resume)
        else:
            self.cmp_zero(SKIP_MULT if kind == "mult" else SKIP_FLAG)
            skipped = self.branch(b"\x0f\x85")
            self.count(entered + 4)
            if kind in ("mult", "fadeinc"):
                # a second 60 Hz tick starts on this frame
                self.cmp_zero(AGAIN_MULT if kind == "mult" else AGAIN_FLAG)
                once = self.branch(b"\x0f\x84")
                if kind == "mult":
                    self.emit(b"\x9d" + raw + raw)  # inc twice; flags dead (a call next)
                else:
                    # inc r10w; again only while short of the length +C, whose
                    # `length == elapsed` test ends the fade; then the store
                    self.emit(b"\x9d" + raw[:4] +
                              b"\x66\x44\x3b\x53\x0c"    # cmp r10w, [rbx+0Ch]
                              b"\x73\x04" + raw[:4] +      # jae; inc r10w
                              raw[4:])
                self.jump(resume)
                self.land(once)
            self.emit(b"\x9d" + (b"" if kind == "fade" else raw))
            self.jump(resume)
            self.land(skipped)
            self.emit(b"\x9d")
            if kind == "dec_only":
                self.emit(raw[2:])  # the adjacent store is unconditional
            elif kind == "vibration":
                self.emit(b"\x48\x85\xe4")  # test rsp, rsp: force JNE at resume
            self.jump(skip or resume)


def emit_header():
    sha, _pe, img, text, funcs = load()
    need(sha == FRAME_SHA1, f"unsupported main.dll SHA-1 {sha}")
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    prove_sites(md, img, text, funcs)
    need(COUNTERS + len(SITES) * 8 <= CODE and CODE % 16 == 0,
         "counters must fit before aligned code")
    pool = Pool()
    rows = []
    for i, (rva, hex_bytes, _, kind, skip, zero) in enumerate(SITES):
        pool.emit(b"\xcc" * (-pool.pos % 16))
        stub = pool.pos
        raw = bytes.fromhex(hex_bytes)
        need(5 <= len(raw) <= MAX_BYTES, f"invalid detour length at main+{rva:X}")
        pool.make_stub(i, rva, raw, kind, skip, zero)
        rows.append(f"    {{0x{rva:X}, 0x{stub:X}, {len(raw)}, {{{hex_list(raw)}}}}},  // {kind}")
    need(pool.pos <= POOL_SIZE, "trampolines exceed their pool")
    # Check all image fixups at the preferred base. The runtime also checks
    # each direction with the actual allocation and module addresses.
    for field, end, target in pool.fixups:
        need(CODE <= field < end <= pool.pos and 0 <= target < len(img), "invalid image fixup")
        struct.pack("<i", target - end)
    print(f"{len(rows)} sites, {len(pool.fixups)} image fixups, {pool.pos - CODE} bytes of code")
    lines = [
        "// Generated by tools/gen_variable_consumers.py. Do not edit by hand.",
        "#pragma once",
        "#include <cstdint>",
        "",
        f'#define VARIABLE_CONSUMERS_MAIN_SHA1 "{sha}"',
    ]
    for name, val in (
        ("ActiveFlag", ACTIVE_FLAG), ("SkipFlag", SKIP_FLAG),
        ("ActiveMult", ACTIVE_MULT), ("SkipMult", SKIP_MULT),
        ("S60", S60), ("Vfc60", VFC60), ("FadeHold", FADE_HOLD), ("FadeEnd", FADE_END),
        ("FadeStep", FADE_STEP), ("FadePhase", FADE_PHASE), ("One", ONE),
        ("AgainFlag", AGAIN_FLAG), ("AgainMult", AGAIN_MULT),
        ("CounterOffset", COUNTERS),
        ("CodeOffset", CODE), ("PoolSize", POOL_SIZE),
    ):
        lines.append(f"static constexpr uint32_t kVariableConsumers{name} = 0x{val:X};")
    lines += [
        "",
        "struct VariableConsumerSite {",
        "    uint32_t rva;",
        "    uint16_t stub;",
        "    uint8_t len;",
        f"    uint8_t orig[{MAX_BYTES}];",
        "};",
        "static constexpr VariableConsumerSite kVariableConsumerSites[] = {",
        *rows,
        "};",
        "",
        "struct VariableConsumerFixup {",
        "    uint16_t field, next;",
        "    uint32_t target;",
        "};",
        "static constexpr VariableConsumerFixup kVariableConsumerFixups[] = {",
        *(f"    {{0x{f:X}, 0x{n:X}, 0x{t:X}}}," for f, n, t in pool.fixups),
        "};",
        "",
        "static constexpr uint8_t kVariableConsumerCode[] = {",
        *(f"    {hex_list(pool.code[i:i + 16])}," for i in range(0, len(pool.code), 16)),
        "};",
        "",
    ]
    (SRC / "variable_consumers.h").write_text("\n".join(lines), encoding="ascii", newline="\n")


def hex_list(raw):
    return ", ".join(f"0x{b:02X}" for b in raw)


if __name__ == "__main__":
    try:
        emit_header()
    except Fail as exc:
        sys.exit(str(exc))

