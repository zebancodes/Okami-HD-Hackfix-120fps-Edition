#!/usr/bin/env python3
"""Prove the device scan's list offline (dinput8_proxy.cpp, "The engine's
device scan").

flower_kernel's ControllerManager thread asks DirectInput for every attached
device five times a second, and each listing walks the system's HID devices.
With FixDeviceScan the IDirectInput8W flower_kernel gets from this DLL's
DirectInput8Create is a wrapper whose EnumDevices answers from the last real
listing of the same class and flags while it is current: begun more than 2 s
after the last device change Windows reported, and less than 5 s ago (1 s
without the change notification).

1. The engine: the scan loop at flower_kernel+27FE0 calls EnumDevices
   (vtable +0x20) for every class (edx 0) with DIEnumKbdCallback and
   DIEDFL_ATTACHEDONLY, then sleeps OSYieldThread(200000); Finalize
   (+24E90) clears the run flag and waits for the thread; flower_kernel
   imports DirectInput8Create from DINPUT8.dll (this DLL).
2. The wrapper's shape: the source's IID is IDirectInput8W's, and its
   vtable lists IDirectInput8W's eleven methods in order.
3. The rule (OkamiDeviceScanSelfTest: the wrapper over a fake DirectInput
   on a simulated clock): each case's real listings, the devices the
   caller saw and the result match a model of the rule written here;
   DIENUM_STOP ends a replay; a failed listing is not kept; `devscan
   stock` lists every time; COM: the wrapper answers for itself and frees
   the real object with its last reference.

    .venv/Scripts/python tools/verify_device_scan.py
    --break changes   runs the self-test with listings that outlive a device
                      change, and must FAIL
"""
import argparse
import ctypes
import os
import re
import shutil
import struct
import sys
import tempfile

import capstone
import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from gamedir import GAME  # noqa: E402

ROOT = os.path.dirname(HERE)
PROXY = os.path.join(ROOT, "src", "dinput8_proxy.cpp")
SETTLE, MAX_AGE, BLIND_AGE = 2000, 5000, 1000  # ms
METHODS = ["QueryInterface", "AddRef", "Release", "CreateDevice", "EnumDevices",
           "GetDeviceStatus", "RunControlPanel", "Initialize", "FindDevice",
           "EnumDevicesBySemantics", "ConfigureDevices"]

# The self-test's script: (name, time ms, flags, stop after, events before it)
SCRIPT = [
    ("first", 1000, 1, 0, {}), ("replay", 2000, 1, 0, {}), ("age_in", 5999, 1, 0, {}),
    ("age_out", 6001, 1, 0, {}),
    ("change_a", 7200, 1, 0, {"change": 7000}), ("change_b", 8000, 1, 0, {}),
    ("change_c", 9000, 1, 0, {}), ("settled", 9100, 1, 0, {}),
    ("settled_replay", 9300, 1, 0, {}),
    ("added", 10100, 1, 0, {"count": 4, "change": 10000}), ("added_settled", 12500, 1, 0, {}),
    ("added_replay", 13000, 1, 0, {}), ("stop", 13100, 1, 1, {}), ("flags", 13200, 0x101, 0, {}),
    ("flags_back", 13300, 1, 0, {}),
    ("fail", 13400, 0x10, 0, {"fail": 1}), ("fail_again", 13500, 0x10, 0, {}),
    ("blind", 20000, 1, 0, {"fail": 0, "notified": 0}), ("blind_in", 20900, 1, 0, {}),
    ("blind_out", 21100, 1, 0, {}),
    ("stock_a", 21200, 1, 0, {"notified": 1, "muted": 1}), ("stock_b", 21300, 1, 0, {}),
]
E_FAIL = 0x80004005


def model():
    """The rule, independently: {name: (lists, items, hr)}"""
    st = {"change": 0, "count": 3, "fail": 0, "notified": 1, "muted": 0}
    listings = {}  # flags -> (at, count)
    lists = 0
    out = {}
    for name, t, flags, stop, events in SCRIPT:
        st.update(events)
        if st["muted"]:
            lists += 1
            items = list(range(1, st["count"] + 1))
            out[name] = (lists, items, 0)
            continue
        cur = listings.get(flags)
        age = MAX_AGE if st["notified"] else BLIND_AGE
        current = cur is not None and not (st["change"] and cur[0] <= st["change"] + SETTLE) \
            and t - cur[0] < age
        if current:
            count = cur[1]
        else:
            lists += 1
            if st["fail"]:
                out[name] = (lists, [], E_FAIL)
                continue
            count = st["count"]
            listings[flags] = (t, count)
        items = list(range(1, count + 1))
        if stop:
            items = items[:stop]
        out[name] = (lists, items, 0)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--break", dest="broken", choices=("changes",))
    args = ap.parse_args()
    problems = []
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)

    # 1. the engine
    fk = pefile.PE(os.path.join(GAME, "flower_kernel.dll"))
    base = fk.OPTIONAL_HEADER.ImageBase
    exports = {e.address: e.name.decode() for e in fk.DIRECTORY_ENTRY_EXPORT.symbols if e.name}

    def thunk_name(rva):
        """the export at rva (flower_kernel exports its incremental-link thunks)"""
        return exports.get(rva, "%X" % rva)

    def lines(rva, count):
        out = []
        for i in md.disasm(fk.get_data(rva, 16 * count), base + rva):
            text = ("%s %s" % (i.mnemonic, i.op_str)).strip()
            if i.mnemonic in ("call", "jmp") and i.op_str.startswith("0x"):
                text = "%s %s" % (i.mnemonic, thunk_name(int(i.op_str, 16) - base))
            m = re.search(r"\[rip ([+-]) 0x([0-9a-f]+)\]", i.op_str)
            if m and i.mnemonic == "lea":
                d = int(m.group(2), 16)
                t = i.address + i.size + (d if m.group(1) == "+" else -d) - base
                text = "lea %s, [%s]" % (i.op_str.split(",")[0], thunk_name(t))
            out.append(text)
            if len(out) == count:
                break
        return out

    want = {
        0x28007: ["lea r8, [?DIEnumKbdCallback@ControllerManager@input@m2@@CAHPEBUDIDEVICEINSTANCEW"
                  "@@PEAX@Z]", "xor eax, eax", "mov dword ptr [rsp + 0x20], 1"],
        0x28049: ["xor edx, edx", "mov r10, qword ptr [rcx]", "call qword ptr [r10 + 0x20]"],
        0x28074: ["mov ecx, 0x30d40", "call OSYieldThread", "cmp byte ptr [rbx + 9], 0"],
        0x24EB6: ["mov byte ptr [rcx + 9], 0", "add rcx, 0x2d8", "call OSWaitThreadExit"],
    }
    for at, expect in want.items():
        got = lines(at, len(expect))
        if got != expect:
            problems.append("flower_kernel+%X decodes to %s, want %s" % (at, got, expect))
    imports = [(d.dll.decode().lower(), (i.name or b"").decode()) for d in fk.DIRECTORY_ENTRY_IMPORT
               for i in d.imports]
    if ("dinput8.dll", "DirectInput8Create") not in imports:
        problems.append("flower_kernel does not import DirectInput8Create from DINPUT8.dll")
    print("1. engine: the scan loop (EnumDevices every class, attached only, then 200 ms), "
          "Finalize's wait, the import")

    # 2. the wrapper's shape
    src = open(PROXY, encoding="utf-8").read()
    g = re.search(r"kIidDirectInput8W = \{0x([0-9A-F]+), 0x([0-9A-F]+), 0x([0-9A-F]+),\s*"
                  r"\{([^}]*)\}\};", src)
    iid = None
    if g:
        tail = bytes(int(x, 16) for x in re.findall(r"0x([0-9A-F]{2})", g.group(4)))
        iid = "%08X-%04X-%04X-%s-%s" % (int(g.group(1), 16), int(g.group(2), 16),
                                       int(g.group(3), 16), tail[:2].hex().upper(),
                                       tail[2:].hex().upper())
    if iid != "BF798031-483A-4DA2-AA99-5D64ED369700":
        problems.append("kIidDirectInput8W is %s, not IDirectInput8W's" % iid)
    body = re.search(r"struct DevScanVtbl \{(.*?)\n\};", src, re.S)
    names = re.findall(r"\(STDMETHODCALLTYPE\* (\w+)\)", body.group(1)) if body else []
    if names != METHODS:
        problems.append("DevScanVtbl lists %s, want %s" % (names, METHODS))
    init = re.search(r"kDevScanVtbl = \{(.*?)\};", src, re.S)
    fns = re.findall(r"dev(\w+)", init.group(1)) if init else []
    if fns != METHODS:
        problems.append("kDevScanVtbl is %s, want %s" % (fns, METHODS))
    for name, ms in (("kDevSettleMs", SETTLE), ("kDevMaxAgeMs", MAX_AGE),
                     ("kDevBlindAgeMs", BLIND_AGE)):
        if not re.search(r"%s = %d;" % (name, ms), src):
            problems.append("the source's %s is not %d" % (name, ms))
    print("2. wrapper: IDirectInput8W's IID, its 11 methods in order, the times %d/%d/%d ms"
          % (SETTLE, MAX_AGE, BLIND_AGE))

    # 3. the rule
    work = tempfile.mkdtemp(prefix="okami_devscan_")
    dll = os.path.join(work, "dinput8.dll")
    shutil.copy2(args.dll, dll)
    fn = ctypes.WinDLL(dll).OkamiDeviceScanSelfTest
    fn.argtypes, fn.restype = [ctypes.c_char_p, ctypes.c_int], ctypes.c_int
    out = os.path.join(work, "devscan.txt")
    if fn(out.encode("mbcs"), 1 if args.broken == "changes" else 0):
        sys.exit("the self-test failed to run")
    got = {}
    com = None
    for line in open(out):
        m = re.match(r"case (\w+) lists (\d+) items (\S+) hr 0x([0-9A-F]+)", line)
        if m:
            items = [] if m.group(3) == "-" else [int(x) for x in m.group(3).split(",")]
            got[m.group(1)] = (int(m.group(2)), items, int(m.group(4), 16))
        elif line.startswith("com "):
            com = line.split(None, 1)[1].strip()
    expect = model()
    for name, _t, _f, _s, _e in SCRIPT:
        if got.get(name) != expect[name]:
            problems.append("case %s: lists, items, hr %s, want %s"
                            % (name, got.get(name), expect[name]))
    want_com = "qi8w 0x00000000 qiunk 0x00000000 same 1 releases 2 1 0 real 1 -> 0"
    if com != want_com:
        problems.append("COM: %s, want %s" % (com, want_com))
    print("3. rule: %d cases against the model, and the wrapper's references" % len(SCRIPT))

    if problems:
        for p in problems:
            print("FAIL: " + p)
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
