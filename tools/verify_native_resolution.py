#!/usr/bin/env python3
"""Prove NativeResolution offline (dinput8_proxy.cpp, "The top resolution").

On a display larger than 4K the patch puts the display's own 16:9 size at
index 9 of the game's resolution table (3840x2160 as shipped) and writes that
size into index 9's label. These are the facts that rests on.

1. The table: main.dll's static initializer (12BBE0) builds ten hx::Size
   {w, h} at main+7E7020, 8 bytes apart, in the order the patch checks.
2. Its readers: every reference into the table is the initializer's, the two
   pickers', getResolution's, or a WindowControl method's that indexes it by
   the resolution id. A reader anywhere else could cache an entry the patch
   does not know of.
3. The pickers (1639A0, 163B10): each starts at index 9's entry (`mov ebx,
   9; lea reg, [main+7E7068]`) with index 0's as its bound, so they take the
   largest entry that fits, and the native one when the display holds it.
4. The request: requestResolution (1642C0) stores +20 = 1 and +28 = the id,
   and WindowControl::update (164E80) applies it: `cmp byte [rbx+20], 0`,
   `mov edx, [rbx+28]`, `mov byte [rbx+20], 0`, `call setResolution`. The
   singleton is the static object at main+7E6B70 behind the guard at
   main+7E6BB0 (152B80).
5. The label: the display settings show message 0x2C9 + the id (15C890's
   cases, 0x2C9 to 0x2D2 in order), looked up by 1C8A80 on the object at
   [main+79BEF8] (15D0B8 passes it for the refresh rate's 0x2DA).
6. resizeRenderBuffers takes the size as two unsigned shorts (`GG` in its
   name), so any display's size fits.
7. The source: the constants, the checked bytes, NativeResolution on by
   default.
8. The DLL's self-test (OkamiNativeResolutionSelfTest).

    .venv/Scripts/python tools/verify_native_resolution.py [--dll .build/bin/dinput8.dll]
    --break table   expects the table one entry further on and must FAIL
    --break label   the self-test expects the shipped label after the poll; FAIL
"""
import argparse
import ctypes
import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import xrefs  # noqa: E402
from gamedir import GAME  # noqa: E402

ROOT = os.path.dirname(HERE)
PROXY = os.path.join(ROOT, "src", "dinput8_proxy.cpp")
BASE = 0x180000000
STOCK = [(640, 480), (800, 600), (1024, 768), (1280, 720), (1360, 768), (1366, 768),
         (1600, 900), (1920, 1080), (2560, 1440), (3840, 2160)]
WC, GUARD, MESSAGES = 0x7E6B70, 0x7E6BB0, 0x79BEF8
# every instruction that may refer into the table, by function
READERS = {
    0x163A31: "picker 1639A0 (index 9's entry)", 0x163A38: "picker 1639A0 (index 0's)",
    0x163BAB: "picker 163B10 (index 9's entry)", 0x163BB2: "picker 163B10 (index 0's)",
    0x164063: "getResolution", 0x164124: "isWideResolution", 0x1643B3: "resizeRenderBuffers",
    0x16447F: "resizeWindow", 0x164723: "setResolution", 0x1648BF: "setWindowType",
    0x1649C2: "setWindowType", 0x164A9C: "setWindowType", 0x164CF9: "setWindowType",
    0x164DE7: "setWindowType",
}


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--break", dest="broken", choices=("table", "label"))
    args = ap.parse_args()
    table = 0x7E7020 + (8 if args.broken == "table" else 0)

    pe, base, img, text = xrefs.load_bin("main.dll")
    insns = xrefs.cached_insns("main.dll")
    at = {a - base: (m, o, s) for a, m, o, s in insns}
    order = [a - base for a, m, o, s in insns]
    index = {r: i for i, r in enumerate(order)}
    fails = []

    def ok(cond, what):
        print("%s %s" % ("ok  " if cond else "FAIL", what))
        if not cond:
            fails.append(what)

    def target(rva):
        m, o, s = at[rva]
        t = xrefs.rip_target((rva + base, m, o, s))
        return None if t is None else t - base

    def after(rva, n):
        i = index[rva]
        return [(order[j],) + at[order[j]] for j in range(i, min(i + n, len(order)))]

    # 1. the initializer
    init = after(0x12BBE0, 70)
    built = []
    for k, (r, m, o, s) in enumerate(init):
        if m == "lea" and o.startswith("rcx, [rip") and target(r) is not None:
            w = h = None
            for r2, m2, o2, s2 in init[max(0, k - 3):k + 3]:
                mo = re.match(r"(edx|r8d), (0x[0-9a-f]+)$", o2) if m2 == "mov" else None
                if mo:
                    if mo.group(1) == "edx":
                        w = int(mo.group(2), 16)
                    else:
                        h = int(mo.group(2), 16)
            built.append((target(r), w, h))
        if len(built) == 10:
            break
    want = [(table + 8 * i, w, h) for i, (w, h) in enumerate(STOCK)]
    ok(built == want, "the initializer 12BBE0 builds the ten sizes at main+%X: %s"
       % (table, ", ".join("%dx%d" % (w or 0, h or 0) for t, w, h in built)))

    # 2. the readers
    refs = []
    for a, m, o, s in insns:
        t = xrefs.rip_target((a, m, o, s))
        if t is not None and 0x7E7020 <= t - base < 0x7E7070:
            refs.append(a - base)
    init_refs = [r for r, m, o, s in init if m == "lea" and o.startswith("rcx, [rip")]
    unknown = [r for r in refs if r not in READERS and r not in init_refs]
    ok(not unknown and all(r in refs for r in READERS),
       "%d references into the table: the initializer's 10 and %d known readers%s"
       % (len(refs), len(READERS), "; unknown: " + ", ".join("%X" % r for r in unknown)
          if unknown else ""))

    # 3. the pickers
    for start, lea, bound in ((0x163A2C, 0x163A31, 0x163A38), (0x163BA6, 0x163BAB, 0x163BB2)):
        ok(at[start][:2] == ("mov", "ebx, 9") and target(lea) == table + 9 * 8 and
           target(bound) == table,
           "the picker at %X starts at index 9's entry (main+%X), bounded by index 0's"
           % (start, table + 72))

    # 4. the request
    ok(img[0x1642C0:0x1642C8] == bytes.fromhex("c64120018951 28c3".replace(" ", "")),
       "requestResolution: +20 = 1, +28 = the id")
    upd = after(0x164F0F, 9)
    ok([x[1:3] for x in upd[:1]] == [("cmp", "byte ptr [rbx + 0x20], 0")] and
       ("mov", "edx, dword ptr [rbx + 0x28]") in [x[1:3] for x in upd] and
       ("mov", "byte ptr [rbx + 0x20], 0") in [x[1:3] for x in upd] and
       ("call", "0x%x" % (BASE + 0x164710)) in [x[1:3] for x in upd],
       "WindowControl::update applies it: +20 tested and cleared, setResolution(+28)")
    ok(target(0x152BAA) == GUARD and target(0x152BC7) == WC and
       img[0x1462A0:0x1462A4] == bytes.fromhex("8b410cc3"),
       "the singleton: object main+%X, guard main+%X; the current id at +C" % (WC, GUARD))

    # 5. the label
    cases = []
    for r, m, o, s in after(0x15C90F, 24):
        if m == "mov" and o.startswith("r8d, 0x"):
            cases.append(int(o.split(", ")[1], 16))
        if len(cases) == 10:
            break
    ok(cases == list(range(0x2C9, 0x2D3)) and at[0x15C957][1] == "r8d, 0x2d2",
       "the display settings' label is message 0x2C9 + the id: %s"
       % ", ".join("%X" % c for c in cases))
    ok(img[0x1C8A80:0x1C8A9F] == bytes.fromhex(
        "440fb7c2418bc04181e0ff0f000048c1e80c488b0cc1428b44c104" "4803c1c3") and
       target(0x15D0B8) == MESSAGES,
       "the lookup 1C8A80 (bank id >> 12, offset at bank + 4 + 8 * (id & FFF)) on "
       "[main+%X]" % MESSAGES)

    # 6. resizeRenderBuffers's prototype
    names = [e.name.decode() for e in pe.DIRECTORY_ENTRY_EXPORT.symbols if e.name]
    ok("?resizeRenderBuffers@WindowControl@m2@@QEAA_NGG_N@Z" in names,
       "resizeRenderBuffers(unsigned short, unsigned short, bool)")

    # 7. the source
    src = open(PROXY, encoding="utf-8").read()
    consts = {k: int(v, 16) for k, v in re.findall(r"(k\w+Rva) = 0x([0-9A-F]+)", src)}
    stock_src = re.search(r"kResTableStock\[10\]\[2\] = \{(.*?)\};", src, re.S)
    pairs = [tuple(map(int, p)) for p in re.findall(r"\{(\d+), (\d+)\}",
                                                    stock_src.group(1))] if stock_src else []
    ok(consts.get("kResTableRva") == table and consts.get("kWindowControlRva") == WC and
       consts.get("kWindowControlGuardRva") == GUARD and consts.get("kMessagesRva") == MESSAGES
       and pairs == STOCK,
       "the source's table, singleton, guard, messages and the ten sizes")
    ok(re.search(r"bool nativeResolution = true;", src) is not None and
       re.search(r'"NativeResolution", 1, ini\)', src) is not None,
       "NativeResolution is on by default (the Config member and loadConfig)")

    # 8. the self-test
    work = tempfile.mkdtemp(prefix="okami_nativeres_selftest_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    fn = ctypes.WinDLL(dll).OkamiNativeResolutionSelfTest
    fn.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
    fn.restype = ctypes.c_int
    rc = fn(os.path.join(GAME, "main.dll").encode("mbcs"), work.encode("mbcs"),
            1 if args.broken == "label" else 0)
    print(open(os.path.join(work, "report.txt")).read().rstrip())
    ok(rc == 0, "the DLL's self-test (rc %d)" % rc)

    print("native resolution: %s" % ("verified" if not fails else "FAILED (%d)" % len(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
