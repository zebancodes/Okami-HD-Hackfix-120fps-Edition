#!/usr/bin/env python3
"""Prove the pop-in sites offline (src/pop_in_runtime.h).

The spawners that follow the draw distance: the TRE scenery spawner's two
radii (210F45..210F60), the items' spawn and despawn radii (49D677, 49D9F7),
the map pieces' streaming radii (376486, 376493) and the villagers' stand-in
radius (3131F0), plus the room guard that caps the scenery radius.

1. Sites: each holds the bytes the source expects; no branch, switch table or
   code address in data lands inside one past its first byte
   (tools/gen_tracer.global_pass); the constants the shipped code reads are
   200, 100, 20, 4.0e6, 4.41e6 and -1, and nothing else in .text reads the
   pieces' two (6AD264, 6AD268). xmm0 is dead from 210F60 on (every path
   writes it before reading it, or reaches a call whose arguments are
   integers, or returns from a void function), and the stand-in's flags are
   dead (a call follows).
2. What the guard reads: the three object vectors (ObjList_HasRoom 359D60),
   the area id (376400), the part and joint heaps' capacity and free counts
   (PartHeap_Create 3DF0C0, JointHeap_Create 211CE0), g_ObjSpawner and its
   four TRE tables (210000), playerPos3 (493980, called with g_GameMain),
   g_ItemObjMgr (49DC70) and the record fields the spawners read.
3. Calls the DLL's OkamiPopInSelfTest (main.dll mapped, not run; the real
   install): each site jumps to its stub (or, for the pieces, loads from the
   cave), each stub decodes to what the source's comment says, and the cave's
   slots start stock.
4. Unicorn, each site patched against the original:
   TRE for r = 0..255, ZF set and clear, the factor 1..6, floors and caps
   (0, inside, past, none): xmm6/xmm7 = max(shipped, min(max(200 r k + 100
   (+200), floor), cap)), or -1 both when 210F26's test set ZF clear; every
   other register (xmm0 aside) and the flags as shipped; with the stock slots
   bit for bit the game. Items: max(20 r, floor), flags kept. Pieces: the
   slot's value. Stand-ins: max(v k, floor) for v > 0, else v.
5. Census: in every field area (rf*.dat, all languages), every RHT row with a
   budget holds the area's SCR records in its type-0 count (the map pieces
   never overflow their list, however far they stream), and no area streams
   more pieces (SCR record flag bit 1) than the guard keeps parts for
   (kPopScrStreamMax). Needs the game's
   data decryptor: decrypt_dat.py and re/inspect_formats.py in
   OKAMI_RE_TOOLS (default ~/tools).
6. The guard: OkamiPopInGuardTest on random cases against the Python port
   below (the mode's radii and floors, R_fit and its keep cap, the items'
   and pieces' switches, the object heap's bytes, the reserves taken from
   the stock capacities when the room enlarged the area).
6b. The watcher's snapshot reads only while an area runs: GameMain_Task
   (492B40) zeroes its state (kPopGameStateRva) at 492B75, switches on it
   (six states, 4 = GameFrame_Run 4934D0), reloads it at 492C21 and loops
   while bit 31 of kPopSysFlagsRva is set (492C14..492C1F); Mem_DestroyHeaps
   (1BE200) destroys g_AreaHeap. OkamiPopInSnapshotTest runs popSnapshot on
   a made-up image with what it must not read unreadable: running, it counts
   the table's records, the item and the object's parts from +D75 even
   with an unreadable part list. A mismatched or unpublished object stays
   pending. A record ending before its range byte is skipped. Quitting (bit 31
   clear), at a teardown (5), loading (2), with g_AreaHeap destroyed, a
   table outside g_AreaHeap or running past its end, it reads none of it
   (no fault) and reports no lists; an item record outside is skipped; the
   heap's memory freed with its fields still set faults while running (the
   shutdown fault of build 79f22441) and is not read once quitting.
7. The room (PopInRoom, the hook at 494C7F): the site's bytes and no way into
   it; Area_CreateObjLists reads the row only through rdi after 494C88, at
   the ten fields the source names, and scales joints and parts by 1.5 in
   0x201 and 0xF0A; the factory's sizes (the registry, 0x637 entries, and the
   0xA/0xC/0xF families, from g_ObjHeap), the typeId at +E6C, getNeedSize's
   node sizes, the TRE (ObjSpawner_AreaSetup, g_pAreaDat, 4 tables) and ITS
   (ItemObjMgr_AreaSetup, g_pAreaBin, 0x80 slots) readers, and the teardowns
   freeing the lists and heaps before a setup. The stub decodes as the
   source says, its function pointer is the DLL's popRoomRow, and under
   Unicorn, with a stand-in callee that clobbers every volatile register and
   the flags, it leaves every register but rdi (and the flags) as the game
   does, rdi the callee's answer, the callee called with the game's row and
   a 16-aligned stack. Then OkamiPopInRoomTest sizes every RHT row of every
   area (the TRE and ITS records read from the area files) against the
   Python port: the same counts and rows, only typed / object heap / joints
   / parts grown, never past the default heap's size less 24 MB (64 MB as
   shipped, 128 with the kernel pool; or the stock bytes), nor past the
   largest free block less 24 MB, every area in full at either size (as
   measured, the heap all but empty at setup); the item heap (on g_AreaHeap)
   at most doubled, by 16 MB at most, while g_AreaHeap's largest free block
   holds the three heaps with 64 MB to spare; and the byte model is an upper
   bound of the measured Kamiki setup (6,228,592 bytes taken, 11 blocks).

    .venv/Scripts/python tools/verify_pop_in.py [--seed N]
    --break flags    the TRE reference ignores 210F26's flag; must FAIL
    --break order    the TRE reference caps before it floors; must FAIL
    --break rfit     the guard's port reserves capacity / 5; must FAIL
    --break census   the census wants two spare type-0 slots; must FAIL
    --break heap     the guard's port ignores the object heap; must FAIL
    --break room     the room's port leaves out the item slots; must FAIL
    --break limit    the room's port ignores the largest free block; must FAIL
    --break items    the room's port grows the item heap past g_AreaHeap's bound; must FAIL
    --break pool     the room's port takes the default heap as 64 MB whatever its size; must FAIL
    --break gate     the snapshot's reference reads the lists while the game quits; must FAIL
"""
import argparse
import ctypes
import glob
import math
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
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UC_PROT_ALL, UC_HOOK_CODE, UC_HOOK_MEM_WRITE
from unicorn import x86_const as U

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from gamedir import GAME  # noqa: E402

ROOT = os.path.dirname(HERE)
SRC = os.path.join(ROOT, "src", "pop_in_runtime.h")
PAGE = 0x1000
OBJ = 0x10000000
STACK = 0x7FF000000000
FLAGS = (0x1, 0x4, 0x10, 0x40, 0x80, 0x800)
GPRS = ("RAX", "RBX", "RCX", "RDX", "RSI", "RDI", "RBP", "R8", "R9", "R10", "R11", "R12",
        "R13", "R14", "R15")
INF = struct.unpack("<f", struct.pack("<f", 1.0e30))[0]
# calls reached from 210F60/2108BA before xmm0 is written, read by hand: integer arguments only
XMM0_CALLS = {0x189170: "ResCache_IsReady(table, id)", 0x2DF290: "AreaGroup_IsSetOrNone(group)"}
_SRC_TEXT = open(os.path.join(os.path.dirname(HERE), "src", "pop_in_runtime.h"),
                 encoding="utf-8").read()
SCR_STREAM_MAX = int(re.search(r"kPopScrStreamMax = (\d+);", _SRC_TEXT).group(1))
# an item object's g_ObjHeap bytes (cItemObj and its block)
ITEM_COST = sum(int(x, 16) for x in re.search(r"kPopItemCost = 0x([0-9A-F]+) \+ 0x([0-9A-F]+);",
                                              _SRC_TEXT).groups())
# object costs for the guard's cases: none, and blocks of a few factory sizes
COSTS = (0, 0x4B0, 0x10B0, 0x10E0, 0x1240, 0x1A40, 0x3000)
FAKE = 0x20000000  # the room's stand-in callee (emulation)


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def maxss(a, b):
    return a if a > b else b


def minss(a, b):
    return a if a < b else b


def source():
    src = open(SRC, encoding="utf-8").read()

    def arr(name):
        body = re.search(name + r"\[[^\]]*\](?:\[[^\]]*\])? = \{(.*?)\n\};", src, re.S).group(1)
        rows = re.findall(r"\{([^{}]+)\}", body) or [body]
        return [bytes(int(x, 16) for x in re.findall(r"0x([0-9A-F]{2})\b", r)) for r in rows]

    def const(name):
        return int(re.search(name + r" = 0x([0-9A-F]+)", src).group(1), 16)

    def pair(name):
        m = re.search(name + r"\[2\] = \{0x([0-9A-F]+), 0x([0-9A-F]+)\}", src)
        return int(m.group(1), 16), int(m.group(2), 16)

    enum = re.search(r"enum \{\n(    kPopTreK,.*?)    kPopSlots", src, re.S).group(1)
    slots = re.findall(r"^    (kPop\w+),", enum, re.M)
    slot_map = {n[4:]: i for i, n in enumerate(slots)}
    ans_base = int(re.search(r"kPopAnsK = 0x([0-9A-F]+) / sizeof\(float\);", src).group(1), 16) // 4
    for k, off in (("AnsK", 0), ("AnsSpawnFloor", 1), ("AnsSpawnCap", 2), ("AnsKeepFloor", 3), ("AnsKeepCap", 4)):
        slot_map[k] = ans_base + off
    return {
        "tre": (const("kPopTreSite"), const("kPopTreResume"), b"".join(arr("kPopTreOrig"))),
        "its": list(zip(pair("kPopItsSites"), arr("kPopItsOrig"))),
        "scr": list(zip(pair("kPopScrSites"), arr("kPopScrOrig"))),
        "stand": (const("kPopStandInSite"), const("kPopStandInResume"),
                  b"".join(arr("kPopStandInOrig"))),
        "ans": (const("kPopAnsSite"), const("kPopAnsResume"), b"".join(arr("kPopAnsOrig"))),
        "rva": {n: const(n) for n in ("kPopSpawnerRva", "kPopWorldVecRva", "kPopType0VecRva",
                                      "kPopTypedVecRva", "kPopPlayerRva", "kPopPlayer1Rva",
                                      "kPopAnimalCountRva", "kPopAreaSaveMgrRva", "kPopSaveClockRva",
                                      "kPopAreaIdRva", "kPopPartCapRva", "kPopPartFreeRva",
                                      "kPopJointCapRva", "kPopJointFreeRva", "kPopItemMgrRva",
                                      "kPopAreaDatRva", "kPopAreaBinRva", "kPopTypeRegRva",
                                      "kPopObjHeapRva", "kPopAreaHeapRva", "kPopGameStateRva",
                                      "kPopSysFlagsRva")},
        "slot": slot_map,
        # the guard's object heap costs are built before the room's switch, so PopInRoom=0 has them
        "costs_always": re.search(r"static void installPopIn\(\) \{(?:(?!\n\}).)*?popBuildCosts\("
                                  r"(?:(?!\n\}).)*?if \(g_cfg\.popInRoom\)", src, re.S) is not None,
        "room": (const("kPopRoomSite"), const("kPopRoomResume"), b"".join(arr("kPopRoomOrig"))),
        "roomc": dict(
            stock_pool=int(re.search(r"kPopStockPool = (\d+)ull << (\d+);", src).group(1)) <<
            int(re.search(r"kPopStockPool = (\d+)ull << (\d+);", src).group(2)),
            pool=int(re.search(r"kPoolSize = 0x([0-9A-F]+);", src).group(1), 16),
            reserve=int(re.search(r"kPopRoomDynReserve = (\d+)ull << (\d+);", src).group(1)) <<
            int(re.search(r"kPopRoomDynReserve = (\d+)ull << (\d+);", src).group(2)),
            per_tre=int(re.search(r"kPopRoomPartsPerTre = (\d+)", src).group(1)),
            per_item=int(re.search(r"kPopRoomPartsPerItem = (\d+)", src).group(1)),
            per_ans_parts=int(re.search(r"kPopRoomPartsPerAns = (\d+)", src).group(1)),
            per_ans_joints=int(re.search(r"kPopRoomJointsPerAns = (\d+)", src).group(1)),
            item_cost=sum(int(x, 16) for x in re.search(
                r"kPopItemCost = 0x([0-9A-F]+) \+ 0x([0-9A-F]+);", src).groups()),
            ans_cost=sum(int(x, 16) for x in re.search(
                r"kPopAnsCost = 0x([0-9A-F]+) \+ 0x([0-9A-F]+);", src).groups()),
            max_nodes=int(re.search(r"kPopRoomMaxNodes = (\d+);", src).group(1)),
            item_max=int(re.search(r"kPopRoomItemMax = (\d+)ull << (\d+);", src).group(1)) <<
            int(re.search(r"kPopRoomItemMax = (\d+)ull << (\d+);", src).group(2)),
            enc_max=int(re.search(r"kPopRoomEncMax = (\d+)ull << (\d+);", src).group(1)) <<
            int(re.search(r"kPopRoomEncMax = (\d+)ull << (\d+);", src).group(2)),
            area_reserve=int(re.search(r"kPopRoomAreaReserve = (\d+)ull << (\d+);", src).group(1)) <<
            int(re.search(r"kPopRoomAreaReserve = (\d+)ull << (\d+);", src).group(2)),
            animal_cap=int(re.search(r"kPopAnimalCap = (\d+);", src).group(1)),
            animal_res_spawn=int(re.search(r"kPopAnimalReserveSpawn = (\d+)", src).group(1)),
            animal_res_keep=int(re.search(r"kPopAnimalReserveKeep = (\d+)", src).group(1)),
            reg_count=const("kPopTypeRegCount")),
    }


# ---- the guard, ported from computePopInGuard / popInParams ----

def pop_params(mode, fs, fe, off, mx):
    p = dict(treK=1.0, spawnFloor=0.0, keepFloor=0.0, itsFloor=0.0, scrR=2000.0, standInMul=1.0,
             standInFloor=0.0, ansK=1.0, ansSpawnFloor=0.0, ansKeepFloor=0.0, ext=False)
    if mode >= 2:
        k = float(mode)
        p.update(treK=k, itsFloor=f32(1000.0 * k + 100.0), scrR=f32(2000.0 * k), standInMul=k,
                 ansK=k, ansSpawnFloor=f32(1000.0 * k), ansKeepFloor=f32(1000.0 * k + 100.0),
                 ext=True)
    elif mode == 0:
        valid = not off and fe > fs and fe > 0.0 and fe <= 1.0e7
        if valid:
            reach = min(f32(fe + 150.0), float(mx))
            p.update(spawnFloor=reach, keepFloor=f32(reach + 100.0), itsFloor=f32(reach + 100.0),
                     scrR=max(2000.0, min(f32(fe + 1000.0), float(mx + 2000))),
                     standInFloor=reach, ansSpawnFloor=reach, ansKeepFloor=f32(reach + 100.0),
                     ext=True)
    return p


def pop_guard(c, broken):
    def reserve(cap, keep):
        r = max(64, cap // (5 if broken == "rfit" else 4))
        return r // 2 if keep else r

    def reserve_bytes(cap, keep):
        r = max(256 << 10, cap // 4)
        return r // 2 if keep else r

    p = c["par"]
    alive = sum(1 for _d, _r, s, _c in c["rec"] if s == 2)
    alive_bytes = sum(cost for _d, _r, s, cost in c["rec"] if s == 2)
    base = base_parts = base_bytes = 0
    cands = []
    for d, r, s, cost in c["rec"]:
        if s == 3:
            continue
        stock = 200.0 * r
        sp, sk = stock + 100.0, stock + 200.0
        e = f32(stock * p["treK"])
        es, ek = max(f32(e + 100.0), p["spawnFloor"]), max(f32(e + 200.0), p["keepFloor"])
        inflight = s in (1, 2)
        if (d <= sk) if inflight else (d <= sp):
            base += 1
            base_parts += 0 if s == 2 else c["partsPer"]
            base_bytes += cost
        elif (d <= ek) if inflight else (d <= es):
            cands.append((d, s == 2, cost))
    cands.sort(key=lambda x: (x[0], not x[1]))
    ans_recs = c.get("ans", ())
    ans_alive = sum(1 for _d, _r, s, _c in ans_recs if s == 2)
    ans_alive_bytes = sum(cost for _d, _r, s, cost in ans_recs if s == 2)
    ans_base = ans_base_parts = ans_base_bytes = 0
    ans_cands = []
    for d, r, s, cost in ans_recs:
        if s > 2:
            continue
        stock = f32(20.0 * r)
        sk = f32(stock + 100.0)
        e = f32(stock * p["ansK"])
        es, ek = max(e, p["ansSpawnFloor"]), max(f32(e + 100.0), p["ansKeepFloor"])
        inflight = s in (1, 2)
        if (d <= sk) if inflight else (d <= stock):
            ans_base += 1
            ans_base_parts += 0 if s == 2 else c["ansPartsPer"]
            ans_base_bytes += cost
        elif (d <= ek) if inflight else (d <= es):
            ans_cands.append((d, s == 2, cost))
    ans_cands.sort(key=lambda x: (x[0], not x[1]))
    scr_need = min(max(0, c["type0Cap"] - c["type0Used"]), SCR_STREAM_MAX) if c["field"] else 0
    res = c.get("res") or (0, 0, 0, 0)
    world_res, typed_res, part_res, joint_res = (
        r if r > 0 else cap for r, cap in zip(res, (c["worldCap"], c["typedCap"], c["partCap"],
                                                     c["jointCap"])))
    heap_cap, heap_used, heap_res = c.get("heap") or (0, 0, 0)
    heap_res = heap_res if heap_res > 0 else heap_cap
    if broken == "heap":
        heap_cap = 0  # the port forgets the object heap
    total_alive = alive + ans_alive
    total_alive_bytes = alive_bytes + ans_alive_bytes
    ans_other = max(0, c.get("animalCount", 0) - ans_alive)
    caps, ans_caps, items = [], [], []
    for keep in (False, True):
        ob = min(c["worldCap"] - reserve(world_res, keep) - (c["worldUsed"] - total_alive),
                 c["typedCap"] - reserve(typed_res, keep) - (c["typedUsed"] - total_alive)) - base - ans_base
        pb = c["partFree"] - reserve(part_res, keep) - scr_need - base_parts - ans_base_parts
        hb = heap_cap - reserve_bytes(heap_res, keep) - (heap_used - total_alive_bytes) - base_bytes - ans_base_bytes \
            if heap_cap > 0 else 1 << 40
        joints = c["jointFree"] >= reserve(joint_res, keep)
        it = False
        if p["itsFloor"] > 0.0 and joints and ob >= c["itemNeed"] and \
                pb >= c["itemNeed"] * c["partsPer"] and hb >= c["itemNeed"] * ITEM_COST:
            it = True
            ob -= c["itemNeed"]
            pb -= c["itemNeed"] * c["partsPer"]
            hb -= c["itemNeed"] * ITEM_COST
        ans_res = 0 if broken == "anscap" else (2 if keep else 4)
        ab = 32 - ans_res - ans_other - ans_base
        ans_cap = INF
        if not joints or ab < 0 or ob < 0 or pb < 0 or hb < 0:
            ans_cap = 0.0
        else:
            for d, a, cost in ans_cands:
                pneed = 0 if a else c["ansPartsPer"]
                if ab < 1 or ob < 1 or pb < pneed or hb < cost:
                    ans_cap = max(0.0, f32(d - 0.5))
                    break
                ab -= 1
                ob -= 1
                pb -= pneed
                hb -= cost
        cap = INF
        if not joints or ob < 0 or pb < 0 or hb < 0:
            cap = 0.0
        else:
            for d, a, cost in cands:
                pneed = 0 if a else c["partsPer"]
                if ob < 1 or pb < pneed or hb < cost:
                    cap = max(0.0, f32(d - 0.5))
                    break
                ob -= 1
                pb -= pneed
                hb -= cost
        caps.append(cap)
        ans_caps.append(ans_cap)
        items.append(it)
    spawn_cap, keep_cap = min(caps[0], caps[1]), caps[1]
    ans_spawn_cap, ans_keep_cap = min(ans_caps[0], ans_caps[1]), ans_caps[1]
    scr = False
    if p["ext"] and c["field"] and p["scrR"] > 2000.0:
        scr = c["partFree"] - reserve(part_res, c["scrWasOn"]) - scr_need >= 0
    return ("%.9g %.9g %.9g %.9g %.9g %.9g %.9g %d | %.9g %.9g %d %d %d %d %d %d %d | "
            "%.9g %.9g %.9g %.9g %.9g %d %d %d %d") % (
        p["treK"], p["spawnFloor"], p["keepFloor"], p["itsFloor"], p["scrR"], p["standInMul"],
        p["standInFloor"], p["ext"], spawn_cap, keep_cap, items[0], items[0] or items[1], scr,
        base, len(cands), alive, sum(1 for _d, a, _c in cands if a),
        p["ansK"], p["ansSpawnFloor"], p["ansKeepFloor"], ans_spawn_cap, ans_keep_cap,
        ans_base, len(ans_cands), ans_alive, sum(1 for _d, a, _c in ans_cands if a))


def guard_cases(rnd, n):
    cases = []
    for i in range(n):
        mode = rnd.choice((0, 0, 0, 0, 1, 2, 3, 4, 6))
        fog = rnd.choice(((500.0, 3000.0, 0), (0.0, 9000.0, 0), (2000.0, 1500.0, 0),
                          (500.0, 3000.0, 1), (0.0, 2.0e7, 0), (-10.0, -5.0, 0),
                          (rnd.uniform(0, 3000), rnd.uniform(0, 40000), 0)))
        fs, fe = f32(fog[0]), f32(fog[1])
        mx = rnd.choice((32767, 5000, 1000, rnd.randrange(1000, 32768)))
        roomy = rnd.random() < 0.7
        tc, tt = rnd.randrange(150, 500), rnd.randrange(150, 400)
        t0u = rnd.randrange(tc // 2, tc + 1) if roomy else rnd.randrange(0, tc + 1)
        other = rnd.randrange(0, tt // 3) if roomy else rnd.randrange(0, tt + 1)
        pc = rnd.choice((500, 600, 800))
        jc = rnd.choice((300, 600))
        recs = []
        for _ in range(rnd.choice((5, 40, 60, 80, 120) if roomy else (0, 5, 40, 200, 600))):
            d = f32(rnd.choice((rnd.uniform(0, 3000), rnd.uniform(0, 12000), 500.0, 1100.0)))
            r = rnd.choice((2, 3, 3, 4, 5, 5, 6, 10, 15, 50, 0, 160))
            recs.append((d, r, rnd.choice((0, 0, 0, 1, 2, 2, 3)), rnd.choice(COSTS)))
        ans_recs = []
        for _ in range(rnd.choice((0, 6, 16, 32, 46, 62))):
            d = f32(rnd.choice((rnd.uniform(0, 2500), rnd.uniform(0, 10000), 200.0, 900.0)))
            r = rnd.choice((3, 5, 10, 15, 25, 50, 75, 100))
            ans_recs.append((d, r, rnd.choice((0, 0, 1, 2)), rnd.choice((0x1268, 0x16C8))))
        alive = sum(1 for x in recs if x[2] == 2)
        ans_alive = sum(1 for x in ans_recs if x[2] == 2)
        animal_cnt = max(ans_alive, rnd.choice((ans_alive, rnd.randrange(0, 33), rnd.randrange(25, 33))))
        typed_used = other + alive + ans_alive if rnd.random() < 0.9 else other
        c = dict(par=pop_params(mode, fs, fe, fog[2], mx), mode=(mode, fs, fe, fog[2], mx),
                 worldCap=tc + tt, worldUsed=t0u + typed_used, typedCap=tt, typedUsed=typed_used,
                 type0Cap=tc, type0Used=t0u, partCap=pc,
                 partFree=rnd.randrange(pc // 2, pc + 1) if roomy else rnd.randrange(0, pc + 1),
                 jointCap=jc, jointFree=jc if roomy else rnd.randrange(0, jc + 1),
                 partsPer=rnd.choice((1, 2, 4) if roomy else (1, 2, 4, 8, 12)),
                 animalCount=animal_cnt, ansPartsPer=rnd.choice((2, 4, 6)), ans=ans_recs,
                 itemNeed=rnd.choice((0, 0, 2, 10, 40)),
                 field=rnd.random() < 0.5, scrWasOn=rnd.random() < 0.5, rec=recs)
        if rnd.random() < 0.3:  # the room enlarged the area: reserves from the stock capacities
            c["res"] = tuple(max(0, int(cap * rnd.uniform(0.2, 1.0))) for cap in (
                c["worldCap"], c["typedCap"], c["partCap"], c["jointCap"]))
        if rnd.random() < 0.6:  # g_ObjHeap counted
            alive_bytes = sum(x[3] for x in recs + ans_recs if x[2] == 2)
            other = rnd.choice((0, 64 << 10, rnd.randrange(0, 2 << 20)))
            c["heap"] = (rnd.randrange(1 << 20, 12 << 20), alive_bytes + other,
                         rnd.choice((0, 0, rnd.randrange(1 << 20, 4 << 20))))
            if rnd.random() < 0.5:
                # tight: the heap's room lands among the candidates
                base_bytes = sum(x[3] for x in recs if x[2] != 3 and x[0] <= 200.0 * x[1] + 200.0)
                need = other + base_bytes + c["itemNeed"] * ITEM_COST + rnd.randrange(0, 200 << 10)
                cap = max(need + (256 << 10), need * 4 // 3) + rnd.randrange(0, 64 << 10)
                c["heap"] = (cap, alive_bytes + other, 0)
        if rnd.random() < 0.4:
            # tight: the typed list's room lands among the candidates
            tre_sec = pop_guard(c, None).split(" | ")[1].split()
            base = int(tre_sec[5])
            ncands = int(tre_sec[6])
            want = base + c["typedUsed"] - alive - ans_alive + c["itemNeed"] + len(ans_recs) + rnd.randrange(0, ncands + 2)
            tc2 = next(t for t in range(1, 4000) if t - max(64, t // 4) >= want)
            c.update(typedCap=tc2, worldCap=tc2 + tc + rnd.choice((0, 50)), jointFree=jc,
                     partFree=pc)
        cases.append(c)
    return cases


def write_cases(path, cases):
    with open(path, "w") as f:
        for c in cases:
            m = c["mode"]
            f.write("params %d %.9g %.9g %d %d\n" % m)
            f.write("lists %d %d %d %d %d %d\n" % (c["worldCap"], c["worldUsed"], c["typedCap"],
                                                   c["typedUsed"], c["type0Cap"], c["type0Used"]))
            f.write("heaps %d %d %d %d %d\n" % (c["partCap"], c["partFree"], c["jointCap"],
                                                c["jointFree"], c["partsPer"]))
            f.write("misc %d %d %d\n" % (c["itemNeed"], c["field"], c["scrWasOn"]))
            f.write("animal %d %d\n" % (c["animalCount"], c["ansPartsPer"]))
            if c.get("res"):
                f.write("res %d %d %d %d\n" % c["res"])
            if c.get("heap"):
                f.write("heap %d %d %d\n" % c["heap"])
            for d, r, s, cost in c["rec"]:
                f.write("rec %.9g %d %d %d\n" % (d, r, s, cost))
            for d, r, s, cost in c["ans"]:
                f.write("ans %.9g %d %d %d\n" % (d, r, s, cost))
            f.write("end\n")


# ---- emulation ----

def emu(image_base, image, extra=()):
    mu = Uc(UC_ARCH_X86, UC_MODE_64)
    mu.mem_map(image_base, (len(image) + PAGE - 1) & ~(PAGE - 1), UC_PROT_ALL)
    mu.mem_write(image_base, bytes(image))
    for base, data in extra:
        mu.mem_map(base, (len(data) + PAGE - 1) & ~(PAGE - 1), UC_PROT_ALL)
        mu.mem_write(base, bytes(data))
    mu.mem_map(OBJ, 0x4000, UC_PROT_ALL)
    mu.mem_map(STACK - 0x10000, 0x10000, UC_PROT_ALL)
    return mu


def xmm(i):
    return getattr(U, "UC_X86_REG_XMM%d" % i)


def run(mu, start, stop, regs, xmms, eflags):
    for r, v in regs.items():
        mu.reg_write(getattr(U, "UC_X86_REG_" + r), v)
    for i, v in xmms.items():
        mu.reg_write(xmm(i), v)
    mu.reg_write(U.UC_X86_REG_RSP, STACK - 0x1000)
    mu.reg_write(U.UC_X86_REG_EFLAGS, eflags)
    mu.emu_start(start, stop, count=200)
    return ({r: mu.reg_read(getattr(U, "UC_X86_REG_" + r)) for r in GPRS + ("RSP",)},
            {i: mu.reg_read(xmm(i)) for i in range(16)},
            mu.reg_read(U.UC_X86_REG_EFLAGS))


def lo32(v):
    return struct.unpack("<f", struct.pack("<I", v & 0xFFFFFFFF))[0]


def fbits(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def data_reader(problems, what):
    tools = os.environ.get("OKAMI_RE_TOOLS", os.path.expanduser(os.path.join("~", "tools")))
    try:
        sys.path.insert(0, os.path.join(tools, "re"))
        import inspect_formats as fm
    except ImportError as e:
        problems.append("%s: no data reader in %s (%s); set OKAMI_RE_TOOLS" % (what, tools, e))
        return None
    dec = fm.Decryptor(GAME, tools)
    if not dec.ok:
        problems.append("%s: the decryptor does not run (%s)" % (what, dec.error))
        return None
    return dec, fm


def census(problems, broken):
    rd = data_reader(problems, "census")
    if not rd:
        return
    dec, fm = rd
    FileView, parse_container, Slice = fm.FileView, fm.parse_container, fm.Slice
    files = sorted(glob.glob(os.path.join(GAME, "data_pc", "st*", "rf*.dat")))
    spare = 2 if broken == "census" else 0
    closest = None
    rows_checked = unused = most_streamed = 0
    for f in files:
        v = FileView(f, dec, True)
        c = parse_container(v)
        name = os.path.basename(f)
        if not c:
            problems.append("census: %s does not parse" % name)
            continue
        total = stream = 0
        for e in c["entries"]:
            if e["tag"] != "SCP" or not e["off"]:
                continue
            sub = Slice(v, e["off"], e["size"])
            cc = parse_container(sub)
            for se in (cc or {"entries": []})["entries"]:
                if se["tag"] == "SCR" and se["off"]:
                    scr = Slice(sub, se["off"], se["size"])
                    cnt = struct.unpack("<H", scr.read(8, 2))[0]
                    total += cnt
                    for k in range(cnt):  # flag bit 1: streamed (376400 tests +8 bit 1)
                        ro = struct.unpack("<I", scr.read(0x10 + 4 * k, 4))[0]
                        stream += scr.read(ro + 8, 1)[0] >> 1 & 1
        most_streamed = max(most_streamed, stream)
        if stream > SCR_STREAM_MAX:
            problems.append("census: %s streams %d pieces, more than kPopScrStreamMax %d" % (
                name, stream, SCR_STREAM_MAX))
        rht = [e for e in c["entries"] if e["tag"] == "RHT" and e["off"]]
        if not rht:
            problems.append("census: %s has no RHT" % name)
            continue
        e = rht[0]
        for i in range(e["size"] // 0x20):
            t0, tt = struct.unpack("<hh", v.read(e["off"] + 0x20 * i, 4))
            if t0 == 0 and tt == 0:
                unused += 1  # no budget: the game could create nothing with this row
                continue
            rows_checked += 1
            if total + spare > t0:
                problems.append("census: %s row %d: %d SCR records, type-0 room %d" % (
                    name, i, total, t0))
            if closest is None or t0 - total < closest[0]:
                closest = (t0 - total, name, total, t0)
    print("5. census: %d field-area files, %d RHT rows with a budget (%d empty rows skipped): "
          "every one holds all of the area's SCR records; the closest %s, %d of %d; at most %d "
          "streamed pieces in an area (the guard keeps parts for %d)" % (
              len(files), rows_checked, unused, closest[1] if closest else "-",
              closest[2] if closest else 0, closest[3] if closest else 0, most_streamed,
              SCR_STREAM_MAX))


# ---- the room, ported from popRoomBytes / popRoomSize / popRoomCount ----

def room_bytes(row, scale15):
    t0, ty, oh8, _enc, _npc, _item, eff2, j, p, _tid = row
    if scale15:  # Area_CreateObjLists: (short)(int)((float)n * 1.5f)
        j, p = math.trunc(j * 1.5), math.trunc(p * 1.5)
    t0, ty, j, p = t0 & 0xFFFF, ty & 0xFFFF, j & 0xFFFF, p & 0xFFFF

    def blk(n, align):
        return n + 0x28 + align

    b = 3 * blk(0x18, 0x10)
    b += blk((t0 + ty) * 8, 0x10) + blk(t0 * 8, 0x10) + blk(ty * 8, 0x10)
    b += blk(t0 * 0xF30 + 0x30, 0x10) + blk((eff2 & 0xFFFFFFFF) * 2, 0x10)
    b += blk((oh8 & 0xFFFFFFFF) * 8, 0x10) + blk(j * 0x140, 0x10) + blk(p * 0x680, 0x80)
    return b


def room_item_grow(n_its, area_free, r, rc, broken):
    """popRoomItemGrow: the item heap (x5 bytes) doubles, by at most 16 MB, while g_AreaHeap's
    largest free block holds the three heaps with the reserve to spare."""
    enc, npc, item = r[3], r[4], r[5]
    if n_its <= 0 or not area_free or item <= 0 or enc < 0 or npc < 0:
        return 0
    grow = min(item, rc["item_max"] // 5)
    need = enc * 8 + npc * 9 + (item + grow) * 5 + 3 * (0x28 + 0x80)
    return grow if broken == "items" or area_free >= need + rc["area_reserve"] else 0


def room_enc_grow(n_ans, area_free, r, rc, broken):
    """popRoomEncGrow: double the encounter heap by up to 8 MB within g_AreaHeap's reserve."""
    enc, npc, item = r[3], r[4], r[5]
    if n_ans <= 0 or not area_free or enc <= 0 or npc < 0 or item < 0:
        return 0
    grow = min(enc, rc["enc_max"] // 8)
    need = (enc + grow) * 8 + npc * 9 + item * 5 + 3 * (0x28 + 0x80)
    return grow if area_free >= need + rc["area_reserve"] else 0


def room_ceiling(pool, rc, broken=None):
    """The default heap's size (0: not known, the stock size) less the reserve."""
    pool = pool if pool and broken != "pool" else rc["stock_pool"]
    return pool - rc["reserve"] if pool > rc["reserve"] else 0


def room_size(stock, n_tre, n_its, tre_bytes, largest_free, scale15, rc, broken, area_free=0,
              pool=0, n_ans=0):
    """(sixteenths, stock bytes, bytes, limit, row) as popRoomSize gives them."""
    sb = room_bytes(stock, scale15)
    limit = room_ceiling(pool, rc, broken)
    if largest_free and broken != "limit":
        limit = min(limit, largest_free - rc["reserve"] if largest_free > rc["reserve"] else 0)
    t0, ty, oh8, enc, npc, item, eff2, j, p, tid = stock
    if min(t0, ty, oh8, eff2, j, p) < 0:
        return 0, sb, sb, limit, stock
    its = 0 if broken == "room" else n_its
    ans = 0 if broken == "ansroom" else n_ans
    objs = n_tre + 2 * its + ans
    parts_nodes = n_tre * rc["per_tre"] + 2 * its * rc["per_item"] + ans * rc["per_ans_parts"]
    joint_nodes = n_tre * rc["per_tre"] + 2 * its * rc["per_item"] + ans * rc["per_ans_joints"]
    heap = tre_bytes + 2 * its * rc["item_cost"] + ans * rc["ans_cost"]
    if objs <= 0:
        return 0, sb, sb, limit, stock
    for f in range(16, 0, -1):
        r = (t0, max(ty, min(ty + objs * f // 16, 0x7FFF - t0)),
             min(oh8 + (heap * f // 16 + 7) // 8, 0x0FFFFFFF), enc, npc, item, eff2,
             max(j, min(j + joint_nodes * f // 16, rc["max_nodes"])),
             max(p, min(p + parts_nodes * f // 16, rc["max_nodes"])), tid)
        b = room_bytes(r, scale15)
        if b <= limit:
            g = room_item_grow(n_its, area_free, r, rc, broken)
            r = r[:5] + (r[5] + g,) + r[6:]
            ge = room_enc_grow(n_ans, area_free, r, rc, broken)
            return f, sb, b, limit, r[:3] + (r[3] + ge,) + r[4:]
    return 0, sb, sb, limit, stock


RHT_FMT = "<hhiiiiihhi"
ROOM_GROWS = (1, 2, 3, 5, 7, 8)  # typed, object heap, enc heap, item heap, joints, parts
KAMIKI_MEASURED = (0x102, 6228592)  # the budgets' blocks at Kamiki's setup, sizes and headers


def compact_container(v, n, keep):
    """The container's index (n entries, their tags, a RUNOFS64 table when its last entry is one)
    with only the entries in `keep` ({index from 0: bytes}) behind it. Their 32-bit offsets are
    spoiled when the 64-bit table is there: the reader must take the one the game takes."""
    tags = v.read(4 + 4 * n, 4 * n)
    last = struct.unpack("<I", v.read(4 * n, 4))[0]
    rof = v.read(last, 8) == b"RUNOFS64"
    out = bytearray(struct.pack("<I", n) + bytes(4 * n) + tags)
    off = {}
    for i in sorted(keep):
        out += bytes(-len(out) % 16)
        off[i] = len(out)
        out += keep[i]
    for i, o in off.items():
        struct.pack_into("<I", out, 4 + 4 * i, 0xFFFFFFF0 if rof else o)
    if rof:
        out += bytes(-len(out) % 16)
        struct.pack_into("<I", out, 4 + 4 * (n - 1), len(out))
        table = bytearray(b"RUNOFS64" + bytes(8 * n))
        for i, o in off.items():
            struct.pack_into("<Q", table, 8 + 8 * i, o)
        out += table
    return bytes(out), rof


def room_sizing(problems, broken, lib, work, main_path, img, rva, rc, rnd):
    rd = data_reader(problems, "room")
    if not rd:
        return
    dec, fm = rd
    cost = {}
    reg = rva["kPopTypeRegRva"]
    for i in range(rc["reg_count"]):  # the factory takes the first match
        tid, size = struct.unpack_from("<HH", img, reg + 16 * i)
        cost.setdefault(tid, (size + 0x38 + 15) // 16 * 16)
    for fam, size in ((0xA00, 0x1200), (0xC00, 0x10A0), (0xF00, 0x1070)):
        for lo in range(0x100):
            cost[fam | lo] = (size + 0x38 + 15) // 16 * 16
    cost[0] = cost[0x1000] = 0  # g_ObjHeap_Scroll, g_MenuHeap
    tmp = os.path.join(work, "room")
    os.makedirs(tmp, exist_ok=True)
    if re.search(r"\s", tmp):
        problems.append("room: the work folder %s has a space; OkamiPopInRoomTest reads plain "
                        "names" % tmp)
        return
    cases, lines, rof_files = [], [], 0
    full_lf = (64 << 20) - 440  # measured: the default heap holds about 440 bytes at setup
    big = rc["pool"]  # the kernel pool with the room on
    big_lf = big - 440
    for f in sorted(glob.glob(os.path.join(GAME, "data_pc", "st*", "r*.dat"))):
        name = os.path.basename(f)[:-4]
        v = fm.FileView(f, dec, True)
        c = fm.parse_container(v)
        if not c:
            problems.append("room: %s does not parse" % name)
            continue
        rht = [e for e in c["entries"] if e["tag"] == "RHT" and e["off"]]
        if not rht:
            continue
        n = struct.unpack("<I", v.read(0, 4))[0]
        tre = [e for e in c["entries"] if e["tag"] == "TRE"][:4]
        keep, n_tre, tre_bytes = {}, 0, 0
        for e in tre:
            if not e["off"]:
                problems.append("room: %s has a TRE entry without data" % name)
                continue
            data = v.read(e["off"], e["size"])
            keep[e["index"] - 1] = data
            cnt = struct.unpack_from("<H", data, 0)[0]
            for k in range(cnt):
                tid = struct.unpack_from("<H", data, 4 + 0x28 * k)[0]
                if 1 <= tid <= 0xFFFE:  # ObjSpawner_Update skips 0 and 0xFFFF
                    n_tre += 1
                    tre_bytes += cost.get(tid, 0)
        blob, rof = compact_container(v, n, keep)
        rof_files += rof
        dat_path = os.path.join(tmp, name + ".dat")
        open(dat_path, "wb").write(blob)
        bins = []
        for b in sorted(glob.glob(os.path.join(os.path.dirname(f), name + "*.bin"))):
            vb = fm.FileView(b, dec, True)
            cb = fm.parse_container(vb)
            if not cb:
                continue
            its = [e for e in cb["entries"] if e["tag"] == "ITS" and e["off"]][:1]
            ans = [e for e in cb["entries"] if e["tag"] == "ANS" and e["off"]][:1]
            if not its and not ans:
                continue
            bkeep = {}
            n_its = n_ans = 0
            if its:
                data = vb.read(its[0]["off"], its[0]["size"])
                bkeep[its[0]["index"] - 1] = data
                n_its = min(struct.unpack_from("<H", data, 0)[0], 0x80)
            if ans:
                adata = vb.read(ans[0]["off"], ans[0]["size"])
                bkeep[ans[0]["index"] - 1] = adata
                acnt = struct.unpack_from("<H", adata, 0)[0]
                n_ans = sum(1 for k in range(acnt)
                            if 1 <= struct.unpack_from("<H", adata, 4 + 0x28 * k)[0] <= 0xFFFE)
                n_ans = min(n_ans, rc["animal_cap"])
            nb = struct.unpack("<I", vb.read(0, 4))[0]
            blob, rof = compact_container(vb, nb, bkeep)
            rof_files += rof
            bin_path = os.path.join(tmp, os.path.basename(b))
            open(bin_path, "wb").write(blob)
            bins.append((bin_path, n_its, n_ans))
        e = rht[0]
        area = int(name[1:4], 16)
        for i in range(e["size"] // 0x20):
            raw = v.read(e["off"] + 0x20 * i, 0x20)
            row = struct.unpack(RHT_FMT, raw)
            if row[0] == 0 and row[1] == 0:
                continue  # no budget: the game creates nothing with this row
            for bin_path, n_its, n_ans in bins or [("-", 0, 0)]:
                for pool, lf, af in ((64 << 20, full_lf, 200 << 20), (big, big_lf, 200 << 20),
                                     (64 << 20, 30 << 20, rnd.randrange(0, 256 << 20)),
                                     (0, 0, 0), (big, rnd.randrange(0, big), 66 << 20)):
                    cases.append((name, i, area, row, n_tre, n_its, n_ans, tre_bytes, lf, bin_path, af,
                                  pool))
                    lines.append("case %X %d %d %d %s %s %s\n" % (area, pool, lf, af, dat_path,
                                                                  bin_path, raw.hex()))
    inp, outp = os.path.join(work, "room_in.txt"), os.path.join(work, "room_out.txt")
    open(inp, "w").write("".join(lines))
    fn = lib.OkamiPopInRoomTest
    fn.argtypes, fn.restype = [ctypes.c_char_p] * 3, ctypes.c_int
    if fn(main_path.encode("mbcs"), inp.encode("mbcs"), outp.encode("mbcs")):
        problems.append("OkamiPopInRoomTest failed")
        return
    got = open(outp).read().splitlines()
    if len(got) != len(cases):
        problems.append("room: the DLL answered %d of %d cases" % (len(got), len(cases)))
        return
    kinds = {16: 0, 0: 0}
    real = {"full": 0, "part": 0, "none": 0, "over": 0}  # the default heap as measured
    real_big = {"full": 0, "part": 0, "none": 0, "over": 0}  # the same, at the kernel pool's size
    most = (0, None)  # the most an enlarged row takes
    stock_most = (0, None)
    kamiki = []
    bad = 0
    items_grown = 0
    for (name, i, area, row, n_tre, n_its, n_ans, tre_bytes, lf, _b, af, pool), ln in zip(cases, got):
        f = ln.split()
        nt, ni, tb, frac, sb, by, lim = (int(x) for x in f[:7])
        out_row = struct.unpack(RHT_FMT, bytes.fromhex(f[7]))
        na = int(f[8])
        scale15 = area in (0x201, 0xF0A)
        ref = room_size(row, n_tre, n_its, tre_bytes, lf, scale15, rc, broken, af, pool, n_ans)
        why = []
        if (nt, ni, tb, na) != (n_tre, n_its, tre_bytes, n_ans):
            why.append("records %d/%d/%d/%d, the files say %d/%d/%d/%d" % (
                nt, ni, tb, na, n_tre, n_its, tre_bytes, n_ans))
        if (frac, sb, by, lim, out_row) != ref:
            why.append("sized %d/16 %d -> %d bytes (limit %d) %s, the port %d/16 %d -> %d (%d) %s" % (
                frac, sb, by, lim, out_row, ref[0], ref[1], ref[2], ref[3], ref[4]))
        if lim > room_ceiling(pool, rc) or (lf and lim > max(0, lf - rc["reserve"])):
            why.append("limit %d past the heap's size %d or the largest block %d, less the "
                       "reserve" % (lim, pool, lf))
        if frac:
            if by > lim:
                why.append("%d bytes past the limit %d" % (by, lim))
            for k, (a, b) in enumerate(zip(row, out_row)):
                if k not in ROOM_GROWS and a != b:
                    why.append("field %d changed" % k)
                elif b < a:
                    why.append("field %d shrank" % k)
            grow = out_row[5] - row[5]
            grow_enc = out_row[3] - row[3]
            if grow:
                items_grown += 1
                need = row[3] * 8 + out_row[4] * 9 + out_row[5] * 5 + 3 * (0x28 + 0x80)
                if grow > min(row[5], rc["item_max"] // 5) or not n_its or \
                        af < need + rc["area_reserve"]:
                    why.append("the item heap grew %d past its bounds" % (grow * 5))
            if grow_enc:
                need = out_row[3] * 8 + out_row[4] * 9 + out_row[5] * 5 + 3 * (0x28 + 0x80)
                if grow_enc > min(row[3], rc["enc_max"] // 8) or not n_ans or \
                        af < need + rc["area_reserve"]:
                    why.append("the encounter heap grew %d past its bounds" % (grow_enc * 8))
            if max(out_row[7], out_row[8]) > rc["max_nodes"] or out_row[0] + out_row[1] > 0x7FFF:
                why.append("joints/parts or the lists past their int16")
            if scale15 and min(math.trunc(out_row[7] * 1.5), math.trunc(out_row[8] * 1.5)) < 0:
                why.append("x1.5 wraps")
            if by > most[0]:
                most = (by, "%s row %d" % (name, i))
        elif out_row != row or by != sb:
            why.append("not enlarged, yet not the stock row")
        if sb > stock_most[0]:
            stock_most = (sb, "%s row %d" % (name, i))
        if frac and lf in (full_lf, big_lf) and lf - by < rc["reserve"]:
            why.append("leaves %d bytes of the largest block" % (lf - by))
        if area == KAMIKI_MEASURED[0] and lf == full_lf:
            kamiki.append((i, row, frac, sb, by, out_row))
        kinds[frac if frac in (0, 16) else 1] = kinds.get(frac if frac in (0, 16) else 1, 0) + 1
        for at, tally in ((full_lf, real), (big_lf, real_big)):
            if lf == at:
                tally["full" if frac == 16 else "part" if frac else "none" if n_tre + n_its + n_ans == 0
                      else "over"] += 1
        if why:
            bad += 1
            if bad <= 3:
                problems.append("room %s row %d (%s, largest free %d): %s" % (
                    name, i, os.path.basename(_b), lf, "; ".join(why)))
    if bad > 3:
        problems.append("room: %d cases in all" % bad)
    # the byte model against the measured Kamiki setup: sizes plus headers, no alignment
    exact = []
    for i, row, *_r in kamiki:
        t0, ty, oh8, _e, _n, _it, eff2, j, p, _t = row
        sizes = [0x18] * 3 + [(t0 + ty) * 8, t0 * 8, ty * 8, t0 * 0xF30 + 0x30,
                              eff2 * 2, oh8 * 8, j * 0x140, p * 0x680]
        exact.append((sum(sz + 0x28 for sz in sizes), room_bytes(row, False), i))
    hit = [x for x in exact if x[0] == KAMIKI_MEASURED[1]]
    if not hit:
        problems.append("room: no Kamiki row adds up to the measured %d bytes (%s)" % (
            KAMIKI_MEASURED[1], ", ".join("row %d %d" % (x[2], x[0]) for x in exact[:6])))
    elif any(m < KAMIKI_MEASURED[1] for _x, m, _i in hit):
        problems.append("room: the byte model is under the measured Kamiki setup")
    k = next((x for x in kamiki if hit and x[0] == hit[0][2]), None)
    print("7b. room sizing: %d cases (%d areas' rows x item files x 5 heaps; %d "
          "files read through RUNOFS64): %d enlarged in full, %d in part, %d stock; the DLL and "
          "the port agree; at most %.1f MB enlarged (%s), the stock game's most %.1f MB (%s)" % (
              len(cases), len({(c[0], c[1]) for c in cases}), rof_files, kinds.get(16, 0),
              kinds.get(1, 0), kinds.get(0, 0), most[0] / 2 ** 20, most[1],
              stock_most[0] / 2 ** 20, stock_most[1]))
    if k:
        i, row, frac, sb, by, out_row = k
        print("    Kamiki row %d: typed %d -> %d, object heap %d -> %d KB, parts %d -> %d, joints "
              "%d -> %d (%d/16), item heap %d -> %d KB (g_AreaHeap 200 MB free); %.2f -> %.2f MB "
              "of the default heap (model %d >= measured %d)" % (
                  i, row[1], out_row[1], row[2] * 8 >> 10, out_row[2] * 8 >> 10, row[8],
                  out_row[8], row[7], out_row[7], frac, row[5] * 5 >> 10, out_row[5] * 5 >> 10,
                  sb / 2 ** 20, by / 2 ** 20, hit[0][1], KAMIKI_MEASURED[1]))
    print("    with the default heap as measured at setup (64 MB less 440 bytes): %d rows and item "
          "files enlarged in full, %d in part, %d with nothing to add, %d stock (over the limit); "
          "the item heap grown in %d cases, within g_AreaHeap's largest block less 64 MB" % (
              real["full"], real["part"], real["none"], real["over"], items_grown))
    print("    at the kernel pool's %d MB (less 440 bytes): %d in full, %d in part, %d with "
          "nothing to add, %d stock (over the limit)" % (
              big >> 20, real_big["full"], real_big["part"], real_big["none"], real_big["over"]))
    if real_big["part"] or real_big["over"] or \
            real_big["full"] != real["full"] + real["part"] + real["over"]:
        problems.append("room: at %d MB not every area is enlarged in full" % (big >> 20))


SNAP_CASES = {
    # case: fault, lists, outside table, records, item need, most parts, second state, ansN, ansPartsMax, ansSecondState
    "run": (0, 1, 0, 2, 1, 1, 2, 3, 2, 2),
    "multi": (0, 1, 0, 2, 1, 3, 2, 3, 4, 2),
    "old_type": (0, 1, 0, 2, 1, 0, 1, 3, 0, 1),
    "unpublished": (0, 1, 0, 2, 1, 0, 1, 3, 0, 1),
    "short_item": (0, 1, 0, 2, 0, 1, 2, 3, 2, 2),
    "ans_outside": (0, 0, 5, 0, 0, 0, -1, 0, 0, -1),
    "ans_straddles": (0, 0, 5, 0, 0, 0, -1, 0, 0, -1),
    "quit": (0, 0, 0, 0, 0, 0),
    "teardown": (0, 0, 0, 0, 0, 0),
    "loading": (0, 0, 0, 0, 0, 0),
    "destroyed": (0, 0, 0, 0, 0, 0),
    "outside": (0, 0, 1, 0, 0, 0),
    "straddles": (0, 0, 1, 0, 0, 0),
    "item_outside": (0, 1, 0, 2, 0, 1),
    "control": (0xC0000005,),
    "freed_quit": (0, 0, 0, 0, 0, 0),
}


def snapshot_check(problems, broken, lib, work, img, rva, one, rip_target, text):
    # Verify the producer of each sampled value against the installed executable.
    for at, expected in (
            (0x20C963, "inc byte ptr [rbx + 0xd75]"),
            (0x20DA46, "inc byte ptr [rsi + 0xd75]"),
            (0x20D337, "dec byte ptr [rdi + 0xd75]"),
            (0x359BA7, "mov dword ptr [rbx + 0xe88], edi"),
            (0x21104B, "mov byte ptr [rbx + 0x15], 2"),
            (0x2111B5, "mov word ptr [rbx + 0x20], ax"),
            (0x2114F5, "mov qword ptr [rbx + 0x20], rax"),
            (0x210A08, "mov byte ptr [rbx + 0x15], 2"),
            (0x210919, "mov word ptr [rbx + 0x20], di"),
            (0x211389, "mov qword ptr [rbx + 0x20], rax")):
        if text(one(at)) != expected:
            problems.append("snapshot: expected %s at main+%X" % (expected, at))
    st, fl, ah = rva["kPopGameStateRva"], rva["kPopSysFlagsRva"], rva["kPopAreaHeapRva"]
    facts = [
        (0x492B75, lambda i: i.mnemonic == "mov" and rip_target(i) == st and
         i.op_str.endswith(", 0"), "zeroes the state"),
        (0x492B96, lambda i: text(i) == "cmp eax, 5", "switches on six states"),
        (0x492BF0, lambda i: text(i) == "call 0x4934d0", "state 4 runs GameFrame_Run"),
        (0x492C14, lambda i: text(i).startswith("mov eax, dword ptr [rip") and rip_target(i) == fl,
         "reads the flags"),
        (0x492C1A, lambda i: text(i) == "shr eax, 0x1f", "takes bit 31"),
        (0x492C1D, lambda i: text(i) == "test al, 1", "tests it"),
        (0x492C1F, lambda i: text(i) == "je 0x492c2d", "leaves the loop when it is clear"),
        (0x492C21, lambda i: text(i).startswith("movzx ecx, byte ptr [rip") and rip_target(i) == st,
         "reloads the state"),
    ]
    for at, ok, what in facts:
        i = one(at)
        if not ok(i):
            problems.append("snapshot: main+%X (%s) is not what GameMain_Task %s" % (at, text(i), what))
    table = struct.unpack_from("<I", img, 0x492C44 + 16)[0]
    if table != 0x492BE9:
        problems.append("snapshot: GameMain_Task's state 4 goes to %X, not 492BE9" % table)
    destroys = False
    at = 0x1BE200
    while at < 0x1BE2B0:
        i = one(at)
        if text(i).startswith("lea rcx, [rip") and rip_target(i) == ah:
            destroys = one(at + i.size).mnemonic == "call"
        at += i.size
    if not destroys:
        problems.append("snapshot: Mem_DestroyHeaps (1BE200) does not destroy g_AreaHeap")
    outp = os.path.join(work, "snapshot_out.txt")
    fn = lib.OkamiPopInSnapshotTest
    fn.argtypes, fn.restype = [ctypes.c_char_p], ctypes.c_int
    if fn(outp.encode("mbcs")):
        problems.append("OkamiPopInSnapshotTest failed")
        return
    got = {}
    for ln in open(outp).read().splitlines():
        f = ln.split()
        got[f[0]] = (int(f[1], 16),) + tuple(int(x) for x in f[2:])
    want = dict(SNAP_CASES)
    if broken == "gate":
        want["quit"] = want["run"]
    for name, w in want.items():
        g = got.get(name)
        if g is None or g[:len(w)] != w:
            problems.append("snapshot case %s: the DLL says %s, want %s" % (name, g, w))
    print("6b. the snapshot: GameMain_Task's state (%X, 4 = GameFrame_Run) and bit 31 of %X; "
          "%d cases (including unpublished objects, unreadable parts, incomplete item records "
          "and freed heaps) checked against the expected reads" % (
              st, fl, len(got)))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--break", dest="broken", choices=("flags", "order", "rfit", "census", "heap",
                                                      "room", "limit", "items", "pool",
                                                      "gate", "anscap", "ansroom"))
    args = ap.parse_args()
    problems = []
    src = source()
    slot = src["slot"]
    if not src["costs_always"]:
        problems.append("source: installPopIn does not build the object heap costs before the "
                        "PopInRoom switch (the guard would read 0 bytes with the room off)")
    path = os.path.join(GAME, "main.dll")
    pe = pefile.PE(data=open(path, "rb").read(), fast_load=True)
    img = bytearray(pe.get_memory_mapped_image())
    img.extend(bytes(max(0, pe.OPTIONAL_HEADER.SizeOfImage - len(img))))
    secs = {s.Name.rstrip(b"\0").decode(): (s.VirtualAddress, s.VirtualAddress + s.Misc_VirtualSize)
            for s in pe.sections}
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True

    def one(at):
        return next(md.disasm(bytes(img[at:at + 16]), at))

    def rip_target(i):
        for op in i.operands:
            if op.type == X.X86_OP_MEM and op.mem.base == X.X86_REG_RIP:
                return i.address + i.size + op.mem.disp
        return None

    def text(i):
        return "%s %s" % (i.mnemonic, i.op_str)

    def flt(rva):
        return struct.unpack_from("<f", img, rva)[0]

    # 1. the sites
    tre_site, tre_resume, tre_orig = src["tre"]
    stand_site, stand_resume, stand_orig = src["stand"]
    ans_site, ans_resume, ans_orig = src["ans"]
    sites = [(tre_site, tre_resume, tre_orig)]
    sites += [(a, a + len(o), o) for a, o in src["its"]]
    sites += [(a, a + len(o), o) for a, o in src["scr"]]
    sites += [(stand_site, stand_resume, stand_orig)]
    sites += [(ans_site, ans_resume, ans_orig)]
    room_site, room_resume, room_orig = src["room"]
    sites += [(room_site, room_resume, room_orig)]  # the room (7.)
    for site, resume, o in sites:
        if resume - site != len(o) or bytes(img[site:resume]) != o:
            problems.append("main+%X: the source's bytes are not the game's instructions" % site)
    import gen_tracer as tr
    lo, hi = secs[".text"]
    starts, targets, switch, _tables = tr.global_pass(img, lo, hi)
    ways_in = targets | switch | tr.data_references(img, secs, lo, hi, starts)
    for site, resume, _o in sites:
        inside = sorted(t for t in ways_in if site < t < resume)
        if inside:
            problems.append("main+%X: control can arrive at %s, inside the detour" % (
                site, ", ".join("%X" % t for t in inside)))
    consts = {}
    for at in (0x210F45, 0x210F50, 0x210F58, 0x210F62, 0x2108A5, 0x2108B1, 0x21088D,
               src["its"][0][0], src["its"][1][0], src["scr"][0][0], src["scr"][1][0]):
        consts[at] = rip_target(one(at))
    want = {0x210F45: 200.0, 0x210F50: 100.0, 0x210F58: 200.0, 0x210F62: -1.0,
            0x2108A5: 20.0, 0x2108B1: 100.0, 0x21088D: -1.0,
            src["its"][0][0]: 20.0, src["its"][1][0]: 20.0, src["scr"][0][0]: 4.41e6,
            src["scr"][1][0]: 4.0e6}
    for at, v in want.items():
        if consts[at] is None or flt(consts[at]) != f32(v):
            problems.append("main+%X does not read %g" % (at, v))
    i = one(src["its"][1][0] + 11)
    if text(i).split(",")[0] != "addss xmm6" or flt(rip_target(i)) != 100.0:
        problems.append("main+%X: the despawn radius is not 20 r + 100" % (src["its"][1][0] + 11))
    # nothing else reads the pieces' constants
    scr_consts = {consts[a] for a, _o in src["scr"]}
    readers = []
    md.detail = False
    pos = lo
    while pos < hi:
        end = min(hi, pos + 0x10000)
        last = pos
        for j in md.disasm(bytes(img[pos:end + 16]), pos):
            if j.address >= end:
                break
            last = j.address + j.size
            m = re.search(r"\[rip ([+-]) 0x([0-9a-f]+)\]", j.op_str)
            if m:
                t = j.address + j.size + int(m.group(2), 16) * (1 if m.group(1) == "+" else -1)
                if any(c <= t < c + 4 for c in scr_consts):
                    readers.append(j.address)
        pos = last if last > pos else pos + 1
    md.detail = True
    if sorted(readers) != sorted(a for a, _o in src["scr"]):
        problems.append("the pieces' constants are read at %s, not only at the two sites" %
                        ", ".join("%X" % a for a in readers))
    # xmm0 is dead after the TRE and ANS sites
    seen, work, calls = set(), [tre_resume, ans_resume], set()
    while work:
        a = work.pop()
        while a not in seen:
            seen.add(a)
            j = one(a)
            rd, wr = j.regs_access()
            if X.X86_REG_XMM0 in rd:
                problems.append("xmm0 is read at %X before it is written" % a)
                break
            if X.X86_REG_XMM0 in wr or j.mnemonic == "ret":
                break
            if j.mnemonic == "call":
                t = j.operands[0].imm if j.operands[0].type == X.X86_OP_IMM else None
                calls.add(t)
                if t not in XMM0_CALLS:
                    problems.append("from 210F60, the call at %X is not one read by hand" % a)
                break
            if j.mnemonic == "jmp":
                if j.operands[0].type != X.X86_OP_IMM:
                    problems.append("an indirect jump at %X" % a)
                    break
                a = j.operands[0].imm
                continue
            if j.mnemonic.startswith("j"):
                work.append(j.operands[0].imm)
            a += j.size
    # the stand-in's flags: the next instructions are lea, lea, call
    seq = [one(stand_resume)]
    seq.append(one(seq[-1].address + seq[-1].size))
    if [j.mnemonic for j in seq] != ["lea", "call"]:
        problems.append("after main+%X: %s, not lea then a call" % (
            stand_resume, "; ".join(text(j) for j in seq)))
    print("1. sites: %d, the game's bytes, no way into one past its first byte; constants 200, "
          "100, 20, 4.41e6, 4.0e6, -1; the pieces' two read only there; xmm0 dead after 210F60 "
          "(%d instructions, calls: %s); the stand-in's flags dead" % (
              len(sites), len(seen), ", ".join(XMM0_CALLS.get(c, "%X" % c) for c in calls)))

    # 2. what the guard reads
    rva = src["rva"]
    checks = [
        (0x359D60, "mov rdx, qword ptr", rva["kPopWorldVecRva"]),
        (0x359D8A, "mov rdx, qword ptr", rva["kPopType0VecRva"]),
        (0x359DB2, "mov rdx, qword ptr", rva["kPopTypedVecRva"]),
        (0x37640E, "cmp byte ptr", rva["kPopAreaIdRva"] + 1),
        (0x3DF19B, "mov dword ptr", rva["kPopPartCapRva"]),
        (0x3DF1A1, "mov dword ptr", rva["kPopPartFreeRva"]),
        (0x3DF1E9, "mov ecx, dword ptr", rva["kPopPartFreeRva"]),
        (0x211DBE, "mov dword ptr", rva["kPopJointCapRva"]),
        (0x211DC4, "mov dword ptr", rva["kPopJointFreeRva"]),
        (0x206769, "inc word ptr", rva["kPopAnimalCountRva"]),
        (0x2DF2A0, "lea rcx, [rip", rva["kPopAreaSaveMgrRva"]),
        (0x4AF67D, "mov edx, dword ptr", rva["kPopSaveClockRva"]),
        (0x20FEF0, "lea rdx, [rip", 0x67A454),
    ]
    for at, head, target in checks:
        j = one(at)
        if not text(j).startswith(head) or rip_target(j) != target:
            problems.append("main+%X (%s) does not reach %X" % (at, text(j), target))
    if bytes(img[0x67A454:0x67A458]) != b"ANS\0":
        problems.append("main+67A454 is not 'ANS'")
    if text(one(0x376415 - 7)) != "cmp byte ptr [rip + 0x7f4e2c], 0xf":
        problems.append("main+37640E is not the field-area test (area id high byte 0x0F)")
    if bytes(img[0x210F30:0x210F34]) != b"\x0f\xb6\x41\x14" or \
            bytes(img[0x210F6D:0x210F71]) != b"\x0f\xb6\x49\x15" or \
            text(one(0x210F8B)) != "mov rax, qword ptr [rbx + 0x20]" or \
            text(one(0x210FA6)) != "movsx eax, word ptr [rbx + 0xe]":
        problems.append("the TRE record fields (+14 range, +15 state, +20 object, +A..E "
                        "position) are not where 210F20 reads them")
    if bytes(img[0x210876:0x21087A]) != b"\x0f\xb6\x41\x14" or \
            bytes(img[0x2108D9:0x2108DD]) != b"\x0f\xb6\x4b\x15" or \
            text(one(0x210900)) != "mov rax, qword ptr [rbx + 0x20]" or \
            text(one(0x210936)) != "movsx eax, word ptr [rbx + 0xe]" or \
            text(one(0x20FEFF)) != "mov qword ptr [rbx + 0x28], rax":
        problems.append("the ANS record fields or spawner+0x28 do not match 210870/20FE60")
    if text(one(0x21005D)) != "lea r14, [rcx + 0x18]" or text(one(0x210061)) != \
            "mov rbx, qword ptr [r14]":
        problems.append("ObjSpawner_Update (210000) does not walk the tables from +18 down")
    if text(one(0x493989)) != "add rcx, 0x50" or text(one(0x493899)) != "add rcx, 0x30":
        problems.append("493980/493890 do not take playerPos3 at +50 / playerPos1 at +30")
    if text(one(0x49D660)) != "movzx eax, byte ptr [rcx + 0x14]" or \
            text(one(0x49D664)) != "cmp byte ptr [rcx + 3], 0xc" or \
            text(one(0x49D66C)) != "movsx eax, word ptr [rcx + 0xa]":
        problems.append("the item record fields are not where 49D600 reads them")
    # callers: lea rcx, [g]; call f
    want_calls = {0x210000: rva["kPopSpawnerRva"], 0x49DC70: rva["kPopItemMgrRva"],
                  0x493980: rva["kPopPlayerRva"] - 0x50,
                  0x493890: rva["kPopPlayer1Rva"] - 0x30}
    found = {f: 0 for f in want_calls}
    md.detail = False
    pos = lo
    recent = []  # the last few instructions: rcx may be set a few before the call
    while pos < hi:
        end = min(hi, pos + 0x10000)
        last = pos
        for j in md.disasm(bytes(img[pos:end + 16]), pos):
            if j.address >= end:
                break
            last = j.address + j.size
            if j.mnemonic == "call":
                try:
                    t = int(j.op_str, 16)
                except ValueError:
                    t = None
                lea = next((x for x in reversed(recent) if x.op_str.startswith("rcx, ") or
                            x.op_str.startswith("ecx, ")), None)
                if t in want_calls and lea is not None and lea.mnemonic == "lea" and \
                        lea.op_str.startswith("rcx, [rip + 0x"):
                    m = re.search(r"0x([0-9a-f]+)\]", lea.op_str)
                    if lea.address + lea.size + int(m.group(1), 16) == want_calls[t]:
                        found[t] += 1
                recent = []
            else:
                recent = (recent + [j])[-4:]
        pos = last if last > pos else pos + 1
    md.detail = True
    for f, n in found.items():
        if not n:
            problems.append("no call of %X with rcx = %X" % (f, want_calls[f]))
    print("2. the guard's reads: the world vector %X, type-0 %X, typed %X (359D60); area id %X; "
          "parts %X/%X, joints %X/%X; g_ObjSpawner %X (%d calls), g_ItemObjMgr %X (%d), "
          "playerPos3 %X (%d)" % (
              rva["kPopWorldVecRva"], rva["kPopType0VecRva"], rva["kPopTypedVecRva"],
              rva["kPopAreaIdRva"], rva["kPopPartCapRva"], rva["kPopPartFreeRva"],
              rva["kPopJointCapRva"], rva["kPopJointFreeRva"], rva["kPopSpawnerRva"],
              found[0x210000], rva["kPopItemMgrRva"], found[0x49DC70], rva["kPopPlayerRva"],
              found[0x493980]))

    # 3. the DLL's own install
    work = tempfile.mkdtemp(prefix="okami_pop_in_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    lib = ctypes.WinDLL(dll)
    fn = lib.OkamiPopInSelfTest
    fn.argtypes, fn.restype = [ctypes.c_char_p, ctypes.c_char_p], ctypes.c_int
    rc = fn(path.encode("mbcs"), work.encode("mbcs"))
    rep = open(os.path.join(work, "report.txt")).read()
    if rc:
        print(rep)
        sys.exit("DLL self-test failed (rc %d)" % rc)
    vals = dict(ln.split(None, 1) for ln in rep.splitlines() if len(ln.split()) == 2)
    main_base, cave_base = int(vals["main"], 16), int(vals["cave"], 16)
    cave = bytearray(open(os.path.join(work, "cave.bin"), "rb").read())
    patched = open(os.path.join(work, "sites.bin"), "rb").read()
    names = {cave_base + 4 * i: "[%s]" % n for n, i in slot.items()}
    names[cave_base + 0x300] = "[roomfn]"
    stock = dict(TreK=1.0, SpawnFloor=0.0, SpawnCap=INF, KeepFloor=0.0, KeepCap=INF, C100=100.0,
                 C200=200.0, ItsSpawnFloor=0.0, ItsKeepFloor=0.0, C20=20.0, ScrSpawnSq=4.0e6,
                 ScrKeepSq=4.41e6, StandInMul=1.0, StandInFloor=0.0, Zero=0.0,
                 AnsK=1.0, AnsSpawnFloor=0.0, AnsSpawnCap=INF, AnsKeepFloor=0.0, AnsKeepCap=INF)
    for n, v in stock.items():
        got = struct.unpack_from("<f", cave, 4 * slot[n])[0]
        if got != f32(v):
            problems.append("the cave's %s starts at %g, not %g" % (n, got, v))

    def stub_texts(i, site, resume):
        got = patched[32 * i:32 * i + resume - site]
        if got[0] != 0xE9 or got[5:] != b"\x90" * (resume - site - 5):
            problems.append("main+%X is not a jump and NOP padding" % site)
            return []
        stub = main_base + site + 5 + struct.unpack_from("<i", got, 1)[0]
        out = []
        for j in md.disasm(bytes(cave[stub - cave_base:stub - cave_base + 0x100]), stub):
            t = text(j).strip()
            tg = rip_target(j)
            if tg is not None:
                t = re.sub(r"\[rip [+-] 0x[0-9a-f]+\]", names.get(tg, "[%X]" % tg), t)
            if j.mnemonic.startswith("j") and j.operands[0].type == X.X86_OP_IMM:
                tg = j.operands[0].imm
                t = "%s %s" % (j.mnemonic, "back" if tg == main_base + resume else
                               "+%d" % (tg - j.address - j.size))
            out.append(t)
            if t == "jmp back":
                break
        return out

    d = "dword ptr "
    want_tre = ["mulss xmm6, %s[C200]" % d, "movaps xmm0, xmm6", "mulss xmm0, %s[TreK]" % d,
                "movaps xmm7, xmm0", "addss xmm7, %s[C100]" % d, "maxss xmm7, %s[SpawnFloor]" % d,
                "minss xmm7, %s[SpawnCap]" % d, "addss xmm0, %s[C200]" % d,
                "maxss xmm0, %s[KeepFloor]" % d, "minss xmm0, %s[KeepCap]" % d,
                "addss xmm6, %s[C100]" % d, "maxss xmm7, xmm6", "addss xmm6, %s[C100]" % d,
                "maxss xmm6, xmm0", "jmp back"]
    got = stub_texts(0, tre_site, tre_resume)
    if got != want_tre:
        problems.append("the TRE stub decodes to %s" % got)
    for n, ((site, o), fl) in enumerate(zip(src["its"], ("ItsSpawnFloor", "ItsKeepFloor"))):
        got = stub_texts(1 + n, site, site + len(o))
        if got != ["mulss xmm6, %s[C20]" % d, "maxss xmm6, %s[%s]" % (d, fl), "jmp back"]:
            problems.append("the item stub for %X decodes to %s" % (site, got))
    for n, ((site, o), sl) in enumerate(zip(src["scr"], ("ScrKeepSq", "ScrSpawnSq"))):
        b = patched[32 * (3 + n):32 * (3 + n) + 8]
        j = next(md.disasm(b, main_base + site))
        if b[:4] != o[:4] or names.get(rip_target(j)) != "[%s]" % sl:
            problems.append("main+%X does not load the cave's %s (%s)" % (site, sl, text(j)))
    got = stub_texts(5, stand_site, stand_resume)
    want_st = ["movss xmm2, %s[rbx + 0x68]" % d, "comiss xmm2, %s[Zero]" % d, "jbe +16",
               "mulss xmm2, %s[StandInMul]" % d, "maxss xmm2, %s[StandInFloor]" % d,
               "lea rdx, [rbx + 0x10]", "jmp back"]
    if got != want_st:
        problems.append("the stand-in stub decodes to %s" % got)
    got = stub_texts(6, ans_site, ans_resume)
    want_ans = ["mulss xmm7, %s[C20]" % d, "movaps xmm0, xmm7", "mulss xmm0, %s[AnsK]" % d,
                "movaps xmm8, xmm0", "maxss xmm0, %s[AnsSpawnFloor]" % d,
                "minss xmm0, %s[AnsSpawnCap]" % d, "addss xmm8, %s[C100]" % d,
                "maxss xmm8, %s[AnsKeepFloor]" % d, "minss xmm8, %s[AnsKeepCap]" % d,
                "maxss xmm0, xmm7", "addss xmm7, %s[C100]" % d,
                "maxss xmm8, xmm7", "movaps xmm7, xmm0", "jmp back"]
    if got != want_ans:
        problems.append("the ANS stub decodes to %s" % got)
    print("3. DLL self-test: %s of 7 sites installed, the room %s; jumps, padding, the pieces' "
          "loads and the stubs decoded; the cave's slots start stock" % (vals.get("done"),
                                                                        vals.get("room")))

    # 4. emulation
    im = bytearray(img)
    for n, (site, resume, _o) in enumerate(sites):
        im[site:resume] = patched[32 * n:32 * n + resume - site]
    rnd = random.Random(args.seed)
    runs = 0

    def set_slots(**kw):
        for n, v in kw.items():
            cave[4 * slot[n]:4 * slot[n] + 4] = struct.pack("<f", v)

    def rand_regs():
        return ({r: rnd.getrandbits(64) for r in GPRS},
                {i: rnd.getrandbits(128) for i in range(16)})

    # TRE
    neg1 = flt(0x675B28)
    for trial in range(400):
        k = float(rnd.choice((1, 1, 2, 3, 4, 5, 6)))
        sf = rnd.choice((0.0, 0.0, 500.0, 3150.0, f32(rnd.uniform(0, 40000))))
        kf = rnd.choice((0.0, f32(sf + 100.0), f32(rnd.uniform(0, 40000))))
        sc = rnd.choice((INF, INF, 0.0, 2000.5, f32(rnd.uniform(0, 30000))))
        kc = rnd.choice((INF, sc, f32(rnd.uniform(0, 30000))))
        if trial < 40:
            k, sf, kf, sc, kc = 1.0, 0.0, 0.0, INF, INF
        set_slots(TreK=k, SpawnFloor=sf, KeepFloor=kf, SpawnCap=sc, KeepCap=kc)
        pmu = emu(main_base, im, [(cave_base, cave)])
        omu = emu(main_base, img)
        for r in (rnd.randrange(256) for _ in range(8)):
            regs, xm = rand_regs()
            xm[6] = fbits(float(r))
            zf = rnd.random() < 0.5
            fl = 0x202 | (0x40 if zf else 0)
            pg, px, pf = run(pmu, main_base + tre_site, main_base + 0x210F6D, regs, xm, fl)
            og, ox, of = run(omu, main_base + tre_site, main_base + 0x210F6D, regs, xm, fl)
            runs += 1
            x6 = f32(r * 200.0)
            x0 = f32(x6 * k)
            x7 = f32(x0 + 100.0)
            if args.broken == "order":
                x7 = maxss(minss(x7, sc), sf)
            else:
                x7 = minss(maxss(x7, sf), sc)
            x0 = minss(maxss(f32(x0 + 200.0), kf), kc)
            x6 = f32(x6 + 100.0)
            x7 = maxss(x7, x6)
            x6 = maxss(f32(x6 + 100.0), x0)
            if not zf and args.broken != "flags":
                x6 = x7 = neg1
            bad = [g for g in GPRS + ("RSP",) if pg[g] != og[g]]
            bad += ["flag %X" % f for f in FLAGS if (pf ^ of) & f]
            bad += ["xmm%d" % i for i in range(16) if i not in (0, 6, 7) and px[i] != ox[i]]
            if lo32(px[6]) != x6 or lo32(px[7]) != x7:
                bad.append("xmm6/xmm7 %g/%g, want %g/%g" % (lo32(px[6]), lo32(px[7]), x6, x7))
            if px[6] >> 32 != ox[6] >> 32 or px[7] >> 32 != ox[7] >> 32:
                bad.append("the upper lanes of xmm6/xmm7")
            if trial < 40 and (px[6] != ox[6] or px[7] != ox[7]):
                bad.append("the stock slots do not give the game's bits")
            if bad:
                problems.append("TRE r=%d k=%g floors %g/%g caps %g/%g zf=%d: %s" % (
                    r, k, sf, kf, sc, kc, zf, "; ".join(bad)))
                break
        if problems and problems[-1].startswith("TRE"):
            break
    # Optional projection allowance. The record type is read from RCX.
    # Exercise both sides of family 0B and both outcomes of the live ZF.
    for cap in (0., 3400., INF):
        set_slots(TreK=1., SpawnFloor=3060., KeepFloor=3160., SpawnCap=cap, KeepCap=cap)
        struct.pack_into("<ff", cave, 0x1C0, 3700., 3800.)
        mu = emu(main_base, im, [(cave_base, cave)])
        for tid in (0x37F, 0x89B, 0xAFF, 0xB00, 0xB17, 0xB3E, 0xBFF, 0xC00, 0xF00):
            mu.mem_write(OBJ, struct.pack("<H", tid))
            for radius in (0, 2, 16, 255):
                for zf in (False, True):
                    regs, xm = rand_regs()
                    regs["RCX"] = OBJ
                    xm[6] = fbits(radius)
                    fl = 0xA97 | (0x40 if zf else 0)
                    pg, px, pf = run(mu, cave_base + 0x380, main_base + 0x210F6D, regs, xm, fl)
                    runs += 1
                    reach = 3700. if tid >> 8 == 0xB else 3060.
                    expected = [max(200 * radius + 100 + extra, min(reach + extra, cap))
                                if zf else neg1 for extra in (0, 100)]
                    if ([lo32(px[7]), lo32(px[6])] != expected or (pf ^ fl) & sum(FLAGS)
                            or pg["RSP"] != STACK - 0x1000 or any(pg[g] != regs[g] for g in GPRS)
                            or any(px[i] != xm[i] for i in range(16) if i not in (0, 6, 7))
                            or px[6] >> 32 or px[7] >> 32):
                        problems.append("vegetation %04X radius %d cap %g ZF %d" % (tid, radius, cap, zf))
                        break
    # items, pieces, stand-ins
    for trial in range(120):
        fs_, fk_ = rnd.choice((0.0, 0.0, 600.0, f32(rnd.uniform(0, 30000)))), \
            rnd.choice((0.0, 2100.0, f32(rnd.uniform(0, 30000))))
        ss, sk = rnd.choice(((4.0e6, 4.41e6), (f32(4000.0 ** 2), f32(4200.0 ** 2)),
                             (f32(rnd.uniform(0, 1e9)), f32(rnd.uniform(0, 1e9)))))
        mul = rnd.choice((1.0, 2.0, 6.0))
        flo = rnd.choice((0.0, 0.0, 3150.0, f32(rnd.uniform(0, 30000))))
        if trial < 20:
            fs_, fk_, ss, sk, mul, flo = 0.0, 0.0, 4.0e6, 4.41e6, 1.0, 0.0
        set_slots(ItsSpawnFloor=fs_, ItsKeepFloor=fk_, ScrSpawnSq=f32(ss), ScrKeepSq=f32(sk),
                  StandInMul=mul, StandInFloor=flo)
        pmu = emu(main_base, im, [(cave_base, cave)])
        omu = emu(main_base, img)
        for (site, o), floor in zip(src["its"], (fs_, fk_)):
            for r in (rnd.randrange(256) for _ in range(6)):
                regs, xm = rand_regs()
                xm[6] = fbits(float(r))
                fl = 0x202 | rnd.choice((0, 0x40, 0x1, 0x80))
                pg, px, pf = run(pmu, main_base + site, main_base + site + 8, regs, xm, fl)
                og, ox, of = run(omu, main_base + site, main_base + site + 8, regs, xm, fl)
                runs += 1
                want6 = maxss(f32(r * 20.0), floor)
                bad = [g for g in GPRS + ("RSP",) if pg[g] != og[g]]
                bad += ["flag %X" % f for f in FLAGS if (pf ^ of) & f]
                bad += ["xmm%d" % i for i in range(16) if i != 6 and px[i] != ox[i]]
                if lo32(px[6]) != want6 or px[6] >> 32 != ox[6] >> 32:
                    bad.append("xmm6 %g, want %g" % (lo32(px[6]), want6))
                if trial < 20 and px[6] != ox[6]:
                    bad.append("the stock floor does not give the game's bits")
                if bad:
                    problems.append("items %X r=%d floor %g: %s" % (site, r, floor, "; ".join(bad)))
                    break
        for (site, o), want_v, reg in zip(src["scr"], (sk, ss), (6, 7)):
            regs, xm = rand_regs()
            pg, px, pf = run(pmu, main_base + site, main_base + site + 8, regs, xm, 0x202)
            og, ox, of = run(omu, main_base + site, main_base + site + 8, regs, xm, 0x202)
            runs += 1
            bad = [g for g in GPRS + ("RSP",) if pg[g] != og[g]]
            bad += ["xmm%d" % i for i in range(16) if i != reg and px[i] != ox[i]]
            if lo32(px[reg]) != f32(want_v) or (trial < 20 and px[reg] != ox[reg]):
                bad.append("xmm%d %g, want %g" % (reg, lo32(px[reg]), want_v))
            if bad:
                problems.append("pieces %X: %s" % (site, "; ".join(bad)))
        for v in (0.0, -0.0, -5.0, 1600.0, 800.0, float("nan"), f32(rnd.uniform(0, 5000))):
            regs, xm = rand_regs()
            regs["RBX"] = OBJ
            for m in (pmu, omu):
                m.mem_write(OBJ + 0x68, struct.pack("<f", v))
            pg, px, pf = run(pmu, main_base + stand_site, main_base + stand_resume, regs, xm, 0x202)
            og, ox, of = run(omu, main_base + stand_site, main_base + stand_resume, regs, xm, 0x202)
            runs += 1
            want2 = maxss(f32(v * mul), flo) if v > 0.0 else v
            bad = [g for g in GPRS + ("RSP",) if pg[g] != og[g]]
            bad += ["xmm%d" % i for i in range(16) if i != 2 and px[i] != ox[i]]
            got2 = lo32(px[2])
            if not (got2 == want2 or (math.isnan(got2) and math.isnan(want2))) or \
                    px[2] >> 32 != ox[2] >> 32 or (trial < 20 and px[2] != ox[2]):
                bad.append("xmm2 %g, want %g" % (got2, want2))
            if bad:
                problems.append("stand-in v=%g x%g floor %g: %s" % (v, mul, flo, "; ".join(bad)))
                break
    # ANS (animal spawner)
    for trial in range(200):
        k = float(rnd.choice((1, 1, 2, 3, 4, 5, 6)))
        sf = rnd.choice((0.0, 0.0, 2000.0, 3150.0, f32(rnd.uniform(0, 40000))))
        kf = rnd.choice((0.0, f32(sf + 100.0), f32(rnd.uniform(0, 40000))))
        sc = rnd.choice((INF, INF, 0.0, 1500.5, f32(rnd.uniform(0, 30000))))
        kc = rnd.choice((INF, sc, f32(rnd.uniform(0, 30000))))
        if trial < 20:
            k, sf, kf, sc, kc = 1.0, 0.0, 0.0, INF, INF
        set_slots(AnsK=k, AnsSpawnFloor=sf, AnsKeepFloor=kf, AnsSpawnCap=sc, AnsKeepCap=kc)
        pmu = emu(main_base, im, [(cave_base, cave)])
        omu = emu(main_base, img)
        for r in (rnd.randrange(256) for _ in range(6)):
            regs, xm = rand_regs()
            suppress = rnd.random() < 0.3
            regs["RAX"] = (regs["RAX"] & ~1) | (1 if suppress else 0)
            xm[7] = fbits(float(r))
            xm[6] = fbits(neg1)
            fl = 0x202
            pg, px, _pf = run(pmu, main_base + ans_site, main_base + 0x2108C5, regs, xm, fl)
            og, ox, _of = run(omu, main_base + ans_site, main_base + 0x2108C5, regs, xm, fl)
            runs += 1
            s = f32(r * 20.0)
            e = f32(s * k)
            x7 = maxss(s, minss(maxss(e, sf), sc))
            x8 = maxss(f32(s + 100.0), minss(maxss(f32(e + 100.0), kf), kc))
            if suppress:
                x7 = x8 = neg1
            bad = [g for g in GPRS + ("RSP",) if pg[g] != og[g]]
            bad += ["xmm%d" % i for i in range(16) if i not in (0, 7, 8) and px[i] != ox[i]]
            if lo32(px[7]) != x7 or lo32(px[8]) != x8:
                bad.append("xmm7/xmm8 %g/%g, want %g/%g" % (lo32(px[7]), lo32(px[8]), x7, x8))
            if px[7] >> 32 != ox[7] >> 32 or px[8] >> 32 != ox[8] >> 32:
                bad.append("the upper lanes of xmm7/xmm8")
            if trial < 20 and (px[7] != ox[7] or px[8] != ox[8]):
                bad.append("the stock ANS slots do not give the game's bits")
            if bad:
                problems.append("ANS r=%d k=%g floors %g/%g caps %g/%g sup=%d: %s" % (
                    r, k, sf, kf, sc, kc, suppress, "; ".join(bad)))
                break
        if problems and problems[-1].startswith("ANS"):
            break
    print("4. emulation: %d runs (TRE r 0..255 with ZF both ways, ANS r 0..255, items, pieces, stand-ins; "
          "stock slots bit for bit the game)" % runs)

    # 5. census
    census(problems, args.broken)

    # 6. the guard against its port
    cases = guard_cases(rnd, 600)
    inp, outp = os.path.join(work, "guard_in.txt"), os.path.join(work, "guard_out.txt")
    write_cases(inp, cases)
    g = lib.OkamiPopInGuardTest
    g.argtypes, g.restype = [ctypes.c_char_p, ctypes.c_char_p], ctypes.c_int
    if g(inp.encode("mbcs"), outp.encode("mbcs")):
        problems.append("OkamiPopInGuardTest failed")
    else:
        lines = open(outp).read().splitlines()
        if len(lines) != len(cases):
            problems.append("the guard answered %d of %d cases" % (len(lines), len(cases)))
        kinds = [0, 0, 0]  # R_fit none, 0, in between
        for n, (c, ln) in enumerate(zip(cases, lines)):
            ref = pop_guard(c, args.broken)
            if ln != ref:
                problems.append("guard case %d: the DLL says %s, the port %s" % (n, ln, ref))
                break
            cap = float(ln.split(" | ")[1].split()[0])
            kinds[0 if cap >= INF else 1 if cap == 0.0 else 2] += 1
        print("6. the guard: %d cases agree with the port (R_fit: none %d, 0 %d, in between %d)" % (
            len(cases), kinds[0], kinds[1], kinds[2]))

    # 6b. the snapshot: when the watcher reads, and that it reads nothing else
    snapshot_check(problems, args.broken, lib, work, img, rva, one, rip_target, text)

    # 7. the room
    rc = src["roomc"]
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
    iat = {imp.address - pe.OPTIONAL_HEADER.ImageBase: (imp.name or b"").decode()
           for e in pe.DIRECTORY_ENTRY_IMPORT for imp in e.imports}
    reads = [  # (at, text starts with, the address it reaches)
        (0x494C5F, "movzx ebx, byte ptr", 0xB6B300),  # g_AreaVariant: the row
        (0x494C66, "lea rdx,", 0x6B3C90),  # "RHT"
        (0x494C73, "mov rcx, qword ptr", rva["kPopAreaDatRva"]),
        (0x20FE90, "mov rcx, qword ptr", rva["kPopAreaDatRva"]),  # ObjSpawner_AreaSetup
        (0x20FE97, "lea rdx,", 0x67A44C),  # "TRE"
        (0x49E5A7, "mov rcx, qword ptr", rva["kPopAreaBinRva"]),  # ItemObjMgr_AreaSetup
        (0x49E5AE, "lea rdx,", 0x6B3EF0),  # "ITS"
        (0x359B30, "lea rbp,", rva["kPopTypeRegRva"]),  # ObjFactory_Create's registry
        (0x359A05, "lea r8,", rva["kPopObjHeapRva"]), (0x359A46, "lea r8,", rva["kPopObjHeapRva"]),
        (0x359A87, "lea r8,", rva["kPopObjHeapRva"]), (0x359B64, "lea r8,", rva["kPopObjHeapRva"]),
        (0x359AEA, "lea r8,", 0x9C6C20),  # type 0: g_ObjHeap_Scroll, not g_ObjHeap
        (0x494E1C, "lea r8,", rva["kPopAreaHeapRva"]),  # the item heap, on g_AreaHeap
        (0x494E23, "lea rcx,", 0x9A9A00),
    ]
    for at, head, target in reads:
        j = one(at)
        if not text(j).startswith(head) or rip_target(j) != target:
            problems.append("room: main+%X (%s) does not reach %X" % (at, text(j), target))
    for at, tag in ((0x6B3C90, b"RHT\0"), (0x67A44C, b"TRE\0"), (0x6B3EF0, b"ITS\0")):
        if bytes(img[at:at + 4]) != tag:
            problems.append("room: main+%X is not %r" % (at, tag))
    exact = {
        0x494C7A: "call 0x1b1770", 0x20FEA1: "call 0x1b1770", 0x49E5B8: "call 0x1b1770",
        0x1B1770: "jmp 0x1b1900", 0x20FEBC: "cmp esi, 4",
        0x3599FE: "cmp eax, 0xf00", 0x359A11: "mov ecx, 0x1070", 0x359A3F: "cmp eax, 0xc00",
        0x359A52: "mov ecx, 0x10a0", 0x359A80: "cmp eax, 0xa00", 0x359A93: "mov ecx, 0x1200",
        0x359B4D: "cmp ecx, 0x%x" % rc["reg_count"],
        0x359B5F: "movzx ecx, word ptr [rbp + rbx*8 + 2]",
        0x359BAD: "mov dword ptr [rbx + 0xe6c], edi",
        0x494DA8: "imul edx, eax, 0xf30", 0x494DB4: "add edx, 0x30", 0x494DB1: "xor r8d, r8d",
        0x494DC7: "add edx, edx", 0x494DCC: "xor r8d, r8d", 0x494E44: "shl edx, 3",
        0x494E47: "xor r8d, r8d", 0x494E57: "mov edx, 0x201", 0x494E69: "mov edx, 0xf0a",
        0x494E19: "mov eax, dword ptr [rdi + 0x10]", 0x494E2A: "lea edx, [rax + rax*4]",
        0x211D66: "mov r8d, 0x10", 0x211D6E: "mov ecx, 0x120",
        0x3DF143: "mov r8d, 0x80", 0x3DF14B: "mov ecx, 0x610",
    }
    for at, want_t in exact.items():
        if text(one(at)) != want_t:
            problems.append("room: main+%X is %s, not %s" % (at, text(one(at)), want_t))
    if rc["item_cost"] != 0x1200 + 0x38:
        problems.append("room: kPopItemCost is not cItemObj's 0x1200 and its block")
    for at in (0x494E80, 0x494E93):
        j = one(at)
        if j.mnemonic != "mulss" or flt(rip_target(j)) != 1.5:
            problems.append("room: main+%X does not scale by 1.5" % at)
    imports = [  # the budgets come from the default heap; joints and parts free the last first
        (0x494DB7, "create@cHeap"), (0x494DCF, "create@cHeap"), (0x494E4A, "create@cHeap"),
        (0x35AF2A, "MemDefaultHeapPtr"), (0x35AF41, "_MemoryAlloc"),
        (0x211D52, "destroy@cDefiniteHeap"), (0x211D60, "_MemoryFree"),
        (0x211D73, "getNeedSize"), (0x211D79, "MemDefaultHeapPtr"), (0x211D8C, "_MemoryAlloc"),
        (0x3DF12F, "destroy@cDefiniteHeap"), (0x3DF13D, "_MemoryFree"),
        (0x3DF150, "getNeedSize"), (0x3DF156, "MemDefaultHeapPtr"), (0x3DF169, "_MemoryAlloc"),
    ]
    for at, name in imports:
        t = iat.get(rip_target(one(at)), "")
        if name not in t:
            problems.append("room: main+%X calls %s, not %s" % (at, t or "?", name))
    # Area_CreateObjLists after the hook: rdi is the row to the end, read at ten fields
    fields, a = set(), room_resume
    while a < 0x494F1A:
        j = one(a)
        _rd, wr = j.regs_access()
        if X.X86_REG_RDI in wr or X.X86_REG_EDI in wr or X.X86_REG_DI in wr:
            if text(j) != "pop rdi":
                problems.append("room: main+%X writes rdi (%s)" % (a, text(j)))
        for m in re.finditer(r"(\w+) ptr \[rdi(?: \+ (0x[0-9a-f]+|\d+))?\]", j.op_str):
            fields.add((int(m.group(2) or "0", 0), m.group(1)))
        a += j.size
    want_f = {(0x1C, "dword"), (0, "word"), (2, "word"), (4, "dword"), (8, "dword"),
              (0xC, "dword"), (0x10, "dword"), (0x14, "dword"), (0x18, "word"), (0x1A, "word")}
    if fields != want_f:
        problems.append("room: Area_CreateObjLists reads the row at %s" % sorted(fields))
    # getNeedSize itself (flower_kernel), run: the node sizes popRoomBytes takes
    fk = pefile.PE(os.path.join(GAME, "flower_kernel.dll"), fast_load=True)
    fk.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"]])
    gns = next(e.address for e in fk.DIRECTORY_ENTRY_EXPORT.symbols
               if e.name and b"getNeedSize@cDefiniteHeap" in e.name)
    fimg = fk.get_memory_mapped_image()
    fmu = Uc(UC_ARCH_X86, UC_MODE_64)
    fmu.mem_map(0, (len(fimg) + PAGE - 1) & ~(PAGE - 1), UC_PROT_ALL)
    fmu.mem_write(0, bytes(fimg))
    fmu.mem_map(STACK - 0x10000, 0x10000, UC_PROT_ALL)
    for size, align, node in ((0x120, 0x10, 0x140), (0x610, 0x80, 0x680)):
        for cnt in (1, 900, 800, rc["max_nodes"], math.trunc(rc["max_nodes"] * 1.5)):
            fmu.reg_write(U.UC_X86_REG_RSP, STACK - 0x1000)
            fmu.mem_write(STACK - 0x1000, struct.pack("<Q", 0xDEAD000))
            fmu.reg_write(U.UC_X86_REG_RCX, size)
            fmu.reg_write(U.UC_X86_REG_RDX, cnt)
            fmu.reg_write(U.UC_X86_REG_R8, align)
            fmu.emu_start(gns, 0xDEAD000, count=50)
            got_n = fmu.reg_read(U.UC_X86_REG_RAX) & 0xFFFFFFFF
            if got_n != node * cnt:
                problems.append("room: getNeedSize(%X, %d, %X) = %d, not %d" % (
                    size, cnt, align, got_n, node * cnt))
    # the stub
    got = stub_texts(len(sites) - 1, room_site, room_resume)
    want_room = ["mov edi, ebx", "shl rdi, 5", "add rdi, rax", "pushfq"]
    want_room += ["push %s" % r for r in ("rax", "rcx", "rdx", "r8", "r9", "r10", "r11")]
    want_room += ["sub rsp, 0x80"]
    want_room += ["movdqu xmmword ptr [rsp + 0x%x], xmm%d" % (0x20 + 16 * x, x) for x in range(6)]
    want_room += ["mov rcx, rdi", "call qword ptr [roomfn]", "mov rdi, rax"]
    want_room += ["movdqu xmm%d, xmmword ptr [rsp + 0x%x]" % (x, 0x20 + 16 * x) for x in range(6)]
    want_room += ["add rsp, 0x80"]
    want_room += ["pop %s" % r for r in ("r11", "r10", "r9", "r8", "rdx", "rcx", "rax")]
    want_room += ["popfq", "jmp back"]
    if got != want_room:
        problems.append("the room stub decodes to %s" % got)
    if struct.unpack_from("<Q", cave, 0x300)[0] != int(vals.get("roomfn", "0"), 16):
        problems.append("the room stub's pointer is not the DLL's popRoomRow")
    # ... run against the game's three instructions, with a stand-in callee
    rcave = bytearray(cave)
    struct.pack_into("<Q", rcave, 0x300, FAKE)
    callee = {}

    def on_callee(mu, _addr, _size, _ud):
        callee["rsp"] = mu.reg_read(U.UC_X86_REG_RSP)
        callee["rcx"] = mu.reg_read(U.UC_X86_REG_RCX)
        for r in ("RAX", "RCX", "RDX", "R8", "R9", "R10", "R11"):
            mu.reg_write(getattr(U, "UC_X86_REG_" + r), rnd.getrandbits(64))
        for x in range(6):
            mu.reg_write(xmm(x), rnd.getrandbits(128))
        mu.reg_write(U.UC_X86_REG_EFLAGS, 0x2 | rnd.choice((0, 0x1, 0x40, 0x80, 0x8C5)))
        mu.reg_write(U.UC_X86_REG_RAX, callee["rcx"] if callee["answer"] is None
                     else callee["answer"])

    writes = []
    room_runs = 0
    for trial in range(200):
        pmu = emu(main_base, im, [(cave_base, rcave), (FAKE, b"\xC3")])
        omu = emu(main_base, img)
        pmu.hook_add(UC_HOOK_CODE, on_callee,
                     begin=FAKE, end=FAKE)
        pmu.hook_add(UC_HOOK_MEM_WRITE, lambda mu, _a, addr, size, _v, _u: writes.append((addr, size)))
        regs, xm = rand_regs()
        fl = 0x202 | rnd.choice((0, 0x1, 0x40, 0x80, 0x8C5))
        callee.clear()
        callee["answer"] = None if trial % 2 == 0 else rnd.getrandbits(64)
        writes.clear()
        pg, px, pf = run(pmu, main_base + room_site, main_base + room_resume, regs, xm, fl)
        og, ox, of = run(omu, main_base + room_site, main_base + room_resume, regs, xm, fl)
        room_runs += 1
        bad = [g for g in GPRS + ("RSP",) if g != "RDI" and pg[g] != og[g]]
        bad += ["flag %X" % f for f in FLAGS if (pf ^ of) & f]
        bad += ["xmm%d" % i for i in range(16) if px[i] != ox[i]]
        want_rdi = og["RDI"] if callee.get("answer") is None else callee["answer"]
        if pg["RDI"] != want_rdi:
            bad.append("rdi %X, want %X" % (pg["RDI"], want_rdi))
        if "rsp" not in callee:
            bad.append("the callee was not called")
        else:
            if callee["rcx"] != og["RDI"]:
                bad.append("the callee got %X, not the row %X" % (callee["rcx"], og["RDI"]))
            if callee["rsp"] % 16 != 8:
                bad.append("the stack is not 16-aligned at the call (rsp %X)" % callee["rsp"])
        top = STACK - 0x1000
        if any(not (top - 0x100 <= a and a + n <= top) for a, n in writes):
            bad.append("writes outside the stub's stack")
        if bad:
            problems.append("room stub, %s callee: %s" % (
                "identity" if callee.get("answer") is None else "row-changing", "; ".join(bad)))
            break
    print("7. the room: main+%X, Area_CreateObjLists reads the row through rdi only, at the ten "
          "fields; 1.5x in 201/F0A; the factory's sizes, the registry (%d), TRE/ITS readers; "
          "the budgets on the default heap, joints and parts freed before they are made; "
          "getNeedSize run; the stub decoded and run %d times (every register but rdi and the "
          "flags as the game's, rdi the callee's answer, an aligned stack)" % (
              room_site, rc["reg_count"], room_runs))
    room_sizing(problems, args.broken, lib, work, path, img, rva, rc, rnd)

    for p in problems[:20]:
        print("   PROBLEM " + p)
    print("\n%s" % ("FAILED: %d problems" % len(problems) if problems else "pop-in verified"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
