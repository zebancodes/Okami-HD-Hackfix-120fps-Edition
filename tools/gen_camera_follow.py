#!/usr/bin/env python3
"""Generate the player camera's follow fix (src/camera_follow.h).

The live player camera, Camera_UpdatePlayerSub00 (47A3A0), and its pitch
step 482B40 ease toward their targets with blends built from the per-mode
table at 7A82C0 as g - 1. mode_constants.h rewrites the table's fast slot
to g^ts, which keeps growth factors right but makes every such blend
g^ts - 1 per tick, where the stock blend per unit of time is 1 - (2 - g)^ts.
At ts = 0.2 that is 7% slow for g = 1.1 and 19% for g = 1.3.

The follow rate 4818E0 is worse. It eases the camera's +3AC toward
(horizSpeed - ts*3.9)(g1 - 1) + (g2 - 1), and 47A746 lerps the target by
+3AC each tick. horizSpeed (pl00+E48) is already a per-frame displacement,
so the speed term carries ts twice, and the dash blend at ts = 0.2 comes out
at 0.18 a stock tick against the stock 0.45.

The fix:
  * the table reads that build a blend are retargeted (displacement only)
    at a private mirror of their pairs, whose fast slot holds the
    blend-correct 2 - (2 - g)^ts while the fix is on and the real table's
    value otherwise;
  * 4818E0 is taken over after its GetPlayer call: +3AC is kept in stock
    units, its target computed from horizSpeed / ts with the stock g1, g2,
    and eased by the mirror's 1 - (2 - g1)^ts;
  * the consumer 47A746 loads 1 - (1 - F)^ts instead of F.
Off, or at ts outside (0, 1), each stub runs the original instruction.

    .venv/Scripts/python tools/gen_camera_follow.py
"""
import struct
import sys
from pathlib import Path

import capstone

import gen_world_anims as gwa
from gen_day_clock import BASE, Fail, decode, load, need, rip_target

SRC = Path(__file__).resolve().parents[1] / "src"
FRAME_SHA1 = "703d292ab2cb50cc9e237e44722dec51d956b79c"
TIME_SCALE = 0xB6AC38
MODE = 0xB6AC45
GET_PLAYER = 0x2DBAC0
SPEED_39 = 0x68319C   # the 3.9 4818F6 multiplies the time scale by
EPILOGUE = 0x481961   # 4818E0's `add rsp, 0x20; pop rbx; ret`

# pool layout
ACTIVE, ZERO, ONE, MINUS_ONE = 0x00, 0x04, 0x08, 0x0C
PAIRS = 0x10          # {fast, stock} for each entry, in this order
ENTRIES = (0x7A82C0, 0x7A82C8, 0x7A82D0, 0x7A82D8, 0x7A8330)
CODE, POOL_SIZE = 0x40, 0x1000
# the first four mirror 7A82C0..7A82DF contiguously: 482B40 reads them
# through a base register at +0x10/+0x18
need(all(ENTRIES[i] == 0x7A82C0 + 8 * i for i in range(4)), "mirror layout")

# Table reads retargeted: rva, original bytes, displacement offset, how the
# address is formed, and the entry. "image": [base + idx*4 + disp32] with the
# base register an image-base lea; "rip": lea r, [rip + disp32].
READS = (
    (0x47A63E, "f3 44 0f 10 9c 88 c0 82 7a 00", 6, "image", 0x7A82C0,
     "follow distance +1FC eases toward 4751E0's distance by g - 1"),
    (0x47A790, "f3 0f 10 94 88 d8 82 7a 00", 5, "image", 0x7A82D8,
     "target height eases toward the lead point's by g - 1"),
    (0x47AA45, "f3 0f 10 b4 88 30 83 7a 00", 5, "image", 0x7A8330,
     "yaw behind a running player: 2DA570's k"),
    (0x47AAAB, "f3 0f 10 b4 88 30 83 7a 00", 5, "image", 0x7A8330,
     "the chained second yaw approach: 2DA570's k"),
    (0x47AB00, "f3 0f 10 b4 88 30 83 7a 00", 5, "image", 0x7A8330,
     "the third yaw approach: 2DA570's k"),
    (0x47AC94, "f3 0f 10 b4 88 d8 82 7a 00", 5, "image", 0x7A82D8,
     "yaw toward the recentre request +39C: 2DA570's k"),
    (0x482BC1, "48 8d 35 f8 56 32 00", 3, "rip", 0x7A82C0,
     "482B40's table base: six pitch approaches read k at +0x10/+0x18"),
)
# 482B40's reads through rsi, each followed by the subtraction of 1.0 and a
# call to the clamped approach 2DA570 with the result as k
RSI_READS = (0x482C67, 0x482FE6, 0x483061, 0x4830D4, 0x48312C, 0x48317B)

# Detours: rva, original bytes, the continuation
FOLLOW = (0x4818EE, "f3 0f 10 05 42 93 6e 00", 0x4818F6)
CONSUMER = (0x47A746, "f3 0f 10 9f ac 03 00 00", 0x47A74E)

# The turn-rate stub's wrapper around the shared power helper: xmm3.low =
# xmm3.low ** float_bits(eax), every other register and lane kept.
WRAPPER = bytes([0x50, 0x48, 0x83, 0xEC, 0x10, 0xF3, 0x0F, 0x7F, 0x04, 0x24,
                 0xF3, 0x0F, 0x10, 0xC3, 0xE8, 0x0F, 0x00, 0x00, 0x00,
                 0xF3, 0x0F, 0x10, 0xD8, 0xF3, 0x0F, 0x6F, 0x04, 0x24,
                 0x48, 0x83, 0xC4, 0x10, 0x58, 0xC3])


class Pool:
    """Pool image under construction; offsets are pool offsets throughout."""

    def __init__(self):
        self.code_off = CODE
        self.code = bytearray()
        self.fixups = []  # (field, next, target rva in main)

    def here(self):
        return self.code_off + len(self.code)

    def emit(self, b):
        self.code += b

    def pool_rel32(self, prefix, pool_off, trailing=b""):
        self.code += prefix
        nxt = self.here() + 4 + len(trailing)
        self.code += struct.pack("<i", pool_off - nxt) + trailing

    def game_rel32(self, prefix, target, trailing=b""):
        self.code += prefix
        field = self.here()
        self.code += b"\0\0\0\0" + trailing
        self.fixups.append((field, self.here(), target))

    def jcc(self, cc):
        self.emit(bytes([0x0F, 0x80 | cc]) + b"\0\0\0\0")
        return self.here()

    def land(self, *ends):
        for end in ends:
            struct.pack_into("<i", self.code, end - 4 - CODE, self.here() - end)

    def align(self):
        while self.here() % 16:
            self.emit(b"\xCC")


def prove(md, img, text, funcs):
    insns = {i.address - BASE: i for lo, hi in ((0x47A3A0, 0x47BAE0), (0x4818E0, 0x4819A3),
                                               (0x482B40, 0x4831AF))
             for i in decode(md, img, lo, hi)}
    targets = set()
    for lo, hi in ((0x47A3A0, 0x47BAE0), (0x4818E0, 0x4819A3), (0x482B40, 0x4831AF)):
        for i in decode(md, img, lo, hi):
            if (i.group(capstone.CS_GRP_JUMP) or i.mnemonic == "call") and \
                    i.op_str.startswith("0x"):
                targets.add(int(i.op_str, 16) - BASE)

    def site(rva, hex_bytes):
        raw = bytes.fromhex(hex_bytes)
        need(img[rva:rva + len(raw)] == raw, f"unexpected bytes at main+{rva:X}")
        need(rva in insns and insns[rva].size == len(raw),
             f"instruction boundary changed at main+{rva:X}")
        for inner in range(rva + 1, rva + len(raw)):
            need(inner not in targets, f"a branch enters main+{rva:X} at main+{inner:X}")
        return insns[rva], raw

    for rva, hex_bytes, disp_off, form, entry, _ in READS:
        ins, raw = site(rva, hex_bytes)
        if form == "image":
            disp = struct.unpack_from("<i", raw, disp_off)[0]
            need(disp == entry, f"main+{rva:X} does not read {entry:X}")
            # the base register is an image-base lea and the index is mode - 1
            prev = [i for a, i in insns.items() if rva - 0x40 <= a < rva]
            lea = [i for i in prev if i.mnemonic == "lea" and "rip" in i.op_str]
            need(lea and rip_target(lea[-1], lea[-1].operands[1]) == 0,
                 f"main+{rva:X}: no image-base lea before the read")
            movzx = [i for i in prev if i.mnemonic == "movzx" and "rip" in i.op_str]
            need(movzx and rip_target(movzx[-1], movzx[-1].operands[1]) == MODE,
                 f"main+{rva:X}: the index is not the mode byte")
            # the value read is used as g - 1: the next instruction on its
            # register (after any call that does not take it) subtracts 1.0
            dst = ins.reg_name(ins.operands[0].reg)
            after = sorted(a for a in insns if a > rva)
            used = next(insns[a] for a in after if dst in insns[a].op_str)
            need(used.mnemonic == "subss" and used.op_str.startswith(dst),
                 f"main+{rva:X}: {dst} is not reduced by 1.0 next")
        else:
            need(rip_target(ins, ins.operands[1]) == entry,
                 f"main+{rva:X} does not load {entry:X}")
    # rsi in 482B40: saved, loaded with the table, used only by the six
    # reads, restored; each read's value is reduced by 1.0 into the k of 2DA570
    for a, i in sorted(insns.items()):
        if 0x482B40 <= a < 0x4831AF and "rsi" in i.op_str:
            need(a in (0x482BAD, 0x482BC1, 0x48308F) or a in RSI_READS,
                 f"main+{a:X} also uses rsi")
    for a in RSI_READS:
        i = insns[a]
        need(i.mnemonic == "movss" and i.op_str.startswith("xmm2, dword ptr [rsi + r"),
             f"main+{a:X} is not a table read")
        need(i.operands[1].mem.disp in (0x10, 0x18), f"main+{a:X} reads outside the mirror")
        nxt = next(insns[b] for b in sorted(insns) if b > a and "xmm2" in insns[b].op_str)
        need(nxt.mnemonic == "subss" and nxt.op_str.startswith("xmm2,"),
             f"main+{a:X}: k is not g - 1")
        if nxt.operands[1].type == capstone.x86_const.X86_OP_REG:
            # xmm10, loaded once with the image's 1.0
            need(nxt.op_str == "xmm2, xmm10" and
                 rip_target(insns[0x482BF4], insns[0x482BF4].operands[1]) == 0x671C08 and
                 img[0x671C08:0x671C0C] == struct.pack("<f", 1.0), f"main+{a:X}: not 1.0")
        else:
            need(rip_target(nxt, nxt.operands[1]) == 0x671C08, f"main+{a:X}: not 1.0")
        call = next(insns[b] for b in sorted(insns) if b > a and insns[b].mnemonic == "call")
        need(call.op_str == hex(BASE + 0x2DA570), f"main+{a:X}: k does not reach 2DA570")

    # 4818E0 at 4818EE: rbx is the camera, rax the player, the frame is
    # `push rbx; sub rsp, 0x20`, and 481961 its epilogue
    rva, hex_bytes, resume = FOLLOW
    ins, _ = site(rva, hex_bytes)
    need(rip_target(ins, ins.operands[1]) == TIME_SCALE, "4818EE does not load the time scale")
    need(img[0x4818E0:0x4818EE] == bytes.fromhex("40 53 48 83 ec 20 48 8b d9 e8 d2 a1 e5 ff"),
         "4818E0's prologue changed")
    need(img[GET_PLAYER:GET_PLAYER + 8] == bytes.fromhex("48 8b 05 09 f8 88 00 c3"),
         "GetPlayer changed")
    need(img[EPILOGUE:EPILOGUE + 6] == bytes.fromhex("48 83 c4 20 5b c3"), "4818E0's epilogue")
    need(struct.unpack_from("<f", img, SPEED_39)[0] == struct.unpack("<f", struct.pack(
        "<f", 3.9))[0], "the 3.9 constant moved")
    need(insns[0x4818F6].op_str == "xmm0, dword ptr [rip + 0x20189e]" and
         rip_target(insns[0x4818F6], insns[0x4818F6].operands[1]) == SPEED_39,
         "4818F6 does not multiply by 3.9")
    rest = bytes.fromhex(
        "f3 0f 10 a0 48 0e 00 00 0f b6 05 38 93 6e 00 ff c8 0f 2f e0 76 53"
        " f3 0f 10 93 ac 03 00 00 f3 0f 5c e0 48 63 d0 48 8d 05 96 69 32 00"
        " f3 0f 10 1c 90 f3 0f 5c 1d d1 02 1f 00 f3 0f 10 44 90 08 f3 0f 5c 05 c3 02 1f 00"
        " f3 0f 59 e3 f3 0f 58 e0 f3 0f 5c e2 f3 0f 59 e3 f3 0f 58 e2 f3 0f 11 a3 ac 03 00 00")
    need(img[0x4818FE:0x4818FE + len(rest)] == rest, "4818E0's body changed")
    # 47A746: xmm3 = +3AC is the lerp weight of x (47A76A) and z (47A788);
    # rax and the flags are dead (47A757 movzx eax, 47A75E dec eax)
    rva, hex_bytes, resume = CONSUMER
    site(rva, hex_bytes)
    tail = bytes.fromhex("f3 0f 5c c8 f3 0f 10 55 d8 0f b6 05 e7 04 6f 00 ff c8 48 63 c8"
                         " 48 8d 05 96 58 b8 ff f3 0f 59 cb f3 0f 58 c1 f3 0f 10 4c 24 48"
                         " f3 0f 5c d1 f3 0f 11 44 24 40 f3 0f 10 44 24 44 f3 0f 59 d3")
    need(img[resume:resume + len(tail)] == tail, "47A746's consumers changed")


def emit_follow(pool):
    """4818EE onward, rbx = camera, rax = player."""
    stub = pool.here()
    _, raw, resume = FOLLOW
    pool.pool_rel32(b"\x80\x3D", ACTIVE, b"\x00")          # cmp byte [active], 0
    plain = [pool.jcc(4)]                                   # je plain
    pool.game_rel32(b"\xF3\x0F\x10\x2D", TIME_SCALE)        # movss xmm5, [ts]
    pool.pool_rel32(b"\x0F\x2F\x2D", ZERO)                  # comiss xmm5, [0]
    plain.append(pool.jcc(6))                               # jbe plain (also NaN)
    pool.pool_rel32(b"\x0F\x2F\x2D", ONE)                   # comiss xmm5, [1]
    plain.append(pool.jcc(3))                               # jae plain
    pool.emit(b"\xF3\x0F\x10\xA0\x48\x0E\x00\x00")         # movss xmm4, [rax+E48]: v
    pool.emit(b"\x0F\x28\xC5")                             # movaps xmm0, xmm5
    pool.game_rel32(b"\xF3\x0F\x59\x05", SPEED_39)          # mulss xmm0, [3.9]: ts*3.9
    pool.pool_rel32(b"\xF3\x0F\x10\x1D", PAIRS + 4)         # movss xmm3, [stock g1]
    pool.pool_rel32(b"\xF3\x0F\x5C\x1D", ONE)               # subss xmm3, [1]: k1
    pool.emit(b"\x0F\x28\xD3")                             # movaps xmm2, xmm3: T = k1
    pool.emit(b"\x0F\x2F\xE0")                             # comiss xmm4, xmm0
    ease = pool.jcc(6)                                      # jbe ease
    pool.emit(b"\xF3\x0F\x5C\xE0")                         # subss xmm4, xmm0
    pool.emit(b"\xF3\x0F\x5E\xE5")                         # divss xmm4, xmm5: stock units
    pool.emit(b"\xF3\x0F\x59\xE3")                         # mulss xmm4, xmm3
    pool.pool_rel32(b"\xF3\x0F\x10\x15", PAIRS + 12)        # movss xmm2, [stock g2]
    pool.pool_rel32(b"\xF3\x0F\x5C\x15", ONE)               # subss xmm2, [1]: k2
    pool.emit(b"\xF3\x0F\x58\xD4")                         # addss xmm2, xmm4: T
    pool.land(ease)
    pool.emit(b"\xF3\x0F\x10\x8B\xAC\x03\x00\x00")         # movss xmm1, [rbx+3AC]: F
    pool.emit(b"\xF3\x0F\x5C\xD1")                         # subss xmm2, xmm1
    pool.pool_rel32(b"\xF3\x0F\x10\x05", PAIRS)             # movss xmm0, [g1'] = 2-(2-g1)^ts
    pool.pool_rel32(b"\xF3\x0F\x5C\x05", ONE)               # subss xmm0, [1]
    pool.emit(b"\xF3\x0F\x59\xD0")                         # mulss xmm2, xmm0
    pool.emit(b"\xF3\x0F\x58\xD1")                         # addss xmm2, xmm1
    pool.emit(b"\xF3\x0F\x11\x93\xAC\x03\x00\x00")         # movss [rbx+3AC], xmm2
    pool.game_rel32(b"\xE9", EPILOGUE)                      # jmp epilogue
    pool.land(*plain)
    pool.game_rel32(bytes.fromhex(raw)[:4], TIME_SCALE)     # movss xmm0, [ts] (displaced)
    pool.game_rel32(b"\xE9", resume)
    return stub


def emit_consumer(pool, wrapper):
    """47A746: xmm3 = +3AC, or 1 - (1 - +3AC)^ts while on and 0 < ts < 1."""
    stub = pool.here()
    _, raw, resume = CONSUMER
    pool.emit(bytes.fromhex(raw))                           # movss xmm3, [rdi+3AC]
    pool.pool_rel32(b"\x80\x3D", ACTIVE, b"\x00")          # cmp byte [active], 0
    back = pool.jcc(4)                                      # je back
    pool.emit(b"\x50")                                     # push rax
    pool.game_rel32(b"\x8B\x05", TIME_SCALE)                # mov eax, [ts]
    pool.emit(b"\x3D\x00\x00\x80\x3F")                     # cmp eax, bits(1.0)
    skip = [pool.jcc(3)]                                    # jae: ts >= 1, negative, NaN
    pool.emit(b"\x85\xC0")                                 # test eax, eax
    skip.append(pool.jcc(4))                                # je: ts = +0
    pool.pool_rel32(b"\xF3\x0F\x10\x1D", ONE)               # movss xmm3, [1]
    pool.emit(b"\xF3\x0F\x5C\x9F\xAC\x03\x00\x00")         # subss xmm3, [rdi+3AC]: 1 - F
    pool.emit(b"\xE8" + struct.pack("<i", wrapper - (pool.here() + 5)))  # call pow
    pool.pool_rel32(b"\xF3\x0F\x5C\x1D", ONE)               # subss xmm3, [1]
    pool.pool_rel32(b"\xF3\x0F\x59\x1D", MINUS_ONE)         # mulss xmm3, [-1]: 1 - p
    pool.land(*skip)
    pool.emit(b"\x58")                                     # pop rax
    pool.land(back)
    pool.game_rel32(b"\xE9", resume)
    return stub


def emit_header():
    sha, _pe, img, text, funcs = load()
    need(sha == FRAME_SHA1, f"unsupported main.dll SHA-1 {sha}")
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    prove(md, img, text, funcs)
    for e in ENTRIES:
        g = struct.unpack_from("<f", img, e + 4)[0]
        need(1.0 < g < 2.0, f"{e:X}: stock g {g} is not a growth factor")

    pool = Pool()
    gwa.ZERO_OFFSET, gwa.ONE_OFFSET = ZERO, ONE
    wrapper = pool.here()
    pool.emit(WRAPPER)
    core = gwa.emit_pow_helper(pool)
    need(core == wrapper + len(WRAPPER), "the wrapper's call must reach the core")
    pool.align()
    follow = emit_follow(pool)
    pool.align()
    consumer = emit_consumer(pool, wrapper)
    pool.align()
    need(pool.here() <= POOL_SIZE, "code exceeds the pool")
    for field, nxt, target in pool.fixups:
        need(CODE <= field < nxt <= pool.here() and 0 <= target < len(img), "bad fixup")

    def hexes(raw):
        return ", ".join(f"0x{b:02X}" for b in raw)

    lines = [
        "// Generated by tools/gen_camera_follow.py -- do not edit by hand.",
        "// The player camera's eased blends at their stock rate per unit of time:",
        "// mode-table blend reads retargeted at a mirror of their pairs whose fast",
        "// slot holds 2 - (2 - g)^ts, the follow rate 4818E0 kept in stock units",
        "// and its consumer 47A746 converted to 1 - (1 - F)^ts.",
        "#pragma once",
        "#include <cstdint>",
        "",
        f'#define CAMERA_FOLLOW_MAIN_SHA1 "{sha}"',
        f"static constexpr uint32_t kCameraFollowActive = 0x{ACTIVE:X};",
        f"static constexpr uint32_t kCameraFollowZero = 0x{ZERO:X};",
        f"static constexpr uint32_t kCameraFollowOne = 0x{ONE:X};",
        f"static constexpr uint32_t kCameraFollowMinusOne = 0x{MINUS_ONE:X};",
        f"static constexpr uint32_t kCameraFollowPairs = 0x{PAIRS:X};",
        f"static constexpr uint32_t kCameraFollowCodeOffset = 0x{CODE:X};",
        f"static constexpr uint32_t kCameraFollowPoolSize = 0x{POOL_SIZE:X};",
        "",
        "// the table entries mirrored, {fast, stock} each from kCameraFollowPairs",
        "static constexpr uint32_t kCameraFollowEntries[] = {",
        *(f"    0x{e:X},  // stock g = {struct.unpack_from('<f', img, e + 4)[0]:.8g}"
          for e in ENTRIES),
        "};",
        "",
        "// a read retargeted by its displacement: image-base relative (`[base +",
        "// idx*4 + d]`) or rip-relative (`lea r, [rip + d]`)",
        "struct CameraFollowRead {",
        "    uint32_t rva;",
        "    uint8_t len, dispOff, ripRel, entry;",
        "    uint8_t orig[10];",
        "};",
        "static constexpr CameraFollowRead kCameraFollowReads[] = {",
    ]
    for rva, hex_bytes, disp_off, form, entry, why in READS:
        raw = bytes.fromhex(hex_bytes)
        lines.append(f"    {{0x{rva:X}, {len(raw)}, {disp_off}, {int(form == 'rip')}, "
                     f"{ENTRIES.index(entry)}, {{{hexes(raw)}}}}},  // {why}")
    lines += [
        "};",
        "",
        "// an instruction replaced by a jump to its stub",
        "struct CameraFollowDetour {",
        "    uint32_t rva;",
        "    uint16_t stub;",
        "    uint8_t len;",
        "    uint8_t orig[8];",
        "};",
        "static constexpr CameraFollowDetour kCameraFollowDetours[] = {",
        f"    {{0x{FOLLOW[0]:X}, 0x{follow:X}, 8, {{{hexes(bytes.fromhex(FOLLOW[1]))}}}}},"
        "  // 4818E0 after GetPlayer: +3AC in stock units",
        f"    {{0x{CONSUMER[0]:X}, 0x{consumer:X}, 8, {{{hexes(bytes.fromhex(CONSUMER[1]))}}}}},"
        "  // the target's lerp weight, converted",
        "};",
        "",
        "struct CameraFollowFixup {",
        "    uint16_t field, next;",
        "    uint32_t target;",
        "};",
        "static constexpr CameraFollowFixup kCameraFollowFixups[] = {",
        *(f"    {{0x{f:X}, 0x{n:X}, 0x{t:X}}}," for f, n, t in pool.fixups),
        "};",
        "",
        "static constexpr uint8_t kCameraFollowCode[] = {",
        *(f"    {hexes(pool.code[i:i + 16])}," for i in range(0, len(pool.code), 16)),
        "};",
        "",
    ]
    (SRC / "camera_follow.h").write_text("\n".join(lines), encoding="ascii", newline="\n")
    print(f"{len(READS)} table reads, 2 detours (stubs at +{follow:X}, +{consumer:X}), "
          f"{len(pool.fixups)} image fixups, {pool.here() - CODE} bytes of code")


if __name__ == "__main__":
    try:
        emit_header()
    except Fail as exc:
        sys.exit(str(exc))
