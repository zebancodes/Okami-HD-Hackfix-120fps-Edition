#!/usr/bin/env python3
"""Prove the Present hook's chain offline (dinput8_proxy.cpp, presentShim,
origPresentFor, installPresentHook).

The patch hooks Present by patching slot 8 of the vtable of the object in
the game's swap chain slot (flower_kernel+11C290), and the shim looks the
original up by the calling object's vtable. Two things broke that on
2026-11-28, a white window at 60 and 120 with ReLimiter 4.1 installed:

- The game hands that slot to CreateSwapChain itself, so while ReShade's
  add-ons set up (about 0.17 s with ReLimiter) it holds the native swap
  chain, and the patch hooked DXGI's own class vtable then.
- ReLimiter 4.1 (vtable_copy_at_present) copies the native object's class
  vtable as it stands, the shim included, puts its thunk in Present, and
  the thunk calls the shim with the object's vptr on the copy. No hook
  named the copy, so the shim failed the call and no frame was shown.

Now a new vtable is hooked only once the slot has held the same object for
kSwapChainSettleMs, a copy resolves to the hooked vtable whose other
IDXGISwapChain slots it shares, and a call while the hook is off (30 fps)
is forwarded untouched.

1. The source: the constants, the settle test before a new hook, and the
   shim's forwarding of nested and unhooked calls through origPresentFor.
2. OkamiPresentChainSelfTest: ReLimiter's copy on a fake swap chain, called
   nested and with the hook off, reaches the class's own Present once and
   returns S_OK; a copy with four more slots changed still resolves, one
   with six more or a foreign vtable does not; the settle rule over a
   timeline (the native object at 0 ms, the proxy from 170 ms) against a
   model: ready from 500 ms after the proxy was first seen.
3. The margin: the settle time is at least twice the 0.17 s measured.

    .venv/Scripts/python tools/verify_present_chain.py
    --break copy     the exact lookup only (up to 26f67d46): must FAIL
    --break settle   a new vtable hooked at first sight: must FAIL
"""
import argparse
import ctypes
import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PROXY = os.path.join(ROOT, "src", "dinput8_proxy.cpp")
SETTLE_MS = 500
MEASURED_TRANSIENT_MS = 170  # the native object in the slot, ReLimiter installed (2026-11-28)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--break", dest="broken", choices=("copy", "settle"))
    args = ap.parse_args()
    problems = []

    # 1. the source
    src = open(PROXY, encoding="utf-8").read()
    for pat, what in (
        (r"kSwapChainSettleMs = %d;" % SETTLE_MS, "kSwapChainSettleMs is %d" % SETTLE_MS),
        (r"kSwapChainMethods = 18;", "the 18 IDXGISwapChain methods are compared"),
        (r"kAliasMinShared = 12;", "12 shared slots make a copy"),
        (r"if \(!swapChainSettled\(g_settle, obj, GetTickCount64\(\)\)\) \{\s*return;\s*\}"
         r"\s*if \(g_hookCount >=", "installPresentHook settles before a new hook"),
        (r"PresentFn orig = origPresentFor\(sc\);\s*if \(t_presentDepth > 0 \|\| "
         r"!g_presentPatched\) \{", "the shim forwards nested and unhooked calls"),
    ):
        if not re.search(pat, src):
            problems.append("the source lacks: " + what)
    # the re-arm of a known vtable must stay ahead of the settle test (30 -> 60 at once)
    body = re.search(r"static void installPresentHook\(\) \{(.*?)\n\}", src, re.S)
    if not body or body.group(1).find("g_hooks[i].slot == slot") > \
            body.group(1).find("swapChainSettled"):
        problems.append("installPresentHook does not re-arm a known vtable before settling")
    print("1. source: the settle test, the copy lookup's constants, the shim's forwarding")

    # 2. the self-test
    mode = {"copy": 1, "settle": 2}.get(args.broken, 0)
    work = tempfile.mkdtemp(prefix="okami_present_chain_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    fn = ctypes.WinDLL(dll).OkamiPresentChainSelfTest
    fn.argtypes, fn.restype = [ctypes.c_char_p, ctypes.c_int], ctypes.c_int
    out = os.path.join(work, "chain.txt")
    if fn(out.encode("mbcs"), mode):
        sys.exit("the self-test failed")
    rows = [line.split() for line in open(out) if line.strip()]
    got = {r[0]: r[1:] for r in rows if r[0] != "settle"}
    for name in ("nested", "unpatched"):
        hr, calls = got.get(name, ["?", "?"])
        if hr != "00000000" or calls != "1":
            problems.append("%s: HRESULT %s and %s call(s) of the class's Present, want "
                            "00000000 and 1" % (name, hr, calls))
    for name, want in (("partial", "1"), ("overhooked", "0"), ("foreign", "0")):
        if got.get(name, ["?"])[0] != want:
            problems.append("%s: resolved %s, want %s" % (name, got.get(name, ["?"])[0], want))
    settle = [(int(r[1]), r[2], r[3] == "1") for r in rows if r[0] == "settle"]
    seen, since = None, 0
    for ms, obj, ready in settle:
        if obj != seen:
            seen, since = obj, ms
            want = False
        else:
            want = ms - since >= SETTLE_MS
        if ready != want:
            problems.append("settle at %d ms (%s): ready %d, want %d" % (ms, obj, ready, want))
    if len(settle) < 8:
        problems.append("only %d settle steps" % len(settle))
    print("2. self-test: nested %s, unhooked %s, partial/overhooked/foreign %s/%s/%s, "
          "%d settle steps" % (" ".join(got.get("nested", [])), " ".join(got.get("unpatched", [])),
                               got.get("partial", ["?"])[0], got.get("overhooked", ["?"])[0],
                               got.get("foreign", ["?"])[0], len(settle)))

    # 3. the margin
    if SETTLE_MS < 2 * MEASURED_TRANSIENT_MS:
        problems.append("the settle time %d ms is under twice the measured %d ms"
                        % (SETTLE_MS, MEASURED_TRANSIENT_MS))
    print("3. margin: settle %d ms against the %d ms measured" % (SETTLE_MS,
                                                                 MEASURED_TRANSIENT_MS))

    for p in problems[:20]:
        print("   PROBLEM " + p)
    print("\n%s" % ("FAILED: %d problems" % len(problems) if problems else
                    "present chain verified"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
