#!/usr/bin/env python3
"""Prove the kernel pool offline (pop_in_runtime.h, "The kernel pool").

flower_kernel makes its default heap, the one every area's object lists and
heaps come from, in fk_KernelInitialize (fk+125E0): cHeap::createHeap(
&g_KernelDefaultHeap, 0x4000000, NULL, 2). With PopInRoom on, the patch makes
the size 0x8000000 (128 MB) before that runs.

1. The site: kPoolOrig is what the game ships at fk+125E0, through
   `mov edx, 0x4000000` and the call to the createHeap export, with rcx the
   heap (fk+11B130), r8 NULL, r9d 2, and the heap stored as MemDefaultHeapPtr
   after; no base relocation touches the bytes.
2. Who runs it: the only calls to fk_KernelInitialize (it is not exported)
   are flower_kernel's DllMain (fk+16500, on DLL_PROCESS_ATTACH) and its jump
   thunk; flower_kernel imports DINPUT8.dll in its import table (not delay
   loaded), so the loader runs this DLL's DllMain first; okami.exe delay-loads
   flower_kernel and main.dll, and main.dll imports flower_kernel.
3. The heap: createHeap's body (fk+40C00) keeps the size as a dword at +130,
   ReserveRegion (fk+3FFC0) reserves then commits it in one VirtualAlloc
   region; the site is flower_kernel's only createHeap call.
4. The real load: flower_kernel.dll and steam_api64.dll from the game with
   the built DLL as its DINPUT8.dll, in a process of their own; the heap's
   size is read once flower_kernel's DllMain has made it (outside the game it
   then faults in its Steam language lookup, which ends the probe):
     import    loaded as flower_kernel's import            -> 128 MB
     preload   loaded before flower_kernel (the loader's    -> 128 MB
               notification patches it)
     off       PopInRoom=0                                 -> 64 MB, as shipped
     changed   a copy whose site differs (the patch        -> that copy's size
               refuses it)

    .venv/Scripts/python tools/verify_kernel_pool.py
    --break site    expects one byte of the site changed; must FAIL
    --break stock   runs "import" with PopInRoom=0 and still expects 128 MB;
                    must FAIL
"""
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

import capstone
import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from gamedir import GAME  # noqa: E402

ROOT = os.path.dirname(HERE)
SRC = os.path.join(ROOT, "src", "pop_in_runtime.h")
HEAP_PTR = "?MemDefaultHeapPtr@mem@wk@@3PEAVcHeap@12@EA"
CREATE_HEAP = "?createHeap@cHeap@mem@wk@@QEAAX_KPEAV123@W4M2MemoryProtection@23@@Z"
KERNEL_HEAP = 0x11B130  # g_KernelDefaultHeap
DLLMAIN = 0x16500       # flower_kernel's user DllMain
CREATE_BODY, RESERVE = 0x40C00, 0x3FFC0

PROBE = r"""
import ctypes, os, sys
from ctypes import wintypes
d, mode = sys.argv[1], sys.argv[2]
k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.LoadLibraryExW.restype = ctypes.c_void_p
k32.LoadLibraryExW.argtypes = (wintypes.LPCWSTR, ctypes.c_void_p, wintypes.DWORD)
k32.GetModuleHandleW.restype = ctypes.c_void_p
k32.GetModuleHandleW.argtypes = (wintypes.LPCWSTR,)
k32.GetProcAddress.restype = ctypes.c_void_p
k32.GetProcAddress.argtypes = (ctypes.c_void_p, ctypes.c_char_p)
k32.AddVectoredExceptionHandler.restype = ctypes.c_void_p
k32.AddVectoredExceptionHandler.argtypes = (wintypes.ULONG, ctypes.c_void_p)
k32.TerminateProcess.argtypes = (ctypes.c_void_p, wintypes.UINT)

def report(where):
    fk = k32.GetModuleHandleW("flower_kernel.dll")
    p = k32.GetProcAddress(fk, b"%s") if fk else None
    heap = ctypes.c_uint64.from_address(p).value if p else 0
    size = ctypes.c_uint32.from_address(heap + 0x130).value if heap else 0
    print("heap %%d %%d %%s" %% (heap - fk if heap else 0, size, where), flush=True)
    k32.TerminateProcess(ctypes.c_void_p(-1), 0)

@ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p)
def veh(info):
    rec = ctypes.c_void_p.from_address(info).value
    report("fault_%%08X" %% ctypes.c_uint32.from_address(rec).value)
    return 0

k32.AddVectoredExceptionHandler(1, ctypes.cast(veh, ctypes.c_void_p))
if mode == "preload":
    k32.LoadLibraryExW(os.path.join(d, "DINPUT8.dll"), None, 8)
h = k32.LoadLibraryExW(os.path.join(d, "flower_kernel.dll"), None, 8)
report("loaded" if h else "load_error_%%d" %% ctypes.get_last_error())
""" % HEAP_PTR


def source(broken):
    src = open(SRC, encoding="utf-8").read()
    site = int(re.search(r"kPoolSite = 0x([0-9A-F]+);", src).group(1), 16)
    body = re.search(r"kPoolOrig\[\] = \{(.*?)\};", src, re.S).group(1)
    orig = bytearray(int(x, 16) for x in re.findall(r"0x([0-9A-F]{2})\b", body))
    imm_at = int(re.search(r"kPoolImmAt = 0x([0-9A-F]+);", src).group(1), 16)
    m = re.search(r"kPoolStock = 0x([0-9A-F]+), kPoolSize = 0x([0-9A-F]+);", src)
    if broken == "site":
        orig[0x1E] ^= 1  # the protection argument, r9d 2 -> 3
    return site, bytes(orig), imm_at, int(m.group(1), 16), int(m.group(2), 16)


def rel_target(img, at):
    return at + 5 + struct.unpack_from("<i", img, at + 1)[0]


def through_thunk(img, at):
    """A call's destination past an incremental-link jump thunk."""
    return rel_target(img, at) if img[at] == 0xE9 else at


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dll", default=os.path.join(ROOT, ".build", "bin", "dinput8.dll"))
    ap.add_argument("--break", dest="broken", choices=("site", "stock"))
    args = ap.parse_args()
    problems = []
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    site, orig, imm_at, stock, size = source(args.broken)

    fk_path = os.path.join(GAME, "flower_kernel.dll")
    fk = pefile.PE(fk_path)
    img = fk.get_memory_mapped_image()
    exp = {e.name.decode(): e.address for e in fk.DIRECTORY_ENTRY_EXPORT.symbols if e.name}
    text = next(s for s in fk.sections if s.Name.rstrip(b"\0") == b".text")
    t_lo, t_hi = text.VirtualAddress, text.VirtualAddress + text.Misc_VirtualSize

    # 1. the site
    if len(orig) != imm_at + 4 or orig[imm_at - 1] != 0xBA or \
            struct.unpack_from("<I", orig, imm_at)[0] != stock:
        problems.append("kPoolOrig does not end in mov edx, kPoolStock at kPoolImmAt")
    if size <= stock or size >= 1 << 31 or size & 0x3FFF:
        problems.append("kPoolSize 0x%X: not above the stock size, a whole number of 16 KB pages "
                        "and under 2^31" % size)
    if bytes(img[site:site + len(orig)]) != orig:
        problems.append("flower_kernel+%X holds %s, kPoolOrig says %s" % (
            site, bytes(img[site:site + len(orig)]).hex(), orig.hex()))
    got, call_to, store_to = [], None, None
    for i in md.disasm(bytes(img[site:site + len(orig) + 12]), site):
        t = ("%s %s" % (i.mnemonic, i.op_str)).strip()
        mm = re.search(r"\[rip \+ 0x([0-9a-f]+)\]", i.op_str)
        if mm:
            tgt = i.address + i.size + int(mm.group(1), 16)
            if i.mnemonic == "mov":
                store_to = tgt
            t = re.sub(r"\[rip \+ 0x[0-9a-f]+\]", "[%X]" % tgt, t)
        if i.mnemonic == "call":
            call_to = int(i.op_str, 16)
            t = "call"
        got.append(t)
        if i.mnemonic == "mov" and mm:
            break
    want = ["mov qword ptr [rsp + 8], rbx", "mov qword ptr [rsp + 0x10], rsi", "push rdi",
            "sub rsp, 0x20", "mov rdi, rdx", "lea rsi, [%X]" % KERNEL_HEAP, "mov rbx, rcx",
            "mov r9d, 2", "mov rcx, rsi", "xor r8d, r8d", "mov edx, 0x%x" % stock, "call",
            "mov qword ptr [%X], rsi" % exp.get(HEAP_PTR, 0)]
    if got != want:
        problems.append("fk_KernelInitialize decodes to %s, want %s" % (got, want))
    if call_to != exp.get(CREATE_HEAP):
        problems.append("fk_KernelInitialize calls %s, not the createHeap export %s" % (
            hex(call_to or 0), hex(exp.get(CREATE_HEAP, 0))))
    relocs = [e.rva for b in getattr(fk, "DIRECTORY_ENTRY_BASERELOC", []) for e in b.entries
              if e.type and site <= e.rva < site + len(orig)]
    if relocs:
        problems.append("base relocations inside the site: %s" % [hex(r) for r in relocs])
    print("1. the site: flower_kernel+%X, %d bytes as shipped through mov edx, 0x%X and "
          "createHeap(g_KernelDefaultHeap %X, size, NULL, 2), then MemDefaultHeapPtr; the "
          "immediate at +%X becomes 0x%X (%d MB); no relocations" % (
              site, len(orig), stock, KERNEL_HEAP, site + imm_at, size, size >> 20))

    # 2. who runs it
    def callers(target):
        out = []
        for at in range(t_lo, t_hi - 5):
            if img[at] in (0xE8, 0xE9) and rel_target(img, at) == target:
                out.append((at, img[at] == 0xE9))
        return out
    direct = callers(site)
    thunks = [at for at, jmp in direct if jmp]
    via = [c for th in thunks for c in callers(th)]
    calls = sorted(at for at, jmp in direct + via if not jmp)
    if any(not (DLLMAIN <= at < DLLMAIN + 0x50) for at in calls) or not calls:
        problems.append("fk_KernelInitialize is called from %s, not only flower_kernel's DllMain "
                        "(%X)" % ([hex(a) for a in calls], DLLMAIN))
    if any("KernelInitialize" in n for n in exp):
        problems.append("flower_kernel exports fk_KernelInitialize: something else could run it")
    dm = list(md.disasm(bytes(img[DLLMAIN:DLLMAIN + 0x50]), DLLMAIN))
    first_cmp = next((i for i in dm if i.mnemonic == "cmp" or i.mnemonic == "test"), None)
    if not first_cmp:
        problems.append("flower_kernel's DllMain does not test the reason")

    def imports(pe, delay):
        attr = "DIRECTORY_ENTRY_DELAY_IMPORT" if delay else "DIRECTORY_ENTRY_IMPORT"
        return {e.dll.decode().lower() for e in getattr(pe, attr, [])}
    exe = pefile.PE(os.path.join(GAME, "okami.exe"))
    main_pe = pefile.PE(os.path.join(GAME, "main.dll"), fast_load=False)
    order = [("flower_kernel imports DINPUT8.dll", "dinput8.dll" in imports(fk, False)),
             ("not delay-loaded", "dinput8.dll" not in imports(fk, True)),
             ("okami.exe delay-loads flower_kernel and main.dll",
              {"flower_kernel.dll", "main.dll"} <= imports(exe, True)),
             ("main.dll imports flower_kernel", "flower_kernel.dll" in imports(main_pe, False))]
    for what, ok in order:
        if not ok:
            problems.append("load order: %s is not so" % what)
    print("2. who runs it: flower_kernel's DllMain (%s), through %d thunk(s), nothing else (not "
          "exported); %s" % (", ".join("%X" % a for a in calls), len(thunks),
                             "; ".join(w for w, _ok in order)))

    # 3. the heap
    cb = list(md.disasm(bytes(img[CREATE_BODY:CREATE_BODY + 0x60]), CREATE_BODY))
    if not any(i.mnemonic == "mov" and re.match(r"dword ptr \[r\w+ \+ 0x130\], e\w+", i.op_str)
               for i in cb):
        problems.append("createHeap's body does not keep the size as a dword at +130")
    if not any(i.mnemonic == "call" and through_thunk(img, int(i.op_str, 16)) == RESERVE
               for i in cb if i.op_str.startswith("0x")):
        problems.append("createHeap's body does not call ReserveRegion (%X)" % RESERVE)
    iat = {imp.address - fk.OPTIONAL_HEADER.ImageBase: imp.name.decode()
           for e in fk.DIRECTORY_ENTRY_IMPORT for imp in e.imports if imp.name}
    va, regs = [], {}
    for i in md.disasm(bytes(img[RESERVE:RESERVE + 0xA0]), RESERVE):
        mm = re.match(r"(r8d|r9d), (0x[0-9a-f]+|\d+)$", i.op_str) if i.mnemonic == "mov" else None
        if mm:
            regs[mm.group(1)] = int(mm.group(2), 0)
        mm = re.search(r"\[rip \+ 0x([0-9a-f]+)\]", i.op_str)
        if i.mnemonic == "call" and mm:
            if iat.get(i.address + i.size + int(mm.group(1), 16)) == "VirtualAlloc":
                va.append((regs.get("r8d"), regs.get("r9d")))
        if i.mnemonic == "ret":
            break
    if va[:2] != [(0x2000, 1), (0x1000, 4)]:
        problems.append("ReserveRegion's VirtualAlloc calls are %s, want reserve then commit "
                        "read-write" % va)
    others = []  # flower_kernel's other createHeap calls and the heap each makes
    for at, jmp in callers(exp.get(CREATE_HEAP, -1)):
        if jmp or at == site + len(orig):
            continue
        heap = None
        for i in md.disasm(bytes(img[at - 0x20:at]), at - 0x20):
            mm = re.match(r"rcx, \[rip \+ 0x([0-9a-f]+)\]", i.op_str)
            if i.mnemonic == "lea" and mm:
                heap = i.address + i.size + int(mm.group(1), 16)
        others.append((at, heap))
        if heap is None or heap == KERNEL_HEAP:
            problems.append("flower_kernel's createHeap call at %X makes %s" % (
                at, "the kernel heap too" if heap else "a heap not seen"))
    print("3. the heap: the size a dword at +130, reserved then committed (MEM_RESERVE, then "
          "MEM_COMMIT read-write) in one region; flower_kernel's other createHeap call(s) make "
          "other heaps (%s)" % ", ".join("%X: %X" % o for o in others))

    # 4. the real load
    runs = [("import", "import", None, False, size), ("preload", "preload", None, False, size),
            ("off", "import", "[Main]\nPopInRoom=0\n", False, stock),
            ("changed", "import", None, True, stock + 0x4000)]
    if args.broken == "stock":
        runs[0] = ("import", "import", "[Main]\nPopInRoom=0\n", False, size)
    logs = {"import": "written in our DllMain", "preload": "written when the loader mapped",
            "off": "as shipped, 64 MB (PopInRoom=0)", "changed": "does not hold the expected"}
    seen = []
    for name, mode, ini, changed, want_size in runs:
        work = tempfile.mkdtemp(prefix="kernel_pool_")
        try:
            shutil.copy2(fk_path, os.path.join(work, "flower_kernel.dll"))
            shutil.copy2(os.path.join(GAME, "steam_api64.dll"), work)
            shutil.copy2(args.dll, os.path.join(work, "DINPUT8.dll"))
            if changed:
                data = bytearray(open(os.path.join(work, "flower_kernel.dll"), "rb").read())
                off = fk.get_offset_from_rva(site + imm_at)
                struct.pack_into("<I", data, off, stock + 0x4000)
                open(os.path.join(work, "flower_kernel.dll"), "wb").write(data)
            if ini:
                open(os.path.join(work, "okami_hackfix.ini"), "w").write(ini)
            r = subprocess.run([sys.executable, "-I", "-c", PROBE, work, mode],
                               capture_output=True, text=True, timeout=120)
            line = next((ln for ln in r.stdout.splitlines() if ln.startswith("heap ")), "")
            log = open(os.path.join(work, "okami_hackfix.log"), errors="replace").read() \
                if os.path.exists(os.path.join(work, "okami_hackfix.log")) else ""
        finally:
            shutil.rmtree(work, ignore_errors=True)
        if not line:
            problems.append("%s: the probe read no heap (%s)" % (name, (r.stdout + r.stderr)[-300:]))
            continue
        _h, heap_rva, got_size, how = line.split()
        heap_rva, got_size = int(heap_rva), int(got_size)
        pool_lines = [ln for ln in log.splitlines() if "kernel pool:" in ln]
        if heap_rva != KERNEL_HEAP:
            problems.append("%s: MemDefaultHeapPtr is flower_kernel+%X, not the kernel heap" % (
                name, heap_rva))
        if got_size != want_size:
            problems.append("%s: the default heap is 0x%X bytes, want 0x%X" % (
                name, got_size, want_size))
        if not any(logs[name] in ln for ln in pool_lines):
            problems.append("%s: the log has no '%s' line (%s)" % (name, logs[name], pool_lines))
        seen.append("%s %d MB%s (%s)" % (name, got_size >> 20,
                                         " + 16 KB" if got_size & 0xFFFFF else "", how))
    print("4. the real load: " + "; ".join(seen))

    if problems:
        print("FAILED: %d problem(s)" % len(problems))
        for p in problems:
            print("  " + p)
        sys.exit(1)
    print("kernel pool verified")


if __name__ == "__main__":
    main()
