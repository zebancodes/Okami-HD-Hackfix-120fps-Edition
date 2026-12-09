#!/usr/bin/env python3
"""Where a running process's CPU goes, thread by thread.

For each thread: its CPU over a window (user and kernel, GetThreadTimes),
its share of a core, its priority and its start address
(NtQueryInformationThread). The busiest threads are sampled meanwhile
(SuspendThread + GetThreadContext, a few hundred times a second): where
they run, and the code addresses found on the stack above (the likely
callers; only addresses inside a module's executable sections count).
`--entry` also walks each sampled thread's whole stack, up to the TEB's
StackBase, once: its last code addresses are the thread's entry chain,
which names a CRT thread's real procedure.

    .venv/Scripts/python tools/thread_profile.py PID [--ms 5000] [--top 6]
        [--every 2] [--stack 3] [--sites 10] [--entry]

With a scene session open, the game's pid is `scene.ready_pid()`.
Addresses are module+RVA (main.dll and flower_kernel.dll RVAs match the
analysis tools'), or the nearest export for system DLLs. Only reads and
briefly suspends threads; nothing is written.
"""
import argparse
import collections
import ctypes
import os
import sys
import time
from ctypes import wintypes

import pefile

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)
ntdll = ctypes.WinDLL("ntdll")
u64 = ctypes.c_ulonglong


class THREADENTRY32(ctypes.Structure):
    _fields_ = [("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD),
                ("th32ThreadID", wintypes.DWORD), ("th32OwnerProcessID", wintypes.DWORD),
                ("tpBasePri", wintypes.LONG), ("tpDeltaPri", wintypes.LONG),
                ("dwFlags", wintypes.DWORD)]


class MODULEINFO(ctypes.Structure):
    _fields_ = [("base", ctypes.c_void_p), ("size", wintypes.DWORD), ("entry", ctypes.c_void_p)]


class THREAD_BASIC_INFORMATION(ctypes.Structure):
    _fields_ = [("ExitStatus", ctypes.c_long), ("TebBaseAddress", ctypes.c_void_p),
                ("UniqueProcess", ctypes.c_void_p), ("UniqueThread", ctypes.c_void_p),
                ("AffinityMask", ctypes.c_size_t), ("Priority", ctypes.c_long),
                ("BasePriority", ctypes.c_long)]


k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
k32.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
k32.Thread32First.argtypes = [wintypes.HANDLE, ctypes.POINTER(THREADENTRY32)]
k32.Thread32Next.argtypes = [wintypes.HANDLE, ctypes.POINTER(THREADENTRY32)]
k32.OpenThread.restype = wintypes.HANDLE
k32.OpenThread.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
k32.OpenProcess.restype = wintypes.HANDLE
k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
k32.CloseHandle.argtypes = [wintypes.HANDLE]
k32.GetThreadTimes.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(u64)] * 4
k32.SuspendThread.argtypes = [wintypes.HANDLE]
k32.SuspendThread.restype = wintypes.DWORD
k32.ResumeThread.argtypes = [wintypes.HANDLE]
k32.ResumeThread.restype = wintypes.DWORD
k32.GetThreadContext.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
k32.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p,
                                  ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k32.GetThreadDescription.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_wchar_p)]
k32.GetThreadDescription.restype = ctypes.c_long
k32.LocalFree.argtypes = [ctypes.c_void_p]
k32.GetThreadPriority.argtypes = [wintypes.HANDLE]
k32.GetThreadPriority.restype = ctypes.c_int
ntdll.NtQueryInformationThread.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p,
                                           wintypes.ULONG, ctypes.POINTER(wintypes.ULONG)]
psapi.EnumProcessModulesEx.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_void_p),
                                       wintypes.DWORD, ctypes.POINTER(wintypes.DWORD),
                                       wintypes.DWORD]
psapi.GetModuleFileNameExW.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.LPWSTR,
                                       wintypes.DWORD]
psapi.GetModuleInformation.argtypes = [wintypes.HANDLE, ctypes.c_void_p,
                                       ctypes.POINTER(MODULEINFO), wintypes.DWORD]

THREAD_ACCESS = 0x2 | 0x8 | 0x40  # suspend/resume, get context, query information
CONTEXT_SIZE = 0x4D0              # x64 CONTEXT; 16-byte aligned
CONTEXT_FLAGS = 0x00100000 | 0x1 | 0x2  # AMD64 | CONTROL | INTEGER
OFF_FLAGS, OFF_RSP, OFF_RIP = 0x30, 0x98, 0xF8


class Modules:
    """The process's modules, their executable sections and exports (from disk)."""

    def __init__(self, hproc):
        arr = (ctypes.c_void_p * 2048)()
        need = wintypes.DWORD()
        if not psapi.EnumProcessModulesEx(hproc, arr, ctypes.sizeof(arr), ctypes.byref(need), 3):
            raise OSError("EnumProcessModulesEx: %d" % ctypes.get_last_error())
        self.mods = []
        for i in range(need.value // ctypes.sizeof(ctypes.c_void_p)):
            buf = ctypes.create_unicode_buffer(520)
            psapi.GetModuleFileNameExW(hproc, arr[i], buf, 520)
            mi = MODULEINFO()
            psapi.GetModuleInformation(hproc, arr[i], ctypes.byref(mi), ctypes.sizeof(mi))
            self.mods.append((mi.base, mi.base + mi.size, buf.value))
        self.mods.sort()
        self.exec = []
        self._exports = {}
        for lo, _hi, path in self.mods:
            try:
                pe = pefile.PE(path, fast_load=True)
                for s in pe.sections:
                    if s.Characteristics & 0x20000000:  # IMAGE_SCN_MEM_EXECUTE
                        self.exec.append((lo + s.VirtualAddress,
                                          lo + s.VirtualAddress + s.Misc_VirtualSize))
                pe.close()
            except (OSError, pefile.PEFormatError):
                pass
        self.exec.sort()

    def is_code(self, addr):
        return any(a <= addr < b for a, b in self.exec)

    def exports(self, path):
        if path not in self._exports:
            syms = []
            try:
                pe = pefile.PE(path, fast_load=True)
                pe.parse_data_directories(directories=[
                    pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"]])
                if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
                    for e in pe.DIRECTORY_ENTRY_EXPORT.symbols:
                        if e.address:
                            syms.append((e.address, e.name.decode() if e.name
                                         else "ord%d" % e.ordinal))
                pe.close()
            except (OSError, pefile.PEFormatError):
                pass
            syms.sort()
            self._exports[path] = syms
        return self._exports[path]

    def name(self, addr):
        for lo, hi, path in self.mods:
            if lo <= addr < hi:
                mod = os.path.basename(path)
                rva = addr - lo
                if mod.lower() not in ("main.dll", "flower_kernel.dll", "dinput8.dll"):
                    best = None
                    for a, n in self.exports(path):
                        if a > rva:
                            break
                        best = (a, n)
                    if best and rva - best[0] < 0x4000:
                        return "%s!%s+0x%x" % (mod, best[1], rva - best[0])
                return "%s+0x%x" % (mod, rva)
        return "0x%x" % addr


def thread_ids(pid):
    snap = k32.CreateToolhelp32Snapshot(0x4, 0)  # TH32CS_SNAPTHREAD
    te = THREADENTRY32()
    te.dwSize = ctypes.sizeof(te)
    out = []
    ok = k32.Thread32First(snap, ctypes.byref(te))
    while ok:
        if te.th32OwnerProcessID == pid:
            out.append(te.th32ThreadID)
        ok = k32.Thread32Next(snap, ctypes.byref(te))
    k32.CloseHandle(snap)
    return out


def cpu_ms(h):
    c, e, k, u = u64(), u64(), u64(), u64()
    if not k32.GetThreadTimes(h, ctypes.byref(c), ctypes.byref(e), ctypes.byref(k),
                              ctypes.byref(u)):
        return None
    return k.value / 10000.0, u.value / 10000.0


def start_address(h):
    a = ctypes.c_void_p()
    if ntdll.NtQueryInformationThread(h, 9, ctypes.byref(a), ctypes.sizeof(a), None) != 0:
        return 0
    return a.value or 0


def stack_base(hproc, h):
    tbi = THREAD_BASIC_INFORMATION()
    if ntdll.NtQueryInformationThread(h, 0, ctypes.byref(tbi), ctypes.sizeof(tbi), None) != 0:
        return 0
    raw = read(hproc, tbi.TebBaseAddress + 8, 8)  # NT_TIB.StackBase
    return int.from_bytes(raw, "little") if len(raw) == 8 else 0


def description(h):
    p = ctypes.c_wchar_p()
    if k32.GetThreadDescription(h, ctypes.byref(p)) < 0 or not p.value:
        return ""
    s = p.value
    k32.LocalFree(ctypes.cast(p, ctypes.c_void_p))
    return s


def read(hproc, addr, n):
    buf = ctypes.create_string_buffer(n)
    got = ctypes.c_size_t()
    if not k32.ReadProcessMemory(hproc, addr, buf, n, ctypes.byref(got)):
        return b""
    return buf.raw[:got.value]


class Sampler:
    def __init__(self, hproc, mods):
        self.hproc, self.mods = hproc, mods
        self.buf = ctypes.create_string_buffer(CONTEXT_SIZE + 16)
        self.ctx = (ctypes.addressof(self.buf) + 15) & ~15

    def sample(self, h, stack_bytes, base=0):
        """(rip, rsp, stack words) with the thread suspended, or None; with a
        stack base, the words from rsp up to it (64 KB at most)"""
        if k32.SuspendThread(h) == 0xFFFFFFFF:
            return None
        try:
            ctypes.memset(self.ctx, 0, CONTEXT_SIZE)
            ctypes.c_uint32.from_address(self.ctx + OFF_FLAGS).value = CONTEXT_FLAGS
            if not k32.GetThreadContext(h, self.ctx):
                return None
            rip = ctypes.c_uint64.from_address(self.ctx + OFF_RIP).value
            rsp = ctypes.c_uint64.from_address(self.ctx + OFF_RSP).value
            if base:
                stack_bytes = min(base - rsp, 0x10000) if base > rsp else 0
            raw = read(self.hproc, rsp, stack_bytes) if stack_bytes > 0 else b""
        finally:
            k32.ResumeThread(h)
        words = [int.from_bytes(raw[i:i + 8], "little") for i in range(0, len(raw) - 7, 8)]
        return rip, rsp, words


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("pid", type=int)
    ap.add_argument("--ms", type=int, default=5000, help="the window (default 5000)")
    ap.add_argument("--top", type=int, default=6, help="threads to sample (default 6)")
    ap.add_argument("--every", type=float, default=2.0, help="ms between sample rounds")
    ap.add_argument("--stack", type=int, default=3, help="caller addresses to keep")
    ap.add_argument("--sites", type=int, default=10, help="sites to list a thread")
    ap.add_argument("--entry", action="store_true",
                    help="each sampled thread's entry chain, from its whole stack")
    a = ap.parse_args()

    hproc = k32.OpenProcess(0x400 | 0x10, False, a.pid)  # query information, vm read
    if not hproc:
        sys.exit("OpenProcess %d: error %d" % (a.pid, ctypes.get_last_error()))
    mods = Modules(hproc)
    threads = {}
    for tid in thread_ids(a.pid):
        h = k32.OpenThread(THREAD_ACCESS, False, tid)
        if h:
            threads[tid] = h

    # a first second picks the busiest threads to sample
    t0 = {tid: cpu_ms(h) for tid, h in threads.items()}
    time.sleep(1.0)
    t1 = {tid: cpu_ms(h) for tid, h in threads.items()}
    busy = sorted(threads, key=lambda t: -(sum(t1[t] or (0, 0)) - sum(t0[t] or (0, 0))))
    picked = busy[:a.top]

    sampler = Sampler(hproc, mods)
    hist = {tid: collections.Counter() for tid in picked}
    chains = {tid: collections.defaultdict(collections.Counter) for tid in picked}
    rounds = 0
    w0 = {tid: cpu_ms(h) for tid, h in threads.items()}
    q0 = time.perf_counter()
    end = q0 + a.ms / 1000.0
    while time.perf_counter() < end:
        for tid in picked:
            s = sampler.sample(threads[tid], 512 if a.stack else 0)
            if not s:
                continue
            rip, _rsp, words = s
            callers = tuple([w for w in words if w != rip and mods.is_code(w)][:a.stack])
            hist[tid][rip] += 1
            chains[tid][rip][callers] += 1
        rounds += 1
        time.sleep(a.every / 1000.0)
    secs = time.perf_counter() - q0
    w1 = {tid: cpu_ms(h) for tid, h in threads.items()}

    print("%d threads, window %.2f s, %d sample rounds" % (len(threads), secs, rounds))
    print("%7s %8s %8s %6s %4s  %-44s %s" % ("tid", "user ms", "kern ms", "core%", "pri",
                                             "start", "description"))
    total = 0.0
    rows = []
    for tid, h in threads.items():
        if not w0[tid] or not w1[tid]:
            continue
        dk, du = w1[tid][0] - w0[tid][0], w1[tid][1] - w0[tid][1]
        total += dk + du
        rows.append((dk + du, tid, du, dk, h))
    rows.sort(reverse=True)
    for cpu, tid, du, dk, h in rows:
        if cpu < 0.5 and tid not in picked:
            continue
        print("%7d %8.1f %8.1f %6.1f %4d  %-44s %s" % (
            tid, du, dk, 100.0 * cpu / (secs * 1000.0), k32.GetThreadPriority(h),
            mods.name(start_address(h)), description(h)))
    print("all threads: %.1f ms of CPU in %.2f s = %.2f cores"
          % (total, secs, total / (secs * 1000.0)))

    for tid in picked:
        n = sum(hist[tid].values())
        if not n:
            continue
        h = threads[tid]
        print("\nthread %d (%s), %d samples:" % (tid, mods.name(start_address(h)), n))
        for rip, c in hist[tid].most_common(a.sites):
            top = chains[tid][rip].most_common(1)[0][0]
            print("  %5.1f%%  %-44s%s" % (100.0 * c / n, mods.name(rip), "".join(
                " <- " + mods.name(x) for x in top)))
        if a.entry:
            base = stack_base(hproc, h)
            s = sampler.sample(h, 0, base) if base else None
            if s:
                codes = [w for w in s[2] if mods.is_code(w)]
                print("  entry chain (deepest last): %s"
                      % " <- ".join(mods.name(x) for x in codes[-5:]))
    for h in threads.values():
        k32.CloseHandle(h)
    k32.CloseHandle(hproc)


if __name__ == "__main__":
    main()
