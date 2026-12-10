#!/usr/bin/env python
"""Run the shared power helper and representative world-animation stubs in Unicorn."""

import argparse
import hashlib
import math
from pathlib import Path
import random
import struct

import pefile

import verify_world_anims as wa
from verify_world_anims import BASE, POOL, f32, fbits, vmt


EXPONENTS = (1.0, 0.5, 0.25, 0.125, 30 / 144, 30 / 165, 30 / 90, 30 / 73, 0.03, 0.777, 0.999)
BASES = (0.0, -0.0, -1.5, float("nan"), float("inf"), 1e-38, 1e-6, 0.01,
         0.25, 0.5, 0.70710677, 0.85, 0.95, 0.999, 1.0, 1.4142135, 10.0, 1e10)
REL_TOL = 2e-6
LOW = 0xFFFFFFFF


def make_pool(hdr, broken):
    pool = wa.relocated_pool(hdr, BASE, POOL)
    struct.pack_into("<ff", pool, hdr["zero"], 1e30 if broken else 0.0, 1.0)
    wa.write_fixed_cadence(pool, hdr, 1, 0)
    for g in range(hdr["groups"]):
        struct.pack_into("<f", pool, hdr["stride"] * g + 4, 1.0)
        struct.pack_into("<I", pool, hdr["intn"] + 4 * g, 1)
    return pool


def set_low(st, reg, value):
    st["xmm"][reg] = (st["xmm"][reg] & ~LOW) | fbits(value)


def check_registers(emu, st, end, scratch, changed, label, problems, clobber_rax=False):
    want = {reg: st[reg] for reg in vmt.GPR_NAMES if reg != "rax" or not clobber_rax}
    want.update({"xmm%d" % i: bits for i, bits in enumerate(st["xmm"]) if i not in scratch})
    want["exit"] = end
    got = vmt.snapshot(emu, scratch, True)
    for i in changed:
        key = "xmm%d" % i
        got[key] >>= 32
        want[key] >>= 32
    diff = [key for key in want if want[key] != got[key]]
    if diff:
        problems.append("%s: register, upper lane or exit changed (%s)" % (label, ", ".join(diff)))


def relative_error(got, want, label, problems):
    err = abs(got - want) / abs(want)
    if not err < REL_TOL:
        problems.append("%s: got %.9g, want %.9g (relative error %.3g)" % (label, got, want, err))
    return err


def check_helper(hdr, pool, rnd, problems):
    emu = vmt.Emu(b"", pool)
    emu.map_page((BASE + wa.FC) & ~(vmt.PAGE - 1))
    entry = POOL + hdr["pow_helper"]
    runs, worst = 0, 0.0
    for alignment in (0, 8):
        for s in map(f32, EXPONENTS):
            for x in map(f32, BASES):
                st = vmt.random_state(rnd)
                st["xmm"] = [rnd.getrandbits(128) for _ in range(16)]
                set_low(st, 0, x)
                st["rax"] = (rnd.getrandbits(32) << 32) | fbits(s)
                st["rsp"] = vmt.STACK_TOP - 0x2000 + alignment
                vmt.load_state(emu, st, 0)
                emu.mu.mem_write(st["rsp"], struct.pack("<Q", vmt.SENTINEL))
                emu.set_reg("mxcsr", 0x1F80)  # masked exceptions, round to nearest, gradual underflow
                emu.exit = None
                emu.written.clear()
                emu.mu.emu_start(entry, 0, count=256)
                runs += 1
                label = "helper x=%.9g s=%.9g rsp%%16=%d" % (x, s, alignment)
                st["rsp"] += 8  # the expected effect of ret
                check_registers(emu, st, vmt.SENTINEL, set(), {0}, label, problems, clobber_rax=True)
                if vmt.game_writes(emu):
                    problems.append("%s: wrote outside stack scratch" % label)
                got = emu.xmm_low(0)
                if s in (1.0, 0.5, 0.25) or not (math.isfinite(x) and x > 0.0):
                    exact = wa.root_ref(x, int(1.0 / s)) if s in (1.0, 0.5, 0.25) else x
                    if emu.mu.reg_read(vmt.XMMS[0]) & LOW != fbits(exact):
                        problems.append("%s: got %08x, want %08x" % (label, fbits(got), fbits(exact)))
                if math.isfinite(x) and x > 0.0:
                    worst = max(worst, relative_error(got, x ** s, label, problems))
    return runs, worst


def blend(k, s):
    return -math.expm1(s * math.log1p(-k))


def check_stubs(hdr, pool, rnd, problems):
    # The original main.dll provides the surrounding code and the source
    # constant for srcroot. Each check ends when the patched path rejoins it.
    raw = (Path(wa.GAME) / "main.dll").read_bytes()
    if hashlib.sha1(raw).hexdigest() != hdr["sha"]:
        raise ValueError("main.dll is not the binary the header describes")
    img = bytearray(pefile.PE(data=raw, fast_load=True).get_memory_mapped_image())
    patched = bytearray(img)
    for rva, data in wa.patched_bytes(hdr, BASE, POOL):
        patched[rva:rva + len(data)] = data
    rows = {row[0]: row for row in hdr["sites"]}
    cases = ((0x194D05, "root"), (0x1BA9D1, "root"), (0x2D7A70, "blendr"),
             (0x24ECCC, "srcblend"), (0x204F55, "srcroot"), (0x482D3F, "callblend"),
             (0x54F665, "dstn"))
    runs, worst = 0, 0.0
    for site, name in cases:
        _, kind, group, index, temp, _, probe, _ = rows[site]
        if wa.KIND[kind] != name:
            raise ValueError("site %X is no longer %s" % (site, name))
        scratch = {temp} if temp != 0xFF else set()
        if name == "callblend":
            lo, _, target = hdr["calls"][index]
            end = BASE + target
            scratch = {4, 5}
        else:
            lo, _, _, size = hdr["windows"][index]
            end = BASE + lo + size

        for s in map(f32, (30 / 144, 30 / 165)):
            data = bytearray(pool)
            struct.pack_into("<f", data, hdr["stride"] * group + 4, s)
            emu = vmt.Emu(patched, data)
            wa.zero_pages(emu, wa.OBJ, 2 * vmt.PAGE)
            st = vmt.random_state(rnd)
            st["rax"], st["rbx"] = wa.OBJ, wa.OBJ + vmt.PAGE
            label = "%s main+%X s=%.9g skip=0" % (name, site, s)
            store = None
            if site == 0x194D05:   # movss xmm0, [rax+1f4]
                emu.wf(st["rax"] + 0x1F4, 0.75)
                expected = {0: 0.75 ** s}
            elif site == 0x1BA9D1:  # addss xmm0, [rbx+78]; movaps xmm2, xmm0
                set_low(st, 0, 0.5)
                emu.wf(st["rbx"] + 0x78, 0.25)
                expected = {0: 0.75, 2: 0.75 ** s}
            elif name == "blendr":  # addss xmm8, xmm6
                set_low(st, 8, 0.25)
                set_low(st, 6, 0.25)
                expected = {8: blend(0.5, s)}
            elif name == "srcblend":  # mulss xmm1, xmm2; addss xmm1, xmm0
                set_low(st, 0, 0.0)
                set_low(st, 1, 0.75)
                set_low(st, 2, 0.5)
                expected = {1: 0.75 * blend(0.5, s)}
            elif name == "srcroot":  # mulss xmm0, [rip+disp32]
                set_low(st, 0, 0.75)
                disp = struct.unpack_from("<i", img, site + 4)[0]
                k = struct.unpack_from("<f", img, site + 8 + disp)[0]
                expected = {0: 0.75 * k ** s}
            elif name == "callblend":
                set_low(st, 2, 0.5)
                set_low(st, 3, 0.75)
                expected = {2: blend(0.5, s), 3: 0.75 * s}
            else:  # dstn: addss xmm0, xmm0; store the scaled result
                set_low(st, 0, 0.25)
                expected = {0: 0.5 / s}
                store = st["rax"] + 0xEC8

            def stop(e):
                e.exit = end
                e.mu.emu_stop()

            vmt.load_state(emu, st, 0)
            emu.set_reg("mxcsr", 0x1F80)
            emu.pre[end] = stop
            emu.mu.emu_start(BASE + lo, 0, count=256)
            runs += 1
            if site == 0x194D05:
                st["xmm"][0] = 0  # movss from memory clears the upper lanes
            if site == 0x1BA9D1:
                st["xmm"][2] = st["xmm"][0]  # movaps copies all lanes
            if name == "callblend":
                st["rsp"] -= 8
                store = st["rsp"]
                if bytes(emu.mu.mem_read(store, 8)) != struct.pack("<Q", BASE + lo + 5):
                    problems.append("%s: call return address changed" % label)
            check_registers(emu, st, end, scratch, expected, label, problems)
            writes = set() if store is None else set(range(store, store + (8 if name == "callblend" else 4)))
            if vmt.game_writes(emu) != writes:
                problems.append("%s: unexpected game writes" % label)
            if name == "dstn":
                worst = max(worst, relative_error(emu.rf(store), expected[0], label + " store", problems))
            for reg, want in expected.items():
                worst = max(worst, relative_error(emu.xmm_low(reg), want,
                                                  "%s xmm%d" % (label, reg), problems))
            if bytes(emu.mu.mem_read(POOL + hdr["probe_off"] + 4 * probe, 4)) != b"\x01\0\0\0":
                problems.append("%s: stub did not count exactly one pass" % label)
    return runs, worst


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dll", type=Path, help="also check that the built DLL contains the generated code")
    ap.add_argument("--break", dest="broken", choices=("pow",))
    args = ap.parse_args()
    hdr = wa.parse_header()
    if hdr["pow_helper"] != hdr["code_off"]:
        ap.error("the power helper must be at the start of the code pool")
    if args.dll and hdr["code"] not in args.dll.read_bytes():
        ap.error("the DLL does not contain the header's world animation code")
    problems = []
    rnd = random.Random(127)
    pool = make_pool(hdr, args.broken)
    helper_runs, helper_worst = check_helper(hdr, pool, rnd, problems)
    stub_runs, stub_worst = check_stubs(hdr, pool, rnd, problems)
    print("pow helper: %d runs at both stack alignments, max relative error %.3g" % (helper_runs, helper_worst))
    print("live stubs: %d runs with skip=0, max relative error %.3g" % (stub_runs, stub_worst))
    for issue in problems[:12]:
        print("   PROBLEM " + issue)
    print("FAILED: %d problems" % len(problems) if problems else "all checks passed")
    return 1 if problems else 0


if __name__ == "__main__":
    raise SystemExit(main())
