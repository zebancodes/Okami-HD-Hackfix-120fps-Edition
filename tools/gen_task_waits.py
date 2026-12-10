#!/usr/bin/env python3
"""Generate the task waits' stock length.

A scripted task yields with main+4567C0(task, n); cTaskManager::step counts
the task's countdown (+12, a word) down by one a tick and wakes it at 0. So a
pause of n ticks lasts n / fps seconds: a quarter of stock's at 120, and a
loop that yields with wait(1) runs four passes per stock tick.

tools/survey_task_waits.py sorts every call of the wait and describes the loop
around each one on a cycle (tools/task_wait_loops.py). This converts:

  pause   a constant length above one, on no cycle: a straight-line pause
          between two lines or two camera cuts;
  data    a length read from data or made from a loop's pass count, each read
          by hand (DATA_REVIEWED): in stock ticks, like the constants;
  loop    a wait on a cycle whose innermost loop steps state from one pass to
          the next (task_wait_loops: a read-modify-write, a carried float, a
          pass counter; or a call of a reviewed stepping callee), with
          nothing in the loop or below it that reads the pad, reads a rate
          global or is already patched, except below a callee read by hand
          (CALLEES_REVIEWED). Its wait(1) is paced (below): one pass a stock
          tick, stock's steps at stock's cadence. A constant pause in such a
          loop, or in a poll, is converted as a pause unless the loop reads a
          rate global or reaches patched code (the pad does not matter to a
          pause: stock checks the pad no more often).

Each such call's rel32 is retargeted at one of two entries of a shared stub
that tags the task: it sets the byte at +14 of the task's entry (cTaskEntry,
0x70 bytes, a hole between the countdown at +12 and the handler at +18 that
nothing reads; cTaskManager's init zeroes it) and jumps on to the wait with
the length, every register and the return address as it found them. The
pause entry counts the pauses and their stock ticks, the loop entry the
passes, for the log.

cTaskManager::step's countdown (4566C6: add word [+12], 0xFFFF; wake at 0)
becomes a gate: a tagged task's countdown steps only on a tick the pool's skip
byte is 0 (a stock tick: at a fixed rate one tick in N, under VariableDt the
tick a stock pulse lands), and holds otherwise, neither stepping nor waking.
An untagged task steps every tick, and so does any task with its kill flag
(+20) set, so that KillAllAndRun's countdown of 1 wakes it in the same run. A
task the gate wakes loses its tag. A task restarted on its entry (state 2:
the step's call of the fiber setup at 45668E, retargeted) loses it too, so a
stale tag cannot pace a new task's waits. With the skip byte 0 on every tick
(N = 1, the fix off or muted) the gate is the original countdown.

The skip latch. The event camera sequencer (4A0900, in CALLEES_REVIEWED)
checks the skip button through main+13A7D0, which arms on the button's press
edge: a word the pad sets for one tick (main+B6B0D0..DF). A loop paced to one
pass a stock tick would see a press only if it fell on its tick. So the task
manager's call in flower_tick (4B6652, after the pad update at 4B6639 and
before any task runs) is retargeted at a stub that accumulates the press
words since the last stock tick, and main+13A7D0's two reads of them (a lea
for the LargeBitElement it builds, a mov of the upper word) become windows
that OR the accumulated words in. The accumulator starts over on the tick
after a stock tick, so a reader once a stock tick sees every press once; with
the skip byte 0 on every tick it holds only the live words and the reads are
the originals. When the skip check disarms (its armed byte main+7E6010 falls),
the presses before that tick are forgotten, so the press that skipped cannot
arm it again.

Not converted, and why (task_waits.csv has every call):
  a poll's wait(1)  looks right at any rate; converted, it would miss a state
          that lasts less than a stock tick;
  wait(1) on no cycle  a one-tick yield;
  a loop with pad, rate or patched evidence outside the reviewed callees: a
          loop that must see every tick's input, or whose work below is
          already in real time.

    .venv/Scripts/python tools/gen_task_waits.py
    -> src/task_waits.h
"""
import collections
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_tracer as tr  # noqa: E402
import gen_integer_skips as gis  # noqa: E402
import survey_task_waits as stw  # noqa: E402
import task_wait_loops as twl  # noqa: E402

ROOT = tr.ROOT
OUT_H = os.path.join(ROOT, "src", "task_waits.h")
AUDITED_MAIN_SHA1 = "703d292ab2cb50cc9e237e44722dec51d956b79c"
WAIT = stw.WAIT
TASK_MANAGER = 0x456530
TICK_CALL = 0x4B6652          # flower_tick: call cTaskManager's per-tick run
STEP_GATE = 0x4566C6          # cTaskManager::step, state 1: the countdown
STEP_GATE_LEN = 11            # mov eax, 0xFFFF / add word [rbx+12], ax / jne 456703
STEP_HOLD = 0x456703          # the step's common tail: still waiting
STEP_WAKE = 0x4566D1          # the step's wake path
STEP_GATE_BYTES = bytes.fromhex("B8FFFF0000" "66014312" "7532")
START_CALL = 0x45668E         # cTaskManager::step, state 2: call the fiber setup
FIBER_SETUP = 0x4560E0
TAG = 0x14                    # cTaskEntry +14: the pace tag (an unused hole)
KILL = 0x20                   # cTaskEntry +20: kill requested
PRESS_LO, PRESS_HI = 0xB6B0D0, 0xB6B0D8
SKIP_STATE = 0x7E6010         # main+13A7D0's state: [0] armed
SKIP_READS = {0x13A841: "lea r8, [rip + press]", 0x13A853: "mov rax, qword ptr [rip + press + 8]"}

# Callees read by hand. A loop's pad, rate and patched evidence found only
# below one of these is waived; "steps" marks a callee whose call is itself
# per-pass work (the loop then steps even with no evidence of its own).
CALLEES_REVIEWED = {
    0x4A0900: ("steps", "the event camera sequencer, called once a pass with a cut list: it counts "
               "the cut's frames (+8) and at the list's frames starts sounds (19C850), effects "
               "(2E0020, 2DFE60) and the next camera path, so at 120 all of them came 4x early "
               "against the path (F6 plays paths at stock speed). Its rate and patched evidence "
               "is the path player's first step when a cut starts a path (4763F0, F6's own "
               "site); its pad read is the skip check 13A7D0, which the skip latch keeps whole "
               "at one pass a stock tick; the stick reads below 481A10 set the path up once"),
    0x43B0E0: ("steps", "a four-mode sequencer over main+B4DFD8 (save/load, loading screen): "
               "case 1 counts main+B4DFD9 down from 7 a call before it moves on; its other "
               "states poll"),
    0x487E30: ("", "starts one of an actor's motions by index (4B9B70, which reads the mode "
               "multipliers to set the motion up); the motion then plays on the actor's own "
               "update. Called once a pass, it only chooses the next motion"),
    0x3E2A90: ("", "sets up a HUD message; the 60 fps flag it reads doubles the message's own "
               "duration, a count the HUD keeps; the loop's waits are the script's rhythm"),
    0x44A160: ("", "starts a BGM track (main+B4DFF0); the patched instruction 17 calls below "
               "(the phase step at 1D601) is in the sound library's stream setup, which runs "
               "once a start. The loops that call it do so once, when a state is reached"),
    0x439D60: ("", "starts a scene fade: stamps the frame counter into +0x2C (frame_clocks.csv: "
               "a stamp, stored and never subtracted) and sets flags; called once, as the "
               "loop ends"),
}

# Lengths that are not constants to the survey, each read in the code
# (tools/ghidra_lines.py). value: the length if the code fixes it on its path.
DATA_REVIEWED = {
    0x492A28: (None, "4927F0's event step: wait(entry[+0x10]), a u16 of the event's cut table, "
               "in ticks as the constants beside it"),
    0x4A9493: (None, "4A9470: wait([+0x20]), the event entry's delay before it starts a camera "
               "path (481A10)"),
    0x4CA383: (60, "lea edx, [rdi + 0x3B] under cmp edi, 1 / jne: wait(60)"),
    0x4E5FBA: (10, "lea edx, [rbx + 10] after the countdown loop that leaves rbx 0: wait(10)"),
    0x4EC6CD: (10, "lea edx, [r + 10] with r zero on the path: wait(10)"),
    0x4F7DA0: (5, "lea edx, [r + 5] with r zero on the path: wait(5)"),
    0x5110B3: (None, "wait(byte [[B71B50] + 0x41]): the mini-game's own delay in ticks"),
    0x5136A3: (None, "wait(byte [[B71B50] + 0x41]), as 5110B3"),
    0x54F1A3: (45, "lea edx, [r + 0x2D] with r zero on the path: wait(45)"),
    0x5B60F3: (None, "wait(len - 30), len a u16 of the event's table (+0xD0 entry, +4): the part "
               "of a timed stretch before its last 30 ticks, which a loop then runs"),
    0x5B6358: (None, "wait(len - 30), as 5B60F3"),
    0x5B65CA: (None, "wait(len - 30), as 5B60F3"),
    0x5B68C4: (None, "wait(len - 30), as 5B60F3"),
    0x615D0C: (60, "lea edx, [r + 0x3C] with r zero on the path: wait(60)"),
    0x62A60C: (90, "lea edx, [r + 0x5A] with r zero on the path: wait(90)"),
    0x4D6E61: (None, "wait(10 - k), k the passes of the poll before it (4D6D40, a loop this "
               "converts): the rest of a 10-tick minimum"),
    0x5021B4: (None, "wait(60 - k), k the passes of the poll before it (50217F, converted): the "
               "rest of a 60-tick minimum"),
    0x54BE87: (None, "wait(10 - k), k the passes of the poll before it (54BD10, converted)"),
}
# data rows left alone: a one-tick yield the survey could not fold
DATA_LEFT = {
    0x51C26A: "lea edx, [r + 1] with r zero on the path: a straight-line wait(1)",
    0x54F92D: "lea edx, [r + 1] with r zero: a wait(1) in a poll (54F880's loop steps, but "
              "through 2DA3D0 and 481570 it reaches patched code)",
}

# Loops the rule selects that stay per tick, and why.
LOOPS_EXCLUDED = {}

# world_anims.h rows written for a loop this paces (kind dstn, x N): their
# windows are not evidence against the loop, they need it paced.
PACED_ROWS = {
    0x54F665: "54EDC0's first walk loop (wait 54F698): a walker's step x N",
    0x54F9D7: "54EDC0's second walk loop (wait 54FA0A): a walker's step x N",
}


def paced_windows():
    """[(start, end)] of the world windows that hold a PACED_ROWS site"""
    import verify_world_anims as vwa
    hdr = vwa.parse_header()
    return [(rva, rva + n) for rva, _stub, _orig, n in hdr["windows"]
            if any(rva <= p < rva + n for p in PACED_ROWS)]


_PACED = None


def paced_evidence(e):
    global _PACED
    if _PACED is None:
        _PACED = paced_windows()
    p = e.split()
    if len(p) < 3 or p[0] != "direct" or "world_anims.h" not in e:
        return False
    a = int(p[1], 16)
    return any(lo <= a < hi for lo, hi in _PACED)

# pool: [0] the skip byte (0: a stock tick, the countdowns step; 1: hold),
# [1] the skip check's armed byte at the last tick, [2] the skip byte at the
# last tick, [4] pauses tagged, [8] stock ticks they asked for, [0xC] loop
# passes tagged, [0x10] ticks a tagged countdown was held, [0x20] the press
# words accumulated since the last stock tick (16 bytes), [0x70] the lea
# window's copy of the press words; code from 0x80
SKIP_OFFSET, ARMED_OFFSET, LAST_SKIP_OFFSET = 0, 1, 2
PAUSES_OFFSET, TICKS_OFFSET, LOOPS_OFFSET, HELD_OFFSET = 4, 8, 0xC, 0x10
ACC_OFFSET, SCRATCH_OFFSET = 0x20, 0x70
CODE_OFFSET = 0x80
ENTRY_PAUSE, ENTRY_LOOP = 0, 1


def unwaived(evidence):
    if not evidence:
        return set()
    items = [e for e in evidence.split(" | ") if not paced_evidence(e)]
    return {s for s in twl.sources(items) if s not in CALLEES_REVIEWED}


def decide(r):
    """(entry, why) for a call this converts, or (None, why)"""
    at = int(r["site"], 16)
    if r["cls"] == "timed" and not r["loop"]:
        return ENTRY_PAUSE, "pause"
    if r["cls"] == "data":
        if at in DATA_REVIEWED:
            if r["loop"] and (unwaived(r["rate"]) or unwaived(r["patched"])):
                return None, "data pause in a loop with rate or patched evidence"
            return ENTRY_PAUSE, "data"
        return None, "data: " + DATA_LEFT.get(at, "NOT REVIEWED")
    if not r["loop"]:
        return None, "one-tick yield"
    if at in LOOPS_EXCLUDED:
        return None, "excluded: " + LOOPS_EXCLUDED[at]
    rate, pat, pad = unwaived(r["rate"]), unwaived(r["patched"]), unwaived(r["pad"])
    if r["cls"] == "timed":
        if rate or pat:
            return None, "pause in a loop with rate or patched evidence"
        return ENTRY_PAUSE, "pause in a loop"
    calls = {int(c, 16) for c in r["calls"].split()} if r["calls"] else set()
    steps = bool(r["steps"]) or any(CALLEES_REVIEWED.get(c, ("",))[0] == "steps" for c in calls)
    if not steps:
        return None, "poll"
    if pad or rate or pat:
        return None, "steps, with %s evidence" % "/".join(
            k for k, v in (("pad", pad), ("rate", rate), ("patched", pat)) if v)
    return ENTRY_LOOP, "loop"


def select(rows):
    return [(r, e, why) for r in rows for e, why in [decide(r)] if e is not None]


def emit_stubs(pool):
    """the wait's two entries, the restart stub, the step's gate, the tick
    stub, the skip check's two windows: {name: pool offset}"""
    at = {}
    # -- pause entry: tag the task, count, on to the wait --------------------
    # every register, the flags and the return address as it found them
    at["pause"] = pool.here()
    pool.emit(b"\xC6\x41" + bytes([TAG]) + b"\x01")             # mov byte [rcx + 14], 1
    pool.emit(b"\x9C")                                           # pushfq
    pool.pool_rel32(b"\xF0\xFF\x05", PAUSES_OFFSET)              # lock inc dword [pauses]
    pool.pool_rel32(b"\xF0\x01\x15", TICKS_OFFSET)               # lock add [ticks], edx
    pool.emit(b"\x9D")                                           # popfq
    pool.game_rel32(b"\xE9", WAIT)                               # jmp wait
    # -- loop entry: the same, counted as a pass ---------------------------
    at["loop"] = pool.here()
    pool.emit(b"\xC6\x41" + bytes([TAG]) + b"\x01")             # mov byte [rcx + 14], 1
    pool.emit(b"\x9C")                                           # pushfq
    pool.pool_rel32(b"\xF0\xFF\x05", LOOPS_OFFSET)               # lock inc dword [loops]
    pool.emit(b"\x9D")                                           # popfq
    pool.game_rel32(b"\xE9", WAIT)                               # jmp wait
    # -- restart: the step's call of the fiber setup (rcx = the entry) -------
    at["start"] = pool.here()
    pool.emit(b"\xC6\x41" + bytes([TAG]) + b"\x00")             # mov byte [rcx + 14], 0
    pool.game_rel32(b"\xE9", FIBER_SETUP)                        # jmp the fiber setup
    # -- the step's countdown (rbx = the entry; rax, flags dead) -------------
    at["gate"] = pool.here()
    pool.emit(b"\x80\x7B" + bytes([KILL]) + b"\x00")            # cmp byte [rbx + 20], 0
    pool.emit(b"\x75\x00")                                       # jne do
    j1 = len(pool.code)
    pool.emit(b"\x80\x7B" + bytes([TAG]) + b"\x00")             # cmp byte [rbx + 14], 0
    pool.emit(b"\x74\x00")                                       # je do
    j2 = len(pool.code)
    pool.pool_rel32(b"\x80\x3D", SKIP_OFFSET, trailing=b"\x00")  # cmp byte [skip], 0
    pool.emit(b"\x74\x00")                                       # je do
    j3 = len(pool.code)
    pool.pool_rel32(b"\xFF\x05", HELD_OFFSET)                    # inc dword [held]
    pool.game_rel32(b"\xE9", STEP_HOLD)                          # jmp 456703: held
    for j in (j1, j2, j3):
        pool.code[j - 1] = len(pool.code) - j
    pool.emit(b"\xB8\xFF\xFF\x00\x00")                           # do: mov eax, 0xFFFF
    pool.emit(b"\x66\x01\x43\x12")                               # add word [rbx + 12], ax
    pool.game_rel32(b"\x0F\x85", STEP_HOLD)                      # jne 456703: still waiting
    pool.emit(b"\xC6\x43" + bytes([TAG]) + b"\x00")             # mov byte [rbx + 14], 0
    pool.game_rel32(b"\xE9", STEP_WAKE)                          # jmp 4566D1: wake
    # -- tick stub: in place of flower_tick's call of the task manager -------
    # keeps rcx (the manager), rdx, r8, r9 and every callee-saved register;
    # uses rax, r10 and the flags, which the call clobbers anyway
    at["tick"] = pool.here()
    pool.game_rel32(b"\x0F\xB6\x05", SKIP_STATE)                 # movzx eax, byte [armed]
    pool.pool_rel32(b"\x44\x0F\xB6\x15", ARMED_OFFSET)           # movzx r10d, byte [was armed]
    pool.pool_rel32(b"\x88\x05", ARMED_OFFSET)                   # mov [was armed], al
    pool.emit(b"\x45\x85\xD2")                                   # test r10d, r10d
    pool.emit(b"\x74\x00")                                       # jz last
    jz = len(pool.code)
    pool.emit(b"\x85\xC0")                                       # test eax, eax
    pool.emit(b"\x74\x00")                                       # jz clear: it disarmed
    jclr = len(pool.code)
    pool.code[jz - 1] = len(pool.code) - jz
    pool.pool_rel32(b"\x80\x3D", LAST_SKIP_OFFSET, trailing=b"\x00")  # last: cmp [last skip], 0
    pool.emit(b"\x75\x00")                                       # jne keep
    jkeep = len(pool.code)
    pool.code[jclr - 1] = len(pool.code) - jclr
    pool.emit(b"\x33\xC0")                                       # clear: xor eax, eax
    pool.pool_rel32(b"\x48\x89\x05", ACC_OFFSET)                 # mov [acc], rax
    pool.pool_rel32(b"\x48\x89\x05", ACC_OFFSET + 8)             # mov [acc + 8], rax
    pool.code[jkeep - 1] = len(pool.code) - jkeep
    pool.game_rel32(b"\x48\x8B\x05", PRESS_LO)                   # keep: mov rax, [press]
    pool.pool_rel32(b"\x48\x09\x05", ACC_OFFSET)                 # or [acc], rax
    pool.game_rel32(b"\x48\x8B\x05", PRESS_HI)                   # mov rax, [press + 8]
    pool.pool_rel32(b"\x48\x09\x05", ACC_OFFSET + 8)             # or [acc + 8], rax
    pool.pool_rel32(b"\x0F\xB6\x05", SKIP_OFFSET)                # movzx eax, byte [skip]
    pool.pool_rel32(b"\x88\x05", LAST_SKIP_OFFSET)               # mov [last skip], al
    pool.game_rel32(b"\xE9", TASK_MANAGER)                       # jmp the task manager
    # -- window at 13A841: r8 = a copy of the press words ORed with the acc --
    at["lea"] = pool.here()
    pool.game_rel32(b"\x4C\x8B\x05", PRESS_LO)                   # mov r8, [press]
    pool.pool_rel32(b"\x4C\x0B\x05", ACC_OFFSET)                 # or r8, [acc]
    pool.pool_rel32(b"\x4C\x89\x05", SCRATCH_OFFSET)             # mov [copy], r8
    pool.game_rel32(b"\x4C\x8B\x05", PRESS_HI)                   # mov r8, [press + 8]
    pool.pool_rel32(b"\x4C\x0B\x05", ACC_OFFSET + 8)             # or r8, [acc + 8]
    pool.pool_rel32(b"\x4C\x89\x05", SCRATCH_OFFSET + 8)         # mov [copy + 8], r8
    pool.pool_rel32(b"\x4C\x8D\x05", SCRATCH_OFFSET)             # lea r8, [copy]
    pool.game_rel32(b"\xE9", 0x13A848)                           # jmp back
    # -- window at 13A853: rax = the upper press word ORed with the acc ------
    at["mov"] = pool.here()
    pool.game_rel32(b"\x48\x8B\x05", PRESS_HI)                   # mov rax, [press + 8]
    pool.pool_rel32(b"\x48\x0B\x05", ACC_OFFSET + 8)             # or rax, [acc + 8]
    pool.game_rel32(b"\xE9", 0x13A85A)                           # jmp back
    return at


def check_windows(img, secs, problems):
    """the skip check's two reads: the bytes the stub assumes, no branch into
    their tails, no relocation in them"""
    import capstone
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    lo, hi = secs[".text"]
    _starts, targets, switch, _tables = tr.global_pass(img, lo, hi)
    out = []
    for rva, want in sorted(SKIP_READS.items()):
        i = next(md.disasm(bytes(img[rva:rva + 16]), rva))
        g = tr.RIPLEA.search(i.op_str)
        t = None
        if g:
            d = int(g.group(2), 0)
            t = rva + i.size + (d if g.group(1) == "+" else -d)
        want_t = PRESS_LO if i.mnemonic == "lea" else PRESS_HI
        if i.size != 7 or t != want_t or (i.mnemonic, i.op_str.split(",")[0]) not in (
                ("lea", "r8"), ("mov", "rax")):
            problems.append("%X: %s %s is not %s" % (rva, i.mnemonic, i.op_str, want))
        inner = set(range(rva + 1, rva + 7))
        if inner & (targets | switch):
            problems.append("%X: a branch lands inside the window" % rva)
        if any(x in tr.RELOCATED for x in range(rva, rva + 7)):
            problems.append("%X: holds a base relocation" % rva)
        out.append((rva, bytes(img[rva:rva + 7])))
    # the step's countdown: its 11 bytes, only its first a branch target (the
    # step's je from 456617), no relocation
    gate = bytes(img[STEP_GATE:STEP_GATE + STEP_GATE_LEN])
    if gate != STEP_GATE_BYTES:
        problems.append("%X: the step's countdown is %s" % (STEP_GATE, gate.hex()))
    inner = set(range(STEP_GATE + 1, STEP_GATE + STEP_GATE_LEN))
    if inner & (targets | switch):
        problems.append("%X: a branch lands inside the step's countdown" % STEP_GATE)
    if STEP_WAKE != STEP_GATE + STEP_GATE_LEN or \
            bytes(img[STEP_WAKE:STEP_WAKE + 5]) != b"\xB8\x7F\x00\x00\x00":
        problems.append("%X is not the step's wake path" % STEP_WAKE)
    if bytes(img[STEP_HOLD:STEP_HOLD + 5]) != b"\x66\x83\x7B\x10\x7F":
        problems.append("%X is not the step's tail" % STEP_HOLD)
    if any(x in tr.RELOCATED for x in range(STEP_GATE, STEP_GATE + STEP_GATE_LEN)):
        problems.append("%X: the step's countdown holds a base relocation" % STEP_GATE)
    out.append((STEP_GATE, gate))
    sb = bytes(img[START_CALL - 3:START_CALL + 5])
    if sb[:3] != b"\x48\x8B\xCB" or sb[3] != 0xE8 or \
            START_CALL + 5 + struct.unpack_from("<i", sb, 4)[0] != FIBER_SETUP:
        problems.append("%X is not the step's mov rcx, rbx / call of the fiber setup" %
                        START_CALL)
    b = bytes(img[TICK_CALL:TICK_CALL + 5])
    if b[0] != 0xE8 or TICK_CALL + 5 + struct.unpack_from("<i", b, 1)[0] != TASK_MANAGER:
        problems.append("%X is not flower_tick's call of the task manager" % TICK_CALL)
    return out, b, sb[3:]


def main():
    img, secs, _begins, sha = tr.load_image()
    if sha != AUDITED_MAIN_SHA1:
        raise RuntimeError("main.dll %s is not the audited build %s" % (sha, AUDITED_MAIN_SHA1))
    rows, problems = stw.audit()
    if problems:
        for p in problems:
            print("TASK WAIT PROBLEM " + p)
        raise RuntimeError("tools/survey_task_waits.py finds %d problems" % len(problems))
    unread = [r["site"] for r in rows if r["cls"] == "data" and
              int(r["site"], 16) not in DATA_REVIEWED and int(r["site"], 16) not in DATA_LEFT]
    stale = [a for a in list(DATA_REVIEWED) + list(DATA_LEFT)
             if not any(int(r["site"], 16) == a and r["cls"] == "data" for r in rows)]
    stale += [a for a in LOOPS_EXCLUDED if not any(int(r["site"], 16) == a for r in rows)]
    protected = gis.patched_ranges()
    import check_patch_sites as cps
    for fam in (cps.turn_callers, cps.day_clock):
        for a, raw, label in fam():
            protected.append((a, a + len(raw), label))
    refused = [(int(s, 16), "a data length nobody has read") for s in unread]
    refused += [(a, "a reviewed entry the survey no longer lists as such") for a in stale]
    sites = []
    for r, entry, why in select(rows):
        at = int(r["site"], 16)
        b = bytes(img[at:at + 5])
        # a call, or a tail jump (the stub leaves the stack as it finds it)
        if b[0] not in (0xE8, 0xE9) or at + 5 + struct.unpack_from("<i", b, 1)[0] != WAIT:
            refused.append((at, "not a call or jmp rel32 of the wait"))
            continue
        hit = [w for a, e, w in protected if a < at + 5 and at < e]
        if hit:
            refused.append((at, "already patched by " + hit[0]))
            continue
        if any(x in tr.RELOCATED for x in range(at, at + 5)):
            refused.append((at, "holds a base relocation"))
            continue
        sites.append((at, b, r, entry, why))
    wprob = []
    windows, tick_bytes, start_bytes = check_windows(img, secs, wprob)
    refused += [(0, p) for p in wprob]
    latch = [(TICK_CALL, TICK_CALL + 5), (START_CALL, START_CALL + 5)] + \
        [(rva, rva + len(raw)) for rva, raw in windows]
    for a, e, w in protected:
        for lo, hi in latch:
            if a < hi and lo < e:
                refused.append((lo, "the gate or the skip latch overlaps " + w))
    for at, why in refused:
        print("REFUSED %X: %s" % (at, why))
    if refused:
        raise RuntimeError("%d problems; nothing written" % len(refused))
    pool = tr.Pool(CODE_OFFSET)
    entries = emit_stubs(pool)
    size = pool.here()
    code = bytes(pool.code)
    lines = ["// Generated by tools/gen_task_waits.py -- do not edit.",
             "// The scripted tasks' pauses at their stock length and their stepping loops at one",
             "// pass a stock tick: each call of the task wait (main+4567C0) the generator",
             "// selects is retargeted at a stub entry that tags the task (cTaskEntry +14), and",
             "// cTaskManager::step's countdown steps a tagged task only on a stock tick; and",
             "// the skip latch, which lets the skip check see a press from a paced loop.",
             "// docs/animation/task_waits.csv has every call of the wait and its class.",
             "#pragma once", "#include <cstdint>", "",
             '#define TASK_WAITS_MAIN_SHA1 "%s"' % sha,
             "static const uint32_t kTaskWaitRva = 0x%X;" % WAIT,
             "static const uint32_t kTaskWaitSkipOffset = 0x%X;     // uint8: 0 a stock tick, "
             "1 hold" % SKIP_OFFSET,
             "static const uint32_t kTaskWaitArmedOffset = 0x%X;    // uint8: the skip check's "
             "armed byte, last tick" % ARMED_OFFSET,
             "static const uint32_t kTaskWaitLastSkipOffset = 0x%X; // uint8: the skip byte, "
             "last tick" % LAST_SKIP_OFFSET,
             "static const uint32_t kTaskWaitPausesOffset = 0x%X;   // pauses tagged" %
             PAUSES_OFFSET,
             "static const uint32_t kTaskWaitTicksOffset = 0x%X;    // stock ticks they asked "
             "for" % TICKS_OFFSET,
             "static const uint32_t kTaskWaitLoopsOffset = 0x%X;    // loop passes tagged" %
             LOOPS_OFFSET,
             "static const uint32_t kTaskWaitHeldOffset = 0x%X;    // ticks a tagged countdown "
             "was held" % HELD_OFFSET,
             "static const uint32_t kTaskWaitAccOffset = 0x%X;     // press words since the "
             "last stock tick" % ACC_OFFSET,
             "static const uint32_t kTaskWaitScratchOffset = 0x%X; // the lea window's copy" %
             SCRATCH_OFFSET,
             "static const uint32_t kTaskWaitCodeOffset = 0x%X;" % CODE_OFFSET,
             "static const uint32_t kTaskWaitPauseEntry = 0x%X;" % entries["pause"],
             "static const uint32_t kTaskWaitLoopEntry = 0x%X;" % entries["loop"],
             "static const uint32_t kTaskWaitStartEntry = 0x%X;" % entries["start"],
             "static const uint32_t kTaskWaitGateEntry = 0x%X;" % entries["gate"],
             "static const uint32_t kTaskWaitTickEntry = 0x%X;" % entries["tick"],
             "static const uint32_t kTaskWaitPoolSize = 0x%X;" % ((size + 15) & ~15), "",
             "static const uint32_t kTaskManagerRva = 0x%X;" % TASK_MANAGER,
             "static const uint32_t kTaskPressRva = 0x%X;           // the pad's press words, 16 "
             "bytes" % PRESS_LO,
             "static const uint32_t kTaskSkipStateRva = 0x%X;       // main+13A7D0's state" %
             SKIP_STATE,
             "static const uint32_t kTaskEntryTagOffset = 0x%X;     // cTaskEntry: the pace tag"
             % TAG,
             "static const uint32_t kTaskEntryKillOffset = 0x%X;    // cTaskEntry: kill requested"
             % KILL,
             "static const uint32_t kTaskStepHoldRva = 0x%X;        // the step's tail" % STEP_HOLD,
             "static const uint32_t kTaskStepWakeRva = 0x%X;        // the step's wake path" %
             STEP_WAKE,
             "// flower_tick's call of the task manager, retargeted at the tick entry",
             "static const uint32_t kTaskWaitTickCallRva = 0x%X;" % TICK_CALL,
             "static const int32_t kTaskWaitTickCallRel = %d;" %
             struct.unpack_from("<i", tick_bytes, 1)[0],
             "// the step's call of the fiber setup (state 2), retargeted at the start entry",
             "static const uint32_t kTaskWaitStartCallRva = 0x%X;" % START_CALL,
             "static const uint32_t kTaskFiberSetupRva = 0x%X;" % FIBER_SETUP,
             "static const int32_t kTaskWaitStartCallRel = %d;" %
             struct.unpack_from("<i", start_bytes, 1)[0], "",
             "static const uint8_t kTaskWaitCode[] = {"]
    for j in range(0, len(code), 24):
        lines.append("    " + ",".join("0x%02X" % x for x in code[j:j + 24]) + ",")
    lines += ["};", "",
              "struct TaskWaitFixup { uint32_t field, next, target; };  // rel32 -> main+target",
              "static const TaskWaitFixup kTaskWaitFixups[] = {"]
    lines += ["    {0x%X, 0x%X, 0x%X}," % f for f in pool.fixups]
    lines += ["};", "",
              "// main+13A7D0's two reads of the press words and cTaskManager::step's countdown,",
              "// each replaced by a jmp to its pool code and int3 to its end: the rva, the",
              "// length, the bytes as shipped, the pool offset",
              "struct TaskWaitWindow { uint32_t rva; uint8_t len; uint8_t orig[11]; uint32_t code; };",
              "static const TaskWaitWindow kTaskWaitWindows[] = {"]
    names = {0x13A841: "lea", 0x13A853: "mov", STEP_GATE: "gate"}
    notes = dict(SKIP_READS)
    notes[STEP_GATE] = "mov eax, 0xFFFF / add word ptr [rbx + 0x12], ax / jne 456703"
    for rva, raw in windows:
        lines.append("    {0x%X, %d, {%s}, 0x%X},  // %s" % (
            rva, len(raw), ", ".join("0x%02X" % x for x in raw), entries[names[rva]],
            notes[rva]))
    lines += ["};", "",
              "// a call (E8) or tail jump (E9) of the wait: its rva, its rel32 as shipped, its",
              "// length in stock ticks (0: not a constant), its opcode, its stub entry",
              "// (0 a pause, 1 a loop's pass)",
              "struct TaskWaitSite { uint32_t rva; int32_t rel; uint16_t ticks; uint8_t op, entry; };",
              "static const TaskWaitSite kTaskWaitSites[] = {"]
    for at, b, r, entry, why in sites:
        v = r["value"] or "0"
        if at in DATA_REVIEWED and DATA_REVIEWED[at][0]:
            v = str(DATA_REVIEWED[at][0])
        lines.append("    {0x%X, %d, %s, 0x%02X, %d},  // in %s, %s" % (
            at, struct.unpack_from("<i", b, 1)[0], v, b[0], entry, r["function"], why))
    lines += ["};", ""]
    with open(OUT_H, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    kinds = collections.Counter(why for _a, _b, _r, _e, why in sites)
    print("task waits: %d calls retargeted in %d functions (%s), %d bytes of stub code" % (
        len(sites), len({r["function"] for _a, _b, r, _e, _w in sites}),
        ", ".join("%d %s" % (n, k) for k, n in kinds.most_common()), len(code)))
    left = collections.Counter(why.split(":")[0] for r in rows for e, why in [decide(r)]
                               if e is None)
    print("left: " + ", ".join("%d %s" % (n, k) for k, n in left.most_common()))


if __name__ == "__main__":
    main()
