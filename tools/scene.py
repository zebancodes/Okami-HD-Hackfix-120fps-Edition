#!/usr/bin/env python3
"""Drive the game for in-game tests without a player.

The patch's scene control ([Scene] Control=1, dinput8_proxy.cpp "Scene
control") runs commands from <game>\\okami_scene\\cmd.txt: the draw distance,
the rate, frame work measures, screenshots, the fog, Amaterasu's position.
This drives it, and gives the game keys and mouse moves through SendInput,
only ever while okami.exe owns the foreground window (anything else is
refused, so no key can land in another program).

    python tools/scene.py launch [--set Section.Key=Value ...] [--aside FILE ...]
        back up okami_hackfix.ini, write the test ini (the player's, plus
        [Scene] Control=1), set aside other add-ons named (relimiter.addon64:
        a frame limiter holds the frame and hides what the game costs), start
        the game through Steam, wait for the patch
    python tools/scene.py load [SLOT]    the menus from the boot to a loaded save
    python tools/scene.py goto X Z [--tol 120] [--max 40]
        steer Amaterasu to world (X, Z) with W and mouse turns, measured
        from her position; stops at a loading screen (a new area)
    python tools/scene.py cmd "dd 3" "wait 2000" "shot field_x3" ...
    python tools/scene.py shot NAME [--width 1280] [--nits 203]
    python tools/scene.py key enter|esc|up|down|left|right|f|w|... [--hold 90]
                                [--times 1] [--gap 500]
    python tools/scene.py mouse DX DY [--steps 20] [--gap 10]
    python tools/scene.py focus          bring the game to the front if it can
    python tools/scene.py sweep [--factors 1,2,3,4,5,6] [--headings 1]
                                [--turn 0] [--settle 3000] [--work 4000]
                                [--prefix sweep]
        for each heading, each factor: dd, settle, a frame work measure and
        a shot; between headings a mouse turn of --turn
    python tools/scene.py status
    python tools/scene.py quit           close the game, restore the ini,
                                         archive the log and shots in
                                         .sessions/<time>/

Run it with the repo's .venv python. A session is open from `launch` to
`quit`; `launch` refuses while one is (the player's ini is in
okami_scene\\okami_hackfix.ini.player until `quit` puts it back).
"""
import argparse
import ctypes
import json
import math
import os
import shutil
import subprocess
import sys
import time
from ctypes import wintypes

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from gamedir import GAME  # noqa: E402

SCENE = os.path.join(GAME, "okami_scene")
INI = os.path.join(GAME, "okami_hackfix.ini")
BACKUP = os.path.join(SCENE, "okami_hackfix.ini.player")
ABSENT = os.path.join(SCENE, "okami_hackfix.ini.absent")
LOG = os.path.join(GAME, "okami_hackfix.log")
SESSIONS = os.path.join(ROOT, ".sessions")
STEAM_APP = "587620"

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

# --------------------------------------------------------------------------
# processes and windows


def game_pids():
    out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq okami.exe", "/FO", "CSV", "/NH"],
                         capture_output=True, text=True).stdout
    pids = []
    for line in out.splitlines():
        parts = [p.strip('"') for p in line.split('","')]
        if len(parts) > 1 and parts[0].lower().strip('"') == "okami.exe":
            pids.append(int(parts[1]))
    return pids


def steam_running():
    out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq steam.exe", "/FO", "CSV", "/NH"],
                         capture_output=True, text=True).stdout
    return "steam.exe" in out.lower()


def ready_pid():
    path = os.path.join(SCENE, "ready.txt")
    if not os.path.exists(path):
        return None
    for line in open(path):
        if line.startswith("pid "):
            return int(line.split()[1])
    return None


def window_pid(hwnd):
    pid = wintypes.DWORD()
    user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
    return pid.value


def game_window(pid):
    found = []
    WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def cb(hwnd, _lp):
        if window_pid(hwnd) == pid and user32.IsWindowVisible(hwnd) and not user32.GetWindow(
                hwnd, 4):  # GW_OWNER
            found.append(hwnd)
        return True

    user32.EnumWindows(WNDENUMPROC(cb), 0)
    return found[0] if found else None


def game_in_front(pid):
    hwnd = user32.GetForegroundWindow()
    return bool(hwnd) and window_pid(hwnd) == pid


def bring_to_front(pid):
    hwnd = game_window(pid)
    if not hwnd:
        return False
    fg = user32.GetForegroundWindow()
    fg_thread = user32.GetWindowThreadProcessId(fg, None) if fg else 0
    me = kernel32.GetCurrentThreadId()
    if fg_thread and fg_thread != me:
        user32.AttachThreadInput(me, fg_thread, True)
    user32.ShowWindow(hwnd, 9)  # SW_RESTORE
    user32.SetForegroundWindow(hwnd)
    if fg_thread and fg_thread != me:
        user32.AttachThreadInput(me, fg_thread, False)
    time.sleep(0.3)
    return game_in_front(pid)


# --------------------------------------------------------------------------
# SendInput

ULONG_PTR = ctypes.c_size_t


class MOUSEINPUT(ctypes.Structure):
    _fields_ = [("dx", wintypes.LONG), ("dy", wintypes.LONG), ("mouseData", wintypes.DWORD),
                ("dwFlags", wintypes.DWORD), ("time", wintypes.DWORD), ("dwExtraInfo", ULONG_PTR)]


class KEYBDINPUT(ctypes.Structure):
    _fields_ = [("wVk", wintypes.WORD), ("wScan", wintypes.WORD), ("dwFlags", wintypes.DWORD),
                ("time", wintypes.DWORD), ("dwExtraInfo", ULONG_PTR)]


class HARDWAREINPUT(ctypes.Structure):
    _fields_ = [("uMsg", wintypes.DWORD), ("wParamL", wintypes.WORD), ("wParamH", wintypes.WORD)]


class _INPUTUNION(ctypes.Union):
    _fields_ = [("mi", MOUSEINPUT), ("ki", KEYBDINPUT), ("hi", HARDWAREINPUT)]


class INPUT(ctypes.Structure):
    _fields_ = [("type", wintypes.DWORD), ("u", _INPUTUNION)]


user32.SendInput.argtypes = [wintypes.UINT, ctypes.POINTER(INPUT), ctypes.c_int]
user32.SendInput.restype = wintypes.UINT

KEYEVENTF_EXTENDEDKEY, KEYEVENTF_KEYUP, KEYEVENTF_SCANCODE = 0x1, 0x2, 0x8
MOUSEEVENTF_MOVE = 0x1
# set-1 scan codes (DirectInput's DIK_ values), (code, extended)
KEYS = {
    "esc": (0x01, False), "escape": (0x01, False), "backspace": (0x0E, False),
    "tab": (0x0F, False), "enter": (0x1C, False), "space": (0x39, False),
    "lctrl": (0x1D, False), "rctrl": (0x1D, True), "lshift": (0x2A, False),
    "rshift": (0x36, False), "up": (0x48, True), "down": (0x50, True), "left": (0x4B, True),
    "right": (0x4D, True), "q": (0x10, False), "w": (0x11, False), "e": (0x12, False),
    "a": (0x1E, False), "s": (0x1F, False), "d": (0x20, False), "f": (0x21, False),
    "c": (0x2E, False), "v": (0x2F, False), "b": (0x30, False),
}
for _i in range(10):
    KEYS["f%d" % (_i + 1)] = (0x3B + _i, False)
KEYS["f11"], KEYS["f12"] = (0x57, False), (0x58, False)


def send(inputs):
    arr = (INPUT * len(inputs))(*inputs)
    n = user32.SendInput(len(inputs), arr, ctypes.sizeof(INPUT))
    if n != len(inputs):
        raise OSError("SendInput sent %d of %d (error %d)" % (n, len(inputs),
                                                              ctypes.get_last_error()))


def key_event(name, up):
    code, ext = KEYS[name]
    flags = KEYEVENTF_SCANCODE | (KEYEVENTF_EXTENDEDKEY if ext else 0) | (KEYEVENTF_KEYUP if up
                                                                         else 0)
    i = INPUT(type=1)
    i.u.ki = KEYBDINPUT(0, code, flags, 0, 0)
    return i


def require_front(pid):
    if not pid or pid not in game_pids():
        sys.exit("the game is not running")
    if not game_in_front(pid):
        sys.exit("refused: okami.exe is not the foreground window (run `focus`, or click the "
                 "game); no input was sent")


def press(pid, name, hold_ms=90, times=1, gap_ms=500):
    if name not in KEYS:
        sys.exit("unknown key %s (have: %s)" % (name, ", ".join(sorted(KEYS))))
    for t in range(times):
        require_front(pid)
        send([key_event(name, False)])
        time.sleep(hold_ms / 1000.0)
        send([key_event(name, True)])
        if t + 1 < times:
            time.sleep(gap_ms / 1000.0)


def mouse_move(pid, dx, dy, steps=20, gap_ms=10):
    done_x = done_y = 0
    for s in range(1, steps + 1):
        require_front(pid)
        tx, ty = dx * s // steps, dy * s // steps
        i = INPUT(type=0)
        i.u.mi = MOUSEINPUT(tx - done_x, ty - done_y, 0, MOUSEEVENTF_MOVE, 0, 0)
        send([i])
        done_x, done_y = tx, ty
        time.sleep(gap_ms / 1000.0)


# --------------------------------------------------------------------------
# the scene commands


def command_timeout(lines):
    t = 15.0
    for ln in lines:
        parts = ln.split()
        if parts and parts[0] in ("wait", "work") and len(parts) > 1:
            t += int(parts[1]) / 1000.0
        elif parts and parts[0] == "shot":
            t += 20.0
    return t


def run_commands(lines, quiet=False):
    pid = ready_pid()
    if not pid or pid not in game_pids():
        sys.exit("no scene session: run `launch` first")
    token = "%d" % (time.time() * 1000)
    tmp = os.path.join(SCENE, "cmd.tmp")
    with open(tmp, "w") as f:
        f.write("id %s\n" % token)
        for ln in lines:
            f.write(ln + "\n")
    done = os.path.join(SCENE, "done-%s.txt" % token)
    os.replace(tmp, os.path.join(SCENE, "cmd.txt"))
    deadline = time.time() + command_timeout(lines)
    while not os.path.exists(done):
        if time.time() > deadline:
            sys.exit("no answer to batch %s in %.0f s" % (token, command_timeout(lines)))
        if pid not in game_pids():
            sys.exit("the game exited while batch %s ran" % token)
        time.sleep(0.1)
    results = open(done).read().splitlines()
    os.remove(done)
    if not quiet:
        for r in results:
            print(r)
    return results


# --------------------------------------------------------------------------
# the subcommands


def ini_set(section, key, value):
    if not kernel32.WritePrivateProfileStringW(section, key, value, INI):
        raise OSError("could not write %s.%s to %s" % (section, key, INI))


ASIDE = os.path.join(SCENE, "aside.txt")  # files set aside for the session, one a line


def restore_aside():
    if not os.path.exists(ASIDE):
        return
    for name in open(ASIDE).read().split():
        src = os.path.join(GAME, name + ".scene-aside")
        if os.path.exists(src):
            os.replace(src, os.path.join(GAME, name))
            print("put %s back" % name)
    os.remove(ASIDE)


def cmd_launch(args):
    if os.path.exists(BACKUP) or os.path.exists(ABSENT):
        sys.exit("a session is open (the player's ini is saved in %s): run `quit` first" % SCENE)
    if game_pids():
        sys.exit("the game is already running; close it first")
    if not steam_running():
        sys.exit("Steam is not running")
    for name in args.aside or []:
        if os.path.basename(name) != name or not os.path.exists(os.path.join(GAME, name)):
            sys.exit("--aside %s: no such file in the game folder" % name)
        if os.path.exists(os.path.join(GAME, name + ".scene-aside")):
            sys.exit("--aside %s: %s.scene-aside is already there (a session that was never "
                     "quit?)" % (name, name))
    os.makedirs(os.path.join(SCENE, "shots"), exist_ok=True)
    for name in os.listdir(SCENE):
        p = os.path.join(SCENE, name)
        if os.path.isfile(p):
            os.remove(p)
    for name in os.listdir(os.path.join(SCENE, "shots")):
        os.remove(os.path.join(SCENE, "shots", name))
    if os.path.exists(INI):
        shutil.copy2(INI, BACKUP)
    else:
        open(ABSENT, "w").close()
    # other add-ons set aside for the session (a frame limiter would hold
    # the frame and hide what the game's own work costs); quit puts them back
    if args.aside:
        with open(ASIDE, "w") as f:
            f.write("\n".join(args.aside) + "\n")
        for name in args.aside:
            os.replace(os.path.join(GAME, name), os.path.join(GAME, name + ".scene-aside"))
            print("set %s aside for the session" % name)
    ini_set("Scene", "Control", "1")
    for s in args.set or []:
        k, _, v = s.partition("=")
        sec, _, key = k.partition(".")
        if not key:
            sys.exit("--set wants Section.Key=Value, not %s" % s)
        ini_set(sec, key, v)
    os.startfile("steam://rungameid/%s" % STEAM_APP)
    print("asked Steam to start the game; waiting for the patch ...")
    deadline = time.time() + args.timeout
    while ready_pid() is None:
        if time.time() > deadline:
            sys.exit("no okami_scene\\ready.txt in %d s (is the patch's DLL in the game folder?)"
                     % args.timeout)
        time.sleep(0.5)
    pid = ready_pid()
    print("ready: pid %d (%s)" % (pid, open(os.path.join(SCENE, "ready.txt")).read().replace(
        "\n", "; ").strip("; ")))


def cmd_cmd(args):
    run_commands(args.lines)


def cmd_shot(args):
    run_commands(["shot %s %d %g" % (args.name, args.width, args.nits)])


def cmd_key(args):
    press(ready_pid(), args.name.lower(), args.hold, args.times, args.gap)
    print("pressed %s x%d" % (args.name, args.times))


def cmd_mouse(args):
    mouse_move(ready_pid(), args.dx, args.dy, args.steps, args.gap)
    print("moved the mouse %d, %d" % (args.dx, args.dy))


def cmd_focus(_args):
    pid = ready_pid()
    if not pid or pid not in game_pids():
        sys.exit("the game is not running")
    print("in front" if game_in_front(pid) or bring_to_front(pid) else
          "could not bring the game to the front: click its window")


class FILETIME(ctypes.Structure):
    _fields_ = [("lo", wintypes.DWORD), ("hi", wintypes.DWORD)]


def process_cpu_ms(pid):
    """The process's CPU time so far (all threads, user + kernel), in ms: a
    wait that sleeps costs none, so per frame it is the work, wherever the
    game or another layer waits inside the frame"""
    h = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not h:
        return None
    c, e, k, u = FILETIME(), FILETIME(), FILETIME(), FILETIME()
    ok = kernel32.GetProcessTimes(h, ctypes.byref(c), ctypes.byref(e), ctypes.byref(k),
                                  ctypes.byref(u))
    kernel32.CloseHandle(h)
    if not ok:
        return None
    return (((k.hi << 32) | k.lo) + ((u.hi << 32) | u.lo)) / 10000.0


def gpu_sample():
    try:
        out = subprocess.run(["nvidia-smi", "--query-gpu=utilization.gpu,clocks.gr",
                              "--format=csv,noheader,nounits"], capture_output=True, text=True,
                             timeout=5).stdout.strip().splitlines()
        util, clock = (v.strip() for v in out[0].split(","))
        return "GPU %s%% at %s MHz" % (util, clock)
    except (OSError, ValueError, IndexError, subprocess.SubprocessError):
        return "GPU ?"


def measured_work(pid, ms):
    """`work ms`, with the process's CPU time a frame and a GPU sample"""
    run_commands(["wait 1000"], quiet=True)  # a shot's encoder thread is done by then
    c0 = process_cpu_ms(pid)
    res = run_commands(["work %d" % ms], quiet=True)
    c1 = process_cpu_ms(pid)
    gpu = gpu_sample()
    line = res[0] if res else "?"
    frames = 0
    try:
        frames = int(line.split(": ", 1)[1].split()[0])
    except (IndexError, ValueError):
        pass
    cpu = "CPU %.2f ms a frame" % ((c1 - c0) / frames) if frames and c0 is not None and \
        c1 is not None else "CPU ?"
    return line, cpu, gpu


def cmd_sweep(args):
    """Each factor's shot comes with a shot at the first factor taken just
    before it (`..ref`), so the pair differs by the factor and a few seconds
    of the scene's own motion (grass, water, cloud shadows, the day's light);
    two shots at the first factor the same time apart (`..a`, `..b`) give
    that motion alone, compare_shots.py's noise floor."""
    pid = ready_pid()
    factors = [int(f) for f in args.factors.split(",")]
    base = factors[0]
    summary = {"factors": factors, "headings": args.headings, "runs": []}
    summary["fog"] = run_commands(["fog", "pos", "state"], quiet=True)
    print("\n".join(summary["fog"]))
    p = args.prefix
    for h in range(args.headings):
        res = run_commands(["dd %d" % base, "wait %d" % args.settle,
                            "shot %s_h%d_x%da" % (p, h, base), "wait %d" % args.settle,
                            "shot %s_h%d_x%db" % (p, h, base)], quiet=True)
        work, cpu, gpu = measured_work(pid, args.work)
        summary["runs"].append({"heading": h, "factor": base, "results": res + [work, cpu, gpu]})
        print("h%d x%d: %s | %s | %s" % (h, base, cpu, gpu, work.split(": ", 1)[-1]))
        for k in factors[1:]:
            res = run_commands(["dd %d" % base, "wait %d" % args.settle,
                                "shot %s_h%d_x%dref" % (p, h, k), "dd %d" % k,
                                "wait %d" % args.settle, "shot %s_h%d_x%d" % (p, h, k)],
                               quiet=True)
            work, cpu, gpu = measured_work(pid, args.work)
            summary["runs"].append({"heading": h, "factor": k, "results": res + [work, cpu, gpu]})
            print("h%d x%d: %s | %s | %s" % (h, k, cpu, gpu, work.split(": ", 1)[-1]))
            bad = [r for r in res if r.startswith("error")]
            if bad:
                print("   " + "\n   ".join(bad))
        if h + 1 < args.headings and args.turn:
            run_commands(["dd %d" % base], quiet=True)
            mouse_move(pid, args.turn, 0, steps=40, gap_ms=10)
            time.sleep(1.0)
    out = os.path.join(SCENE, "%s_summary.json" % args.prefix)
    json.dump(summary, open(out, "w"), indent=1)
    print("summary: %s" % out)


def get_pos():
    r = run_commands(["pos"], quiet=True)
    parts = r[0].split() if r else []
    if len(parts) < 5 or parts[2] == "none":
        return None
    return float(parts[2]), float(parts[3]), float(parts[4])


def heading(dx, dz):
    return math.degrees(math.atan2(dx, dz))


def wrap(a):
    return (a + 180.0) % 360.0 - 180.0


def loads_logged():
    if not os.path.exists(LOG):
        return 0
    return sum(1 for ln in open(LOG, errors="replace") if "loading screen:" in ln)


def run_forward(pid, ms):
    """(position before, position after) a run of ms with W"""
    p0 = get_pos()
    press(pid, "w", hold_ms=ms)
    time.sleep(0.15)
    return p0, get_pos()


def cmd_goto(args):
    """Steer Amaterasu to world (X, Z): the camera's facing from a short run
    with W, a mouse turn by the angle to the target, a run, again. The first
    two runs, either side of a known mouse turn, calibrate the turn's degrees
    per count (and its sign). Stops on arrival, after --max steps, or when a
    loading screen shows the area changed."""
    pid = ready_pid()
    loads0 = loads_logged()
    test = 460
    a0, a1 = run_forward(pid, 500)
    mouse_move(pid, test, 0, steps=20, gap_ms=10)
    time.sleep(0.3)
    b0, b1 = run_forward(pid, 500)
    if None in (a0, a1, b0, b1):
        sys.exit("no position (not in play?)")
    f1 = (a1[0] - a0[0], a1[2] - a0[2])
    f2 = (b1[0] - b0[0], b1[2] - b0[2])
    deg_per_count = 35.0 / 800.0
    if math.hypot(*f1) > 20 and math.hypot(*f2) > 20:
        measured = wrap(heading(*f2) - heading(*f1)) / test
        if 0.01 < abs(measured) < 0.2:
            deg_per_count = measured
    print("calibrated: %.4f degrees a mouse count" % deg_per_count)
    pos, f = b1, f2
    for step in range(args.max):
        if loads_logged() > loads0:
            print("the area changed (a loading screen) at step %d" % step)
            return
        dx, dz = args.x - pos[0], args.z - pos[2]
        dist = math.hypot(dx, dz)
        if dist < args.tol:
            print("arrived at (%.0f, %.0f), %.0f from the target" % (pos[0], pos[2], dist))
            return
        turn = wrap(heading(dx, dz) - heading(*f)) if f else 0.0
        counts = int(round(turn / deg_per_count))
        if abs(counts) > 8:
            mouse_move(pid, counts, 0, steps=max(10, abs(counts) // 40), gap_ms=10)
            time.sleep(0.25)
        hold = int(min(max(dist / 150.0, 0.4), 2.0) * 1000)
        p0, p1 = run_forward(pid, hold)
        if p0 is None or p1 is None:  # no player: a load (a new area) began
            print("no position at step %d: a loading screen (a new area)" % step)
            return
        mv = (p1[0] - p0[0], p1[2] - p0[2])
        print("step %d: (%.0f, %.0f), %.0f to go, turned %+.0f deg, moved %.0f" % (
            step, pos[0], pos[2], dist, turn, math.hypot(*mv)))
        pos = p1
        if math.hypot(*mv) < 30:  # blocked: look 60 degrees aside and measure again
            mouse_move(pid, int(60 / deg_per_count), 0, steps=20, gap_ms=10)
            time.sleep(0.25)
            q0, q1 = run_forward(pid, 600)
            f = (q1[0] - q0[0], q1[2] - q0[2])
            pos = q1
        else:
            f = mv
    print("gave up after %d steps at (%.0f, %.0f)" % (args.max, pos[0], pos[2]))


def cmd_load(args):
    """From the boot to a loaded save: the menu sequence calibrated on
    2026-11-26 (the story scroll, the title, Continue, the slot list with the
    cursor on 5, Yes). Run right after `launch`."""
    pid = ready_pid()
    steps = [("wait", 26000), ("key", "enter"), ("wait", 7000), ("key", "enter"),
             ("wait", 2500), ("key", "enter"), ("wait", 2500)]
    for kind, v in steps:
        if kind == "wait":
            run_commands(["wait %d" % v], quiet=True)
        else:
            press(pid, v, hold_ms=150)
    move = args.slot - 5
    if move:
        press(pid, "down" if move > 0 else "up", hold_ms=100, times=abs(move), gap_ms=400)
        run_commands(["wait 800"], quiet=True)
    press(pid, "enter", hold_ms=150)
    run_commands(["wait 1500"], quiet=True)
    press(pid, "enter", hold_ms=150)
    res = run_commands(["wait 11000", "pos", "fog", "state"], quiet=True)
    print("\n".join(res[1:]))
    # in the menus the position reads (0, 0.5, 0) (seen 2026-11-27, a press
    # lost during the boot)
    words = res[1].split()
    try:
        x, z = float(words[2]), float(words[4])
    except (IndexError, ValueError):
        x = z = 0.0
    if not res[1].startswith("ok pos") or "none" in res[1] or (abs(x) < 1 and abs(z) < 1):
        sys.exit("not in play after the load (still in the menus?): look with `shot`")


def cmd_status(_args):
    pid = ready_pid()
    alive = pid in game_pids() if pid else False
    print("session: %s" % ("open" if os.path.exists(BACKUP) or os.path.exists(ABSENT) else
                           "none"))
    print("game: %s" % (("pid %d, %s" % (pid, "in front" if game_in_front(pid) else
                                         "in the background")) if alive else "not running"))
    if os.path.exists(LOG):
        lines = open(LOG, errors="replace").read().splitlines()
        print("log (last 12 lines):")
        for ln in lines[-12:]:
            print("  " + ln)


def cmd_quit(args):
    pid = ready_pid()
    for p in game_pids():
        if pid is None or p == pid or args.any:
            subprocess.run(["taskkill", "/PID", str(p), "/F"], capture_output=True)
    for _ in range(50):
        if not game_pids():
            break
        time.sleep(0.2)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    dest = os.path.join(SESSIONS, stamp)
    os.makedirs(dest, exist_ok=True)
    if os.path.exists(LOG):
        shutil.copy2(LOG, os.path.join(dest, "okami_hackfix.log"))
    if os.path.isdir(SCENE):
        for name in os.listdir(SCENE):
            p = os.path.join(SCENE, name)
            if os.path.isfile(p) and name.endswith((".json", ".txt")) and name != "ready.txt":
                shutil.copy2(p, os.path.join(dest, name))
        shots = os.path.join(SCENE, "shots")
        if os.path.isdir(shots) and os.listdir(shots):
            shutil.copytree(shots, os.path.join(dest, "shots"), dirs_exist_ok=True)
    restore_aside()
    if os.path.exists(BACKUP):
        os.replace(BACKUP, INI)
        print("restored the player's okami_hackfix.ini")
    elif os.path.exists(ABSENT):
        if os.path.exists(INI):
            os.remove(INI)
        os.remove(ABSENT)
        print("removed the test ini (there was none before)")
    if os.path.isdir(SCENE):
        shutil.rmtree(SCENE, ignore_errors=True)
    print("archived in %s" % dest)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="what", required=True)
    p = sub.add_parser("launch")
    p.add_argument("--set", action="append", help="Section.Key=Value for the test ini")
    p.add_argument("--aside", action="append", help="a file in the game folder to set aside "
                   "for the session (e.g. relimiter.addon64); quit puts it back")
    p.add_argument("--timeout", type=int, default=180)
    p.set_defaults(fn=cmd_launch)
    p = sub.add_parser("cmd")
    p.add_argument("lines", nargs="+")
    p.set_defaults(fn=cmd_cmd)
    p = sub.add_parser("shot")
    p.add_argument("name")
    p.add_argument("--width", type=int, default=1280)
    p.add_argument("--nits", type=float, default=203.0)
    p.set_defaults(fn=cmd_shot)
    p = sub.add_parser("key")
    p.add_argument("name")
    p.add_argument("--hold", type=int, default=90)
    p.add_argument("--times", type=int, default=1)
    p.add_argument("--gap", type=int, default=500)
    p.set_defaults(fn=cmd_key)
    p = sub.add_parser("mouse")
    p.add_argument("dx", type=int)
    p.add_argument("dy", type=int)
    p.add_argument("--steps", type=int, default=20)
    p.add_argument("--gap", type=int, default=10)
    p.set_defaults(fn=cmd_mouse)
    p = sub.add_parser("focus")
    p.set_defaults(fn=cmd_focus)
    p = sub.add_parser("sweep")
    p.add_argument("--factors", default="1,2,3,4,5,6")
    p.add_argument("--headings", type=int, default=1)
    p.add_argument("--turn", type=int, default=0, help="mouse dx between headings")
    p.add_argument("--settle", type=int, default=3000)
    p.add_argument("--work", type=int, default=4000)
    p.add_argument("--prefix", default="sweep")
    p.set_defaults(fn=cmd_sweep)
    p = sub.add_parser("load")
    p.add_argument("slot", type=int, nargs="?", default=5)
    p.set_defaults(fn=cmd_load)
    p = sub.add_parser("goto")
    p.add_argument("x", type=float)
    p.add_argument("z", type=float)
    p.add_argument("--tol", type=float, default=120.0)
    p.add_argument("--max", type=int, default=40)
    p.set_defaults(fn=cmd_goto)
    p = sub.add_parser("status")
    p.set_defaults(fn=cmd_status)
    p = sub.add_parser("quit")
    p.add_argument("--any", action="store_true", help="also close an okami.exe the session "
                   "did not start")
    p.set_defaults(fn=cmd_quit)
    args = ap.parse_args()
    args.fn(args)


if __name__ == "__main__":
    main()
