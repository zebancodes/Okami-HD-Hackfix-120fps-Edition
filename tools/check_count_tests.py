#!/usr/bin/env python3
"""Check that count/count2/countlast rows followed by register tests are guarded.

    .venv/Scripts/python tools/check_count_tests.py [--check] [--break notyet]

When a `world_anims.h` `count` (or `count2`/`countlast`) row skips only the
memory store between stock ticks (or keeps a register step running), a later
`test`/`cmp` reading either the stepped register or the pre-step register still
sees the held/stepped value for N ticks. If that test gates a one-shot event
without changing state or gating the call, the event can repeat up to N times
per stock tick.

This checker scans every selected `count`, `count2`, and `countlast` row in
`docs/animation/world_anims.csv`:
  1. `mov [mem], reg`: tracks both the stored register (`new`) and, when a
     preceding `lea` computes it from a base register, the pre-step register
     (`old`). Follows straight-line instructions (and any `jne` equality chain)
     to any `test`/`cmp` reading a tracked register.
  2. `sub`/`add`/`dec`/`inc reg`: tracks the stepped register (across at most
     one continuation branch such as `jns`) to any non-zero immediate equality
     test (`cmp reg, imm` with `imm != 0` followed by `je`/`jne`).

Each discovered `(count_rva, test_rva)` passes if `test_rva` has a `notyet*` or
`hold` row, its guarded path calls a `callgate`, or `(count_rva, test_rva)` is
listed in `REVIEWED`. `--check` fails on any unguarded/unreviewed hit or any
stale `REVIEWED` entry.
"""
import argparse
import bisect
import csv
import os
import sys

from capstone import x86 as X

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_tracer as tr  # noqa: E402

DOCS = os.path.join(tr.ROOT, "docs", "animation")
WORLD_CSV = os.path.join(DOCS, "world_anims.csv")

REG_FAMILY = {}
for _fam in (
    ("rax", "eax", "ax", "al"),
    ("rbx", "ebx", "bx", "bl"),
    ("rcx", "ecx", "cx", "cl"),
    ("rdx", "edx", "dx", "dl"),
    ("rsi", "esi", "si", "sil"),
    ("rdi", "edi", "di", "dil"),
    ("rbp", "ebp", "bp", "bpl"),
    ("rsp", "esp", "sp", "spl"),
) + tuple(("r%d" % n, "r%dd" % n, "r%dw" % n, "r%db" % n) for n in range(8, 16)):
    for _r in _fam:
        REG_FAMILY[_r] = _fam[0]

NOT_YET_KINDS = ("notyet", "notyetneg", "notyetb", "notyett", "hold")
COUNT_KINDS = ("count", "countn", "count2", "countlast")
BREAK_NOTYET = {0x3FE1F2, 0x4022D2, 0x435013, 0x2F6BBE, 0x202180}

# Verified safe (count_rva, test_rva) pairs where the post-store test does not
# repeat a one-shot event on held ticks (either transitions state once, is
# idempotent, or compares against the unchanged old value).
REVIEWED = {
    (0x39C8C5, 0x39C8CC): "wp47 39C540: zero side sets +E34 = 3 once",
    (0x56FF02, 0x56FF09): "utb6 case 7: transition to next state once (+E3C = 0x1E)",
    (0x2F570B, 0x2F5711): "et72 2F5640: sets +1100 = 1 which gates re-entry; once",
    (0x2F6BB7, 0x2F6C89): "et74 2F6B60: cmp cx, 0x42 sets +E36 = 2 and returns; leaves state 1",
    (0x2F8806, 0x2F880D): "et92 2F86E0: zero side sets +E34 / +E36; leaves state",
    (0x2FDACF, 0x2FDAD6): "gtfe 2FD970: cmp cx, 0x32 sets +E36 = 2; once",
    (0x2FDE1C, 0x2FDE23): "gtfe 2FDDB0: test cx, cx sets +E34 = 1; once",
    (0x2F2A19, 0x2F2A1F): "et6b 2F29B2: test eax, eax advances +E34 += 1; once",
    (0x2F2DC7, 0x2F2DCD): "et6b 2F2C69: test eax, eax sets +E34; once",
    (0x2F2E62, 0x2F2E68): "et6b 2F2C69: two value setters (16A080) then vtable +0x80 call",
    (0x6074B0, 0x6074B3): "607360 page transition: compares old DL to 15, sets +4 = 1 once",
    (0x601F34, 0x601F38): "601D50 controller wait: threshold compare uses unchanged old CX",
    (0x50C41D, 0x50C420): "50C350 state 3: compares old DL to 15, sets +0 = 1 once",
    (0x50C4C8, 0x50C4CB): "50C350 state 2: compares old CL to 15 and discards calculated EAX",
    (0x2315E2, 0x231630): "utd7 231510: tests unchanged old CX and sets +E34 = 0x201 once",
    (0x2E2D60, 0x2E2D7E): "et07 2E2BE0: test cx, cx sets +E35 += 1; once",
    (0x392E3F, 0x392E5D): "wp1e 392D00: test cx, cx sets +E35 += 1; once",
    (0x375FC4, 0x375FCA): "vtca 375EB0: cmp al, 1 writes +D2C = 0 (idempotent)",
    (0x16E978, 0x16E985): "brush 16C7E0: resets idle gap on new point and sets flag8 (idempotent)",
}


def canon_reg(ins, reg_id):
    return REG_FAMILY.get(ins.reg_name(reg_id))


def tracked_from_step(insns, idx):
    """Return (kind_tag, {canon_reg: role}) for a count instruction, or (None, {})."""
    si = insns[idx]
    ops = si.operands
    if si.mnemonic == "mov" and len(ops) == 2 and ops[0].type == X.X86_OP_MEM and ops[1].type == X.X86_OP_REG:
        new_r = canon_reg(si, ops[1].reg)
        if not new_r:
            return None, {}
        tracked = {new_r: "new"}
        for prev in reversed(insns[max(0, idx - 3):idx]):
            pops = prev.operands
            if prev.mnemonic == "lea" and len(pops) == 2 and pops[0].type == X.X86_OP_REG:
                if canon_reg(prev, pops[0].reg) == new_r and pops[1].type == X.X86_OP_MEM:
                    base = pops[1].mem.base
                    if base and not pops[1].mem.index and base not in (X.X86_REG_RIP, X.X86_REG_RSP):
                        old_r = canon_reg(prev, base)
                        if old_r and old_r != new_r:
                            tracked[old_r] = "old"
                break
            if prev.mnemonic in ("add", "sub", "inc", "dec") and pops and pops[0].type == X.X86_OP_REG:
                if canon_reg(prev, pops[0].reg) == new_r:
                    break
        return "store", tracked

    if si.mnemonic in ("sub", "add", "dec", "inc") and ops and ops[0].type == X.X86_OP_REG:
        step_r = canon_reg(si, ops[0].reg)
        if step_r:
            return "reg", {step_r: "step"}
    return None, {}


def index_map(insns):
    return {i.address: idx for idx, i in enumerate(insns)}


def find_tests(insns, by_addr, idx):
    """Yield (test_idx, test_ins, role) for post-store tests of a count row."""
    mode, tracked = tracked_from_step(insns, idx)
    if not mode:
        return

    found = []

    def follow_jne_chain(test_idx, live, hops=8):
        cur_idx = test_idx
        for _ in range(hops):
            if cur_idx + 1 >= len(insns):
                break
            br = insns[cur_idx + 1]
            if br.mnemonic != "jne" or not br.operands or br.operands[0].type != X.X86_OP_IMM:
                break
            tidx = by_addr.get(br.operands[0].imm)
            if tidx is None:
                break
            ti = insns[tidx]
            if ti.mnemonic not in ("test", "cmp"):
                break
            used = [canon_reg(ti, op.reg) for op in ti.operands if op.type == X.X86_OP_REG]
            hit_r = next((r for r in used if r in live), None)
            if not hit_r:
                break
            found.append((tidx, ti, live[hit_r]))
            cur_idx = tidx

    def scan(start_idx, live_map, hops_left):
        live = dict(live_map)
        for j in range(start_idx, min(len(insns), start_idx + 20)):
            nxt = insns[j]
            if nxt.mnemonic in ("call", "ret"):
                break
            if nxt.mnemonic in ("test", "cmp"):
                used = [canon_reg(nxt, op.reg) for op in nxt.operands if op.type == X.X86_OP_REG]
                hit_r = next((r for r in used if r in live), None)
                if hit_r:
                    if mode == "store":
                        found.append((j, nxt, live[hit_r]))
                        follow_jne_chain(j, live)
                        break
                    # Register-step shape (`sub ax, 1` before `mov [mem], ax`):
                    # only check non-zero immediate equality tests (`cmp reg, imm != 0; je/jne`).
                    ops = nxt.operands
                    if (
                        nxt.mnemonic == "cmp"
                        and len(ops) == 2
                        and ops[0].type == X.X86_OP_REG
                        and canon_reg(nxt, ops[0].reg) in live
                        and ops[1].type == X.X86_OP_IMM
                        and ops[1].imm != 0
                        and j + 1 < len(insns)
                        and insns[j + 1].mnemonic in ("je", "jne")
                    ):
                        found.append((j, nxt, live[hit_r]))
                        break
            if nxt.mnemonic == "jmp" or nxt.mnemonic.startswith("j"):
                if mode == "reg" and hops_left > 0 and nxt.operands and nxt.operands[0].type == X.X86_OP_IMM:
                    tidx = by_addr.get(nxt.operands[0].imm)
                    if tidx is not None:
                        scan(tidx, live, hops_left - 1)
                break
            _rd, wr = nxt.regs_access()
            for w in wr:
                live.pop(canon_reg(nxt, w), None)
            if not live:
                break

    scan(idx + 1, tracked, 1 if mode == "reg" else 0)
    seen = set()
    for tidx, ti, role in found:
        if ti.address not in seen:
            seen.add(ti.address)
            yield tidx, ti, role


def has_callgate_on_guarded_side(insns, by_addr, test_idx, callgates, max_steps=25):
    """True if the equality/guarded branch after `test_idx` reaches a callgate."""
    if test_idx + 1 >= len(insns):
        return False
    br = insns[test_idx + 1]
    if br.mnemonic not in ("je", "jne") or not br.operands or br.operands[0].type != X.X86_OP_IMM:
        return False
    if br.mnemonic == "je":
        start = by_addr.get(br.operands[0].imm)
    else:
        start = test_idx + 2
    if start is None:
        return False

    work = [(start, 0)]
    visited = set()
    while work:
        cur, depth = work.pop()
        if cur in visited or cur >= len(insns) or depth > max_steps:
            continue
        visited.add(cur)
        ins = insns[cur]
        if ins.mnemonic == "call":
            if ins.address in callgates:
                return True
            continue
        if ins.mnemonic in ("ret", "retf"):
            continue
        if ins.mnemonic == "jmp":
            if ins.operands and ins.operands[0].type == X.X86_OP_IMM:
                tidx = by_addr.get(ins.operands[0].imm)
                if tidx is not None:
                    work.append((tidx, depth + 1))
            continue
        if ins.mnemonic.startswith("j"):
            work.append((cur + 1, depth + 1))
            if ins.operands and ins.operands[0].type == X.X86_OP_IMM:
                tidx = by_addr.get(ins.operands[0].imm)
                if tidx is not None:
                    work.append((tidx, depth + 1))
            continue
        work.append((cur + 1, depth + 1))
    return False


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true",
                    help="fail if any post-store register test is ungated and unreviewed, or if REVIEWED is stale")
    ap.add_argument("--break", dest="brk", choices=("notyet",),
                    help="fault injection: drop the Review 2.1 notyet rows so --check must fail")
    args = ap.parse_args()

    with open(WORLD_CSV, encoding="utf-8") as fh:
        selected = [r for r in csv.DictReader(fh) if r["status"] == "selected"]

    notyets = {int(r["site"], 16) for r in selected if r["kind"] in NOT_YET_KINDS}
    if args.brk == "notyet":
        notyets -= BREAK_NOTYET
    callgates = {int(r["site"], 16) for r in selected if r["kind"] == "callgate"}
    counts = [r for r in selected if r["kind"] in COUNT_KINDS]

    img, secs, begins, _sha = tr.load_image()
    begins = sorted(begins)
    lo, hi = secs[".text"]
    starts, _targets, _switch, _tables = tr.global_pass(img, lo, hi)
    dec = tr.Decoder(img, starts)

    fn_cache = {}
    hits = []
    seen_pairs = set()
    for row in counts:
        rva = int(row["site"], 16)
        fi = bisect.bisect_right(begins, rva) - 1
        fn_lo = begins[fi]
        fn_hi = begins[fi + 1] if fi + 1 < len(begins) else hi
        if fn_lo not in fn_cache:
            insns = dec.run(fn_lo, fn_hi - 1)
            fn_cache[fn_lo] = (insns, index_map(insns))
        insns, by_addr = fn_cache[fn_lo]
        idx = by_addr.get(rva)
        if idx is None:
            continue
        for tidx, ti, role in find_tests(insns, by_addr, idx):
            pair = (rva, ti.address)
            seen_pairs.add(pair)
            if ti.address in notyets:
                status = "notyet"
            elif has_callgate_on_guarded_side(insns, by_addr, tidx, callgates):
                status = "callgate"
            elif pair in REVIEWED:
                status = "reviewed"
            else:
                status = "OPEN"
            hits.append((status, rva, fn_lo, ti.address, f"{ti.mnemonic} {ti.op_str}", role))

    open_hits = [h for h in hits if h[0] == "OPEN"]
    stale = sorted(set(REVIEWED) - seen_pairs)
    for status, crva, fn, trva, tins, role in hits:
        if status == "OPEN" or not args.check:
            print(f"  {status:8s} count {crva:06X} (fn {fn:06X}) -> {trva:06X} {tins:20s} ({role})")
    for crva, trva in stale:
        print(f"  STALE    ({crva:06X}, {trva:06X}): no longer observed")

    n_notyet = sum(1 for h in hits if h[0] == "notyet")
    n_callgate = sum(1 for h in hits if h[0] == "callgate")
    n_rev = sum(1 for h in hits if h[0] == "reviewed")
    print(f"count tests: {len(hits)} hits ({n_notyet} notyet, {n_callgate} callgate, {n_rev} reviewed, {len(open_hits)} open, {len(stale)} stale)")

    if args.check and (open_hits or stale):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
