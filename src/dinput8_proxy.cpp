// DINPUT8 proxy for Okami HD -- 60 FPS unlock
//
// Loaded as `DINPUT8.dll` next to okami.exe because flower_kernel.dll imports
// DirectInput8Create by name. Forwards that call to the real system
// dinput8.dll (or another proxy, see okami.ini) and applies a runtime patch
// set to the game:
//
//   1. Disable the PS2 display mode (SetPs2DispMode(false)). The PC port
//      boots in PS2 presentation mode, which is what locks the engine at
//      30 Hz with its native step configuration.
//   2. Force the engine's 60 fps configuration byte to 1. Every flower_tick
//      then writes fps=60 and timeScale=0.5, which keeps game-time running at
//      real speed at double the tick rate. The game's own writes to that
//      byte are pointed at a private shadow byte (src/shadow_mode.h), which
//      keeps the stock game's 30/60 Hz context; if the table does not match
//      the build, the `mov byte ptr [mode], 2` immediates are rewritten to 1.
//   3. Hook the swap chain's Present (IDXGISwapChain vtable slot 8): present
//      without a vblank wait and enforce a 16.667 ms game-step grid with a
//      high-resolution timer. The stock present path is what paces the game
//      at 30 steps/s; the game's host loop only drains flower_tick().
//   4. Set the config refresh rate to 60 through SystemConfig::SetRefleshRate.
//
// Every engine symbol is resolved by export name at runtime and every code
// site is verified before it is written, so a mismatched game build leaves
// the game untouched (stock 30 fps) instead of corrupting it. The patch is
// applied in memory only; no game files are modified.

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>  // REFIID, LPUNKNOWN
#include <dxgi.h>
#include <d3d11.h>     // the scene control's screenshots (shotOnPresent)
#include <wincodec.h>  // their PNG encoder (WIC)
#include <mmsystem.h>  // timeBeginPeriod
#include <tlhelp32.h>  // thread snapshots, for suspendOthers

#include <algorithm>  // nth_element, for the wake margin
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>  // std::size
#include <new>     // std::nothrow, for the shot's hand-off
#include <string>  // OkamiPopInRoomTest's file names
#include <vector>  // OkamiShotSelfTest's frames

#include "frame_time_clock.h"

static FrameTimeClock g_frameClock = {};
static bool g_fcHooked = false;  // the per-tick hook keeps the counters

#define OKAMI_HACKFIX_VERSION "2.0.0"

static bool readableRange(const void* p, size_t n);  // defined with the probes
static uint8_t* allocNear(uint8_t* nearTo, size_t size);  // defined with the patch helpers
static void freeNear(void* p);                            // gives an allocNear block back
static void updateSlowFrame();  // defined with the frame-counter oscillators
static void logFixState(const char* why);  // defined with the A/B mute flags
static bool applyShadowMode(bool on);  // defined with the shadow mode byte
static void updateTurnPairs();  // defined with the turn rate
static void updateCameraFollow(bool on, float ts);  // defined with the camera follow
static void updateSpeedFix();   // defined with the movement fixes; per tick under VariableDt
static void updateIntegerSkips(uint32_t fc, bool dupFrame);  // data-only F1 gate
static void updateMenuTransitions(uint32_t fc, bool dupFrame);  // M2 menu transitions: pool data and field watch, per tick
static const char* menuTransitionState();
static void updateWorldAnims(bool dupFrame);  // world animations: each group's per-tick pool data
static void rescaleLiveVelocities(bool dupFrame);  // pl00 +E48, wp1b/wp1c, villager pushes: s_now / s_prev
static void updateVariableConsumers(uint32_t fc, bool dupFrame);
static void updateExactTriggers(bool dupFrame);  // exact triggers: the cut step and ACTIVE, per tick
static const char* exactTriggerState();
static void updateTaskWaits(uint32_t fc, bool dupFrame);  // task waits: the skip byte, per tick
static const char* worldAnimState();
static void updateDayClock(uint32_t fc, bool dupFrame);  // data-only day/night gate
static void dayClockOnTick(LONGLONG now);  // its field watch, from the per-tick hook
static void constPoolsOnTick();  // phase steps and decays at the stock context's rate
#ifdef OKAMI_TRACER
static void tracerLoadConfig(const char* ini);  // src/tracer_runtime.h
static bool tracerOverlay(char* line, size_t n, double tickHz);
#endif

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// ---------------------------------------------------------------------------
// Logging (okami_hackfix.log next to the DLL)
// ---------------------------------------------------------------------------

static FILE* g_log = nullptr;
static SRWLOCK g_logLock = SRWLOCK_INIT;
static LONGLONG g_startTicks = 0;
static LONGLONG g_qpcFreq = 1;

static LONGLONG qpc() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

static thread_local int t_inLog = 0;

static void logf(const char* fmt, ...) {
    if (t_inLog) {
        return;  // re-entered on the same thread (fault inside a log call)
    }
    t_inLog = 1;
    AcquireSRWLockExclusive(&g_logLock);
    if (g_log) {
        double t = (double)(qpc() - g_startTicks) / (double)g_qpcFreq;
        fprintf(g_log, "[%9.3f] ", t);
        va_list ap;
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fputc('\n', g_log);
        fflush(g_log);
    }
    ReleaseSRWLockExclusive(&g_logLock);
    t_inLog = 0;
}

// ---------------------------------------------------------------------------
// Fault guard
//
// A few callbacks run on the game's own threads and read game memory that can
// be freed under them (the harness's player, the task and gate tracers, the
// diagnostics). A fault in one must end that callback, not the game:
// guardedCall(fn, arg) runs fn(arg) and returns 0, or the exception code of a
// hardware fault that ended it early.
//
// Compilers that target the MSVC ABI (cl, clang-cl, clang with an -msvc
// triple) have __try/__except for this. GCC has no structured exception
// handling syntax at all, so there a vectored handler does the same job:
// guardedCall captures its own context on entry, and a fault on the same
// thread while fn runs resumes at that capture with the fault's code set --
// what __except does, minus the unwind, which nothing guarded here needs (no
// destructors, no __finally). Only hardware faults are taken: a software
// exception (a C++ throw, OutputDebugString's) goes on to whatever handles it,
// as it would with __try around it. Defining OKAMI_VEH_GUARD builds the GCC
// path with any compiler, so it can be tested where there is no GCC.
// ---------------------------------------------------------------------------

typedef void (*GuardedFn)(void* arg);

#if defined(_MSC_VER) && !defined(OKAMI_VEH_GUARD)
static DWORD guardedCall(GuardedFn fn, void* arg) {
    DWORD code = 0;
    __try {
        fn(arg);
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    return code;
}
#else
struct FaultGuard {
    CONTEXT resume;       // captured on entry to guardedCall
    FaultGuard* outer;    // the guard this one is nested in, if any
    volatile DWORD code;  // set by the handler just before it resumes
};
static DWORD g_guardTls = TLS_OUT_OF_INDEXES;
static INIT_ONCE g_guardOnce = INIT_ONCE_STATIC_INIT;

static LONG CALLBACK guardHandler(EXCEPTION_POINTERS* ep) {
    // every exception on every thread comes here first: be quick, and leave
    // the thread's last error as it found it
    DWORD err = GetLastError();
    FaultGuard* g = (FaultGuard*)TlsGetValue(g_guardTls);
    SetLastError(err);
    if (!g) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        break;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }
    TlsSetValue(g_guardTls, g->outer);
    SetLastError(err);
    g->code = code;
    *ep->ContextRecord = g->resume;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static BOOL CALLBACK guardInit(PINIT_ONCE, PVOID, PVOID*) {
    g_guardTls = TlsAlloc();
    if (g_guardTls != TLS_OUT_OF_INDEXES && !AddVectoredExceptionHandler(1, guardHandler)) {
        TlsFree(g_guardTls);
        g_guardTls = TLS_OUT_OF_INDEXES;
    }
    return TRUE;
}

// noinline: the capture has to be taken in a frame that is still live when
// the handler resumes it, and that is this one only while fn runs
static __attribute__((noinline)) DWORD guardedCall(GuardedFn fn, void* arg) {
    InitOnceExecuteOnce(&g_guardOnce, guardInit, nullptr, nullptr);
    if (g_guardTls == TLS_OUT_OF_INDEXES) {
        fn(arg);  // no handler could be installed: run it unguarded
        return 0;
    }
    FaultGuard g;
    g.outer = (FaultGuard*)TlsGetValue(g_guardTls);
    g.code = 0;
    // Returns here twice: now, and after a fault, when the handler puts this
    // context back. Between the two only memory differs, and the one thing
    // read afterwards, g.code, is volatile.
    RtlCaptureContext(&g.resume);
    if (g.code) {
        return g.code;
    }
    TlsSetValue(g_guardTls, &g);
    fn(arg);
    TlsSetValue(g_guardTls, g.outer);
    return 0;
}
#endif

// Offline self-test, driven by tools/verify_fault_guard.py: a fault inside the
// guard comes back as its code, a clean call as 0, the thread carries on, and
// a second fault after the first is caught too (the guard re-arms).
static void guardTestFault(void* p) {
    *(volatile int*)p = 1;
}
static void guardTestClean(void* p) {
    *(int*)p += 1;
}
extern "C" __declspec(dllexport) int OkamiFaultGuardSelfTest() {
    int x = 0;
    DWORD a = guardedCall(guardTestFault, (void*)16);
    DWORD b = guardedCall(guardTestClean, &x);
    DWORD c = guardedCall(guardTestFault, nullptr);
    DWORD d = guardedCall(guardTestClean, &x);
    bool ok = a == EXCEPTION_ACCESS_VIOLATION && b == 0 && c == EXCEPTION_ACCESS_VIOLATION &&
              d == 0 && x == 2;
    return ok ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Configuration (okami.ini, [Main])
// ---------------------------------------------------------------------------

struct Config {
    // The player's settings live in okami_hackfix.ini; the development-era
    // okami.ini is read when that is absent, and then Developer defaults to 1
    // so a test setup keeps its keys, logs and watches without editing it.
    char iniPath[MAX_PATH] = "";
    bool iniFound = false;
    bool iniLegacy = false;     // the config came from okami.ini
    bool developer = false;     // A/B keys, harness, watches, status lines
    int defaultFps = 120;       // 30, 60 or 120 (the rate the game starts at)
    bool variableDt = true;     // steps follow each frame's real time; false = fixed 30/60/120
    int targetFps = -1;         // -1 follows DefaultFps, 0 skips the Present pacer
    UINT toggleVk = VK_F9;      // 0 = disabled
    char toggleName[32] = "F9";
    bool requireFocus = true;
    bool beep = true;
    UINT syncInterval = 0;      // Present sync interval in 60 fps mode
    int statusInterval = 5;     // seconds, 0 = off
    bool fixes = true;          // experimental game-logic fixes in 60 fps mode
    char halfRateTasks[512] = "";  // comma-separated task class name prefixes
    bool fixMenus = false;      // half-rate the sub-screen (pause menu, brush) update slot
    bool fixHud = false;        // half-rate the HUD element update slot
    bool fixEffects = false;    // half-rate the effect (esp*) step slot
    char extraGates[512] = "";  // extra "<class prefix|vtable RVA>:<slot>" gates
    char probes[1024] = "";     // count-only function probes "fn:<rva>:<len>[:<fix>/..]"
    char watchBytes[256] = "";  // hex RVAs of bytes shown in the status line
    char gateSets[1024] = "";   // '|'-separated sets of probe names to half-rate, cycled by the set key
    char gateSetNames[512] = "";  // '|'-separated labels for those sets, shown on the overlay
    bool overlay = false;       // on-screen status line (mode, fixes, active gate set)
    bool speedLog = false;      // log every 100 ms player sample (speed + state)
    bool fixRunSpeed = true;    // real-time jog/run speed in 60 fps mode
    bool fixAnimRate = true;    // keep walk/jog/run/dash animation rates at their 30 fps values
    UINT speedToggleVk = VK_F8; // hotkey that A/Bs the movement fixes (0 = none)
    char speedToggleName[32] = "F8";
    bool fixInputWindows = true;  // undo the doubly-compensated cPad::ActSet windows
    bool fixFrameGates = true;  // real-time rate for effects gated off the frame counter
    bool fixFramePhases = true;  // real-time rate for the UI oscillators
    bool fixFrameClocks = true;  // every other frame-counter clock (frame_clocks.h)
    bool fixIntegerSkips = true;  // the HUD's and menus' integer clocks, the battle clock (F1)
    bool fixDayClock = true;  // the day/night clock at the stock tick rate (day_clock.h)
    bool brushWatch = true;   // log each use of the brush's Rejuvenation stages (brush_watch.h)
    bool enemyWatch = true;   // log what each hit does to an enemy (enemy_watch.h)
    bool fixMenuTransitions = true;  // M2: scene transition, pause drop, HUD fade (menu_transitions.h)
    bool fixWorldAnims = true;    // world animations, first set (world_anims.h); the groups:
    bool fixSkyScroll = true;     //   objScroll's UV scroll: sky, clouds, water layers
    bool fixSwingPhysics = true;  //   swinging bones: sleeves, hair, sashes
    bool fixHumanAnims = true;    //   villagers' talk head-bob and mood particles
    bool fixParticles = true;     //   the effect engine's shared particle step
    bool fixEmitters = true;      //   the effect emitters' ages
    bool fixTurnLimits = true;    //   how fast walkers and enemies turn toward a target
    bool fixScenerySway = true;   //   trees', bushes' and other scenery's sway
    bool fixObjectAnims = true;   //   objects' own animation: the reflector, item fades
    bool fixModeQuantities = true;  // the port's "x mode" steps (F6): event camera, HUD timer
    bool fixMenuRepeat = true;    //   the menus' held-direction repeat at the stock rate
    bool fixEnemyClocks = true;   //   enemies' state timers, counted in their own time
    bool fixMenuScroll = true;    //   the sub-screens' list scroll, open and close
    bool fixTurnSteps = true;     //   turns through 2DDF90 / 2DA570, enemies' 23A2E0
    bool fixFlagQuantities = true;  // the port's `n << 60 fps flag` lengths: rumble, fade
    bool fixSkipWindow = true;    //   the skip prompt's second-press window at 5 s
    bool fixPlayerAnims = true;   //   Amaterasu's own timers and motions, her weapons' pieces
    bool fixTaskWaits = true;     // scripted pauses and stepping loops at their stock length
    UINT integerToggleVk = VK_F4;
    char integerToggleName[32] = "F4";
    bool fixModeConstants = true;  // per-mode damping/advance constants beyond 60 fps
    bool fixModeMultipliers = true;  // the integer x2 half of the same family
    bool fixSlopeTerm = true;  // the unscaled half of the movement speed target
    bool fixAirAccel = true;   // airborne acceleration needs ts^2, not ts
    bool fixStickDrift = true; // the stick's steering in the wall recoil (+0x10E8), k^ts gain
    bool fixCameraFollow = true;  // the player camera's follow, pitch and distance blends at the stock rate
    int drawDistance = 1;      // draw limit +D72 times this (1 = stock, max 6; 0 = auto: fog's end)
    int drawMax = 32767;       // DrawDistanceMax: how far auto reaches at most (view depth units)
    UINT drawKeyVk = 0;        // hotkey cycling the draw distance 1..6, auto in game (0 = none)
    char drawKeyName[32] = "None";
    bool popInRoom = true;     // PopInRoom: areas load with room for the scenery the draw distance brings out
    bool sceneControl = false;  // [Scene] Control: run commands from okami_scene\cmd.txt
    bool fixEngineLimiter = true;  // the engine's own limiter half again above the rate at 60/120
    bool fixWorkerSpin = true;     // two engine worker loops sleep 1 ms between polls, not Sleep(0)
    bool fixDeviceScan = true;     // the engine's device scan (5 a second) answered from a list
    bool fixWakePriority = true;   // the frame thread registered with MMCSS ("Games") while pacing
    bool skipIntro = true;         // the boot's CAPCOM / HEXA DRIVE / CRIWARE logos skipped
    bool fastLoading = true;       // area changes' loading screens run as fast as they load
    bool nativeResolution = true;  // above 4K, the top resolution is the display's own
    bool playerContactShadow = true;   // scale the ordinary player footprint in the air
    bool adaptiveBrushCurves = true;   // refine visible curves inside the stock vertex budget
    bool denserGrass = true;          // an extra draw on visible grass only
    bool painterlyWater = true;       // world-space strokes on selected surfaces
    bool swimRipples = true;          // separate the native swim ring layers
    bool windGusts = true;            // gusts that cross the land and lean the plants, drawing only
    bool smoothShores = true;         // rounder edges on the painted shore waves
    bool driftingPetals = true;       // the game's petals and leaves in seven more areas
    int windStrength = 100;           // percent of the gusts' lean
    bool sceneryAtScreenEdges = true;   // wider automatic streaming for the edges of the view
    bool fixSoundPan = true;       // positioned mono sound effects panned by the game's own curve
    bool fixSoundPitch = true;     // sound effects start at their pitch, not a tick later or never
    bool fixBgmFades = true;       // layered music crossfades take their stock time at any rate
    bool sincResampler = false;    // a windowed sinc instead of CRI's linear interpolation
    int audioBufferMs = 0;         // CRI's WASAPI buffer in ms (0 = as shipped, 67 ms)
    bool customMusic = true;       // stream the music from data_pc\bgm\hq00.afs2 when it exists
    bool fixAirGates = true;   // per-tick speed thresholds in the jump path
    bool fixHoistDecay = true; // speed damps whose factor sits in a register
    bool fixTurnRate = true;   // the angular approach every actor turns with
    bool fps120 = false;        // experimental: run the fast mode at 120 instead of 60
    bool fixDecay = true;       // real-time damping/smoothing in 60 fps mode
    bool fixLaunchVelocity = true;  // undo the double-scaled launch velocities
    bool fixPhaseSteps = true;  // real-time effect/fade/scroll phases in 60 fps mode
    UINT phaseToggleVk = VK_F5; // hotkey that A/Bs the phase step fix (0 = none)
    char phaseToggleName[32] = "F5";
    bool fixActionTimers = true;  // real-time action durations in 60 fps mode
    UINT timerToggleVk = VK_F6; // hotkey that A/Bs the action timer fix (0 = none)
    char timerToggleName[32] = "F6";
    bool jumpTrace = false;     // log every sample of a jump's climb (diagnostic)
    bool fixJumpHeight = true;  // real-time jump/wall-jump height in 60 fps mode
    UINT jumpToggleVk = VK_F7;  // hotkey that A/Bs the jump fix (0 = none)
    char jumpToggleName[32] = "F7";
    UINT setVk = 0;             // hotkey cycling the active gate set (0 = none)
    char setName[32] = "None";
    int gateTrace = 0;          // log the callers of the first N calls of each gate
    UINT fixToggleVk = VK_F10;  // hotkey toggling those fixes (0 = none)
    char fixToggleName[32] = "F10";
    UINT markVk = 0;            // hotkey writing a labelled probe snapshot (0 = none)
    char markName[32] = "None";
    char harnessName[32] = "F3";  // hotkey that runs the scripted input test
    UINT harnessVk = 0;
    bool harness = true;        // install the player-update hook for the test harness
    // Passthrough: forward DirectInput8Create, install the harness and the
    // overlay, and change nothing else about the game.
    //
    // Every measurement in this project has been taken against "30 fps mode",
    // which is not the stock game: it is the patched DLL with its fixes
    // restored and its mode-byte writers still rewritten. If that restore is
    // incomplete in any way then the baseline itself is wrong and every delta
    // measured against it inherits the error. Passthrough is the control that
    // has been missing -- the real game, measured with the same instrument.
    bool passthrough = false;
    int harnessStick = -127;    // stick value the script's "forward" means
    char proxyDll[MAX_PATH] = "";
};

static Config g_cfg;

// The offline self-tests that check the fixed 30/60/120 paths hold this:
// VariableDt off until they return, then as it was.
struct FixedRateScope {
    const bool was = g_cfg.variableDt;
    FixedRateScope() { g_cfg.variableDt = false; }
    ~FixedRateScope() { g_cfg.variableDt = was; }
    FixedRateScope(const FixedRateScope&) = delete;
    FixedRateScope& operator=(const FixedRateScope&) = delete;
};

static char g_baseDir[MAX_PATH] = "";  // directory of this DLL, with trailing '\'
static HINSTANCE g_ourInstance = nullptr;

static UINT parseVk(const char* s) {
    char buf[32];
    size_t n = 0;
    for (const char* p = s; *p && n + 1 < sizeof(buf); p++) {
        if (!isspace((unsigned char)*p)) {
            buf[n++] = (char)toupper((unsigned char)*p);
        }
    }
    buf[n] = 0;
    if (n == 0 || !strcmp(buf, "NONE") || !strcmp(buf, "OFF") ||
        !strcmp(buf, "0")) {
        return 0;
    }
    if (n > 2 && buf[0] == '0' && buf[1] == 'X') {
        return (UINT)strtoul(buf + 2, nullptr, 16);
    }
    if (buf[0] == 'F' && n >= 2 && n <= 3 && isdigit((unsigned char)buf[1])) {
        int f = atoi(buf + 1);
        if (f >= 1 && f <= 24) {
            return VK_F1 + (UINT)(f - 1);
        }
    }
    if (!strncmp(buf, "NUMPAD", 6) && n == 7 && isdigit((unsigned char)buf[6])) {
        return VK_NUMPAD0 + (UINT)(buf[6] - '0');
    }
    if (n == 1 && isalnum((unsigned char)buf[0])) {
        return (UINT)buf[0];
    }
    struct {
        const char* name;
        UINT vk;
    } named[] = {
        {"HOME", VK_HOME},     {"END", VK_END},         {"INSERT", VK_INSERT},
        {"DELETE", VK_DELETE}, {"PAUSE", VK_PAUSE},     {"SCROLLLOCK", VK_SCROLL},
        {"SCROLL", VK_SCROLL}, {"PAGEUP", VK_PRIOR},    {"PAGEDOWN", VK_NEXT},
        {"TAB", VK_TAB},       {"BACKSPACE", VK_BACK},  {"SPACE", VK_SPACE},
        {"MULTIPLY", VK_MULTIPLY}, {"ADD", VK_ADD},      {"SUBTRACT", VK_SUBTRACT},
        {"DIVIDE", VK_DIVIDE}, {"DECIMAL", VK_DECIMAL},
    };
    for (auto& e : named) {
        if (!strcmp(buf, e.name)) {
            return e.vk;
        }
    }
    return 0;  // not a key name: off (ToggleKey falls back to F9 itself)
}

// Empty, None, Off or 0: a key the ini turns off on purpose.
static bool isNoKeyName(const char* s) {
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    return !*s || !_stricmp(s, "None") || !_stricmp(s, "Off") || !strcmp(s, "0");
}

// The release defaults leave the development features off; Developer=1 (or a
// development-era okami.ini) restores them. Each still yields to its own key.
static void applyReleaseDefaults() {
    if (g_cfg.developer) {
        return;
    }
    g_cfg.statusInterval = 0;
    g_cfg.brushWatch = false;
    g_cfg.enemyWatch = false;
    g_cfg.harness = false;
    g_cfg.harnessVk = 0;
    snprintf(g_cfg.harnessName, sizeof(g_cfg.harnessName), "None");
    g_cfg.speedToggleVk = g_cfg.jumpToggleVk = g_cfg.timerToggleVk = 0;
    g_cfg.phaseToggleVk = g_cfg.integerToggleVk = g_cfg.fixToggleVk = 0;
    snprintf(g_cfg.speedToggleName, sizeof(g_cfg.speedToggleName), "None");
    snprintf(g_cfg.jumpToggleName, sizeof(g_cfg.jumpToggleName), "None");
    snprintf(g_cfg.timerToggleName, sizeof(g_cfg.timerToggleName), "None");
    snprintf(g_cfg.phaseToggleName, sizeof(g_cfg.phaseToggleName), "None");
    snprintf(g_cfg.integerToggleName, sizeof(g_cfg.integerToggleName), "None");
    snprintf(g_cfg.fixToggleName, sizeof(g_cfg.fixToggleName), "None");
}

// The ini a config is read from in `dir` (with its trailing backslash):
// okami_hackfix.ini, or the development-era okami.ini when only that one
// exists (true then). The harness's script comes from the same file.
static bool configIniIn(const char* dir, char* ini, size_t n) {
    snprintf(ini, n, "%sokami_hackfix.ini", dir);
    if (GetFileAttributesA(ini) != INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    char legacy[MAX_PATH];
    snprintf(legacy, sizeof(legacy), "%sokami.ini", dir);
    if (GetFileAttributesA(legacy) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    snprintf(ini, n, "%s", legacy);
    return true;
}

static void loadConfig() {
    char ini[MAX_PATH];
    g_cfg.iniLegacy = configIniIn(g_baseDir, ini, sizeof(ini));
    snprintf(g_cfg.iniPath, sizeof(g_cfg.iniPath), "%s", ini);
    const char* sec = "Main";
    if (GetFileAttributesA(ini) == INVALID_FILE_ATTRIBUTES) {
        logf("config: %s not found, using defaults", ini);
        applyReleaseDefaults();
        return;
    }
    g_cfg.iniFound = true;
    g_cfg.developer = GetPrivateProfileIntA(sec, "Developer", g_cfg.iniLegacy ? 1 : 0, ini) != 0;
    logf("config: %s%s, Developer=%d", ini, g_cfg.iniLegacy ? " (the development-era name)" : "",
         (int)g_cfg.developer);
    {
        int fps = GetPrivateProfileIntA(sec, "DefaultFps", 120, ini);
        g_cfg.defaultFps = fps == 30 ? 30 : fps == 60 ? 60 : 120;
    }
    g_cfg.variableDt = GetPrivateProfileIntA(sec, "VariableDt", 1, ini) != 0;
    char targetText[32];
    GetPrivateProfileStringA(sec, "TargetFps", "-1", targetText, sizeof(targetText), ini);
    char* end = nullptr;
    const long long targetFps = strtoll(targetText, &end, 10);
    g_cfg.targetFps = end == targetText || targetFps < 0 ? -1
                      : targetFps == 0 ? 0 : (int)std::clamp(targetFps, 30LL, 1000LL);
    GetPrivateProfileStringA(sec, "ToggleKey", "F9", g_cfg.toggleName,
                             sizeof(g_cfg.toggleName), ini);
    g_cfg.toggleVk = parseVk(g_cfg.toggleName);
    if (!g_cfg.toggleVk && !isNoKeyName(g_cfg.toggleName)) {
        logf("config: ToggleKey=%s is not a key name, F9 instead", g_cfg.toggleName);
        g_cfg.toggleVk = VK_F9;
        snprintf(g_cfg.toggleName, sizeof(g_cfg.toggleName), "F9");
    }
    g_cfg.requireFocus = GetPrivateProfileIntA(sec, "RequireFocus", 1, ini) != 0;
    g_cfg.beep = GetPrivateProfileIntA(sec, "Beep", 1, ini) != 0;
    g_cfg.syncInterval = (UINT)GetPrivateProfileIntA(sec, "SyncInterval", 0, ini);
    if (g_cfg.syncInterval > 4) {
        g_cfg.syncInterval = 4;
    }
    g_cfg.statusInterval = GetPrivateProfileIntA(sec, "StatusInterval", g_cfg.developer ? 5 : 0, ini);
    if (g_cfg.statusInterval < 0) {
        g_cfg.statusInterval = 0;
    }
    g_cfg.fixes = GetPrivateProfileIntA(sec, "Fixes", 1, ini) != 0;
    GetPrivateProfileStringA(sec, "HalfRateTasks", "", g_cfg.halfRateTasks,
                             sizeof(g_cfg.halfRateTasks), ini);
    g_cfg.fixMenus = GetPrivateProfileIntA(sec, "FixMenus", 0, ini) != 0;
    g_cfg.fixHud = GetPrivateProfileIntA(sec, "FixHud", 0, ini) != 0;
    g_cfg.fixEffects = GetPrivateProfileIntA(sec, "FixEffects", 0, ini) != 0;
    GetPrivateProfileStringA(sec, "ExtraGates", "", g_cfg.extraGates,
                             sizeof(g_cfg.extraGates), ini);
    GetPrivateProfileStringA(sec, "Probes", "", g_cfg.probes, sizeof(g_cfg.probes), ini);
    GetPrivateProfileStringA(sec, "WatchBytes", "", g_cfg.watchBytes,
                             sizeof(g_cfg.watchBytes), ini);
    GetPrivateProfileStringA(sec, "GateSets", "", g_cfg.gateSets, sizeof(g_cfg.gateSets), ini);
    GetPrivateProfileStringA(sec, "GateSetNames", "", g_cfg.gateSetNames,
                             sizeof(g_cfg.gateSetNames), ini);
    g_cfg.overlay = GetPrivateProfileIntA(sec, "Overlay", 0, ini) != 0;
    g_cfg.speedLog = GetPrivateProfileIntA(sec, "SpeedLog", 0, ini) != 0;
    g_cfg.fixRunSpeed = GetPrivateProfileIntA(sec, "FixRunSpeed", 1, ini) != 0;
    g_cfg.fixAnimRate = GetPrivateProfileIntA(sec, "FixAnimRate", 1, ini) != 0;
    g_cfg.fixJumpHeight = GetPrivateProfileIntA(sec, "FixJumpHeight", 1, ini) != 0;
    g_cfg.jumpTrace = GetPrivateProfileIntA(sec, "JumpTrace", 0, ini) != 0;
    g_cfg.fixActionTimers = GetPrivateProfileIntA(sec, "FixActionTimers", 1, ini) != 0;
    g_cfg.fixPhaseSteps = GetPrivateProfileIntA(sec, "FixPhaseSteps", 1, ini) != 0;
    g_cfg.fixLaunchVelocity = GetPrivateProfileIntA(sec, "FixLaunchVelocity", 1, ini) != 0;
    g_cfg.fixDecay = GetPrivateProfileIntA(sec, "FixDecay", 1, ini) != 0;
    g_cfg.fps120 = GetPrivateProfileIntA(sec, "Fps120", 0, ini) != 0;
    g_cfg.fixInputWindows = GetPrivateProfileIntA(sec, "FixInputWindows", 1, ini) != 0;
    g_cfg.fixFrameGates = GetPrivateProfileIntA(sec, "FixFrameGates", 1, ini) != 0;
    g_cfg.fixFramePhases = GetPrivateProfileIntA(sec, "FixFramePhases", 1, ini) != 0;
    g_cfg.fixFrameClocks = GetPrivateProfileIntA(sec, "FixFrameClocks", 1, ini) != 0;
    g_cfg.fixIntegerSkips = GetPrivateProfileIntA(sec, "FixIntegerSkips", 1, ini) != 0;
    g_cfg.fixDayClock = GetPrivateProfileIntA(sec, "FixDayClock", 1, ini) != 0;
    g_cfg.brushWatch = GetPrivateProfileIntA(sec, "BrushWatch", g_cfg.developer ? 1 : 0, ini) != 0;
    g_cfg.enemyWatch = GetPrivateProfileIntA(sec, "EnemyWatch", g_cfg.developer ? 1 : 0, ini) != 0;
    g_cfg.fixMenuTransitions = GetPrivateProfileIntA(sec, "FixMenuTransitions", 1, ini) != 0;
    g_cfg.fixWorldAnims = GetPrivateProfileIntA(sec, "FixWorldAnims", 1, ini) != 0;
    g_cfg.fixSkyScroll = GetPrivateProfileIntA(sec, "FixSkyScroll", 1, ini) != 0;
    g_cfg.fixSwingPhysics = GetPrivateProfileIntA(sec, "FixSwingPhysics", 1, ini) != 0;
    g_cfg.fixHumanAnims = GetPrivateProfileIntA(sec, "FixHumanAnims", 1, ini) != 0;
    g_cfg.fixParticles = GetPrivateProfileIntA(sec, "FixParticles", 1, ini) != 0;
    g_cfg.fixEmitters = GetPrivateProfileIntA(sec, "FixEmitters", 1, ini) != 0;
    g_cfg.fixTurnLimits = GetPrivateProfileIntA(sec, "FixTurnLimits", 1, ini) != 0;
    g_cfg.fixScenerySway = GetPrivateProfileIntA(sec, "FixScenerySway", 1, ini) != 0;
    g_cfg.fixObjectAnims = GetPrivateProfileIntA(sec, "FixObjectAnims", 1, ini) != 0;
    g_cfg.fixModeQuantities = GetPrivateProfileIntA(sec, "FixModeQuantities", 1, ini) != 0;
    g_cfg.fixMenuRepeat = GetPrivateProfileIntA(sec, "FixMenuRepeat", 1, ini) != 0;
    g_cfg.fixEnemyClocks = GetPrivateProfileIntA(sec, "FixEnemyClocks", 1, ini) != 0;
    g_cfg.fixMenuScroll = GetPrivateProfileIntA(sec, "FixMenuScroll", 1, ini) != 0;
    g_cfg.fixTurnSteps = GetPrivateProfileIntA(sec, "FixTurnSteps", 1, ini) != 0;
    g_cfg.fixFlagQuantities = GetPrivateProfileIntA(sec, "FixFlagQuantities", 1, ini) != 0;
    g_cfg.fixSkipWindow = GetPrivateProfileIntA(sec, "FixSkipWindow", 1, ini) != 0;
    g_cfg.fixPlayerAnims = GetPrivateProfileIntA(sec, "FixPlayerAnims", 1, ini) != 0;
    g_cfg.fixTaskWaits = GetPrivateProfileIntA(sec, "FixTaskWaits", 1, ini) != 0;
    GetPrivateProfileStringA(sec, "IntegerToggleKey", g_cfg.developer ? "F4" : "None", g_cfg.integerToggleName,
                             sizeof(g_cfg.integerToggleName), ini);
    g_cfg.integerToggleVk = parseVk(g_cfg.integerToggleName);
    g_cfg.fixModeConstants = GetPrivateProfileIntA(sec, "FixModeConstants", 1, ini) != 0;
    g_cfg.fixModeMultipliers =
        GetPrivateProfileIntA(sec, "FixModeMultipliers", 1, ini) != 0;
    g_cfg.fixSlopeTerm = GetPrivateProfileIntA(sec, "FixSlopeTerm", 1, ini) != 0;
    g_cfg.fixAirAccel = GetPrivateProfileIntA(sec, "FixAirAccel", 1, ini) != 0;
    g_cfg.fixStickDrift = GetPrivateProfileIntA(sec, "FixStickDrift", 1, ini) != 0;
    g_cfg.fixCameraFollow = GetPrivateProfileIntA(sec, "FixCameraFollow", 1, ini) != 0;
    // 0 (or "auto", which reads as 0) = auto: fogged objects out to the fog's end
    g_cfg.drawDistance = (int)GetPrivateProfileIntA(sec, "DrawDistance", 1, ini);
    if (g_cfg.drawDistance < 0) {
        g_cfg.drawDistance = 1;
    } else if (g_cfg.drawDistance > 6) {
        g_cfg.drawDistance = 6;  // 5000 x 6 still fits the 16-bit compares
    }
    g_cfg.drawMax = (int)GetPrivateProfileIntA(sec, "DrawDistanceMax", 32767, ini);
    if (g_cfg.drawMax < 1000) {
        g_cfg.drawMax = 1000;
    } else if (g_cfg.drawMax > 32767) {
        g_cfg.drawMax = 32767;  // the view depth the culls compare is a 16-bit word
    }
    GetPrivateProfileStringA(sec, "DrawDistanceKey", "None", g_cfg.drawKeyName,
                             sizeof(g_cfg.drawKeyName), ini);
    g_cfg.drawKeyVk = parseVk(g_cfg.drawKeyName);
    g_cfg.popInRoom = GetPrivateProfileIntA(sec, "PopInRoom", 1, ini) != 0;
    if (!g_cfg.drawKeyVk && !isNoKeyName(g_cfg.drawKeyName)) {
        logf("config: DrawDistanceKey=%s is not a key name, off", g_cfg.drawKeyName);
    } else if (g_cfg.drawKeyVk && g_cfg.drawKeyVk == g_cfg.toggleVk) {
        logf("config: DrawDistanceKey=%s is the frame rate's key too, off", g_cfg.drawKeyName);
        g_cfg.drawKeyVk = 0;
    }
    if (!g_cfg.drawKeyVk) {
        snprintf(g_cfg.drawKeyName, sizeof(g_cfg.drawKeyName), "None");
    }
    g_cfg.fixAirGates = GetPrivateProfileIntA(sec, "FixAirGates", 1, ini) != 0;
    g_cfg.fixHoistDecay = GetPrivateProfileIntA(sec, "FixHoistDecay", 1, ini) != 0;
    g_cfg.fixTurnRate = GetPrivateProfileIntA(sec, "FixTurnRate", 1, ini) != 0;
    GetPrivateProfileStringA(sec, "PhaseToggleKey", g_cfg.developer ? "F5" : "None", g_cfg.phaseToggleName,
                             sizeof(g_cfg.phaseToggleName), ini);
    g_cfg.phaseToggleVk = parseVk(g_cfg.phaseToggleName);
    if (!g_cfg.phaseToggleVk) {
        snprintf(g_cfg.phaseToggleName, sizeof(g_cfg.phaseToggleName), "None");
    }
    GetPrivateProfileStringA(sec, "TimerToggleKey", g_cfg.developer ? "F6" : "None", g_cfg.timerToggleName,
                             sizeof(g_cfg.timerToggleName), ini);
    g_cfg.timerToggleVk = parseVk(g_cfg.timerToggleName);
    if (!g_cfg.timerToggleVk) {
        snprintf(g_cfg.timerToggleName, sizeof(g_cfg.timerToggleName), "None");
    }
    GetPrivateProfileStringA(sec, "JumpToggleKey", g_cfg.developer ? "F7" : "None", g_cfg.jumpToggleName,
                             sizeof(g_cfg.jumpToggleName), ini);
    g_cfg.jumpToggleVk = parseVk(g_cfg.jumpToggleName);
    if (!g_cfg.jumpToggleVk) {
        snprintf(g_cfg.jumpToggleName, sizeof(g_cfg.jumpToggleName), "None");
    }
    GetPrivateProfileStringA(sec, "SpeedToggleKey", g_cfg.developer ? "F8" : "None", g_cfg.speedToggleName,
                             sizeof(g_cfg.speedToggleName), ini);
    g_cfg.speedToggleVk = parseVk(g_cfg.speedToggleName);
    if (!_stricmp(g_cfg.speedToggleName, "None")) {
        g_cfg.speedToggleVk = 0;
    }
    GetPrivateProfileStringA(sec, "SetKey", "None", g_cfg.setName, sizeof(g_cfg.setName), ini);
    g_cfg.setVk = parseVk(g_cfg.setName);
    if (!_stricmp(g_cfg.setName, "None")) {
        g_cfg.setVk = 0;
    }
    g_cfg.gateTrace = GetPrivateProfileIntA(sec, "GateTrace", 0, ini);
    if (g_cfg.gateTrace < 0) {
        g_cfg.gateTrace = 0;
    }
    GetPrivateProfileStringA(sec, "FixToggleKey", g_cfg.developer ? "F10" : "None", g_cfg.fixToggleName,
                             sizeof(g_cfg.fixToggleName), ini);
    g_cfg.fixToggleVk = parseVk(g_cfg.fixToggleName);
    GetPrivateProfileStringA(sec, "MarkKey", "None", g_cfg.markName,
                             sizeof(g_cfg.markName), ini);
    g_cfg.markVk = parseVk(g_cfg.markName);
    if (!_stricmp(g_cfg.markName, "None")) {
        g_cfg.markVk = 0;
    }
    // [Scene]: for tools/scene.py's test sessions only (it writes this key
    // into a test ini and restores the player's afterwards)
    g_cfg.sceneControl = GetPrivateProfileIntA("Scene", "Control", 0, ini) != 0;
    g_cfg.fixEngineLimiter = GetPrivateProfileIntA(sec, "FixEngineLimiter", 1, ini) != 0;
    g_cfg.fixWorkerSpin = GetPrivateProfileIntA(sec, "FixWorkerSpin", 1, ini) != 0;
    g_cfg.fixDeviceScan = GetPrivateProfileIntA(sec, "FixDeviceScan", 1, ini) != 0;
    g_cfg.fixWakePriority = GetPrivateProfileIntA(sec, "FixWakePriority", 1, ini) != 0;
    g_cfg.skipIntro = GetPrivateProfileIntA(sec, "SkipIntro", 1, ini) != 0;
    g_cfg.fastLoading = GetPrivateProfileIntA(sec, "FastLoading", 1, ini) != 0;
    g_cfg.nativeResolution = GetPrivateProfileIntA(sec, "NativeResolution", 1, ini) != 0;
    g_cfg.playerContactShadow = GetPrivateProfileIntA(sec, "PlayerContactShadow", 1, ini) != 0;
    g_cfg.adaptiveBrushCurves = GetPrivateProfileIntA(sec, "AdaptiveBrushCurves", 1, ini) != 0;
    g_cfg.denserGrass = GetPrivateProfileIntA(sec, "DenserGrass", 1, ini) != 0;
    g_cfg.painterlyWater = GetPrivateProfileIntA(sec, "PainterlyWater", 1, ini) != 0;
    g_cfg.swimRipples = GetPrivateProfileIntA(sec, "SwimRipples", 1, ini) != 0;
    g_cfg.windGusts = GetPrivateProfileIntA(sec, "WindGusts", 1, ini) != 0;
    g_cfg.smoothShores = GetPrivateProfileIntA(sec, "SmoothShores", 1, ini) != 0;
    g_cfg.driftingPetals = GetPrivateProfileIntA(sec, "DriftingPetals", 1, ini) != 0;
    g_cfg.windStrength =
        std::max(0, std::min(200, int(GetPrivateProfileIntA(sec, "WindStrength", 100, ini))));
    g_cfg.sceneryAtScreenEdges = GetPrivateProfileIntA(sec, "SceneryAtScreenEdges", 1, ini) != 0;
    g_cfg.fixSoundPan = GetPrivateProfileIntA(sec, "FixSoundPan", 1, ini) != 0;
    g_cfg.fixSoundPitch = GetPrivateProfileIntA(sec, "FixSoundPitch", 1, ini) != 0;
    g_cfg.fixBgmFades = GetPrivateProfileIntA(sec, "FixBgmFades", 1, ini) != 0;
    g_cfg.sincResampler = GetPrivateProfileIntA(sec, "SincResampler", 0, ini) != 0;
    g_cfg.audioBufferMs = GetPrivateProfileIntA(sec, "AudioBufferMs", 0, ini);
    g_cfg.customMusic = GetPrivateProfileIntA(sec, "CustomMusic", 1, ini) != 0;
    // These live in [Harness], not [Main]. Reading them from the wrong section
    // is silent: every default here equals the value the ini documents, so the
    // keys appear to work and simply ignore anything you set them to.
    const char* hsec = "Harness";
    g_cfg.passthrough = GetPrivateProfileIntA(hsec, "Passthrough", 0, ini) != 0;
    g_cfg.harness = GetPrivateProfileIntA(hsec, "Harness", g_cfg.developer ? 1 : 0, ini) != 0;
    GetPrivateProfileStringA(hsec, "HarnessKey", g_cfg.developer ? "F3" : "None", g_cfg.harnessName,
                             sizeof(g_cfg.harnessName), ini);
    g_cfg.harnessVk = parseVk(g_cfg.harnessName);
    if (!_stricmp(g_cfg.harnessName, "None")) {
        g_cfg.harnessVk = 0;
    }
    g_cfg.harnessStick = GetPrivateProfileIntA(hsec, "HarnessStick", -127, ini);
    if (g_cfg.harnessStick > 127) {
        g_cfg.harnessStick = 127;
    }
    if (g_cfg.harnessStick < -127) {
        g_cfg.harnessStick = -127;
    }
    GetPrivateProfileStringA(sec, "ProxyDll", "", g_cfg.proxyDll,
                             sizeof(g_cfg.proxyDll), ini);
    logf("config: DefaultFps=%d ToggleKey=%s (vk 0x%02X) RequireFocus=%d Beep=%d "
         "SyncInterval=%u StatusInterval=%d Fixes=%d FixToggleKey=%s FixMenus=%d "
         "FixHud=%d FixEffects=%d ExtraGates=%s Probes=%s WatchBytes=%s GateTrace=%d "
         "HalfRateTasks=%s ProxyDll=%s DrawDistance=%d DrawDistanceMax=%d DrawDistanceKey=%s PopInRoom=%d "
         "VariableDt=%d TargetFps=%d",
         g_cfg.defaultFps, g_cfg.toggleName, g_cfg.toggleVk, (int)g_cfg.requireFocus,
         (int)g_cfg.beep, g_cfg.syncInterval, g_cfg.statusInterval,
         (int)g_cfg.fixes, g_cfg.fixToggleName, (int)g_cfg.fixMenus, (int)g_cfg.fixHud,
         (int)g_cfg.fixEffects, g_cfg.extraGates, g_cfg.probes, g_cfg.watchBytes,
         g_cfg.gateTrace, g_cfg.halfRateTasks,
         g_cfg.proxyDll[0] ? g_cfg.proxyDll : "(system)", g_cfg.drawDistance, g_cfg.drawMax,
         g_cfg.drawKeyName, (int)g_cfg.popInRoom,
         (int)g_cfg.variableDt, g_cfg.targetFps);
    // The line above predates the patch families and names none of them, so a
    // log could not say which fixes were even enabled -- and the ini in the game
    // folder is deliberately left alone on deploy, so it drifts from the one in
    // the repo. Record every key that selects a family.
    logf("fixes: Fps120=%d RunSpeed=%d AnimRate=%d JumpHeight=%d LaunchVelocity=%d"
         " ActionTimers=%d InputWindows=%d FrameGates=%d FramePhases=%d"
         " PhaseSteps=%d ModeConstants=%d ModeMultipliers=%d SlopeTerm=%d AirAccel=%d AirGates=%d",
         (int)g_cfg.fps120, (int)g_cfg.fixRunSpeed, (int)g_cfg.fixAnimRate,
         (int)g_cfg.fixJumpHeight, (int)g_cfg.fixLaunchVelocity,
         (int)g_cfg.fixActionTimers, (int)g_cfg.fixInputWindows,
         (int)g_cfg.fixFrameGates, (int)g_cfg.fixFramePhases,
         (int)g_cfg.fixPhaseSteps, (int)g_cfg.fixModeConstants,
         (int)g_cfg.fixModeMultipliers, (int)g_cfg.fixSlopeTerm,
         (int)g_cfg.fixAirAccel, (int)g_cfg.fixAirGates);
    logf("fixes: HoistDecay=%d TurnRate=%d FrameClocks=%d DayClock=%d BrushWatch=%d"
         " EnemyWatch=%d MenuTransitions=%d StickDrift=%d WorldAnims=%d (SkyScroll=%d SwingPhysics=%d"
         " HumanAnims=%d Particles=%d Emitters=%d TurnLimits=%d ScenerySway=%d"
         " ObjectAnims=%d ModeQuantities=%d MenuRepeat=%d EnemyClocks=%d MenuScroll=%d"
         " TurnSteps=%d FlagQuantities=%d SkipWindow=%d PlayerAnims=%d)"
         " TaskWaits=%d CameraFollow=%d SoundPan=%d SoundPitch=%d BgmFades=%d"
         " SincResampler=%d AudioBufferMs=%d CustomMusic=%d",
         (int)g_cfg.fixHoistDecay, (int)g_cfg.fixTurnRate, (int)g_cfg.fixFrameClocks,
         (int)g_cfg.fixDayClock, (int)g_cfg.brushWatch, (int)g_cfg.enemyWatch,
         (int)g_cfg.fixMenuTransitions,
         (int)g_cfg.fixStickDrift, (int)g_cfg.fixWorldAnims, (int)g_cfg.fixSkyScroll,
         (int)g_cfg.fixSwingPhysics, (int)g_cfg.fixHumanAnims, (int)g_cfg.fixParticles,
         (int)g_cfg.fixEmitters, (int)g_cfg.fixTurnLimits, (int)g_cfg.fixScenerySway,
         (int)g_cfg.fixObjectAnims, (int)g_cfg.fixModeQuantities, (int)g_cfg.fixMenuRepeat,
         (int)g_cfg.fixEnemyClocks, (int)g_cfg.fixMenuScroll, (int)g_cfg.fixTurnSteps,
         (int)g_cfg.fixFlagQuantities, (int)g_cfg.fixSkipWindow, (int)g_cfg.fixPlayerAnims,
         (int)g_cfg.fixTaskWaits, (int)g_cfg.fixCameraFollow, (int)g_cfg.fixSoundPan,
         (int)g_cfg.fixSoundPitch, (int)g_cfg.fixBgmFades, (int)g_cfg.sincResampler,
         g_cfg.audioBufferMs, (int)g_cfg.customMusic);
    // echoed because they come from a different ini section, and a key read
    // from the wrong section fails silently by falling back to its default
    logf("harness config: Passthrough=%d Harness=%d HarnessKey=%s (vk 0x%X) HarnessStick=%d",
         (int)g_cfg.passthrough, (int)g_cfg.harness, g_cfg.harnessName, g_cfg.harnessVk,
         g_cfg.harnessStick);
    if (g_cfg.passthrough) {
        logf("harness config: PASSTHROUGH IS ON -- this run installs no patches and is the"
             " unpatched control, not a 30 fps measurement");
    }
}

// ---------------------------------------------------------------------------
// Engine symbol resolution + verification
// ---------------------------------------------------------------------------

typedef void(__fastcall* SetPs2DispFn)(uint8_t);
typedef uint8_t(__fastcall* IsPs2DispFn)();
typedef void* (*GetSingletonFn)();
typedef void(__fastcall* SetFloatFn)(void*, float);
typedef float(__fastcall* GetFloatFn)(void*);

struct Engine {
    uint8_t* main = nullptr;
    uint8_t* fk = nullptr;
    // main.dll frame configuration written by flower_tick every frame
    uint8_t* modeByte = nullptr;      // 1 -> fps=60/timeScale=0.5, 2 -> 30/1.0
    uint8_t* fpsByte = nullptr;       // 30 / 60 (status only)
    float* timeScale = nullptr;       // the engine's step in 30 Hz ticks
    uint32_t* frameCounter = nullptr; // per-tick counter (status only)
    // `mov byte ptr [modeByte], 2` sites in main.dll .text (imm8 at +6)
    uint8_t* writerSites[16] = {};
    int writerCount = 0;
    // engine functions
    SetPs2DispFn setPs2Disp = nullptr;
    IsPs2DispFn isPs2Disp = nullptr;
    GetSingletonFn getSysCfg = nullptr;
    SetFloatFn setRefleshRate = nullptr;
    GetFloatFn getRefleshRate = nullptr;
    // flower_kernel global holding the IDXGISwapChain* the engine presents on
    IDXGISwapChain** swapChainSlot = nullptr;
    // main.dll global holding the player object (class pl00), resolved from
    // the store in pl00's setup method; status/diagnostics only
    uint8_t** playerSlot = nullptr;
    void* playerVtable = nullptr;
    // cTaskManager::step(entry): wakes one task thread for one frame. Each
    // 0x70-byte entry holds the task object at +0x18 (its vtable slot 1 is
    // the task body). Detoured to classify and optionally half-rate tasks.
    uint8_t* taskStep = nullptr;
};

static Engine g_eng;
static uint8_t* g_main = nullptr;  // kept for the trace build
static uint8_t* g_fk = nullptr;

static bool inImage(uint8_t* mod, const void* p) {
    auto dos = (IMAGE_DOS_HEADER*)mod;
    auto nt = (IMAGE_NT_HEADERS*)(mod + dos->e_lfanew);
    return (uint8_t*)p >= mod && (uint8_t*)p < mod + nt->OptionalHeader.SizeOfImage;
}

static bool textSection(uint8_t* mod, uint8_t** beg, uint8_t** end) {
    auto dos = (IMAGE_DOS_HEADER*)mod;
    auto nt = (IMAGE_NT_HEADERS*)(mod + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (!memcmp(sec[i].Name, ".text", 6)) {
            *beg = mod + sec[i].VirtualAddress;
            *end = *beg + sec[i].Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

static uint32_t peTimestamp(uint8_t* mod) {
    auto dos = (IMAGE_DOS_HEADER*)mod;
    auto nt = (IMAGE_NT_HEADERS*)(mod + dos->e_lfanew);
    return nt->FileHeader.TimeDateStamp;
}

// rip-relative target of an instruction whose disp32 sits at insn+dispOff
// and whose total length is len
static uint8_t* ripTarget(const uint8_t* insn, int dispOff, int len) {
    int32_t disp;
    memcpy(&disp, insn + dispOff, 4);
    return (uint8_t*)insn + len + disp;
}

// Locate the frame configuration variables from flower_tick's own code:
//   C7 05 d32 00 00 80 3F   mov dword [timeScale], 1.0f
//   C6 05 d32 1E            mov byte  [fps], 30
//   80 3D d32 01            cmp byte  [mode], 1
//   FF 05 d32               inc dword [frameCounter]
static bool resolveFrameConfig(uint8_t* tick) {
    const size_t window = 0x300;
    for (size_t i = 0; i + 7 <= window; i++) {
        const uint8_t* p = tick + i;
        if (p[0] == 0x80 && p[1] == 0x3D && p[6] == 0x01 && !g_eng.modeByte) {
            uint8_t* t = ripTarget(p, 2, 7);
            if (inImage(g_eng.main, t)) {
                g_eng.modeByte = t;
            }
        } else if (p[0] == 0xC6 && p[1] == 0x05 && p[6] == 0x1E && !g_eng.fpsByte) {
            uint8_t* t = ripTarget(p, 2, 7);
            if (inImage(g_eng.main, t)) {
                g_eng.fpsByte = t;
            }
        } else if (p[0] == 0xC7 && p[1] == 0x05 && i + 10 <= window && p[6] == 0x00 &&
                   p[7] == 0x00 && p[8] == 0x80 && p[9] == 0x3F && !g_eng.timeScale) {
            uint8_t* t = ripTarget(p, 2, 10);
            if (inImage(g_eng.main, t)) {
                g_eng.timeScale = (float*)t;
            }
        } else if (p[0] == 0xFF && p[1] == 0x05 && !g_eng.frameCounter) {
            uint8_t* t = ripTarget(p, 2, 6);
            if (inImage(g_eng.main, t)) {
                g_eng.frameCounter = (uint32_t*)t;
            }
        }
    }
    if (!g_eng.modeByte || !g_eng.fpsByte) {
        return false;
    }
    // the two bytes are adjacent in the retail build; anything else means the
    // pattern matched something unexpected
    if (g_eng.fpsByte + 1 != g_eng.modeByte) {
        logf("verify: fps byte %p / mode byte %p are not adjacent",
             (void*)g_eng.fpsByte, (void*)g_eng.modeByte);
        return false;
    }
    return true;
}

// Find every `C6 05 d32 02` (mov byte ptr [rip+d32], 2) in main.dll .text
// whose target is the mode byte.
static int resolveWriterSites() {
    uint8_t *beg, *end;
    if (!textSection(g_eng.main, &beg, &end)) {
        return 0;
    }
    g_eng.writerCount = 0;
    for (uint8_t* p = beg; p + 7 <= end; p++) {
        if (p[0] == 0xC6 && p[1] == 0x05 && p[6] == 0x02 &&
            ripTarget(p, 2, 7) == g_eng.modeByte) {
            if (g_eng.writerCount < (int)(sizeof(g_eng.writerSites) /
                                          sizeof(g_eng.writerSites[0]))) {
                g_eng.writerSites[g_eng.writerCount++] = p;
            }
        }
    }
    return g_eng.writerCount;
}

// SwapChain::swap(unsigned) in flower_kernel loads the engine's swap chain
// pointer from a global right before calling Present:
//   48 8B 0D d32   mov rcx, [rip+d32]     <- the global
//   45 33 C0       xor r8d, r8d
static bool resolveSwapChainSlot() {
    auto swap = (uint8_t*)GetProcAddress((HMODULE)g_eng.fk,
                                         "?swap@SwapChain@render@m2@@QEAAXI@Z");
    if (!swap) {
        return false;
    }
    if (swap[0] == 0xE9) {  // export stub: jmp rel32 -> real body
        swap = ripTarget(swap, 1, 5);
    }
    for (int i = 0; i + 10 <= 0x100; i++) {
        const uint8_t* p = swap + i;
        if (p[0] == 0x48 && p[1] == 0x8B && p[2] == 0x0D && p[7] == 0x45 &&
            p[8] == 0x33 && p[9] == 0xC0) {
            uint8_t* t = ripTarget(p, 3, 7);
            if (inImage(g_eng.fk, t)) {
                g_eng.swapChainSlot = (IDXGISwapChain**)t;
                return true;
            }
        }
    }
    return false;
}

static bool resolveEngine() {
    HMODULE mm = GetModuleHandleA("main.dll");
    HMODULE fm = GetModuleHandleA("flower_kernel.dll");
    if (!mm || !fm) {
        return false;
    }
    g_eng.main = g_main = (uint8_t*)mm;
    g_eng.fk = g_fk = (uint8_t*)fm;
    logf("main.dll=%p (timestamp %08X) flower_kernel.dll=%p (timestamp %08X)",
         (void*)g_eng.main, peTimestamp(g_eng.main), (void*)g_eng.fk,
         peTimestamp(g_eng.fk));

    bool ok = true;
    auto tick = (uint8_t*)GetProcAddress(mm, "?flower_tick@@YA_NXZ");
    if (!tick) {
        logf("verify: flower_tick export missing");
        ok = false;
    } else if (!resolveFrameConfig(tick)) {
        logf("verify: frame configuration not found in flower_tick");
        ok = false;
    } else {
        logf("resolved: mode byte main+%llX fps byte main+%llX timeScale main+%llX "
             "counter main+%llX",
             (unsigned long long)(g_eng.modeByte - g_eng.main),
             (unsigned long long)(g_eng.fpsByte - g_eng.main),
             (unsigned long long)(g_eng.timeScale ? (uint8_t*)g_eng.timeScale - g_eng.main : 0),
             (unsigned long long)(g_eng.frameCounter ? (uint8_t*)g_eng.frameCounter - g_eng.main : 0));
        int n = resolveWriterSites();
        if (n == 0) {
            logf("verify: no `mov byte [mode], 2` sites found");
            ok = false;
        } else {
            logf("resolved: %d mode writer site(s)", n);
            for (int i = 0; i < n; i++) {
                logf("  writer main+%llX",
                     (unsigned long long)(g_eng.writerSites[i] - g_eng.main));
            }
        }
    }

    g_eng.setPs2Disp = (SetPs2DispFn)GetProcAddress(fm, "?SetPs2DispMode@m2@@YAX_N@Z");
    g_eng.isPs2Disp = (IsPs2DispFn)GetProcAddress(fm, "?IsPs2DispMode@m2@@YA_NXZ");
    if (!g_eng.setPs2Disp || !g_eng.isPs2Disp) {
        logf("verify: Set/IsPs2DispMode exports missing");
        ok = false;
    }
    g_eng.getSysCfg = (GetSingletonFn)GetProcAddress(
        mm, "?getSingletonInstance@?$SingletonObject@VSystemConfig@m2@@@hx@@SAPEAVSystemConfig@m2@@XZ");
    g_eng.setRefleshRate =
        (SetFloatFn)GetProcAddress(mm, "?SetRefleshRate@SystemConfig@m2@@QEAAXM@Z");
    g_eng.getRefleshRate =
        (GetFloatFn)GetProcAddress(mm, "?GetRefleshRate@SystemConfig@m2@@QEBAMXZ");
    if (!g_eng.getSysCfg || !g_eng.setRefleshRate) {
        logf("verify: SystemConfig exports missing (refresh rate config will be skipped)");
    }
    // player object global: pl00's setup method (vtable slot 6) stores `this`
    // with `48 89 2D d32` (mov [rip+d32], rbp) right after loading the state
    // callback table. Build 6990973: setup at main+0x3A8EA0, vtable main+0x68B280.
    {
        uint8_t* setup = g_eng.main + 0x3A8EA0;
        for (int i = 0; i < 0x80; i++) {
            if (setup[i] == 0x48 && setup[i + 1] == 0x89 && setup[i + 2] == 0x2D) {
                uint8_t* t = ripTarget(setup + i, 3, 7);
                if (inImage(g_eng.main, t)) {
                    g_eng.playerSlot = (uint8_t**)t;
                    g_eng.playerVtable = g_eng.main + 0x68B280;
                    logf("resolved: player slot main+%llX",
                         (unsigned long long)(t - g_eng.main));
                }
                break;
            }
        }
    }
    // task step (build 6990973: main+0x456600), verified by prologue
    {
        static const uint8_t pro[15] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x0F, 0xB7,
                                        0x51, 0x10, 0x48, 0x8B, 0xD9, 0x8B, 0xCA};
        uint8_t* f = g_eng.main + 0x456600;
        if (!memcmp(f, pro, 15)) {
            g_eng.taskStep = f;
        } else {
            logf("verify: task step prologue mismatch (task gating unavailable)");
        }
    }
    if (!resolveSwapChainSlot()) {
        logf("verify: swap chain global not found in SwapChain::swap");
        ok = false;
    } else {
        logf("resolved: swap chain slot flower_kernel+%llX",
             (unsigned long long)((uint8_t*)g_eng.swapChainSlot - g_eng.fk));
    }
    return ok;
}

// ---------------------------------------------------------------------------
// Frame pacing
// ---------------------------------------------------------------------------

static HANDLE g_timer = nullptr;
static bool g_timerHighRes = false;
static bool g_timePeriodSet = false;

static void initTiming() {
    g_timer = CreateWaitableTimerExW(nullptr, nullptr,
                                     CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_ALL_ACCESS);
    g_timerHighRes = g_timer != nullptr;
    if (!g_timer) {
        g_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    // 1 ms scheduler granularity as a fallback for the non-high-res path
    g_timePeriodSet = timeBeginPeriod(1) == TIMERR_NOERROR;
    logf("timing: qpc %lld Hz, waitable timer %s, timeBeginPeriod(1) %s",
         (long long)g_qpcFreq,
         g_timer ? (g_timerHighRes ? "high-resolution" : "standard") : "unavailable",
         g_timePeriodSet ? "ok" : "failed");
}

// How early the timer is asked to wake before a target, so that the spin
// after it absorbs the timer's lateness. The rule is ReLimiter's (MIT,
// github.com/RankFTW/ReLimiter, src/wake_guard.cpp): the 99th percentile of
// the newest wakes' measured lateness plus 150 us, at most 2 ms. Its floor is
// 0.8 ms; this one is 0.5 ms, the fixed margin before 2026-11-26, so a timer
// that wakes on time spins no longer than it did. Kept by the frame thread
// alone; the watcher reads g_wakeMarginTicks.
static const int kWakeSamples = 128;
struct WakeStats {
    LONGLONG late[kWakeSamples];  // wake minus the wake asked for, QPC ticks
    int n;                        // samples held, up to kWakeSamples
    int head;                     // the slot the next sample goes in
    int sinceUpdate;              // samples since the margin was computed
    LONGLONG margin;              // QPC ticks; 0 until the first sample
};
static WakeStats g_wake = {};
static volatile LONGLONG g_wakeMarginTicks = 0;

static LONGLONG wakeMarginFor(const WakeStats& w, LONGLONG freq) {
    const LONGLONG lo = freq / 2000;  // 0.5 ms
    const LONGLONG hi = freq / 500;   // 2 ms
    if (w.n < 4) {
        return lo;
    }
    LONGLONG s[kWakeSamples];
    memcpy(s, w.late, sizeof(s[0]) * (size_t)w.n);
    const int k = (99 * w.n + 99) / 100 - 1;  // the 99th percentile's rank
    std::nth_element(s, s + k, s + w.n);
    const LONGLONG m = s[k] + freq * 150 / 1000000;
    return m < lo ? lo : m > hi ? hi : m;
}

static void wakeRecord(WakeStats& w, LONGLONG late, LONGLONG freq) {
    w.late[w.head] = late;
    w.head = (w.head + 1) % kWakeSamples;
    if (w.n < kWakeSamples) {
        w.n++;
    }
    if (++w.sinceUpdate >= 8 || w.n == 4) {
        w.sinceUpdate = 0;
        w.margin = wakeMarginFor(w, freq);
    }
}

// One timed sleep of `ticks` (more than 0); true when it slept.
static bool timedSleep(LONGLONG ticks) {
    if (g_timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(ticks * 10000000LL / g_qpcFreq);  // 100 ns, relative
        return SetWaitableTimerEx(g_timer, &due, 0, nullptr, nullptr, nullptr, 0) &&
               WaitForSingleObject(g_timer, 100) == WAIT_OBJECT_0;
    }
    Sleep((DWORD)(ticks * 1000 / g_qpcFreq));
    return true;
}

// Sleep until the QPC timestamp `target`: the timer wakes a margin early and
// a spin covers the rest. Each timed wake's lateness feeds the margin, and
// this one's is returned (QPC ticks; -1 when no timed sleep ended the wait).
static LONGLONG waitUntil(LONGLONG target) {
    const LONGLONG margin = g_wake.margin ? g_wake.margin : g_qpcFreq / 2000;
    const LONGLONG now = qpc();
    LONGLONG late = -1;
    if (target - now > margin) {
        const LONGLONG wake = target - margin;
        if (timedSleep(wake - now)) {
            late = qpc() - wake;
            wakeRecord(g_wake, late, g_qpcFreq);
            g_wakeMarginTicks = g_wake.margin;
        }
    }
    while (qpc() < target) {
        YieldProcessor();
    }
    return late;
}

// The frame thread's priority (FixWakePriority). A wait's spin covers the
// margin, but a timer that fires later than that delays the frame, and at
// normal priority that happened more often. On the development PC
// (2026-11-27, at 120 without ReLimiter, 90 s of each, alternated) 0.23% of
// the waits ended more than 0.5 ms past their slot, against 0.07% with the
// frame thread registered with MMCSS (Windows' multimedia class scheduler) as
// "Games", and 0.05% with the engine's two worker loops spinning as shipped
// (FixWorkerSpin=0). ReLimiter registers the thread that presents the same
// way, and with it the rate was 0.07 to 0.09% whatever else was set. So
// after a second of pacing the patch registers the frame thread itself,
// unless it already runs above normal priority: another tool's registration,
// such as ReLimiter's, which comes with its first Present. The registration
// holds for the session, F9's 30 included, as ReLimiter's does. The scene
// control's `mmcss on|off` registers or reverts the patch's own, live.
static volatile LONG g_mmcssAsk = -1;      // the scene control's: -1 as configured, 0 or 1
static volatile LONG g_mmcssOurs = 0;      // the patch's registration is in force
static volatile LONG g_framePriority = 0;  // the frame thread's, as last seen

static HANDLE mmcssGames() {
    typedef HANDLE(WINAPI * AvSetFn)(LPCWSTR, LPDWORD);
    static const HMODULE avrt = LoadLibraryA("avrt.dll");
    const AvSetFn set =
        avrt ? (AvSetFn)GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW") : nullptr;
    DWORD index = 0;
    return set ? set(L"Games", &index) : nullptr;
}

static void mmcssRevert(HANDLE task) {
    typedef BOOL(WINAPI * AvRevertFn)(HANDLE);
    static const HMODULE avrt = LoadLibraryA("avrt.dll");
    const AvRevertFn revert =
        avrt ? (AvRevertFn)GetProcAddress(avrt, "AvRevertMmThreadCharacteristics") : nullptr;
    if (revert) {
        revert(task);
    }
}

// On the frame thread, from paceFrame.
static void frameThreadPriority() {
    static int paced = 0;          // frames paced before the decision; -1 after it
    static HANDLE task = nullptr;  // the patch's registration
    static LONG applied = -1;      // the scene control's request last applied
    const LONG ask = g_mmcssAsk;
    if (ask >= 0 && ask != applied) {
        applied = ask;
        paced = -1;  // the scene control decides from now on
        if (ask && !task) {
            task = mmcssGames();
        } else if (!ask && task) {
            mmcssRevert(task);
            task = nullptr;
        }
        InterlockedExchange(&g_mmcssOurs, task ? 1 : 0);
        InterlockedExchange(&g_framePriority, GetThreadPriority(GetCurrentThread()));
        logf("scene: the frame thread's MMCSS registration %s (priority %ld)",
             task ? "in" : "out", (long)g_framePriority);
        return;
    }
    if (paced < 0 || ++paced < 120) {
        return;
    }
    paced = -1;
    const int before = GetThreadPriority(GetCurrentThread());
    InterlockedExchange(&g_framePriority, before);
    if (!g_cfg.fixWakePriority) {
        logf("frame thread: priority %d, left as it is (FixWakePriority=0)", before);
        return;
    }
    if (before > THREAD_PRIORITY_HIGHEST) {
        logf("frame thread: already at priority %d (another tool's MMCSS registration, such "
             "as ReLimiter's); left as it is", before);
        return;
    }
    task = mmcssGames();
    InterlockedExchange(&g_mmcssOurs, task ? 1 : 0);
    InterlockedExchange(&g_framePriority, GetThreadPriority(GetCurrentThread()));
    if (task) {
        logf("frame thread: registered with MMCSS as Games (priority %d -> %ld)", before,
             (long)g_framePriority);
    } else {
        logf("frame thread: MMCSS registration failed (error %lu); normal priority",
             (unsigned long)GetLastError());
    }
}

// The frame grid: frame n is released at epoch + n / hz, computed from the
// epoch each time, so rounding never accumulates. The rate follows the
// engine config the patch asked for, 60 or 120 Hz. The rules for a frame
// that misses its slot are ReLimiter's (MIT, docs/FRAME_PACING.md there): a
// late frame is never held, and the slots after it are not squeezed to make
// up the time.
//  - Late by up to the tolerance, max(1/4 period, 0.5 ms): released at once
//    and the grid stays, so small overruns cost no game time (the game
//    advances one step per frame, so game speed is frames per second).
//  - Later (a slow frame, a load, alt-tab): the grid restarts from now, also
//    released at once. Until 2026-11-26 it restarted a period ahead, so each
//    late frame cost a period more: a PC needing 9 ms a frame ran at 58 fps
//    at 120, the game at half speed, where it now runs at 111.
//  - A slot more than two periods ahead means the grid is stale (the rate
//    changed under it): it restarts as well, so no wait is ever longer than
//    two periods (one past, a spin to a target far ahead froze the game).
// paceNext is the rule alone, on given times, for OkamiPacingSelfTest.
struct PaceGrid {
    LONGLONG epoch;  // QPC of the grid's start; 0 = start a new one
    LONGLONG index;  // frames released since the start
};
enum PaceVerdict { PACE_START, PACE_WAIT, PACE_KEPT, PACE_RESTART, PACE_STALE };

// When to release the next frame (QPC), or 0 for at once.
static LONGLONG paceNext(PaceGrid& g, LONGLONG now, LONGLONG hz, LONGLONG freq, PaceVerdict* why) {
    const LONGLONG step = freq / hz;
    const LONGLONG tol = step / 4 > freq / 2000 ? step / 4 : freq / 2000;
    if (g.epoch) {
        g.index++;
        const LONGLONG ahead = g.epoch + (g.index * freq) / hz - now;
        if (ahead >= 0 && ahead <= 2 * step) {
            *why = PACE_WAIT;
            return now + ahead;
        }
        if (ahead < 0 && -ahead <= tol) {
            *why = PACE_KEPT;
            return 0;
        }
        *why = ahead < 0 ? PACE_RESTART : PACE_STALE;
    } else {
        *why = PACE_START;
    }
    g.epoch = now;
    g.index = 0;
    return 0;
}

// The rule before 2026-11-26, for OkamiPacingSelfTest's old-rule run only.
static LONGLONG paceNextOld(PaceGrid& g, LONGLONG now, LONGLONG hz, LONGLONG freq,
                            PaceVerdict* why) {
    const LONGLONG step = freq / hz;
    const LONGLONG prevTarget = g.epoch + (g.index * freq) / hz;
    *why = PACE_WAIT;
    if (g.epoch == 0 || now - prevTarget > step) {
        *why = g.epoch ? PACE_RESTART : PACE_START;
        g.epoch = now;
        g.index = 0;
    }
    g.index++;
    return g.epoch + (g.index * freq) / hz;
}

static PaceGrid g_pace = {};
static volatile LONG g_targetHz = 60;
static volatile LONG g_paceReset = 0;     // the watcher asks for a new grid
static volatile LONG g_paceKept = 0;      // frames late within the tolerance
static volatile LONG g_paceRestarts = 0;  // restarts after a late frame
static volatile LONG g_paceStale = 0;     // restarts for a slot too far ahead
static volatile LONG g_paceBefore = 0;    // wait before Present (applyEngineCap: the engine's loose)

// From the watcher: the frame thread starts a new grid at its next frame.
static void paceReset() {
    InterlockedExchange(&g_paceReset, 1);
}

// A frame, measured in the Present shim: the game's part (from the later of
// the last Present's return and the pacer's last wake, to the game's call of
// Present: its tick and draw calls, CPU time unless something else waits in
// there), Present's (which blocks while the GPU is behind), and the gap from
// one Present call to the next: the cadence the display gets. The engine's
// own limiter spins right before Present while it paces (see "The engine's
// own frame limiter"), inside the game's part; with it loose and the patch
// pacing at Present, the game's part is the work. ReLimiter (enforcement at
// SimulationStart) waits inside the game's part too. Against the period, the
// game's part is the CPU headroom, what a heavier setting (DrawDistance)
// costs; the gaps say how even the frames are.
// The frame thread adds each frame in 0.1 ms buckets; the watcher takes the
// lot (workTake) for its `frame work:` line.
// The pacer's own wait is measured too: how late its timer woke past the
// wake it asked for (the margin's spin hides up to the margin), and the waits
// that ended more than 0.5 ms past their slot, each a present that went out
// late and the next gap short.
struct WorkStats {
    uint32_t histGame[400];      // the game's part, 0.0 .. 39.9 ms
    uint32_t histGap[400];       // the gap from one Present call to the next
    uint32_t overGame, overGap;  // 40 ms or more
    uint32_t n;
    double sumGameMs, maxGameMs, sumPresentMs, maxPresentMs, maxGapMs;
    uint32_t histLate[400];  // a timed wake's lateness, 0.00 .. 3.99 ms
    uint32_t overLate;       // 4 ms or more
    uint32_t nLate;          // timed wakes
    uint32_t pastSlot;       // waits that ended more than 0.5 ms past their slot
    double maxLateMs, maxPastMs;
};
static SRWLOCK g_workLock = SRWLOCK_INIT;
static WorkStats g_work = {};
static WorkStats g_workScene = {};      // the scene control's `work` window
static bool g_workSceneOn = false;      // under g_workLock
// the frame thread's own, for the measure
static LONGLONG g_lastWake = 0;           // when the pacer's last wait ended
static LONGLONG g_prevPresentCall = 0;    // when the last Present was called (0: start over)
static LONGLONG g_prevPresentReturn = 0;  // and when it returned
static LONGLONG g_frameLate = -1;  // the last wait's timed wake, its lateness (-1: none)
static LONGLONG g_framePast = -1;  // how far past its slot the last wait ended (-1: no wait)

static void workBucket(uint32_t* hist, uint32_t& over, double ms) {
    const int b = (int)(ms * 10.0);
    if (b >= 0 && b < 400) {
        hist[b]++;
    } else {
        over++;
    }
}

static void workAddTo(WorkStats& w, double gameMs, double presentMs, double gapMs,
                      double lateMs, double pastMs) {
    workBucket(w.histGame, w.overGame, gameMs);
    workBucket(w.histGap, w.overGap, gapMs);
    w.n++;
    w.sumGameMs += gameMs;
    w.sumPresentMs += presentMs;
    if (gameMs > w.maxGameMs) {
        w.maxGameMs = gameMs;
    }
    if (presentMs > w.maxPresentMs) {
        w.maxPresentMs = presentMs;
    }
    if (gapMs > w.maxGapMs) {
        w.maxGapMs = gapMs;
    }
    if (lateMs >= 0.0) {
        const int b = (int)(lateMs * 100.0);
        if (b < 400) {
            w.histLate[b]++;
        } else {
            w.overLate++;
        }
        w.nLate++;
        if (lateMs > w.maxLateMs) {
            w.maxLateMs = lateMs;
        }
    }
    if (pastMs > 0.5) {
        w.pastSlot++;
    }
    if (pastMs > w.maxPastMs) {
        w.maxPastMs = pastMs;
    }
}

// A frame, with the pacer's last wait (taken here: on the frame thread, the
// wait before Present is this frame's, the wait after it the last frame's).
static void workAdd(LONGLONG gameTicks, LONGLONG presentTicks, LONGLONG gapTicks) {
    const double f = 1000.0 / (double)g_qpcFreq;
    const double gameMs = (double)gameTicks * f;
    const double presentMs = (double)presentTicks * f;
    const double gapMs = (double)gapTicks * f;
    const double lateMs = g_frameLate >= 0 ? (double)g_frameLate * f : -1.0;
    const double pastMs = g_framePast >= 0 ? (double)g_framePast * f : -1.0;
    g_frameLate = g_framePast = -1;
    AcquireSRWLockExclusive(&g_workLock);
    workAddTo(g_work, gameMs, presentMs, gapMs, lateMs, pastMs);
    if (g_workSceneOn) {
        workAddTo(g_workScene, gameMs, presentMs, gapMs, lateMs, pastMs);
    }
    ReleaseSRWLockExclusive(&g_workLock);
}

static void workTake(WorkStats* out) {
    AcquireSRWLockExclusive(&g_workLock);
    *out = g_work;
    memset(&g_work, 0, sizeof(g_work));
    ReleaseSRWLockExclusive(&g_workLock);
}

// The scene control's own window, beside the minute's: begin, then end.
static void workSceneBegin() {
    AcquireSRWLockExclusive(&g_workLock);
    memset(&g_workScene, 0, sizeof(g_workScene));
    g_workSceneOn = true;
    ReleaseSRWLockExclusive(&g_workLock);
}

static void workSceneEnd(WorkStats* out) {
    AcquireSRWLockExclusive(&g_workLock);
    *out = g_workScene;
    g_workSceneOn = false;
    ReleaseSRWLockExclusive(&g_workLock);
}

// The q-th quantile (0..1) of n values in 0.1 ms buckets, in ms (a bucket's
// upper edge).
static double workQuantile(const uint32_t* hist, uint32_t n, double q) {
    const uint32_t want = (uint32_t)(q * (double)n + 0.5);
    uint32_t seen = 0;
    for (int b = 0; b < 400; b++) {
        seen += hist[b];
        if (seen >= want && seen) {
            return (b + 1) / 10.0;
        }
    }
    return 40.0;
}

// The frames whose game part alone filled the slot (whole buckets at or
// above it): those that could not have presented on time.
static uint32_t workOverSlot(const WorkStats& w, double slotMs) {
    uint32_t over = w.overGame;
    for (int b = 0; b < 400; b++) {
        if (b / 10.0 >= slotMs) {
            over += w.histGame[b];
        }
    }
    return over;
}

// The share of Present-to-Present gaps more than 0.5 ms off the period.
static double workGapOff(const WorkStats& w, double slotMs) {
    if (!w.n) {
        return 0.0;
    }
    uint32_t off = w.overGap;
    for (int b = 0; b < 400; b++) {
        const double mid = (b + 0.5) / 10.0;
        if (mid < slotMs - 0.5 || mid > slotMs + 0.5) {
            off += w.histGap[b];
        }
    }
    return 100.0 * (double)off / (double)w.n;
}

// The q-th quantile of the timed wakes' lateness (0.01 ms buckets), in ms.
static double workLateQuantile(const WorkStats& w, double q) {
    const uint32_t want = (uint32_t)(q * (double)w.nLate + 0.5);
    uint32_t seen = 0;
    for (int b = 0; b < 400; b++) {
        seen += w.histLate[b];
        if (seen >= want && seen) {
            return (b + 1) / 100.0;
        }
    }
    return 4.0;
}

// "game avg .. ms (p50, p95, p99, max), Present avg .. (max ..); F over the
// slot; presents every p1/p50/p99 ms (max ..), O% more than 0.5 ms off;
// timer late p50/p99/p99.9 .. ms (max ..) over N waits, P ended more than
// 0.5 ms past their slot (max ..)"
static void workDescribe(const WorkStats& w, double slotMs, char* out, size_t n) {
    if (!w.n) {
        snprintf(out, n, "no frames measured");
        return;
    }
    const double game = w.sumGameMs / (double)w.n;
    const double present = w.sumPresentMs / (double)w.n;
    char wake[200] = "; no timed waits";
    if (w.nLate) {
        snprintf(wake, sizeof(wake),
                 "; timer late p50/p99/p99.9 %.2f/%.2f/%.2f ms (max %.2f) over %lu waits, %lu "
                 "ended more than 0.5 ms past their slot (max %.1f)",
                 workLateQuantile(w, 0.50), workLateQuantile(w, 0.99), workLateQuantile(w, 0.999),
                 w.maxLateMs, (unsigned long)w.nLate, (unsigned long)w.pastSlot, w.maxPastMs);
    }
    snprintf(out, n,
             "game avg %.2f ms (p50 %.1f, p95 %.1f, p99 %.1f, max %.1f), Present avg %.2f "
             "(max %.1f); %lu over the %.2f ms slot; presents every %.1f/%.1f/%.1f ms "
             "(p1/p50/p99, max %.1f), %.1f%% more than 0.5 ms off%s",
             game, workQuantile(w.histGame, w.n, 0.50), workQuantile(w.histGame, w.n, 0.95),
             workQuantile(w.histGame, w.n, 0.99), w.maxGameMs, present, w.maxPresentMs,
             (unsigned long)workOverSlot(w, slotMs), slotMs, workQuantile(w.histGap, w.n, 0.01),
             workQuantile(w.histGap, w.n, 0.50), workQuantile(w.histGap, w.n, 0.99), w.maxGapMs,
             workGapOff(w, slotMs), wake);
}

// Fast loading (the scene control's `fastload on`, see "Loading screens"):
// while an area change's loading screen, or the boot's, is open and its loader
// has not said it is done (main+B6B2AC bit 15 or main+B6B2B0 bit 4, and
// main+B31980 set, main+B31981 clear), the pacer does not wait and the
// engine's limiter is lifted, so the loader's
// once-a-frame steps run as fast as frames can be made. Only one frame per
// slot is shown (the others skip Present, so no vsync or frame limiter down
// the chain holds them back), and the screen's own update keeps the rate's
// pace (loadingUpdateHook), so the screen looks as it always does.
static volatile LONG g_fastLoad = 0;     // asked for
static volatile LONG g_fastLoadNow = 0;  // a loading screen is up and nothing waits
static const volatile uint8_t* g_loadOpen = nullptr;  // main+B31980, set at the install
static const volatile uint8_t* g_loadDone = nullptr;  // main+B31981
static const volatile LONG* g_areaChange = nullptr;   // main+B6B2AC, bit 15
static const volatile LONG* g_loadGame = nullptr;     // main+B217C4, bit 18
static const volatile LONG* g_loadKind = nullptr;     // main+B6B2B0, bit 4: the boot's
static volatile LONG g_fastLoadFrames = 0;            // frames run fast, all screens
static volatile LONG g_fastLoadSkipped = 0;           // of those, not shown
static LONGLONG g_fastLoadShown = 0;  // qpc of the last one shown, 0 = none yet

static bool fastLoadRate();  // 60 or 120 with the shim in (after g_fps60)

static bool fastLoadFrame() {
    // at 60 and 120 only, with the shim in: 30 is the game as shipped; and
    // never with the loading screen's game on (main+B217C4 bit 18: a button
    // draws flowers, every 60 presses give a reward, up to five, and the
    // screen stays up 480 of U's ticks): it reads the button once an update
    // and counts its time in frames
    const bool up = g_fastLoad && fastLoadRate() && g_loadOpen && *g_loadOpen && !*g_loadDone &&
                    ((*g_areaChange & (1L << 15)) || (*g_loadKind & (1L << 4))) &&
                    !(*g_loadGame & (1L << 18));
    if (up != (g_fastLoadNow != 0)) {
        InterlockedExchange(&g_fastLoadNow, up ? 1 : 0);
    }
    return up;
}

// Once a slot: true for the first call, then for the first call a slot or
// more after the last one let through. `at` keeps the slots' cadence (it
// steps by a slot) unless a call comes two slots late, which starts it over.
static bool slotDue(LONGLONG& at, LONGLONG now, LONGLONG slot) {
    if (at && now - at < slot) {
        return false;
    }
    at = at && now - at < 2 * slot ? at + slot : now;
    return true;
}

static LONGLONG fastLoadSlot() {
    return g_qpcFreq / (g_targetHz > 0 ? g_targetHz : 60);
}

// From the Present shim: true = a fast frame before the next slot, which is
// not shown. The first fast frame is.
static bool fastLoadSkip() {
    if (!fastLoadFrame()) {
        g_fastLoadShown = 0;
        return false;
    }
    if (!slotDue(g_fastLoadShown, qpc(), fastLoadSlot())) {
        InterlockedIncrement(&g_fastLoadSkipped);
        InterlockedIncrement(&g_fastLoadFrames);
        return true;
    }
    return false;
}

// The grid's wait, on the frame thread, from the Present shim: before the
// game's Present while the engine's limiter is loose (the patch alone paces,
// so it presents at the slot), after it otherwise (as up to 1.0.4).
static void paceFrame() {
    if (InterlockedExchange(&g_paceReset, 0)) {
        g_pace.epoch = 0;
        g_lastWake = 0;
        g_prevPresentCall = 0;  // a new grid: the frame across it is not measured
    }
    if (g_cfg.variableDt && g_targetHz == 0) {
        g_pace.epoch = 0;
        g_frameLate = g_framePast = -1;
        g_lastWake = qpc();
        if (fastLoadFrame()) {
            InterlockedIncrement(&g_fastLoadFrames);  // a shown one (the log's count)
        }
        return;
    }
    if (fastLoadFrame()) {
        g_pace.epoch = 0;  // the grid starts over once the screen is gone
        g_frameLate = g_framePast = -1;
        g_lastWake = qpc();
        InterlockedIncrement(&g_fastLoadFrames);
        return;
    }
    frameThreadPriority();
    const LONGLONG hz = g_targetHz > 0 ? g_targetHz : 60;
    PaceVerdict why;
    const LONGLONG target = paceNext(g_pace, qpc(), hz, g_qpcFreq, &why);
    if (why == PACE_KEPT) {
        InterlockedIncrement(&g_paceKept);
    } else if (why == PACE_RESTART) {
        InterlockedIncrement(&g_paceRestarts);
    } else if (why == PACE_STALE) {
        InterlockedIncrement(&g_paceStale);
    }
    g_frameLate = target ? waitUntil(target) : -1;
    g_lastWake = qpc();
    g_framePast = target ? g_lastWake - target : -1;
}

// Offline self-test, driven by tools/verify_pacing.py: the frame grid on
// simulated frames (each case a work time per frame; the waits are added to
// the simulated clock, not slept) and the wake margin on given lateness
// samples. With oldRule, the rules before 2026-11-26 instead (a restart a
// period ahead, no stale check, a fixed 0.5 ms margin), for --break old.
// Writes <outDir>\pacing.txt: a `case` line per grid case, a `margin` line
// (in us) per margin case.
extern "C" __declspec(dllexport) int OkamiPacingSelfTest(const char* outDir, int oldRule) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\pacing.txt", outDir);
    FILE* f = fopen(path, "w");
    if (!f) {
        return 1;
    }
    struct Case {
        const char* name;
        LONGLONG freq, hz;
        int kind;     // 0 steady a ms, 1 uniform a..b ms, 2 steady a with one b ms
                      // stall, 3 steady a with the rate halved midway, no reset
        double a, b;
    };
    static const Case cases[] = {
        {"steady6", 10000000, 120, 0, 6, 0},       {"steady9", 10000000, 120, 0, 9, 0},
        {"steady11", 10000000, 120, 0, 11, 0},     {"uniform5_9", 10000000, 120, 1, 5, 9},
        {"uniform6_10", 10000000, 120, 1, 6, 10},  {"stall", 10000000, 120, 2, 6, 200},
        {"steady6_at60", 10000000, 60, 0, 6, 0},   {"oddfreq_uniform5_9", 3579545, 120, 1, 5, 9},
        {"stale", 10000000, 120, 3, 6, 0},
    };
    const int frames = 20000;
    for (const Case& c : cases) {
        PaceGrid g = {};
        uint32_t rng = 0x9E3779B9u;
        LONGLONG hz = c.hz, t = 1000000000LL, start = t, lastPresent = 0, maxWait = 0, maxGap = 0;
        int restarts = 0, kept = 0, stale = 0, shortGaps = 0, longGaps = 0;
        for (int i = 0; i < frames; i++) {
            double ms = c.a;
            if (c.kind == 1) {
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                ms = c.a + (c.b - c.a) * (double)rng / 4294967296.0;
            } else if (c.kind == 2 && i == 1000) {
                ms = c.b;
            } else if (c.kind == 3 && i == frames / 4) {
                hz = c.hz / 2;
            }
            t += (LONGLONG)(ms * (double)c.freq / 1000.0);  // the frame's work, then its Present
            const LONGLONG step = c.freq / hz;
            const LONGLONG tol = step / 4 > c.freq / 2000 ? step / 4 : c.freq / 2000;
            if (lastPresent) {
                const LONGLONG gap = t - lastPresent;
                maxGap = gap > maxGap ? gap : maxGap;
                shortGaps += gap < step - tol;
                longGaps += gap > step + tol;
            }
            lastPresent = t;
            PaceVerdict why;
            const LONGLONG target = oldRule ? paceNextOld(g, t, hz, c.freq, &why)
                                            : paceNext(g, t, hz, c.freq, &why);
            restarts += why == PACE_RESTART;
            kept += why == PACE_KEPT;
            stale += why == PACE_STALE;
            if (target > t) {
                maxWait = target - t > maxWait ? target - t : maxWait;
                t = target;
            }
        }
        fprintf(f,
                "case %s fps=%.3f restarts=%d kept=%d stale=%d maxwait_us=%lld short=%d long=%d "
                "maxgap_us=%lld\n",
                c.name, (double)frames * (double)c.freq / (double)(t - start), restarts, kept,
                stale, (long long)(maxWait * 1000000 / c.freq), shortGaps, longGaps,
                (long long)(maxGap * 1000000 / c.freq));
    }
    struct MarginCase {
        const char* name;
        int n1, us1, n2, us2;  // n1 samples us1 late, then n2 samples us2 late
    };
    static const MarginCase margins[] = {
        {"few", 3, 1000, 0, 0},       {"ontime", 128, 50, 0, 0},  {"late", 126, 200, 2, 900},
        {"tail", 127, 100, 1, 1500},  {"wild", 128, 5000, 0, 0},  {"window", 100, 3000, 128, 100},
    };
    for (const MarginCase& m : margins) {
        const LONGLONG freq = 10000000;
        WakeStats w = {};
        for (int i = 0; i < m.n1; i++) {
            wakeRecord(w, (LONGLONG)m.us1 * freq / 1000000, freq);
        }
        for (int i = 0; i < m.n2; i++) {
            wakeRecord(w, (LONGLONG)m.us2 * freq / 1000000, freq);
        }
        const LONGLONG margin = oldRule ? freq / 2000 : wakeMarginFor(w, freq);
        fprintf(f, "margin %s %lld\n", m.name, (long long)(margin * 1000000 / freq));
    }
    return fclose(f) == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Present shim + swap chain vtable patch
// ---------------------------------------------------------------------------

typedef HRESULT(STDMETHODCALLTYPE* PresentFn)(IDXGISwapChain*, UINT, UINT);

// Every vtable we have patched, with the Present it originally held. The
// engine's swap chain pointer can change class over its lifetime (the game
// recreates it, and overlays such as ReShade or frame limiters wrap it in
// proxies), so the shim looks up the original by the calling object's vtable
// instead of trusting a single saved pointer.
struct PresentHook {
    void** slot;      // &vtable[8]
    PresentFn orig;   // what the slot held before we patched it
};
static PresentHook g_hooks[8];
static int g_hookCount = 0;
static volatile LONG g_presentPatched = 0;  // 1 while the live vtable is ours
static volatile LONG g_presentCount = 0;
static volatile LONG g_lastGameSync = -1;

static const char* moduleNameOf(const void* addr, char* buf, size_t n) {
    HMODULE m = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &m) &&
        m) {
        char path[MAX_PATH];
        if (GetModuleFileNameA(m, path, MAX_PATH)) {
            const char* s = strrchr(path, '\\');
            snprintf(buf, n, "%s+%llX", s ? s + 1 : path,
                     (unsigned long long)((const uint8_t*)addr - (const uint8_t*)m));
            return buf;
        }
    }
    snprintf(buf, n, "%p", addr);
    return buf;
}

// A layer can also put its own copy of a class vtable on a swap chain:
// ReLimiter 4.1 (its vtable_copy_at_present, on by default) copies the native
// object's class vtable as it stands, every slot, puts its thunks in Present
// (8) and Present1 (22), and its thunk then calls the Present the copy was
// made from. When that class vtable was one we had patched, the call comes
// back to the shim with the object's vptr on the copy, which no hook names;
// failing it (as up to 26f67d46) meant no frame ever reached the screen, a
// white window at 60 and 120 (2026-11-28). The copy keeps the class's other
// methods, so its class is the hooked vtable that holds the same
// IDXGISwapChain methods (slots 0 to 17 less Present), and the next Present
// down the chain is that hook's original. Found once per copy, then cached.
struct PresentAlias {
    void** vt;       // the copy
    PresentFn orig;  // the original of the hooked vtable it copies
};
static PresentAlias g_aliases[8];
static volatile LONG g_aliasCount = 0;
static SRWLOCK g_aliasLock = SRWLOCK_INIT;
static const int kSwapChainMethods = 18;  // IUnknown 0-2, IDXGIObject 3-6, 7, IDXGISwapChain 8-17
static const int kAliasMinShared = 12;    // of the 17 compared: other hooks may own a few slots
// the self-test's break modes (tools/verify_present_chain.py): 1 = the exact
// lookup only (up to 26f67d46), 2 = a new vtable hooked at first sight
static volatile LONG g_presentChainBreak = 0;

// The hooked vtable that `vt` is a copy of (index into g_hooks), or -1.
static int presentClassOf(void** vt) {
    int best = -1, bestShared = 0;
    for (int i = 0; i < g_hookCount; i++) {
        void** hv = g_hooks[i].slot - 8;
        int shared = 0;
        for (int s = 0; s < kSwapChainMethods; s++) {
            if (s != 8 && vt[s] == hv[s]) {
                shared++;
            }
        }
        if (shared > bestShared) {
            best = i;
            bestShared = shared;
        }
    }
    return bestShared >= kAliasMinShared ? best : -1;
}

static PresentFn origPresentFor(IDXGISwapChain* sc) {
    void** vt = *(void***)sc;
    for (int i = 0; i < g_hookCount; i++) {
        if (g_hooks[i].slot == &vt[8]) {
            return g_hooks[i].orig;
        }
    }
    if (g_presentChainBreak == 1) {
        return nullptr;
    }
    const LONG n = g_aliasCount;
    for (LONG i = 0; i < n; i++) {
        if (g_aliases[i].vt == vt) {
            return g_aliases[i].orig;
        }
    }
    // a vtable seen for the first time: a copy of one we hooked?
    AcquireSRWLockExclusive(&g_aliasLock);
    PresentFn orig = nullptr;
    for (LONG i = 0; i < g_aliasCount; i++) {
        if (g_aliases[i].vt == vt) {
            orig = g_aliases[i].orig;
        }
    }
    const int cls = orig ? -1 : presentClassOf(vt);
    if (cls >= 0) {
        orig = g_hooks[cls].orig;
        const LONG k = g_aliasCount;
        if (k < (LONG)(sizeof(g_aliases) / sizeof(g_aliases[0]))) {
            g_aliases[k].vt = vt;
            g_aliases[k].orig = orig;
            InterlockedExchange(&g_aliasCount, k + 1);  // publish after the entry
            char a[96], b[96], c[96];
            logf("present: swap chain vtable %s is another layer's copy of the hooked vtable "
                 "%s (ReLimiter makes such copies); its Present goes on to %s",
                 moduleNameOf(vt, a, sizeof(a)), moduleNameOf(g_hooks[cls].slot - 8, b, sizeof(b)),
                 moduleNameOf((void*)orig, c, sizeof(c)));
        }
    }
    ReleaseSRWLockExclusive(&g_aliasLock);
    return orig;
}

// The game hands its own swap chain slot (flower_kernel+11C290) to
// CreateSwapChain, so while the layers above set up (ReShade's add-ons:
// about 0.17 s with ReLimiter), the slot holds the native swap chain that
// ReShade's proxy then replaces. Hooking that object patches DXGI's own
// class vtable, which ReLimiter's copy then carries (above). A vtable not
// hooked before is therefore hooked only once the slot has held the same
// object for kSwapChainSettleMs; one hooked before is re-armed at once.
static const ULONGLONG kSwapChainSettleMs = 500;
struct SwapChainSettle {
    const void* obj;  // the object last seen in the slot
    ULONGLONG since;  // when it was first seen there (GetTickCount64)
};
static SwapChainSettle g_settle = {nullptr, 0};

static bool swapChainSettled(SwapChainSettle& st, const void* obj, ULONGLONG now) {
    if (g_presentChainBreak == 2) {
        return true;
    }
    if (obj != st.obj) {
        st.obj = obj;
        st.since = now;
        return false;
    }
    return now - st.since >= kSwapChainSettleMs;
}

static void logSwapChainInfo(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC d;
    if (SUCCEEDED(sc->GetDesc(&d))) {
        logf("swapchain: %ux%u refresh=%u/%u windowed=%d swapeffect=%d buffers=%u "
             "flags=0x%X format=%d",
             d.BufferDesc.Width, d.BufferDesc.Height, d.BufferDesc.RefreshRate.Numerator,
             d.BufferDesc.RefreshRate.Denominator, (int)d.Windowed, (int)d.SwapEffect,
             d.BufferCount, d.Flags, (int)d.BufferDesc.Format);
    }
    BOOL fs = FALSE;
    IDXGIOutput* out = nullptr;
    if (SUCCEEDED(sc->GetFullscreenState(&fs, &out))) {
        char name[64] = "?";
        if (out) {
            DXGI_OUTPUT_DESC od;
            if (SUCCEEDED(out->GetDesc(&od))) {
                WideCharToMultiByte(CP_UTF8, 0, od.DeviceName, -1, name, sizeof(name),
                                    nullptr, nullptr);
            }
            out->Release();
        }
        logf("swapchain: fullscreen=%d output=%s", (int)fs, name);
    }
}

// Overlays and drivers (ReShade, NVIDIA's NvPresent64 layer, ...) wrap the
// swap chain in proxies that forward Present to the next layer. If more than
// one of those vtables ends up patched, the shim is re-entered on the same
// thread for a single game frame; only the outermost call may pace and count.
static thread_local int t_presentDepth = 0;

// The scene control's screenshot (shotOnPresent, defined with the scene
// control): raised by the watcher, taken by the frame thread in the shim.
static volatile LONG g_shotPending = 0;
static void shotOnPresent(IDXGISwapChain* sc);

static const int kPresentDepthMax = 8;

static HRESULT STDMETHODCALLTYPE presentShim(IDXGISwapChain* sc, UINT sync, UINT flags) {
    PresentFn orig = origPresentFor(sc);
    if (t_presentDepth > 0 || !g_presentPatched) {
        // a nested layer (the outer call already handled the frame), or a
        // layer's copy that still names the shim while the hook is off (30
        // fps): forward untouched
        if (!orig || t_presentDepth >= kPresentDepthMax) {
            static volatile LONG warned = 0;
            if (!InterlockedExchange(&warned, 1)) {
                logf("warn: present on %s vtable %p (depth %d) failed",
                     orig ? "a looping" : "an unknown", (void*)*(void***)sc, t_presentDepth);
            }
            return DXGI_ERROR_INVALID_CALL;
        }
        t_presentDepth++;
        HRESULT hr = orig(sc, sync, flags);
        t_presentDepth--;
        return hr;
    }
    if ((LONG)sync != g_lastGameSync) {
        g_lastGameSync = (LONG)sync;
        logf("present: game requested sync interval %u (using %u)", sync, g_cfg.syncInterval);
    }
    static bool infoLogged = false;
    if (!infoLogged) {
        infoLogged = true;
        logSwapChainInfo(sc);
    }
    if (!orig) {
        // an object whose vtable we never patched reached the shim: only
        // possible if the vtable was copied elsewhere; there is no safe
        // original to call, so fail the present instead of jumping blindly
        static bool warned = false;
        if (!warned) {
            warned = true;
            logf("warn: present on unknown vtable %p", (void*)*(void***)sc);
        }
        return DXGI_ERROR_INVALID_CALL;
    }
    // a fast-loading frame between slots: the game's work is done, nothing is
    // shown
    if (fastLoadSkip()) {
        g_lastWake = qpc();
        return S_OK;
    }
    // the game's part of the frame (the `frame work` line): from the later of
    // the last Present's return and the last wake (taken now, before this
    // frame's own wait) to here
    const LONGLONG gameDone = qpc();
    const LONGLONG from = g_prevPresentReturn > g_lastWake ? g_prevPresentReturn : g_lastWake;
    // a screenshot the scene control asked for: the frame is complete here
    if (g_shotPending) {
        shotOnPresent(sc);
    }
    // the frame grid: while the engine's limiter is loose the patch alone
    // paces, and waits here so the frame goes out at its slot whatever the
    // game's part took; otherwise after Present, as up to 1.0.4
    const bool before = g_paceBefore != 0;
    if (before) {
        paceFrame();
    }
    // present with the configured interval (0 = no vblank wait): the stock
    // synchronous present is what paces the game at 30 steps/s
    const LONGLONG call = qpc();
    t_presentDepth++;
    HRESULT hr = orig(sc, g_cfg.syncInterval, flags);
    t_presentDepth--;
    const LONGLONG ret = qpc();
    InterlockedIncrement(&g_presentCount);
    if (g_prevPresentCall && from && gameDone >= from && call > g_prevPresentCall) {
        workAdd(gameDone - from, ret - call, call - g_prevPresentCall);
    }
    g_prevPresentCall = call;
    g_prevPresentReturn = ret;
    // the UI oscillators read a halved copy of the engine's frame counter
    updateSlowFrame();
    if (!before) {
        paceFrame();
    }
    return hr;
}

static void** presentSlot() {
    if (!g_eng.swapChainSlot) {
        return nullptr;
    }
    IDXGISwapChain* sc = *g_eng.swapChainSlot;
    if (!sc) {
        return nullptr;
    }
    void** vt = *(void***)sc;
    return vt ? &vt[8] : nullptr;
}

// Patch the Present slot of the DXGI swap chain vtable. All swap chains of
// the same class share the vtable, so resolution changes / swap chain
// recreates keep the patch active.
static void installPresentHook() {
    void** slot = presentSlot();
    if (!slot) {
        return;  // swap chain not created yet; caller retries
    }
    const void* obj = *g_eng.swapChainSlot;
    PresentFn cur = (PresentFn)*slot;
    if (!cur) {
        return;
    }
    if (cur == &presentShim) {
        InterlockedExchange(&g_presentPatched, 1);
        return;
    }
    // a vtable we patched before and later restored (30 fps mode): re-arm it
    for (int i = 0; i < g_hookCount; i++) {
        if (g_hooks[i].slot == slot) {
            paceReset();  // the first frame back starts a new grid
            InterlockedExchangePointer(slot, (void*)&presentShim);
            InterlockedExchange(&g_presentPatched, 1);
            return;
        }
    }
    // a vtable not hooked before: only once the slot has settled on it
    if (!swapChainSettled(g_settle, obj, GetTickCount64())) {
        return;
    }
    if (g_hookCount >= (int)(sizeof(g_hooks) / sizeof(g_hooks[0]))) {
        logf("warn: too many distinct swap chain vtables; not hooking %p", (void*)slot);
        return;
    }
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
        logf("warn: present vtable VirtualProtect failed err=%lu",
             (unsigned long)GetLastError());
        return;
    }
    g_hooks[g_hookCount].slot = slot;
    g_hooks[g_hookCount].orig = cur;
    g_hookCount++;  // publish the entry before the slot starts routing here
    paceReset();
    InterlockedExchangePointer(slot, (void*)&presentShim);
    InterlockedExchange(&g_presentPatched, 1);
    char a[96], b[96];
    logf("present hooked: vtable %s orig %s", moduleNameOf(slot, a, sizeof(a)),
         moduleNameOf((void*)cur, b, sizeof(b)));
}

// Restore every vtable we patched (30 fps mode).
static void removePresentHook() {
    for (int i = 0; i < g_hookCount; i++) {
        void** slot = g_hooks[i].slot;
        if (*slot == (void*)&presentShim) {
            DWORD old;
            if (VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
                InterlockedExchangePointer(slot, (void*)g_hooks[i].orig);
            }
        }
    }
    InterlockedExchange(&g_presentPatched, 0);
}

// Keep the hook alive across swap chain recreation.
static void checkPresentHookAlive() {
    if (!g_presentPatched) {
        return;
    }
    void** slot = presentSlot();
    if (slot && *slot != (void*)&presentShim) {
        InterlockedExchange(&g_presentPatched, 0);
        logf("swap chain vtable changed; re-hooking");
        installPresentHook();
    }
}

// Offline, for tools/verify_present_chain.py. A fake swap chain class (18
// methods, never called but Present) and an object of it, the class's
// Present hooked the way installPresentHook does it, then ReLimiter's copy
// (every slot as it stands, its thunk in Present calling the copy-time
// Present, which is the shim) put on the object. One line each:
//   nested HR CALLS      the copy's Present inside an outer present (depth 1)
//   unpatched HR CALLS   the same with the hook off (30 fps), no outer call
//   partial FOUND        a copy with four more slots another hook owns
//   overhooked FOUND     a copy with six more slots changed (another class)
//   foreign FOUND        a vtable that shares no slot with the class
//   settle MS OBJ READY  the settle rule over a timeline (two objects)
// HR is the HRESULT in hex, CALLS how often the class's own Present ran,
// FOUND 1 when the copy resolved to the class's Present. breakMode as
// g_presentChainBreak (1: the exact lookup only, 2: no settling).
static volatile LONG g_chainNativeCalls = 0;
static PresentFn g_chainCopyTime = nullptr;  // the class's slot 8 when the copy was made

static HRESULT STDMETHODCALLTYPE chainNativePresent(IDXGISwapChain*, UINT, UINT) {
    InterlockedIncrement(&g_chainNativeCalls);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE chainLayerThunk(IDXGISwapChain* sc, UINT sync, UINT flags) {
    return g_chainCopyTime ? g_chainCopyTime(sc, sync, flags) : E_FAIL;
}

extern "C" __declspec(dllexport) int OkamiPresentChainSelfTest(const char* outPath, int breakMode) {
    FILE* f = fopen(outPath, "w");
    if (!f) {
        return 1;
    }
    const int savedHooks = g_hookCount;
    const LONG savedAliases = g_aliasCount, savedPatched = g_presentPatched;
    if (savedHooks >= (int)(sizeof(g_hooks) / sizeof(g_hooks[0]))) {
        fclose(f);
        return 2;
    }
    InterlockedExchange(&g_presentChainBreak, breakMode);
    static void* classVt[41];
    static void* copyVt[41];
    static void* partialVt[41];
    static void* overVt[41];
    static void* foreignVt[41];
    for (int s = 0; s < 41; s++) {  // distinct, never called
        classVt[s] = (void*)(uintptr_t)(0x10000 + 0x10 * s);
        foreignVt[s] = (void*)(uintptr_t)(0x90000 + 0x10 * s);
    }
    classVt[8] = (void*)&chainNativePresent;
    struct FakeSwapChain {
        void** vptr;
    } obj = {classVt};
    IDXGISwapChain* sc = (IDXGISwapChain*)&obj;
    // installPresentHook's entry, then its patch of the class's slot
    g_hooks[g_hookCount].slot = &classVt[8];
    g_hooks[g_hookCount].orig = &chainNativePresent;
    g_hookCount++;
    classVt[8] = (void*)&presentShim;
    // the layer's copy, made after the patch
    memcpy(copyVt, classVt, sizeof(copyVt));
    g_chainCopyTime = (PresentFn)classVt[8];
    copyVt[8] = (void*)&chainLayerThunk;
    copyVt[22] = (void*)&chainLayerThunk;
    obj.vptr = copyVt;
    const PresentFn thunk = (PresentFn)copyVt[8];
    InterlockedExchange(&g_presentPatched, 1);
    InterlockedExchange(&g_chainNativeCalls, 0);
    t_presentDepth = 1;
    HRESULT hr = thunk(sc, 0, 0);
    t_presentDepth = 0;
    fprintf(f, "nested %08lX %ld\n", (unsigned long)hr, (long)g_chainNativeCalls);
    InterlockedExchange(&g_presentPatched, 0);
    InterlockedExchange(&g_chainNativeCalls, 0);
    hr = thunk(sc, 0, 0);
    fprintf(f, "unpatched %08lX %ld\n", (unsigned long)hr, (long)g_chainNativeCalls);
    // copies whose other slots changed too: four (the class still), six (not)
    memcpy(partialVt, copyVt, sizeof(partialVt));
    memcpy(overVt, copyVt, sizeof(overVt));
    const int changed[6] = {9, 10, 13, 14, 2, 12};
    for (int i = 0; i < 6; i++) {
        if (i < 4) {
            partialVt[changed[i]] = (void*)(uintptr_t)(0x50000 + 0x10 * i);
        }
        overVt[changed[i]] = (void*)(uintptr_t)(0x60000 + 0x10 * i);
    }
    struct FakeSwapChain other = {partialVt};
    IDXGISwapChain* osc = (IDXGISwapChain*)&other;
    fprintf(f, "partial %d\n", origPresentFor(osc) == &chainNativePresent ? 1 : 0);
    other.vptr = overVt;
    fprintf(f, "overhooked %d\n", origPresentFor(osc) == &chainNativePresent ? 1 : 0);
    other.vptr = foreignVt;
    fprintf(f, "foreign %d\n", origPresentFor(osc) == &chainNativePresent ? 1 : 0);
    // the settle rule: the native object at 0 ms, ReShade's proxy from 170 ms
    SwapChainSettle st = {nullptr, 0};
    const struct {
        ULONGLONG ms;
        const void* obj;
    } steps[] = {{0, classVt},   {100, classVt}, {160, classVt}, {170, copyVt},
                 {500, copyVt},  {669, copyVt},  {670, copyVt},  {700, copyVt},
                 {2000, copyVt}};
    for (const auto& s : steps) {
        const bool ready = swapChainSettled(st, s.obj, s.ms);
        fprintf(f, "settle %llu %s %d\n", (unsigned long long)s.ms,
                s.obj == (const void*)classVt ? "native" : "proxy", ready ? 1 : 0);
    }
    // put everything back
    InterlockedExchange(&g_aliasCount, savedAliases);
    g_hookCount = savedHooks;
    g_chainCopyTime = nullptr;
    InterlockedExchange(&g_presentPatched, savedPatched);
    InterlockedExchange(&g_presentChainBreak, 0);
    return fclose(f) == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Crash diagnostics: log the first few hard exceptions (module+offset) so
// user reports can tell a patch fault from a game/overlay fault.
// ---------------------------------------------------------------------------

static volatile LONG g_exceptionsLogged = 0;

static LONG CALLBACK exceptionLogger(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
        code == EXCEPTION_STACK_OVERFLOW || code == EXCEPTION_PRIV_INSTRUCTION ||
        code == EXCEPTION_IN_PAGE_ERROR) {
        if (InterlockedIncrement(&g_exceptionsLogged) <= 3) {
            char a[96];
            const void* addr = ep->ExceptionRecord->ExceptionAddress;
            logf("EXCEPTION 0x%08lX at %s (thread %lu)%s", (unsigned long)code,
                 moduleNameOf(addr, a, sizeof(a)), (unsigned long)GetCurrentThreadId(),
                 code == EXCEPTION_ACCESS_VIOLATION
                     ? (ep->ExceptionRecord->ExceptionInformation[0] ? " [write]" : " [read]")
                     : "");
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---------------------------------------------------------------------------
// Engine-side fixes
// ---------------------------------------------------------------------------

// The engine pairs its frame-window compensation with the framerate mode
// byte: <=1 keeps the 60 Hz semantics of every compensated timer at 60
// ticks/s (key timers decay 1/tick, keyframe durations double, movement
// speeds switch). The game's own system-state machine rewrites it to 2 (30 Hz
// semantics) throughout gameplay, which at our 60 Hz tick rate would make
// every frame-counted window run twice as fast in real time. Rewriting the
// `mov byte ptr [mode], 2` immediates makes the game's own writers emit 1.
static void setWriterImm(uint8_t imm) {
    for (int i = 0; i < g_eng.writerCount; i++) {
        uint8_t* p = g_eng.writerSites[i] + 6;  // C6 05 disp32 imm8 -> imm8
        DWORD old;
        if (!VirtualProtect(p, 1, PAGE_EXECUTE_READWRITE, &old)) {
            logf("warn: mode writer VirtualProtect failed at %p", (void*)p);
            continue;
        }
        *p = imm;
    }
}

static void setConfigRefleshRate(float rate) {
    if (!g_eng.getSysCfg || !g_eng.setRefleshRate) {
        return;
    }
    void* sysCfg = g_eng.getSysCfg();
    if (sysCfg) {
        float before = g_eng.getRefleshRate ? g_eng.getRefleshRate(sysCfg) : -1.0f;
        g_eng.setRefleshRate(sysCfg, rate);
        logf("config refresh rate %.0f -> %.0f", (double)before, (double)rate);
    }
}

// ---------------------------------------------------------------------------
// Per-frame tracing (OKAMI_TRACE builds only; gcc/clang, build 6990973 RVAs)
// ---------------------------------------------------------------------------

#ifdef OKAMI_TRACE
#if !defined(__GNUC__) && !defined(__clang__)
#error "OKAMI_TRACE needs gcc or clang (GNU inline asm + naked functions)"
#endif
static constexpr uintptr_t kTickRva = 0x4B63B0;       // flower_tick
static constexpr uintptr_t kKeyTableRva = 0x0B6AD00;  // cKs key object
static constexpr uintptr_t kFrameCounterRva2 = 0x0B6AC20;
static constexpr uintptr_t kFpsByteRva2 = 0x0B6AC44;
static constexpr uintptr_t kModeByteRva2 = 0x0B6AC45;
static constexpr uintptr_t kTimeScaleRva2 = 0x0B6AC38;
static constexpr size_t kKeyDump = 0x1D0;

extern "C" {
__attribute__((used)) uint8_t* g_tickTramp = nullptr;
__attribute__((used)) uint8_t* g_moveTramp = nullptr;
__attribute__((used)) uint8_t* g_chan3Tramp = nullptr;
__attribute__((used)) uint8_t* g_chan4Tramp = nullptr;
__attribute__((used)) uint8_t* g_bstTramp = nullptr;
__attribute__((used)) uint8_t* g_motTramp = nullptr;
__attribute__((used)) uint8_t* g_gcbTramp = nullptr;
}
static uint8_t g_tickSaved[15];  // push7(2+1+1+1+2+2+2)+sub(4)=15, next at 0x4b63bf
static volatile LONG g_tickHookOk = 0;
static uint32_t g_lastKeySum = 0;
static uint32_t g_dumpCounter = 0;

static volatile uint32_t g_keyActiveUntilTick = 0;
static volatile uint32_t g_lastTickFC = 0;

// called on the main thread inside flower_tick
extern "C" void traceOnTick() {
#ifdef OKAMI_TRACE_BARE
    static volatile LONG n = 0;
    InterlockedIncrement(&n);
    return;
#else
    uint32_t fc =
        *(volatile uint32_t*)(g_main + kFrameCounterRva2);
    const uint8_t* keys = (const uint8_t*)(g_main + kKeyTableRva);

    // dump when any key activity is present, otherwise every 30 ticks
    uint32_t sum = 0;
    for (size_t i = 0; i < 0x40; i++) {
        sum += keys[i];
    }
    g_lastTickFC = fc;
    if (sum != 0) {
        g_keyActiveUntilTick = fc + 60;  // keep channel logging during presses
    }
    g_dumpCounter++;
    bool active = (g_lastKeySum == 0 && sum != 0) || sum != 0;
    if (!active && (g_dumpCounter % 30) != 0) {
        g_lastKeySum = sum;
        return;
    }
    g_lastKeySum = sum;
    g_dumpCounter = 0;
    (void)keys;
    // the game-system object IS at main+0x5CF230 (the callback's argument)
    uint8_t* sys = g_main + 0x5CF230;
    {
        float px = *(float*)(sys + 0xa8), py = *(float*)(sys + 0xac),
              pz = *(float*)(sys + 0xb0);
        uint32_t st = *(uint32_t*)(sys + 0xe30);
        float t0 = *(float*)(sys + 0x5490);
        logf("G2 t=%u st=%08x pos=(%8.1f %8.1f %8.1f) tm=%.2f", fc, st,
             (double)px, (double)py, (double)pz, (double)t0);
    }
#endif  // OKAMI_TRACE_BARE
}

// movement update hook: capture velocities/flags/anim frame counters
static constexpr uintptr_t kMoveUpdateRva = 0x19E040;
static uint8_t g_moveSaved[15];  // push rdi(2)+sub(7)+mov rax,[rcx](3)+mov rdi,rcx(3)
static uint32_t g_moveLastSig = 0;

extern "C" void traceMove(void* obj) {
    uint8_t* p = (uint8_t*)obj;
    float vx = *(float*)(p + 0x160), vy = *(float*)(p + 0x164),
          vz = *(float*)(p + 0x168);
    uint8_t f1 = p[0x18d], f2 = p[0x18e];
    uint16_t a1 = *(uint16_t*)(p + 0x1b0), a2 = *(uint16_t*)(p + 0x214),
             a3 = *(uint16_t*)(p + 0x278);
    float s1 = *(float*)(p + 0x2d4), s2 = *(float*)(p + 0x2d8);
    uint32_t sig = (uint32_t)((uint64_t)obj >> 4) ^ (uint32_t)(vx * 10) ^
                   (uint32_t)(vy * 10) ^ ((uint32_t)a3 << 16) ^ ((uint32_t)a1 << 8);
    // log on change, or every 90 ticks as baseline
    static uint32_t ctr = 0;
    ctr++;
    if (sig == g_moveLastSig && (ctr % 90) != 0) {
        return;
    }
    g_moveLastSig = sig;
    logf("M %p v=(%6.1f %6.1f %6.1f) f=%02x%02x a=[%u %u %u] s=(%.2f %.2f)",
         obj, (double)vx, (double)vy, (double)vz, f1, f2, a1, a2, a3,
         (double)s1, (double)s2);
}

static __attribute__((naked)) void moveHookNaked() {
    __asm__ volatile(
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x28, %rsp\n\t"
        "movq 0x60(%rsp), %rcx\n\t"  // original rcx (this) from the saved stack
        "call traceMove\n\t"
        "addq $0x28, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "jmp *g_moveTramp(%rip)\n\t");
}

static void installMoveTrace() {
    uint8_t* target = g_main + kMoveUpdateRva;
    memcpy(g_moveSaved, target, sizeof(g_moveSaved));
    g_moveTramp = (uint8_t*)VirtualAlloc(nullptr, sizeof(g_moveSaved) + 16,
                                         MEM_COMMIT | MEM_RESERVE,
                                         PAGE_EXECUTE_READWRITE);
    if (!g_moveTramp) {
        logf("trace: move trampoline alloc failed");
        return;
    }
    memcpy(g_moveTramp, target, sizeof(g_moveSaved));
    uint8_t* back = g_moveTramp + sizeof(g_moveSaved);
    back[0] = 0x48;
    back[1] = 0xB8;
    uint64_t retAddr = (uint64_t)(target + sizeof(g_moveSaved));
    memcpy(back + 2, &retAddr, 8);
    back[10] = 0xFF;
    back[11] = 0xE0;

    uint8_t patch[15];
    patch[0] = 0xFF;
    patch[1] = 0x25;
    memset(patch + 2, 0, 4);
    uint64_t hookAddr = (uint64_t)&moveHookNaked;
    memcpy(patch + 6, &hookAddr, 8);
    patch[14] = 0x90;
    DWORD old;
    if (!VirtualProtect(target, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) {
        logf("trace: move VirtualProtect failed");
        return;
    }
    memcpy(target, patch, sizeof(patch));
    logf("trace: move update hooked at %p", (void*)target);
}


// 3D anim channel advance hooks (0x1b26e0, 0x1b2840): rdx = channel object
static uint8_t g_chan3Saved[15];
static uint8_t g_chan4Saved[15];

extern "C" void traceChan3D(uint8_t* chan) {
    static uint32_t ctr = 0;
    ctr++;
    uint32_t act = g_keyActiveUntilTick;
    uint32_t ft = g_lastTickFC;
    if ((ft >= act) && (ctr % 6000) != 0) {
        return;
    }
    float px = *(float*)(chan + 0x20), py = *(float*)(chan + 0x24);
    uint16_t f1 = *(uint16_t*)(chan + 0x88), f2 = *(uint16_t*)(chan + 0x8c);
    uint32_t flags = *(uint32_t*)(chan + 0xa8);
    uint8_t* mot = *(uint8_t**)(chan + 0x18);
    uint16_t ai = mot ? *(uint16_t*)(mot + 0x278) : 0;
    logf("D3 %p f=[%u %u] o=(%7.1f %7.1f) fl=%08x ai=%u", (void*)chan, f1, f2,
         (double)px, (double)py, flags, ai);
}

static void makeChan3D(uint8_t* target, uint8_t* saved, uint8_t** tramp,
                       void* hook) {
    memcpy(saved, target, 15);
    *tramp = (uint8_t*)VirtualAlloc(nullptr, 15 + 16, MEM_COMMIT | MEM_RESERVE,
                                    PAGE_EXECUTE_READWRITE);
    if (!*tramp) {
        return;
    }
    memcpy(*tramp, target, 15);
    uint8_t* back = *tramp + 15;
    back[0] = 0xFF;
    back[1] = 0x25;  // jmp qword ptr [rip+0] (rax-free: prologues may use rax)
    memset(back + 2, 0, 4);
    uint64_t retAddr = (uint64_t)(target + 15);
    memcpy(back + 6, &retAddr, 8);

    uint8_t patch[15];
    patch[0] = 0xFF;
    patch[1] = 0x25;
    memset(patch + 2, 0, 4);
    uint64_t hookAddr = (uint64_t)hook;
    memcpy(patch + 6, &hookAddr, 8);
    patch[14] = 0x90;
    DWORD old;
    if (VirtualProtect(target, 15, PAGE_EXECUTE_READWRITE, &old)) {
        memcpy(target, patch, 15);
    }
}

static __attribute__((naked)) void chan3HookNaked() {
    __asm__ volatile(
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x28, %rsp\n\t"
        "movq 0x48(%rsp), %rcx\n\t"  // original rdx = channel object
        "call traceChan3D\n\t"
        "addq $0x28, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "jmp *g_chan3Tramp(%rip)\n\t");
}

static __attribute__((naked)) void chan4HookNaked() {
    __asm__ volatile(
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x28, %rsp\n\t"
        "movq 0x48(%rsp), %rcx\n\t"  // original rdx = channel object
        "call traceChan3D\n\t"
        "addq $0x28, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "jmp *g_chan4Tramp(%rip)\n\t");
}

static void installChan3DTrace() {
    makeChan3D(g_main + 0x1B26E0, g_chan3Saved, &g_chan3Tramp,
               (void*)chan3HookNaked);
    makeChan3D(g_main + 0x1B2840, g_chan4Saved, &g_chan4Tramp,
               (void*)chan4HookNaked);
    logf("trace: 3D chan hooks installed");
}

// body state dispatcher hook (0x1c2880): logs state transitions and dumps
// each state's motion table
static constexpr uintptr_t kBStateRva = 0x1C2880;
static uint8_t g_bstSaved[15];  // 2+4+6+3 = 15
static uint32_t g_bstLastState = 0xFFFFFFFF;
static uint64_t g_bstDumped[8] = {0};

// is this pointer inside committed memory? (crash-safe table reads)
static bool ptrIsCommit(uint8_t* p) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    return mbi.State == MEM_COMMIT &&
           mbi.Protect != PAGE_NOACCESS &&
           mbi.Protect != 0;
}

extern "C" void traceBState(uint8_t* obj) {
    uint32_t sid = *(uint32_t*)(obj + 0x1f8);
    uint32_t s94 = *(uint32_t*)(obj + 0x94);
    uint32_t s6c = *(uint32_t*)(obj + 0x6c);
    uint8_t s18 = obj[0x18];
    uint64_t mot = *(uint64_t*)(obj + 0x98);
    uint32_t fc = g_lastTickFC;
    uint32_t act = g_keyActiveUntilTick;
    // log + dump only while a button is being pressed (in game). The loading
    // sequence also runs this state machine; logging there stalls the load.
    if (fc < act) {
        if (sid != g_bstLastState) {
            g_bstLastState = sid;
            logf("B t=%u sid=%u s94=%x s6c=%u s18=%u mot=%p", fc, sid, s94,
                 s6c, s18, (void*)mot);
        }
        uint8_t* p = (uint8_t*)mot;
        if (p && ptrIsCommit(p) && (sid == 0x13 || sid == 0x14 || sid == 0x12 ||
                                    sid == 0x15)) {
            for (int b = 0; b < 8; b++) {
                if (g_bstDumped[b] == 0) {
                    g_bstDumped[b] = 0x100000000ULL | sid;
                    logf("BDUMP sid=%u mot=%p", sid, (void*)mot);
                    char line[80];
                    for (uint32_t row = 0; row < 0x800; row += 16) {
                        size_t n = 0;
                        n += (size_t)snprintf(line + n, sizeof(line) - n,
                                              "  %04x: ", row);
                        for (int i = 0; i < 16; i++) {
                            n += (size_t)snprintf(line + n, sizeof(line) - n,
                                                  "%02x ", p[row + i]);
                        }
                        logf("%s", line);
                    }
                    break;
                }
            }
        }
    }
}

static __attribute__((naked)) void bstHookNaked() {
    __asm__ volatile(
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x28, %rsp\n\t"
        "movq 0x50(%rsp), %rcx\n\t"  // original rcx (body obj)
        "call traceBState\n\t"
        "addq $0x28, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "jmp *g_bstTramp(%rip)\n\t");
}

static void installBStateTrace() {
    uint8_t* target = g_main + kBStateRva;
    memcpy(g_bstSaved, target, 15);
    g_bstTramp = (uint8_t*)VirtualAlloc(nullptr, 15 + 16, MEM_COMMIT | MEM_RESERVE,
                                        PAGE_EXECUTE_READWRITE);
    if (!g_bstTramp) {
        logf("trace: bst trampoline alloc failed");
        return;
    }
    memcpy(g_bstTramp, target, 15);
    uint8_t* back = g_bstTramp + 15;
    back[0] = 0xFF;
    back[1] = 0x25;  // jmp qword ptr [rip+0] (rax-free: prologues may use rax)
    memset(back + 2, 0, 4);
    uint64_t retAddr = (uint64_t)(target + 15);
    memcpy(back + 6, &retAddr, 8);

    uint8_t patch[15];
    patch[0] = 0xFF;
    patch[1] = 0x25;
    memset(patch + 2, 0, 4);
    uint64_t hookAddr = (uint64_t)&bstHookNaked;
    memcpy(patch + 6, &hookAddr, 8);
    patch[14] = 0x90;
    DWORD old;
    if (!VirtualProtect(target, 15, PAGE_EXECUTE_READWRITE, &old)) {
        logf("trace: bst VirtualProtect failed");
        return;
    }
    memcpy(target, patch, 15);
    logf("trace: body state hooked at %p", (void*)target);
}

// motion channel-data setup hook (0x1c79f0): dumps the parsed motion tables
static constexpr uintptr_t kMotionRva = 0x1C79F0;
static uint8_t g_motSaved[19];  // 5+1+1+2+4+6 = 19
static uint64_t g_dumpedMots = 0;

extern "C" void traceMotion(uint8_t* obj, uint32_t edx, uint32_t r8) {
    uint64_t* mot = (uint64_t*)(obj + 0x98);
    uint64_t mp = *mot;
    if (!mp || (mp < 0x10000) || (mp > 0x7fffffffffffULL)) {
        return;
    }
    static uint32_t cnt = 0;
    cnt++;
    if (cnt <= 200 || (cnt % 2000) == 0) {
        logf("K %p edx=%u r8=%u mot=%p", (void*)obj, edx, r8, (void*)mp);
    }
    uint32_t act = g_keyActiveUntilTick;
    uint32_t fc = g_lastTickFC;
    // dump motion tables only while a button is being pressed (in game) and
    // the pointer is valid; up to 8 distinct tables
    if (fc < act && mp && ptrIsCommit((uint8_t*)mp)) {
        static uint64_t dumped[8] = {0};
        for (int b = 0; b < 8; b++) {
            if (dumped[b] == mp) {
                return;
            }
            if (dumped[b] == 0) {
                dumped[b] = mp;
                logf("MOTDUMP %p", (void*)mp);
                uint8_t* p = (uint8_t*)mp;
                char line[80];
                for (uint32_t row = 0; row < 0x2000; row += 16) {
                    size_t n = 0;
                    n += (size_t)snprintf(line + n, sizeof(line) - n,
                                          "  %04x: ", row);
                    for (int i = 0; i < 16; i++) {
                        n += (size_t)snprintf(line + n, sizeof(line) - n,
                                              "%02x ", p[row + i]);
                    }
                    logf("%s", line);
                }
                return;
            }
        }
    }
}

static __attribute__((naked)) void motHookNaked() {
    __asm__ volatile(
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x28, %rsp\n\t"
        "movq 0x50(%rsp), %rcx\n\t"  // original rcx (obj)
        "movl 0x48(%rsp), %edx\n\t"  // original edx
        "movl 0x40(%rsp), %r8d\n\t"  // original r8d
        "call traceMotion\n\t"
        "addq $0x28, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "jmp *g_motTramp(%rip)\n\t");
}

static void installMotionTrace() {
    uint8_t* target = g_main + kMotionRva;
    memcpy(g_motSaved, target, 19);
    g_motTramp = (uint8_t*)VirtualAlloc(nullptr, 19 + 16, MEM_COMMIT | MEM_RESERVE,
                                        PAGE_EXECUTE_READWRITE);
    if (!g_motTramp) {
        logf("trace: mot trampoline alloc failed");
        return;
    }
    memcpy(g_motTramp, target, 19);
    uint8_t* back = g_motTramp + 19;
    back[0] = 0xFF;
    back[1] = 0x25;  // jmp qword ptr [rip+0] (rax-free: prologues may use rax)
    memset(back + 2, 0, 4);
    uint64_t retAddr = (uint64_t)(target + 19);
    memcpy(back + 6, &retAddr, 8);

    uint8_t patch[19];
    patch[0] = 0xFF;
    patch[1] = 0x25;
    memset(patch + 2, 0, 4);
    uint64_t hookAddr = (uint64_t)&motHookNaked;
    memcpy(patch + 6, &hookAddr, 8);
    memset(patch + 14, 0x90, 5);
    DWORD old;
    if (!VirtualProtect(target, 19, PAGE_EXECUTE_READWRITE, &old)) {
        logf("trace: mot VirtualProtect failed");
        return;
    }
    memcpy(target, patch, 19);
    logf("trace: motion hook at %p", (void*)target);
}

// game-logic callback hook (main.dll 0x5CE810, the flower update-message fn)
static constexpr uintptr_t kGameCbRva = 0x5CE810;
static uint8_t g_gcbSaved[19];  // 3+1+1+1+1+5+7 = 19, next at 0x5ce823
static uint32_t g_gcbLastSig = 0;

extern "C" void traceGameSys(uint8_t* sys) {
    // sys = the main-system object: +0xa8 pos, +0xe34/0xe35 state,
    // +0x5490/+0x54a0 soft timers
    float px = *(float*)(sys + 0xa8), py = *(float*)(sys + 0xac),
          pz = *(float*)(sys + 0xb0);
    uint32_t st = *(uint32_t*)(sys + 0xe34);
    float t0 = *(float*)(sys + 0x5490), t1 = *(float*)(sys + 0x5494);
    uint32_t fc = g_lastTickFC;
    static uint32_t ctr = 0;
    ctr++;
    uint32_t act = g_keyActiveUntilTick;
    if ((fc < act) && (ctr % 600) != 0) {
        return;  // only baseline when idle
    }
    logf("G t=%u st=%08x pos=(%8.1f %8.1f %8.1f) tm=(%.2f %.2f)", fc, st,
         (double)px, (double)py, (double)pz, (double)t0, (double)t1);
}

static __attribute__((naked)) void gcbHookNaked() {
    __asm__ volatile(
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x28, %rsp\n\t"
        "movq 0x50(%rsp), %rcx\n\t"  // original rcx = main system object
        "call traceGameSys\n\t"
        "addq $0x28, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "jmp *g_gcbTramp(%rip)\n\t");
}

static void installGameCbTrace() {
    uint8_t* target = g_main + kGameCbRva;
    memcpy(g_gcbSaved, target, sizeof(g_gcbSaved));
    g_gcbTramp = (uint8_t*)VirtualAlloc(nullptr, sizeof(g_gcbSaved) + 16,
                                        MEM_COMMIT | MEM_RESERVE,
                                        PAGE_EXECUTE_READWRITE);
    if (!g_gcbTramp) {
        logf("trace: gcb trampoline alloc failed");
        return;
    }
    memcpy(g_gcbTramp, target, sizeof(g_gcbSaved));
    uint8_t* back = g_gcbTramp + sizeof(g_gcbSaved);
    back[0] = 0x48;
    back[1] = 0xB8;
    uint64_t retAddr = (uint64_t)(target + sizeof(g_gcbSaved));
    memcpy(back + 2, &retAddr, 8);
    back[10] = 0xFF;
    back[11] = 0xE0;

    uint8_t patch[19];
    patch[0] = 0xFF;
    patch[1] = 0x25;
    memset(patch + 2, 0, 4);
    uint64_t hookAddr = (uint64_t)&gcbHookNaked;
    memcpy(patch + 6, &hookAddr, 8);
    memset(patch + 14, 0x90, 5);
    DWORD old;
    if (!VirtualProtect(target, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) {
        logf("trace: gcb VirtualProtect failed");
        return;
    }
    memcpy(target, patch, sizeof(patch));
    logf("trace: game callback hooked at %p", (void*)target);
}

static __attribute__((naked)) void tickHookNaked() {
    __asm__ volatile(
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x28, %rsp\n\t"
        "call traceOnTick\n\t"
        "addq $0x28, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "jmp *g_tickTramp(%rip)\n\t");
}

static void installTickTrace() {
    uint8_t* target = g_main + kTickRva;
    memcpy(g_tickSaved, target, sizeof(g_tickSaved));
    g_tickTramp = (uint8_t*)VirtualAlloc(nullptr, sizeof(g_tickSaved) + 16,
                                         MEM_COMMIT | MEM_RESERVE,
                                         PAGE_EXECUTE_READWRITE);
    if (!g_tickTramp) {
        logf("trace: trampoline alloc failed");
        return;
    }
    memcpy(g_tickTramp, target, sizeof(g_tickSaved));
    uint8_t* back = g_tickTramp + sizeof(g_tickSaved);
    back[0] = 0x48;
    back[1] = 0xB8;  // mov rax, imm64
    uint64_t retAddr = (uint64_t)(target + sizeof(g_tickSaved));
    memcpy(back + 2, &retAddr, 8);
    back[10] = 0xFF;
    back[11] = 0xE0;  // jmp rax

    uint8_t patch[14];
    patch[0] = 0xFF;
    patch[1] = 0x25;  // jmp qword ptr [rip+0]
    memset(patch + 2, 0, 4);
    uint64_t hookAddr = (uint64_t)&tickHookNaked;
    memcpy(patch + 6, &hookAddr, 8);
    DWORD old;
    if (!VirtualProtect(target, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) {
        logf("trace: VirtualProtect failed");
        return;
    }
    memcpy(target, patch, sizeof(patch));
    InterlockedExchange(&g_tickHookOk, 1);
    logf("trace: flower_tick hooked at %p", (void*)target);
}
#endif  // OKAMI_TRACE

// ---------------------------------------------------------------------------
// Game-speed diagnostics (OKAMI_DIAG builds only; gcc/clang, build 6990973)
//
// Hooks the character body update and the animation channel advance and
// logs, per tick, what moves and by how much. Used to find which game
// systems ignore the engine's 60 fps configuration.
// ---------------------------------------------------------------------------

#ifdef OKAMI_DIAG
#if !defined(__GNUC__) && !defined(__clang__)
#error "OKAMI_DIAG needs gcc or clang (GNU inline asm + naked functions)"
#endif
static constexpr uintptr_t kDiagBodyRva = 0x19E040;     // Body::update, this = rcx
static constexpr uintptr_t kDiagChanRva = 0x1B26E0;     // anim channel advance, chan = rdx
static constexpr uintptr_t kDiagChanDurRva = 0x1B8C50;  // int16 frameCount(motion)

extern "C" {
__attribute__((used)) uint8_t* g_diagBodyTramp = nullptr;
__attribute__((used)) uint8_t* g_diagChanTramp = nullptr;
}

struct DiagSlot {
    void* obj;
    uint32_t lastLog;
    uint32_t lastDump;
    uint32_t calls;
};
static DiagSlot g_diagBodies[64];
static DiagSlot g_diagChans[128];

static DiagSlot* diagSlot(DiagSlot* tab, size_t n, void* obj) {
    for (size_t i = 0; i < n; i++) {
        if (tab[i].obj == obj) {
            return &tab[i];
        }
    }
    for (size_t i = 0; i < n; i++) {
        if (!tab[i].obj) {
            tab[i].obj = obj;
            return &tab[i];
        }
    }
    return nullptr;
}

static uint32_t diagTick() {
    return g_eng.frameCounter ? *(volatile uint32_t*)g_eng.frameCounter : 0;
}

static void diagFault(DWORD code) {
    static volatile LONG faults = 0;
    if (InterlockedIncrement(&faults) <= 3) {
        logf("diag: hook fault 0x%08lX (suppressed)", (unsigned long)code);
    }
}

static void diagBodyImpl(uint8_t* obj, void* caller) {
    float vx = *(float*)(obj + 0x160), vy = *(float*)(obj + 0x164),
          vz = *(float*)(obj + 0x168);
    if (fabsf(vx) + fabsf(vy) + fabsf(vz) < 0.001f) {
        return;  // idle characters
    }
    DiagSlot* s = diagSlot(g_diagBodies, 64, obj);
    if (!s) {
        return;
    }
    uint32_t tick = diagTick();
    s->calls++;
    if (s->lastLog == 0 || tick - s->lastLog >= 6) {
        s->lastLog = tick;
        char c[96];
        logf("B t=%u m=%u obj=%p v=(%.3f %.3f %.3f) from %s", tick,
             (unsigned)*(volatile uint8_t*)g_eng.modeByte, (void*)obj, (double)vx,
             (double)vy, (double)vz, moduleNameOf(caller, c, sizeof(c)));
    }
    if (s->lastDump == 0 || tick - s->lastDump >= 60) {
        s->lastDump = tick;
        // raw float view of the object so the position vector can be located
        char line[1400];
        size_t n = (size_t)snprintf(line, sizeof(line), "BD t=%u obj=%p vt=%p |", tick,
                                    (void*)obj, *(void**)obj);
        for (int off = 0x10; off < 0x1a0 && n + 16 < sizeof(line); off += 4) {
            float f = *(float*)(obj + off);
            if (f != f || fabsf(f) > 1e7f || (f != 0.0f && fabsf(f) < 1e-6f)) {
                n += (size_t)snprintf(line + n, sizeof(line) - n, " .");
            } else {
                n += (size_t)snprintf(line + n, sizeof(line) - n, " %.1f", (double)f);
            }
        }
        logf("%s", line);
    }
}

static void diagChanImpl(uint8_t* chan, void* caller) {
    uint8_t* mot = *(uint8_t**)chan;
    // same validity checks the game makes before touching the motion data
    if (!mot || *(int16_t*)(mot + 0x6c) <= 1 || *(int16_t*)(mot + 0x6e) <= 1) {
        return;
    }
    uint32_t flags = *(uint32_t*)(chan + 0xa8);
    if (!(flags & (1u << 24)) || (flags & (1u << 13))) {
        return;
    }
    DiagSlot* s = diagSlot(g_diagChans, 128, chan);
    if (!s) {
        return;
    }
    s->calls++;
    if ((s->calls % 60) != 1) {
        return;
    }
    typedef int16_t(__fastcall * DurFn)(void*);
    int dur = ((DurFn)(g_main + kDiagChanDurRva))(mot);
    char c[96];
    logf("C t=%u m=%u chan=%p f=%u dur=%d calls=%u from %s", diagTick(),
         (unsigned)*(volatile uint8_t*)g_eng.modeByte, (void*)chan,
         (unsigned)*(uint16_t*)(chan + 0x88), dur, s->calls,
         moduleNameOf(caller, c, sizeof(c)));
}

struct DiagArgs {
    uint8_t* p;
    void* caller;
};

extern "C" void diagBody(uint8_t* obj, void* caller) {
    DiagArgs a = {obj, caller};
    DWORD code = guardedCall(
        [](void* v) { diagBodyImpl(((DiagArgs*)v)->p, ((DiagArgs*)v)->caller); }, &a);
    if (code) {
        diagFault(code);
    }
}

extern "C" void diagChan(uint8_t* chan, void* caller) {
    DiagArgs a = {chan, caller};
    DWORD code = guardedCall(
        [](void* v) { diagChanImpl(((DiagArgs*)v)->p, ((DiagArgs*)v)->caller); }, &a);
    if (code) {
        diagFault(code);
    }
}

static __attribute__((naked)) void diagBodyNaked() {
    __asm__ volatile(
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x30, %rsp\n\t"  // 7 pushes + 0x30 keeps rsp 16-aligned at the call
        "movq 0x58(%rsp), %rcx\n\t"  // original rcx (this)
        "movq 0x68(%rsp), %rdx\n\t"  // return address = caller
        "call diagBody\n\t"
        "addq $0x30, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "jmp *g_diagBodyTramp(%rip)\n\t");
}

static __attribute__((naked)) void diagChanNaked() {
    __asm__ volatile(
        "pushq %rax\n\t"
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x30, %rsp\n\t"  // 7 pushes + 0x30 keeps rsp 16-aligned at the call
        "movq 0x50(%rsp), %rcx\n\t"  // original rdx (channel)
        "movq 0x68(%rsp), %rdx\n\t"  // return address = caller
        "call diagChan\n\t"
        "addq $0x30, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "popq %rax\n\t"
        "jmp *g_diagChanTramp(%rip)\n\t");
}

// Detour a function whose first 15 bytes are whole instructions with no
// rip-relative operands: copy them to a trampoline, jump back after them.
static bool installDetour15(uint8_t* target, uint8_t** tramp, void* hook,
                            const char* what) {
    *tramp = (uint8_t*)VirtualAlloc(nullptr, 15 + 16, MEM_COMMIT | MEM_RESERVE,
                                    PAGE_EXECUTE_READWRITE);
    if (!*tramp) {
        logf("diag: %s trampoline alloc failed", what);
        return false;
    }
    memcpy(*tramp, target, 15);
    uint8_t* back = *tramp + 15;
    back[0] = 0xFF;
    back[1] = 0x25;  // jmp qword ptr [rip+0] (rax-free: prologues may use rax)
    memset(back + 2, 0, 4);
    uint64_t retAddr = (uint64_t)(target + 15);
    memcpy(back + 6, &retAddr, 8);
    uint8_t patch[15];
    patch[0] = 0xFF;
    patch[1] = 0x25;  // jmp qword ptr [rip+0]
    memset(patch + 2, 0, 4);
    uint64_t hookAddr = (uint64_t)hook;
    memcpy(patch + 6, &hookAddr, 8);
    patch[14] = 0x90;
    DWORD old;
    if (!VirtualProtect(target, 15, PAGE_EXECUTE_READWRITE, &old)) {
        logf("diag: %s VirtualProtect failed", what);
        return false;
    }
    memcpy(target, patch, 15);
    logf("diag: %s hooked at main+%llX", what, (unsigned long long)(target - g_main));
    return true;
}

static void installDiag() {
    // expected prologues on build 6990973
    static const uint8_t bodyPro[15] = {0x40, 0x57, 0x48, 0x81, 0xEC, 0x90, 0x00, 0x00,
                                        0x00, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0xF9};
    static const uint8_t chanPro[15] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
                                        0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x30};
    if (!memcmp(g_main + kDiagBodyRva, bodyPro, 15)) {
        installDetour15(g_main + kDiagBodyRva, &g_diagBodyTramp, (void*)diagBodyNaked, "body");
    } else {
        logf("diag: body prologue mismatch, not hooked");
    }
    if (!memcmp(g_main + kDiagChanRva, chanPro, 15)) {
        installDetour15(g_main + kDiagChanRva, &g_diagChanTramp, (void*)diagChanNaked, "chan");
    } else {
        logf("diag: chan prologue mismatch, not hooked");
    }
}
#endif  // OKAMI_DIAG

// ---------------------------------------------------------------------------
// Experimental 60 fps game-logic fixes
//
// Measured on build 6990973: the player's own movement (class pl00) is fully
// time-scaled by the engine (81 timeScale sites), so it needs no fix; an
// earlier attempt to halve its displacement made it run at ~0.8x. What runs
// at double speed in 60 fps mode is the UI layer (menus, HUD, the brush
// screen) and effects, which advance per tick.
// ---------------------------------------------------------------------------

static volatile LONG g_fixesActive = 0;  // 1 while 60 fps mode is on and fixes enabled

// ---- task classification + half-rate gate ----
// Every game subsystem is a task object stepped once per tick. The MSVC RTTI
// on its vtable gives the class name (vtable[-1] -> COL, +0xc TypeDescriptor
// RVA, +0x10 name ".?AV<class>@@"). Classes listed in HalfRateTasks are
// stepped only on even ticks while fixes are active in 60 fps mode, which
// returns their per-frame logic to the stock 30 Hz.

struct TaskClass {
    void* key;        // task entry function (hdlr::Handler wraps a function pointer at +0x10)
    char name[64];
    bool halfRate;
    uint32_t steps;
    uint32_t skipped;
};
static TaskClass g_taskClasses[96];
static int g_taskClassCount = 0;

static bool vtableClassName(void** vt, char* out, size_t n) {
    if (!vt || !inImage(g_eng.main, vt)) {
        return false;
    }
    uint8_t* col = (uint8_t*)vt[-1];
    if (!col || !inImage(g_eng.main, col)) {
        return false;
    }
    uint32_t tdRva = *(uint32_t*)(col + 0xc);
    const char* nm = (const char*)(g_eng.main + tdRva + 0x10);
    if (!inImage(g_eng.main, nm) || nm[0] != '.' || nm[1] != '?') {
        return false;
    }
    // ".?AVcFoo@@" -> "cFoo"
    const char* b = nm + 4;
    size_t len = 0;
    while (b[len] && !(b[len] == '@' && b[len + 1] == '@') && len + 1 < n) {
        len++;
    }
    memcpy(out, b, len);
    out[len] = 0;
    return len > 0;
}

static bool rttiClassName(void* obj, char* out, size_t n) {
    return vtableClassName(*(void***)obj, out, n);
}

// HalfRateTasks entries are matched as a prefix of the task name, which is
// "<class> fn=main+<RVA>" for handler-wrapped tasks, so both class-name
// prefixes ("cSubScr") and function RVAs ("fn=main+41F2A0") work.
static bool listedHalfRate(const char* name) {
    const char* p = g_cfg.halfRateTasks;
    while (*p) {
        while (*p == ' ' || *p == ',') {
            p++;
        }
        const char* e = p;
        while (*e && *e != ',') {
            e++;
        }
        size_t len = (size_t)(e - p);
        while (len && p[len - 1] == ' ') {
            len--;
        }
        if (len && (!_strnicmp(name, p, len) || strstr(name, p) == name + 0 ||
                    (strstr(name, "fn=") && !_strnicmp(strstr(name, "fn="), p, len)))) {
            return true;
        }
        p = e;
    }
    return false;
}

static TaskClass* taskClassFor(void* obj) {
    char cls[48];
    if (!rttiClassName(obj, cls, sizeof(cls))) {
        snprintf(cls, sizeof(cls), "vt+%llX", (unsigned long long)(*(uint8_t**)obj - g_eng.main));
    }
    // hdlr::Handler<...> tasks: the real identity is the wrapped function
    void* key = *(void**)obj;
    void* fn = nullptr;
    if (!strncmp(cls, "?$Handler@", 10) && readableRange((uint8_t*)obj + 0x10, 8)) {
        fn = *(void**)((uint8_t*)obj + 0x10);
        if (fn) {
            key = fn;
        }
    }
    for (int i = 0; i < g_taskClassCount; i++) {
        if (g_taskClasses[i].key == key) {
            return &g_taskClasses[i];
        }
    }
    if (g_taskClassCount >= (int)(sizeof(g_taskClasses) / sizeof(g_taskClasses[0]))) {
        return nullptr;
    }
    TaskClass* c = &g_taskClasses[g_taskClassCount];
    c->key = key;
    if (fn) {
        char m[96];
        snprintf(c->name, sizeof(c->name), "%s fn=%s", cls, moduleNameOf(fn, m, sizeof(m)));
    } else {
        snprintf(c->name, sizeof(c->name), "%s", cls);
    }
    c->halfRate = listedHalfRate(c->name);
    c->steps = 0;
    c->skipped = 0;
    g_taskClassCount++;
    logf("task: %s%s", c->name, c->halfRate ? " [half-rate]" : "");
    return c;
}

#if defined(__GNUC__) || defined(__clang__)
extern "C" {
__attribute__((used)) uint8_t* g_taskStepTramp = nullptr;
__attribute__((used)) volatile uint8_t g_taskSkip = 0;
}

static void taskStepDecideImpl(uint8_t* entry) {
    g_taskSkip = 0;
    if (!entry || !readableRange(entry, 0x70)) {
        return;
    }
    uint8_t* obj = *(uint8_t**)(entry + 0x18);
    if (!obj || !readableRange(obj, 16)) {
        return;
    }
    TaskClass* c = taskClassFor(obj);
    if (!c) {
        return;
    }
    c->steps++;
    if (c->halfRate && g_fixesActive && g_eng.frameCounter &&
        (*(volatile uint32_t*)g_eng.frameCounter & 1)) {
        c->skipped++;
        g_taskSkip = 1;
    }
}

extern "C" void taskStepDecide(uint8_t* entry) {
    if (guardedCall([](void* e) { taskStepDecideImpl((uint8_t*)e); }, entry)) {
        g_taskSkip = 0;
    }
}

// entry = rcx. Decide, then either skip (plain return; the task thread just
// stays asleep this tick) or continue into the original via the trampoline.
static __attribute__((naked)) void taskStepHook() {
    __asm__ volatile(
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x28, %rsp\n\t"  // 6 pushes + 0x28 keeps rsp 16-aligned at the call
        "call taskStepDecide\n\t"
        "addq $0x28, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "cmpb $0, g_taskSkip(%rip)\n\t"
        "jne 1f\n\t"
        "jmp *g_taskStepTramp(%rip)\n\t"
        "1:\n\t"
        "ret\n\t");
}

static void installTaskGate() {
    if (!g_eng.taskStep || (!g_cfg.halfRateTasks[0] && !g_cfg.statusInterval)) {
        return;  // nothing to gate and nothing to report
    }
    uint8_t* target = g_eng.taskStep;
    g_taskStepTramp = (uint8_t*)VirtualAlloc(nullptr, 15 + 16, MEM_COMMIT | MEM_RESERVE,
                                             PAGE_EXECUTE_READWRITE);
    if (!g_taskStepTramp) {
        logf("task gate: trampoline alloc failed");
        return;
    }
    memcpy(g_taskStepTramp, target, 15);
    uint8_t* back = g_taskStepTramp + 15;
    back[0] = 0xFF;
    back[1] = 0x25;  // jmp qword ptr [rip+0] (rax-free: prologues may use rax)
    memset(back + 2, 0, 4);
    uint64_t retAddr = (uint64_t)(target + 15);
    memcpy(back + 6, &retAddr, 8);
    uint8_t patch[15];
    patch[0] = 0xFF;
    patch[1] = 0x25;
    memset(patch + 2, 0, 4);
    uint64_t hookAddr = (uint64_t)&taskStepHook;
    memcpy(patch + 6, &hookAddr, 8);
    patch[14] = 0x90;
    DWORD old;
    if (!VirtualProtect(target, 15, PAGE_EXECUTE_READWRITE, &old)) {
        logf("task gate: VirtualProtect failed");
        return;
    }
    memcpy(target, patch, 15);
    logf("task gate: task step hooked at main+%llX", (unsigned long long)(target - g_eng.main));
}
#else
static void installTaskGate() {
    logf("task gate: not available in MSVC builds (needs gcc/clang)");
}
#endif

// ---- virtual-slot half-rate gate ----
// The UI layer is not time-scaled by the engine: sub-screens (cSubScr*: the
// pause menu, brush screen, map and files) and HUD elements (cCock*) are
// stepped once per tick through a virtual "update" slot, separate from their
// draw slot. Every class with a matching RTTI name has that slot redirected
// to a stub which runs the original only on even ticks while fixes are
// active in 60 fps mode, so the UI keeps its stock 30 Hz logic while the
// game keeps drawing it at 60.

struct GateGroup {
    const char* key;                 // ini key / log name
    const char* label;               // what the class set is, for the log
    bool (*match)(const char* cls);  // RTTI class-name filter
    int slot;                        // vtable index of the per-tick update
    bool* enabled;
};

static bool matchSubScr(const char* c) {
    return !strncmp(c, "cSubScr", 7);
}
static bool matchCock(const char* c) {
    return !strncmp(c, "cCock", 5);
}
// effect objects: esp01..esp80, espStrip and the two bases share slot 3
// (the step wrapper that dispatches to each type's own update); the
// emitter classes and espSys have a different layout and are left alone
static bool matchEsp(const char* c) {
    return !strncmp(c, "esp", 3) &&
           (isdigit((unsigned char)c[3]) || !strcmp(c, "espBase") || !strcmp(c, "espWork") ||
            !strcmp(c, "espStrip"));
}

struct SlotGate {
    void** slot;   // vtable entry patched (nullptr for a function detour)
    void* orig;    // original function, or the detour's trampoline
    char name[40];
    int index;
    int group;     // index into g_gateGroups, -1 = ExtraGates / Probes
    bool gateIt;   // false = count and trace only (Probes)
    bool setGated; // true while the active gate set names this probe
    uint32_t calls;
    uint32_t skipped;
    int traced;
};

static GateGroup g_gateGroups[] = {
    {"FixMenus", "cSubScr*", matchSubScr, 4, &g_cfg.fixMenus},
    {"FixHud", "cCock*", matchCock, 3, &g_cfg.fixHud},
    {"FixEffects", "esp*", matchEsp, 3, &g_cfg.fixEffects},
};
static SlotGate g_gates[320];
static int g_gateCount = 0;

// Gate sets: each set names probes (by any substring of the probe name, e.g.
// the call-site RVA "4BA74A" or a class prefix "cSubScr") that should run at
// half rate while that set is selected. The set key cycles 0 (none), 1, 2 ...
// so several hypotheses can be compared in one play session.
static int g_activeSet = 0;
static int g_setCount = 0;

static const char* gateSetSpec(int n, size_t* lenOut) {
    const char* p = g_cfg.gateSets;
    for (int i = 1; i < n && *p; i++) {
        const char* bar = strchr(p, '|');
        if (!bar) {
            return nullptr;
        }
        p = bar + 1;
    }
    if (!*p) {
        return nullptr;
    }
    const char* bar = strchr(p, '|');
    *lenOut = bar ? (size_t)(bar - p) : strlen(p);
    return p;
}

static bool nameInSpec(const char* name, const char* spec, size_t specLen) {
    const char* p = spec;
    const char* end = spec + specLen;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == ',')) {
            p++;
        }
        const char* e = p;
        while (e < end && *e != ',') {
            e++;
        }
        size_t len = (size_t)(e - p);
        while (len && p[len - 1] == ' ') {
            len--;
        }
        if (len) {
            char tok[64];
            if (len >= sizeof(tok)) {
                len = sizeof(tok) - 1;
            }
            memcpy(tok, p, len);
            tok[len] = 0;
            // case-insensitive substring match against the probe name
            for (const char* q = name; *q; q++) {
                if (!_strnicmp(q, tok, len)) {
                    return true;
                }
            }
        }
        p = e + 1;
    }
    return false;
}

static bool sectionRange(uint8_t* mod, const char* name, uint8_t** beg, uint8_t** end) {
    auto dos = (IMAGE_DOS_HEADER*)mod;
    auto nt = (IMAGE_NT_HEADERS*)(mod + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    size_t len = strlen(name);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (!strncmp((const char*)sec[i].Name, name, len) && (len == 8 || sec[i].Name[len] == 0)) {
            *beg = mod + sec[i].VirtualAddress;
            *end = *beg + sec[i].Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

static void logGateStats(double secs) {
    char line[512];
    size_t n = 0;
    for (int i = 0; i < g_gateCount; i++) {
        SlotGate* g = &g_gates[i];
        if (!g->calls) {
            continue;
        }
        if (n + 48 >= sizeof(line)) {
            logf("gates:%s", line);
            n = 0;
        }
        n += (size_t)snprintf(line + n, sizeof(line) - n, " %s[%d]:%.0f/s", g->name, g->index,
                              (double)g->calls / secs);
        if (g->skipped) {
            n += (size_t)snprintf(line + n, sizeof(line) - n, "(%u skipped)", g->skipped);
        }
        g->calls = 0;
        g->skipped = 0;
    }
    if (n) {
        logf("gates:%s", line);
    }
}

#if defined(__GNUC__) || defined(__clang__)
static uint8_t* g_gateStubs = nullptr;  // one kGateStubSize stub per gate
static const int kGateStubSize = 20;

// Heuristic return-address scan from the gated call's stack: values inside
// main.dll .text that follow a call instruction. Enough to find the
// per-frame dispatcher of a slot without unwind information.
static void logGateCallersImpl(SlotGate* g, void** entryRsp) {
    uint8_t *tb, *te;
    if (!textSection(g_eng.main, &tb, &te)) {
        return;
    }
    void* self = entryRsp[-1];  // rcx, pushed first by gateCommon
    char cls[40] = "?";
    if (self && readableRange(self, 8)) {
        rttiClassName(self, cls, sizeof(cls));
    }
    char buf[320] = "";
    size_t n = 0;
    int found = 0;
    for (int i = 0; i < 1024 && found < 12 && n + 16 < sizeof(buf); i++) {
        if (!readableRange(entryRsp + i, 8)) {
            break;
        }
        uint8_t* v = (uint8_t*)entryRsp[i];
        if (v < tb + 8 || v >= te) {
            continue;
        }
        bool isCall = v[-5] == 0xE8 || (v[-6] == 0xFF && v[-5] == 0x15) ||
                      (v[-2] == 0xFF && (v[-1] & 0xF8) == 0xD0) ||
                      (v[-3] == 0xFF && (v[-2] & 0xF8) == 0x50) ||
                      (v[-6] == 0xFF && (v[-5] & 0xF8) == 0x90) ||
                      (v[-4] == 0xFF && v[-3] == 0x54 && v[-2] == 0x24) ||
                      (v[-7] == 0x41 && v[-6] == 0xFF && (v[-5] & 0xF8) == 0x90);
        if (!isCall) {
            continue;
        }
        n += (size_t)snprintf(buf + n, sizeof(buf) - n, " %llX", (unsigned long long)(v - g_eng.main));
        found++;
    }
    logf("gate trace: %s[%d] this=%s tick=%u callers:%s", g->name, g->index, cls,
         g_eng.frameCounter ? *(volatile uint32_t*)g_eng.frameCounter : 0, buf);
}

static void logGateCallers(SlotGate* g, void** entryRsp) {
    struct Args {
        SlotGate* g;
        void** entryRsp;
    } a = {g, entryRsp};
    guardedCall([](void* v) { logGateCallersImpl(((Args*)v)->g, ((Args*)v)->entryRsp); }, &a);
}

// Called by gateCommon with the gate index and the stack pointer at entry
// (-> return address). Returns the original function to run, or nullptr to
// skip this tick (the stub then returns 0).
extern "C" void* gateDecide(int idx, void** entryRsp) {
    if (idx < 0 || idx >= g_gateCount) {
        return nullptr;
    }
    SlotGate* g = &g_gates[idx];
    g->calls++;
    if (g_cfg.gateTrace > 0 && g->traced < g_cfg.gateTrace) {
        g->traced++;
        logGateCallers(g, entryRsp);
    }
    bool on = (g->gateIt || g->setGated) && (g->group < 0 || *g_gateGroups[g->group].enabled);
    if (on && g_fixesActive && g_eng.frameCounter &&
        (*(volatile uint32_t*)g_eng.frameCounter & 1)) {
        g->skipped++;
        return nullptr;
    }
    return g->orig;
}

// Each stub does "mov r11d, idx; jmp gateCommon". Here: save the argument
// registers, ask gateDecide, then tail-jump into the original or return 0.
static __attribute__((naked)) void gateCommon() {
    __asm__ volatile(
        "pushq %rcx\n\t"
        "pushq %rdx\n\t"
        "pushq %r8\n\t"
        "pushq %r9\n\t"
        "pushq %r10\n\t"
        "pushq %r11\n\t"
        "subq $0x68, %rsp\n\t"  // 6 pushes + 0x68 keeps rsp 16-aligned at the call
        "movdqu %xmm0, 0x20(%rsp)\n\t"
        "movdqu %xmm1, 0x30(%rsp)\n\t"
        "movdqu %xmm2, 0x40(%rsp)\n\t"
        "movdqu %xmm3, 0x50(%rsp)\n\t"
        "movl %r11d, %ecx\n\t"
        "leaq 0x98(%rsp), %rdx\n\t"  // entry rsp (return address slot)
        "call gateDecide\n\t"
        "movdqu 0x20(%rsp), %xmm0\n\t"
        "movdqu 0x30(%rsp), %xmm1\n\t"
        "movdqu 0x40(%rsp), %xmm2\n\t"
        "movdqu 0x50(%rsp), %xmm3\n\t"
        "addq $0x68, %rsp\n\t"
        "popq %r11\n\t"
        "popq %r10\n\t"
        "popq %r9\n\t"
        "popq %r8\n\t"
        "popq %rdx\n\t"
        "popq %rcx\n\t"
        "testq %rax, %rax\n\t"
        "jz 1f\n\t"
        "jmp *%rax\n\t"
        "1:\n\t"
        "xorl %eax, %eax\n\t"
        "ret\n\t");
}

// "mov r11d, idx; jmp [rip+0] -> gateCommon"
static uint8_t* writeGateStub(int idx) {
    uint8_t* st = g_gateStubs + idx * kGateStubSize;
    st[0] = 0x41;
    st[1] = 0xBB;  // mov r11d, idx
    memcpy(st + 2, &idx, 4);
    st[6] = 0xFF;
    st[7] = 0x25;  // jmp qword ptr [rip+0]
    memset(st + 8, 0, 4);
    uint64_t common = (uint64_t)&gateCommon;
    memcpy(st + 12, &common, 8);
    return st;
}

static void addGate(void** vt, int slot, const char* cls, int group) {
    if (g_gateCount >= (int)(sizeof(g_gates) / sizeof(g_gates[0]))) {
        return;
    }
    void** slotp = vt + slot;
    for (int i = 0; i < g_gateCount; i++) {
        if (g_gates[i].slot == slotp) {
            return;
        }
    }
    SlotGate* g = &g_gates[g_gateCount];
    memset(g, 0, sizeof(*g));
    g->slot = slotp;
    g->orig = *slotp;
    snprintf(g->name, sizeof(g->name), "%s", cls);
    g->index = slot;
    g->group = group;
    g->gateIt = true;
    uint8_t* st = writeGateStub(g_gateCount);
    DWORD old;
    if (!VirtualProtect(slotp, 8, PAGE_READWRITE, &old)) {
        logf("gate: VirtualProtect failed for %s[%d]", cls, slot);
        return;
    }
    *(void* volatile*)slotp = st;
    VirtualProtect(slotp, 8, old, &old);
    g_gateCount++;
}


// ---- function detours ("fn:<rva>:<len>[:<fix>/<fix>..]") ----
// The first `len` bytes (whole instructions) move to a trampoline allocated
// within +-2 GB of main.dll; each `fix` is the byte offset of a disp32/rel32
// field in that prefix (rip-relative operand or call/jmp rel32) which is
// rebased by the move. tools: prolog2.py in the scratchpad writes the spec.
static uint8_t* g_trampPage = nullptr;
static size_t g_trampUsed = 0;

static void addFnGate(const char* spec, bool gateIt) {
    // spec = "<rva>:<len>[:<fix>/<fix>..]" (the "fn:" prefix already stripped)
    char buf[96];
    snprintf(buf, sizeof(buf), "%s", spec);
    char* lenStr = strchr(buf, ':');
    if (!lenStr) {
        logf("gate: bad function spec %s", spec);
        return;
    }
    *lenStr++ = 0;
    char* fixStr = strchr(lenStr, ':');
    if (fixStr) {
        *fixStr++ = 0;
    }
    unsigned long rva = strtoul(buf, nullptr, 16);
    int len = atoi(lenStr);
    uint8_t *tb, *te;
    if (!textSection(g_eng.main, &tb, &te) || len < 14 || len > 40 ||
        g_eng.main + rva < tb || g_eng.main + rva + len > te) {
        logf("gate: function spec %s rejected (not in .text or bad length)", spec);
        return;
    }
    if (g_gateCount >= (int)(sizeof(g_gates) / sizeof(g_gates[0]))) {
        return;
    }
    uint8_t* target = g_eng.main + rva;
    if (target[0] == 0xFF && target[1] == 0x25) {
        logf("gate: main+%lX already hooked", rva);
        return;
    }
    if (!g_trampPage) {
        g_trampPage = allocNear(g_eng.main, 4096);
        if (!g_trampPage) {
            logf("gate: no trampoline page near main.dll");
            return;
        }
        logf("gate: trampolines at %p (main.dll %p)", g_trampPage, g_eng.main);
    }
    size_t need = (size_t)len + 14;
    need = (need + 15) & ~(size_t)15;
    if (g_trampUsed + need > 4096) {
        logf("gate: trampoline page full");
        return;
    }
    uint8_t* tramp = g_trampPage + g_trampUsed;
    memcpy(tramp, target, (size_t)len);
    int64_t delta = (int64_t)target - (int64_t)tramp;
    while (fixStr && *fixStr) {
        int off = atoi(fixStr);
        if (off < 0 || off + 4 > len) {
            logf("gate: bad fix offset %d in %s", off, spec);
            return;
        }
        int32_t d;
        memcpy(&d, tramp + off, 4);
        int64_t nd = (int64_t)d + delta;
        if (nd != (int32_t)nd) {
            logf("gate: trampoline too far for %s", spec);
            return;
        }
        d = (int32_t)nd;
        memcpy(tramp + off, &d, 4);
        fixStr = strchr(fixStr, '/');
        if (fixStr) {
            fixStr++;
        }
    }
    uint8_t* back = tramp + len;
    back[0] = 0xFF;
    back[1] = 0x25;  // jmp qword ptr [rip+0] (rax-free: prologues may use rax)
    memset(back + 2, 0, 4);
    uint64_t retAddr = (uint64_t)(target + len);
    memcpy(back + 6, &retAddr, 8);
    g_trampUsed += need;

    SlotGate* g = &g_gates[g_gateCount];
    memset(g, 0, sizeof(*g));
    g->slot = nullptr;
    g->orig = tramp;
    snprintf(g->name, sizeof(g->name), "fn+%lX", rva);
    g->index = 0;
    g->group = -1;
    g->gateIt = gateIt;
    uint8_t* st = writeGateStub(g_gateCount);
    uint8_t patch[40];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xFF;
    patch[1] = 0x25;  // jmp qword ptr [rip+0]
    memset(patch + 2, 0, 4);
    uint64_t hookAddr = (uint64_t)st;
    memcpy(patch + 6, &hookAddr, 8);
    DWORD old;
    if (!VirtualProtect(target, (size_t)len, PAGE_EXECUTE_READWRITE, &old)) {
        logf("gate: VirtualProtect failed for main+%lX", rva);
        return;
    }
    memcpy(target, patch, (size_t)len);
    VirtualProtect(target, (size_t)len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, (size_t)len);
    g_gateCount++;
    logf("gate: %s main+%lX (%d bytes moved)", gateIt ? "extra fn" : "probe", rva, len);
}

// ---- call-site gates ("cs:<rva of the E8 call>") ----
// Patching the 5-byte relative call means no prologue analysis and gates one
// specific call, e.g. a single subsystem update inside the frame dispatcher.
static void addCsGate(const char* spec, bool gateIt) {
    unsigned long rva = strtoul(spec, nullptr, 16);
    uint8_t *tb, *te;
    if (!textSection(g_eng.main, &tb, &te) || g_eng.main + rva < tb ||
        g_eng.main + rva + 5 > te) {
        logf("gate: call site main+%lX not in .text", rva);
        return;
    }
    uint8_t* site = g_eng.main + rva;
    if (site[0] != 0xE8) {
        logf("gate: main+%lX is not a direct call (%02X)", rva, site[0]);
        return;
    }
    if (g_gateCount >= (int)(sizeof(g_gates) / sizeof(g_gates[0]))) {
        return;
    }
    int32_t rel;
    memcpy(&rel, site + 1, 4);
    uint8_t* callee = site + 5 + rel;
    if (!g_trampPage) {
        g_trampPage = allocNear(g_eng.main, 4096);
        if (!g_trampPage) {
            logf("gate: no trampoline page near main.dll");
            return;
        }
    }
    SlotGate* g = &g_gates[g_gateCount];
    memset(g, 0, sizeof(*g));
    g->slot = nullptr;
    g->orig = callee;
    snprintf(g->name, sizeof(g->name), "cs+%lX>%llX", rva,
             (unsigned long long)(callee - g_eng.main));
    g->index = 0;
    g->group = -1;
    g->gateIt = gateIt;
    uint8_t* st = writeGateStub(g_gateCount);
    int64_t newRel = (int64_t)st - (int64_t)(site + 5);
    if (newRel != (int32_t)newRel) {
        logf("gate: stub out of reach for call site main+%lX", rva);
        return;
    }
    int32_t nr = (int32_t)newRel;
    DWORD old;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) {
        logf("gate: VirtualProtect failed for call site main+%lX", rva);
        return;
    }
    memcpy(site + 1, &nr, 4);
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    g_gateCount++;
}

// comma-separated "fn:..." / "cs:..." specs
static void addFnList(const char* list, bool gateIt) {
    const char* p = list;
    while (*p) {
        while (*p == ' ' || *p == ',') {
            p++;
        }
        const char* e = p;
        while (*e && *e != ',') {
            e++;
        }
        char tok[96];
        size_t len = (size_t)(e - p);
        if (len >= sizeof(tok)) {
            len = sizeof(tok) - 1;
        }
        memcpy(tok, p, len);
        tok[len] = 0;
        p = e;
        if (!len) {
            continue;
        }
        if (!strncmp(tok, "fn:", 3)) {
            addFnGate(tok + 3, gateIt);
        } else if (!strncmp(tok, "cs:", 3)) {
            addCsGate(tok + 3, gateIt);
        } else if (gateIt) {
            // handled by the vtable parser
        } else {
            logf("gate: Probes entry %s ignored (needs fn:<rva>:<len> or cs:<rva>)", tok);
        }
    }
}

// Walk main.dll's .rdata for MSVC RTTI complete-object locators (primary
// vtables only) whose class name passes match() (or starts with prefix);
// gate `slot` of each.
static int collectGates(const char* prefix, bool (*match)(const char*), int slot, int group) {
    uint8_t *rb, *re, *tb, *te;
    if (!sectionRange(g_eng.main, ".rdata", &rb, &re) || !textSection(g_eng.main, &tb, &te)) {
        return 0;
    }
    auto dos = (IMAGE_DOS_HEADER*)g_eng.main;
    auto nt = (IMAGE_NT_HEADERS*)(g_eng.main + dos->e_lfanew);
    uint64_t lo = (uint64_t)g_eng.main + 0x1000;
    uint64_t hi = (uint64_t)g_eng.main + nt->OptionalHeader.SizeOfImage - 0x20;
    size_t plen = prefix ? strlen(prefix) : 0;
    int before = g_gateCount;
    for (uint8_t* p = rb; p + 16 <= re; p += 8) {
        uint64_t v = *(uint64_t*)p;
        if (v < lo || v >= hi) {
            continue;
        }
        uint8_t* col = (uint8_t*)v;
        if (*(uint32_t*)col != 1 || *(uint32_t*)(col + 4) != 0 ||
            *(uint32_t*)(col + 0x14) != (uint32_t)(col - g_eng.main)) {
            continue;
        }
        uint32_t tdRva = *(uint32_t*)(col + 0xc);
        if (tdRva >= nt->OptionalHeader.SizeOfImage - 0x40) {
            continue;
        }
        const char* nm = (const char*)(g_eng.main + tdRva + 0x10);
        if (nm[0] != '.' || nm[1] != '?' || nm[2] != 'A' || (nm[3] != 'V' && nm[3] != 'U')) {
            continue;
        }
        if (match ? !match(nm + 4) : strncmp(nm + 4, prefix, plen) != 0) {
            continue;
        }
        void** vt = (void**)(p + 8);
        int n = 0;
        while (n < 64 && (uint8_t*)vt[n] >= tb && (uint8_t*)vt[n] < te) {
            n++;
        }
        char cls[40];
        if (!vtableClassName(vt, cls, sizeof(cls))) {
            continue;
        }
        if (slot >= n) {
            logf("gate: %s has only %d slots, slot %d not gated", cls, n, slot);
            continue;
        }
        addGate(vt, slot, cls, group);
    }
    return g_gateCount - before;
}

static void installSlotGates() {
    if (!g_eng.main) {
        return;
    }
    // near main.dll so a patched call site can reach a stub with its rel32
    g_gateStubs = allocNear(g_eng.main, 8192);
    if (!g_gateStubs) {
        g_gateStubs = (uint8_t*)VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE,
                                             PAGE_EXECUTE_READWRITE);
    }
    if (!g_gateStubs) {
        logf("gate: stub alloc failed");
        return;
    }
    for (int i = 0; i < (int)(sizeof(g_gateGroups) / sizeof(g_gateGroups[0])); i++) {
        GateGroup* gg = &g_gateGroups[i];
        if (!*gg->enabled) {
            // nothing to gate: leave those vtables untouched entirely
            continue;
        }
        int n = collectGates(nullptr, gg->match, gg->slot, i);
        logf("gate: %s -> %d classes (%s, slot %d)", gg->key, n, gg->label, gg->slot);
    }
    // ExtraGates: "<class prefix>:<slot>" or "<vtable RVA hex>:<slot>", comma-separated
    const char* p = g_cfg.extraGates;
    while (*p) {
        while (*p == ' ' || *p == ',') {
            p++;
        }
        const char* e = p;
        while (*e && *e != ',') {
            e++;
        }
        char tok[96];
        size_t len = (size_t)(e - p);
        if (len >= sizeof(tok)) {
            len = sizeof(tok) - 1;
        }
        memcpy(tok, p, len);
        tok[len] = 0;
        p = e;
        char* colon = strchr(tok, ':');
        if (!colon || !len || !strncmp(tok, "fn:", 3) || !strncmp(tok, "cs:", 3)) {
            continue;
        }
        *colon = 0;
        int slot = atoi(colon + 1);
        char* endp = nullptr;
        unsigned long rva = strtoul(tok, &endp, 16);
        if (endp && *endp == 0 && strlen(tok) >= 4) {
            void** vt = (void**)(g_eng.main + rva);
            uint8_t *tb, *te;
            char cls[40];
            if (slot < 0 || slot > 64 || !readableRange(vt, (size_t)(slot + 1) * 8) ||
                !textSection(g_eng.main, &tb, &te) || (uint8_t*)vt[slot] < tb ||
                (uint8_t*)vt[slot] >= te) {
                logf("gate: ExtraGates %s:%d is not a code slot, ignored", tok, slot);
                continue;
            }
            if (!vtableClassName(vt, cls, sizeof(cls))) {
                snprintf(cls, sizeof(cls), "vt+%lX", rva);
            }
            addGate(vt, slot, cls, -1);
            logf("gate: extra %s[%d] (main+%lX)", cls, slot, rva);
        } else {
            int n = collectGates(tok, nullptr, slot, -1);
            logf("gate: extra %s*:%d -> %d classes", tok, slot, n);
        }
    }
    int vslots = g_gateCount;
    addFnList(g_cfg.extraGates, true);
    addFnList(g_cfg.probes, false);
    if (g_gateCount) {
        logf("gate: %d virtual slots redirected, %d functions detoured", vslots,
             g_gateCount - vslots);
    }
    for (const char* p = g_cfg.gateSets; *p; p++) {
        if (p == g_cfg.gateSets || *p == '|') {
            g_setCount++;
        }
    }
    if (g_setCount) {
        logf("gate: %d gate set(s) available, %s cycles them", g_setCount, g_cfg.setName);
    }
}

// n = 0 turns every set-driven gate off; otherwise selects set n (1-based).
static void selectGateSet(int n) {
    size_t len = 0;
    const char* spec = n > 0 ? gateSetSpec(n, &len) : nullptr;
    int hits = 0;
    for (int i = 0; i < g_gateCount; i++) {
        bool in = spec && nameInSpec(g_gates[i].name, spec, len);
        g_gates[i].setGated = in;
        hits += in ? 1 : 0;
    }
    g_activeSet = n;
    if (spec) {
        logf("gate set %d active: %d probe(s) at half rate [%.*s]", n, hits, (int)len, spec);
    } else {
        logf("gate set 0: no set-driven half-rating");
    }
}
#else
static void installSlotGates() {
    logf("gate: not available in MSVC builds (needs gcc/clang)");
}
static void selectGateSet(int) {}
#endif

// ---------------------------------------------------------------------------
// 30/60 fps mode switching
// ---------------------------------------------------------------------------

static volatile LONG g_fps60 = 1;  // 1 = patched 60 fps, 0 = stock 30 fps

static bool fastLoadRate() {
    return g_fps60 && g_presentPatched;
}

// the fast mode's rung: 1 = 120 (where checkFpsImms allows it), 0 = 60; F9
// cycles 30 -> 60 -> 120 -> 30
static volatile LONG g_fast120 = 0;

// With the shadow mode byte installed, the game's writers go to the shadow and
// the real byte is pinned; switching hands the stock context over (see
// applyShadowMode). Without it, the writers' immediates are rewritten.
static void applyFpsMode(bool announce) {
    if (g_fps60) {
        if (!applyShadowMode(true)) {
            setWriterImm(1);
        }
        *(volatile uint8_t*)g_eng.modeByte = 1;
        g_eng.setPs2Disp(0);
        installPresentHook();
        InterlockedExchange(&g_fixesActive, g_cfg.fixes ? 1 : 0);
        if (announce) {
            logf("toggle -> 60 fps mode (patched)");
        }
    } else {
        InterlockedExchange(&g_fixesActive, 0);
        bool shadow = applyShadowMode(false);
        if (!shadow) {
            setWriterImm(2);
        }
        g_eng.setPs2Disp(1);
        if (!shadow) {
            *(volatile uint8_t*)g_eng.modeByte = 2;
        }
        removePresentHook();
        if (announce) {
            logf("toggle -> 30 fps mode (stock semantics)");
        }
    }
}

// is [p, p+n) committed, readable memory? (for probing game objects)
static bool readableRange(const void* p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || mbi.Protect == 0) {
        return false;
    }
    return (const uint8_t*)p + n <= (const uint8_t*)mbi.BaseAddress + mbi.RegionSize;
}

// Player position: pl00 object -> [+0xa8] transform -> x,y,z at +0,+4,+8
static float g_plVel[6] = {0, 0, 0, 0, 0, 0};  // pl00 +0xE48,+0xE4C,+0xE50,+0xE54,+0xE58,+0xE5C
static uint8_t g_plSub = 0;       // pl00 +0xE36: movement sub-state (jog / run / dash handler)
static uint16_t g_plWindup = 0;   // pl00 +0xE3C: wind-up / action timer, in ticks
static uint32_t g_plFlags = 0;    // pl00 +0xE30: bit 1 suppresses gravity for the tick
static float g_plB0 = 0.0f;      // pl00 +0xB0: the dimensionless term in the speed target
static float g_plPos[3] = {0, 0, 0};  // last sampled world position, for the jump trace
static float g_plLaunch = 0;      // pl00 +0xE14: jump launch accumulator (base + charge)
static uint16_t g_plCharge = 0;   // pl00 +0x1174: dash charge counter
static float g_plAnimRate = 0;    // pl00 +0xF54: animation playback rate

static bool playerPos(float out[3], uint8_t* extra) {
    if (!g_eng.playerSlot || !readableRange(g_eng.playerSlot, 8)) {
        return false;
    }
    uint8_t* pl = *g_eng.playerSlot;
    if (!pl || !readableRange(pl, 0xe60) || *(void**)pl != g_eng.playerVtable) {
        return false;
    }
    uint8_t* xf = *(uint8_t**)(pl + 0xa8);
    if (!xf || !readableRange(xf, 16)) {
        return false;
    }
    out[0] = *(volatile float*)(xf + 0);
    out[1] = *(volatile float*)(xf + 4);
    out[2] = *(volatile float*)(xf + 8);
    g_plPos[0] = out[0];
    g_plPos[1] = out[1];
    g_plPos[2] = out[2];
    extra[0] = pl[0xe34];
    extra[1] = pl[0xe35];
    for (int i = 0; i < 6; i++) {
        g_plVel[i] = *(volatile float*)(pl + 0xe48 + 4 * i);
    }
    g_plSub = pl[0xe36];
    g_plWindup = *(volatile uint16_t*)(pl + 0xe3c);
    g_plFlags = *(volatile uint32_t*)(pl + 0xe30);
    g_plLaunch = *(volatile float*)(pl + 0xe14);
    g_plCharge = *(volatile uint16_t*)(pl + 0x1174);
    g_plAnimRate = *(volatile float*)(pl + 0xf54);
    g_plB0 = *(volatile float*)(pl + 0xb0);
    return true;
}

static bool gameHasFocus() {
    HWND fg = GetForegroundWindow();
    if (!fg) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

static void logDisplayInfo() {
    DEVMODEW dm;
    memset(&dm, 0, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) {
        logf("display: primary %ux%u @ %u Hz", (unsigned)dm.dmPelsWidth,
             (unsigned)dm.dmPelsHeight, (unsigned)dm.dmDisplayFrequency);
    }
}

// ---------------------------------------------------------------------------
// Player run speed (build 6990973)
//
// Amaterasu's speed lives in pl00+0xE48 in units per tick, so a per-tick value
// that is not scaled for 60 fps covers twice the ground per second. The port
// did scale the top dash: at main+3B3826 it loads the engine time scale
// (main+B6AC38, 0.5 at 60 fps) and multiplies the 6.9 dash constant by it.
// The jog and run states were missed, which is why the measured speeds were
//
//     stage      30 fps      60 fps (stock patch)
//     jog        127/s       245/s
//     run        162/s       322/s
//     dash       207/s       207/s     <- the one that was scaled
//
// and why the flower dash felt slower than a plain run. Two fixes, both
// mirroring what the dash already does:
//
//   run  (main+3B34C8): the target speed is the raw 5.4 (or 2.7) constant.
//        A detour multiplies that target by the time scale just before it is
//        used. The 5.4 in xmm6 is left alone because it is also the divisor
//        for the animation rate, which must stay in per-tick units.
//   jog  (main+3B3183): its parameters are a private block in .data, so the
//        target (4.2), the dash-charge threshold (2.7) and the charge frame
//        count (200) are scaled in place while 60 fps mode is on.
// ---------------------------------------------------------------------------

static const uint32_t kRunPatchRva = 0x3B351C;   // movss xmm0, [rdi+0xE48]
static const uint32_t kRunResumeRva = 0x3B3524;  // addss xmm1, xmm2
static const uint8_t kRunOrig[8] = {0xF3, 0x0F, 0x10, 0x87, 0x48, 0x0E, 0x00, 0x00};

// Each jog parameter scales as a different power of the time scale, because
// they are quantities of different order. `tsPower` is that exponent.
// tsPower is the exponent of timeScale the parameter carries, except for
// JOG_BLEND, which is not a power law at all: see kJogParams below.
#define JOG_BLEND (-1)

struct JogParam {
    uint32_t rva;
    float stock;
    int tsPower;  // timeScale^tsPower, or JOG_BLEND
    const char* what;
};

// Why the exponents are what they are.
//
// Horizontal speed `pl00+0xE48` is in units per *tick*: nothing multiplies it
// by the time scale on its way to the transform, which is exactly why the
// patch has to scale the speed itself. Vertical motion is the opposite -- the
// time scale appears in both the gravity step and the integration, so the
// vertical velocity is already rate-independent and is left alone.
//
// The jog speed is the equilibrium of a per-tick acceleration against
// quadratic damping. Reading the two sites in pl01:
//
//     v += a                      ; main+3B2FBC, a = 0.2 (+ a slope term)
//     v  = v * (1.0 - c*v)        ; main+3B3183, c = 0.01
//
// Write V for real speed in units per second, so v = V*ts/30 and there are
// 30/ts ticks a second. Converting the per-tick update to continuous time:
//
//     dV/dt = a*900/ts^2 - c*V^2
//
// For that to be the same at every frame rate, `a` must carry ts^2 and `c`
// must not scale at all. Scaling `a` by ts and `c` by 1/ts -- which is what
// this patch did until now -- multiplies the whole right-hand side by 1/ts
// instead. The equilibrium is where the bracket is zero, so it comes out
// right at every rate (and measured right: 126/162/207 units/s at 60 fps
// against 123/158/206 at 30), but *the approach to it runs 1/ts too fast*.
// Amaterasu reached full speed twice as quickly at 60 fps and four times as
// quickly at 120, which is the acceleration having no weight to it.
//
// A velocity keeps ts^1, an acceleration takes ts^2, and the damping
// coefficient on v^2 takes ts^0. All of these are referenced only by the
// player movement code.
static const JogParam kJogParams[] = {
    {0x7A8358, 4.2f, 1, "jog target speed"},
    {0x7A8350, 2.7f, 1, "dash charge threshold"},
    // main+3B31D3, the charge's second step: +1174 += 1 + (int)((v - 2.7) / 1.5)
    // a tick (3B31C1..3B31DF), then the dash is ready past the charge frames.
    // (v - 2.7) / 1.5 is a ratio of two per-tick speeds, so the 1.5 takes ts
    // like the threshold. Unscaled, the ratio fell from about 1 to about 0.3 at
    // 120, the truncation made the step +1 instead of +2, and the charge took
    // 6.7 s instead of stock's 3.3 (twice as long at 60 and at 120). Read only
    // here (one reference to 7A8360).
    {0x7A8360, 1.5f, 1, "dash charge divisor"},
    {0x7A8148, 0.2f, 2, "jog acceleration"},
    {0x7A814C, 0.2f, 2, "jog slope acceleration (up)"},
    {0x7A8338, 0.4f, 2, "jog slope acceleration (down)"},
    {0x7A8340, 0.01f, 0, "jog damping coefficient"},
    // main+3B2DF2, a speed FLOOR: `if (v < 2.5) v = 2.5 - slope*k`, so entering
    // the run state snaps her to 2.5 per tick. A per-tick velocity, so ts^1.
    //
    // Unscaled this is the single largest error left in ground movement, and it
    // inverts the whole shape of a run rather than just scaling it. 2.5/tick is
    // 75 units/s at 30 fps and 300 at 120, while the target speed is correctly
    // scaled to 4.2/tick and 1.05/tick. So at 30 fps the floor is well BELOW
    // the target and she accelerates up to it; at 120 fps it is nearly three
    // times ABOVE it and she decays down. Measured, first tick of the run:
    //
    //      30 fps   2.60015/tick =  78 units/s, climbing to 126
    //     120 fps   2.40168/tick = 288 units/s, falling to 129
    //
    // Same steady state, opposite approach, and the burst is what reads as
    // twitchy at 120. The two rates agreed with themselves to 0.7% and 3.7%
    // across repeat runs, so this is not terrain.
    {0x7A8344, 2.5f, 1, "run speed floor"},
    // main+3B3235, the approach rate, and the reason 60 and 120 fps reached top
    // speed too quickly even with every term above scaled correctly:
    //
    //     v += (target - v) * 0.1      once per tick
    //
    // Nothing here is a velocity or an acceleration, so no power of ts is the
    // right answer. What has to hold is that the same FRACTION of the gap
    // survives each real second, and the gap is multiplied by (1 - k) per tick,
    // so (1 - k) is the quantity that takes the exponent:
    //
    //     k' = 1 - (1 - k)^ts          0.1 -> 0.0513 at 60, 0.0260 at 120
    //
    // It sits four bytes after the jog target speed, in the same struct, and
    // was missed because the finder was looking for velocities.
    //
    // Measured before the fix, against a 30 fps run of the same script: 95% of
    // top speed reached in 634 ms at 30 fps against under 200 ms at 120, with
    // the ramp overshooting to 1.47x mid-climb. Top speed itself and the stop
    // were already correct (-1.2% and -8%), which is why this hid for so long:
    // two of the three stages of a run were right.
    {0x7A835C, 0.1f, JOG_BLEND, "jog acceleration blend"},
};
static const uint32_t kChargeFramesRva = 0x7A8354;  // int: frames of charge before the dash
static const int32_t kChargeFramesStock = 200;

// The other half of the speed target, which the run fix alone did not cover.
//
// Both movement targets are a sum of two terms, and only one of them has ever
// carried the time scale:
//
//   run   main+3B34FC   movss xmm1, [pl+0xB0]     <- the term
//                       mulss xmm1, 1.3 or 1.1     (1.1 when [0xB0] is negative)
//                       movss xmm0, [pl+0xE48]     <- the run fix detours here,
//                       addss xmm1, xmm2              scaling xmm2 (5.4 or 2.7)
//
//   dash  main+3B381A   movss xmm1, [pl+0xB0]     <- the same term
//                       movss xmm0, [timeScale]    <- the engine scales its own
//                       mulss xmm0, 6.9               base, correctly
//                       mulss xmm1, 1.3 or 1.1
//                       addss xmm1, xmm0
//
// `pl+0xB0` is dimensionless -- it holds 1.0, or 0x3F32B8C2 (0.698 rad, 40
// degrees) -- so `[0xB0] * 1.3` is a speed contribution in per-tick units and
// has to scale with the time scale exactly like the base does. Nothing scales
// it, at either site.
//
// That error is invisible at 60 fps and obvious at 120, which is why it
// survived: the dash target is `[0xB0]*1.3 + timeScale*6.9`, so with [0xB0] = 1
// it reads 8.2 per tick at 30 fps (246 units/s) and should read 2.05 at 120.
// It actually reads 1.3 + 0.25*6.9 = 3.025, and the log measured 3.030 -- a
// 48% overspeed, and the last unexplained part of "she moves faster than her
// animation". At 60 fps the same arithmetic gives 4.75 against a correct 4.1,
// and the flat-ground case (where [0xB0] contributes nothing) measured exactly
// right, which is why every earlier speed test passed.
//
// The fix scales xmm1 where it is loaded, before the 1.3/1.1 multiply. The
// branch that picks 1.3 or 1.1 tests the sign of [0xB0] and the time scale is
// positive, so it is unaffected. g_playerScale is 1.0 at 30 fps and while the
// movement fixes are muted, so these detours are exact no-ops there.
static const uint32_t kSlopeSites[][2] = {
    {0x3B34FC, 0x3B3504},  // run target
    {0x3B381A, 0x3B3822},  // dash target
};
static const uint8_t kSlopeOrig[8] = {0xF3, 0x0F, 0x10, 0x8F, 0xB0, 0x00, 0x00, 0x00};

// Airborne horizontal acceleration
//
// Found with a hardware watchpoint on pl00+0xE48 rather than by reading code,
// after three rounds of static analysis fixed the wrong subsystem. Watching the
// field while playing named two instructions as the source of essentially all
// airborne writes -- main+3B5490 and main+3B54AE, 2072 hits each in 45 seconds
// -- and the pair reads:
//
//     main+3B547C   mulss xmm0, [timeScale]        ; a *= ts
//     main+3B5484   mulss xmm0, [pl+0xE10]
//     main+3B5490   movss [pl+0xE48], xmm0         ; v += ts * a
//     main+3B54AE   movss [pl+0xE48], xmm0         ; v *= k**ts  (mode table 7A81B8)
//
// Both halves carry the time scale, so this is not the missing-scale bug the
// earlier fixes chased. It is worse: an increment of `ts*a` against a decay of
// `k**ts` has a *rate-dependent equilibrium*. Solving `v = (v + ts*a) * k**ts`
// gives `v* = ts*a*k**ts / (1 - k**ts)`, and since `1 - k**ts` is about
// `-ts*ln k` for small ts the ts cancels, leaving the per-tick speed nearly
// constant -- so the real speed goes as 1/ts.
//
// The watchpoint measured exactly that. Peak per-tick value at this site:
//
//     30 fps   -0.3961 .. 3.4955
//     120 fps   0.0038 .. 3.1571
//
// the same number per tick at four times the tick rate. With the engine's own
// k = 0.86 the equilibrium real speed comes out 184 / 383 / 781 (arbitrary
// units) at 30 / 60 / 120 fps -- note that 60 fps is already twice too fast,
// which earlier testing missed because it only ever measured ground speed and
// jump height.
//
// An acceleration takes ts^2, exactly as the jog acceleration does. One more
// factor of the time scale here gives 184 / 191 / 195 instead.
// The same block exists four times over, once per player state that steers in
// the air, and the watchpoint only ever sat in one of them. Searching for the
// shape instead of the address -- a multiply by the time scale whose result is
// added into +0xE48 within ten instructions -- finds fourteen copies in the
// binary, four of them in the player:
//
//   main+3B547C  cKamikiFree jump  v += ts*a; v *= k^ts   (table 7A81B8)
//   main+3C32F9  state main+3C2E80 identical, same 3.0 gate, same table
//   main+3C9BE0  state main+3C9940 v += ts*a; v *= k^ts   (table 7A8160)
//   main+3BE265  state main+3BDCB0 v = v*k^ts + ts*a      (table 7A8218)
//
// The last applies its decay before the increment rather than after, which
// changes nothing that matters: the equilibrium is ts*a/(1 - k^ts) either way,
// and 1 - k^ts is about -ts*ln k, so the ts cancels and the real speed goes as
// 1/ts exactly as it does in the measured copy.
//
// The other ten copies are in main+246E60, main+2488B0 and main+249A90, which
// are not player code. They are the same bug and almost certainly make those
// actors four times too fast at 120 fps, but there is no test for them yet, so
// they are listed by tools/find_tick_thresholds.py and left alone.
static const uint32_t kAirAccelSites[][2] = {
    {0x3B547C, 0x3B5484},  // jump handler -- the copy the watchpoint measured
    {0x3BE265, 0x3BE26D},  // state main+3BDCB0
    {0x3C32F9, 0x3C3301},  // state main+3C2E80
    {0x3C9BE0, 0x3C9BE8},  // state main+3C9940
};
// each site's own rip displacement, so the bytes are checked per site
static const uint8_t kAirAccelOrig[][8] = {
    {0xF3, 0x0F, 0x59, 0x05, 0xB4, 0x57, 0x7B, 0x00},
    {0xF3, 0x0F, 0x59, 0x05, 0xCB, 0xC9, 0x7A, 0x00},
    {0xF3, 0x0F, 0x59, 0x05, 0x37, 0x79, 0x7A, 0x00},
    {0xF3, 0x0F, 0x59, 0x05, 0x50, 0x10, 0x7A, 0x00},
};

// Swimming acceleration: the same `v += ts*a; v *= k^ts` block in the water
// states 0x3B (main+3C3C70) and 0x3C (main+3C43C0), with k = 0.97 from the mode
// table at 7A8160. The shape search above missed them because they load the
// time scale (`movss xmmN, [timeScale]`) and multiply by the constant after,
// instead of multiplying by it. Swimming settled at 309 units/s at 120 fps
// against 98 at 30 (a play log, 2026-10-02).
//
// Scaling the increments to ts^2 keeps +0xE48 in per-tick units, as the
// ground, the jumps and state 0x54 (the water stroke, main+3C9BE0 above) keep
// it. The water states hand the speed to and from those: the ground enters
// 0x3B (main+3ADBA0), a jump or fall enters 0x3D (main+3AE07E, main+3AE857),
// 0x3C and 0x3B enter 0x54 on a button and 0x54 returns to 0x3B, and 0x3C
// jumps out as 0x03. 0x3D has no acceleration, only decays, so it needs
// nothing. Scaling the moves instead (a build before the release) settled at the
// same speed but cut her speed to a quarter on entering the water, and made
// every switch to or from 0x54 jump by 4x.
//
// The swimming states' land probe (`3 * v + 25` ahead, main+3C4C06 and
// main+3CA012) reads v per tick here, so at 120 it reaches 27.5 units at
// swimming speed instead of 35. That is left as it is.
static const uint32_t kSwimAccelSites[][2] = {
    {0x3C401A, 0x3C4022},  // state 0x3B: + ts * 0.002
    {0x3C4048, 0x3C4050},  // state 0x3B: + ts * 0.01 (while B6B128/B6B129)
    {0x3C467D, 0x3C4685},  // state 0x3C: + ts * 0.07 (the stroke, +0xE3E)
    {0x3C47D6, 0x3C47DE},  // state 0x3C: + ts * 0.02
};
static const uint8_t kSwimAccelOrig[][8] = {
    {0xF3, 0x0F, 0x10, 0x15, 0x16, 0x6C, 0x7A, 0x00},
    {0xF3, 0x0F, 0x10, 0x05, 0xE8, 0x6B, 0x7A, 0x00},
    {0xF3, 0x0F, 0x10, 0x05, 0xB3, 0x65, 0x7A, 0x00},
    {0xF3, 0x0F, 0x10, 0x05, 0x5A, 0x64, 0x7A, 0x00},
};
// the register each site loads the time scale into
static const int kSwimAccelReg[] = {2, 0, 0, 0};

// The stick drift: the wall-bounce "pinball" (found in play, 2026-09-23, the
// sake house). When an attack hits a wall she recoils (player state 0x2B,
// main+3C20E0, then 0x2C, main+3C2430). While she recoils the stick steers
// her, and state 0x48 (main+3C70C0) does the same. Each tick:
//
//     v(+0x10E8) = v * table7A81B8[mode - 1] + |stick| * 1.7 / 1024
//     position  += RotateY(heading) * (0, 0, v)
//
// The decay reads the port's per-mode table, so the mode constants already
// make it k^ts (k = 0.86). The stick term carries no time scale at all, not
// even the one factor the airborne copies above have. v settles at
// a / (1 - k^ts) a tick, applied fps times a second: 64/s at 30 fps, 247/s at
// the port's own 60 and 973/s at 120, fifteen times stock. With the stick
// held, a recoil throws her across a small room into the opposite wall.
//
// v is a displacement per tick at the current rate, as the port stores the
// player's other velocities. The gain that keeps both its settled value and
// its rise, per second, the same at every rate is
//
//     f(ts) = ts * (1 - k^ts) / (1 - k)
//
// v settles at a*ts/(1-k) a tick, 30/ts ticks a second: 30a/(1-k), stock's.
// It rises as 1 - k^(30t), stock's curve. f(1) = 1 exactly. ts^2, as the
// airborne sites use, would settle 5% low here.
//
// Found by shape, not address (tools/find_tick_thresholds.py): a multiply by
// the 1/1024 stick constant (main+6AEFD0) stored to +0x10E8 within four
// instructions with no time-scale multiply between. There are three copies,
// all here. The fourth use of that constant (main+3BE25D) is an airborne
// copy that already has its time scale.
static const uint32_t kStickDriftSites[][2] = {
    {0x3C2358, 0x3C2360},  // state 0x2B, the wall recoil (main+3C20E0)
    {0x3C2913, 0x3C291B},  // state 0x2C, after it (main+3C2430)
    {0x3C7255, 0x3C725D},  // state 0x48 (main+3C70C0)
};
static const uint8_t kStickDriftOrig[][8] = {
    {0xF3, 0x0F, 0x59, 0x05, 0x70, 0xCC, 0x2E, 0x00},
    {0xF3, 0x0F, 0x59, 0x05, 0xB5, 0xC6, 0x2E, 0x00},
    {0xF3, 0x0F, 0x59, 0x05, 0x73, 0x7D, 0x2E, 0x00},
};
static const uint32_t kStickDriftKRva = 0x7A81BC;  // the stock k all three decay by
static float g_stickDriftK = 0.0f;                 // read and checked at install

// Per-tick speed thresholds in the jump path
//
// pl00+0xE48 is a displacement per tick, so a threshold compared against it is
// also per tick and means a different real speed at every tick rate. The
// engine's own constants are all written for 30 fps, where a full run is about
// 3.05 per tick; at 120 fps the same run is 0.76 per tick and every one of
// these comparisons lands on the other side.
//
// main+3B4149  `if (v < 3.5 && slope < 0) v += slope * 8.0`
//     An uphill penalty applied once, at takeoff. The increment is a per-tick
//     velocity and carries no time scale, so at 120 fps it is four times too
//     large: a slope of -0.1 takes 0.8 off a speed of 0.76 and the clamp just
//     below drives it to zero. She stops dead on any incline. Both the gate
//     (ts) and the increment (ts) are scaled here.
//
// main+3B41E6  `if (2.0 <= v) jump = 5.4 else jump = 4.2`
//     Picks the running jump over the standing one, with a different animation
//     and a different launch velocity into pl00+0xE14. A 30 fps run clears 2.0
//     and a 120 fps run never does, so the fast variant is unreachable above
//     30 fps. Visible in the test log as the `want` figure: 42.6 at 30 fps
//     against 34.4 at 120, a ratio of 1.24 against the 5.4/4.2 = 1.29 the two
//     branches predict.
//
// main+3B5466  `if (v < 3.0) { v += ts*a; v *= k^ts; }`
//     The airborne steering block, and the reason a jump keeps its momentum.
//     At 30 fps a run launches at 3.05, the gate is false and the block never
//     runs, so the launch speed is preserved for the whole jump. At 120 fps a
//     run launches at 0.76, the gate is true, and the block -- a leaky
//     integrator whose equilibrium is the *steering* speed, not the run speed
//     -- drags the launch speed down to it with a 0.22 s time constant. A jump
//     out of a dash loses most of its speed before the apex.
//
// The constant is scaled rather than the field, so the comparison keeps its
// exact form. 3B41E6 is the exception: its constant is also passed on to
// FUN_1804ba080 as an animation blend length, so scaling it there would change
// the animation too. That one scales the field into a scratch register instead.
static const uint32_t kAirGateSites[][2] = {
    {0x3B4141, 0x3B4149},  // movss xmm0, [3.5]  -- takeoff uphill gate
    {0x3B4178, 0x3B4180},  // mulss xmm0, [8.0]  -- takeoff uphill increment
    {0x3B5452, 0x3B545A},  // movss xmm0, [3.0]  -- airborne steering gate
    {0x3C32D1, 0x3C32D9},  // movss xmm0, [3.0]  -- the same gate in main+3C2E80
};
static const uint8_t kAirGateOrig[][8] = {
    {0xF3, 0x0F, 0x10, 0x05, 0x3F, 0x5B, 0x2C, 0x00},
    {0xF3, 0x0F, 0x59, 0x05, 0xE0, 0x0D, 0x2C, 0x00},
    {0xF3, 0x0F, 0x10, 0x05, 0xFE, 0xFA, 0x2B, 0x00},
    {0xF3, 0x0F, 0x10, 0x05, 0x7F, 0x1C, 0x2B, 0x00},
};

// `comiss xmm0, [rdi+0xE48]` -- 7 bytes, so the detour fits with two NOPs.
// xmm1 is free here: nothing reads it between this compare and the call that
// both branches reach four instructions later, and it is volatile across that
// call anyway.
static const uint32_t kJumpPickRva = 0x3B41E6;
static const uint32_t kJumpPickResume = 0x3B41ED;
static const uint8_t kJumpPickOrig[7] = {0x0F, 0x2F, 0x87, 0x48, 0x0E, 0x00, 0x00};

// The animation rate is speed / a stock-speed divisor with a floor, so halving
// the speed also halves the leg cycle. These sites load the speed before that
// divide; the detour scales the numerator back up so the rate matches 30 fps.
static const uint32_t kAnimSites[][2] = {
    {0x3B27D9, 0x3B27E1},  // walk handler (rate = speed / 1.1, floor 0.5; xmm0)
    {0x3B3275, 0x3B327D},  // jog handler  (rate = speed / 3.9)
    {0x3B35A2, 0x3B35AA},  // run handler  (rate = speed / 5.4)
    {0x3B38F7, 0x3B38FF},  // dash handler (rate = speed / 5.4)
};
static const uint8_t kAnimOrig[][8] = {
    {0xF3, 0x0F, 0x10, 0x87, 0x48, 0x0E, 0x00, 0x00},
    {0xF3, 0x0F, 0x10, 0x8F, 0x48, 0x0E, 0x00, 0x00},
    {0xF3, 0x0F, 0x10, 0x8F, 0x48, 0x0E, 0x00, 0x00},
    {0xF3, 0x0F, 0x10, 0x8F, 0x48, 0x0E, 0x00, 0x00},
};
static_assert(sizeof(kAnimSites) / sizeof(kAnimSites[0]) ==
              sizeof(kAnimOrig) / sizeof(kAnimOrig[0]), "animation sites and originals");

// ---------------------------------------------------------------------------
// Jump and wall-jump height at 60 fps
//
// Vertical motion is already integrated in real time by the player's update
// (pl00 vtable slot 8, main+3A9630):
//
//     pl00+0xE54 -= timeScale * 0.7          gravity   (main+3AB636)
//     transform.y += timeScale * pl00+0xE54  position  (main+3AB66B)
//
// Both the velocity and the acceleration carry the time scale, which makes
// that a plain Euler step with dt = timeScale: a jump reaches the same height
// at either frame rate, provided the launch velocity is left alone. The port
// does not leave it alone. The jump state (E35 = 03, handler main+3B3FF0)
// seeds its launch/charge accumulator with
//
//     pl00+0xE14 = timeScale * 5.0           main+3B4447
//
// which is the conversion the horizontal speed field +0xE48 needs -- that one
// really is a per-tick displacement -- but is wrong for a velocity the
// integrator will scale a second time. Apex height goes as v0^2, so halving
// the launch velocity leaves a quarter of the height at 60 fps. The per-tick
// charge growth just below it (main+3B4614) is a genuine per-tick increment,
// is correctly scaled, and is left alone.
//
// This is felt worst on the wall jump, which adds the impulse to the velocity
// already present (main+3B47C7, when the sub-action byte +0x1145 is 0x1E)
// rather than replacing it: applied at half strength part-way through a fall
// it barely lifts her at all, which is the long-standing "spins in place and
// gains no height" behaviour.
//
// The detour multiplies the stored value by 1/timeScale, undoing exactly the
// one multiply that should not be there.
//
// The jump's other two frame-rate faults -- the window in which holding the
// button charges that accumulator, and the window in which the jump floats by
// adding timeScale * 0.5 back to the velocity each tick -- are both the action
// timer pl00+0xE3C counted in raw ticks. They are not fixed here: they are two
// instances of a fault the whole character state machine has, and the action
// timer fix below covers them along with the other 163 sites.
//
// The same mistake -- an absolute vertical velocity assigned as
// timeScale * constant -- appears at 23 further sites in the player state
// handlers (knockback and various special moves; E35 = 09, 13, 29, 2A, 3F, 41
// and 56, plus three shared helpers). Those are not patched here: same bug
// class, but a different action each and none of them tested. See the README.
// ---------------------------------------------------------------------------

static const uint32_t kJumpSiteRva = 0x3B4447;    // movss [rdi+0xE14], xmm0
static const uint32_t kJumpResumeRva = 0x3B444F;  // movss xmm0, [timeScale]
static const uint8_t kJumpOrig[8] = {0xF3, 0x0F, 0x11, 0x87, 0x14, 0x0E, 0x00, 0x00};

// The same mistake, everywhere else it occurs. These 23 sites assign an
// absolute vertical velocity built as `timeScale * constant` -- knockback
// launches, pounces and special moves -- and the integrator scales it a second
// time, so each of them launches at half strength and a quarter of the height
// at 60 fps. The gravity steps look similar (`v = v - timeScale * 0.7`) but
// read the field first, and the generator excludes them on exactly that basis.
#include "launch_velocities.h"

// The gravity the integrator applies per time-scaled tick, used to turn a
// measured rise back into the launch velocity that produced it.
static const float kGravityPerTick = 0.7f;

static float* g_playerScale = nullptr;  // the detour multiplies the target by this
static float* g_animScale = nullptr;    // 1/timeScale while the animation fix is on
static float* g_jumpScale = nullptr;    // 1/timeScale while the jump fix is on
static float* g_gateScale = nullptr;    // timeScale for the per-tick thresholds
static float* g_gateInvScale = nullptr;  // 1/timeScale, for the one that scales the field
static float* g_driftScale = nullptr;    // f(ts) = ts(1-k^ts)/(1-k), the stick drift's gain
static volatile LONG g_jumpFixMuted = 0;  // set by the jump toggle key, for A/B testing
static bool g_speedFixInstalled = false;
static volatile LONG g_speedFixMuted = 0;  // set by the speed toggle key, for A/B testing
static bool g_jogParamsScaled = false;

// ---------------------------------------------------------------------------
// Memory within reach of main.dll
// ---------------------------------------------------------------------------
// Every stub, and every value a retargeted instruction reads, is reached from
// main.dll with a rel32, and some stubs reach another install's data the same
// way (the movement scales, the timer mask), so all of it has to sit within
// 2 GB of every byte of the image and of itself.
//
// Until 2026-09-25 each install reserved a region of its own. Windows hands
// out address space in 64 KB granules, so each took a granule, 16 bytes or
// 45 KB alike, found by probing outward from main.dll up to 1 GB. main.dll
// had always loaded high (0x7FFF...) with empty space around it. After a
// reboot on 2026-09-25 it loaded at 0x1B96C400000, relocated in among the
// heaps, where the game's own allocations were filling the free granules
// while the installs ran: after the phase steps none was left, and the decay
// factors, the shadow mode byte and the five families that need it (the world
// animations, the menus, the day clock, the integer clocks, the task waits)
// and the draw distance all stayed out.
//
// So the installs now share chunks, carved into page-aligned blocks: the
// first chunk of kNearChunk is reserved as soon as main.dll is known (from
// the loader's notification when it maps, before any of its code has run),
// others only if that fills, each within kNearReach of the whole image and of
// the chunks before it. A chunk keeps a granule clear of the image, so no
// block's first 64 KB overlaps main.dll (the offline verifiers map a pool's
// 64 KB in Unicorn next to the image).
static const size_t kNearPage = 4096;
static const size_t kNearChunk = 1u << 20;         // the first chunk; the installs take ~250 KB
static const size_t kNearChunkMax = 4u << 20;      // the tracer's 1.8 MB pool fits in one
static const uint64_t kNearReach = 0x7C000000ull;  // 2 GB less 64 MB of slack

struct NearChunk {
    uint8_t* base;
    size_t pages;
    uint64_t used[kNearChunkMax / kNearPage / 64];  // one bit per page
};
struct NearBlock {
    uint8_t* p;
    size_t pages;
};

static SRWLOCK g_nearLock = SRWLOCK_INIT;
static NearChunk g_nearChunks[32];
static int g_nearChunkCount = 0;
static NearBlock g_nearBlocks[128];
static int g_nearBlockCount = 0;
static const char* g_nearFirstWhen = nullptr;  // how the first chunk was found
static const uint8_t* g_nearFirstFor = nullptr;  // and the image it was reserved for
static volatile LONG g_nearFailLogged = 0;
static bool g_nearTestOld = false;  // OkamiCaveSelfTest's break: the old one-region-per-call

static uint64_t nearGranule() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
}

// The image's SizeOfImage from its PE header, 64 MB when it has none.
static size_t nearImageSpan(const uint8_t* base) {
    auto dos = (const IMAGE_DOS_HEADER*)base;
    if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && dos->e_lfanew < 0x1000) {
        auto nt = (const IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
        if (nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.SizeOfImage) {
            return nt->OptionalHeader.SizeOfImage;
        }
    }
    return 64u << 20;
}

// Where a chunk may start and end so that a rel32 from any byte of the image
// reaches all of it and it reaches any byte of the image.
static void nearWindow(const uint8_t* base, size_t span, uint64_t* lo, uint64_t* hi) {
    uint64_t b = (uint64_t)base;
    *lo = b + span > kNearReach + 0x10000 ? b + span - kNearReach : 0x10000;
    *hi = b + kNearReach < 0x7FFFFFFE0000ull ? b + kNearReach : 0x7FFFFFFE0000ull;
}

// [c, c + size) against the window and against every chunk already held for
// this image (a self-test that maps main.dll again elsewhere leaves chunks no
// stub of the new mapping uses).
static bool nearFits(uint64_t c, uint64_t size, uint64_t lo, uint64_t hi) {
    if (c < lo || c + size > hi) {
        return false;
    }
    for (int i = 0; i < g_nearChunkCount; i++) {
        uint64_t b = (uint64_t)g_nearChunks[i].base;
        uint64_t e = b + g_nearChunks[i].pages * kNearPage;
        if (b < lo || e > hi) {
            continue;
        }
        uint64_t top = c + size > e ? c + size : e;
        uint64_t bottom = c < b ? c : b;
        if (top - bottom > kNearReach) {
            return false;
        }
    }
    return true;
}

// Reserves a chunk of `want` bytes (or the largest free run down to `least`)
// as near the image as the free space allows. Called with g_nearLock held;
// uses nothing but VirtualQuery and VirtualAlloc, so the loader's notification
// may call it.
static NearChunk* nearAddChunk(const uint8_t* base, size_t span, size_t want, size_t least) {
    if (g_nearChunkCount >= (int)(sizeof(g_nearChunks) / sizeof(g_nearChunks[0]))) {
        return nullptr;
    }
    uint64_t gran = nearGranule();
    want = (want + gran - 1) & ~(gran - 1);
    least = (least + gran - 1) & ~(gran - 1);
    if (want > kNearChunkMax) {
        want = kNearChunkMax;
    }
    if (least > want) {
        return nullptr;
    }
    uint64_t b = (uint64_t)base, e = b + span;
    uint64_t lo, hi;
    nearWindow(base, span, &lo, &hi);
    for (int attempt = 0; attempt < 4; attempt++) {
        uint64_t bestAt = 0, bestDist = ~0ull, bestSize = 0;
        MEMORY_BASIC_INFORMATION mbi;
        for (uint64_t a = lo & ~(gran - 1); a < hi && VirtualQuery((void*)a, &mbi, sizeof(mbi));
             a = (uint64_t)mbi.BaseAddress + mbi.RegionSize) {
            if (mbi.State != MEM_FREE) {
                continue;
            }
            uint64_t rb = (uint64_t)mbi.BaseAddress, re = rb + mbi.RegionSize;
            // the part within reach, a granule clear of the image on either side
            rb = rb > lo ? rb : lo;
            re = re < hi ? re : hi;
            if (re > b - gran && re <= b) re = b - gran;
            if (rb < e + gran && rb >= e) rb = e + gran;
            rb = (rb + gran - 1) & ~(gran - 1);
            re &= ~(gran - 1);
            if (re <= rb || re - rb < least) {
                continue;
            }
            uint64_t size = re - rb < want ? re - rb : want;
            // the end nearest the image
            uint64_t c = re <= b ? re - size : rb;
            uint64_t dist = c < b ? b - c : c - e;
            if (!nearFits(c, size, lo, hi)) {
                continue;
            }
            // a full-size chunk anywhere beats a short one; then the nearest
            if (size > bestSize || (size == bestSize && dist < bestDist)) {
                bestAt = c, bestDist = dist, bestSize = size;
            }
        }
        if (!bestSize) {
            return nullptr;
        }
        void* p = VirtualAlloc((void*)bestAt, (size_t)bestSize, MEM_COMMIT | MEM_RESERVE,
                               PAGE_EXECUTE_READWRITE);
        if (p) {
            NearChunk* ch = &g_nearChunks[g_nearChunkCount++];
            ch->base = (uint8_t*)p;
            ch->pages = (size_t)bestSize / kNearPage;
            memset(ch->used, 0, sizeof(ch->used));
            return ch;
        }
        // taken between the query and the reservation: look again
    }
    return nullptr;
}

// A run of `pages` free pages in a chunk the image reaches; marks and zeroes
// it. Called with g_nearLock held.
static uint8_t* nearTake(const uint8_t* base, size_t span, size_t pages) {
    if (g_nearBlockCount >= (int)(sizeof(g_nearBlocks) / sizeof(g_nearBlocks[0]))) {
        return nullptr;
    }
    uint64_t lo, hi;
    nearWindow(base, span, &lo, &hi);
    for (int k = 0; k < g_nearChunkCount; k++) {
        NearChunk& ch = g_nearChunks[k];
        uint64_t c = (uint64_t)ch.base;
        if (c < lo || c + ch.pages * kNearPage > hi) {
            continue;
        }
        size_t run = 0;
        for (size_t i = 0; i < ch.pages; i++) {
            bool used = (ch.used[i / 64] >> (i % 64)) & 1;
            run = used ? 0 : run + 1;
            if (run == pages) {
                size_t first = i + 1 - pages;
                for (size_t j = first; j <= i; j++) ch.used[j / 64] |= 1ull << (j % 64);
                uint8_t* p = ch.base + first * kNearPage;
                memset(p, 0, pages * kNearPage);  // as VirtualAlloc would hand it out
                g_nearBlocks[g_nearBlockCount++] = {p, pages};
                return p;
            }
        }
    }
    return nullptr;
}

// Reserves the first chunk for the image at `base`, once; `when` says how it
// was found, for the log. Safe from DllMain and from the loader's notification.
static void nearPrime(const uint8_t* base, size_t span, const char* when) {
    AcquireSRWLockExclusive(&g_nearLock);
    if (!g_nearChunkCount && nearAddChunk(base, span, kNearChunk, kNearPage)) {
        g_nearFirstWhen = when;
        g_nearFirstFor = base;
    }
    ReleaseSRWLockExclusive(&g_nearLock);
}

// Once, when a block could not be found: what the free space within reach
// looked like, for the next session's reading.
static void nearLogFailure(const uint8_t* base, size_t span, size_t size) {
    if (InterlockedExchange(&g_nearFailLogged, 1)) {
        return;
    }
    uint64_t gran = nearGranule(), lo, hi;
    nearWindow(base, span, &lo, &hi);
    uint64_t b = (uint64_t)base, freeGran = 0, regions = 0, bigSize = 0, bigAt = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uint64_t a = lo & ~(gran - 1); a < hi && VirtualQuery((void*)a, &mbi, sizeof(mbi));
         a = (uint64_t)mbi.BaseAddress + mbi.RegionSize) {
        if (mbi.State != MEM_FREE) {
            continue;
        }
        uint64_t rb = (uint64_t)mbi.BaseAddress > lo ? (uint64_t)mbi.BaseAddress : lo;
        uint64_t re = (uint64_t)mbi.BaseAddress + mbi.RegionSize;
        re = re < hi ? re : hi;
        rb = (rb + gran - 1) & ~(gran - 1);
        re &= ~(gran - 1);
        if (re > rb) {
            regions++;
            freeGran += (re - rb) / gran;
            if (re - rb > bigSize) bigSize = re - rb, bigAt = rb;
        }
    }
    size_t usedPages = 0, pages = 0;
    for (int k = 0; k < g_nearChunkCount; k++) pages += g_nearChunks[k].pages;
    for (int i = 0; i < g_nearBlockCount; i++) usedPages += g_nearBlocks[i].pages;
    logf("caves: no room for %zu bytes within reach of main.dll (main%+lld MB .. main%+lld MB): "
         "%llu free granules in %llu regions, the largest %llu KB at main%+lld MB; "
         "held %d chunk(s), %zu of %zu KB used",
         size, ((long long)lo - (long long)b) >> 20, ((long long)hi - (long long)b) >> 20,
         (unsigned long long)freeGran, (unsigned long long)regions,
         (unsigned long long)(bigSize >> 10), ((long long)bigAt - (long long)b) >> 20,
         g_nearChunkCount, usedPages * kNearPage / 1024, pages * kNearPage / 1024);
}

// Page-aligned, zeroed, executable memory that a rel32 from anywhere in the
// image at `nearTo` reaches, and that reaches every other block.
static uint8_t* allocNear(uint8_t* nearTo, size_t size) {
    size_t pages = size ? (size + kNearPage - 1) / kNearPage : 1;
    if (pages * kNearPage > kNearChunkMax) {
        logf("caves: %zu bytes asked, more than a chunk holds", size);
        return nullptr;
    }
    size_t span = nearImageSpan(nearTo);
    AcquireSRWLockExclusive(&g_nearLock);
    uint8_t* p = nullptr;
    if (g_nearTestOld) {
        // verify_cave_pressure --break old: a region of its own per call, as
        // before 2026-09-25
        if (NearChunk* ch = nearAddChunk(nearTo, span, pages * kNearPage, pages * kNearPage)) {
            p = ch->base;
            for (size_t j = 0; j < pages; j++) ch->used[j / 64] |= 1ull << (j % 64);
            g_nearBlocks[g_nearBlockCount++] = {p, pages};
        }
    } else {
        p = nearTake(nearTo, span, pages);
    }
    if (!p && !g_nearTestOld) {
        size_t want = g_nearChunkCount ? kNearChunk / 4 : kNearChunk;
        if (want < pages * kNearPage) {
            want = pages * kNearPage;
        }
        if (nearAddChunk(nearTo, span, want, pages * kNearPage)) {
            if (!g_nearFirstWhen) {
                g_nearFirstWhen = "at the first install";
                g_nearFirstFor = nearTo;
            }
            p = nearTake(nearTo, span, pages);
        }
    }
    ReleaseSRWLockExclusive(&g_nearLock);
    if (!p) {
        nearLogFailure(nearTo, span, size);
    }
    return p;
}

// Returns a block to its chunk (its pages are zeroed when next handed out);
// anything allocNear did not hand out is released as a region of its own.
static void freeNear(void* p) {
    if (!p) {
        return;
    }
    bool mine = false;
    AcquireSRWLockExclusive(&g_nearLock);
    for (int i = 0; i < g_nearBlockCount && !mine; i++) {
        if (g_nearBlocks[i].p != p) {
            continue;
        }
        for (int k = 0; k < g_nearChunkCount; k++) {
            NearChunk& ch = g_nearChunks[k];
            if ((uint8_t*)p >= ch.base && (uint8_t*)p < ch.base + ch.pages * kNearPage) {
                size_t first = (size_t)((uint8_t*)p - ch.base) / kNearPage;
                for (size_t j = first; j < first + g_nearBlocks[i].pages; j++) {
                    ch.used[j / 64] &= ~(1ull << (j % 64));
                }
            }
        }
        g_nearBlocks[i] = g_nearBlocks[--g_nearBlockCount];
        mine = true;
    }
    ReleaseSRWLockExclusive(&g_nearLock);
    if (!mine) {
        VirtualFree(p, 0, MEM_RELEASE);
    }
}

// For the log: where the chunks are and how much of them the installs took.
static void nearLogPool(const char* when) {
    AcquireSRWLockShared(&g_nearLock);
    const uint8_t* main = g_nearFirstFor;
    size_t usedPages = 0, pages = 0;
    for (int k = 0; k < g_nearChunkCount; k++) pages += g_nearChunks[k].pages;
    for (int i = 0; i < g_nearBlockCount; i++) usedPages += g_nearBlocks[i].pages;
    char where[160] = "";
    size_t u = 0;
    for (int k = 0; k < g_nearChunkCount && u < sizeof(where); k++) {
        long long d = (long long)(uint64_t)g_nearChunks[k].base - (long long)(uint64_t)main;
        u += (size_t)snprintf(where + u, sizeof(where) - u, "%s%zu KB at main%s0x%llX",
                              k ? ", " : "", g_nearChunks[k].pages * kNearPage / 1024,
                              d < 0 ? "-" : "+", (unsigned long long)(d < 0 ? -d : d));
    }
    int chunks = g_nearChunkCount, blocks = g_nearBlockCount;
    const char* first = g_nearFirstWhen;
    ReleaseSRWLockShared(&g_nearLock);
    if (!chunks) {
        logf("caves (%s): none reserved yet", when);
        return;
    }
    logf("caves (%s): %s (the first reserved %s); %zu of %zu KB used in %d block(s)", when, where,
         first ? first : "?", usedPages * kNearPage / 1024, pages * kNearPage / 1024, blocks);
}

// The loader's DLL notifications (LdrRegisterDllNotification in ntdll,
// documented with LdrDllNotification), declared here rather than through
// winternl.h. The loader calls back when a DLL has been mapped, before its
// initializers run.
struct LdrName {
    USHORT len, max;
    PWSTR buf;
};
struct LdrDllData {
    ULONG flags;
    const LdrName* fullName;
    const LdrName* baseName;
    void* base;
    ULONG size;
};
typedef VOID(CALLBACK* LdrDllNotifyFn)(ULONG reason, const LdrDllData* data, void* ctx);
typedef LONG(NTAPI* LdrRegisterDllNotificationFn)(ULONG, LdrDllNotifyFn, void*, void**);
typedef LONG(NTAPI* LdrUnregisterDllNotificationFn)(void*);
static void* g_ldrCookie = nullptr;
static const char kNearWhenMapped[] = "when main.dll mapped, before its code ran";

static volatile LONG g_ldrCalls = 0;  // for the self-test: notifications seen
static wchar_t g_ldrLast[32];         // and the last one's name

static void kernelPoolMapped(uint8_t* base);  // pop_in_runtime.h: flower_kernel's default heap

static bool ldrNameIs(const LdrName* name, const wchar_t* want, size_t n) {
    if (!name || !name->buf || name->len != n * 2) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        wchar_t c = name->buf[i];
        if ((c >= L'A' && c <= L'Z' ? c + 32 : c) != want[i]) {
            return false;
        }
    }
    return true;
}

static VOID CALLBACK onDllNotification(ULONG reason, const LdrDllData* d, void*) {
    InterlockedIncrement(&g_ldrCalls);
    if (d && d->baseName && d->baseName->buf) {
        size_t n = d->baseName->len / 2 < 31 ? d->baseName->len / 2 : 31;
        memcpy(g_ldrLast, d->baseName->buf, n * 2);
        g_ldrLast[n] = 0;
    }
    if (reason != 1 || !d) {
        return;  // 1: loaded
    }
    if (ldrNameIs(d->baseName, L"main.dll", 8)) {
        nearPrime((const uint8_t*)d->base, d->size, kNearWhenMapped);
    } else if (ldrNameIs(d->baseName, L"flower_kernel.dll", 17)) {
        kernelPoolMapped((uint8_t*)d->base);
    }
}

// From DllMain: the caves' first chunk now if main.dll is already mapped (we
// are loaded while its imports are), else when the loader maps it. Only
// VirtualQuery, VirtualAlloc and ntdll here, all safe under the loader lock.
static void primeNearPool() {
    if (HMODULE m = GetModuleHandleA("main.dll")) {
        nearPrime((const uint8_t*)m, nearImageSpan((const uint8_t*)m),
                  "in DllMain, main.dll already mapped");
        return;
    }
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    auto reg = nt ? (LdrRegisterDllNotificationFn)(void*)GetProcAddress(
                        nt, "LdrRegisterDllNotification")
                  : nullptr;
    if (!reg || reg(0, onDllNotification, nullptr, &g_ldrCookie) != 0) {
        g_ldrCookie = nullptr;
    }
}

static void unprimeNearPool() {
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    auto unreg = nt ? (LdrUnregisterDllNotificationFn)(void*)GetProcAddress(
                          nt, "LdrUnregisterDllNotification")
                    : nullptr;
    if (g_ldrCookie && unreg) {
        unreg(g_ldrCookie);
    }
    g_ldrCookie = nullptr;
}

// ---------------------------------------------------------------------------
// Offline self-test of the above, driven by tools/verify_cave_pressure.py.
// ---------------------------------------------------------------------------
static void nearResetForTest() {
    AcquireSRWLockExclusive(&g_nearLock);
    for (int k = 0; k < g_nearChunkCount; k++) VirtualFree(g_nearChunks[k].base, 0, MEM_RELEASE);
    g_nearChunkCount = 0;
    g_nearBlockCount = 0;
    g_nearFirstWhen = nullptr;
    g_nearFirstFor = nullptr;
    g_nearFailLogged = 0;
    ReleaseSRWLockExclusive(&g_nearLock);
}


// Fault injection for the offline self-tests of the grouped installs
// (OkamiInstallFailSelfTest): writeProtected call number g_writeFailAt,
// counted from 0 since g_writeCount was last reset, fails, and with
// g_writeFailRest so does every call after it -- a rollback that cannot put
// the bytes back. -1 in the game, where this costs one compare.
static int g_writeFailAt = -1;
static bool g_writeFailRest = false;
static int g_writeCount = 0;
static bool g_faultLoop = false;  // inside an offline self-test's fault-injection loop

static bool writeProtected(void* dst, const void* src, size_t n) {
    DWORD old;
    if (g_writeFailAt >= 0) {
        int k = g_writeCount++;
        if (k == g_writeFailAt || (g_writeFailRest && k > g_writeFailAt)) {
            return false;
        }
    }
    if (g_writeFailAt >= 0 || g_faultLoop) {
        // Offline only: the fault-injection loops fail an install at each of its
        // writes in turn and put every site back before the next, so they write
        // the same sites of a main.dll nothing runs (DONT_RESOLVE_DLL_REFERENCES)
        // over and over: ~2.7 million writes to the world self-test's 948
        // sites, two protection changes each, 20 s of every world verifier run
        // (2026-09-25). A region is made writable once and left so.
        static uint8_t* rwLo[16];
        static uint8_t* rwHi[16];
        static int rwN = 0;
        uint8_t* d = (uint8_t*)dst;
        bool known = false;
        for (int i = 0; i < rwN && !known; i++) known = d >= rwLo[i] && d + n <= rwHi[i];
        MEMORY_BASIC_INFORMATION mbi;
        if (!known && rwN < 16 && VirtualQuery(dst, &mbi, sizeof(mbi)) &&
            d + n <= (uint8_t*)mbi.BaseAddress + mbi.RegionSize &&
            VirtualProtect(mbi.BaseAddress, mbi.RegionSize, PAGE_EXECUTE_READWRITE, &old)) {
            rwLo[rwN] = (uint8_t*)mbi.BaseAddress;
            rwHi[rwN] = rwLo[rwN] + mbi.RegionSize;
            rwN++;
            known = true;
        }
        if (known) {
            memcpy(dst, src, n);
            FlushInstructionCache(GetCurrentProcess(), dst, n);
            return true;
        }
    }
    if (!VirtualProtect(dst, n, PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    memcpy(dst, src, n);
    VirtualProtect(dst, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), dst, n);
    return true;
}

// One write of a group that has to go in whole (writeGroup).
struct GroupWrite {
    uint8_t* dst;
    const void* bytes;  // what goes in
    const void* orig;   // what was there
    size_t len;
};

// Write a group in order, or leave the code as it was: after a failed write,
// put back the ones already made, newest first. Returns how many stay in:
// n when every write went in, 0 when one failed and the rest were all put
// back. Anything between means a write could not be undone either. The undo
// stops there, so what stays is always a prefix, the first `ret` writes; each
// installer orders its group so that any prefix of it can be made harmless,
// and says how. Called with the other threads suspended: no allocation,
// locking or logging.
static int writeGroup(const GroupWrite* w, int n) {
    for (int i = 0; i < n; i++) {
        if (writeProtected(w[i].dst, w[i].bytes, w[i].len)) {
            continue;
        }
        while (i > 0 && writeProtected(w[i - 1].dst, w[i - 1].orig, w[i - 1].len)) {
            i--;
        }
        return i;
    }
    return n;
}

// The process's other threads, suspended while code they may be running is
// rewritten. Nothing between suspendOthers and resumeOthers may allocate, lock
// or log: a suspended thread can hold the heap lock or the log lock.
// SuspendThread only asks; GetThreadContext waits for the suspension to take
// effect, so every thread's stopping point is read here, into g_susRip.
static HANDLE g_susThreads[2048];
static DWORD g_susTid[std::size(g_susThreads)];
static DWORD64 g_susRip[std::size(g_susThreads)];
static int g_susCount = 0;

struct SuspendFailure {
    const char* stage;
    DWORD tid, error;
};

// Record the first error before cleanup can change GetLastError. Even on
// failure the caller must resumeOthers() before logging or trying again.
static bool suspendOthers(SuspendFailure* failure = nullptr) {
    g_susCount = 0;
    if (g_faultLoop) {
        // Offline: nothing in a self-test's process runs main.dll, and a
        // snapshot of every thread on the machine for each of the ~1 900
        // installs of the world fault loop was 70 s a run (2026-09-25). The
        // install before the loop still suspends for real.
        return true;
    }
    bool all = true;
    auto fail = [&](const char* stage, DWORD tid, DWORD error) {
        if (all && failure) {
            *failure = {stage, tid, error};
        }
        all = false;
    };
    DWORD pid = GetCurrentProcessId(), me = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        fail("CreateToolhelp32Snapshot", 0, GetLastError());
        return false;
    }
    THREADENTRY32 te = {};
    for (bool first = true;; first = false) {
        te.dwSize = sizeof(te);
        if (!(first ? Thread32First(snap, &te) : Thread32Next(snap, &te))) {
            DWORD error = GetLastError();
            if (first || error != ERROR_NO_MORE_FILES) {
                fail(first ? "Thread32First" : "Thread32Next", 0, error);
            }
            break;
        }
        if (te.dwSize < offsetof(THREADENTRY32, th32OwnerProcessID) + sizeof(te.th32OwnerProcessID)) {
            fail("short THREADENTRY32", 0, ERROR_INVALID_DATA);
            break;
        }
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) {
            continue;
        }
        if (g_susCount >= (int)(sizeof(g_susThreads) / sizeof(g_susThreads[0]))) {
            fail("thread capacity", te.th32ThreadID, ERROR_INSUFFICIENT_BUFFER);
            break;
        }
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
        if (!h) {
            fail("OpenThread", te.th32ThreadID, GetLastError());
            continue;
        }
        if (SuspendThread(h) == (DWORD)-1) {
            fail("SuspendThread", te.th32ThreadID, GetLastError());
            CloseHandle(h);
            continue;
        }
        g_susTid[g_susCount] = te.th32ThreadID;
        g_susThreads[g_susCount++] = h;
    }
    CloseHandle(snap);
    for (int i = 0; i < g_susCount; i++) {
        CONTEXT c;
        memset(&c, 0, sizeof(c));
        c.ContextFlags = CONTEXT_CONTROL;
        if (!GetThreadContext(g_susThreads[i], &c)) {
            fail("GetThreadContext", g_susTid[i], GetLastError());
            c.Rip = 0;
        } else if (!c.Rip) {
            fail("zero RIP", g_susTid[i], ERROR_INVALID_DATA);
        }
        g_susRip[i] = c.Rip;
    }
    return all;
}

static void resumeOthers() {
    for (int i = 0; i < g_susCount; i++) {
        ResumeThread(g_susThreads[i]);
        CloseHandle(g_susThreads[i]);
    }
    g_susCount = 0;
}

// ---------------------------------------------------------------------------
// Shadow mode byte
//
// The mode byte is the stock game's own record of its tick rate: 2 in gameplay
// (30 Hz), 1 inside the options pages, the memory-card screens, the pause menu
// and the title (60 Hz). The fast modes pin it to 1, because every consumer
// reads it as "the engine ticks at 60 or more", and that throws the record
// away. The animation work needs it back: at 120 fps the right slowdown is 4x
// in gameplay but 2x in those menus.
//
// So the instructions that *maintain* the byte are pointed at a private shadow
// byte instead: the writes of a constant, the restores of a saved value, and
// the reads that save it for those restores. Each one changes in its rip
// displacement alone. The instructions that *consume* the byte keep reading the
// real, pinned one. The shadow then holds what the stock game's byte would hold,
// and in the game only the saves read it.
//
// One writer names no address: flower_startup's memset of the frame block
// zeroes the real byte. The instructions at its return point are moved into a
// stub that writes the same 0 to the shadow and puts the pinned 1 back in the
// real byte. The retargeted writer that follows used to be what restored it,
// and some consumers divide by the mode. The memset only runs at engine start
// (flower_startup(false); flower_tick's reset path passes true and skips it),
// which normally comes before this install, so the stub is for an install
// that wins that race. The log says if it ever runs.
//
// This replaces rewriting the `mov byte [mode], 2` immediates to 1, which stays
// as the fallback when the table does not match this main.dll. In 30 fps mode
// the original bytes go back and the real byte takes the shadow's value, so the
// stock game is exact. Both directions switch with the game's other threads
// suspended.
//
// src/shadow_mode.h is generated by tools/gen_shadow_mode.py.
// tools/verify_shadow_mode.py runs this install through
// OkamiShadowModeSelfTest and emulates the bytes it leaves against the
// originals.
// ---------------------------------------------------------------------------

#include "shadow_mode.h"

static constexpr int kShSites = (int)(sizeof(kShadowModeSites) / sizeof(kShadowModeSites[0]));
static constexpr int kShWindows =
    (int)(sizeof(kShadowModeZeroWindows) / sizeof(kShadowModeZeroWindows[0]));
// the cave: the shadow byte at the start and a byte each stub sets when it runs
// (the watcher logs and clears it), the stubs in the other half of the page, so
// writing either byte never touches a cache line that holds code
static constexpr size_t kShCaveSize = 4096;
static constexpr size_t kShStubOff = 2048;
static constexpr size_t kShStubSize = 64;

static uint8_t* g_shCave = nullptr;
static volatile uint8_t* g_shadowMode = nullptr;  // the stock game's mode byte
static uint8_t g_shSiteBytes[kShSites][16];       // each site, retargeted
static uint8_t g_shWindowBytes[kShWindows][16];   // each window: jmp stub, int3 fill
static bool g_shadowOk = false;                   // installed, switchable
static bool g_shadowOn = false;                   // the game runs the retargeted bytes

// rel32 from `next` (the end of the instruction) to `target`, if it reaches
static bool putRel32(const uint8_t* next, const void* target, uint8_t* field) {
    int64_t rel = (int64_t)(const uint8_t*)target - (int64_t)next;
    if (rel != (int32_t)rel) {
        return false;
    }
    int32_t r = (int32_t)rel;
    memcpy(field, &r, 4);
    return true;
}

// Checks every site, builds the stubs and the retargeted bytes. Writes nothing
// in main.dll: applyShadowMode does that.
static bool installShadowMode() {
    uint8_t* main = g_eng.main;
    if (!main || g_eng.modeByte != main + kShadowModeByteRva) {
        logf("shadow mode: the mode byte is not at main+%X in this build; keeping the"
             " immediate rewrite", kShadowModeByteRva);
        return false;
    }
    int bad = 0;
    for (int i = 0; i < kShSites; i++) {
        const ShadowModeSite& s = kShadowModeSites[i];
        bad += memcmp(main + s.rva, s.orig, s.len) != 0;
    }
    for (int i = 0; i < kShWindows; i++) {
        const ShadowModeZeroWindow& w = kShadowModeZeroWindows[i];
        bad += memcmp(main + w.rva, w.orig, w.len) != 0;
    }
    if (bad) {
        logf("shadow mode: %d of %d sites do not hold the bytes of main.dll sha1 %s; nothing"
             " retargeted, keeping the immediate rewrite", bad, kShSites + kShWindows,
             SHADOW_MODE_MAIN_SHA1);
        return false;
    }
    uint8_t* cave = allocNear(main, kShCaveSize);
    if (!cave) {
        logf("shadow mode: no cave near main.dll; keeping the immediate rewrite");
        return false;
    }
    cave[0] = *(volatile uint8_t*)g_eng.modeByte;
    bool ok = true;
    for (int i = 0; i < kShSites; i++) {
        const ShadowModeSite& s = kShadowModeSites[i];
        memcpy(g_shSiteBytes[i], s.orig, s.len);
        ok &= putRel32(main + s.rva + s.len, cave, g_shSiteBytes[i] + s.dispOff);
    }
    for (int i = 0; i < kShWindows; i++) {
        const ShadowModeZeroWindow& w = kShadowModeZeroWindows[i];
        uint8_t* site = main + w.rva;
        uint8_t* stub = cave + kShStubOff + (size_t)i * kShStubSize;
        uint8_t* q = stub;
        // mov byte [rip+shadow], 0 -- what the memset just wrote to the real byte
        q[0] = 0xC6;
        q[1] = 0x05;
        ok &= putRel32(q + 7, cave, q + 2);
        q[6] = 0x00;
        q += 7;
        // mov byte [rip+mode], 1 -- the real byte stays pinned
        q[0] = 0xC6;
        q[1] = 0x05;
        ok &= putRel32(q + 7, g_eng.modeByte, q + 2);
        q[6] = 0x01;
        q += 7;
        // mov byte [rip+ran], 1 -- for the log (a mov: the flags stay the game's)
        q[0] = 0xC6;
        q[1] = 0x05;
        ok &= putRel32(q + 7, cave + 1, q + 2);
        q[6] = 0x01;
        q += 7;
        // the window's instructions, their rip operands aimed where they were
        memcpy(q, w.orig, w.len);
        for (int f = 0; f < w.nFix; f++) {
            int32_t d;
            memcpy(&d, w.orig + w.fix[f][0], 4);
            ok &= putRel32(q + w.fix[f][1], site + w.fix[f][1] + d, q + w.fix[f][0]);
        }
        q += w.len;
        // jmp back
        q[0] = 0xE9;
        ok &= putRel32(q + 5, site + w.len, q + 1);
        memset(g_shWindowBytes[i], 0xCC, sizeof(g_shWindowBytes[i]));
        g_shWindowBytes[i][0] = 0xE9;
        ok &= putRel32(site + 5, stub, g_shWindowBytes[i] + 1);
    }
    FlushInstructionCache(GetCurrentProcess(), cave, kShCaveSize);
    if (!ok) {
        logf("shadow mode: the cave at %p is out of rel32 reach of main.dll; keeping the"
             " immediate rewrite", (void*)cave);
        return false;
    }
    g_shCave = cave;
    g_shadowMode = cave;
    g_shadowOk = true;
    logf("shadow mode: %d instructions and %d memset return point(s) ready, shadow byte at %p",
         kShSites, kShWindows, (void*)cave);
    return true;
}

// Point the maintaining instructions at the shadow (on) or give them back the
// real byte (off), and hand the context over in the same instant. Going on,
// the shadow takes the real byte's value and the real byte is pinned to 1;
// going off, the real byte takes the shadow's value. The other threads are
// suspended throughout, so no instruction runs half-written and no game write
// falls between the copy and the switch. Returns false if nothing changed.
static bool applyShadowMode(bool on) {
    if (!g_shadowOk) {
        return false;
    }
    if (on == g_shadowOn) {
        return true;
    }
    uint8_t* main = g_eng.main;
    volatile uint8_t* real = g_eng.modeByte;
    bool pauseFail = false;
    SuspendFailure lastFailure{};
    for (int attempt = 0; attempt < 200; attempt++) {
        SuspendFailure failure{};
        if (!suspendOthers(&failure)) {
            resumeOthers();
            pauseFail = true;
            lastFailure = failure;
            Sleep(1);
            continue;
        }
        pauseFail = false;
        // A thread stopped past the first instruction of a window would resume
        // in the middle of the jump. Only possible going on: once the jump is
        // in, the int3 fill after it is never reached.
        bool inside = false;
        for (int t = 0; on && t < g_susCount; t++) {
            for (int i = 0; i < kShWindows; i++) {
                const uint8_t* w = main + kShadowModeZeroWindows[i].rva;
                if (g_susRip[t] > (DWORD64)w &&
                    g_susRip[t] < (DWORD64)(w + kShadowModeZeroWindows[i].len)) {
                    inside = true;
                }
            }
        }
        if (inside) {
            resumeOthers();
            Sleep(1);
            continue;
        }
        int failed = 0;
        if (on) {
            *g_shadowMode = *real;
        }
        for (int i = 0; i < kShSites; i++) {
            const ShadowModeSite& s = kShadowModeSites[i];
            failed += !writeProtected(main + s.rva, on ? g_shSiteBytes[i] : s.orig, s.len);
        }
        for (int i = 0; i < kShWindows; i++) {
            const ShadowModeZeroWindow& w = kShadowModeZeroWindows[i];
            failed += !writeProtected(main + w.rva, on ? g_shWindowBytes[i] : w.orig, w.len);
        }
        *real = on ? (uint8_t)1 : *g_shadowMode;
        resumeOthers();
        g_shadowOn = on;
        if (failed) {
            logf("shadow mode: %d of %d sites could not be written switching %s", failed,
                 kShSites + kShWindows, on ? "on" : "off");
        }
        return true;
    }
    if (pauseFail) {
        logf("shadow mode: %s (tid %lu, error %lu); not switched %s", lastFailure.stage,
             lastFailure.tid, lastFailure.error, on ? "on" : "off");
    } else {
        logf("shadow mode: a thread stayed inside a memset return window; not switched on");
    }
    return false;
}

// Offline self-test, driven by tools/verify_shadow_mode.py without the game:
// maps main.dll into the calling process (DONT_RESOLVE_DLL_REFERENCES: no
// DllMain, no imports, nothing of the game runs), finds the mode byte the way
// the game path does, installs, and switches on, off and on again, writing the
// bytes each step leaves so the script can emulate them against the originals.
// Returns 0 on success; failures are also written to report.txt.
extern "C" __declspec(dllexport) int OkamiShadowModeSelfTest(const char* mainPath,
                                                             const char* outDir) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    int fails = 0;
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    uint8_t* tick = m ? (uint8_t*)GetProcAddress(m, "?flower_tick@@YA_NXZ") : nullptr;
    g_eng.main = (uint8_t*)m;
    if (!tick || !resolveFrameConfig(tick) || !installShadowMode()) {
        fprintf(rep, "FAIL load, resolve or install (see okami_hackfix.log)\n");
        fclose(rep);
        return 1;
    }
    volatile uint8_t* real = g_eng.modeByte;
    fprintf(rep, "main %p\nmode %p\nshadow %p\n", (void*)m, (void*)real, (void*)g_shadowMode);
    for (int i = 0; i < kShWindows; i++) {
        fprintf(rep, "stub %X %p\n", kShadowModeZeroWindows[i].rva,
                (void*)(g_shCave + kShStubOff + (size_t)i * kShStubSize));
    }
    // every site's bytes, then every window's, as main.dll holds them now
    auto dump = [&](const char* name) {
        snprintf(path, sizeof(path), "%s\\%s", outDir, name);
        if (FILE* f = fopen(path, "wb")) {
            for (int i = 0; i < kShSites; i++) {
                fwrite(g_eng.main + kShadowModeSites[i].rva, 1, kShadowModeSites[i].len, f);
            }
            for (int i = 0; i < kShWindows; i++) {
                fwrite(g_eng.main + kShadowModeZeroWindows[i].rva, 1,
                       kShadowModeZeroWindows[i].len, f);
            }
            fclose(f);
        }
    };
    auto check = [&](bool ok, const char* what) {
        fprintf(rep, "%s %s\n", ok ? "ok" : "FAIL", what);
        fails += ok ? 0 : 1;
    };
    // on, from a gameplay context: the shadow takes 2, the real byte is pinned
    *real = 2;
    check(applyShadowMode(true) && g_shadowOn, "switch on");
    check(*g_shadowMode == 2 && *real == 1, "on: shadow took the real byte's 2, real pinned 1");
    dump("on.bin");
    snprintf(path, sizeof(path), "%s\\cave.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(g_shCave, 1, kShCaveSize, f);
        fclose(f);
    }
    // a menu moved the stock context to 60 Hz; going off hands that to the real byte
    *g_shadowMode = 1;
    *real = 1;
    check(applyShadowMode(false) && !g_shadowOn, "switch off");
    check(*real == 1, "off: real took the shadow's 1");
    bool orig = true;
    for (int i = 0; i < kShSites; i++) {
        orig &= memcmp(g_eng.main + kShadowModeSites[i].rva, kShadowModeSites[i].orig,
                       kShadowModeSites[i].len) == 0;
    }
    for (int i = 0; i < kShWindows; i++) {
        orig &= memcmp(g_eng.main + kShadowModeZeroWindows[i].rva, kShadowModeZeroWindows[i].orig,
                       kShadowModeZeroWindows[i].len) == 0;
    }
    check(orig, "off: every site holds its original bytes");
    dump("off.bin");
    // off again changes nothing; on again from the stock game's 2
    *real = 2;
    check(applyShadowMode(false) && *real == 2, "off twice: nothing moves");
    check(applyShadowMode(true) && *g_shadowMode == 2 && *real == 1, "on again");
    dump("on2.bin");
    fprintf(rep, "%s\n", fails ? "FAILED" : "PASS");
    fclose(rep);
    return fails ? 1 : 0;
}

// Copy a displaced instruction into the code cave, repointing it if it
// addresses memory relative to rip.
//
// The cave is wherever allocNear happened to find a free page, so a
// displacement that was correct at the original site addresses something else
// entirely once the instruction moves. Every site patched before this session
// used [reg+disp32], which relocates unchanged, so this never came up. The
// airborne acceleration site added last session is
//
//     main+3B547C   mulss xmm0, [rip+0x7B57B4]      ; the time scale
//
// and copying it verbatim pointed it at whatever lay 8 MB past the cave rather
// than at the time scale. The detour then multiplied the airborne acceleration
// by an arbitrary float instead of by ts -- near enough to zero that Amaterasu
// lost all horizontal control the instant she left the ground. The fix it was
// supposed to apply never ran at all; what the test measured was this.
//
// ModRM mod=00 rm=101 is the rip-relative form, and in 64-bit mode it is the
// only one, so finding the ModRM byte is enough to detect it.
static bool copyDisplaced(uint8_t* dst, const uint8_t* orig, size_t origLen, const uint8_t* site) {
    memcpy(dst, orig, origLen);
    size_t i = 0;
    while (i < origLen && (orig[i] == 0xF2 || orig[i] == 0xF3 || orig[i] == 0x66)) {
        i++;  // mandatory SSE prefix
    }
    if (i < origLen && (orig[i] & 0xF0) == 0x40) {
        i++;  // REX
    }
    if (i < origLen && orig[i] == 0x0F) {
        i++;  // two-byte opcode escape
    }
    i++;  // the opcode byte itself
    if (i >= origLen) {
        return true;  // no ModRM to look at
    }
    uint8_t modrm = orig[i];
    if ((modrm >> 6) != 0 || (modrm & 7) != 5) {
        return true;  // register or [reg+disp] form, safe to move as-is
    }
    size_t dispAt = i + 1;
    if (dispAt + 4 != origLen) {
        return false;  // rip-relative with a trailing immediate; not handled
    }
    int32_t disp;
    memcpy(&disp, orig + dispAt, 4);
    const uint8_t* target = site + origLen + disp;
    int64_t rel = (int64_t)target - (int64_t)(dst + origLen);
    if (rel != (int32_t)rel) {
        return false;
    }
    int32_t rel32 = (int32_t)rel;
    memcpy(dst + dispAt, &rel32, 4);
    return true;
}

// Build "mulss <xmmReg>, [scale]; <displaced bytes>; jmp back" in the cave and
// patch `patchLen` bytes at the site with a jump to it.
static bool installScaleDetour(uint8_t*& caveCur, uint8_t* caveEnd, uint32_t siteRva,
                               uint32_t resumeRva, const uint8_t* orig, size_t origLen,
                               int xmmReg, float* scale, const char* what,
                               bool scaleAfter = false) {
    uint8_t* site = g_eng.main + siteRva;
    if (memcmp(site, orig, origLen) != 0) {
        if (what) {
            logf("%s: main+%X does not hold the expected instruction, not patched", what, siteRva);
        }
        return false;
    }
    if ((size_t)(caveEnd - caveCur) < origLen + 32) {
        if (what) {
            logf("%s: code cave full", what);
        }
        return false;
    }
    uint8_t* code = caveCur;
    size_t n = 0;
    // the displaced instruction runs first when it loads the register we scale
    if (scaleAfter) {
        if (!copyDisplaced(code + n, orig, origLen, site)) {
            if (what) {
                logf("%s: main+%X cannot be relocated into the cave, not patched", what, siteRva);
            }
            return false;
        }
        n += origLen;
    }
    code[n++] = 0xF3;
    code[n++] = 0x0F;
    code[n++] = 0x59;                        // mulss xmmReg, [rip+disp32]
    code[n++] = (uint8_t)(0x05 | (xmmReg << 3));
    int32_t dataDisp = (int32_t)((uint8_t*)scale - (code + n + 4));
    memcpy(code + n, &dataDisp, 4);
    n += 4;
    if (!scaleAfter) {
        if (!copyDisplaced(code + n, orig, origLen, site)) {
            if (what) {
                logf("%s: main+%X cannot be relocated into the cave, not patched", what, siteRva);
            }
            return false;
        }
        n += origLen;
    }
    code[n++] = 0xE9;
    int32_t backDisp = (int32_t)((int64_t)(g_eng.main + resumeRva) - (int64_t)(code + n + 4));
    memcpy(code + n, &backDisp, 4);
    n += 4;
    caveCur = code + ((n + 15) & ~(size_t)15);

    uint8_t patch[16];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    int64_t rel = (int64_t)code - (int64_t)(site + 5);
    if (rel != (int32_t)rel) {
        if (what) {
            logf("%s: cave out of reach", what);
        }
        return false;
    }
    int32_t rel32 = (int32_t)rel;
    memcpy(patch + 1, &rel32, 4);
    if (!writeProtected(site, patch, origLen)) {
        if (what) {
            logf("%s: could not write the detour at main+%X", what, siteRva);
        }
        return false;
    }
    if (what) {
        logf("%s: installed at main+%X", what, siteRva);
    }
    return true;
}

// Recover stock-unit speed only for the animation-rate calculation.
static int installPlayerAnimRates(uint8_t*& cur, uint8_t* end, float* scale) {
    int done = 0;
    for (size_t i = 0; i < sizeof(kAnimSites) / sizeof(kAnimSites[0]); i++) {
        // The audited MOVSS's ModRM names xmm0 for walk and xmm1 for the others.
        int reg = (kAnimOrig[i][3] >> 3) & 7;
        if (installScaleDetour(cur, end, kAnimSites[i][0], kAnimSites[i][1], kAnimOrig[i],
                               sizeof(kAnimOrig[i]), reg, scale, "anim rate",
                               /*scaleAfter=*/true)) {
            done++;
        }
    }
    return done;
}

// The stick drift's detours (see kStickDriftSites): the multiply by the
// 1/1024 stick constant is relocated, then scaled by the gain in *scale.
static int g_stickDriftDone = 0;
static void installStickDrift(uint8_t*& cur, uint8_t* end, float* scale) {
    // the exact gain needs the k the three copies decay by
    float k = *(const float*)(g_eng.main + kStickDriftKRva);
    const int drifts = (int)(sizeof(kStickDriftSites) / sizeof(kStickDriftSites[0]));
    if (k != 0.86f) {
        logf("stick drift: main+%X holds %g, not the audited 0.86, not patched", kStickDriftKRva,
             (double)k);
        return;
    }
    g_stickDriftK = k;
    g_stickDriftDone = 0;
    for (int i = 0; i < drifts; i++) {
        // xmm0 holds |stick| * 1.7 once the displaced multiply has run
        if (installScaleDetour(cur, end, kStickDriftSites[i][0], kStickDriftSites[i][1],
                               kStickDriftOrig[i], sizeof(kStickDriftOrig[i]), 0, scale, nullptr,
                               /*scaleAfter=*/true)) {
            g_stickDriftDone++;
        }
    }
    logf("stick drift: %d of %d sites scaled by ts(1-k^ts)/(1-k), k = %.2f (wall recoil 0x2B,"
         " 0x2C, 0x48)", g_stickDriftDone, drifts, (double)k);
}

// Draw distance (ini DrawDistance: 1 = stock, up to 6, 0 = auto; DrawDistanceKey
// cycles 1 -> ... -> 6 -> auto -> 1)
//
// A placed model (cModel and every class under it: the scenery objects, grass
// tufts, cObjBase) is drawn while its view depth (3E5F50: the camera-space z of
// its position) is at most its own limit +D72, and it fades out over the last
// +D74 of that (20C620, vtable slot 1 of all 780 classes). The limits are set
// per class: 1000 by default, 600 to 5000 for most others, 20000 for the
// bosses, some from data; cObjBase allows 100 more. DrawDistance = k
// multiplies the limit where these read it, so objects are drawn, fade out
// and keep updating out to k times their distance. Every reader of +D72 in
// the game was read by hand (tools/verify_draw_distance.py re-scans for them):
// these eight scale; the other ten stay as shipped: copies of a parent's
// limit into a child (27324C, 3899AA, 3903F3; scaling them would square k), a
// floor of 2000 (5AB731), the fade width's setup (207F21), and activity ranges
// (21BF18, 21C04F, 227A45, 22C673, 22DA94). 227A45 is ut90's: its +110A only
// starts, switches and kills its effect 0x2A8. 2FE54C is gtfe's (the Mermaid
// Spring's): it spawns the spring's effect (2/0x75) only within +D72 of the
// player, so a scaled model would show without it; it scales with the rest.
// The 304 classes with a cull of their own in slot 5 reach 20F1D0 from it, or
// never cull by distance at all (cModel's own 20D030 tests the frustum, ut9a's
// 22A300 the frustum after a few flags, et00's 2E1620 one flag bit), so these
// cover every placed model's distance.
//
// Auto (DrawDistance=0): a fogged object's limit becomes
//   max(D72 * k, min(fogEnd + D74, DrawDistanceMax))
// with k = 1, so its fade lands past the fog's end, where the fog is opaque.
// The fog: Mesh_SetupFog (3E3A90) writes f = saturate((end - w) / (end -
// start)) into the vertex shader's constants and the pixel shaders blend
// lerp(fog colour, colour, f): at the fog's end an object is the fog's colour.
// Model_FogCull (20BBF0) already drops rigid parts past the end of their fog
// set, 20C869 skinned models, so nothing fogged-out is drawn past it. An
// object counts as fogged unless the fog is off (B6ACC4 bit 3), the fog's end
// is garbage (not above its start, not in 1..10^7), its +D7E picks an override
// fog, any part it draws (+D48, next at +5F8; part flag +70 bit 0 clear) has
// part flag bit 1, 17, 18, 21 or 28 (no fog, another fog set), or it draws no
// part. Such an object keeps D72 * k: drawn without fog it would show sharp at
// the fog's end and pop.
// Limits of 0 or below are left alone. The stubs read the fog live (main+
// B699C0/C4, through the loads at 3E3CD3/3E3CDB), so time of day, areas and
// event fog all apply at once.
//
// What still limits it: the camera's far plane is 60000 (48326D), well past
// 5000 x 6; the fog is per area (start main+B699C0, end +B699C4), and the
// game already skips multi-part models past the fog's end (20C869), so the
// fog is the real ceiling. The `fog:` log lines say where it is.
static const uint32_t kDrawDistanceSites[][2] = {
    {0x20AD54, 0x20AD5B},  // cModel's cull (vtable slot 5, 20AC70): cmp ax, word [rbx+D72]
    {0x20F245, 0x20F24C},  // cObjBase's cull (20F1D0): movsx ecx, word [rbx+D72], +100
    {0x5F69A2, 0x5F69A9},  // its copy (5F6950)
    {0x20C6CB, 0x20C6D2},  // the fade band (20C620): movsx edx, word [rbx+D72]
    {0x20C7BB, 0x20C7C3},  // 20C620's draw registration and LOD depth: movsx r9d
    {0x213D7B, 0x213D83},  // ut04's own fade band (213D50): movsx r8d
    {0x2E337D, 0x2E3384},  // et08's update, run while within the limit: movzx eax
    {0x2FE54C, 0x2FE553},  // gtfe's effect, spawned within the limit: movsx eax, word [rdi+D72]
};
static const uint8_t kDrawDistanceOrig[][8] = {
    {0x66, 0x3B, 0x83, 0x72, 0x0D, 0x00, 0x00},
    {0x0F, 0xBF, 0x8B, 0x72, 0x0D, 0x00, 0x00},
    {0x0F, 0xBF, 0x8B, 0x72, 0x0D, 0x00, 0x00},
    {0x0F, 0xBF, 0x93, 0x72, 0x0D, 0x00, 0x00},
    {0x44, 0x0F, 0xBF, 0x8B, 0x72, 0x0D, 0x00, 0x00},
    {0x44, 0x0F, 0xBF, 0x83, 0x72, 0x0D, 0x00, 0x00},
    {0x0F, 0xB7, 0x87, 0x72, 0x0D, 0x00, 0x00},
    {0x0F, 0xBF, 0x87, 0x72, 0x0D, 0x00, 0x00},
};
// The cave's first 16 bytes: the factor k, the auto switch, DrawDistanceMax.
static int32_t* g_drawFactor = nullptr;  // the k the stubs multiply by
static int32_t* g_drawAuto = nullptr;    // 1 = auto (k is then 1)
static int32_t* g_drawMaxSlot = nullptr; // auto's ceiling, 1000..32767
static int g_drawDistanceDone = 0;
// What the auto tail reads in main.dll: the fog's start and end (the floats
// 3E3CD3/3E3CDB load) and the flags whose bit 3 turns the fog off (20BC15).
static const uint8_t* g_drawFogStartAt = nullptr;
static const uint8_t* g_drawFogEndAt = nullptr;
static const uint8_t* g_drawFogOffAt = nullptr;

// The part flags (+70) that keep an object off auto when a part drawn has
// one: 1 / 17 / 18 / 28 another fog set, 21 no fog. A part with bit 0 is not
// drawn at all (the part draws 20BBF0, 20C220, 20C4A0, 20C520, 3E3E90 and
// 3E4030 return on it, 20C5D0's loop skips it), so its flags don't count;
// Kamiki's trees (vt17) hide the cut end of the trunk that way. An object
// needs one part drawn.
static const uint32_t kDrawPartHidden = 0x1u;
static const uint32_t kDrawNoAutoPartFlags = 0x10260002u;

// x64 encoding for the stubs: reg-field / base registers by number (0 rax ..
// 15 r15); bases are never rsp or r12 (no SIB).
struct StubAsm {
    uint8_t* code;
    size_t n = 0;
    explicit StubAsm(uint8_t* c) : code(c) {}
    void b(uint8_t v) { code[n++] = v; }
    void d(int32_t v) { memcpy(code + n, &v, 4); n += 4; }
    void rex(bool w, int r, int base) {
        uint8_t x = (uint8_t)(0x40 | (w ? 8 : 0) | ((r & 8) ? 4 : 0) | ((base & 8) ? 1 : 0));
        if (x != 0x40) {
            b(x);
        }
    }
    // op reg, [base + disp32]
    void mem(bool w, std::initializer_list<uint8_t> op, int reg, int base, int32_t disp) {
        rex(w, reg, base);
        for (uint8_t o : op) b(o);
        b((uint8_t)(0x80 | ((reg & 7) << 3) | (base & 7)));
        d(disp);
    }
    // op reg, reg2 (ModRM reg = reg, rm = rm)
    void rr(bool w, std::initializer_list<uint8_t> op, int reg, int rm) {
        rex(w, reg, rm);
        for (uint8_t o : op) b(o);
        b((uint8_t)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
    }
    // op reg, [rip -> target], with `imm` immediate bytes after the displacement
    void rip(std::initializer_list<uint8_t> prefix, std::initializer_list<uint8_t> op, int reg,
             const void* target, size_t imm) {
        for (uint8_t p : prefix) b(p);
        rex(false, reg, 0);
        for (uint8_t o : op) b(o);
        b((uint8_t)(0x05 | ((reg & 7) << 3)));
        d((int32_t)((const uint8_t*)target - (code + n + 4 + imm)));
    }
    void push(int r) { if (r & 8) b(0x41); b((uint8_t)(0x50 | (r & 7))); }
    void pop(int r) { if (r & 8) b(0x41); b((uint8_t)(0x58 | (r & 7))); }
    // jcc rel32 to a label patched later; returns the displacement's offset
    size_t jcc(uint8_t cc) { b(0x0F); b((uint8_t)(0x80 | cc)); size_t at = n; d(0); return at; }
    size_t jmp() { b(0xE9); size_t at = n; d(0); return at; }
    void land(size_t at) { int32_t v = (int32_t)(n - (at + 4)); memcpy(code + at, &v, 4); }
    void to(size_t target) { b(0xE9); d((int32_t)(target - (n + 4))); }
    void jccTo(uint8_t cc, size_t target) {
        b(0x0F); b((uint8_t)(0x80 | cc)); d((int32_t)(target - (n + 4)));
    }
};
enum { kCcE = 4, kCcNe = 5, kCcLe = 0xE, kCcG = 0xF };

// Auto's tail: limit (register L, 32-bit, D72 * k so far) of the object at
// base B raised to min(fogEnd + D74, max) when the object is fogged. Two
// scratch registers, pushed and popped; the flags it leaves are not the
// shipped ones (each site's flags are dead or set again after it).
static void emitAutoTail(StubAsm& a, int L, int B) {
    int s[2], ns = 0;
    static const int pool[] = {2, 6, 7, 8, 9, 10, 11};  // rdx rsi rdi r8 r9 r10 r11
    for (int r : pool) {
        if (r != L && r != B && ns < 2) {
            s[ns++] = r;
        }
    }
    const int S1 = s[0], S2 = s[1];
    a.rr(false, {0x85}, L, L);                                   // test L, L
    size_t done1 = a.jcc(kCcLe);                                 // limits <= 0: as they are
    a.rip({}, {0x83}, 7, g_drawAuto, 1);                         // cmp dword [auto], 0
    a.b(0x00);
    size_t done2 = a.jcc(kCcE);
    a.push(S1);
    a.push(S2);
    a.rip({}, {0xF6}, 0, g_drawFogOffAt, 1);                     // test byte [fog off], 8
    a.b(0x08);
    size_t out1 = a.jcc(kCcNe);
    a.mem(true, {0x8B}, S1, B, 0xD48);                           // mov S1, [B+D48]: the parts
    a.rr(true, {0x85}, S1, S1);
    size_t out2 = a.jcc(kCcE);                                   // none: nothing fogged
    a.b(0xB8 | (S2 & 7));                                        // mov S2d, 64 (REX.B below)
    if (S2 & 8) {
        a.n--;
        a.b(0x41);
        a.b((uint8_t)(0xB8 | (S2 & 7)));
    }
    a.d(64);                                                     // (bit 16: a part drawn)
    size_t scan = a.n;
    a.mem(false, {0xF7}, 0, S1, 0x70);                           // test dword [S1+70], hidden
    a.d((int32_t)kDrawPartHidden);
    size_t hidden = a.jcc(kCcNe);                                // not drawn: its flags don't count
    a.mem(false, {0xF7}, 0, S1, 0x70);                           // test dword [S1+70], mask
    a.d((int32_t)kDrawNoAutoPartFlags);
    size_t out3 = a.jcc(kCcNe);
    a.rr(false, {0x81}, 1, S2);                                  // or S2d, 0x10000
    a.d(0x10000);
    a.land(hidden);
    a.mem(true, {0x8B}, S1, S1, 0x5F8);                          // mov S1, [S1+5F8]: next part
    a.rr(true, {0x85}, S1, S1);
    size_t scanned = a.jcc(kCcE);
    a.rr(false, {0xFF}, 1, S2);                                  // dec S2d
    a.rr(false, {0xF7}, 0, S2);                                  // test S2d, 0xFFFF
    a.d(0xFFFF);
    a.jccTo(kCcNe, scan);
    size_t out4 = a.jmp();                                       // more than 64 parts: as is
    a.land(scanned);
    a.rr(false, {0xF7}, 0, S2);                                  // test S2d, 0x10000
    a.d(0x10000);
    size_t out9 = a.jcc(kCcE);                                   // every part hidden: as is
    a.mem(false, {0x80}, 7, B, 0xD7E);                           // cmp byte [B+D7E], 0
    a.b(0x00);
    size_t out5 = a.jcc(kCcNe);                                  // an override fog
    a.rip({0xF3}, {0x0F, 0x2C}, S1, g_drawFogEndAt, 0);          // cvttss2si S1d, [fog end]
    a.rip({0xF3}, {0x0F, 0x2C}, S2, g_drawFogStartAt, 0);        // cvttss2si S2d, [fog start]
    a.rr(false, {0x39}, S2, S1);                                 // cmp S1d, S2d
    size_t out6 = a.jcc(kCcLe);                                  // end <= start (or NaN)
    a.rr(false, {0x83}, 7, S1);                                  // cmp S1d, 0
    a.b(0x00);
    size_t out7 = a.jcc(kCcLe);
    a.rr(false, {0x81}, 7, S1);                                  // cmp S1d, 10000000
    a.d(10000000);
    size_t out8 = a.jcc(kCcG);
    a.mem(false, {0x0F, 0xB6}, S2, B, 0xD74);                    // movzx S2d, byte [B+D74]
    a.rr(false, {0x01}, S2, S1);                                 // add S1d, S2d
    a.rip({}, {0x3B}, S1, g_drawMaxSlot, 0);                     // cmp S1d, [max]
    size_t capped = a.jcc(kCcLe);
    a.rip({}, {0x8B}, S1, g_drawMaxSlot, 0);                     // mov S1d, [max]
    a.land(capped);
    a.rr(false, {0x39}, S1, L);                                  // cmp L, S1d
    a.rr(false, {0x0F, 0x4C}, L, S1);                            // cmovl L, S1d
    for (size_t o : {out1, out2, out3, out4, out5, out6, out7, out8, out9}) {
        a.land(o);
    }
    a.pop(S2);
    a.pop(S1);
    a.land(done1);
    a.land(done2);
}

// One stub per site, then a jump back:
//   movsx r32, word [B+D72]   as shipped, then imul r32, dword [k], then the
//                             auto tail: the 32-bit compares after it see the
//                             new limit;
//   movzx eax, word [B+D72]   as shipped, imul eax, [k], the auto tail, capped
//                             at 0x7FFF for the 16-bit compare that reads ax
//                             next;
//   cmp ax, word [B+D72]      push rcx; movsx ecx, word [B+D72]; imul ecx, [k];
//                             the auto tail; clamped to [-0x8000, 0x7FFF];
//                             cmp ax, cx; pop rcx: the shipped compare's flags
//                             against the new limit.
// The flags a load stub leaves are dead: at each of those sites the next flag
// writer comes before any reader (tools/verify_draw_distance.py checks it).
// With auto off the tail is test, jle, cmp, je: k = 1 computes what the game
// does.
static size_t emitDrawStub(uint8_t* code, const uint8_t* orig, size_t len) {
    StubAsm a(code);
    auto rel32 = [&](const void* target) { a.d((int32_t)((const uint8_t*)target - (code + a.n + 4))); };
    if (len == 7 && orig[0] == 0x66 && orig[1] == 0x3B) {
        uint8_t modrm = orig[2];
        if ((modrm & 0xC0) != 0x80 || (modrm & 0x38) != 0 || (modrm & 7) == 1 || (modrm & 7) == 4) {
            return 0;
        }
        a.b(0x51);                                            // push rcx
        a.b(0x0F);
        a.b(0xBF);
        a.b((uint8_t)((modrm & 0xC7) | 0x08));                // movsx ecx, word [B+disp]
        memcpy(code + a.n, orig + 3, 4);
        a.n += 4;
        a.b(0x0F);
        a.b(0xAF);
        a.b(0x0D);                                            // imul ecx, [rip+k]
        rel32(g_drawFactor);
        emitAutoTail(a, 1, modrm & 7);
        static const uint8_t clamp[] = {
            0x81, 0xF9, 0xFF, 0x7F, 0x00, 0x00,  // cmp ecx, 0x7FFF
            0x7E, 0x05,                          // jle +5
            0xB9, 0xFF, 0x7F, 0x00, 0x00,        // mov ecx, 0x7FFF
            0x81, 0xF9, 0x00, 0x80, 0xFF, 0xFF,  // cmp ecx, -0x8000
            0x7D, 0x05,                          // jge +5
            0xB9, 0x00, 0x80, 0xFF, 0xFF,        // mov ecx, -0x8000
            0x66, 0x39, 0xC8,                    // cmp ax, cx
            0x59,                                // pop rcx
        };
        memcpy(code + a.n, clamp, sizeof(clamp));
        a.n += sizeof(clamp);
        return a.n;
    }
    size_t op = orig[0] == 0x44 ? 1 : 0;
    if (len != 7 + op || orig[op] != 0x0F || (orig[op + 1] != 0xBF && orig[op + 1] != 0xB7) ||
        (orig[op + 2] & 0xC0) != 0x80 || (orig[op + 2] & 7) == 4) {
        return 0;
    }
    bool zx = orig[op + 1] == 0xB7;
    int reg = ((orig[op + 2] >> 3) & 7) + (op ? 8 : 0);
    int base = orig[op + 2] & 7;
    if (zx && reg != 0) {
        return 0;  // the cap below is written for eax
    }
    memcpy(code, orig, len);                                  // the load, as shipped
    a.n = len;
    if (reg >= 8) {
        a.b(0x44);
    }
    a.b(0x0F);
    a.b(0xAF);
    a.b((uint8_t)(((reg & 7) << 3) | 5));                     // imul r32, [rip+k]
    rel32(g_drawFactor);
    emitAutoTail(a, reg, base);
    if (zx) {
        static const uint8_t cap[] = {
            0x3D, 0xFF, 0x7F, 0x00, 0x00,  // cmp eax, 0x7FFF
            0x76, 0x05,                    // jbe +5
            0xB8, 0xFF, 0x7F, 0x00, 0x00,  // mov eax, 0x7FFF
        };
        memcpy(code + a.n, cap, sizeof(cap));
        a.n += sizeof(cap);
    }
    return a.n;
}

// The fog's start and end for the stubs and the `fog:` lines, found through
// the two loads that put them in the fog constants (3E3CD3 movss xmm3,
// [rip+d]; 3E3CDB movss xmm4, [rip+d]: main+B699C0 and +B699C4 in this build);
// 20C869 compares the view depth with the second. The fog-off flags through
// Model_FogCull's 20BC15 (mov eax, [rip+d]; shr eax, 3: main+B6ACC4). Read only.
static const volatile float* g_fogStart = nullptr;
static const volatile float* g_fogEnd = nullptr;
// its colour, for the scene control's `fog` (3E3CCC, 3E3D03, 3E3D1A: movzx
// eax, byte [rip+d] of B699B4, +B5, +B6, each divided by 255 into the constants)
static const volatile uint8_t* g_fogColour[3] = {nullptr, nullptr, nullptr};

static bool findFog() {
    static const uint8_t loadStart[] = {0xF3, 0x0F, 0x10, 0x1D};  // movss xmm3, [rip+d]
    static const uint8_t loadEnd[] = {0xF3, 0x0F, 0x10, 0x25};    // movss xmm4, [rip+d]
    static const uint8_t loadByte[] = {0x0F, 0xB6, 0x05};         // movzx eax, byte [rip+d]
    static const uint8_t loadOff[] = {0x8B, 0x05};                // mov eax, [rip+d]
    static const uint8_t shrOff[] = {0xC1, 0xE8, 0x03};           // shr eax, 3
    const uint8_t* a = g_eng.main + 0x3E3CD3;
    const uint8_t* b = g_eng.main + 0x3E3CDB;
    const uint8_t* c = g_eng.main + 0x20BC15;
    if (memcmp(a, loadStart, 4) != 0 || memcmp(b, loadEnd, 4) != 0 ||
        memcmp(c, loadOff, 2) != 0 || memcmp(c + 6, shrOff, 3) != 0) {
        logf("draw distance: the fog's loads are not at 3E3CD3/3E3CDB/20BC15");
        return false;
    }
    int32_t da, db, dc;
    memcpy(&da, a + 4, 4);
    memcpy(&db, b + 4, 4);
    memcpy(&dc, c + 2, 4);
    g_drawFogStartAt = a + 8 + da;
    g_drawFogEndAt = b + 8 + db;
    g_drawFogOffAt = c + 6 + dc;
    g_fogStart = (const volatile float*)g_drawFogStartAt;
    g_fogEnd = (const volatile float*)g_drawFogEndAt;
    static const uint32_t colourLoads[3] = {0x3E3CCC, 0x3E3D03, 0x3E3D1A};
    for (int i = 0; i < 3; i++) {
        const uint8_t* col = g_eng.main + colourLoads[i];
        if (memcmp(col, loadByte, 3) != 0) {
            g_fogColour[0] = g_fogColour[1] = g_fogColour[2] = nullptr;
            break;
        }
        int32_t dcol;
        memcpy(&dcol, col + 3, 4);
        g_fogColour[i] = col + 7 + dcol;
    }
    return true;
}

static int drawDistanceSiteCount() {
    return (int)(sizeof(kDrawDistanceSites) / sizeof(kDrawDistanceSites[0]));
}

// All or none (writeGroup): a cull scaled without its fade band (or the
// reverse) would pop objects in at a distance again. A prefix that cannot be
// put back is made harmless by the factor 1, with which the stubs compute what
// the game does. mode: 0 = auto, 1..6 = k.
static void installDrawDistanceSites(uint8_t* cave, size_t caveSize, int mode, int maxDepth) {
    const int sites = (int)(sizeof(kDrawDistanceSites) / sizeof(kDrawDistanceSites[0]));
    g_drawDistanceDone = 0;
    g_drawFactor = (int32_t*)cave;
    g_drawAuto = (int32_t*)(cave + 4);
    g_drawMaxSlot = (int32_t*)(cave + 8);
    *g_drawFactor = mode >= 1 ? mode : 1;
    *g_drawAuto = mode == 0 ? 1 : 0;
    *g_drawMaxSlot = maxDepth;
    if (!findFog()) {
        logf("draw distance: nothing patched");
        return;
    }
    for (int i = 0; i < sites; i++) {
        size_t len = kDrawDistanceSites[i][1] - kDrawDistanceSites[i][0];
        if (memcmp(g_eng.main + kDrawDistanceSites[i][0], kDrawDistanceOrig[i], len) != 0) {
            logf("draw distance: main+%X does not hold the expected instruction, nothing patched",
                 kDrawDistanceSites[i][0]);
            return;
        }
    }
    uint8_t* cur = cave + 16;
    uint8_t* stubs[sizeof(kDrawDistanceSites) / sizeof(kDrawDistanceSites[0])];
    for (int i = 0; i < sites; i++) {
        size_t len = kDrawDistanceSites[i][1] - kDrawDistanceSites[i][0];
        if ((size_t)(cave + caveSize - cur) < 512) {
            logf("draw distance: code cave full, nothing patched");
            return;
        }
        size_t n = emitDrawStub(cur, kDrawDistanceOrig[i], len);
        if (n == 0) {
            logf("draw distance: main+%X has no stub shape, nothing patched",
                 kDrawDistanceSites[i][0]);
            return;
        }
        cur[n++] = 0xE9;
        int32_t back = (int32_t)((int64_t)(g_eng.main + kDrawDistanceSites[i][1]) -
                                 (int64_t)(cur + n + 4));
        memcpy(cur + n, &back, 4);
        n += 4;
        int64_t rel = (int64_t)cur - (int64_t)(g_eng.main + kDrawDistanceSites[i][0] + 5);
        if (rel != (int32_t)rel) {
            logf("draw distance: cave out of reach, nothing patched");
            return;
        }
        stubs[i] = cur;
        cur += (n + 15) & ~(size_t)15;
    }
    uint8_t patches[sizeof(kDrawDistanceSites) / sizeof(kDrawDistanceSites[0])][8];
    GroupWrite writes[sizeof(kDrawDistanceSites) / sizeof(kDrawDistanceSites[0])];
    memset(patches, 0x90, sizeof(patches));
    for (int i = 0; i < sites; i++) {
        uint8_t* site = g_eng.main + kDrawDistanceSites[i][0];
        int32_t rel32 = (int32_t)((int64_t)stubs[i] - (int64_t)(site + 5));
        patches[i][0] = 0xE9;
        memcpy(patches[i] + 1, &rel32, 4);
        writes[i] = {site, patches[i], kDrawDistanceOrig[i],
                     kDrawDistanceSites[i][1] - kDrawDistanceSites[i][0]};
    }
    // The game's other threads run this code: the jumps go in with them
    // suspended and none stopped inside the bytes being replaced. Nothing is
    // logged until they run again.
    for (int attempt = 1; attempt <= 8; ++attempt) {
        SuspendFailure failure{};
        const bool complete = suspendOthers(&failure);
        DWORD busyTid = 0;
        uint32_t busySite = 0, busyRva = 0;
        for (int i = 0; complete && !busySite && i < sites; i++) {
            const DWORD64 from = (DWORD64)(g_eng.main + kDrawDistanceSites[i][0]);
            const DWORD64 to = (DWORD64)(g_eng.main + kDrawDistanceSites[i][1]);
            for (int t = 0; t < g_susCount; t++) {
                if (g_susRip[t] > from && g_susRip[t] < to) {
                    busyTid = g_susTid[t];
                    busySite = kDrawDistanceSites[i][0];
                    busyRva = (uint32_t)(g_susRip[t] - (DWORD64)g_eng.main);
                    break;
                }
            }
        }
        if (!complete || busySite) {
            resumeOthers();
            if (attempt < 8) {
                Sleep(1);
                continue;
            }
            if (!complete) {
                logf("draw distance: %s failed (tid %lu, error %lu), not patched", failure.stage,
                     failure.tid, failure.error);
            } else {
                logf("draw distance: tid %lu stopped at main+%X, inside the site main+%X, not"
                     " patched", busyTid, busyRva, busySite);
            }
            return;
        }
        for (int i = 0; i < sites; i++) {
            size_t len = kDrawDistanceSites[i][1] - kDrawDistanceSites[i][0];
            if (memcmp(g_eng.main + kDrawDistanceSites[i][0], kDrawDistanceOrig[i], len) != 0) {
                resumeOthers();
                logf("draw distance: main+%X changed before write, not patched",
                     kDrawDistanceSites[i][0]);
                return;
            }
        }
        const int kept = writeGroup(writes, sites);
        if (kept > 0 && kept < sites) {
            *g_drawFactor = 1;
            *g_drawAuto = 0;
        }
        resumeOthers();
        g_drawDistanceDone = kept;
        if (kept == 0) {
            logf("draw distance: a write failed; every write made was put back, not patched");
            return;
        }
        if (kept < sites) {
            logf("draw distance: a write failed and one could not be put back; the first %d of %d"
                 " sites stay, computing what the game does", kept, sites);
            return;
        }
        break;
    }
    if (mode == 0) {
        logf("draw distance: auto, %d of %d sites (fogged objects are drawn out to the fog's end,"
             " at most %d; the others as shipped)", g_drawDistanceDone, sites, maxDepth);
    } else {
        logf("draw distance: x%d, %d of %d sites (placed objects are drawn, fade out and keep"
             " updating out to %d times their distance)", mode, g_drawDistanceDone, sites, mode);
    }
}

static void installPopIn();  // pop_in_runtime.h: the spawners that follow the draw distance

static void installDrawDistance() {
    if (g_cfg.drawDistance == 1 && !g_cfg.drawKeyVk && !g_cfg.sceneControl) {
        logf("draw distance: stock (DrawDistance=1)");
        return;
    }
    uint8_t* cave = allocNear(g_eng.main, 4096);
    if (!cave) {
        logf("draw distance: no code cave near main.dll, not patched");
        return;
    }
    installDrawDistanceSites(cave, 4096, g_cfg.drawDistance, g_cfg.drawMax);
    if (g_drawDistanceDone == drawDistanceSiteCount()) {
        installPopIn();
        if (g_cfg.drawKeyVk) {
            logf("draw distance: %s cycles it 1 -> 2 -> ... -> 6 -> auto -> 1 in game (1 computes"
                 " what the game does)", g_cfg.drawKeyName);
        }
    }
}

// The factor in force: 1 when the stubs are not in (and under auto).
static int drawFactorNow() {
    return (g_drawFactor && g_drawDistanceDone == drawDistanceSiteCount()) ? (int)*g_drawFactor : 1;
}

// The mode in force: 0 = auto, else the factor.
static int drawModeNow() {
    if (!g_drawFactor || g_drawDistanceDone != drawDistanceSiteCount()) {
        return 1;
    }
    return *g_drawAuto ? 0 : (int)*g_drawFactor;
}

// Sets the mode for the stubs (and the spawners, which read it each watcher tick).
static void setDrawMode(int mode) {
    InterlockedExchange((volatile LONG*)g_drawFactor, mode >= 1 ? mode : 1);
    InterlockedExchange((volatile LONG*)g_drawAuto, mode == 0 ? 1 : 0);
    g_cfg.drawDistance = mode;
}

static const char* drawModeName(int mode, char* buf, size_t n) {
    if (mode == 0) {
        snprintf(buf, n, "auto");
    } else {
        snprintf(buf, n, "x%d", mode);
    }
    return buf;
}

#include "pop_in_runtime.h"

// From the watcher: the fog of the area the camera is in, when it changes by
// 5% (10 units at least) and 10 s have passed since the last line, or at once
// with force (a new factor). Says how far the usual limits reach now, so a
// test can tell which factor still shows anything through the fog.
static void fogLog(LONGLONG now, bool force) {
    static float lastStart = 0.0f, lastEnd = 0.0f;
    static LONGLONG lastAt = 0;
    if (!g_fogEnd || g_drawDistanceDone != drawDistanceSiteCount()) {
        return;
    }
    const float start = *g_fogStart, end = *g_fogEnd;
    if (!(end > 0.0f && end < 1.0e7f)) {
        return;  // no area loaded yet
    }
    const float tol = fmaxf(10.0f, 0.05f * lastEnd);
    const bool moved = fabsf(end - lastEnd) > tol || fabsf(start - lastStart) > tol;
    if (!force && (!moved || (lastAt && now - lastAt < 10 * g_qpcFreq))) {
        return;
    }
    const int k = drawFactorNow();
    if (drawModeNow() == 0) {
        const int reach = end > start ? (int)fminf(end + 150.0f, (float)*g_drawMaxSlot) : 0;
        logf("fog: %.0f to %.0f here; at draw distance auto a fogged object's limit reaches at"
             " least %d (fog end + its fade width, at most DrawDistanceMax %d)", (double)start,
             (double)end, reach, (int)*g_drawMaxSlot);
    } else {
        logf("fog: %.0f to %.0f here; at draw distance x%d a limit of 1000 reaches %d, 5000 "
             "reaches %d%s", (double)start, (double)end, k, 1000 * k,
             5000 * k > 32767 ? 32767 : 5000 * k,
             1000.0f * (float)k > end ? " (past the fog's end)" : "");
    }
    lastStart = start;
    lastEnd = end;
    lastAt = now;
}

// f(ts) = ts (1 - k^ts) / (1 - k) while on; 1, the shipped code, otherwise.
static float stickDriftGain(bool on, float ts) {
    float k = g_stickDriftK;
    if (!on || !(k > 0.0f) || !(ts > 0.05f && ts < 0.999f)) {
        return 1.0f;
    }
    return ts * (1.0f - powf(k, ts)) / (1.0f - k);
}

static void updateStickDrift(bool on, float ts) {
    if (!g_driftScale) {
        return;
    }
    float want = stickDriftGain(on, ts);
    if (*g_driftScale != want) {
        *g_driftScale = want;
    }
}


// `comiss xmm0, [rdi+0xE48]` -> load the field, divide it by the time scale,
// and compare against the untouched constant. Dividing the field rather than
// scaling the constant leaves xmm0 alone, because this constant is also handed
// to FUN_1804ba080 as an animation blend length a few instructions later.
static bool installJumpPickDetour(uint8_t*& caveCur, uint8_t* caveEnd) {
    uint8_t* site = g_eng.main + kJumpPickRva;
    if (memcmp(site, kJumpPickOrig, sizeof(kJumpPickOrig)) != 0) {
        logf("jump variant select: main+%X does not hold the expected instruction", kJumpPickRva);
        return false;
    }
    if ((size_t)(caveEnd - caveCur) < 32) {
        return false;
    }
    uint8_t* code = caveCur;
    size_t n = 0;
    const uint8_t load[8] = {0xF3, 0x0F, 0x10, 0x8F, 0x48, 0x0E, 0x00, 0x00};  // movss xmm1,[rdi+E48]
    memcpy(code + n, load, sizeof(load));
    n += sizeof(load);
    code[n++] = 0xF3;
    code[n++] = 0x0F;
    code[n++] = 0x59;
    code[n++] = 0x0D;  // mulss xmm1, [rip+disp32]
    int32_t dataDisp = (int32_t)((uint8_t*)g_gateInvScale - (code + n + 4));
    memcpy(code + n, &dataDisp, 4);
    n += 4;
    code[n++] = 0x0F;
    code[n++] = 0x2F;
    code[n++] = 0xC1;  // comiss xmm0, xmm1
    code[n++] = 0xE9;
    int32_t backDisp =
        (int32_t)((int64_t)(g_eng.main + kJumpPickResume) - (int64_t)(code + n + 4));
    memcpy(code + n, &backDisp, 4);
    n += 4;
    caveCur = code + ((n + 15) & ~(size_t)15);

    uint8_t patch[sizeof(kJumpPickOrig)];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    int64_t rel = (int64_t)code - (int64_t)(site + 5);
    if (rel != (int32_t)rel) {
        return false;
    }
    int32_t rel32 = (int32_t)rel;
    memcpy(patch + 1, &rel32, 4);
    return writeProtected(site, patch, sizeof(patch));
}

// Set by the experimental 120 fps ladder further down; the action timers need
// to know how many ticks now make up one 30 fps step.
static bool g_fpsImmsOk = false;
static bool g_fpsImmsFast = false;

// The time scale the patch has configured, which is NOT the same thing as the
// time scale the engine is currently running on.
//
// main+0xB6AC38 is written every frame by flower_tick from an immediate, and
// the 120 fps ladder works by rewriting that immediate -- so the global still
// holds the previous mode's value until the game ticks once more. Anything that
// reads the global inside the toggle therefore sees a value one frame stale and
// derives its constants for the mode the game has just left. In the log:
//
//     [79.671] frame ladder -> 120 fps (timeScale 0.25, shift 2)
//     [79.671] mode constants -> k^1.00 applied to 60 damping entries
//     [79.682] mode constants -> k^0.25 applied to 60 damping entries
//
// For those 11 ms every damping constant in the game held its 30 fps value
// while the game ran at 120, and the jog block held its unscaled target -- a
// four-times-too-high speed target for a tick or two after every toggle.
//
// The ladder's own state says what the engine is about to run at, with no lag,
// so derive it from there. It is the same number, one frame earlier.
static float patchTimeScale() {
    if (!g_fps60) {
        return 1.0f;
    }
    if (g_cfg.variableDt) {
        // the frame clock's share of a 30 Hz tick, this tick
        return g_frameClock.s30;
    }
    return g_fpsImmsFast ? 0.25f : 0.5f;
}

// ---------------------------------------------------------------------------
// Action timers at 60 fps
//
// The port compensates for 60 fps in two ways: it multiplies per-tick
// quantities by the time scale, and it doubles durations by shifting them with
// the 60 fps flag. Every one of the 318 shift sites feeds cPad::ActSet, so the
// input windows are compensated and *no object state duration is*. Every
// action in the game whose length is a tick count therefore runs twice as fast
// at 60 fps: attack and recovery windows, stagger, invulnerability, the pause
// before a jump launches and the float after it.
//
// Those durations live in three adjacent fields of the shared character object
// and are always counted down the same way:
//
//     movzx eax, word ptr [rsi+0xE3C]
//     test  ax, ax
//     je    done
//     dec   ax                          <- 3 bytes
//     mov   word ptr [rsi+0xE3C], ax    <- 7 bytes
//
// Doubling every seed is not practical -- most are registers or unpacked from
// data -- but skipping the decrement on alternate ticks makes every one of
// these timers last twice as many ticks, which is the same real time at 60 fps
// as at 30. It also gets the boundaries right for free: hand-doubling the
// jump's two seeds needed 2*N for one window and 2*(N-1)+1 for the other,
// because they test the timer on opposite sides of the decrement, and getting
// that wrong was a visible 9% error in jump height.
//
// The patch goes on the decrement rather than the store, so the register and
// the field stay in step -- 72 of the sites go on to use the register. The tick
// hook writes a skip byte for the current tick before the stubs read it.
//
// src/action_timers.h is generated by tools/find_action_timers.py.
// ---------------------------------------------------------------------------

#include "action_timers.h"

static uint8_t* g_timerMask = nullptr;  // per-tick skip byte, 0 runs the timer
static uint8_t g_timerLogicalMask = 0;
static const uint8_t kTimerGateStub[] = {
    0x80, 0x3D, 0, 0, 0, 0, 0,  // cmp byte ptr [rip+skip], 0
    0x75, 0,                     // jnz skip
};

static bool emitTimerGate(uint8_t* code, size_t& n) {
    uint8_t* gate = code + n;
    memcpy(gate, kTimerGateStub, sizeof(kTimerGateStub));
    if (!putRel32(gate + 7, g_timerMask, gate + 2)) {
        return false;
    }
    n += sizeof(kTimerGateStub);
    return true;
}
static int g_timerPatched = 0;
static volatile LONG g_timerFixMuted = 0;  // set by the timer toggle key, for A/B

static void installActionTimers() {
    if (!g_cfg.fixActionTimers || !g_eng.main) {
        return;
    }
    if (!g_eng.frameCounter) {
        logf("action timers: tick counter not resolved, not patched");
        return;
    }
    const int total = (int)(sizeof(kTimerSites) / sizeof(kTimerSites[0]));
    const size_t kStub = 48;  // aligned reservation per site
    size_t need = 64 + kStub * (size_t)total;
    uint8_t* cave = allocNear(g_eng.main, need);
    if (!cave) {
        logf("action timers: no code cave near main.dll, not patched");
        return;
    }
    g_timerMask = cave;
    *g_timerMask = 0;
    uint8_t* cur = cave + 64;
    uint8_t* end = cave + need;
    int mismatched = 0;
    for (int i = 0; i < total; i++) {
        const TimerSite& t = kTimerSites[i];
        uint8_t* site = g_eng.main + t.rva;
        if (memcmp(site, t.orig, t.len) != 0) {
            mismatched++;
            continue;
        }
        if ((size_t)(end - cur) < kStub) {
            mismatched++;
            continue;
        }
        uint8_t* code = cur;
        size_t n = 0;
        code[n++] = 0x9C;  // pushfq: preserve the displaced store's flags
        if (!emitTimerGate(code, n)) {
            mismatched++;
            continue;
        }
        const size_t skipFixup = n - 1;
        code[n++] = 0x9D;  // popfq
        memcpy(code + n, t.orig, t.len);  // the decrement and its store
        n += t.len;
        code[n++] = 0xE9;
        int32_t back = (int32_t)((int64_t)(site + t.len) - (int64_t)(code + n + 4));
        memcpy(code + n, &back, 4);
        n += 4;
        code[skipFixup] = (uint8_t)(n - skipFixup - 1);
        code[n++] = 0x9D;  // popfq
        code[n++] = 0xE9;
        back = (int32_t)((int64_t)(site + t.len) - (int64_t)(code + n + 4));
        memcpy(code + n, &back, 4);
        n += 4;

        int64_t rel = (int64_t)code - (int64_t)(site + 5);
        if (rel != (int32_t)rel) {
            mismatched++;
            continue;
        }
        uint8_t patch[16];
        memset(patch, 0x90, sizeof(patch));
        patch[0] = 0xE9;
        int32_t rel32 = (int32_t)rel;
        memcpy(patch + 1, &rel32, 4);
        if (!writeProtected(site, patch, t.len)) {
            mismatched++;
            continue;
        }
        cur = code + ((n + 15) & ~(size_t)15);
        g_timerPatched++;
    }
    if (mismatched) {
        logf("action timers: %d of %d sites patched, %d did not match this build",
             g_timerPatched, total, mismatched);
    } else {
        logf("action timers: all %d sites patched", g_timerPatched);
    }
}

static uint8_t actionTimerLogicalMask() {
    if (g_cfg.fixActionTimers && g_fps60 && !g_timerFixMuted && !g_cfg.passthrough) {
        return g_fpsImmsFast ? 3 : 1;
    }
    return 0;
}

// The tick hook owns the skip byte. Keep a fail-open value without the hook.
static void updateActionTimers() {
    if (!g_timerMask) {
        return;
    }
    g_timerLogicalMask = actionTimerLogicalMask();
    if (!g_fcHooked) {
        *g_timerMask = 0;
    }
    static uint8_t lastLogged = 0;
    if (lastLogged != g_timerLogicalMask) {
        lastLogged = g_timerLogicalMask;
        logf("action timers -> %s", lastLogged ? "real time" : "stock (fast at 60 fps)");
    }
}

// ---------------------------------------------------------------------------
// The memory-operand half of the same countdown
//
// The table above is only the register form. When the compiler has no further
// use for the value it counts straight against memory and there is no load and
// no store to recognise:
//
//     dec   word ptr [rsi+0xE3C]
//     cmp   word ptr [rsi+0xE3C], 0
//     jg    still_running
//     inc   byte ptr [rsi+0xE36]      ... otherwise advance the sub-state
//
// That is another 423 sites over five duration fields, a third of them
// counting up toward a limit rather than down, and it is why so much of the
// game still ran at double speed with the register form alone.
//
// The flags need more care here, because the counter *is* the flag producer:
// 159 of these are a `dec` read directly by `jne`, plus a few `jns` and `je`.
// Restoring the flags the site was entered with would be meaningless, but the
// answer every one of those consumers wants on a skipped tick is the same --
// "not finished yet" -- so the skip path publishes exactly that with
// `test rsp, rsp`, which sets ZF=0 and SF=0 (rsp is never zero, and bit 63 is
// never set in user mode) and leaves the field alone. A timer sitting at zero
// therefore survives one more tick and expires on the next real decrement,
// which is the one-tick-later behaviour the fix exists to produce.
//
// src/memory_timers.h is generated by tools/find_memory_timers.py.
// ---------------------------------------------------------------------------

#include "memory_timers.h"

static int g_memTimerPatched = 0;

static void installMemoryTimers() {
    if (!g_cfg.fixActionTimers || !g_eng.main || !g_timerMask) {
        return;  // shares the skip byte with the register form
    }
    const int total = (int)(sizeof(kMemTimerSites) / sizeof(kMemTimerSites[0]));
    const size_t kStub = 48;  // aligned reservation per site
    size_t need = kStub * (size_t)total;
    uint8_t* cave = allocNear(g_eng.main, need);
    if (!cave) {
        logf("memory timers: no code cave near main.dll, not patched");
        return;
    }
    uint8_t* cur = cave;
    uint8_t* end = cave + need;
    int mismatched = 0;
    for (int i = 0; i < total; i++) {
        const MemTimerSite& t = kMemTimerSites[i];
        uint8_t* site = g_eng.main + t.rva;
        if (t.len < 5 || t.len > 8 || memcmp(site, t.orig, t.len) != 0) {
            mismatched++;
            continue;
        }
        if ((size_t)(end - cur) < kStub) {
            mismatched++;
            continue;
        }
        uint8_t* code = cur;
        size_t n = 0;
        if (!emitTimerGate(code, n)) {
            mismatched++;
            continue;
        }
        const size_t skipFixup = n - 1;
        memcpy(code + n, t.orig, t.len);  // the real count, and its real flags
        n += t.len;
        code[n++] = 0xE9;
        int32_t back = (int32_t)((int64_t)(site + t.len) - (int64_t)(code + n + 4));
        memcpy(code + n, &back, 4);
        n += 4;
        code[skipFixup] = (uint8_t)(n - skipFixup - 1);
        code[n++] = 0x48;  // test rsp, rsp  -- ZF=0, SF=0: "not finished yet"
        code[n++] = 0x85;
        code[n++] = 0xE4;
        code[n++] = 0xE9;
        back = (int32_t)((int64_t)(site + t.len) - (int64_t)(code + n + 4));
        memcpy(code + n, &back, 4);
        n += 4;

        int64_t rel = (int64_t)code - (int64_t)(site + 5);
        if (rel != (int32_t)rel) {
            mismatched++;
            continue;
        }
        uint8_t patch[8];
        memset(patch, 0x90, sizeof(patch));
        patch[0] = 0xE9;
        int32_t rel32 = (int32_t)rel;
        memcpy(patch + 1, &rel32, 4);
        if (!writeProtected(site, patch, t.len)) {
            mismatched++;
            continue;
        }
        cur = code + ((n + 15) & ~(size_t)15);
        g_memTimerPatched++;
    }
    if (mismatched) {
        logf("memory timers: %d of %d sites patched, %d did not match this build",
             g_memTimerPatched, total, mismatched);
    } else {
        logf("memory timers: all %d sites patched", g_memTimerPatched);
    }
}

// ---------------------------------------------------------------------------
// The ten doubly-compensated input windows
//
// The port's usual way of writing a frame-rate-independent input window is a
// raw constant shifted by the 60 fps flag:
//
//     mov ebx, 5
//     shl ebx, cl                  ; cl = main+0xB6AC40, 0 at 30 fps, 1 at 60
//     shl ebx, 0x10
//     call cPad::ActSet
//
// Ten sites in the player code compute the same window arithmetically instead,
// from the fps byte, and then shift it as well:
//
//     movzx ecx, byte ptr [fps]    ; 30 or 60
//     mov   eax, 0x88888889
//     mul   ecx
//     mov   ecx, dword ptr [shift]
//     shr   edx, 4                 ; edx = fps / 30
//     lea   ebx, [rdx + rdx*2]     ; ebx = 3 * (fps / 30)   <- already scaled
//     shl   ebx, cl                ;                        <- scaled again
//
// Three ticks at 30 fps become twelve at 60, which is twice the real time, and
// at 120 they would become forty-eight, which is four times it. The `fps / 30`
// term is the correct conversion on its own, so the fix is to drop the shift:
// two bytes per site, `shl ebx, cl` -> `nop`, with no cave and nothing to
// relocate. It shares the action timer toggle, because it is the same kind of
// mistake about the same kind of quantity.
// ---------------------------------------------------------------------------

static const uint32_t kInputWindowRvas[] = {
    0x3C1BA0, 0x3C1BD4, 0x3C1C66, 0x3C1C9A, 0x3C1CD2,
    0x3C1D06, 0x3C1D7C, 0x3C1DB0, 0x3C5F58, 0x3C5F8C,
};
static const uint8_t kInputWindowOrig[2] = {0xD3, 0xE3};  // shl ebx, cl
static const uint8_t kInputWindowNop[2] = {0x66, 0x90};   // xchg ax, ax

static int g_inputWindowOk = 0;
static bool g_inputWindowNopped = false;

static void checkInputWindows() {
    if (!g_cfg.fixInputWindows || !g_eng.main) {
        return;
    }
    for (uint32_t rva : kInputWindowRvas) {
        const uint8_t* site = g_eng.main + rva;
        if (memcmp(site, kInputWindowOrig, 2) != 0 &&
            memcmp(site, kInputWindowNop, 2) != 0) {
            logf("input windows: main+%X is not the expected shift, not patched", rva);
            g_inputWindowOk = 0;
            return;
        }
    }
    g_inputWindowOk = (int)(sizeof(kInputWindowRvas) / sizeof(kInputWindowRvas[0]));
    logf("input windows: %d doubly-compensated sites found", g_inputWindowOk);
}

// Called from the watcher alongside the action timers, and gated the same way.
static void updateInputWindows() {
    if (!g_inputWindowOk) {
        return;
    }
    bool want = g_cfg.fixInputWindows && g_fps60 && !g_timerFixMuted;
    if (want == g_inputWindowNopped) {
        return;
    }
    const uint8_t* bytes = want ? kInputWindowNop : kInputWindowOrig;
    for (uint32_t rva : kInputWindowRvas) {
        writeProtected(g_eng.main + rva, bytes, 2);
    }
    g_inputWindowNopped = want;
    logf("input windows -> %s", want ? "real time" : "stock (double-scaled at 60 fps)");
}

// ---------------------------------------------------------------------------
// The third encoding of the same countdown
//
// A handler that needs the value from *before* the count cannot use `dec`,
// because `dec` clobbers the flags it is about to branch on and overwrites the
// value it still needs. The compiler emits `lea` instead:
//
//     movzx eax, word ptr [rdx+0xE3C]
//     lea   eax, [rcx - 1]             <- new = old - 1, flags untouched
//     mov   word ptr [rdx+0xE3C], ax
//     test  cx, cx                     <- ... and the branch tests the OLD value
//     jne   still_running
//
// 106 more sites, and neither instruction touches the flags, so the stub only
// has to preserve them across its own parity test. The `test`/`cmp` that
// follows reads the untouched load register, so on a skipped tick it behaves
// exactly as though the tick had not happened.
//
// The one thing it does need is the register. The `lea` writes a different
// register from the one it reads -- at all 106 sites -- and at a few of them the
// branch tests that destination rather than the load register. Leaving it alone
// on a skipped tick would compare stale contents, so the skip path copies the
// old value into it with a synthesised `mov dst, src`. The destination then
// holds exactly what the field holds, one tick behind, which is the whole point
// of the fix, and it makes the patch safe at every site whatever reads that
// register afterwards.
//
// src/lea_timers.h is generated by tools/find_lea_timers.py.
// ---------------------------------------------------------------------------

#include "lea_timers.h"

static int g_leaTimerPatched = 0;

static void installLeaTimers() {
    if (!g_cfg.fixActionTimers || !g_eng.main || !g_timerMask) {
        return;  // shares the skip byte with the register form
    }
    const int total = (int)(sizeof(kLeaTimerSites) / sizeof(kLeaTimerSites[0]));
    const size_t kStub = 48;  // aligned reservation per site
    size_t need = kStub * (size_t)total;
    uint8_t* cave = allocNear(g_eng.main, need);
    if (!cave) {
        logf("lea timers: no code cave near main.dll, not patched");
        return;
    }
    uint8_t* cur = cave;
    uint8_t* end = cave + need;
    int mismatched = 0;
    for (int i = 0; i < total; i++) {
        const LeaTimerSite& t = kLeaTimerSites[i];
        uint8_t* site = g_eng.main + t.rva;
        if (t.len < 5 || t.len > 11 || t.dstReg > 15 || t.srcReg > 15 ||
            memcmp(site, t.orig, t.len) != 0) {
            mismatched++;
            continue;
        }
        if ((size_t)(end - cur) < kStub) {
            mismatched++;
            continue;
        }
        uint8_t* code = cur;
        size_t n = 0;
        code[n++] = 0x9C;  // pushfq: the displaced pair preserves flags
        if (!emitTimerGate(code, n)) {
            mismatched++;
            continue;
        }
        const size_t skipFixup = n - 1;
        code[n++] = 0x9D;  // popfq
        memcpy(code + n, t.orig, t.len);  // the lea and its store
        n += t.len;
        code[n++] = 0xE9;
        int32_t back = (int32_t)((int64_t)(site + t.len) - (int64_t)(code + n + 4));
        memcpy(code + n, &back, 4);
        n += 4;
        code[skipFixup] = (uint8_t)(n - skipFixup - 1);
        code[n++] = 0x9D;  // popfq
        // mov dstReg32, srcReg32 -- the old value, so the register and the
        // field stay in agreement on a skipped tick
        if (t.srcReg >= 8 || t.dstReg >= 8) {
            code[n++] = (uint8_t)(0x40 | ((t.srcReg >= 8) ? 4 : 0) |
                                  ((t.dstReg >= 8) ? 1 : 0));
        }
        code[n++] = 0x89;
        code[n++] = (uint8_t)(0xC0 | ((t.srcReg & 7) << 3) | (t.dstReg & 7));
        code[n++] = 0xE9;
        back = (int32_t)((int64_t)(site + t.len) - (int64_t)(code + n + 4));
        memcpy(code + n, &back, 4);
        n += 4;

        int64_t rel = (int64_t)code - (int64_t)(site + 5);
        if (rel != (int32_t)rel) {
            mismatched++;
            continue;
        }
        uint8_t patch[11];
        memset(patch, 0x90, sizeof(patch));
        patch[0] = 0xE9;
        int32_t rel32 = (int32_t)rel;
        memcpy(patch + 1, &rel32, 4);
        if (!writeProtected(site, patch, t.len)) {
            mismatched++;
            continue;
        }
        cur = code + ((n + 15) & ~(size_t)15);
        g_leaTimerPatched++;
    }
    if (mismatched) {
        logf("lea timers: %d of %d sites patched, %d did not match this build",
             g_leaTimerPatched, total, mismatched);
    } else {
        logf("lea timers: all %d sites patched", g_leaTimerPatched);
    }
}

// ---------------------------------------------------------------------------
// The mode byte, and why 120 fps made Amaterasu skate
//
// The engine does not always ask the time scale what frame rate it is running
// at. Often it tests the *mode byte* at main+0xB6AC45, which is 2 for the 30 fps
// configuration and 1 for the fast one -- and the patch's 120 fps mode leaves it
// at 1, because 1 is what selects the fast configuration at all. Every site
// that reads the mode byte and picks a hard-coded 60 fps constant therefore
// keeps handing out the 60 fps value at 120 fps.
//
// The one that shows is the per-tick motion advance at main+0x4B9C89:
//
//     cmp   byte ptr [rip+modeByte], 1
//     jne   thirty
//     movss xmm7, dword ptr [rip+0.5]      <- the fast path, hard-coded
//   thirty:
//     movaps xmm7, xmm8                    ; = 1.0
//
// At 120 fps the world advances a quarter step per frame while animation
// advances a half step, so Amaterasu covers ground twice as fast as her legs
// move. That is the skating.
//
// It is not one constant. The port ships a complete pre-computed damping table
// at main+0x7A8150: pairs of `{k**0.5, k}` for k = 0.99, 0.98 ... 0.05 and the
// matching growth factors up to 1.9, indexed by `(mode - 1) * 4`. It is the same
// square root this patch derives for its own decay factors, except the engine
// did it for itself, for every constant it uses -- and then only for two frame
// rates. At 120 fps all 60 entries return the 60 fps root, so everything damped
// through the table bleeds off at half the rate it should.
//
// Both are corrected the same way, by the exponent the engine's own table
// implies: `k ** timeScale`, which reproduces the shipped value exactly at
// 60 fps and gives the right one at 120. The table slots are rewritten in place;
// the 0.5 is a shared .rdata constant that hundreds of unrelated instructions
// read, so those six sites are retargeted at a private copy instead.
//
// src/mode_constants.h is generated by tools/find_mode_constants.py.
// ---------------------------------------------------------------------------

#include "mode_constants.h"

static float* g_modeHalf = nullptr;   // the private 0.5 the selects now read
static int g_modeSelectsPatched = 0;
static int g_modeTablesOk = 0;
static float g_modeTableTs = 0.0f;    // the exponent the table currently holds
static bool g_modeTablesDirectWrite = false;  // the tables' pages take a plain store

// Every page of [lo, hi) committed and writable as it stands, so a per-tick
// store needs no VirtualProtect. Image data pages not yet written are
// copy-on-write, which a store turns into a private read-write page.
static bool directWritable(const void* lo, const void* hi) {
    const uint8_t* p = (const uint8_t*)((uintptr_t)lo & ~(uintptr_t)0xFFF);
    while (p < (const uint8_t*)hi) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
            return false;
        }
        DWORD prot = mbi.Protect & 0xFF;
        if (prot != PAGE_READWRITE && prot != PAGE_EXECUTE_READWRITE && prot != PAGE_WRITECOPY &&
            prot != PAGE_EXECUTE_WRITECOPY) {
            return false;
        }
        p = (const uint8_t*)mbi.BaseAddress + mbi.RegionSize;
    }
    return true;
}

static void installModeConstants() {
    if (!g_cfg.fixModeConstants || !g_eng.main) {
        return;
    }
    const int total = (int)(sizeof(kModeTables) / sizeof(kModeTables[0]));
    int matched = 0;
    for (const ModeTable& t : kModeTables) {
        if (*(const float*)(g_eng.main + t.rva) == t.fast) {
            matched++;
        }
    }
    if (matched != total) {
        logf("mode constants: %d of %d damping entries matched, not patched",
             matched, total);
        return;
    }
    g_modeTablesOk = total;
    {
        uint32_t lo = kModeTables[0].rva, hi = kModeTables[0].rva;
        for (const ModeTable& t : kModeTables) {
            lo = t.rva < lo ? t.rva : lo;
            hi = t.rva > hi ? t.rva : hi;
        }
        g_modeTablesDirectWrite = directWritable(g_eng.main + lo, g_eng.main + hi + 4);
    }

    uint8_t* cave = allocNear(g_eng.main, sizeof(float) * 4);
    if (!cave) {
        logf("mode constants: no data cave near main.dll, selects not retargeted");
    } else {
        g_modeHalf = (float*)cave;
        *g_modeHalf = 0.5f;
        for (const ModeSelect& sel : kModeSelects) {
            uint8_t* site = g_eng.main + sel.rva;
            if (memcmp(site, sel.orig, sizeof(sel.orig)) != 0) {
                continue;
            }
            int64_t rel = (int64_t)(uint8_t*)g_modeHalf - (int64_t)(site + 8);
            if (rel != (int32_t)rel) {
                continue;
            }
            int32_t disp = (int32_t)rel;
            if (writeProtected(site + 4, &disp, sizeof(disp))) {
                g_modeSelectsPatched++;
            }
        }
    }
    logf("mode constants: %d damping entries verified, %d of %d selects retargeted%s",
         g_modeTablesOk, g_modeSelectsPatched,
         (int)(sizeof(kModeSelects) / sizeof(kModeSelects[0])),
         g_modeTablesDirectWrite ? "" : "; tables need a protection change per write");
}

// VariableDt: per tick on the game thread, ts changing every tick. The wanted
// values are recomputed only when (on, ts) changes, written with a plain store
// where the pages allow it, and logged only when the fix turns on or off.
static void updateModeConstantsVariable(bool on, float ts) {
    static const int kN = (int)(sizeof(kModeTables) / sizeof(kModeTables[0]));
    static float want[kN];
    static bool cached = false, cachedOn = false, loggedOn = false, logged = false;
    static float cachedTs = 0.0f;
    if (!cached || cachedOn != on || cachedTs != ts) {
        bool stock = (ts >= 0.499f && ts <= 0.501f);
        for (int i = 0; i < kN; i++) {
            want[i] = stock ? kModeTables[i].fast : powf(kModeTables[i].stock, ts);
        }
        cached = true;
        cachedOn = on;
        cachedTs = ts;
    }
    int fixed = 0;
    for (int i = 0; i < kN; i++) {
        float* slot = (float*)(g_eng.main + kModeTables[i].rva);
        if (*(volatile float*)slot != want[i]) {
            if (g_modeTablesDirectWrite) {
                *(volatile float*)slot = want[i];
            } else {
                writeProtected(slot, &want[i], sizeof(float));
            }
            fixed++;
        }
    }
    if (fixed && (!logged || loggedOn != on)) {
        logf("mode constants -> %s (k^ts per tick, %d damping entries)",
             on ? "following the frame clock" : "shipped", fixed);
        logged = true;
        loggedOn = on;
    }
    g_modeTableTs = ts;
    updateTurnPairs();
    updateCameraFollow(on, ts);
}

// Called from the watcher. At 60 fps every value here is exactly what the game
// shipped, so this only ever does anything at 120.
static void updateModeConstants() {
    if (!g_modeTablesOk && !g_modeHalf) {
        return;
    }
    bool on = g_cfg.fixModeConstants && g_fps60 && !g_speedFixMuted;
    // the ladder's value, not the engine's: see patchTimeScale()
    float ts = on ? patchTimeScale() : 0.5f;
    if (g_modeHalf && *g_modeHalf != ts) {
        *g_modeHalf = ts;
    }
    if (!g_modeTablesOk) {
        return;
    }
    if (g_cfg.variableDt) {
        updateModeConstantsVariable(on, ts);
        return;
    }
    bool stock = (ts >= 0.499f && ts <= 0.501f);
    int fixed = 0;
    for (const ModeTable& t : kModeTables) {
        float* slot = (float*)(g_eng.main + t.rva);
        // at 60 fps put the shipped bytes back rather than recomputing a value
        // that could differ from them in the last bit
        float want = stock ? t.fast : powf(t.stock, ts);
        if (*slot != want) {
            writeProtected(slot, &want, sizeof(want));
            fixed++;
        }
    }
    if (fixed && g_modeTableTs != ts) {
        logf("mode constants -> k^%.2f applied to %d damping entries",
             (double)ts, fixed);
    }
    g_modeTableTs = ts;
    // the turn callers' private copies of some of these entries follow them
    // while the turn hook is not converting
    updateTurnPairs();
    // and the player camera's mirror of the entries its blends read
    updateCameraFollow(on, ts);
}


// ---------------------------------------------------------------------------
// The integer half of the mode-byte family
//
// The damping tables above are the float side. There is an integer side, and a
// float scan could never have found it, because the per-mode "table" is the
// instruction itself:
//
//     cmp   byte ptr [B6AC45], 1
//     ...
//     jne   skip
//     add   eax, eax          <- the entire table, as one instruction
//   skip:
//     ret
//
// and, where the compiler wanted branchless code,
//
//     cmp   byte ptr [B6AC45], 1
//     sete  al
//     inc   eax               <- eax = 1 or 2
//     imul  eax, <n>
//
// Both are `n * (mode == 1 ? 2 : 1)`, and at all seven sites n is a duration in
// ticks: the four track-length getters of the UI layout player (colour,
// position, rotation, scale), the compare that finds the current keyframe,
// the span a keyframe interpolates over, and the length of a motion blend in
// the player's own animation handler. The mode byte is 1 at 120 fps too, so
// every one of them still doubles where it now needs to quadruple, and each
// runs at exactly twice the speed it should.
//
// The fix replaces the hard-coded 2 with a dword the patch holds, so the stub
// is bit-for-bit stock whenever that dword is 2. That is worth saying plainly:
// at 60 fps, at 30, and whenever the fix is muted, these detours compute
// precisely what the shipped instructions computed -- which is why they are
// safe to leave installed rather than toggled in and out of the code.
//
// src/mode_multipliers.h is generated by tools/find_mode_multipliers.py.
// ---------------------------------------------------------------------------

#include "mode_multipliers.h"

static int32_t* g_modeMult = nullptr;  // 2 in 60 fps mode, 4 in 120 fps mode
static int g_modeMultPatched = 0;

static void installModeMultipliers() {
    if (!g_cfg.fixModeMultipliers || !g_eng.main) {
        return;
    }
    const int total = (int)(sizeof(kModeMults) / sizeof(kModeMults[0]));
    uint8_t* cave = allocNear(g_eng.main, 4096);
    if (!cave) {
        logf("mode multipliers: no cave near main.dll");
        return;
    }
    g_modeMult = (int32_t*)cave;
    *g_modeMult = 2;  // stock
    uint8_t* cur = cave + 16;
    uint8_t* end = cave + 4096;

    for (const ModeMult& mm : kModeMults) {
        uint8_t* site = g_eng.main + mm.rva;
        if (memcmp(site, mm.orig, mm.len) != 0) {
            continue;
        }
        if (cur + 64 > end) {
            break;
        }
        uint8_t* stub = cur;
        uint8_t code[64];
        int n = 0;
        int jneFix = -1;
        int jmpFix = -1;

        auto relMult = [&](int at) {
            int32_t d = (int32_t)((uint8_t*)g_modeMult - (stub + at + 4));
            memcpy(code + at, &d, 4);
        };
        auto jmpTo = [&](uint32_t rva) {
            code[n++] = 0xE9;
            int32_t d = (int32_t)((g_eng.main + rva) - (stub + n + 4));
            memcpy(code + n, &d, 4);
            n += 4;
        };

        switch (mm.shape) {
            case kMultImulEax:
                memcpy(code + n, mm.orig, mm.len);
                n += mm.len;
                code[n++] = 0x75;
                jneFix = n;
                code[n++] = 0;  // jne L
                code[n++] = 0x0F;
                code[n++] = 0xAF;
                code[n++] = 0x05;
                relMult(n);
                n += 4;  // imul eax, [mult]
                code[jneFix] = (uint8_t)(n - jneFix - 1);  // L:
                jmpTo(mm.resume);
                break;
            case kMultMovsxEdx:
                memcpy(code + n, mm.orig, 4);  // movsx edx, [...]
                n += 4;
                code[n++] = 0x75;
                jneFix = n;
                code[n++] = 0;  // jne L
                code[n++] = 0x89;
                code[n++] = 0xD0;  // mov eax, edx
                code[n++] = 0x0F;
                code[n++] = 0xAF;
                code[n++] = 0x05;
                relMult(n);
                n += 4;  // imul eax, [mult]
                jmpTo(mm.resume);
                code[jneFix] = (uint8_t)(n - jneFix - 1);  // L:
                jmpTo(mm.altResume);
                break;
            case kMultSeteR9:
                code[n++] = 0x75;
                jneFix = n;
                code[n++] = 0;  // jne L
                code[n++] = 0x44;
                code[n++] = 0x8B;
                code[n++] = 0x0D;
                relMult(n);
                n += 4;  // mov r9d, [mult]
                code[n++] = 0xEB;
                jmpFix = n;
                code[n++] = 0;  // jmp M
                code[jneFix] = (uint8_t)(n - jneFix - 1);  // L:
                code[n++] = 0x41;
                code[n++] = 0xB9;  // mov r9d, 1
                {
                    int32_t one = 1;
                    memcpy(code + n, &one, 4);
                    n += 4;
                }
                code[jmpFix] = (uint8_t)(n - jmpFix - 1);  // M:
                jmpTo(mm.resume);
                break;
            case kMultSeteEbx:
                code[n++] = 0x75;
                jneFix = n;
                code[n++] = 0;  // jne L
                code[n++] = 0x8B;
                code[n++] = 0x1D;
                relMult(n);
                n += 4;  // mov ebx, [mult]
                code[n++] = 0xEB;
                jmpFix = n;
                code[n++] = 0;  // jmp M
                code[jneFix] = (uint8_t)(n - jneFix - 1);  // L:
                code[n++] = 0xBB;  // mov ebx, 1
                {
                    int32_t one = 1;
                    memcpy(code + n, &one, 4);
                    n += 4;
                }
                code[jmpFix] = (uint8_t)(n - jmpFix - 1);  // M:
                memcpy(code + n, mm.orig + 3, 4);  // the displaced lea
                n += 4;
                jmpTo(mm.resume);
                break;
            case kMultCmp2Eax:
                memcpy(code + n, mm.orig, mm.len);
                n += mm.len;
                code[n++] = 0x83;
                code[n++] = 0xF8;
                code[n++] = 0x02;  // cmp eax, 2
                code[n++] = 0x75;
                jneFix = n;
                code[n++] = 0;  // jne L
                code[n++] = 0x8B;
                code[n++] = 0x05;
                relMult(n);
                n += 4;  // mov eax, [mult]
                code[jneFix] = (uint8_t)(n - jneFix - 1);  // L:
                jmpTo(mm.resume);
                break;
            default:
                continue;
        }
        memcpy(stub, code, (size_t)n);
        cur += (n + 15) & ~15;

        uint8_t patch[16];
        memset(patch, 0x90, sizeof(patch));
        patch[0] = 0xE9;
        int32_t rel = (int32_t)(stub - (site + 5));
        memcpy(patch + 1, &rel, 4);
        if (writeProtected(site, patch, mm.len)) {
            g_modeMultPatched++;
        }
    }
    logf("mode multipliers: %d of %d integer x2 sites patched", g_modeMultPatched, total);
}

// 2 reproduces the shipped instruction exactly, so that is the value whenever
// the fix is not wanted.
static void updateModeMultipliers() {
    if (!g_modeMult) {
        return;
    }
    bool on = g_cfg.fixModeMultipliers && g_fps60 && !g_timerFixMuted;
    int32_t want = (!g_cfg.variableDt && on && g_fpsImmsFast) ? 4 : 2;
    if (*g_modeMult != want) {
        *g_modeMult = want;
        logf("mode multipliers -> x%d", want);
    }
}

// ---------------------------------------------------------------------------
// Frame-counter rate gates
//
// Repeating effects are not timed by a per-object countdown at all. They are
// throttled straight off the global frame counter:
//
//     test byte ptr [rip+frameCounter], 7
//     jne  skip
//     ...                     ; every eighth frame: spawn the dust, the spark
//   skip:
//
// The mask is a tick count like any other duration, so every footstep puff,
// trail spark, ripple and aura pulse in the game appears twice as often at
// 60 fps and would appear four times as often at 120. Two sites in pl01 write
// the same throttle as `frameCounter % (fps / 2)`, which does follow the frame
// rate -- the same story as the per-mode decay table, where the port worked out
// the right answer once and left every other instance alone.
//
// The fix leaves the mask alone and moves the read instead: each test's
// 4-byte displacement goes, at install, to G30 (slot kFcG30GatesSlot of the
// counter page below), which the per-tick hook keeps as a count of 30 Hz
// ticks on the tick one lands and all ones on every other tick. `test byte
// [G30], mask` then passes once per (mask + 1) 30 Hz ticks, whatever the
// frame rate, and with the fix off G30 is the frame counter itself, so the
// test is stock. Every site is the memory form, whose only effect is on the
// flags the `jne` reads. Four further sites load the counter into a register
// and go on to use that register; frame_clocks.h has those.
//
// Under VariableDt a 30 Hz tick is the frame clock's pulse30; at a fixed rate
// it is a tick with fc a multiple of N = fps / 30, and G30 = fc / N there:
// exactly the old widened mask ((mask + 1) N - 1), one rewrite for both.
//
// src/frame_gates.h is generated by tools/find_frame_gates.py.
// ---------------------------------------------------------------------------

#include "frame_gates.h"

static const int kFrameGateCount = (int)(sizeof(kFrameGates) / sizeof(kFrameGates[0]));
static const uint8_t kFrameGateDispOff = 2;  // F6 05 d32 imm8: the displacement
static int g_frameGateOk = 0;                // sites retargeted (installFrameClocks)

// ---------------------------------------------------------------------------
// Frame-counter oscillators
//
// The other way the frame counter is read is as an angle. Menus, pickups and
// the enemy marker pulse by feeding it straight into a sine:
//
//     mov  eax, dword ptr [rip+frameCounter]
//     lea  ecx, [rax + rax*4]
//     add  ecx, ecx                       ; ecx = frame * 10
//     ...                                 ; ecx % 360
//     cvtsi2ss xmm0, rax
//     call sin
//
// Ten degrees a frame is a 36-frame cycle: 1.2 s at 30 fps, 0.6 s at 60, 0.3 s
// at 120. This is most of what was left of "the interface still looks hurried".
//
// Widening a mask does not work here, because the value is used rather than
// tested, so these 22 reads are retargeted instead -- the same displacement-only
// rewrite the phase steps and decay factors use -- to a private dword the patch
// keeps at the stock rate of the current context (see updateSlowFrame). The
// copy is *derived* from the counter rather than accumulated, so it cannot
// drift; it is
// refreshed from the present hook, once per presented frame, and again from the
// watcher in case the hook is not installed. Nothing else that reads the
// counter is touched: not the rate gates, not the `frame % (fps / 2)`
// throttles, and not the "have I already run this frame" comparisons, which
// must keep seeing the real value.
//
// objScroll was excluded here on the belief that it bumps the counter by one
// around a nested update. It does not: the bump (main+35B2C8) is in its init,
// around a loop that never reads the counter, and its second layer's offset is
// the `+ 180` in its own formula. Its reads are in frame_clocks.h instead.
//
// src/frame_phases.h is generated by tools/find_frame_phases.py.
// ---------------------------------------------------------------------------

#include "frame_phases.h"

// The page both frame-counter families read from: the counters (the first of
// which is this family's copy) at the start, the per-tick hook's stub after
// them (see "Frame-counter clocks" below). Every counter starts as the frame
// counter itself.
//
// Slots: 0 S, 1 U, 2..8 the hold counters H(P, e) (frame_clocks.h), and then
//   9  G30 for frame_gates.h's tests, 10 G30 for frame_clocks.h's mask gates:
//      the 30 Hz-tick count on a 30 Hz tick, all ones between, the frame
//      counter with the fix off (each with its own key: FixFrameGates and
//      FixFrameClocks)
//   11 vfc30 and 12 skip30, for frame_clocks.h's staggered gates (`add eax,
//      [counter]` on a per-object phase, where all ones would wrap the sum):
//      the 30 Hz-tick count, and 1 on the ticks that are not a 30 Hz tick
//      (the frame counter and 0 with the fix off)
static const size_t kFcSlotCount = 16;
static const size_t kFcG30GatesSlot = 9;
static const size_t kFcG30ClockSlot = 10;
static const size_t kFcVfc30Slot = 11;
static const size_t kFcSkip30Slot = 12;
static const size_t kFcStubOff = 0x100;
static const size_t kFcGateStubOff = 0x200;  // frame_clocks.h's detoured gates
static const size_t kFcGateStubSize = 48;    // one per kFrameClockGates entry
static uint8_t* g_fcPage = nullptr;

static uint32_t* frameClockSlots() {
    if (!g_fcPage && g_eng.main && g_eng.frameCounter) {
        g_fcPage = allocNear(g_eng.main, 4096);
        if (g_fcPage) {
            uint32_t now = *(volatile uint32_t*)g_eng.frameCounter;
            for (size_t i = 0; i < kFcSlotCount; i++) {
                ((uint32_t*)g_fcPage)[i] = now;
            }
        }
    }
    return (uint32_t*)g_fcPage;
}

static uint32_t* g_slowFrame = nullptr;  // what the retargeted reads see
static int g_framePhasePatched = 0;

static void installFramePhases() {
    if (!g_cfg.fixFramePhases || !g_eng.main || !g_eng.frameCounter) {
        return;
    }
    g_slowFrame = frameClockSlots();
    if (!g_slowFrame) {
        logf("frame phases: no data cave near main.dll, not patched");
        return;
    }
    const int total = (int)(sizeof(kFramePhases) / sizeof(kFramePhases[0]));
    int mismatched = 0;
    for (int i = 0; i < total; i++) {
        const FramePhase& f = kFramePhases[i];
        uint8_t* site = g_eng.main + f.rva;
        if (memcmp(site, f.orig, f.len) != 0) {
            mismatched++;
            continue;
        }
        int64_t rel = (int64_t)(uint8_t*)g_slowFrame - (int64_t)(site + f.len);
        if (rel != (int32_t)rel) {
            mismatched++;
            continue;
        }
        int32_t disp = (int32_t)rel;
        if (!writeProtected(site + f.dispOff, &disp, sizeof(disp))) {
            mismatched++;
            continue;
        }
        g_framePhasePatched++;
    }
    if (mismatched) {
        logf("frame phases: %d of %d oscillators retargeted, %d did not match this build",
             g_framePhasePatched, total, mismatched);
    } else {
        logf("frame phases: all %d oscillators retargeted", g_framePhasePatched);
    }
}

// The copy runs at the stock rate of the context the game is in. That is not
// always 30: the options pages and the memory-card screen, where 9 of the 22
// oscillators live, run at 60 in the stock game (the tracer session measured
// it, and the shadow mode byte reports it live). So at 120 fps the copy steps
// once per 4 ticks in play but once per 2 there, and at 60 fps once per 2 and
// once per tick. A single `frameCounter >> shift` pulsed those menus at half
// their stock speed.
//
// Changing the divisor of `frameCounter / N` would jump the phase, so the copy
// is `base + (frameCounter - frame0) / N`, rebased whenever N changes: derived
// from the counter between changes, so it cannot drift, and continuous across
// them. With the fix off it is the counter itself, as in the stock game.
static SRWLOCK g_slowLock = SRWLOCK_INIT;
static uint32_t g_slowBase = 0;   // the copy's value at the last rebase
static uint32_t g_slowFc0 = 0;    // the counter at the last rebase
static uint32_t g_slowN = 0;      // ticks per step; 0 while the fix is off

static void updateSlowFrame() {
    // once the per-tick hook is in (FixFrameClocks), it keeps the copy, on the
    // exact tick the counter changes; this is the fallback without it
    if (!g_slowFrame || !g_eng.frameCounter || g_fcHooked) {
        return;
    }
    // the present hook and the watcher both call this; whichever comes second
    // skips, the other one has just done it
    if (!TryAcquireSRWLockExclusive(&g_slowLock)) {
        return;
    }
    uint32_t now = *(volatile uint32_t*)g_eng.frameCounter;
    uint32_t n = 0;
    // under VariableDt the rate is not fps / 30 of anything: without the tick
    // hook's pulses the copy stays the stock counter
    if (g_cfg.fixFramePhases && g_fps60 && !g_timerFixMuted && !g_cfg.variableDt) {
        uint32_t fps = g_fpsImmsFast ? 120u : 60u;
        bool stock60 = g_shadowOn && *g_shadowMode == 1;
        n = fps / (stock60 ? 60u : 30u);
    }
    // rebase when N changes, and if the counter ever runs backwards
    int32_t since = (int32_t)(now - g_slowFc0);
    if (n != g_slowN || since < 0) {
        g_slowBase = g_slowN ? g_slowBase + (since > 0 ? (uint32_t)since / g_slowN : 0) : now;
        g_slowFc0 = now;
        g_slowN = n;
    }
    *g_slowFrame = n ? g_slowBase + (now - g_slowFc0) / n : now;
    ReleaseSRWLockExclusive(&g_slowLock);
}

// Offline self-test, driven by tools/verify_shadow_mode.py: runs the copy
// against a counter of its own through every combination of fps mode and
// stock context, one tick at a time, and writes what it produced
// (tick,fps,shadow,active,counter,copy) for the script to check the rates,
// the continuity across switches and the identity with the fix off.
extern "C" __declspec(dllexport) int OkamiSlowFrameSelfTest(const char* outDir) {
    const FixedRateScope fixedRate;
    static uint32_t counter = 1000;
    static uint32_t copy = 0;
    static uint8_t shadow = 2;
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\slow_frame.csv", outDir);
    FILE* f = fopen(path, "w");
    if (!f) {
        return 2;
    }
    g_eng.frameCounter = &counter;
    g_slowFrame = &copy;
    g_shadowMode = &shadow;
    g_shadowOn = true;
    g_cfg.fixFramePhases = true;
    g_timerFixMuted = 0;
    // fps: 120, 60, or 30 (the fix off); shadow: the stock game's mode byte
    static const struct { int ticks, fps, shadow; } kSegs[] = {
        {400, 120, 2}, {400, 120, 1}, {401, 120, 2}, {403, 60, 2}, {400, 60, 1},
        {399, 30, 2},  {400, 120, 2}, {7, 120, 1},   {9, 120, 2},  {400, 60, 2},
        {400, 120, 1}, {400, 30, 1},  {400, 120, 1},
    };
    fprintf(f, "tick,fps,shadow,active,counter,copy\n");
    int tick = 0;
    for (const auto& s : kSegs) {
        g_fps60 = s.fps != 30;
        g_fpsImmsFast = s.fps == 120;
        shadow = (uint8_t)s.shadow;
        for (int i = 0; i < s.ticks; i++, tick++) {
            counter++;
            updateSlowFrame();
            fprintf(f, "%d,%d,%d,%d,%u,%u\n", tick, s.fps, s.shadow, g_slowN ? 1 : 0, counter,
                    copy);
        }
    }
    fclose(f);
    return 0;
}

// ---------------------------------------------------------------------------
// Frame-counter clocks (family F5)
//
// Everything else that reads the frame counter as a clock. Gates, rather than
// phases, are what make this different from the oscillators above:
//
//     mov  eax, 0x88888889
//     mul  dword ptr [rip+frameCounter]
//     shr  edx, 3
//     imul eax, edx, 15
//     cmp  dword ptr [rip+frameCounter], eax
//     jne  skip                        ; every 15th tick: the player's sparkle
//
// A copy stepping once per N ticks (S) is right for a phase but wrong for a
// gate: it sits on a multiple of 15 for N ticks in a row, so the gate fires N
// times. And unlike a `test byte [counter], 7` a modulus cannot be widened in
// place: 15 x 4 is still an imm8, but the loading screen's `% 10` is built from
// lea/add and 90 x 4 is not. So each gate's read goes to a hold counter
// H(P, e): S, except that on the ticks of a stock tick after its first, a
// value that is e mod P is held back to the one before it. The gate then fires
// once per stock tick, and every other residue reads exactly as S -- which is
// what lets the loading screen's `fc % 10` drive its dots (== 0, an event)
// and its rhythm window ({0, 1, 8, 9}, which 9 is still inside) from one read.
//
// That is only exact if the counters change on the very tick the engine's
// counter does. So they are kept by a hook on flower_tick's own
// `inc dword [frameCounter]` (main+4B651E), not from the present hook: the
// stub runs the increment, saves every volatile register, the flags and
// xmm0-5, and calls frameClockOnTick. PLAN step 0.2's per-tick hook, first
// user.
//
// Also here:
//   U   the loading screen's elapsed windows, `(counter - stamp) < 480 / mode`:
//       the mode byte is pinned at 1, so they count 60 Hz-configuration ticks
//   the mask gates frame_gates.h's search missed (a `test` in a register, or
//   with an instruction between it and its branch), widened the same way.
//
// Every read is retargeted once at install and never touched again: with the
// fix off each counter is the frame counter itself, so the read is stock.
//
// That puts U back on the frame counter's own values whenever the fix goes
// off, and the loading screen keeps stamps of U (main+B31984/B31988) across
// it: after a while at 120 fps U is hundreds of ticks behind the counter, and
// an F9 or F6 inside a loading window made its stamp that much older in one
// tick, which expired the window or finished the fade at once. U's rate
// changes too: 60 Hz-configuration ticks with the fix on; with it off the
// counter's own, which is the patched 60 or 120, or in the stock game (F9)
// the stock game's own rate, 60 in its mode-1 contexts (options, memory card,
// pause, title) and 30 elsewhere. So whenever the patch changes U's
// coordinates or rate the hook moves each stamp to keep the time since it, in
// seconds, what it was (frameClockRebaseStamps). The stock game changing its
// own mode is left alone: it counts its windows in its own ticks, and the
// patch switched off must leave it exact. Every access to those stamps is a
// member of U's family (the generator checks), and S and the holds keep no
// stamps: their readers are phases, cycles and gates, for which a jump is
// only a phase.
//
// src/frame_clocks.h is generated by tools/gen_frame_clocks.py;
// tools/verify_frame_clocks.py proves it offline.
// ---------------------------------------------------------------------------

#include "frame_clocks.h"

static const int kFcHolds = (int)(sizeof(kFrameClockHolds) / sizeof(kFrameClockHolds[0]));
static const int kFcReads = (int)(sizeof(kFrameClockReads) / sizeof(kFrameClockReads[0]));
static const int kFcGates = (int)(sizeof(kFrameClockGates) / sizeof(kFrameClockGates[0]));
static const int kFcStamps = (int)(sizeof(kFrameClockStamps) / sizeof(kFrameClockStamps[0]));
static_assert(2 + kFcHolds <= (int)kFcG30GatesSlot, "frame clock slots");
static_assert(kFcSkip30Slot < kFcSlotCount, "frame clock slots");
static_assert(kFcGateStubOff + kFcGateStubSize * kFcGates <= 4096, "frame clock gate stubs");

struct FrameClockState {
    uint32_t sBase, sFc0, sN;  // S: value and counter at the last rebase, ticks per step
    uint32_t uBase, uFc0, uN;  // U: the same, in 60 Hz-configuration ticks
    uint32_t uHz;              // U's ticks per second as the previous tick counted them
    uint32_t sPrev;            // S as the previous tick left it
    bool uStock;               // the previous tick was the stock game's own (F9)
    bool started;
    // VariableDt: S and U are the frame clock's virtualFcCtx and virtualFcMode60
    // plus an offset, taken when they start following it so they do not jump
    bool vS, vU;               // S / U follow the frame clock now
    uint32_t sOff, uOff;
    uint32_t lastFc;           // the counter on the previous tick
};
static FrameClockState g_fcs = {};
static LONGLONG g_fcTestQpc = 0;  // the offline self-test's clock; 0 = the real one
static uint32_t* g_fcStamps[sizeof(kFrameClockStamps) / sizeof(kFrameClockStamps[0])] = {};
static volatile LONG g_fcTicks = 0;      // hook calls, for the status line
static int g_fcReadsPatched = 0;
static bool g_fcGatesOk = false;
static bool g_fcStranded = false;  // a failed install left the hook in: counters held stock

// base + (now - fc0) / n, rebased when n changes (so it never jumps) or when
// the counter runs backwards (flower_startup's memset); the counter itself
// while n is 0. As updateSlowFrame, except that fc0 goes on a multiple of n:
// a stock tick then starts where the counter is 0 mod n, the tick F1's gates
// (fc & mask) and the frame gates count it on. The loading screen's paw
// count is paced by both, H(10,0) at main+4003E0 and world_anims.h's count
// at main+40059A; with fc0 where the rebase fell, the two met only when that
// was a multiple of n, and otherwise the paws never walked.
static uint32_t scaledCounter(uint32_t now, uint32_t n, uint32_t& base, uint32_t& fc0,
                              uint32_t& curN) {
    int32_t since = (int32_t)(now - fc0);
    if (n != curN || since < 0) {
        base = curN ? base + (since > 0 ? (uint32_t)since / curN : 0) : now;
        fc0 = n ? now - now % n : now;  // (now - fc0) / n is 0 here: no jump
        curN = n;
    }
    return n ? base + (now - fc0) / n : now;
}

// The mode byte as the stock game has it: the shadow while that is on (the
// real byte is pinned at 1 then), otherwise the real byte, which in the stock
// game (F9) is the game's own again. 1 = its 60 Hz contexts, 2 = 30 Hz.
static uint8_t stockModeByte() {
    volatile uint8_t* m = g_shadowOn ? g_shadowMode : (volatile uint8_t*)g_eng.modeByte;
    return m ? *m : 2;
}

// U's ticks per second: 60 while it counts 60 Hz-configuration ticks (n60 > 0),
// otherwise the counter's own rate -- the patched fps, or with the patch off
// the stock game's, which ticks at 60 in its mode-1 contexts.
static uint32_t frameClockUHz(uint32_t n60) {
    if (n60) {
        return 60u;
    }
    if (g_fps60) {
        return g_fpsImmsFast ? 120u : 60u;
    }
    return stockModeByte() == 1 ? 60u : 30u;
}

// U has just gone from uWas (in the old coordinates, at hzWas per second) to
// uNow (at hzNow). Move each stamp so that the time since it, in seconds, is
// what it was: a window that was open stays open for as long as it had left,
// in the new mode's own terms. A stamp 2^28 ticks back (a month at 120 Hz)
// is only moved, never scaled: nothing it gates can be open.
static void frameClockRebaseStamps(uint32_t uWas, uint32_t hzWas, uint32_t uNow,
                                   uint32_t hzNow) {
    for (int i = 0; i < kFcStamps; i++) {
        uint32_t* p = g_fcStamps[i];
        if (!p) {
            continue;
        }
        uint32_t e = uWas - *p;
        if (e < 0x10000000u) {
            e = (uint32_t)((uint64_t)e * hzNow / hzWas);
        }
        *p = uNow - e;
    }
}

// S and U into their slots, and each hold counter: S, except that a value
// e mod P is held back to the one before on the ticks after a stock tick's
// first.
static void frameClockHoldSlots(uint32_t sv, uint32_t uv, bool first, uint32_t* slots) {
    slots[0] = sv;
    slots[1] = uv;
    for (int i = 0; i < kFcHolds; i++) {
        const FrameClockHold& h = kFrameClockHolds[i];
        uint32_t v = sv;
        if (!first && sv % h.period == h.event) {
            v = sv ? sv - 1 : h.period - 1u;  // the residue before, even at 0
        }
        slots[2 + i] = v;
    }
}

// One tick: n = ticks per stock tick in this context, n60 = ticks per 60 Hz
// tick; both 0 with the fix off. uHz = U's ticks per second (frameClockUHz);
// stock = the patch is off (F9) and this is the stock game's own tick.
static void frameClockStep(uint32_t now, uint32_t n, uint32_t n60, uint32_t uHz, bool stock,
                           uint32_t* slots) {
    FrameClockState& s = g_fcs;
    uint32_t sv = scaledCounter(now, n, s.sBase, s.sFc0, s.sN);
    // U as this tick would read it had nothing changed; not when the counter
    // ran backwards (flower_startup's memset), where every stamp is stale anyway
    bool forward = (int32_t)(now - s.uFc0) >= 0;
    uint32_t uWas = s.uN ? s.uBase + (now - s.uFc0) / s.uN : now;
    uint32_t uv = scaledCounter(now, n60, s.uBase, s.uFc0, s.uN);
    // from one stock tick to the next the rate is the stock game's own
    // business: it changes with the game's mode, as in the stock game
    if (s.started && forward && s.uHz && (uv != uWas || uHz != s.uHz) &&
        !(stock && s.uStock)) {
        frameClockRebaseStamps(uWas, s.uHz, uv, uHz);
    }
    s.uHz = uHz;
    s.uStock = stock;
    bool first = !s.started || sv != s.sPrev;  // the stock tick starts here
    s.started = true;
    s.sPrev = sv;
    s.vS = s.vU = false;
    s.lastFc = now;
    frameClockHoldSlots(sv, uv, first, slots);
}

// U's ticks per second under VariableDt while U is the counter itself (the
// fix off for it, or muted): the stock game's rate in the stock game, else
// the frame clock's measured rate, 30..1000, kept while it stays within 10%
// so that the stamps are not rescaled on every tick's jitter.
static uint32_t frameClockUHzVariable(bool paced) {
    if (paced) {
        return 60u;
    }
    if (!g_fps60) {
        return stockModeByte() == 1 ? 60u : 30u;
    }
    const double dt = g_frameClock.dtSec;
    double est = dt > 0.0 ? 1.0 / dt : 60.0;
    est = est < 30.0 ? 30.0 : est > 1000.0 ? 1000.0 : est;
    const uint32_t hz = (uint32_t)(est + 0.5);
    const uint32_t was = g_fcs.uHz;
    if (was && hz * 10u < was * 11u && hz * 10u > was * 9u) {
        return was;
    }
    return hz;
}

// One tick under VariableDt. active: the counters follow the frame clock (as
// n > 0 at a fixed rate); paceU: U does too (FixFrameClocks). S is
// virtualFcCtx and U virtualFcMode60 (the 60 Hz ticks the pinned mode byte
// counts, two on a frame below 60 fps in a 30 Hz context, so U keeps time
// there), each plus an offset taken when it starts following, so neither
// jumps then; a stock tick's first is the tick its
// pulse lands (pulseCtx), not a tick of the counter. With the fix off every
// counter is the frame counter, as at a fixed rate.
static void frameClockStepVariable(uint32_t now, bool active, bool paceU, uint32_t uHz,
                                   bool stock, bool dupFrame, uint32_t* slots) {
    FrameClockState& s = g_fcs;
    const FrameTimeClock& c = g_frameClock;
    const bool pulse = c.pulseCtx && !dupFrame;
    uint32_t sv = now;
    if (active) {
        if (!s.vS) {
            // from the value S had, one on if this tick is a stock tick
            s.sOff = (s.started ? s.sPrev + (pulse ? 1u : 0u) : now) - c.virtualFcCtx;
            s.vS = true;
        }
        sv = c.virtualFcCtx + s.sOff;
    } else {
        s.vS = false;
    }
    const bool forward = !s.started || (int32_t)(now - s.lastFc) >= 0;
    const uint32_t uWas = s.vU ? c.virtualFcMode60 + s.uOff : now;
    uint32_t uv = now;
    if (paceU) {
        if (!s.vU) {
            s.uOff = uWas - c.virtualFcMode60;  // U goes on from where it was
            s.vU = true;
        }
        uv = c.virtualFcMode60 + s.uOff;
    } else {
        s.vU = false;
    }
    if (s.started && forward && s.uHz && (uv != uWas || uHz != s.uHz) &&
        !(stock && s.uStock)) {
        frameClockRebaseStamps(uWas, s.uHz, uv, uHz);
    }
    s.uHz = uHz;
    s.uStock = stock;
    // the fixed-rate path's state, so that it would start over cleanly
    s.sN = s.uN = 0;
    s.sBase = s.uBase = 0;
    s.sFc0 = s.uFc0 = now;
    const bool first = !s.started || !active || pulse;
    s.started = true;
    s.sPrev = sv;
    s.lastFc = now;
    frameClockHoldSlots(sv, uv, first, slots);
}

// The 30 Hz-tick slots (9..12): see kFcG30GatesSlot. gates / clocks: the
// frame gates / frame clock gates are live now; n30 = ticks per 30 Hz tick at
// a fixed rate.
static void frameClockG30Slots(uint32_t fc, bool gates, bool clocks, uint32_t n30,
                               bool dupFrame, uint32_t* slots) {
    uint32_t g30 = 0xFFFFFFFFu, vfc30 = fc, skip30 = 0;
    if (g_cfg.variableDt) {
        const bool pulse = g_frameClock.pulse30 && !dupFrame;
        vfc30 = g_frameClock.virtualFc30;
        skip30 = pulse ? 0u : 1u;
        if (pulse) {
            g30 = vfc30;
        }
    } else if (n30) {
        vfc30 = fc / n30;
        skip30 = (fc & (n30 - 1)) ? 1u : 0u;
        if (!skip30) {
            g30 = vfc30;
        }
    } else {
        gates = clocks = false;
    }
    slots[kFcG30GatesSlot] = gates ? g30 : fc;
    slots[kFcG30ClockSlot] = clocks ? g30 : fc;
    slots[kFcVfc30Slot] = clocks ? vfc30 : fc;
    slots[kFcSkip30Slot] = clocks ? skip30 : 0u;
}

// Called by the stub on the game thread, right after the counter went up.
// Arithmetic on globals only: no locks, no logging, no allocation.
extern "C" void frameClockOnTick() {
    const uint32_t fc = g_eng.frameCounter ? *(volatile uint32_t*)g_eng.frameCounter : 0u;
    const bool dupFrame = g_frameClock.initialized && g_frameClock.wasActive &&
                          fc == g_frameClock.lastFrameCount;
    const bool clockActive = g_fps60 != 0 && !g_cfg.passthrough;
    const LONGLONG now = g_fcTestQpc ? g_fcTestQpc : qpc();
    if (g_cfg.variableDt || g_cfg.fixActionTimers || g_cfg.fixIntegerSkips ||
        g_cfg.fixDayClock || g_cfg.fixMenuTransitions || g_cfg.fixFrameClocks) {
        int64_t freq = g_qpcFreq;
        if (freq <= 1) {
            LARGE_INTEGER fallback{};
            freq = QueryPerformanceFrequency(&fallback) ? fallback.QuadPart : 0;
        }
        const LONG hz = g_targetHz;
        const double seedDt = hz > 0 ? 1.0 / static_cast<double>(hz) : 1.0 / 60.0;
        frameTimeClockStep(g_frameClock, now, freq, fc, clockActive, stockModeByte(), seedDt);
    }
    // flower_tick wrote B6AC38..B6AC44 at the top of the frame from the real
    // mode byte. Publish the 60 Hz configuration for the tick's consumers.
    // The mode byte itself only while the shadow holds the stock context (or
    // without a shadow, when the writers' immediates pin it): between F9
    // setting g_fps60 and applyShadowMode(true), a 1 here would be copied into
    // the shadow as the stock context, and every 30 Hz context would run on
    // the 60 Hz pulse until the game next wrote its mode.
    if (g_cfg.variableDt && clockActive && g_eng.fpsByte && g_eng.modeByte &&
        g_eng.fpsByte + 1 == g_eng.modeByte) {
        *(volatile uint32_t*)(g_eng.modeByte - 9) = 2u;
        *(volatile uint32_t*)(g_eng.modeByte - 5) = 1u;
        *(volatile uint8_t*)g_eng.fpsByte = 60u;
        if (g_shadowOn || !g_shadowOk) {
            *(volatile uint8_t*)g_eng.modeByte = 1u;
        }
    }
    if (g_timerMask) {
        const uint8_t mask = actionTimerLogicalMask();
        g_timerLogicalMask = mask;
        const bool skip = g_cfg.variableDt ? mask && (!g_frameClock.pulse30 || dupFrame)
                                          : (fc & mask) != 0;
        *g_timerMask = g_fcHooked && skip;
    }
    if (g_cfg.variableDt) {
        if (clockActive && g_eng.timeScale) {
            *(volatile float*)g_eng.timeScale = g_frameClock.s30;
        }
        // the continuous scales follow the clock here, before the tick's
        // updates read them; the watcher leaves them alone while this runs
        updateSpeedFix();
        updateModeConstants();
    }

    updateIntegerSkips(fc, dupFrame);
    updateDayClock(fc, dupFrame);
    if (!g_cfg.variableDt || !dupFrame) {
        dayClockOnTick(now);
    }
    constPoolsOnTick();
    updateMenuTransitions(fc, dupFrame);
    updateWorldAnims(dupFrame);
    rescaleLiveVelocities(dupFrame);  // pl00 +E48 and the other stored per-frame velocities
    updateVariableConsumers(fc, dupFrame);
    updateExactTriggers(dupFrame);
    updateTaskWaits(fc, dupFrame);
    uint32_t* slots = (uint32_t*)g_fcPage;
    if (!slots) {
        return;
    }
    const uint32_t fcNow = *(volatile uint32_t*)g_eng.frameCounter;
    const bool live = g_fps60 && !g_timerFixMuted && !g_fcStranded && !g_cfg.passthrough;
    const uint32_t fps = g_fpsImmsFast ? 120u : 60u;
    if (g_cfg.variableDt) {
        const bool active = live && (g_cfg.fixFrameClocks || g_cfg.fixFramePhases);
        const bool paceU = active && g_cfg.fixFrameClocks;
        frameClockStepVariable(fcNow, active, paceU, frameClockUHzVariable(paceU), !g_fps60,
                               dupFrame, slots);
    } else {
        uint32_t n = 0, n60 = 0;
        if ((g_cfg.fixFrameClocks || g_cfg.fixFramePhases) && live) {
            bool stock60 = g_shadowOn && *g_shadowMode == 1;
            n = fps / (stock60 ? 60u : 30u);
            n60 = g_cfg.fixFrameClocks ? fps / 60u : 0;
        }
        frameClockStep(fcNow, n, n60, frameClockUHz(n60), !g_fps60, slots);
    }
    frameClockG30Slots(fcNow, live && g_cfg.fixFrameGates, live && g_cfg.fixFrameClocks,
                       live ? fps / 30u : 0u, dupFrame, slots);
    g_fcTicks++;
}

// The hook's stub, as one template so tools/verify_stubs.py can decode it and
// check the push/pop pairing and the call alignment. The relocated increment
// goes in front of it and the jump back after it. rsp is 16-aligned at the
// hook (the call at main+4B652B follows with nothing moving rsp), so the flags
// and seven pushes keep it aligned, and 0x80 holds xmm0-5 and the call's
// shadow space. Nothing is live at this point but the saves are total anyway:
// the stub leaves the game exactly the state the increment alone would.
static const uint8_t kFrameClockStub[] = {
    0x9C,                                      // pushfq
    0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53,
    // push rax, rcx, rdx, r8, r9, r10, r11
    0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00,  // sub rsp, 0x80
    0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20,        // movdqu [rsp+0x20], xmm0
    0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30,        // movdqu [rsp+0x30], xmm1
    0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40,        // movdqu [rsp+0x40], xmm2
    0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50,        // movdqu [rsp+0x50], xmm3
    0xF3, 0x0F, 0x7F, 0x64, 0x24, 0x60,        // movdqu [rsp+0x60], xmm4
    0xF3, 0x0F, 0x7F, 0x6C, 0x24, 0x70,        // movdqu [rsp+0x70], xmm5
    0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,        // movabs rax, <frameClockOnTick>
    0xFF, 0xD0,                                // call rax
    0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20,        // movdqu xmm0, [rsp+0x20]
    0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30,        // movdqu xmm1, [rsp+0x30]
    0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40,        // movdqu xmm2, [rsp+0x40]
    0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50,        // movdqu xmm3, [rsp+0x50]
    0xF3, 0x0F, 0x6F, 0x64, 0x24, 0x60,        // movdqu xmm4, [rsp+0x60]
    0xF3, 0x0F, 0x6F, 0x6C, 0x24, 0x70,        // movdqu xmm5, [rsp+0x70]
    0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00,  // add rsp, 0x80
    0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58,
    // pop r11, r10, r9, r8, rdx, rcx, rax
    0x9D,                                      // popfq
};
static const size_t kFrameClockStubFnAt = 57;  // offset of the imm64 inside it

// frame_clocks.h's detoured gates. Each replaces the read and its `test al,
// mask` (8 bytes, the branch after them) with a jump here, and jumps back to
// the branch with the flags the gate wants:
//
//   kFcGateLoad, `mov eax, [counter]; test al, mask`, whose eax goes on to an
//   fps throttle (`eax % (fps / 2)`) that must keep seeing the real counter:
//       mov  eax, [rip + G30]          ; slot 10
//       test al, mask
//       mov  eax, [rip + counter]      ; the value the original leaves
//       jmp  resume
//   kFcGateStagger, `add eax, [counter]; test al, mask` on a per-object phase
//   (a word, so the sum with all ones would wrap and fire off-pulse):
//       cmp  byte ptr [rip + skip30], 0
//       jnz  .skip
//       add  eax, [rip + vfc30]
//       test al, mask
//       jmp  resume
//   .skip:
//       add  eax, [rip + vfc30]
//       test rsp, rsp                   ; rsp is never 0: ZF clear, `jne` skips
//       jmp  resume
//
// With the fix off G30 and vfc30 are the counter and skip30 is 0: both are
// the original. Returns the stub's length, 0 if something is out of reach.
static size_t buildFrameClockGateStub(uint8_t* at, const FrameClockGate& g, uint8_t* main,
                                      uint32_t* slots) {
    size_t n = 0;
    bool ok = true;
    auto rel = [&](const void* target, size_t endOff) {
        int64_t d = (int64_t)(const uint8_t*)target - (int64_t)(at + endOff);
        ok &= d == (int32_t)d;
        int32_t d32 = (int32_t)d;
        memcpy(at + n, &d32, 4);
        n += 4;
    };
    uint8_t* resume = main + g.rva + 8;
    uint8_t* counter = main + kFrameClockCounterRva;
    if (g.kind == kFcGateLoad) {
        at[n++] = 0x8B;
        at[n++] = 0x05;
        rel(&slots[kFcG30ClockSlot], n + 4);
        at[n++] = 0xA8;
        at[n++] = g.mask;
        at[n++] = 0x8B;
        at[n++] = 0x05;
        rel(counter, n + 4);
        at[n++] = 0xE9;
        rel(resume, n + 4);
    } else if (g.kind == kFcGateStagger) {
        at[n++] = 0x80;
        at[n++] = 0x3D;
        rel(&slots[kFcSkip30Slot], n + 5);  // the imm8 follows the displacement
        at[n++] = 0x00;
        at[n++] = 0x75;
        at[n++] = 13;  // over add (6), test (2), jmp (5)
        for (int path = 0; path < 2; path++) {
            at[n++] = 0x03;
            at[n++] = 0x05;
            rel(&slots[kFcVfc30Slot], n + 4);
            if (path == 0) {
                at[n++] = 0xA8;
                at[n++] = g.mask;
            } else {
                at[n++] = 0x48;
                at[n++] = 0x85;
                at[n++] = 0xE4;
            }
            at[n++] = 0xE9;
            rel(resume, n + 4);
        }
    } else {
        return 0;
    }
    return ok && n <= kFcGateStubSize ? n : 0;
}

static bool frameClockNeeded() {
    return g_cfg.variableDt || g_cfg.fixFrameClocks || g_cfg.fixFrameGates ||
           g_cfg.fixFramePhases || g_cfg.fixActionTimers ||
           g_cfg.fixIntegerSkips || g_cfg.fixDayClock || g_cfg.fixMenuTransitions;
}

// At the start of a detour the new jump is safe to execute. Past its end
// nothing changes. Inside it a thread could resume in the middle of the jump
// or miss the test following a detoured read.
static uint32_t frameClockBusySite(uint8_t* main, DWORD64 rip, int gates) {
    auto inside = [&](uint32_t rva, size_t n) {
        DWORD64 start = (DWORD64)(main + rva);
        return rip > start && rip < start + n;
    };
    if (inside(kFrameClockTickRva, sizeof(kFrameClockTickOrig))) {
        return kFrameClockTickRva;
    }
    for (int i = 0; i < gates; i++) {
        const auto& g = kFrameClockGates[i];
        if (g.kind != kFcGateTest && inside(g.rva, g.len)) {
            return g.rva;
        }
    }
    return 0;
}

// Check every site, build the stubs, then -- with the game's other threads
// suspended, so no displacement is ever fetched half-written -- put the hook in
// and retarget every read and gate, all of them or none. Nothing is touched
// again after: each slot is the frame counter itself while its fix is off.
// Only OkamiInstallFailSelfTest injects faults into a completed suspension.
static void installFrameClocks(void (*inject)(int, SuspendFailure*) = nullptr) {
    if (!frameClockNeeded() || !g_eng.main || !g_eng.frameCounter) {
        return;
    }
    uint8_t* main = g_eng.main;
    if (main + kFrameClockCounterRva != (uint8_t*)g_eng.frameCounter) {
        logf("frame clocks: the frame counter is not at main+%X in this build, not patched",
             kFrameClockCounterRva);
        return;
    }
    const int reads = g_cfg.fixFrameClocks ? kFcReads : 0;
    const int gates = g_cfg.fixFrameClocks ? kFcGates : 0;
    auto mismatch = [&](int fgates) -> uint32_t {
        if (memcmp(main + kFrameClockTickRva, kFrameClockTickOrig, sizeof(kFrameClockTickOrig))) {
            return kFrameClockTickRva;
        }
        for (int i = 0; i < reads; i++) {
            const auto& r = kFrameClockReads[i];
            if (memcmp(main + r.rva, r.orig, r.len)) return r.rva;
        }
        for (int i = 0; i < gates; i++) {
            const auto& g = kFrameClockGates[i];
            if (memcmp(main + g.rva, g.orig, g.len)) return g.rva;
        }
        for (int i = 0; i < fgates; i++) {
            const auto& g = kFrameGates[i];
            if (memcmp(main + g.rva, g.orig, sizeof(g.orig))) return g.rva;
        }
        return 0;
    };
    if (uint32_t bad = mismatch(0)) {
        logf("frame clocks: main+%X does not match this build, not patched", bad);
        return;
    }
    // frame_gates.h's tests go with the hook too (it keeps their G30), but a
    // build where they do not match only loses them
    int fgates = g_cfg.fixFrameGates ? kFrameGateCount : 0;
    for (int i = 0; i < fgates; i++) {
        if (memcmp(main + kFrameGates[i].rva, kFrameGates[i].orig, sizeof(kFrameGates[i].orig)) != 0) {
            logf("frame gates: main+%X is not the expected test, not patched", kFrameGates[i].rva);
            fgates = 0;
            break;
        }
    }
    uint32_t* slots = frameClockSlots();
    if (!slots) {
        logf("frame clocks: no cave near main.dll, not patched");
        return;
    }
    // the stub: the relocated increment, the template, the jump back
    uint8_t* site = main + kFrameClockTickRva;
    uint8_t* stub = g_fcPage + kFcStubOff;
    size_t n = 0;
    if (!copyDisplaced(stub, kFrameClockTickOrig, sizeof(kFrameClockTickOrig), site)) {
        logf("frame clocks: the increment cannot be relocated, not patched");
        return;
    }
    n += sizeof(kFrameClockTickOrig);
    memcpy(stub + n, kFrameClockStub, sizeof(kFrameClockStub));
    uint64_t fn = (uint64_t)&frameClockOnTick;
    memcpy(stub + n + kFrameClockStubFnAt, &fn, 8);
    n += sizeof(kFrameClockStub);
    stub[n++] = 0xE9;
    int32_t back = (int32_t)((int64_t)(site + sizeof(kFrameClockTickOrig)) -
                             (int64_t)(stub + n + 4));
    memcpy(stub + n, &back, 4);
    n += 4;
    static_assert(kFcStubOff + sizeof(kFrameClockTickOrig) + sizeof(kFrameClockStub) + 5 <=
                      kFcGateStubOff, "the hook's stub runs into the gate stubs");
    FlushInstructionCache(GetCurrentProcess(), stub, n);
    uint8_t hook[sizeof(kFrameClockTickOrig)];
    memset(hook, 0x90, sizeof(hook));
    hook[0] = 0xE9;
    int64_t rel = (int64_t)stub - (int64_t)(site + 5);
    if (rel != (int32_t)rel) {
        logf("frame clocks: cave out of reach, not patched");
        return;
    }
    int32_t rel32 = (int32_t)rel;
    memcpy(hook + 1, &rel32, 4);
    // every read's new displacement, worked out before anything is written
    int32_t disp[sizeof(kFrameClockReads) / sizeof(kFrameClockReads[0])];
    for (int i = 0; i < reads; i++) {
        const FrameClockRead& r = kFrameClockReads[i];
        int64_t d = (int64_t)(uint8_t*)&slots[r.slot] - (int64_t)(main + r.rva + r.len);
        if (d != (int32_t)d) {
            logf("frame clocks: counter slot out of reach of main+%X, not patched", r.rva);
            return;
        }
        disp[i] = (int32_t)d;
    }
    // each gate: a test's new displacement, or a detour's jump to its stub
    uint8_t gateBytes[sizeof(kFrameClockGates) / sizeof(kFrameClockGates[0])][8];
    for (int i = 0; i < gates; i++) {
        const FrameClockGate& g = kFrameClockGates[i];
        uint8_t* at = main + g.rva;
        if (g.kind == kFcGateTest) {
            int64_t d = (int64_t)(uint8_t*)&slots[kFcG30ClockSlot] - (int64_t)(at + g.len);
            if (g.len != 7 || g.dispOff != 2 || d != (int32_t)d) {
                logf("frame clocks: gate main+%X cannot be retargeted, not patched", g.rva);
                return;
            }
            int32_t d32 = (int32_t)d;
            memcpy(gateBytes[i], &d32, 4);
            continue;
        }
        uint8_t* gs = g_fcPage + kFcGateStubOff + kFcGateStubSize * i;
        size_t gn = g.len == 8 ? buildFrameClockGateStub(gs, g, main, slots) : 0;
        int64_t d = (int64_t)gs - (int64_t)(at + 5);
        if (!gn || d != (int32_t)d) {
            logf("frame clocks: gate main+%X cannot be detoured, not patched", g.rva);
            return;
        }
        FlushInstructionCache(GetCurrentProcess(), gs, gn);
        int32_t d32 = (int32_t)d;
        gateBytes[i][0] = 0xE9;
        memcpy(gateBytes[i] + 1, &d32, 4);
        memset(gateBytes[i] + 5, 0x90, 3);
    }
    int32_t fgDisp[sizeof(kFrameGates) / sizeof(kFrameGates[0])];
    for (int i = 0; i < fgates; i++) {
        const FrameGate& g = kFrameGates[i];
        int64_t d = (int64_t)(uint8_t*)&slots[kFcG30GatesSlot] -
                    (int64_t)(main + g.rva + sizeof(g.orig));
        if (d != (int32_t)d) {
            logf("frame gates: the counter page is out of reach of main+%X, not patched", g.rva);
            fgates = 0;
            break;
        }
        fgDisp[i] = (int32_t)d;
    }
    // all of them or none (writeGroup). The hook goes first, so a read or a
    // gate can only ever be left retargeted with the hook in to keep its slot.
    GroupWrite writes[1 + sizeof(kFrameClockReads) / sizeof(kFrameClockReads[0]) +
                      sizeof(kFrameClockGates) / sizeof(kFrameClockGates[0]) +
                      sizeof(kFrameGates) / sizeof(kFrameGates[0])];
    int nw = 0;
    writes[nw++] = {site, hook, kFrameClockTickOrig, sizeof(hook)};
    for (int i = 0; i < reads; i++) {
        const FrameClockRead& r = kFrameClockReads[i];
        writes[nw++] = {main + r.rva + r.dispOff, &disp[i], r.orig + r.dispOff, 4};
    }
    for (int i = 0; i < gates; i++) {
        const FrameClockGate& g = kFrameClockGates[i];
        if (g.kind == kFcGateTest) {
            writes[nw++] = {main + g.rva + g.dispOff, gateBytes[i], g.orig + g.dispOff, 4};
        } else {
            writes[nw++] = {main + g.rva, gateBytes[i], g.orig, 8};
        }
    }
    for (int i = 0; i < fgates; i++) {
        const FrameGate& g = kFrameGates[i];
        writes[nw++] = {main + g.rva + kFrameGateDispOff, &fgDisp[i],
                        g.orig + kFrameGateDispOff, 4};
    }
    // Startup threads can disappear between the snapshot and the context
    // read. Retry only the pause, always with fresh handles and contexts.
    constexpr int attempts = 8;
    for (int attempt = 1;; attempt++) {
        SuspendFailure failure = {};
        bool complete = suspendOthers(&failure);
        if (complete && inject) {
            inject(attempt, &failure);
            complete = !failure.stage;
        }
        uint32_t busy = 0;
        int t = 0;
        for (; complete && t < g_susCount; t++) {
            busy = frameClockBusySite(main, g_susRip[t], gates);
            if (busy) break;
        }
        if (complete && !busy) {
            break;  // still suspended through writeGroup
        }
        DWORD tid = busy ? g_susTid[t] : failure.tid;
        unsigned offset = busy ? (unsigned)(g_susRip[t] - (DWORD64)(main + busy)) : 0;
        resumeOthers();
        const char* result = attempt == attempts ? "not patched" : "retrying";
        if (!complete) {
            logf("frame clocks: attempt %d/%d, %s failed (tid %lu, error %lu), %s",
                 attempt, attempts, failure.stage, tid, failure.error, result);
        } else {
            logf("frame clocks: attempt %d/%d, tid %lu inside %s main+%X at +%X, %s",
                 attempt, attempts, tid, busy == kFrameClockTickRva ? "tick" : "gate",
                 busy, offset, result);
        }
        if (attempt == attempts) return;
        Sleep(1);
    }
    // A different patch may have landed since preflight. Check the entire
    // instructions again, even where we only change a displacement.
    if (uint32_t bad = mismatch(fgates)) {
        resumeOthers();
        logf("frame clocks: main+%X changed during installation, not patched", bad);
        return;
    }
    // the counters at the counter's value now, with the game stopped: exactly
    // what the reads would see, until the hook's first tick takes over
    g_fcs = FrameClockState{};
    for (int i = 0; i < kFcStamps; i++) {
        g_fcStamps[i] = g_cfg.fixFrameClocks ? (uint32_t*)(main + kFrameClockStamps[i]) : nullptr;
    }
    const uint32_t fcNow = *(volatile uint32_t*)g_eng.frameCounter;
    frameClockStep(fcNow, 0, 0, frameClockUHz(0), !g_fps60, slots);
    frameClockG30Slots(fcNow, false, false, 0, false, slots);
    int kept = writeGroup(writes, nw);
    g_fcHooked = kept > 0;
    g_fcStranded = kept > 0 && kept < nw;
    resumeOthers();
    g_fcReadsPatched = kept == nw ? reads : 0;
    g_fcGatesOk = kept == nw && g_cfg.fixFrameClocks;
    g_frameGateOk = kept == nw ? fgates : 0;
    if (kept == 0) {
        logf("frame clocks: a write failed; every write made was put back, not patched");
        return;
    }
    if (kept < nw) {
        logf("frame clocks: a write failed and one could not be put back; the first %d of %d"
             " writes stay, with every counter held at the frame counter itself, so each"
             " read is stock (frame phases and gates too)", kept, nw);
        return;
    }
    logf("frame clocks: per-tick hook at main+%X, %d reads retargeted at %d counters,"
         " %d gates and %d frame gates on the 30 Hz-tick counters", kFrameClockTickRva, reads,
         2 + kFcHolds, gates, fgates);
}

// Offline self-test, driven by tools/verify_frame_clocks.py without the game:
// maps main.dll (DONT_RESOLVE_DLL_REFERENCES: nothing of the game runs), runs
// the real install, and writes the bytes it left (report.txt, sites.bin,
// stub.bin, slots.bin). Then it drives the counters through every combination
// of fps mode, stock context and the A/B key one tick at a time, the way the
// hook does, and writes every counter (clocks.csv) for the script to check.
extern "C" __declspec(dllexport) int OkamiFixedFrameClockSelfTest(const char* mainPath,
                                                                const char* outDir) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    uint8_t* tick = m ? (uint8_t*)GetProcAddress(m, "?flower_tick@@YA_NXZ") : nullptr;
    g_eng.main = (uint8_t*)m;
    g_cfg.fixFrameClocks = true;
    g_cfg.fixFrameGates = true;
    if (!tick || !resolveFrameConfig(tick)) {
        fprintf(rep, "FAIL load or resolve\n");
        fclose(rep);
        return 1;
    }
    installFrameClocks();
    if (!g_fcHooked || !g_fcGatesOk || g_frameGateOk != kFrameGateCount) {
        fprintf(rep, "FAIL install (see okami_hackfix.log)\n");
        fclose(rep);
        return 1;
    }
    fprintf(rep, "main %p\nslots %p\nstub %p\nfn %p\ngstubs %p\n", (void*)m, (void*)g_fcPage,
            (void*)(g_fcPage + kFcStubOff), (void*)&frameClockOnTick,
            (void*)(g_fcPage + kFcGateStubOff));
    snprintf(path, sizeof(path), "%s\\sites.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(g_eng.main + kFrameClockTickRva, 1, sizeof(kFrameClockTickOrig), f);
        for (int i = 0; i < kFcReads; i++) {
            fwrite(g_eng.main + kFrameClockReads[i].rva, 1, kFrameClockReads[i].len, f);
        }
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s\\stub.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(g_fcPage + kFcStubOff, 1,
               sizeof(kFrameClockTickOrig) + sizeof(kFrameClockStub) + 5, f);
        fclose(f);
    }
    // the gates as installed (written once, never again), their stubs, and
    // frame_gates.h's tests
    snprintf(path, sizeof(path), "%s\\gates.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        for (int i = 0; i < kFcGates; i++) {
            fwrite(g_eng.main + kFrameClockGates[i].rva, 1, kFrameClockGates[i].len, f);
        }
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s\\gstubs.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(g_fcPage + kFcGateStubOff, 1, kFcGateStubSize * kFcGates, f);
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s\\fgates.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        for (int i = 0; i < kFrameGateCount; i++) {
            fwrite(g_eng.main + kFrameGates[i].rva, 1, sizeof(kFrameGates[i].orig), f);
        }
        fclose(f);
    }
    static uint8_t shadow = 2;
    g_shadowMode = &shadow;
    g_shadowOn = true;
    g_timerFixMuted = 0;
    // the counters, tick by tick
    volatile uint32_t* counter = g_eng.frameCounter;
    *counter = 5000;
    g_fcs = FrameClockState{};
    snprintf(path, sizeof(path), "%s\\clocks.csv", outDir);
    FILE* f = fopen(path, "w");
    if (!f) {
        fclose(rep);
        return 2;
    }
    // fps: the patch's mode, 30 being the patch off (F9); mode: the stock
    // game's mode byte -- the shadow while patched, with the real byte pinned
    // at 1, and the real byte itself with the patch off, where the game ticks
    // at 60 in mode 1; muted: the A/B key. Among them: 120 -> off -> 120 in
    // mode 1 throughout (the stock game at 60 Hz in between), and the stock
    // game changing its own mode with the patch off. Then the same under
    // VariableDt, fps being the real rate (jitter: each tick's time off it by
    // up to that many percent either way, a VRR display's spread).
    struct Seg { int ticks, fps, mode, muted, jitter; };
    static const Seg kFixed[] = {
        {1200, 120, 2, 0, 0}, {721, 120, 1, 0, 0},  {1203, 120, 2, 0, 0}, {600, 60, 2, 0, 0},
        {601, 60, 1, 0, 0},   {400, 30, 2, 0, 0},   {300, 30, 1, 0, 0},   {1200, 120, 2, 0, 0},
        {7, 120, 1, 0, 0},    {9, 120, 2, 0, 0},    {401, 120, 2, 1, 0},  {1080, 120, 2, 0, 0},
        {1200, 120, 1, 0, 0}, {500, 30, 1, 0, 0},   {1441, 120, 1, 0, 0}, {3, 60, 2, 0, 0},
        {1500, 120, 2, 0, 0}, {90, 30, 2, 0, 0},    {1500, 120, 2, 0, 0},
    };
    static const Seg kVariable[] = {
        {1200, 144, 2, 0, 0},  {721, 144, 1, 0, 0},  {1203, 165, 2, 0, 0}, {1500, 240, 2, 0, 0},
        {1500, 240, 2, 0, 35}, {601, 165, 1, 0, 20}, {400, 30, 2, 0, 0},   {300, 30, 1, 0, 0},
        {1200, 144, 2, 0, 0},  {7, 165, 1, 0, 0},    {9, 240, 2, 0, 0},    {401, 165, 2, 1, 0},
        {1080, 120, 2, 0, 0},  {1200, 60, 1, 0, 0},  {500, 30, 1, 0, 0},   {1441, 200, 1, 0, 40},
        {3, 144, 2, 0, 0},     {1500, 165, 2, 0, 25}, {90, 30, 2, 0, 0},   {1500, 240, 2, 0, 0},
    };
    fprintf(f, "tick,vdt,fps,mode,muted,counter,S,U");
    for (int i = 0; i < kFcHolds; i++) {
        fprintf(f, ",H%d_%d", kFrameClockHolds[i].period, kFrameClockHolds[i].event);
    }
    for (int i = 0; i < kFcStamps; i++) {
        fprintf(f, ",stamp%d,set%d", i, i);
    }
    fprintf(f, ",G30g,G30c,vfc30,skip30,pulse30,pulseCtx,uhz,dt_ns\n");
    uint32_t* slots = (uint32_t*)g_fcPage;
    int t = 0;
    volatile uint8_t* real = g_eng.modeByte;
    const int64_t freq = 1000000000;  // ns
    const int64_t qpcWas = g_qpcFreq;
    g_qpcFreq = freq;
    g_fcTestQpc = 1000000000;
    uint32_t lcg = 0x5EED;
    for (int pass = 0; pass < 2; pass++) {
        const bool vdt = pass == 1;
        const Seg* segs = vdt ? kVariable : kFixed;
        const int nsegs = vdt ? (int)(sizeof(kVariable) / sizeof(kVariable[0]))
                              : (int)(sizeof(kFixed) / sizeof(kFixed[0]));
        g_cfg.variableDt = vdt;
        g_frameClock = FrameTimeClock{};
        g_fcs = FrameClockState{};  // the two runs are checked apart
        for (int si = 0; si < nsegs; si++) {
            const Seg& s = segs[si];
            bool patched = s.fps != 30;
            g_fps60 = patched;
            g_fpsImmsFast = !vdt && s.fps == 120;
            // as applyFpsMode leaves them
            g_shadowOn = patched;
            shadow = (uint8_t)s.mode;
            *real = patched ? (uint8_t)1 : (uint8_t)s.mode;
            g_timerFixMuted = s.muted;
            g_targetHz = vdt ? s.fps : (s.fps == 120 ? 120 : 60);
            // the game's ticks per second, to place the stamps in time
            int hz = patched ? s.fps : (s.mode == 1 ? 60 : 30);
            for (int i = 0; i < s.ticks; i++, t++) {
                int64_t dt = freq / hz;
                if (s.jitter) {
                    lcg = lcg * 1664525u + 1013904223u;
                    int64_t r = (int64_t)(lcg >> 8) % 2001 - 1000;  // -1000..1000
                    dt += dt * s.jitter * r / 100000;
                }
                g_fcTestQpc += dt;
                (*counter)++;
                frameClockOnTick();
                // the loading screen's stamps, stored as its code stores them (the
                // value of U), 2.5 s and 5 s before the end of any segment that
                // long, so that they ride through the transitions after it
                bool set[sizeof(kFrameClockStamps) / sizeof(kFrameClockStamps[0])] = {};
                for (int k = 0; k < kFcStamps; k++) {
                    int before = (k + 1) * hz * 5 / 2;
                    if (s.ticks - i == before) {
                        *g_fcStamps[k] = slots[1];
                        set[k] = true;
                    }
                }
                fprintf(f, "%d,%d,%d,%d,%d,%u,%u,%u", t, (int)vdt, s.fps, s.mode, s.muted,
                        *counter, slots[0], slots[1]);
                for (int k = 0; k < kFcHolds; k++) {
                    fprintf(f, ",%u", slots[2 + k]);
                }
                for (int k = 0; k < kFcStamps; k++) {
                    fprintf(f, ",%u,%d", *g_fcStamps[k], (int)set[k]);
                }
                fprintf(f, ",%u,%u,%u,%u,%d,%d,%u,%lld\n", slots[kFcG30GatesSlot],
                        slots[kFcG30ClockSlot], slots[kFcVfc30Slot], slots[kFcSkip30Slot],
                        (int)g_frameClock.pulse30, (int)g_frameClock.pulseCtx,
                        g_fcs.uHz, (long long)dt);
            }
        }
    }
    g_cfg.variableDt = false;
    g_frameClock = FrameTimeClock{};
    g_fcTestQpc = 0;
    g_qpcFreq = qpcWas;
    fclose(f);
    fprintf(rep, "PASS\n");
    fclose(rep);
    return 0;
}

// ---------------------------------------------------------------------------
#include "integer_skip_runtime.h"
#include "day_clock_runtime.h"
#include "brush_watch_runtime.h"
#include "variable_consumers.h"
#include "camera_follow.h"
#include "exact_triggers.h"

// Per-tick phase steps at 60 fps
//
// Besides the integer action timers the engine runs a great many float per-tick
// counters -- effect lifetimes, fade and flash meters, scroll offsets,
// oscillator phases. They share one shape: load a field, add or subtract a
// literal, store it back, check the limit.
//
//     movss  xmm0, dword ptr [rbx+0x19C]
//     subss  xmm0, dword ptr [rip+...]      ; = 1.0
//     movss  dword ptr [rbx+0x19C], xmm0
//     comiss xmm3, xmm0                     ; espEmitter lifetime, ticking out
//
// 698 sites step a field by a literal and two of them consult the time scale,
// so at 60 fps they all run down twice as fast. Halving the *step* rather than
// skipping it on alternate ticks keeps the motion smooth: 60 half-size steps a
// second instead of 30 full ones.
//
// The fix needs no code injection at all. Every one of these is the 8-byte
// rip-relative form, so only the 4-byte displacement is rewritten, to point at
// a private copy of the literal that this patch keeps multiplied by the time
// scale. The literals are shared -- one address holds the 1.0 that hundreds of
// instructions read -- but retargeting a single instruction cannot disturb any
// other reader, and switching the fix off just writes the stock value back into
// the private copy.
//
// Only sites whose field is compared or clamped nearby are included. A one-off
// nudge in an event handler looks identical in isolation, and the limit check
// is what separates them; the split is clean, since the clamped sites step by
// 0.05 / 0.1 / 0.02 and the unclamped ones by 10 / 20 / 40 / 64 / 100.
//
// src/phase_steps.h is generated by tools/find_phase_steps.py.
// ---------------------------------------------------------------------------

#include "phase_steps.h"
#include "decay_factors.h"

// A pool of private copies of engine constants. Each pool owns a run of floats
// in a cave; an instruction is retargeted by rewriting its 4-byte displacement
// to point at the pool's copy of the constant it used to read. Constants are
// shared in .rdata -- one address holds the 1.0 that hundreds of instructions
// read -- so a pool must never write back to the original.
struct ConstPool {
    float* slot;            // the live values the retargeted code reads
    float orig[128];        // what the engine shipped
    uint32_t rva[128];      // which .rdata float each slot shadows
    int count;
    int patched;
};

static ConstPool g_phasePool = {nullptr, {0}, {0}, 0, 0};
static ConstPool g_decayPool = {nullptr, {0}, {0}, 0, 0};
static volatile LONG g_phaseFixMuted = 0;  // set by the phase toggle key, for A/B
static volatile LONG g_poolsReady = 0;      // installConstPools has finished with both pools
static float g_poolScale = 1.0f;            // the scale the slots hold now; 1 = as shipped
static volatile LONG g_poolN = 1;           // the same as ticks per stock tick, for display

// ---------------------------------------------------------------------------
// Reporting the A/B state
//
// This exists because a whole test session was silently invalid. The timer A/B
// key had no log line of its own: the only output it could produce came from
// updateActionTimers(), which prints when the logical mask changes. In 30 fps
// mode that mask is 0 whether the fix is muted or not, so pressing the key
// there flipped the mute and printed nothing at all. The log then showed the
// three timer families going stock on the way into 30 fps and never coming
// back, and every measurement taken after that point was of a 120 fps game
// running stock 30 fps timer semantics -- every action duration, every wind-up
// and every input window a quarter of its proper length.
//
// A toggle that can change the game without leaving a trace is worse than no
// toggle. Every one of them now reports, and the whole state is dumped on each
// fps change, so a log can always be read back with confidence.
// ---------------------------------------------------------------------------

static const char* abState(bool enabled, volatile LONG& muted) {
    return !enabled ? "off(ini)" : (muted ? "MUTED" : "on");
}

// The compact form, for lines that get read one at a time.
//
// Logging a *transition* is only useful to a reader who has seen every earlier
// transition. That assumption is what made the last session unreadable: one
// toggle went unlogged, and every measurement after it was quietly taken in a
// state the log never mentioned again. A line that carries its own state can be
// checked on its own, which is the property that actually matters -- so the two
// kinds of line that get analysed, `jump:` and `status:`, both end with this.
//
//   t = the action timer mask        (0 stock, 1 at 60 fps, 3 at 120 fps)
//   s = the movement scale           (1.000 stock, 0.500 at 60, 0.250 at 120)
//   j = the jump and launch scale    (1.000 stock, 2.000 at 60, 4.000 at 120)
//   m = the integer mode multiplier  (2 stock and at 60, 4 at 120)
static void fixFingerprint(char* out, size_t n) {
    snprintf(out, n, "fix[t%u s%.3f j%.3f m%d]",
             (unsigned)g_timerLogicalMask,
             g_playerScale ? (double)*g_playerScale : 1.0,
             g_jumpScale ? (double)*g_jumpScale : 1.0,
             g_modeMult ? (int)*g_modeMult : 2);
}

static void logFixState(const char* why) {
    // the frame-counter clocks follow the timer key, like the frame gates
    const char* clocks = !g_cfg.fixFrameClocks ? "off(ini)"
                         : !g_fcHooked || g_fcStranded ? "NOT INSTALLED"
                                                       : abState(true, g_timerFixMuted);
    const char* phase = g_cfg.fixPhaseSteps && !g_phasePool.patched
                            ? "NOT INSTALLED"
                            : abState(g_cfg.fixPhaseSteps, g_phaseFixMuted);
    logf("fix state (%s): fps=%s | movement=%s jump=%s timers=%s phase=%s clocks=%s integers=%s"
         " day=%s menus=%s world=%s | mask=%u speed=x%.3f jump=x%.3f",
         why,
         g_fps60 ? (g_fpsImmsFast ? "120" : "60") : "30",
         abState(g_cfg.fixRunSpeed, g_speedFixMuted),
         abState(g_cfg.fixJumpHeight, g_jumpFixMuted),
         abState(g_cfg.fixActionTimers, g_timerFixMuted),
         phase, clocks, integerSkipState(),
         dayClockState(), menuTransitionState(), worldAnimState(),
         (unsigned)g_timerLogicalMask,
         g_playerScale ? (double)*g_playerScale : 1.0,
         g_jumpScale ? (double)*g_jumpScale : 1.0);
}

static int poolSlotFor(ConstPool& pool, uint32_t constRva) {
    for (int i = 0; i < pool.count; i++) {
        if (pool.rva[i] == constRva) {
            return i;
        }
    }
    if (pool.count >= (int)(sizeof(pool.rva) / sizeof(pool.rva[0]))) {
        return -1;
    }
    pool.rva[pool.count] = constRva;
    return pool.count++;
}

// Point one instruction's rip-relative operand at this pool's copy of its
// constant. Every site is the 8-byte form, so the displacement is at +4 and
// nothing about the instruction's length or flags changes.
static bool retargetConst(ConstPool& pool, uint32_t siteRva, uint32_t constRva,
                          const uint8_t* orig) {
    uint8_t* site = g_eng.main + siteRva;
    if (memcmp(site, orig, 8) != 0) {
        return false;
    }
    int slot = poolSlotFor(pool, constRva);
    if (slot < 0) {
        return false;
    }
    pool.orig[slot] = *(const float*)(g_eng.main + constRva);
    pool.slot[slot] = pool.orig[slot];
    int64_t rel = (int64_t)(uint8_t*)&pool.slot[slot] - (int64_t)(site + 8);
    if (rel != (int32_t)rel) {
        return false;
    }
    int32_t disp = (int32_t)rel;
    if (!writeProtected(site + 4, &disp, sizeof(disp))) {
        return false;
    }
    pool.patched++;
    return true;
}

// retargetConst over one table with the game's other threads suspended, so no
// instruction is fetched with half of its displacement written. Only the
// displacement changes, so where a thread stopped does not matter; the retry is
// for a suspension that did not complete. Nothing is logged until they run again.
template <typename Site, size_t N>
static bool retargetPool(ConstPool& pool, const char* name, const Site (&sites)[N]) {
    for (int attempt = 1;; ++attempt) {
        SuspendFailure failure{};
        if (!suspendOthers(&failure)) {
            resumeOthers();
            if (attempt < 8) {
                Sleep(1);
                continue;
            }
            logf("%s: %s (tid %lu, error %lu), not patched", name, failure.stage, failure.tid,
                 failure.error);
            return false;
        }
        for (const Site& s : sites) {
            retargetConst(pool, s.rva, s.constRva, s.orig);
        }
        resumeOthers();
        return true;
    }
}

static void installConstPools() {
    size_t bytes = sizeof(float) * 128;
    if (g_cfg.fixPhaseSteps && g_eng.main) {
        uint8_t* cave = allocNear(g_eng.main, bytes);
        if (!cave) {
            logf("phase steps: no data cave near main.dll, not patched");
        } else {
            g_phasePool.slot = (float*)cave;
            const int total = (int)(sizeof(kPhaseSites) / sizeof(kPhaseSites[0]));
            if (retargetPool(g_phasePool, "phase steps", kPhaseSites)) {
                logf("phase steps: %d of %d instructions retargeted over %d constants",
                     g_phasePool.patched, total, g_phasePool.count);
            }
        }
    }
    if (g_cfg.fixDecay && g_eng.main) {
        uint8_t* cave = allocNear(g_eng.main, bytes);
        if (!cave) {
            logf("decay factors: no data cave near main.dll, not patched");
        } else {
            g_decayPool.slot = (float*)cave;
            const int total = (int)(sizeof(kDecaySites) / sizeof(kDecaySites[0]));
            if (retargetPool(g_decayPool, "decay factors", kDecaySites)) {
                logf("decay factors: %d of %d instructions retargeted over %d factors",
                     g_decayPool.patched, total, g_decayPool.count);
            }
        }
    }
    // the per-tick hook may already be running: it keeps the slots from here on
    InterlockedExchange(&g_poolsReady, 1);
}

// What one tick is worth, as a fraction of a stock tick. That is the time scale
// (0.5 at 60 fps, 0.25 at 120) where the stock game ticks at 30, but not every
// context does: the options pages, the memory-card screens, the pause menu's
// interior and the title run at 60 in the stock game (mode byte 1), and every
// per-tick step there runs 60 times a second in the stock game too. The tracer
// session saw four of these sites there: the save screen's wave (1C5059), the
// pause menu's 42EEDC and 42EF08, and the scene transition's 439B48, in both
// contexts. Scaled by the time scale alone they ran at half their stock speed
// at both 60 and 120 fps. So in those contexts a tick is worth twice the time
// scale: 0.5 at 120 fps, and 1 -- the shipped value -- at 60. The context is
// the shadow mode byte, as for the frame phases; without the shadow it stays
// the time scale alone, which is right in play.
static float constPoolScale() {
    if (g_cfg.variableDt) {
        if (!g_fps60 || g_phaseFixMuted) {
            return 1.0f;
        }
        return g_shadowOn && g_shadowMode && *g_shadowMode == 1 ? g_frameClock.s60
                                                                : g_frameClock.s30;
    }
    if (!g_fps60 || g_phaseFixMuted || !g_eng.timeScale) {
        return 1.0f;
    }
    float ts = *(volatile float*)g_eng.timeScale;
    if (!(ts > 0.05f && ts <= 1.0f)) {
        return 1.0f;
    }
    if (g_shadowOn && *g_shadowMode == 1) {
        ts *= 2.0f;
    }
    return ts < 1.0f ? ts : 1.0f;
}

// A linear step scales with it; an exponential decay is raised to it, so that
// the same fraction is lost per second rather than per tick.
static void applyConstPools(float scale) {
    if (g_phasePool.slot && g_cfg.fixPhaseSteps) {
        for (int i = 0; i < g_phasePool.count; i++) {
            g_phasePool.slot[i] = g_phasePool.orig[i] * scale;
        }
    }
    if (g_decayPool.slot && g_cfg.fixDecay) {
        for (int i = 0; i < g_decayPool.count; i++) {
            g_decayPool.slot[i] =
                (scale >= 0.999f) ? g_decayPool.orig[i] : powf(g_decayPool.orig[i], scale);
        }
    }
    g_poolScale = scale;
    InterlockedExchange(&g_poolN, (LONG)(1.0f / scale + 0.5f));
}

// From the per-tick hook, on the game thread, before the dispatcher runs this
// tick's updates: the slots change on the very tick the context does. A
// context change is a pause menu opening, so the few dozen multiplies and
// powf calls happen that rarely, never per tick.
static void constPoolsOnTick() {
    if (!g_poolsReady) {
        return;
    }
    float s = constPoolScale();
    if (s != g_poolScale) {
        applyConstPools(s);
    }
}

// From the watcher: the fallback without the per-tick hook, then at most one
// 10 ms pass behind a change. With the hook in, the hook alone writes the
// slots, so the two threads never race over them.
static void updateConstPools() {
    if (g_fcHooked || !g_poolsReady) {
        return;
    }
    float s = constPoolScale();
    if (s != g_poolScale) {
        applyConstPools(s);
    }
}

#include "menu_transition_runtime.h"
#include "world_anim_runtime.h"
#include "enemy_watch_runtime.h"
#include "task_wait_runtime.h"

// ---------------------------------------------------------------------------
// The caves' offline self-test (OkamiCaveSelfTest), with the installs' sizes
// ---------------------------------------------------------------------------
// What the watcher's installs ask for, in order, with the default ini (and
// the slot gates' page): the timers' caves from their tables' sizes, the
// generated families' pools from their headers, so the self-test asks for
// what the game does. Until 2026-11-27 these were typed in and had gone
// short (the world anims' pool at 45 KB for 297, the timers sized for
// 262/422/106 sites where the tables have 237/416/101); a run in the game
// then used 396 KB in 17 blocks. Here, below the headers, for their sizes.
struct NearRequest {
    const char* what;
    size_t size;
};
static const NearRequest kNearRequests[] = {
    {"slot gates", 8192},
    {"movement", 8192},
    {"action timers", 64 + 48 * (sizeof(kTimerSites) / sizeof(kTimerSites[0]))},  // their kStub
    {"memory timers", 48 * (sizeof(kMemTimerSites) / sizeof(kMemTimerSites[0]))},
    {"lea timers", 48 * (sizeof(kLeaTimerSites) / sizeof(kLeaTimerSites[0]))},
    {"frame clocks", 4096},
    {"mode constants", sizeof(float) * 4},
    {"mode multipliers", 4096},
    {"phase steps", sizeof(float) * 128},
    {"decay factors", sizeof(float) * 128},
    {"shadow mode", kShCaveSize},
    {"integer skips", kIntegerSkipPoolSize},
    {"day clock", kDayPoolSize},
    {"menus", kMenuPoolSize},
    {"world anims", kWorldPoolSize},
    {"variable consumers", kVariableConsumersPoolSize},
    {"camera follow", kCameraFollowPoolSize},
    {"exact triggers", kExactTriggersPoolSize},
    {"task waits", kTaskWaitPoolSize},
    {"draw distance", 4096},
    {"player shadow and brush", 4096},
    {"painterly water", 4096},  // near flower_kernel in the game, near main.dll here
    {"music path", 64},
    {"sound calls", 4096},
    {"harness", 4096},
};
static const int kNearRequestCount = (int)(sizeof(kNearRequests) / sizeof(kNearRequests[0]));

// Every request handed out, in reach of every byte of the image both ways,
// page-aligned, zeroed, apart from each other and within reach of each other,
// and each chunk a granule clear of the image; then a block given back and
// asked for again. With upTo, only the requests that size or smaller must be
// handed out; a larger one without a block is noted, not failed. Returns the
// failures.
static int nearCheckRequests(FILE* rep, const char* label, const uint8_t* main, size_t span,
                             uint8_t** got, size_t upTo = 0) {
    int fails = 0, handed = 0, needed = 0;
    for (int i = 0; i < kNearRequestCount; i++) {
        const bool must = !upTo || kNearRequests[i].size <= upTo;
        needed += must ? 1 : 0;
        got[i] = allocNear((uint8_t*)main, kNearRequests[i].size);
        bool zero = true;
        if (got[i]) {
            handed++;
            for (size_t j = 0; j < kNearRequests[i].size && zero; j++) zero = !got[i][j];
            memset(got[i], 0xA0 + i, kNearRequests[i].size);
        } else if (!must) {
            fprintf(rep, "note %s: %-16s %6zu bytes NONE: more than a granule, it needs the "
                         "first chunk\n",
                    label, kNearRequests[i].what, kNearRequests[i].size);
            continue;
        }
        char at[48] = "NONE";
        if (got[i]) {
            long long d = (long long)(uint64_t)got[i] - (long long)(uint64_t)main;
            snprintf(at, sizeof(at), "at main%s0x%llX%s", d < 0 ? "-" : "+",
                     (unsigned long long)(d < 0 ? -d : d), zero ? "" : " NOT ZEROED");
        }
        fprintf(rep, "%s %s: %-16s %6zu bytes %s\n", got[i] && zero ? "ok  " : "FAIL", label,
                kNearRequests[i].what, kNearRequests[i].size, at);
        fails += !got[i] || !zero;
    }
    const int64_t kMax = 0x7FFFFFFFll, kMin = -0x80000000ll;
    int64_t b = (int64_t)(uint64_t)main, e = b + (int64_t)span;
    int64_t lowest = INT64_MAX, highest = INT64_MIN;
    int reach = 0, align = 0, overlap = 0;
    for (int i = 0; i < kNearRequestCount; i++) {
        if (!got[i]) continue;
        int64_t p = (int64_t)(uint64_t)got[i], q = p + (int64_t)kNearRequests[i].size;
        // a rel32 from anywhere in the image to anywhere in the block, and back
        reach += !(q - b <= kMax && p - e >= kMin && e - p <= kMax && b - q >= kMin);
        align += (p & (int64_t)(kNearPage - 1)) != 0;
        lowest = p < lowest ? p : lowest;
        highest = q > highest ? q : highest;
        for (int j = 0; j < i; j++) {
            if (!got[j]) continue;
            int64_t pj = (int64_t)(uint64_t)got[j], qj = pj + (int64_t)kNearRequests[j].size;
            overlap += p < qj && pj < q;
        }
    }
    bool mutual = !handed || highest - lowest <= kMax;
    uint64_t gran = nearGranule();
    int clear = 0;
    for (int k = 0; k < g_nearChunkCount; k++) {
        int64_t cb = (int64_t)(uint64_t)g_nearChunks[k].base;
        int64_t ce = cb + (int64_t)(g_nearChunks[k].pages * kNearPage);
        if (ce > b - (int64_t)gran && cb < e + (int64_t)gran) clear++;
    }
    fprintf(rep, "%s %s: %d of %d handed out (%d needed); %d out of reach, %d not page-aligned, "
                 "%d overlapping; all within one rel32 of each other %d; %d chunk(s), %d within a "
                 "granule of the image\n",
            handed >= needed && !reach && !align && !overlap && mutual && !clear ? "ok  " : "FAIL",
            label, handed, kNearRequestCount, needed, reach, align, overlap, (int)mutual,
            g_nearChunkCount, clear);
    fails += (handed < needed) + reach + align + overlap + !mutual + clear;
    // the world animations' pool given back (as a rollback does) and asked for again
    int w = -1;
    for (int i = 0; i < kNearRequestCount; i++) {
        if (strcmp(kNearRequests[i].what, "world anims") == 0) {
            w = i;
            break;
        }
    }
    if (w >= 0 && got[w]) {
        freeNear(got[w]);
        uint8_t* again = allocNear((uint8_t*)main, kNearRequests[w].size);
        bool zero = again != nullptr;
        for (size_t j = 0; again && j < kNearRequests[w].size && zero; j++) zero = !again[j];
        bool apart = again != nullptr;
        for (int i = 0; again && i < kNearRequestCount; i++) {
            if (i == w || !got[i]) continue;
            apart &= again + kNearRequests[w].size <= got[i] ||
                     got[i] + kNearRequests[i].size <= again;
        }
        fprintf(rep, "%s %s: %s given back and asked for again: %s, zeroed %d, apart from the "
                     "rest %d\n",
                again && zero && apart ? "ok  " : "FAIL", label, kNearRequests[w].what,
                again ? (again == got[w] ? "the same block" : "another block") : "NONE", (int)zero,
                (int)apart);
        fails += !(again && zero && apart);
        got[w] = again;
    }
    return fails;
}

// The loader's notification for a DLL named main.dll loaded after this one;
// then main.dll mapped without running it, the requests with the space around
// it free, and again with the space within reach filled but for `leave` single
// granules spread through it (9 is what the reboot of 2026-09-25 left: the
// tenth install failed): with the first chunk reserved before, as the
// notification does, every request; without it, every request a granule
// holds (the world anims' pool needs the first chunk). mode 1 (--break old)
// hands each request a region of its own, as allocNear did before: the
// crowded runs must then fail.
extern "C" __declspec(dllexport) int OkamiCaveSelfTest(const char* mainPath, const char* outDir,
                                                       int leave, int mode) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    int fails = 0;
    // The loader's notification. It is not sent for a DONT_RESOLVE_DLL_REFERENCES
    // mapping, so this loads a DLL named main.dll the way the game loads the
    // real one: a copy of the system's version.dll, whose DllMain does nothing.
    {
        bool registered = g_ldrCookie != nullptr;
        char sys[MAX_PATH], stand[MAX_PATH];
        GetSystemDirectoryA(sys, MAX_PATH);
        strncat(sys, "\\version.dll", sizeof(sys) - strlen(sys) - 1);
        snprintf(stand, sizeof(stand), "%s\\main.dll", outDir);
        HMODULE s = CopyFileA(sys, stand, FALSE) ? LoadLibraryA(stand) : nullptr;
        const uint8_t* sb = (const uint8_t*)s;
        bool primed = s && g_nearChunkCount == 1 && g_nearFirstFor == sb &&
                      g_nearFirstWhen == kNearWhenMapped &&
                      g_nearChunks[0].pages * kNearPage == kNearChunk;
        if (primed) {
            uint64_t lo, hi, c = (uint64_t)g_nearChunks[0].base;
            nearWindow(sb, nearImageSpan(sb), &lo, &hi);
            primed = c >= lo && c + kNearChunk <= hi;
        }
        fprintf(rep, "%s notification: registered at load %d, %ld call(s), the last for %ls; a "
                     "DLL named main.dll loaded: the first chunk %s, %zu KB, within reach\n",
                registered && primed ? "ok  " : "FAIL", (int)registered, (long)g_ldrCalls,
                g_ldrLast[0] ? g_ldrLast : L"-",
                g_nearFirstWhen ? g_nearFirstWhen : "never reserved",
                g_nearChunkCount ? g_nearChunks[0].pages * kNearPage / 1024 : 0);
        fails += !(registered && primed);
        if (s) FreeLibrary(s);
        nearResetForTest();
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) {
        fprintf(rep, "FAIL load %s (%lu)\n", mainPath, GetLastError());
        fclose(rep);
        return 1;
    }
    const uint8_t* main = (const uint8_t*)m;
    size_t span = nearImageSpan(main);

    static uint8_t* got[kNearRequestCount];
    // 1. room enough: everything in the first chunk
    nearResetForTest();
    g_nearTestOld = mode == 1;
    fails += nearCheckRequests(rep, "roomy", main, span, got);
    bool one = mode == 1 || (g_nearChunkCount == 1 && g_nearChunks[0].pages * kNearPage == kNearChunk);
    fprintf(rep, "%s roomy: %d chunk(s)%s\n", one ? "ok  " : "FAIL", g_nearChunkCount,
            mode == 1 ? " (old: one per request)" : ", expected one of 1024 KB");
    fails += !one;

    // 2. crowded: the window filled but for `leave` single granules. First
    // with the first chunk reserved before (the loader's notification does
    // that when main.dll is mapped): every request handed out. Then with
    // none: every request a granule holds still handed out; a larger one (the
    // world anims' pool, 292 KB) is noted as needing the first chunk.
    static uint64_t regions[8192][2];
    static void* holds[16384];
    for (int primed = 1; primed >= 0; primed--) {
        const char* label = primed ? "crowded" : "crowded, no first chunk";
        nearResetForTest();
        if (primed) {
            nearPrime(main, span, "for the crowded run");
        }
        uint64_t gran = nearGranule(), lo, hi;
        nearWindow(main, span, &lo, &hi);
        int nr = 0;
        uint64_t total = 0;
        MEMORY_BASIC_INFORMATION mbi;
        for (uint64_t a = lo & ~(gran - 1); a < hi && VirtualQuery((void*)a, &mbi, sizeof(mbi));
             a = (uint64_t)mbi.BaseAddress + mbi.RegionSize) {
            if (mbi.State != MEM_FREE) continue;
            uint64_t rb = (uint64_t)mbi.BaseAddress > lo ? (uint64_t)mbi.BaseAddress : lo;
            uint64_t re = (uint64_t)mbi.BaseAddress + mbi.RegionSize;
            re = re < hi ? re : hi;
            rb = (rb + gran - 1) & ~(gran - 1);
            re &= ~(gran - 1);
            if (re > rb && nr < 8192) {
                regions[nr][0] = rb, regions[nr][1] = re, nr++;
                total += (re - rb) / gran;
            }
        }
        int nh = 0, holdFails = 0, kept = 0;
        uint64_t idx = 0;
        auto hold = [&](uint64_t from, uint64_t to) {
            if (to <= from) return;
            void* p = nh < 16384 ? VirtualAlloc((void*)from, (size_t)(to - from), MEM_RESERVE,
                                                PAGE_NOACCESS)
                                 : nullptr;
            if (p) holds[nh++] = p;
            else holdFails++;
        };
        for (int r = 0; r < nr; r++) {
            uint64_t rb = regions[r][0], re = regions[r][1], n = (re - rb) / gran, cur = rb;
            while (kept < leave) {
                uint64_t keep = ((2 * (uint64_t)kept + 1) * total) / (2 * (uint64_t)leave);
                if (keep >= idx + n) break;
                uint64_t at = rb + (keep - idx) * gran;
                hold(cur, at);
                cur = at + gran;
                kept++;
            }
            hold(cur, re);
            idx += n;
        }
        uint64_t left = 0;
        for (uint64_t a = lo & ~(gran - 1); a < hi && VirtualQuery((void*)a, &mbi, sizeof(mbi));
             a = (uint64_t)mbi.BaseAddress + mbi.RegionSize) {
            if (mbi.State != MEM_FREE) continue;
            uint64_t rb = ((uint64_t)mbi.BaseAddress + gran - 1) & ~(gran - 1);
            uint64_t re = ((uint64_t)mbi.BaseAddress + mbi.RegionSize) & ~(gran - 1);
            rb = rb > lo ? rb : lo;
            re = re < hi ? re : hi;
            if (re > rb) left += (re - rb) / gran;
        }
        bool filled = !holdFails && left <= (uint64_t)leave;
        fprintf(rep, "%s %s: %llu free granules within reach before, %llu after (asked %d), "
                     "%d reservations, %d failed\n",
                filled ? "ok  " : "FAIL", label, (unsigned long long)total,
                (unsigned long long)left, leave, nh, holdFails);
        fails += !filled;
        fails += nearCheckRequests(rep, label, main, span, got, primed ? 0 : gran);
        for (int i = 0; i < nh; i++) VirtualFree(holds[i], 0, MEM_RELEASE);
    }
    g_nearTestOld = false;
    nearResetForTest();
    fprintf(rep, "%s\n", fails ? "FAIL" : "PASS");
    fclose(rep);
    return fails ? 1 : 0;
}

// Offline self-test, driven by tools/verify_const_pools.py. Maps main.dll
// without running any of it and runs the real install, then drives the slots
// one tick at a time through every combination of fps, stock context, the
// phase key and the shadow's availability: through the per-tick hook, with a
// watcher pass before each tick that must not write, and through the watcher's
// fallback. Writes the installed instructions (sites.bin), each pool's layout
// (pools.csv) and every slot after every tick (ticks.csv), for the script to
// check against an independent computation and to emulate the real
// instructions with.
extern "C" __declspec(dllexport) int OkamiConstPoolSelfTest(const char* mainPath,
                                                            const char* outDir) {
    const FixedRateScope fixedRate;
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    uint8_t* tick = m ? (uint8_t*)GetProcAddress(m, "?flower_tick@@YA_NXZ") : nullptr;
    g_eng.main = (uint8_t*)m;
    g_cfg.fixPhaseSteps = true;
    g_cfg.fixDecay = true;
    if (!tick || !resolveFrameConfig(tick) || !g_eng.timeScale) {
        fprintf(rep, "FAIL load or resolve\n");
        fclose(rep);
        return 1;
    }
    installConstPools();
    const int nPhase = (int)(sizeof(kPhaseSites) / sizeof(kPhaseSites[0]));
    const int nDecay = (int)(sizeof(kDecaySites) / sizeof(kDecaySites[0]));
    fprintf(rep, "main %p\nphase %p %d %d\ndecay %p %d %d\n", (void*)m, (void*)g_phasePool.slot,
            g_phasePool.count, g_phasePool.patched, (void*)g_decayPool.slot, g_decayPool.count,
            g_decayPool.patched);
    if (!g_phasePool.slot || !g_decayPool.slot || g_phasePool.patched != nPhase ||
        g_decayPool.patched != nDecay) {
        fprintf(rep, "FAIL install\n");
        fclose(rep);
        return 1;
    }
    int fails = 0;
    snprintf(path, sizeof(path), "%s\\sites.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        for (const auto& s : kPhaseSites) fails += fwrite(g_eng.main + s.rva, 1, 8, f) != 8;
        for (const auto& s : kDecaySites) fails += fwrite(g_eng.main + s.rva, 1, 8, f) != 8;
        fclose(f);
    } else {
        fails++;
    }
    snprintf(path, sizeof(path), "%s\\pools.csv", outDir);
    if (FILE* f = fopen(path, "w")) {
        fprintf(f, "pool,idx,rva,orig\n");
        const ConstPool* pools[] = {&g_phasePool, &g_decayPool};
        for (int p = 0; p < 2; p++) {
            for (int i = 0; i < pools[p]->count; i++) {
                uint32_t bits;
                memcpy(&bits, &pools[p]->orig[i], 4);
                fprintf(f, "%s,%d,%X,%08X\n", p ? "decay" : "phase", i, pools[p]->rva[i], bits);
            }
        }
        fclose(f);
    } else {
        fails++;
    }
    // fps 30 is the patch off (F9); mode is the stock game's mode byte (0 before
    // the game first writes it); shadow 0 is a shadow that failed to install;
    // bad is a time scale outside anything flower_tick writes
    static uint8_t shadow = 2;
    g_shadowMode = &shadow;
    enum { kHook, kWatcher };
    static const struct { int ticks, path, fps, mode, muted, shadow, bad; } kSegs[] = {
        {12, kHook, 120, 2, 0, 1, 0}, {12, kHook, 120, 1, 0, 1, 0}, {12, kHook, 120, 2, 0, 1, 0},
        {12, kHook, 60, 2, 0, 1, 0},  {12, kHook, 60, 1, 0, 1, 0},  {12, kHook, 30, 2, 0, 0, 0},
        {12, kHook, 30, 1, 0, 0, 0},  {12, kHook, 120, 1, 1, 1, 0}, {12, kHook, 120, 1, 0, 1, 0},
        {12, kHook, 60, 1, 1, 1, 0},  {12, kHook, 60, 1, 0, 1, 0},  {12, kHook, 120, 0, 0, 1, 0},
        {12, kHook, 120, 1, 0, 0, 0}, {12, kHook, 120, 2, 0, 0, 0}, {1, kHook, 120, 1, 0, 1, 0},
        {1, kHook, 120, 2, 0, 1, 0},  {2, kHook, 120, 1, 0, 1, 0},  {1, kHook, 60, 1, 0, 1, 0},
        {1, kHook, 120, 1, 0, 1, 0},  {12, kHook, 120, 2, 0, 1, 1}, {12, kHook, 120, 1, 0, 1, 0},
        {12, kWatcher, 120, 2, 0, 1, 0}, {12, kWatcher, 120, 1, 0, 1, 0},
        {12, kWatcher, 60, 1, 0, 1, 0},  {12, kWatcher, 60, 2, 0, 1, 0},
        {12, kWatcher, 30, 1, 0, 0, 0},  {12, kWatcher, 120, 1, 1, 1, 0},
        {12, kWatcher, 120, 1, 0, 0, 0}, {12, kHook, 120, 1, 0, 1, 0},
    };
    snprintf(path, sizeof(path), "%s\\ticks.csv", outDir);
    FILE* f = fopen(path, "w");
    if (!f) {
        fclose(rep);
        return 2;
    }
    fprintf(f, "tick,path,fps,mode,muted,shadow,bad,n,watcher_wrote,phase,decay\n");
    const size_t phaseBytes = sizeof(float) * (size_t)g_phasePool.count;
    const size_t decayBytes = sizeof(float) * (size_t)g_decayPool.count;
    float before[256];
    int tickNo = 0;
    for (const auto& s : kSegs) {
        for (int i = 0; i < s.ticks; i++, tickNo++) {
            // the state as applyFpsMode and the keys leave it, and the time
            // scale as flower_tick writes it before its counter goes up: the
            // real byte pinned at 1 while patched, the stock game's own at 30
            g_fps60 = s.fps != 30;
            g_fpsImmsFast = s.fps == 120;
            g_phaseFixMuted = s.muted;
            g_shadowOn = s.shadow != 0;
            shadow = (uint8_t)s.mode;
            *(volatile float*)g_eng.timeScale = s.bad ? 0.0f
                                                : s.fps == 120 ? 0.25f
                                                : s.fps == 60  ? 0.5f
                                                : s.mode == 1  ? 0.5f
                                                               : 1.0f;
            int wrote = 0;
            if (s.path == kHook) {
                g_fcHooked = true;
                memcpy(before, g_phasePool.slot, phaseBytes);
                memcpy(before + g_phasePool.count, g_decayPool.slot, decayBytes);
                updateConstPools();  // the watcher's pass, which must leave them alone
                wrote = memcmp(before, g_phasePool.slot, phaseBytes) != 0 ||
                        memcmp(before + g_phasePool.count, g_decayPool.slot, decayBytes) != 0;
                frameClockOnTick();
            } else {
                g_fcHooked = false;
                updateConstPools();
            }
            fprintf(f, "%d,%s,%d,%d,%d,%d,%d,%ld,%d,", tickNo, s.path == kHook ? "hook" : "watcher",
                    s.fps, s.mode, s.muted, s.shadow, s.bad, (long)g_poolN, wrote);
            for (int k = 0; k < g_phasePool.count; k++) {
                uint32_t bits;
                memcpy(&bits, &g_phasePool.slot[k], 4);
                fprintf(f, "%08X", bits);
            }
            fputc(',', f);
            for (int k = 0; k < g_decayPool.count; k++) {
                uint32_t bits;
                memcpy(&bits, &g_decayPool.slot[k], 4);
                fprintf(f, "%08X", bits);
            }
            fputc('\n', f);
        }
    }
    fclose(f);
    g_fcHooked = false;
    fprintf(rep, "ticks %d\n%s\n", tickNo, fails ? "FAIL" : "PASS");
    fclose(rep);
    return fails ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Experimental 120 fps
//
// The engine's frame config is a power-of-two ladder, written every frame by
// flower_tick (main+0x4B646C) and selected by the mode byte:
//
//     30 fps   timeScale 1.0    divider 4   shift 0   fps 30
//     60 fps   timeScale 0.5    divider 2   shift 1   fps 60
//
// 120 fps is the next rung: timeScale 0.25, divider 1, shift 2, fps 120. All
// four are plain immediates in the mode-1 branch, so the patch retunes them,
// and all four were checked against every reader in the image:
//
//   * the shift flag is only ever loaded into ecx and used as `shl reg, cl`
//     (322 sites), so a 2 quadruples an input window as cleanly as a 1 doubles
//     it;
//   * the fps byte is consumed as a rate, never compared against 60. Its
//     readers take fps/2, fps/30 or fps*2, all of which land on exact integers
//     at 120 and the largest of which (fps*2 into a byte field) reaches 240;
//   * the time scale is only ever multiplied, never divided by or compared;
//   * the frame divider has no reader at all. There is no rip-relative access
//     to main+0xB6AC3C outside the two writes, and its address appears nowhere
//     in the image, so nothing can be reading it indirectly either.
//
// The real gate is elsewhere: the game paces itself in sub_4B6BF0, the wait
// callback GXPacket::update runs each frame, and that starts from a hard-coded
// `mov r8d, 60` before dividing by the frame-skip setting. Left alone it would
// hold the engine to 60 frames a second while the config told every timer that
// a frame was worth a quarter of a step, and the game would run at half speed.
// It is the fifth immediate in the ladder below.
//
// Everything this patch fixes is expressed in terms of the engine's own time
// scale rather than a hard-coded half, so the movement, launch, phase and decay
// fixes all follow to 0.25 on their own. The action timers need the tick mask
// widened from 1 to 3, which makes them count down every fourth tick.
//
// This is experimental. The divider at main+0xB6AC3C is consumed by
// flower_kernel.dll and what it does with a 1 has not been established, and no
// part of this has been play-tested.
// ---------------------------------------------------------------------------

struct FpsImm {
    uint32_t rva;      // the instruction
    uint8_t len;       // its length
    uint8_t immOff;    // where the immediate starts
    uint8_t immLen;    // how wide it is
    uint32_t stock;    // the 60 fps value
    uint32_t fast;     // the 120 fps value
    const char* what;
};

static const FpsImm kFpsImms[] = {
    {0x4B6491, 7, 6, 1, 0x3C, 0x78, "fps byte"},
    {0x4B6498, 10, 6, 4, 0x3F000000, 0x3E800000, "time scale"},  // 0.5 -> 0.25
    {0x4B64A2, 10, 6, 4, 2, 1, "frame divider"},
    {0x4B64AC, 10, 6, 4, 1, 2, "duration shift"},
    {0x4B6BFD, 6, 2, 4, 0x3C, 0x78, "frame limiter cap"},  // mov r8d, 60
};

static void checkFpsImms() {
    if (!g_eng.main) {
        return;
    }
    for (auto& f : kFpsImms) {
        uint32_t cur = 0;
        memcpy(&cur, g_eng.main + f.rva + f.immOff, f.immLen);
        if (cur != f.stock && cur != f.fast) {
            logf("120 fps: main+%X does not hold the expected %s, not available", f.rva, f.what);
            return;
        }
    }
    g_fpsImmsOk = true;
}

// ---------------------------------------------------------------------------
// The engine's own frame limiter
//
// GXPacket::update calls two callbacks each frame that main+4B64F0 hands it:
// 4B57F0 clears the limiter's no-wait flag (main+B6C4E0, the limiter's +28;
// nothing sets it), and 4B52B0 jumps to sub_4B6BF0 with the limiter at
// main+B6C4B8 and the frame-skip setting ([rcx+0x25]). The cap `mov r8d, 60`
// (4B6BFD), divided by that setting when it is above 1, becomes a period
// (OSFPSToTicks), and the limiter spins on OSGetTick, yielding only with more
// than 16 ms to go, until that long has passed since it last returned; then
// it takes now as its start (+0), so it is a shortest-frame limiter, not a
// grid. Its spin is the frame's last work before the game calls Present.
//
// At F9's 30 that is the game's pacing: 60 / 2. Up to 1.0.4, at 60 and 120 the
// ladder raised the cap to the rate while the patch paced as well (paceFrame,
// after Present), so two limiters ran at one rate with an arbitrary phase
// between them. The engine's spin took whatever the patch's grid left, a core
// spun, and the patch's pacer found most frames late within its tolerance and
// never waited (seen 2026-11-27: thousands a minute, the game's part of the
// frame 4 or 8 ms by the window whatever the load, with or without
// ReLimiter). The presents were even only because the engine's spin, last,
// paced them.
//
// So at 60 and 120, while the patch's Present hook is in, the cap goes half
// again above the rate (90, 180) and the patch waits in the shim before
// Present instead of after it, so it presents at its slot as the engine did
// (paced after Present with the engine loose, the presents wandered by the
// game's own time: 13% of the gaps over 0.5 ms off at 120, against 0.2%). The
// engine's period (11.1, 5.56 ms) is shorter than the shortest frame the
// patch's grid can start: the slot less the tolerance it keeps a late frame
// within (12.5, 6.25 ms; a quarter above would be 6.67 at 120 and still bind
// after such a frame), so its spin never binds while the patch paces. With
// the hook out (a swap chain being re-created) the cap is the rate again
// within one watcher pass, and in that pass the engine still holds the game
// at 150% instead of letting it run free. F9's 30 gets the shipped 60 back.
// FixEngineLimiter=0, or the scene control's `limiter stock`, keeps the cap at
// the rate and the patch's wait after Present, as 1.0.0..1.0.4 did
// (tools/verify_engine_limiter.py checks the limiter's code and the margins).
// ---------------------------------------------------------------------------
static const uint32_t kEngineCapRva = 0x4B6BFD;  // mov r8d, imm32: 41 B8 imm32
static uint32_t g_engineCapNow = 0;              // the cap last written or found (0 = not yet)
static bool g_engineCapBad = false;              // not the instruction expected: left alone
static volatile LONG g_engineCapMuted = 0;       // the scene control's `limiter stock`

// The cap for a state: the shipped 60 at 30 fps (the engine halves it); the
// rate when the patch does not pace (the fix off or muted, or no hook); half
// again above the rate when it does.
static uint32_t engineCapFor(bool fps60, bool fast, bool fix, bool muted, bool hooked) {
    if (!fps60) {
        return 60;
    }
    const uint32_t rate = fast ? 120 : 60;
    return (fix && !muted && hooked) ? rate + rate / 2 : rate;
}

static uint32_t engineCapForRate(bool fps60, uint32_t targetHz, bool uncapped, bool fix,
                                 bool muted, bool hooked) {
    if (!fps60) {
        return 60;
    }
    if (uncapped) {
        return 1000;
    }
    return (fix && !muted && hooked) ? targetHz + targetHz / 2 : targetHz;
}

static uint32_t variableTargetHz() {
    return g_cfg.targetFps >= 0 ? (uint32_t)g_cfg.targetFps
                                : (uint32_t)(g_cfg.defaultFps > 30 ? g_cfg.defaultFps : 120);
}

// From the watcher, every pass, and on a rung change: the cap for now.
static void applyEngineCap() {
    if (g_engineCapBad || !g_eng.main) {
        return;
    }
    uint8_t* at = g_eng.main + kEngineCapRva;
    if (!g_engineCapNow) {
        uint32_t imm;
        memcpy(&imm, at + 2, 4);
        if (at[0] != 0x41 || at[1] != 0xB8 || (imm != 60 && imm != 120)) {
            g_engineCapBad = true;
            logf("engine limiter: main+%X is not mov r8d, 60 or 120; left alone", kEngineCapRva);
            return;
        }
        g_engineCapNow = imm;
    }
    // a loading screen run fast lifts the engine's limiter to 1000 (1 ms)
    const uint32_t hz = (uint32_t)g_targetHz;
    const uint32_t want = g_fastLoadNow && g_fps60 && g_presentPatched
                              ? 1000u
                          : g_cfg.variableDt
                              ? engineCapForRate(g_fps60 != 0, hz, hz == 0, g_cfg.fixEngineLimiter,
                                                 g_engineCapMuted != 0, g_presentPatched != 0)
                              : engineCapFor(g_fps60 != 0, g_fpsImmsFast, g_cfg.fixEngineLimiter,
                                             g_engineCapMuted != 0, g_presentPatched != 0);
    const uint32_t rate = g_cfg.variableDt ? hz : g_fpsImmsFast ? 120u : 60u;
    if (want != g_engineCapNow && writeProtected(at + 2, &want, 4)) {
        logf("engine limiter: cap %u -> %u (%s)", g_engineCapNow, want,
             !g_fps60       ? "30 fps: the game's own pacing, as shipped"
             : rate == 0    ? "uncapped: the Present pacer is off"
             : want == rate ? "at the rate: the engine paces too, the patch after Present"
                            : "above the rate: the patch alone paces, before Present");
        g_engineCapNow = want;
    }
    // the cap as it is, not as wanted: a failed write leaves the engine pacing
    const LONG before = (g_fps60 && g_presentPatched && rate > 0 && g_engineCapNow > rate) ? 1 : 0;
    if (before != g_paceBefore) {
        InterlockedExchange(&g_paceBefore, before);
    }
}

// Offline, for tools/verify_engine_limiter.py: engineCapFor over every state,
// one line each: `fps60 fast fix muted hooked cap`.
extern "C" __declspec(dllexport) int OkamiEngineCapSelfTest(const char* outPath) {
    FILE* f = fopen(outPath, "w");
    if (!f) {
        return 1;
    }
    for (int s = 0; s < 32; s++) {
        const bool b[5] = {(s & 1) != 0, (s & 2) != 0, (s & 4) != 0, (s & 8) != 0, (s & 16) != 0};
        fprintf(f, "%d %d %d %d %d %u\n", b[0], b[1], b[2], b[3], b[4],
                engineCapFor(b[0], b[1], b[2], b[3], b[4]));
    }
    fclose(f);
    return 0;
}

// Offline samples for tools/verify_frame_time_clock.py.
extern "C" __declspec(dllexport) int OkamiFrameClockSelfTest(const char* outDir, int breakMode) {
    char path[MAX_PATH];
    const int len = snprintf(path, sizeof(path), "%s\\clock.txt", outDir);
    if (len < 0 || len >= (int)sizeof(path)) {
        return 1;
    }
    FILE* f = fopen(path, "w");
    if (!f) {
        return 1;
    }
    // Divisible by every constant test rate, so no simulated QPC rounding.
    constexpr int64_t freq = 2376000;
    FrameTimeClock c;
    const auto tick = [&](const char* name, int64_t now, int64_t hz, uint32_t fc, bool active,
                          uint8_t mode, int seedHz) {
        frameTimeClockStep(c, now, hz, fc, active, mode, 1.0 / seedHz, breakMode);
        fprintf(f, "tick %s %lld %lld %u %d %u %d %.17g %.9g %.9g %.9g %.9g"
                   " %u %u %u %u %u %u %u %u %.17g %.17g %lld %u %d %d %u %u %u %u %u"
                   " %u %u %u %.9g %u\n",
                name, (long long)now, (long long)hz, fc, active, (unsigned)mode, seedHz,
                c.dtSec, c.s30, c.s60, c.sCtx, c.invSCtx, (unsigned)c.pulse30,
                (unsigned)c.pulse60, (unsigned)c.pulseCtx, (unsigned)c.pulseHalfCtx,
                c.virtualFc30, c.virtualFc60, c.virtualFcCtx, (unsigned)c.stockMode,
                c.accum30, c.accum60, (long long)c.lastQpc, c.lastFrameCount, c.initialized,
                c.wasActive, (unsigned)c.halfToggle, (unsigned)c.last30, (unsigned)c.last60,
                (unsigned)c.lastCtx, (unsigned)c.due60, (unsigned)c.ends60,
                (unsigned)c.ticks60, (unsigned)c.lastTicks60, (double)c.sMode60,
                c.virtualFcMode60);
    };
    const struct {
        const char* name;
        int hz;
        bool active;
        uint8_t mode;
    } constants[] = {
        {"const_30_off", 30, false, 2}, {"const_30_on", 30, true, 2},
        {"const_60_m2", 60, true, 2}, {"const_60_m1", 60, true, 1},
        {"const_120_m2", 120, true, 2}, {"const_120_m1", 120, true, 1},
        {"const_144", 144, true, 2}, {"const_165", 165, true, 2}, {"const_240", 240, true, 2},
        // below 60 fps in a 30 Hz context: up to two 60 Hz ticks a frame
        {"const_45_m2", 45, true, 2}, {"const_40_m2", 40, true, 2},
    };
    for (const auto& s : constants) {
        frameTimeClockReset(c);
        for (int i = 0; i <= s.hz; ++i) {
            tick(s.name, 1 + i * (freq / s.hz), freq, (uint32_t)i, s.active, s.mode, s.hz);
        }
    }

    frameTimeClockReset(c);
    constexpr int jitterMs[] = {6, 8, 4, 13, 7, 5, 11, 16};
    int64_t now = 1;
    tick("vrr_jitter", now, freq, 0, true, 1, 144);
    for (uint32_t i = 0; i < 128; ++i) {
        now += jitterMs[i % std::size(jitterMs)] * (freq / 1000);
        tick("vrr_jitter", now, freq, i + 1, true, 1, 144);
    }

    // 144 Hz play with a 25 ms frame every 20: the 60 Hz tick it overran is
    // carried, and the 30 and 60 Hz pulses stay together
    frameTimeClockReset(c);
    now = 1;
    tick("stutter", now, freq, 0, true, 2, 144);
    for (uint32_t i = 0; i < 96; ++i) {
        now += (i % 20 == 7) ? freq / 40 : freq / 144;
        tick("stutter", now, freq, i + 1, true, 2, 144);
    }

    // 17..33 ms frames in a 30 Hz context, then the same switching context
    // every 7 frames: the mode stream keeps the 30 Hz stream's time in 2
    frameTimeClockReset(c);
    now = 1;
    tick("vrr_low", now, freq, 0, true, 2, 40);
    for (uint32_t i = 0; i < 96; ++i) {
        now += (17 + i * 7 % 17) * (freq / 1000);
        tick("vrr_low", now, freq, i + 1, true, 2, 40);
    }
    frameTimeClockReset(c);
    now = 1;
    tick("mixed_ctx_low", now, freq, 0, true, 2, 40);
    for (uint32_t i = 0; i < 96; ++i) {
        now += (17 + i * 5 % 17) * (freq / 1000);
        tick("mixed_ctx_low", now, freq, i + 1, true, (i / 7) % 2 ? 1 : 2, 40);
    }

    frameTimeClockReset(c);
    tick("stall_clamp", 1, freq, 0, true, 1, 120);
    tick("stall_clamp", 1 + freq / 5, freq, 1, true, 1, 120);
    tick("stall_clamp", 1 + freq / 5 + freq / 2000, freq, 2, true, 1, 120);
    tick("stall_clamp", 1 + freq / 5 + freq / 2000 + freq / 120, freq, 3, true, 1, 120);

    frameTimeClockReset(c);
    constexpr int64_t slot = freq / 120;
    constexpr const char* toggle = "toggle_dedup_mode";
    tick(toggle, 1, freq, UINT32_MAX - 1, false, 7, 120);
    tick(toggle, 1 + slot, freq, UINT32_MAX - 1, true, 2, 120);
    tick(toggle, 1 + 2 * slot, freq, UINT32_MAX - 1, true, 1, 120);
    tick(toggle, 1 + 2 * slot, freq, UINT32_MAX, true, 1, 120);
    tick(toggle, 1 + 3 * slot, freq, 0, true, 1, 120);
    tick(toggle, 1 + 4 * slot, freq, 1, false, 1, 120);
    tick(toggle, 1 + 5 * slot, freq, 2, false, 1, 120);
    tick(toggle, 1 + 4 * freq, freq, 2, true, 1, 144);
    tick(toggle, 1 + 5 * freq, 0, 3, true, 2, 165);
    tick(toggle, 1 + 4 * freq, freq, 4, true, 2, 240);

    for (uint32_t rate : {0u, 30u, 60u, 120u, 144u, 165u, 240u, 1000u}) {
        for (unsigned flags = 0; flags < 16; ++flags) {
            const uint32_t cap = engineCapForRate(flags & 1, rate, rate == 0, flags & 2,
                                                   flags & 4, flags & 8);
            fprintf(f, "cap_rates %u %u %u\n", rate, flags, cap);
        }
    }
    const bool ok = !ferror(f);
    return fclose(f) == 0 && ok ? 0 : 1;
}

// Retune flower_tick's mode-1 branch between the 60 and 120 fps rungs. The
// limiter's cap is in the table for the check, but applyEngineCap writes it.
static void applyFpsLadder(bool fast) {
    if (g_cfg.variableDt) {
        static bool pinned = false;
        const uint32_t hz = variableTargetHz();
        if (!g_fpsImmsOk || (pinned && !g_fpsImmsFast && g_targetHz == (LONG)hz)) {
            return;
        }
        for (const auto& f : kFpsImms) {
            if (f.rva == kEngineCapRva) {
                continue;
            }
            uint8_t* imm = g_eng.main + f.rva + f.immOff;
            if (memcmp(imm, &f.stock, f.immLen) != 0 &&
                !writeProtected(imm, &f.stock, f.immLen)) {
                logf("variable dt: could not pin the %s to its 60 Hz value", f.what);
                return;
            }
        }
        g_fpsImmsFast = false;
        InterlockedExchange(&g_targetHz, (LONG)hz);
        paceReset();
        setConfigRefleshRate(hz > 0 ? (float)hz : 60.0f);
        applyEngineCap();
        pinned = true;
        return;
    }
    if (!g_fpsImmsOk || fast == g_fpsImmsFast) {
        return;
    }
    for (auto& f : kFpsImms) {
        if (f.rva == kEngineCapRva) {
            continue;
        }
        uint32_t want = fast ? f.fast : f.stock;
        if (!writeProtected(g_eng.main + f.rva + f.immOff, &want, f.immLen)) {
            logf("120 fps: could not write the %s, leaving the ladder alone", f.what);
            return;
        }
    }
    g_fpsImmsFast = fast;
    InterlockedExchange(&g_targetHz, fast ? 120 : 60);
    paceReset();  // after the rate: the new grid is at the new rate
    setConfigRefleshRate(fast ? 120.0f : 60.0f);
    applyEngineCap();  // the limiter's cap follows the rung at once
    logf("frame ladder -> %d fps (timeScale %s, shift %d)", fast ? 120 : 60,
         fast ? "0.25" : "0.5", fast ? 2 : 1);
}

// ---------------------------------------------------------------------------
// Two of the engine's worker threads spin
//
// flower_kernel's OSYieldThread takes microseconds and sleeps us / 1000 ms
// (Sleep). Two of main.dll's worker loops yield 10 us between their polls,
// which is Sleep(0): it returns at once whenever no other thread waits for
// the core, so each loop spins a full core from the boot to the exit, in
// play, in the menus, paused, at every rate, stock or patched. One, the
// thread main+1B0040, walks 16 request slots, works through the filled ones
// and copies their buffers back; the other, main+1417A0 (started at
// main+140590), parses a resource package (DDS, EMD, EFF, PAC, SCP and so
// on) a job at a time, taking and giving back a semaphore each pass, so half
// its time is in the kernel. Seen 2026-11-27 with a per-thread profile of
// the game in play at 120: 2.2 cores of CPU, 1.96 of them these two.
//
// The engine's other worker loops yield 1000 us, a real Sleep(1) (the save
// data thread's, 142A73 and 151D1D); FixWorkerSpin gives these two the same.
// With the patch's timeBeginPeriod(1) (initTiming) a pass then takes 1 to 2
// ms, so a job waits that long at most to be picked up. Measured in game the
// same day: the process's CPU 2.22 cores -> 0.26, the game's part of the
// frame the same, area loads (Kamiki and Shinshu Field, both ways,
// alternated) the same within a frame or two, and the boot's and a save's
// loads as before. Neither thread does much in an area load; the main thread
// loads. Without ReLimiter the pacer's timer then woke past its margin about
// four times as often (0.05% of the waits more than 0.5 ms past the slot,
// against 0.2%); FixWakePriority takes that back (frameThreadPriority).
// FixWorkerSpin=0 leaves the 10 us, and the scene control's `workers
// stock|sleep` switches live.
// tools/verify_worker_spin.py checks OSYieldThread, the loops, the sites, and
// that no other patch touches them.
// ---------------------------------------------------------------------------
struct WorkerYield {
    uint32_t rva;  // mov ecx, imm32 (B9 imm32), then call [rip+OSYieldThread] (FF 15 disp32)
    const char* what;
};
static const WorkerYield kWorkerYields[] = {
    {0x1B0158, "the request slots' thread (main+1B0040)"},
    {0x141A30, "the package parser's thread (main+1417A0)"},
};
static const uint32_t kWorkerYieldStock = 10;    // us: Sleep(0), a spin
static const uint32_t kWorkerYieldSleep = 1000;  // us: Sleep(1), as the engine's other workers
static bool g_workerYieldOk[2] = {};             // the site passed installWorkerYields' check
static volatile LONG g_workerYieldsSleep = 0;    // the yields as written: 1 = 1000 us

// Each checked site's immediate: 1000 us (sleep) or the stock 10.
static void setWorkerYields(bool sleep) {
    const uint32_t want = sleep ? kWorkerYieldSleep : kWorkerYieldStock;
    bool all = true;
    for (int i = 0; i < 2; i++) {
        if (!g_workerYieldOk[i]) {
            continue;
        }
        uint8_t* at = g_eng.main + kWorkerYields[i].rva;
        uint32_t cur;
        memcpy(&cur, at + 1, 4);
        if (cur != want && !writeProtected(at + 1, &want, 4)) {
            logf("worker yields: could not write main+%X", kWorkerYields[i].rva);
            all = false;
        }
    }
    InterlockedExchange(&g_workerYieldsSleep, sleep && all ? 1 : 0);
}

static void installWorkerYields() {
    if (!g_eng.main || !g_eng.fk) {
        return;
    }
    const void* yield = (const void*)GetProcAddress((HMODULE)g_eng.fk, "OSYieldThread");
    int ok = 0;
    for (int i = 0; i < 2; i++) {
        const uint8_t* at = g_eng.main + kWorkerYields[i].rva;
        uint32_t imm;
        int32_t disp;
        memcpy(&imm, at + 1, 4);
        memcpy(&disp, at + 7, 4);
        // the call goes through main.dll's import of OSYieldThread
        const bool viaImport = at[5] == 0xFF && at[6] == 0x15 && yield &&
                               *(const void* const*)(at + 11 + disp) == yield;
        g_workerYieldOk[i] = at[0] == 0xB9 && imm == kWorkerYieldStock && viaImport;
        if (!g_workerYieldOk[i]) {
            logf("worker yields: main+%X (%s) is not mov ecx, 10 before a call to "
                 "OSYieldThread; left alone", kWorkerYields[i].rva, kWorkerYields[i].what);
        }
        ok += g_workerYieldOk[i] ? 1 : 0;
    }
    if (!g_cfg.fixWorkerSpin) {
        logf("worker yields: as shipped (FixWorkerSpin=0): two loops yield 10 us, Sleep(0), "
             "a core each");
        return;
    }
    setWorkerYields(true);
    logf("worker yields: %d of 2 loops sleep 1 ms between polls (stock 10 us, Sleep(0): a "
         "core each)", ok);
}

// ---------------------------------------------------------------------------
// The intro logos (SkipIntro)
//
// The title, cTitle (a static object at main+B74400), runs a state machine:
// main+600FF0 dispatches on its byte +14, the step within a state is +15.
// The first time in a session (main+5FF830, which then sets bit 27 of
// main+B6ACC4) it starts in state 0, main+601270, which shows the CAPCOM,
// HEXA DRIVE and CRIWARE logos: some 16 s after the boot's loading screen,
// each logo held for its frames unless a button cuts it short. State 0's
// first test is a skip the game never asks for: with bit 15 of the flags at
// main+B6ACC8 set, it clears the bit and goes to state 2, where the last
// logo hands over, before any logo is drawn. Nothing in main.dll sets that
// bit, and every write to the word is a one-bit lock cmpxchg, so a bit set
// here stays until state 0 takes it. With SkipIntro the install sets it, a
// few seconds before the title starts. Measured 2026-11-27: the story
// scroll began 5.4 s after the patch was ready instead of 23.5, and the
// title, a save's load and play went on as usual. A title already past its
// first step (a late install) is left alone, since a skip mid-logo would
// leave that logo's sprite on screen. SkipIntro=0 keeps the logos.
// tools/verify_skip_intro.py checks the title's code and the flags' writes.
// ---------------------------------------------------------------------------
static const uint32_t kTitleRva = 0xB74400;       // cTitle
static const uint32_t kTitleFlagsRva = 0xB6ACC8;  // the flags its state 0 tests
static const uint32_t kTitleLogosRva = 0x601270;  // state 0
static const LONG kTitleSkipBit = 15;

static void installSkipIntro() {
    if (!g_cfg.skipIntro || !g_eng.main) {
        return;
    }
    const uint8_t* s = g_eng.main + kTitleLogosRva;
    int32_t disp;
    memcpy(&disp, s + 8, 4);
    // mov edx, [flags]; mov rbx, rcx; mov eax, edx; shr eax, 15; test al, 1;
    // je ...; and, past the skip's lock cmpxchg, mov word [rbx+14], 2
    const bool code = s[6] == 0x8B && s[7] == 0x15 &&
                      (int64_t)kTitleLogosRva + 12 + disp == (int64_t)kTitleFlagsRva &&
                      !memcmp(s + 0x0C, "\x48\x8B\xD9\x8B\xC2\xC1\xE8\x0F\xA8\x01\x74", 11) &&
                      !memcmp(s + 0x43, "\x66\xC7\x43\x14\x02\x00", 6);
    if (!code) {
        logf("skip intro: main+%X is not the title's logo state as expected; the logos stay",
             kTitleLogosRva);
        return;
    }
    const uint8_t* title = g_eng.main + kTitleRva;
    if (title[0x14] != 0 || title[0x15] != 0) {
        logf("skip intro: the title has already started (state %u, step %u); the logos stay",
             title[0x14], title[0x15]);
        return;
    }
    InterlockedOr((volatile LONG*)(g_eng.main + kTitleFlagsRva), 1L << kTitleSkipBit);
    logf("skip intro: the CAPCOM, HEXA DRIVE and CRIWARE logos are skipped (the title's own "
         "skip, main+%X bit %ld)", kTitleFlagsRva, (long)kTitleSkipBit);
}

// The loading screens' open and done bytes, for fast loading: the screen's
// loop (main+437360) leaves when both are set, `cmp byte ptr [B31981], 0` at
// main+437428 and `cmp byte ptr [B31980], 0` at main+437431. And the area
// change's bit, 15 of main+B6B2AC: set by the change's setup (`mov edx,
// [B6B2AC]` ... `bts ecx, 0xF` at main+4896D0), cleared by the area loader
// once it is done (the same with `btr` at main+494A30). The file manager's
// own NOW LOADING screen (main+1AFB9F) only opens while it is clear. The
// loading screen's game is bit 18 of main+B217C4, as the screen's "may it
// close" (main+437130) reads it: `mov eax, [B217C4]; shr eax, 0x12; test
// al, 1` at main+43714E. The boot's screen is bit 4 of main+B6B2B0: the boot
// load (main+4B52C0) sets it (`or ecx, 0x10` at main+4B52E0) and then opens
// the screen, whose task takes it as its type 4 and clears it on leaving
// (`and ecx, 0xFFFFFFEF` at main+437490); nothing else sets it.
static const uint32_t kLoadOpenRva = 0xB31980, kLoadDoneRva = 0xB31981;
static const uint32_t kAreaChangeRva = 0xB6B2AC, kLoadGameRva = 0xB217C4;
static const uint32_t kLoadKindRva = 0xB6B2B0;

// `mov edx, dword ptr [rip+X]; mov ecx, edx; <op...>` at rva, X = rva32
static bool flagOpAt(const uint8_t* main, uint32_t rva, uint32_t rva32, const char* op,
                     size_t opLen) {
    const uint8_t* p = main + rva;
    int32_t d;
    memcpy(&d, p + 2, 4);
    return p[0] == 0x8B && p[1] == 0x15 && (int64_t)rva + 6 + d == (int64_t)rva32 &&
           p[6] == 0x8B && p[7] == 0xCA && !memcmp(p + 8, op, opLen);
}

// `mov edx, dword ptr [rip+X]; mov ecx, edx; <op> ecx, 0xF` at rva, X = rva32
static bool areaChangeBitAt(const uint8_t* main, uint32_t rva, uint8_t op, uint32_t rva32) {
    const uint8_t* p = main + rva;
    int32_t d;
    memcpy(&d, p + 2, 4);
    return p[0] == 0x8B && p[1] == 0x15 && (int64_t)rva + 6 + d == (int64_t)rva32 &&
           p[6] == 0x8B && p[7] == 0xCA && p[8] == 0x0F && p[9] == 0xBA && p[10] == op &&
           p[11] == 0x0F;
}

static void installFastLoad() {
    if (!g_eng.main) {
        return;
    }
    const uint8_t* a = g_eng.main + 0x437428;
    const uint8_t* b = g_eng.main + 0x437431;
    const uint8_t* c = g_eng.main + 0x43714E;
    int32_t da, db, dc;
    memcpy(&da, a + 2, 4);
    memcpy(&db, b + 2, 4);
    memcpy(&dc, c + 2, 4);
    if (a[0] != 0x80 || a[1] != 0x3D || a[6] != 0 || 0x437428 + 7 + da != (int64_t)kLoadDoneRva ||
        b[0] != 0x80 || b[1] != 0x3D || b[6] != 0 || 0x437431 + 7 + db != (int64_t)kLoadOpenRva ||
        c[0] != 0x8B || c[1] != 0x05 || 0x43714E + 6 + dc != (int64_t)kLoadGameRva ||
        memcmp(c + 6, "\xC1\xE8\x12\xA8\x01", 5) ||
        !areaChangeBitAt(g_eng.main, 0x4896D0, 0xE9, kAreaChangeRva) ||
        !areaChangeBitAt(g_eng.main, 0x494A30, 0xF1, kAreaChangeRva) ||
        !flagOpAt(g_eng.main, 0x4B52E0, kLoadKindRva, "\x83\xC9\x10", 3) ||
        !flagOpAt(g_eng.main, 0x437490, kLoadKindRva, "\x83\xE1\xEF", 3)) {
        logf("fast loading: the loading screen's loop is not as expected; off");
        return;
    }
    g_loadDone = g_eng.main + kLoadDoneRva;
    g_areaChange = (const volatile LONG*)(g_eng.main + kAreaChangeRva);
    g_loadGame = (const volatile LONG*)(g_eng.main + kLoadGameRva);
    g_loadKind = (const volatile LONG*)(g_eng.main + kLoadKindRva);
    g_loadOpen = g_eng.main + kLoadOpenRva;  // last: fastLoadFrame tests it first
    InterlockedExchange(&g_fastLoad, g_cfg.fastLoading ? 1 : 0);
    logf("fast loading: %s", g_cfg.fastLoading
                                 ? "on (the boot's and an area change's loading screens run as "
                                   "fast as frames can be made, one shown per slot; at 60 and "
                                   "120)"
                                 : "off (FastLoading=0: loading screens at the frame rate)");
}

// ---------------------------------------------------------------------------
// The top resolution (NativeResolution)
//
// The 3D scene renders at one of ten sizes, hx::Size {w, h} at main+7E7020,
// built by main.dll's static initializer main+12BBE0: 640x480, 800x600,
// 1024x768, 1280x720, 1360x768, 1366x768, 1600x900, 1920x1080, 2560x1440 and
// 3840x2160 (okami_cnf.ini's WindowSize is the index). In borderless and
// fullscreen, WindowControl::setResolution (main+164710) takes the largest
// entry that fits the monitor (main+1639A0, from index 9 down) and makes the
// render targets that size (resizeRenderBuffers, main+164360); the back
// buffer stays at the monitor's size and the scene is stretched to it. So on
// a monitor larger than 4K the scene is 4K. NativeResolution puts the
// monitor's own size (the largest 16:9 that fits it) at index 9 when that is
// larger than 3840x2160: the game's highest resolution then renders at it.
// The entry is data, read whenever the game applies a resolution; the
// install runs first of all, ahead of the game's first one. If the game has
// already applied index 9, the install asks for it again through
// requestResolution's two fields (main+1642C0: +28 = the index, +20 = 1),
// which WindowControl::update applies on the game's own thread.
// ---------------------------------------------------------------------------
static const uint32_t kResTableRva = 0x7E7020;           // 10 x {int w, int h}
static const uint32_t kWindowControlRva = 0x7E6B70;      // the singleton's object
static const uint32_t kWindowControlGuardRva = 0x7E6BB0; // its thread-safe static's guard
static const int32_t kResTableStock[10][2] = {{640, 480},   {800, 600},   {1024, 768},
                                              {1280, 720},  {1360, 768},  {1366, 768},
                                              {1600, 900},  {1920, 1080}, {2560, 1440},
                                              {3840, 2160}};
static int32_t g_nativeRes[2] = {0, 0};  // the size put at index 9; 0 = none

// The largest 16:9 size within a monitor of W x H, the width a multiple of 16
// (so the height is a whole 9/16 of it).
static void nativeSizeFor(int32_t W, int32_t H, int32_t* w, int32_t* h) {
    int64_t ww = W;
    if (ww * 9 > (int64_t)H * 16) {
        ww = (int64_t)H * 16 / 9;
    }
    ww &= ~(int64_t)15;
    *w = (int32_t)ww;
    *h = (int32_t)(ww / 16 * 9);
}

// The code the change relies on: the pickers start at index 9's entry
// (`mov ebx, 9; lea rax|rcx, [main+7E7068]` at main+163A2C and +163BA6),
// requestResolution is `mov byte [rcx+20], 1; mov [rcx+28], edx; ret`,
// getResolutionId (main+1462A0) `mov eax, [rcx+C]; ret`, the singleton's
// getter (main+152B80) tests the guard at main+7E6BB0 and returns the object
// at main+7E6B70, index 9's label is message 0x2D2 (main+15C957), and the
// message lookup is main+1C8A80 on the object at [main+79BEF8] (main+15D0B8).
static bool nativeResolutionCodeOk(const uint8_t* m) {
    auto ripTo = [m](uint32_t rva, uint32_t len, uint32_t dispOff, uint32_t want) {
        int32_t d;
        memcpy(&d, m + rva + dispOff, 4);
        return (int64_t)rva + len + d == (int64_t)want;
    };
    return !memcmp(m + 0x163A2C, "\xBB\x09\x00\x00\x00\x48\x8D\x05", 8) &&
           ripTo(0x163A31, 7, 3, kResTableRva + 9 * 8) &&
           !memcmp(m + 0x163BA6, "\xBB\x09\x00\x00\x00\x48\x8D\x0D", 8) &&
           ripTo(0x163BAB, 7, 3, kResTableRva + 9 * 8) &&
           !memcmp(m + 0x1642C0, "\xC6\x41\x20\x01\x89\x51\x28\xC3", 8) &&
           !memcmp(m + 0x1462A0, "\x8B\x41\x0C\xC3", 4) &&
           !memcmp(m + 0x152BAA, "\x39\x05", 2) && ripTo(0x152BAA, 6, 2, kWindowControlGuardRva) &&
           !memcmp(m + 0x152BC7, "\x48\x8D\x1D", 3) && ripTo(0x152BC7, 7, 3, kWindowControlRva) &&
           !memcmp(m + 0x15C957, "\x41\xB8\xD2\x02\x00\x00", 6) &&
           !memcmp(m + 0x15D0B8, "\x48\x8B\x0D", 3) && ripTo(0x15D0B8, 7, 3, 0x79BEF8) &&
           !memcmp(m + 0x1C8A80,
                   "\x44\x0F\xB7\xC2\x41\x8B\xC0\x41\x81\xE0\xFF\x0F\x00\x00\x48\xC1\xE8\x0C"
                   "\x48\x8B\x0C\xC1\x42\x8B\x44\xC1\x04\x48\x03\xC1\xC3",
                   31);
}

// The install for a display of W x H (the primary display's, or the
// self-test's); true when it changed index 9.
static bool installNativeResolutionFor(int32_t W, int32_t H) {
    uint8_t* m = g_eng.main;
    int32_t* table = (int32_t*)(m + kResTableRva);
    bool stock = true;
    for (int i = 0; i < 10; i++) {
        stock &= table[2 * i] == kResTableStock[i][0] && table[2 * i + 1] == kResTableStock[i][1];
    }
    if (!stock || !nativeResolutionCodeOk(m)) {
        logf("native resolution: the resolution table or its code is not as expected; the "
             "resolutions stay as shipped");
        return false;
    }
    int32_t w, h;
    nativeSizeFor(W, H, &w, &h);
    if (w <= 3840 || h <= 2160) {
        logf("native resolution: the display (%dx%d) is not larger than 4K; the resolutions "
             "stay as shipped", W, H);
        return false;
    }
    // one aligned 8-byte store: a reader sees 3840x2160 or the new size
    const uint64_t v = (uint64_t)(uint32_t)w | ((uint64_t)(uint32_t)h << 32);
    if (!writeProtected(table + 18, &v, sizeof(v))) {
        logf("native resolution: the table could not be written");
        return false;
    }
    g_nativeRes[0] = w;
    g_nativeRes[1] = h;
    // MSVC's thread-safe static guard: 0 before the object is built, -1 while
    // it is, then the epoch counter, which starts at INT_MIN, so a built
    // object's guard is negative (0x80000008 in the running game)
    const LONG guard = *(const volatile LONG*)(m + kWindowControlGuardRva);
    uint8_t* wc = m + kWindowControlRva;
    const bool applied = guard != 0 && guard != -1 && *(volatile int32_t*)(wc + 0xC) == 9;
    if (applied) {
        *(volatile int32_t*)(wc + 0x28) = 9;
        MemoryBarrier();
        *(volatile uint8_t*)(wc + 0x20) = 1;
    }
    logf("native resolution: the top resolution, 3840x2160, is now %dx%d for this %dx%d "
         "display%s", w, h, W, H,
         applied ? "; the game had applied it already and is asked to apply it again" : "");
    return true;
}

static void installNativeResolution() {
    if (!g_cfg.nativeResolution || !g_eng.main) {
        return;
    }
    DEVMODEW dm;
    memset(&dm, 0, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) {
        logf("native resolution: the primary display's mode is unknown; the resolutions stay "
             "as shipped");
        return;
    }
    installNativeResolutionFor((int32_t)dm.dmPelsWidth, (int32_t)dm.dmPelsHeight);
}

// The device's render resolution (flower_kernel: M2Render_ -> getDevice ->
// getRenderResolution, plain getters), for the log and the scene control.
static bool renderResolution(int32_t out[2]) {
    typedef void* (*M2RenderFn)();
    typedef void* (*GetDeviceFn)(const void*);
    typedef int32_t* (*GetSizeFn)(const void*, int32_t*);
    static M2RenderFn m2r = nullptr;
    static GetDeviceFn dev = nullptr;
    static GetSizeFn res = nullptr;
    if (!res) {
        HMODULE fk = GetModuleHandleA("flower_kernel.dll");
        if (!fk) {
            return false;
        }
        m2r = (M2RenderFn)(void*)GetProcAddress(fk, "?M2Render_@m2@@YAPEAVRender@system@1@XZ");
        dev = (GetDeviceFn)(void*)GetProcAddress(
            fk, "?getDevice@Render@system@m2@@QEBAPEAVDevice@render@3@XZ");
        res = (GetSizeFn)(void*)GetProcAddress(
            fk, "?getRenderResolution@Device@render@m2@@QEBA?AUSize@hx@@XZ");
        if (!m2r || !dev || !res) {
            res = nullptr;
            return false;
        }
    }
    void* r = m2r();
    void* d = r ? dev(r) : nullptr;
    if (!d) {
        return false;
    }
    out[0] = out[1] = 0;
    res(d, out);
    return out[0] > 0 && out[1] > 0;
}

// The top resolution's label. The option shows message 0x2C9 + its index
// (main+15C890: `mov r8d, 0x2D2` at main+15C957 for index 9), fixed text such
// as "3840 x 2160px". A message is 16-bit glyph codes ended by one whose high
// byte is 0x80, the visible ones below 0x8000 and then control codes (each
// label ends A301 8001; the digits are 000D + d, the space 0000, x 0048 and
// p 0040), found through the message object at [main+79BEF8]: bank
// id >> 12, then id & 0xFFF's offset at bank + 4 + 8 * (id & 0xFFF)
// (main+1C8A80). The game rewrites its refresh rate's message (0x2DA) in
// place the same way (main+15D030). The patch reads the ten labels against
// their sizes to learn each character's glyph (each must always get the same
// one), then writes "W x Hpx" over 0x2D2, from the watcher, whenever it finds
// the shipped text there (a bank loaded again brings it back).
static const uint32_t kMessagesRva = 0x79BEF8;
static const uint16_t kResLabelMsg = 0x2C9;  // + the index
static volatile LONG g_nativeLabels = 0;     // times 0x2D2 was written

// message `id`'s glyph codes: `len` visible ones (below 0x8000), then control
// codes up to the end code at `end`; false if the table is not there yet or
// the message is longer than `cap`
static bool messageGlyphs(const uint8_t* m, uint16_t id, uint16_t** out, int* len, int* end,
                          int cap) {
    uint8_t* const* obj = (uint8_t* const*)(m + kMessagesRva);
    if (!readableRange(obj, 8) || !*obj || !readableRange(*obj + 8 * (id >> 12), 8)) {
        return false;
    }
    uint8_t* bank = *(uint8_t* const*)(*obj + 8 * (id >> 12));
    const size_t entry = 4 + 8 * (size_t)(id & 0xFFF);
    if (!bank || !readableRange(bank + entry, 4)) {
        return false;
    }
    uint16_t* g = (uint16_t*)(bank + *(const uint32_t*)(bank + entry));
    if (!readableRange(g, 2 * (size_t)(cap + 1))) {
        return false;
    }
    int visible = -1;
    for (int i = 0; i <= cap; i++) {
        if (visible < 0 && (g[i] & 0x8000)) {
            visible = i;
        }
        if ((g[i] & 0xFF00) == 0x8000) {
            *out = g;
            *len = visible;
            *end = i;
            return true;
        }
    }
    return false;
}

static void nativeLabelPoll() {
    const uint8_t* m = g_eng.main;
    static int pass = 0;
    if (!m || !g_nativeRes[0] || ++pass % 10) {  // once a second
        return;
    }
    // the glyph of each of "0123456789 xp", from the ten shipped labels
    static const char kChars[] = "0123456789 xp";
    int32_t glyph[sizeof(kChars) - 1];
    for (int32_t& v : glyph) {
        v = -1;
    }
    uint16_t* top = nullptr;
    int topLen = 0, topEnd = 0;
    char text[32];
    snprintf(text, sizeof(text), "%d x %dpx", g_nativeRes[0], g_nativeRes[1]);
    const int newLen = (int)strlen(text);
    for (int i = 0; i < 10; i++) {
        uint16_t* g;
        int n, e;
        if (!messageGlyphs(m, (uint16_t)(kResLabelMsg + i), &g, &n, &e, 24)) {
            return;  // not loaded yet
        }
        char want[32];
        snprintf(want, sizeof(want), "%d x %dpx", kResTableStock[i][0], kResTableStock[i][1]);
        if (i == 9) {
            top = g;
            topLen = n;
            topEnd = e;
            // already ours: nothing to do
            if (n == newLen) {
                bool ours = true;
                for (int k = 0; k < n && ours; k++) {
                    const char* c = strchr(kChars, text[k]);
                    ours = c && glyph[c - kChars] == g[k];
                }
                if (ours) {
                    return;
                }
            }
        }
        if (n != (int)strlen(want)) {
            static bool told = false;
            if (!told) {
                told = true;
                logf("native resolution: the resolution labels are not \"W x Hpx\" (message "
                     "0x%X has %d glyphs for \"%s\"); the top label stays", kResLabelMsg + i, n,
                     want);
            }
            return;
        }
        for (int k = 0; k < n; k++) {
            const char* c = strchr(kChars, want[k]);
            if (!c) {
                return;
            }
            int32_t& v = glyph[c - kChars];
            if (v < 0) {
                v = g[k];
            } else if (v != g[k]) {
                static bool told = false;
                if (!told) {
                    told = true;
                    logf("native resolution: the labels give '%c' two glyphs; the top label "
                         "stays", want[k]);
                }
                return;
            }
        }
    }
    // the new text from the learned glyphs, no longer than the old one
    if (!top || newLen > topLen) {
        return;
    }
    uint16_t out[32];
    for (int k = 0; k < newLen; k++) {
        const char* c = strchr(kChars, text[k]);
        if (!c || glyph[c - kChars] < 0) {
            return;
        }
        out[k] = (uint16_t)glyph[c - kChars];
    }
    // the new glyphs, then the label's own control codes and end code after them
    for (int k = topLen; k <= topEnd; k++) {
        out[newLen + k - topLen] = top[k];
    }
    for (int k = 0; k <= newLen + topEnd - topLen; k++) {
        top[k] = out[k];
    }
    if (InterlockedIncrement(&g_nativeLabels) == 1) {
        logf("native resolution: the top resolution's label (message 0x%X) reads \"%s\"",
             kResLabelMsg + 9, text);
    }
}

#include "graphics_runtime.h"
#include "audio_runtime.h"

// From the watcher: a line whenever the render resolution changes.
static void renderResolutionLog() {
    static int32_t last[2] = {0, 0};
    int32_t now[2];
    if (!renderResolution(now) || (now[0] == last[0] && now[1] == last[1])) {
        return;
    }
    graphics::setResolution(now[0], now[1]);
    logf("render resolution: %dx%d%s", now[0], now[1],
         g_nativeRes[0] && now[0] == g_nativeRes[0] && now[1] == g_nativeRes[1]
             ? " (the display's own, NativeResolution)"
             : "");
    last[0] = now[0];
    last[1] = now[1];
}

// ---------------------------------------------------------------------------
// The engine's device scan
//
// flower_kernel's ControllerManager starts a thread (its proc at
// flower_kernel+21880, the loop at +27FE0) that asks DirectInput for every
// attached device five times a second: IDirectInput8W::EnumDevices(0, every
// class; DIEnumKbdCallback; a list; DIEDFL_ATTACHEDONLY), then it swaps its
// two lists under a lock and sleeps OSYieldThread(200000). That is how a
// controller plugged in or out mid-game is noticed. Each scan walks the
// system's HID devices (SetupAPI and CfgMgr calls, a handle and requests to
// each), through the Steam overlay's and ReShade's hooks: 29 ms of CPU on the
// development PC, 12 to 17% of a core (2026-11-27). Its quit (Finalize)
// clears the thread's run flag and waits for it, so a longer sleep would hold
// the quit as long.
//
// flower_kernel takes DirectInput8Create from this DLL, so with FixDeviceScan
// the IDirectInput8W it gets is a wrapper: every method goes to the real
// object but EnumDevices, which answers from the last real listing of the
// same class and flags while that is current. A listing is current when it
// began more than 2 s after the last device change Windows reported
// (CM_Register_Notification: any device interface arriving or leaving; in
// those 2 s, while DirectInput's own view settles, every scan lists afresh,
// as shipped) and less than 5 s ago. A controller plugged in is still seen
// within the engine's 200 ms, and the CPU goes to a listing every 5 s.
// Without the notification (it failed to register) a listing holds 1 s.
// The callback gets the DIDEVICEINSTANCEW records as DirectInput gave them,
// in its order, and DIENUM_STOP ends the replay. tools/verify_device_scan.py
// runs the rules on a fake DirectInput (OkamiDeviceScanSelfTest).
// FixDeviceScan=0 (and Passthrough) hands the game the real object; the
// scene control's `devscan stock|cached` switches live.
// ---------------------------------------------------------------------------
static const GUID kIidUnknownCom = {0x00000000, 0x0000, 0x0000,
                                    {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID kIidDirectInput8W = {0xBF798031, 0x483A, 0x4DA2,
                                       {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
typedef BOOL(CALLBACK* DevEnumCallback)(const void* instance, void* ref);  // DIENUMDEVICESCALLBACKW
struct DevScanObj;
struct DevScanVtbl {  // IDirectInput8W's methods, in its order
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(DevScanObj*, REFIID, void**);
    ULONG(STDMETHODCALLTYPE* AddRef)(DevScanObj*);
    ULONG(STDMETHODCALLTYPE* Release)(DevScanObj*);
    HRESULT(STDMETHODCALLTYPE* CreateDevice)(DevScanObj*, REFGUID, void**, IUnknown*);
    HRESULT(STDMETHODCALLTYPE* EnumDevices)(DevScanObj*, DWORD, DevEnumCallback, void*, DWORD);
    HRESULT(STDMETHODCALLTYPE* GetDeviceStatus)(DevScanObj*, REFGUID);
    HRESULT(STDMETHODCALLTYPE* RunControlPanel)(DevScanObj*, HWND, DWORD);
    HRESULT(STDMETHODCALLTYPE* Initialize)(DevScanObj*, HINSTANCE, DWORD);
    HRESULT(STDMETHODCALLTYPE* FindDevice)(DevScanObj*, REFGUID, LPCWSTR, GUID*);
    HRESULT(STDMETHODCALLTYPE* EnumDevicesBySemantics)(DevScanObj*, LPCWSTR, void*, void*,
                                                       void*, DWORD);
    HRESULT(STDMETHODCALLTYPE* ConfigureDevices)(DevScanObj*, void*, void*, DWORD, void*);
};
// The wrapper, laid out as a COM object. `real` is DirectInput's object, read
// only through its vtable (its first field), which has the same shape.
struct DevScanObj {
    const DevScanVtbl* vtbl;
    volatile LONG ref;
    DevScanObj* real;
};

struct DevListing {
    DWORD type = 0, flags = 0;
    LONGLONG at = 0;              // QPC when the real listing began; 0 = none
    std::vector<uint8_t> bytes;   // the DIDEVICEINSTANCEW records, as DirectInput gave them
    std::vector<uint32_t> offs;   // where each starts
};
static const int kDevSettleMs = 2000;     // after a change, every scan lists this long
static const int kDevMaxAgeMs = 5000;     // a listing's longest life
static const int kDevBlindAgeMs = 1000;   // ... without the change notification
static DevListing g_devListings[4];
static SRWLOCK g_devLock = SRWLOCK_INIT;
static volatile LONGLONG g_devChangeAt = 0;  // QPC of the last device change reported (0: none)
static volatile LONG g_devChanges = 0;
static volatile LONG g_devNotified = 0;      // the change notification is registered
static volatile LONG g_devScanMuted = 0;     // the scene control's `devscan stock`
static volatile LONG g_devScanWraps = 0, g_devScanCalls = 0, g_devScanLists = 0;
static volatile LONG g_devScanItems = 0;     // devices in the last real listing

// The rule: a listing that began at `at` answers at `now` (QPC ticks at
// `freq`) if it began more than the settle time after the last change and
// less than its longest life ago.
static bool devListingCurrent(LONGLONG at, LONGLONG now, LONGLONG changeAt, bool notified,
                              LONGLONG freq) {
    if (!at) {
        return false;
    }
    if (changeAt && at <= changeAt + freq * kDevSettleMs / 1000) {
        return false;
    }
    return now - at < freq * (notified ? kDevMaxAgeMs : kDevBlindAgeMs) / 1000;
}

struct DevCollect {
    std::vector<uint8_t>* bytes;
    std::vector<uint32_t>* offs;
};

static BOOL CALLBACK devCollect(const void* instance, void* ctx) {
    DevCollect* c = (DevCollect*)ctx;
    const DWORD size = instance ? *(const DWORD*)instance : 0;
    if (size >= sizeof(DWORD) && size <= 4096) {
        const uint8_t* p = (const uint8_t*)instance;
        c->offs->push_back((uint32_t)c->bytes->size());
        c->bytes->insert(c->bytes->end(), p, p + size);
    }
    return TRUE;  // DIENUM_CONTINUE: the listing is always whole
}

// EnumDevices on the wrapper, at `now`. ignoreChanges is the self-test's
// broken rule (a listing outlives a device change).
static HRESULT devScanEnum(DevScanObj* w, DWORD type, DevEnumCallback cb, void* ref, DWORD flags,
                           LONGLONG now, LONGLONG freq, bool ignoreChanges) {
    if (!cb || g_devScanMuted) {
        return w->real->vtbl->EnumDevices(w->real, type, cb, ref, flags);
    }
    InterlockedIncrement(&g_devScanCalls);
    const LONGLONG changeAt = ignoreChanges ? 0 : g_devChangeAt;
    const bool notified = g_devNotified != 0;
    std::vector<uint8_t> bytes;
    std::vector<uint32_t> offs;
    bool have = false;
    AcquireSRWLockShared(&g_devLock);
    for (const DevListing& l : g_devListings) {
        if (l.at && l.type == type && l.flags == flags) {
            if (devListingCurrent(l.at, now, changeAt, notified, freq)) {
                bytes = l.bytes;
                offs = l.offs;
                have = true;
            }
            break;
        }
    }
    ReleaseSRWLockShared(&g_devLock);
    if (!have) {
        DevCollect c = {&bytes, &offs};
        const HRESULT hr = w->real->vtbl->EnumDevices(w->real, type, devCollect, &c, flags);
        if (FAILED(hr)) {
            return hr;
        }
        InterlockedIncrement(&g_devScanLists);
        const LONG was = InterlockedExchange(&g_devScanItems, (LONG)offs.size());
        if (was && was != (LONG)offs.size()) {
            logf("device scan: DirectInput lists %ld devices (was %ld)", (long)offs.size(),
                 (long)was);
        }
        AcquireSRWLockExclusive(&g_devLock);
        DevListing* slot = nullptr;  // this key's, else a free one, else the oldest
        for (DevListing& l : g_devListings) {
            if (l.at && l.type == type && l.flags == flags) {
                slot = &l;
                break;
            }
        }
        for (DevListing& l : g_devListings) {
            if (!slot && !l.at) {
                slot = &l;
            }
        }
        if (!slot) {
            slot = &g_devListings[0];
            for (DevListing& l : g_devListings) {
                if (l.at < slot->at) {
                    slot = &l;
                }
            }
        }
        if (!slot->at || slot->type != type || slot->flags != flags || now >= slot->at) {
            slot->type = type;  // keep a newer listing another thread stored meanwhile
            slot->flags = flags;
            slot->at = now;
            slot->bytes = bytes;
            slot->offs = offs;
        }
        ReleaseSRWLockExclusive(&g_devLock);
    }
    for (uint32_t o : offs) {
        if (!cb(bytes.data() + o, ref)) {
            break;  // DIENUM_STOP
        }
    }
    return S_OK;  // DI_OK
}

static HRESULT STDMETHODCALLTYPE devQueryInterface(DevScanObj* w, REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    if (IsEqualGUID(riid, kIidUnknownCom) || IsEqualGUID(riid, kIidDirectInput8W)) {
        InterlockedIncrement(&w->ref);
        *ppv = w;
        return S_OK;
    }
    return w->real->vtbl->QueryInterface(w->real, riid, ppv);
}
static ULONG STDMETHODCALLTYPE devAddRef(DevScanObj* w) {
    return (ULONG)InterlockedIncrement(&w->ref);
}
static ULONG STDMETHODCALLTYPE devRelease(DevScanObj* w) {
    const LONG n = InterlockedDecrement(&w->ref);
    if (n == 0) {
        w->real->vtbl->Release(w->real);
        HeapFree(GetProcessHeap(), 0, w);
    }
    return (ULONG)n;
}
static HRESULT STDMETHODCALLTYPE devCreateDevice(DevScanObj* w, REFGUID g, void** dev,
                                                 IUnknown* outer) {
    return w->real->vtbl->CreateDevice(w->real, g, dev, outer);
}
static HRESULT STDMETHODCALLTYPE devEnumDevices(DevScanObj* w, DWORD type, DevEnumCallback cb,
                                                void* ref, DWORD flags) {
    return devScanEnum(w, type, cb, ref, flags, qpc(), g_qpcFreq, false);
}
static HRESULT STDMETHODCALLTYPE devGetDeviceStatus(DevScanObj* w, REFGUID g) {
    return w->real->vtbl->GetDeviceStatus(w->real, g);
}
static HRESULT STDMETHODCALLTYPE devRunControlPanel(DevScanObj* w, HWND h, DWORD f) {
    return w->real->vtbl->RunControlPanel(w->real, h, f);
}
static HRESULT STDMETHODCALLTYPE devInitialize(DevScanObj* w, HINSTANCE h, DWORD v) {
    return w->real->vtbl->Initialize(w->real, h, v);
}
static HRESULT STDMETHODCALLTYPE devFindDevice(DevScanObj* w, REFGUID g, LPCWSTR name,
                                               GUID* out) {
    return w->real->vtbl->FindDevice(w->real, g, name, out);
}
static HRESULT STDMETHODCALLTYPE devEnumDevicesBySemantics(DevScanObj* w, LPCWSTR user,
                                                           void* format, void* cb, void* ref,
                                                           DWORD flags) {
    return w->real->vtbl->EnumDevicesBySemantics(w->real, user, format, cb, ref, flags);
}
static HRESULT STDMETHODCALLTYPE devConfigureDevices(DevScanObj* w, void* cb, void* params,
                                                     DWORD flags, void* ref) {
    return w->real->vtbl->ConfigureDevices(w->real, cb, params, flags, ref);
}
static const DevScanVtbl kDevScanVtbl = {
    devQueryInterface, devAddRef,          devRelease,    devCreateDevice,
    devEnumDevices,    devGetDeviceStatus, devRunControlPanel, devInitialize,
    devFindDevice,     devEnumDevicesBySemantics, devConfigureDevices,
};

// CM_Register_Notification (cfgmgr32, Windows 8 on), taken at run time.
struct CmNotifyFilter {  // CM_NOTIFY_FILTER
    DWORD cbSize, flags, filterType, reserved;
    union {
        GUID classGuid;
        HANDLE target;
        WCHAR instanceId[200];
    } u;
};
static_assert(sizeof(CmNotifyFilter) == 416, "CM_NOTIFY_FILTER is 416 bytes on x64");
typedef DWORD(CALLBACK* CmNotifyCallback)(void*, void*, DWORD, void*, DWORD);
typedef DWORD(WINAPI* CmRegisterNotificationFn)(CmNotifyFilter*, void*, CmNotifyCallback, void**);

static DWORD CALLBACK devChanged(void*, void*, DWORD action, void*, DWORD) {
    if (action <= 1) {  // CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL, ...REMOVAL
        const LONGLONG now = qpc();
        const LONGLONG last = InterlockedExchange64(&g_devChangeAt, now);
        const LONG n = InterlockedIncrement(&g_devChanges);
        if (!last || now - last > g_qpcFreq) {  // a burst is one line
            logf("device scan: Windows reports a device %s (%ld so far); every scan lists "
                 "for 2 s", action == 0 ? "added" : "removed", (long)n);
        }
    }
    return ERROR_SUCCESS;
}

static void devNotifyStart() {
    static volatile LONG started = 0;
    if (InterlockedExchange(&started, 1)) {
        return;
    }
    const HMODULE cm = LoadLibraryA("cfgmgr32.dll");
    const CmRegisterNotificationFn reg =
        cm ? (CmRegisterNotificationFn)GetProcAddress(cm, "CM_Register_Notification") : nullptr;
    CmNotifyFilter f = {};
    f.cbSize = sizeof(f);
    f.flags = 1;       // CM_NOTIFY_FILTER_FLAG_ALL_INTERFACE_CLASSES
    f.filterType = 0;  // CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE
    void* handle = nullptr;
    const DWORD cr = reg ? reg(&f, nullptr, devChanged, &handle) : 0xFFFFFFFFu;
    if (cr == 0) {
        InterlockedExchange(&g_devNotified, 1);
    }
    logf("device scan: the engine's DirectInput scans are answered from a list, re-listed %s",
         cr == 0 ? "2 s after a device is added or removed and every 5 s"
                 : "every 1 s (no device change notification)");
    if (cr) {
        logf("device scan: CM_Register_Notification %s (%lu)",
             reg ? "failed" : "is missing", (unsigned long)cr);
    }
}

// From DirectInput8Create: the wrapper around DirectInput's object, or null.
static void* devScanWrap(void* real) {
    DevScanObj* w = (DevScanObj*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(DevScanObj));
    if (!w) {
        return nullptr;
    }
    w->vtbl = &kDevScanVtbl;
    w->ref = 1;  // the caller's reference; the real one's is now the wrapper's
    w->real = (DevScanObj*)real;
    InterlockedIncrement(&g_devScanWraps);
    return w;
}

// Offline, for tools/verify_device_scan.py: the wrapper over a fake
// DirectInput (three devices, then four) on a simulated clock in ms, one
// line per case: `case NAME lists L items A,B,.. hr 0xH`. ignoreChanges is
// the broken rule (--break changes).
struct DevFake {
    const DevScanVtbl* vtbl;
    LONG ref;
    LONG lists;  // its EnumDevices calls
    int count;   // devices listed
    int fail;    // EnumDevices fails
};
static HRESULT STDMETHODCALLTYPE devFakeQuery(DevScanObj*, REFIID, void** ppv) {
    *ppv = nullptr;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE devFakeAddRef(DevScanObj* o) {
    return (ULONG)++((DevFake*)o)->ref;
}
static ULONG STDMETHODCALLTYPE devFakeRelease(DevScanObj* o) {
    return (ULONG)--((DevFake*)o)->ref;
}
static HRESULT STDMETHODCALLTYPE devFakeEnum(DevScanObj* o, DWORD, DevEnumCallback cb, void* ref,
                                             DWORD) {
    DevFake* f = (DevFake*)o;
    f->lists++;
    if (f->fail) {
        return E_FAIL;
    }
    for (int i = 0; i < f->count; i++) {
        uint8_t rec[1100] = {};  // sizeof(DIDEVICEINSTANCEW)
        const DWORD size = sizeof(rec);
        const DWORD id = (DWORD)(i + 1);
        memcpy(rec, &size, 4);
        memcpy(rec + 4, &id, 4);  // guidInstance.Data1
        if (!cb(rec, ref)) {
            break;
        }
    }
    return S_OK;
}

struct DevSeen {
    std::vector<DWORD> ids;
    int stopAfter;  // 0 = never
};
static BOOL CALLBACK devSeenCallback(const void* instance, void* ref) {
    DevSeen* s = (DevSeen*)ref;
    DWORD id;
    memcpy(&id, (const uint8_t*)instance + 4, 4);
    s->ids.push_back(id);
    return s->stopAfter && (int)s->ids.size() >= s->stopAfter ? FALSE : TRUE;
}

extern "C" __declspec(dllexport) int OkamiDeviceScanSelfTest(const char* outPath,
                                                             int ignoreChanges) {
    FILE* out = fopen(outPath, "w");
    if (!out) {
        return 1;
    }
    DevScanVtbl fv = {};  // the methods the wrapper calls here; the rest stay null
    fv.QueryInterface = devFakeQuery;
    fv.AddRef = devFakeAddRef;
    fv.Release = devFakeRelease;
    fv.EnumDevices = devFakeEnum;
    DevFake fake = {&fv, 1, 0, 3, 0};
    for (DevListing& l : g_devListings) {
        l = DevListing();
    }
    g_devChangeAt = 0;
    g_devNotified = 1;
    g_devScanMuted = 0;
    DevScanObj* w = (DevScanObj*)devScanWrap(&fake);
    const LONGLONG f = 1000;  // the clock in ms
    auto call = [&](const char* name, LONGLONG t, DWORD flags, int stopAfter) {
        DevSeen s;
        s.stopAfter = stopAfter;
        const HRESULT hr = devScanEnum(w, 0, devSeenCallback, &s, flags, t, f, ignoreChanges != 0);
        fprintf(out, "case %s lists %ld items ", name, (long)fake.lists);
        for (size_t i = 0; i < s.ids.size(); i++) {
            fprintf(out, "%s%lu", i ? "," : "", (unsigned long)s.ids[i]);
        }
        fprintf(out, "%s hr 0x%08lX\n", s.ids.empty() ? "-" : "", (unsigned long)hr);
    };
    call("first", 1000, 1, 0);
    call("replay", 2000, 1, 0);
    call("age_in", 5999, 1, 0);
    call("age_out", 6001, 1, 0);
    g_devChangeAt = 7000;
    call("change_a", 7200, 1, 0);
    call("change_b", 8000, 1, 0);
    call("change_c", 9000, 1, 0);
    call("settled", 9100, 1, 0);
    call("settled_replay", 9300, 1, 0);
    fake.count = 4;
    g_devChangeAt = 10000;
    call("added", 10100, 1, 0);
    call("added_settled", 12500, 1, 0);
    call("added_replay", 13000, 1, 0);
    call("stop", 13100, 1, 1);
    call("flags", 13200, 0x101, 0);
    call("flags_back", 13300, 1, 0);
    fake.fail = 1;
    call("fail", 13400, 0x10, 0);
    call("fail_again", 13500, 0x10, 0);
    fake.fail = 0;
    g_devNotified = 0;
    call("blind", 20000, 1, 0);
    call("blind_in", 20900, 1, 0);
    call("blind_out", 21100, 1, 0);
    g_devNotified = 1;
    g_devScanMuted = 1;
    call("stock_a", 21200, 1, 0);
    call("stock_b", 21300, 1, 0);
    g_devScanMuted = 0;
    // COM: the wrapper answers for itself and holds one reference to the real
    void* p = nullptr;
    const HRESULT q1 = w->vtbl->QueryInterface(w, kIidDirectInput8W, &p);
    const HRESULT q2 = w->vtbl->QueryInterface(w, kIidUnknownCom, &p);
    const ULONG r1 = w->vtbl->Release(w);
    const ULONG r2 = w->vtbl->Release(w);
    const LONG realBefore = fake.ref;
    const ULONG r3 = w->vtbl->Release(w);  // the last: the real one goes too
    fprintf(out, "com qi8w 0x%08lX qiunk 0x%08lX same %d releases %lu %lu %lu real %ld -> %ld\n",
            (unsigned long)q1, (unsigned long)q2, p == (void*)w ? 1 : 0, (unsigned long)r1,
            (unsigned long)r2, (unsigned long)r3, (long)realBefore, (long)fake.ref);
    fclose(out);
    for (DevListing& l : g_devListings) {
        l = DevListing();
    }
    g_devChangeAt = 0;
    g_devNotified = 0;
    return 0;
}

static bool g_speedFixTried = false;

// ---------------------------------------------------------------------------
// A decay the finder could not see
//
// find_decay_factors.py matches the damp that reads its constant inline:
//
//     movss xmm0, [rsi+0xE48]
//     mulss xmm0, dword ptr [rip+K]
//     movss [rsi+0xE48], xmm0
//
// When a function uses the same constant more than once the compiler hoists
// the load into a callee-saved register and the damp loses its rip operand:
//
//     movss xmm6, dword ptr [rip+K]     ... hundreds of bytes earlier
//     mulss xmm0, xmm6
//
// Same arithmetic, nothing left to match on. main+3B55C0 is one of these. It
// is hspeed *= 0.1 once per tick in the jump handler, and the first harness
// run caught it taking Amaterasu from 1.05917 to 0.00330 units per tick in six
// ticks, while she was still on the ground in the jump wind-up. She then
// launched with a third of a percent of her run speed. At 30 fps the same code
// runs a quarter as often, which is the whole difference.
//
// All eight sites found this way damp the one field, pl00+0xE48. The factor is
// a surviving fraction, so it takes the exponent directly: k^ts. 0.1 becomes
// 0.562 at 120 fps.
//
// The load is verified and left alone -- it may feed other things. What gets
// replaced is the multiply and the store after it, by a detour that multiplies
// by a private k^ts slot instead of the register. The register is never
// assumed to survive; only to have held k at the moment of the multiply, which
// is the thing the tool proves.
//
// src/hoisted_decay.h is generated by tools/find_hoisted_decay.py.
// ---------------------------------------------------------------------------

#include "hoisted_decay.h"

#define HOIST_N ((int)(sizeof(kHoistDecaySites) / sizeof(kHoistDecaySites[0])))
static float* g_hoistScale = nullptr;  // one k^ts per site
static int g_hoistPatched = 0;

static void installHoistDecay(uint8_t*& cur, uint8_t* end, float* slots) {
    if (!g_cfg.fixHoistDecay) {
        return;
    }
    g_hoistScale = slots;
    int done = 0, skipped = 0;
    for (int i = 0; i < HOIST_N; i++) {
        const HoistDecaySite& h = kHoistDecaySites[i];
        uint8_t* load = g_eng.main + h.loadRva;
        uint8_t* site = g_eng.main + h.mulRva;
        size_t span = (size_t)h.mulLen + (size_t)h.storeLen;
        slots[i] = h.k;
        // the load is the proof the register holds k; if it has moved, so has
        // the reasoning, and the site is left alone rather than guessed at
        if (memcmp(load, h.loadOrig, h.loadLen) != 0 ||
            memcmp(site, h.mulOrig, h.mulLen) != 0 ||
            memcmp(site + h.mulLen, h.storeOrig, h.storeLen) != 0) {
            logf("hoisted decay: %s does not match this build, not patched", h.what);
            skipped++;
            continue;
        }
        if (h.xmmD > 7 || span < 5 || (size_t)(end - cur) < span + 32) {
            skipped++;
            continue;
        }
        uint8_t* code = cur;
        size_t n = 0;
        code[n++] = 0xF3;
        code[n++] = 0x0F;
        code[n++] = 0x59;                                  // mulss xmmD, [rip+slot]
        code[n++] = (uint8_t)(0x05 | (h.xmmD << 3));
        int32_t dataDisp = (int32_t)((uint8_t*)&slots[i] - (code + n + 4));
        memcpy(code + n, &dataDisp, 4);
        n += 4;
        if (!copyDisplaced(code + n, h.storeOrig, h.storeLen, site + h.mulLen)) {
            skipped++;
            continue;
        }
        n += h.storeLen;
        code[n++] = 0xE9;
        int32_t back = (int32_t)((int64_t)(site + span) - (int64_t)(code + n + 4));
        memcpy(code + n, &back, 4);
        n += 4;
        int64_t rel = (int64_t)code - (int64_t)(site + 5);
        if (rel != (int32_t)rel) {
            skipped++;
            continue;
        }
        uint8_t patch[16];
        memset(patch, 0x90, sizeof(patch));
        patch[0] = 0xE9;
        int32_t rel32 = (int32_t)rel;
        memcpy(patch + 1, &rel32, 4);
        if (!writeProtected(site, patch, span)) {
            skipped++;
            continue;
        }
        cur = code + ((n + 15) & ~(size_t)15);
        done++;
    }
    g_hoistPatched = done;
    logf("hoisted decays: %d of %d speed damps scaled%s", done, HOIST_N,
         skipped ? " (some skipped, see above)" : "");
}

// A surviving fraction takes the exponent directly, the same rule the mode
// damping tables follow.
static void updateHoistDecay(bool on, float ts) {
    if (!g_hoistScale || !g_hoistPatched) {
        return;
    }
    for (int i = 0; i < HOIST_N; i++) {
        float want = (on && ts < 0.999f) ? powf(kHoistDecaySites[i].k, ts)
                                         : kHoistDecaySites[i].k;
        if (g_hoistScale[i] != want) {
            g_hoistScale[i] = want;
        }
    }
}

// ---------------------------------------------------------------------------
// How everything in the game turns
//
// main+2DA510 is the angular approach, and 162 call sites use it:
//
//     facing = wrap(facing + k * wrap(wrap(target) - wrap(facing)))
//
// with main+13F2E0 as the wrap to (-PI, PI]. k arrives in xmm2 and is a
// per-tick blend, so the fraction of the gap that SURVIVES a tick is (1 - k)
// and that is the quantity carrying the exponent:
//
//     k' = 1 - (1 - k)^ts
//
// The player ground turn passes 0.6 (main+3A7390), which should be 0.205 at
// 120 fps; unpatched she reaches the target heading three to four times too
// quickly. About half the call sites pass k in a register rather than a
// constant, so there is nothing to retarget at the call sites and the fix has
// to be here, at the one function they all go through.
//
// ts is only ever 1, 1/2 or 1/4, so the exponent is a chain of square roots
// rather than a call to powf, which matters when this runs for every actor
// every tick: 0 of them at 30 fps, one at 60, two at 120. Under VariableDt ts
// is the frame clock's, any value: 1/2 and 1/4 keep their roots, anything else
// takes count 3, a call to the pure-SSE pow helper emitted after the relocated
// prologue (the world animations' helper, behind a wrapper that keeps every
// register and lane but xmm3's low one), with ts in the float after the count.
//
// The transform is skipped unless 0 < k < 1. Outside that range (1 - k)^ts is
// either a NaN or a sign flip, and a caller passing k >= 1 means "snap to the
// target", which is already rate-independent.
//
// xmm3 and xmm4 are scratch: this function takes three float arguments, so
// xmm0-xmm2 are live and xmm3-xmm5 are volatile and dead at entry.
//
// Not every caller passes a stock per-tick blend, and converting the ones
// that do not is wrong twice over (tools/gen_turn_callers.py audits all 163,
// docs/animation/turn_callers.csv has the result):
//
//   37 build k from the engine's own per-mode table, g - 1 with g from a
//      {g^0.5, g} pair that mode_constants.h already rewrites to {g^ts, g}.
//      The jump handler's airborne steering (main+3B5530) passed
//      1.1^0.25 - 1 = 0.0241 at 120 fps and the hook made it 0.0061, a
//      quarter of the stock steering; stock wants 1 - 0.9^0.25 = 0.0260.
//      Each of those table reads is retargeted at a private {fast, stock}
//      pair whose fast slot holds the stock g while the hook converts, so the
//      hook sees the stock coefficient and converts it once, and holds the
//      real table's value while it does not, so the site reads what it did.
//   4  pass something that is not a per-tick blend at all: the keyframe
//      interpolator's fraction between two keys, and the motion blend-in's
//      1/n. Those calls are retargeted past the conversion, at the relocated
//      prologue the stub ends with.
//
// Both go in with the hook or not at all: the hook alone would double-scale
// every table caller. If a write fails the ones made are put back, and the
// stub's space in the cave goes back to the installers after this one. If one
// cannot be put back, the rest stay too (writeGroup) and pointing into the
// cave, so the cave is kept and the fix stranded: the count held at 0, so the
// stub goes straight to the relocated prologue, and the pairs kept at the real
// table's values, so a retargeted read reads what the original does.
// ---------------------------------------------------------------------------

#include "turn_callers.h"

static const uint32_t kTurnRva = 0x2DA510;
static const uint32_t kTurnResume = 0x2DA519;
// sub rsp, 0x58 ; movaps [rsp+0x40], xmm6 -- 9 bytes, neither rip-relative,
// so the pair relocates by plain copy
static const uint8_t kTurnOrig[9] = {0x48, 0x83, 0xEC, 0x58,
                                     0x0F, 0x29, 0x74, 0x24, 0x40};
static const int kTurnPairs = (int)(sizeof(kTurnPairEntries) / sizeof(kTurnPairEntries[0]));
static const int kTurnReads = (int)(sizeof(kTurnTableReads) / sizeof(kTurnTableReads[0]));
static const int kTurnBypasses = (int)(sizeof(kTurnBypass) / sizeof(kTurnBypass[0]));
static uint8_t* g_turnSqrtCount = nullptr;  // 0 at 30 fps, 1 at 60, 2 at 120, 3: powf by ts
static float* g_turnScale = nullptr;         // ts for count 3, the byte after the count's pad
static float* g_turnPairs = nullptr;         // {fast, stock} per kTurnPairEntries
static uint8_t* g_turnPlain = nullptr;       // the relocated prologue: no conversion
static bool g_turnInstalled = false;         // all of it went in: the hook may convert
static bool g_turnStranded = false;          // part of it is stuck in: kept stock

// Keep each private pair's fast slot at the stock g while the hook converts,
// and at whatever the real table holds (mode_constants.h's g^ts, or the
// shipped g^0.5) while it does not. Called whenever either can change.
static void updateTurnPairs() {
    if (!g_turnPairs || !(g_turnInstalled || g_turnStranded)) {
        return;
    }
    bool converting = *g_turnSqrtCount != 0;
    for (int i = 0; i < kTurnPairs; i++) {
        float want = converting ? g_turnPairs[2 * i + 1]
                                : *(volatile float*)(g_eng.main + kTurnPairEntries[i]);
        if (g_turnPairs[2 * i] != want) {
            g_turnPairs[2 * i] = want;
        }
    }
}

static bool installTurnRate(uint8_t*& cur, uint8_t* end, uint8_t* countByte, float* one,
                            float* zero) {
    if (!g_cfg.fixTurnRate || !g_eng.main) {
        return false;
    }
    uint8_t* main = g_eng.main;
    uint8_t* site = main + kTurnRva;
    int bad = memcmp(site, kTurnOrig, sizeof(kTurnOrig)) != 0;
    for (int i = 0; i < kTurnReads; i++) {
        bad += memcmp(main + kTurnTableReads[i].rva, kTurnTableReads[i].orig,
                      kTurnTableReads[i].len) != 0;
    }
    for (int i = 0; i < kTurnBypasses; i++) {
        bad += memcmp(main + kTurnBypass[i].rva, kTurnBypass[i].orig, 5) != 0;
    }
    if (bad) {
        logf("turn rate: %d of %d sites do not match this build, not patched", bad,
             1 + kTurnReads + kTurnBypasses);
        return false;
    }
    // the stub and its relocated prologue (~150 bytes), the pow helper (~600)
    if ((size_t)(end - cur) < 1024 + 16 + (size_t)kTurnPairs * 8) {
        logf("turn rate: code cave full, not patched");
        return false;
    }
    // the count's three pad bytes and then ts, both in the caller's header
    float* scale = (float*)(countByte + 4);
    *one = 1.0f;
    *zero = 0.0f;
    *countByte = 0;
    *scale = 1.0f;
    g_turnSqrtCount = countByte;
    g_turnScale = scale;

    uint8_t* code = cur;
    size_t n = 0;
    // rip is the address of the NEXT instruction, so anything that follows the
    // displacement counts. `cmp byte [rip+d], imm8` carries a trailing imm8 and
    // reads one byte past the intended target without this.
    auto ripDisp = [&](const void* target, int trailing = 0) {
        int32_t d = (int32_t)((const uint8_t*)target - (code + n + 4 + trailing));
        memcpy(code + n, &d, 4);
        n += 4;
    };
    // xmm3 = 1 - k
    code[n++] = 0xF3; code[n++] = 0x0F; code[n++] = 0x10; code[n++] = 0x1D;  // movss xmm3,[one]
    ripDisp(one);
    code[n++] = 0xF3; code[n++] = 0x0F; code[n++] = 0x5C; code[n++] = 0xDA;  // subss xmm3, xmm2
    // bail unless 0 < 1-k < 1
    code[n++] = 0x0F; code[n++] = 0x2F; code[n++] = 0x1D;                    // comiss xmm3,[zero]
    ripDisp(zero);
    code[n++] = 0x76;                                                        // jbe done
    size_t fix1 = n; code[n++] = 0;
    code[n++] = 0xF3; code[n++] = 0x0F; code[n++] = 0x10; code[n++] = 0x25;  // movss xmm4,[one]
    ripDisp(one);
    code[n++] = 0x0F; code[n++] = 0x2F; code[n++] = 0xE3;                    // comiss xmm4, xmm3
    code[n++] = 0x76;                                                        // jbe done
    size_t fix2 = n; code[n++] = 0;
    // one square root per halving of the tick; any other ts (VariableDt)
    // raises 1 - k to ts with the helper after the relocated prologue
    code[n++] = 0x80; code[n++] = 0x3D;                                      // cmp byte [cnt],0
    ripDisp(countByte, 1);
    code[n++] = 0x00;
    code[n++] = 0x74;                                                        // je done
    size_t fix3 = n; code[n++] = 0;
    code[n++] = 0x80; code[n++] = 0x3D;                                      // cmp byte [cnt],3
    ripDisp(countByte, 1);
    code[n++] = 0x03;
    code[n++] = 0x75;                                                        // jne roots
    size_t fix5 = n; code[n++] = 0;
    code[n++] = 0x50;                                                        // push rax
    code[n++] = 0x8B; code[n++] = 0x05;                                      // mov eax,[scale]
    ripDisp(scale);
    code[n++] = 0xE8;                                                        // call pow_helper
    size_t callAt = n; n += 4;
    code[n++] = 0x58;                                                        // pop rax
    code[n++] = 0xEB;                                                        // jmp store
    size_t fix6 = n; code[n++] = 0;
    code[fix5] = (uint8_t)(n - fix5 - 1);                                    // roots:
    code[n++] = 0xF3; code[n++] = 0x0F; code[n++] = 0x51; code[n++] = 0xDB;  // sqrtss xmm3,xmm3
    code[n++] = 0x80; code[n++] = 0x3D;                                      // cmp byte [cnt],1
    ripDisp(countByte, 1);
    code[n++] = 0x01;
    code[n++] = 0x74;                                                        // je store
    size_t fix4 = n; code[n++] = 0;
    code[n++] = 0xF3; code[n++] = 0x0F; code[n++] = 0x51; code[n++] = 0xDB;  // sqrtss xmm3,xmm3
    code[fix4] = (uint8_t)(n - fix4 - 1);                                    // store:
    code[fix6] = (uint8_t)(n - fix6 - 1);
    code[n++] = 0xF3; code[n++] = 0x0F; code[n++] = 0x10; code[n++] = 0x15;  // movss xmm2,[one]
    ripDisp(one);
    code[n++] = 0xF3; code[n++] = 0x0F; code[n++] = 0x5C; code[n++] = 0xD3;  // subss xmm2, xmm3
    code[fix1] = (uint8_t)(n - fix1 - 1);                                    // done:
    code[fix2] = (uint8_t)(n - fix2 - 1);
    code[fix3] = (uint8_t)(n - fix3 - 1);
    // the displaced prologue, then back; a call that must not be converted
    // enters here
    uint8_t* plain = code + n;
    memcpy(code + n, kTurnOrig, sizeof(kTurnOrig));
    n += sizeof(kTurnOrig);
    code[n++] = 0xE9;
    int32_t back = (int32_t)((int64_t)(main + kTurnResume) - (int64_t)(code + n + 4));
    memcpy(code + n, &back, 4);
    n += 4;
    while (n & 15) {
        code[n++] = 0xCC;
    }
    // pow_helper: xmm3.low = xmm3.low ** float_bits(eax), every other register
    // and lane kept (flags aside). The wrapper moves the value into xmm0 for
    // the world animations' helper (gen_world_anims.py emit_pow_helper, the
    // same bytes and constants), which keeps rcx, rdx and xmm1..xmm3 itself.
    {
        int32_t d = (int32_t)((int64_t)(code + n) - (int64_t)(code + callAt + 4));
        memcpy(code + callAt, &d, 4);
    }
    auto put = [&](std::initializer_list<uint8_t> b) {
        for (uint8_t x : b) code[n++] = x;
    };
    put({0x50});                                // push rax
    put({0x48, 0x83, 0xEC, 0x10});              // sub rsp, 0x10
    put({0xF3, 0x0F, 0x7F, 0x04, 0x24});        // movdqu [rsp], xmm0
    put({0xF3, 0x0F, 0x10, 0xC3});              // movss xmm0, xmm3
    put({0xE8, 0x0F, 0x00, 0x00, 0x00});        // call core (past the 15 bytes below)
    put({0xF3, 0x0F, 0x10, 0xD8});              // movss xmm3, xmm0
    put({0xF3, 0x0F, 0x6F, 0x04, 0x24});        // movdqu xmm0, [rsp]
    put({0x48, 0x83, 0xC4, 0x10});              // add rsp, 0x10
    put({0x58, 0xC3});                          // pop rax; ret
    // core: xmm0.low = xmm0.low ** float_bits(eax); clobbers rax and flags
    enum { C_UP24, C_DOWN24, C_C7, C_C5, C_C3, C_C1, C_LN2, C_EXP6, C_EXP5, C_EXP4, C_EXP3,
           C_EXP2, C_MIN_Y, C_MAX_Y, C_MIN_NORMAL_Y, C_SUBNORMAL_SHIFT, C_COUNT };
    struct { size_t at; int c; } refs[32];
    int nrefs = 0;
    auto cref = [&](std::initializer_list<uint8_t> op, int c) {
        put(op);
        refs[nrefs++] = {n, c};
        n += 4;
    };
    auto rip32 = [&](std::initializer_list<uint8_t> op, const void* target) {
        put(op);
        ripDisp(target);
    };
    auto jcc32 = [&](uint8_t cc) {
        put({0x0F, (uint8_t)(0x80 | cc)});
        size_t at = n;
        n += 4;
        return at;
    };
    auto land32 = [&](size_t at) {
        int32_t d = (int32_t)(n - (at + 4));
        memcpy(code + at, &d, 4);
    };
    auto imm32 = [&](uint32_t v) {
        memcpy(code + n, &v, 4);
        n += 4;
    };
    const uint32_t kSplit = 0x3F3504F3;  // sqrt(0.5)
    rip32({0x0F, 0x2F, 0x05}, zero);            // comiss xmm0, [0.0]
    size_t unchanged0 = jcc32(6);               // jbe (also unordered)
    put({0x3D}); imm32(0x3F800000);             // cmp eax, float_bits(1.0)
    size_t unchanged1 = jcc32(4);               // je
    put({0x3D}); imm32(0x3F000000);             // cmp eax, float_bits(0.5)
    size_t quarter = jcc32(5);                  // jne
    put({0xF3, 0x0F, 0x51, 0xC0, 0xC3});        // sqrtss xmm0, xmm0; ret
    land32(quarter);
    put({0x3D}); imm32(0x3E800000);             // cmp eax, float_bits(0.25)
    size_t general = jcc32(5);                  // jne
    put({0xF3, 0x0F, 0x51, 0xC0, 0xF3, 0x0F, 0x51, 0xC0});
    land32(unchanged0);
    land32(unchanged1);
    put({0xC3});
    land32(general);
    put({0x51, 0x52, 0x48, 0x83, 0xEC, 0x30});  // push rcx; push rdx; sub rsp, 0x30
    put({0xF3, 0x0F, 0x7F, 0x0C, 0x24});        // movdqu [rsp], xmm1
    put({0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x10});  // movdqu [rsp+0x10], xmm2
    put({0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x20});  // movdqu [rsp+0x20], xmm3
    put({0x66, 0x0F, 0x6E, 0xD8});              // movd xmm3, eax (s)
    put({0x66, 0x0F, 0x7E, 0xC1});              // movd ecx, xmm0 (u)
    put({0x81, 0xF9}); imm32(0x7F800000);       // cmp ecx, +Inf bits
    size_t infinity = jcc32(3);                 // jae restore
    put({0x31, 0xD2});                          // xor edx, edx
    put({0x81, 0xF9}); imm32(0x00800000);       // cmp ecx, min normal bits
    size_t normal = jcc32(3);                   // jae
    put({0x0F, 0x28, 0xC8});                    // movaps xmm1, xmm0
    cref({0xF3, 0x0F, 0x59, 0x0D}, C_UP24);     // mulss xmm1, [2^24]
    put({0x66, 0x0F, 0x7E, 0xC9});              // movd ecx, xmm1
    put({0xBA}); imm32((uint32_t)-24);          // mov edx, -24
    land32(normal);
    put({0x81, 0xE9}); imm32(kSplit);           // sub ecx, split
    put({0x89, 0xC8, 0xC1, 0xF9, 0x17, 0x01, 0xCA});  // mov eax, ecx; sar ecx, 23; add edx, ecx
    put({0x25, 0xFF, 0xFF, 0x7F, 0x00, 0x05}); imm32(kSplit);  // and eax, 7FFFFF; add eax, split
    put({0x66, 0x0F, 0x6E, 0xC8, 0x0F, 0x28, 0xD1});  // movd xmm1, eax; movaps xmm2, xmm1
    rip32({0xF3, 0x0F, 0x5C, 0x0D}, one);       // subss xmm1, [1.0]
    rip32({0xF3, 0x0F, 0x58, 0x15}, one);       // addss xmm2, [1.0]
    put({0xF3, 0x0F, 0x5E, 0xCA, 0x0F, 0x28, 0xD1});  // divss xmm1, xmm2; movaps xmm2, xmm1
    put({0xF3, 0x0F, 0x59, 0xD2});              // mulss xmm2, xmm2 (t^2)
    put({0x66, 0x0F, 0x7E, 0xD9});              // movd ecx, xmm3 (save s)
    cref({0xF3, 0x0F, 0x10, 0x1D}, C_C7);       // movss xmm3, [c7]
    for (int c : {C_C5, C_C3, C_C1}) {
        put({0xF3, 0x0F, 0x59, 0xDA});          // mulss xmm3, xmm2
        cref({0xF3, 0x0F, 0x58, 0x1D}, c);      // addss xmm3, [c]
    }
    put({0xF3, 0x0F, 0x59, 0xD9});              // mulss xmm3, xmm1 (log2(m))
    put({0xF3, 0x0F, 0x5A, 0xDB, 0xF2, 0x0F, 0x2A, 0xCA});  // cvtss2sd xmm3,xmm3; cvtsi2sd xmm1,edx
    put({0xF2, 0x0F, 0x58, 0xD9, 0x66, 0x0F, 0x6E, 0xD1});  // addsd xmm3,xmm1; movd xmm2,ecx
    put({0xF3, 0x0F, 0x5A, 0xD2, 0xF2, 0x0F, 0x59, 0xDA});  // cvtss2sd xmm2,xmm2; mulsd xmm3,xmm2
    cref({0xF2, 0x0F, 0x5F, 0x1D}, C_MIN_Y);    // maxsd xmm3, [-150.0]
    cref({0xF2, 0x0F, 0x5D, 0x1D}, C_MAX_Y);    // minsd xmm3, [127.0]
    put({0x31, 0xD2});                          // xor edx, edx
    cref({0x66, 0x0F, 0x2F, 0x1D}, C_MIN_NORMAL_Y);  // comisd xmm3, [-126.0]
    size_t normalResult = jcc32(3);             // jae
    cref({0xF2, 0x0F, 0x58, 0x1D}, C_SUBNORMAL_SHIFT);  // addsd xmm3, [24.0]
    put({0xFF, 0xC2});                          // inc edx
    land32(normalResult);
    put({0xF2, 0x0F, 0x2D, 0xCB, 0xF2, 0x0F, 0x2A, 0xD1});  // cvtsd2si ecx,xmm3; cvtsi2sd xmm2,ecx
    put({0xF2, 0x0F, 0x5C, 0xDA, 0xF2, 0x0F, 0x5A, 0xD3});  // subsd xmm3,xmm2; cvtsd2ss xmm2,xmm3
    cref({0xF3, 0x0F, 0x59, 0x15}, C_LN2);      // mulss xmm2, [ln2] (z)
    cref({0xF3, 0x0F, 0x10, 0x0D}, C_EXP6);     // movss xmm1, [1/720]
    for (int c : {C_EXP5, C_EXP4, C_EXP3, C_EXP2}) {
        put({0xF3, 0x0F, 0x59, 0xCA});          // mulss xmm1, xmm2
        cref({0xF3, 0x0F, 0x58, 0x0D}, c);      // addss xmm1, [c]
    }
    for (int i = 0; i < 2; i++) {
        put({0xF3, 0x0F, 0x59, 0xCA});          // mulss xmm1, xmm2
        rip32({0xF3, 0x0F, 0x58, 0x0D}, one);   // addss xmm1, [1.0]
    }
    put({0x83, 0xC1, 0x7F, 0xC1, 0xE1, 0x17, 0x66, 0x0F, 0x6E, 0xD9});  // 2^int in xmm3
    put({0xF3, 0x0F, 0x59, 0xCB, 0x85, 0xD2});  // mulss xmm1, xmm3; test edx, edx
    size_t merge = jcc32(4);                    // jz
    cref({0xF3, 0x0F, 0x59, 0x0D}, C_DOWN24);   // mulss xmm1, [2^-24]
    land32(merge);
    put({0xF3, 0x0F, 0x10, 0xC1});              // movss xmm0, xmm1 (low lane)
    land32(infinity);
    put({0xF3, 0x0F, 0x6F, 0x0C, 0x24});        // movdqu xmm1, [rsp]
    put({0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x10});  // movdqu xmm2, [rsp+0x10]
    put({0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x20});  // movdqu xmm3, [rsp+0x20]
    put({0x48, 0x83, 0xC4, 0x30, 0x5A, 0x59, 0xC3});  // add rsp, 0x30; pop rdx; pop rcx; ret
    {
        const double ln2 = 0.69314718055994530942;
        const double floats[] = {16777216.0, 1.0 / 16777216.0, 2.0 / (7 * ln2), 2.0 / (5 * ln2),
                                 2.0 / (3 * ln2), 2.0 / ln2, ln2, 1.0 / 720, 1.0 / 120,
                                 1.0 / 24, 1.0 / 6, 0.5};
        const double doubles[] = {-150.0, 127.0, -126.0, 24.0};
        size_t at[C_COUNT];
        for (int c = 0; c < C_MIN_Y; c++) {
            float f = (float)floats[c];
            at[c] = n;
            memcpy(code + n, &f, 4);
            n += 4;
        }
        for (int c = C_MIN_Y; c < C_COUNT; c++) {
            at[c] = n;
            memcpy(code + n, &doubles[c - C_MIN_Y], 8);
            n += 8;
        }
        for (int i = 0; i < nrefs; i++) {
            int32_t d = (int32_t)(at[refs[i].c] - (refs[i].at + 4));
            memcpy(code + refs[i].at, &d, 4);
        }
    }
    while (n & 15) {
        code[n++] = 0xCC;
    }
    FlushInstructionCache(GetCurrentProcess(), code, n);
    // the private pairs, after the stub: {real fast value, stock g} for now,
    // so every retargeted read is exactly the original until updateTurnPairs
    float* pairs = (float*)(code + n);
    for (int i = 0; i < kTurnPairs; i++) {
        pairs[2 * i] = *(const float*)(main + kTurnPairEntries[i]);
        pairs[2 * i + 1] = *(const float*)(main + kTurnPairEntries[i] + 4);
    }

    // every write worked out before anything is written
    int64_t rel = (int64_t)code - (int64_t)(site + 5);
    bool reach = rel == (int32_t)rel;
    uint8_t patch[sizeof(kTurnOrig)];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    int32_t rel32 = (int32_t)rel;
    memcpy(patch + 1, &rel32, 4);
    int32_t readDisp[sizeof(kTurnTableReads) / sizeof(kTurnTableReads[0])];
    for (int i = 0; i < kTurnReads; i++) {
        const TurnTableRead& r = kTurnTableReads[i];
        uint8_t* pair = (uint8_t*)&pairs[2 * r.pair];
        // `[imageBase + idx*4 + d]` names the pair by its offset from the image
        // base; a rip-relative `lea` by its offset from the next instruction
        int64_t d = r.ripRel ? (int64_t)pair - (int64_t)(main + r.rva + r.len)
                             : (int64_t)pair - (int64_t)main;
        reach = reach && d == (int32_t)d;
        readDisp[i] = (int32_t)d;
    }
    int32_t bypassRel[sizeof(kTurnBypass) / sizeof(kTurnBypass[0])];
    for (int i = 0; i < kTurnBypasses; i++) {
        int64_t d = (int64_t)plain - (int64_t)(main + kTurnBypass[i].rva + 5);
        reach = reach && d == (int32_t)d;
        bypassRel[i] = (int32_t)d;
    }
    if (!reach) {
        logf("turn rate: cave out of range, not patched");
        return false;
    }
    // with the game's other threads stopped, so no instruction is ever fetched
    // with half of its displacement written; all of them or none
    GroupWrite writes[1 + sizeof(kTurnTableReads) / sizeof(kTurnTableReads[0]) +
                      sizeof(kTurnBypass) / sizeof(kTurnBypass[0])];
    int nw = 0;
    writes[nw++] = {site, patch, kTurnOrig, sizeof(kTurnOrig)};
    for (int i = 0; i < kTurnReads; i++) {
        const TurnTableRead& r = kTurnTableReads[i];
        writes[nw++] = {main + r.rva + r.dispOff, &readDisp[i], r.orig + r.dispOff, 4};
    }
    for (int i = 0; i < kTurnBypasses; i++) {
        writes[nw++] = {main + kTurnBypass[i].rva + 1, &bypassRel[i], kTurnBypass[i].orig + 1, 4};
    }
    int kept = 0;
    for (int attempt = 1; attempt <= 8; attempt++) {
        SuspendFailure failure{};
        bool safe = suspendOthers(&failure);
        for (int t = 0; safe && t < g_susCount; t++) {
            DWORD64 rip = g_susRip[t];
            if (rip > (DWORD64)site && rip < (DWORD64)(site + sizeof(kTurnOrig))) {
                safe = false;
            }
            for (int i = 0; safe && i < kTurnBypasses; i++) {
                DWORD64 at = (DWORD64)(main + kTurnBypass[i].rva);
                if (rip > at && rip < at + 5) {
                    safe = false;
                }
            }
        }
        if (!safe) {
            resumeOthers();
            if (attempt < 8) {
                Sleep(1);
                continue;
            }
            logf("turn rate: %s (tid %lu, error %lu), not patched",
                 failure.stage ? failure.stage : "busy call", failure.tid, failure.error);
            return false;
        }
        if (memcmp(site, kTurnOrig, sizeof(kTurnOrig)) != 0) {
            resumeOthers();
            logf("turn rate: main+%X changed before write, not patched", kTurnRva);
            return false;
        }
        kept = writeGroup(writes, nw);
        resumeOthers();
        break;
    }
    if (kept == 0) {
        logf("turn rate: a write failed; every write made was put back, not patched");
        return false;
    }
    // from here some instruction points into the stub or the pairs: they are
    // the cave's for good, whatever the later installers want
    cur = (uint8_t*)(pairs + 2 * kTurnPairs);
    cur += (16 - ((uintptr_t)cur & 15)) & 15;
    g_turnPairs = pairs;
    g_turnPlain = plain;
    if (kept < nw) {
        g_turnStranded = true;
        updateTurnPairs();
        logf("turn rate: a write failed and one could not be put back; the first %d of %d"
             " writes stay, with the stub kept and never converting, so the game reads as"
             " stock", kept, nw);
        return false;
    }
    g_turnInstalled = true;
    logf("turn rate: angular approach at main+%X scaled; %d table reads recovered at their"
         " stock coefficient (%d pairs), %d calls past the conversion",
         kTurnRva, kTurnReads, kTurnPairs, kTurnBypasses);
    return true;
}

static void updateTurnRate(bool on, float ts) {
    if (!g_turnSqrtCount || !(g_turnInstalled || g_turnStranded)) {
        return;
    }
    if (g_cfg.variableDt) {
        // any ts: the roots where they are exact, the helper between them.
        // The scale goes in before the count that makes the stub read it.
        uint8_t count = 0;
        float scale = 1.0f;
        if (on && g_turnInstalled && ts < 0.999999f && ts > 0.0f) {
            scale = ts;
            count = ts == 0.5f ? 1 : ts == 0.25f ? 2 : 3;
        }
        if (g_turnScale && *(volatile float*)g_turnScale != scale) {
            *(volatile float*)g_turnScale = scale;
        }
        if (*g_turnSqrtCount != count) {
            *(volatile uint8_t*)g_turnSqrtCount = count;
        }
        updateTurnPairs();
        return;
    }
    uint8_t want = 0;
    if (on && g_turnInstalled) {
        if (ts < 0.3f) {
            want = 2;  // 120 fps: (1-k)^(1/4)
        } else if (ts < 0.7f) {
            want = 1;  // 60 fps:  (1-k)^(1/2)
        }
    }
    if (*g_turnSqrtCount != want) {
        *g_turnSqrtCount = want;
    }
    updateTurnPairs();
}

// Offline self-test, driven by tools/verify_turn_callers.py without the game:
// maps main.dll (DONT_RESOLVE_DLL_REFERENCES: nothing of the game runs), runs
// the real installs of the mode constants and the turn rate into a cave of
// its own, and writes the cave (cave.bin), the patched bytes (sites.bin) and,
// for each fps mode with the movement fixes on and muted, what the watcher's
// updates leave in the count, the private pairs and the real table
// (states.csv). The script emulates the installed code against those.
extern "C" __declspec(dllexport) int OkamiTurnRateSelfTest(const char* mainPath,
                                                           const char* outDir) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) {
        fprintf(rep, "FAIL load %s (%lu)\n", mainPath, GetLastError());
        fclose(rep);
        return 1;
    }
    g_eng.main = (uint8_t*)m;
    g_cfg.fixTurnRate = true;
    g_cfg.fixModeConstants = true;
    installModeConstants();
    const size_t caveSize = 8192;
    uint8_t* cave = allocNear(g_eng.main, caveSize);
    if (!cave || !g_modeTablesOk) {
        fprintf(rep, "FAIL %s\n", cave ? "mode constants did not verify" : "no cave");
        fclose(rep);
        return 1;
    }
    float* one = (float*)(cave + 64);
    float* zero = (float*)(cave + 68);
    uint8_t* count = cave + 72;
    uint8_t* cur = cave + 80;
    uint8_t* stub = cur;
    if (!installTurnRate(cur, cave + caveSize, count, one, zero)) {
        fprintf(rep, "FAIL install (see okami_hackfix.log)\n");
        fclose(rep);
        return 1;
    }
    fprintf(rep, "main %p\ncave %p\nstub %p\nplain %p\npairs %p\ncount %p\none %p\nzero %p\n"
            "scale %p\n",
            (void*)m, (void*)cave, (void*)stub, (void*)g_turnPlain, (void*)g_turnPairs,
            (void*)count, (void*)one, (void*)zero, (void*)g_turnScale);
    snprintf(path, sizeof(path), "%s\\cave.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(cave, 1, caveSize, f);
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s\\sites.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(g_eng.main + kTurnRva, 1, sizeof(kTurnOrig), f);
        for (int i = 0; i < kTurnReads; i++) {
            fwrite(g_eng.main + kTurnTableReads[i].rva, 1, kTurnTableReads[i].len, f);
        }
        for (int i = 0; i < kTurnBypasses; i++) {
            fwrite(g_eng.main + kTurnBypass[i].rva, 1, 5, f);
        }
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s\\states.csv", outDir);
    FILE* f = fopen(path, "w");
    if (!f) {
        fclose(rep);
        return 2;
    }
    fprintf(f, "state,fps,muted,count,scale");
    for (int i = 0; i < kTurnPairs; i++) {
        fprintf(f, ",fast%d,stock%d,table%d", i, i, i);
    }
    fprintf(f, "\n");
    // the watcher's order: updateSpeedFix (which calls updateTurnRate) first,
    // then updateModeConstants
    // then VariableDt: the frame clock's s30 = 30/fps, any rate
    static const struct { const char* name; int fps, muted, variable; } kStates[] = {
        {"30", 30, 0, 0},         {"60", 60, 0, 0},         {"120", 120, 0, 0},
        {"120muted", 120, 1, 0},  {"60muted", 60, 1, 0},    {"120again", 120, 0, 0},
        {"30again", 30, 0, 0},    {"144", 144, 0, 1},       {"165", 165, 0, 1},
        {"240", 240, 0, 1},       {"144muted", 144, 1, 1},  {"60v", 60, 0, 1},
        {"120v", 120, 0, 1},      {"165again", 165, 0, 1},  {"30v", 30, 0, 1},
    };
    for (const auto& s : kStates) {
        g_cfg.variableDt = s.variable != 0;
        g_frameClock.s30 = 30.0f / (float)s.fps;
        g_frameClock.s60 = 60.0f / (float)s.fps;
        g_fps60 = s.fps != 30;
        g_fpsImmsFast = !s.variable && s.fps == 120;
        g_speedFixMuted = s.muted;
        updateTurnRate(g_fps60 && !g_speedFixMuted, patchTimeScale());
        updateModeConstants();
        uint32_t sc;
        memcpy(&sc, g_turnScale, 4);
        fprintf(f, "%s,%d,%d,%u,%08X", s.name, s.fps, s.muted, (unsigned)*count, sc);
        for (int i = 0; i < kTurnPairs; i++) {
            uint32_t a, b, t;
            memcpy(&a, &g_turnPairs[2 * i], 4);
            memcpy(&b, &g_turnPairs[2 * i + 1], 4);
            memcpy(&t, g_eng.main + kTurnPairEntries[i], 4);
            fprintf(f, ",%08X,%08X,%08X", a, b, t);
        }
        fprintf(f, "\n");
    }
    g_cfg.variableDt = false;
    g_frameClock = FrameTimeClock{};
    fclose(f);
    fprintf(rep, "PASS\n");
    fclose(rep);
    return 0;
}

// Offline self-test of the grouped installs' failure path, driven by
// tools/verify_install_failure.py without the game: maps main.dll (nothing of
// it runs) and makes the turn rate's and the frame clocks' installs fail at
// each of their writes in turn, through writeProtected's fault injection, and
// then at a few with the undo failing as well. Per case it writes what the
// install returned, the writes it made, where it left the cave's free space
// and the bytes it left at every site (turn.csv, turn_sites.bin, clocks.csv,
// clocks_sites.bin). A stranded turn install is then followed by what follows
// it in the game: the installers after it fill every byte they were given, and
// the watcher runs at 120 fps; the cave is written after that
// (turn_cave_<k>.bin). A stranded frame-clock install runs its hook through
// every fps mode and context (clocks_ticks.csv). The script checks all of it.
// Offline, for tools/verify_stick_drift.py: map main.dll without running it,
// run the real installs of the mode constants and the stick drift, and write
// the cave, the three patched sites, and the gain and the decay table's fast
// entry the watcher leaves at 30, 60 and 120 fps, muted and switched off.
extern "C" __declspec(dllexport) int OkamiStickDriftSelfTest(const char* mainPath,
                                                            const char* outDir) {
    const FixedRateScope fixedRate;
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) {
        fprintf(rep, "FAIL load %s (%lu)\n", mainPath, GetLastError());
        fclose(rep);
        return 1;
    }
    g_eng.main = (uint8_t*)m;
    g_cfg.fixModeConstants = true;
    g_cfg.fixStickDrift = true;
    installModeConstants();
    const size_t caveSize = 4096;
    uint8_t* cave = allocNear(g_eng.main, caveSize);
    if (!cave || !g_modeTablesOk) {
        fprintf(rep, "FAIL %s\n", cave ? "mode constants did not verify" : "no cave");
        fclose(rep);
        return 1;
    }
    g_driftScale = (float*)cave;
    *g_driftScale = 1.0f;
    uint8_t* cur = cave + 64;
    installStickDrift(cur, cave + caveSize, g_driftScale);
    const int drifts = (int)(sizeof(kStickDriftSites) / sizeof(kStickDriftSites[0]));
    if (g_stickDriftDone != drifts) {
        fprintf(rep, "FAIL install %d of %d\n", g_stickDriftDone, drifts);
        fclose(rep);
        return 1;
    }
    fprintf(rep, "main %p\ncave %p\nk %.9g\n", (void*)m, (void*)cave, (double)g_stickDriftK);
    snprintf(path, sizeof(path), "%s\\cave.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(cave, 1, caveSize, f);
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s\\sites.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        for (const auto& site : kStickDriftSites) {
            fwrite(g_eng.main + site[0], 1, 8, f);
        }
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s\\states.csv", outDir);
    FILE* f = fopen(path, "w");
    if (!f) {
        fclose(rep);
        return 2;
    }
    fprintf(f, "state,fps,muted,enabled,ts,gain,fast\n");
    static const struct { const char* name; int fps, muted, enabled; } kStates[] = {
        {"30", 30, 0, 1},        {"60", 60, 0, 1},       {"120", 120, 0, 1},
        {"120muted", 120, 1, 1}, {"120off", 120, 0, 0},  {"60again", 60, 0, 1},
        {"30again", 30, 0, 1},
    };
    for (const auto& st : kStates) {
        g_fps60 = st.fps != 30;
        g_fpsImmsFast = st.fps == 120;
        g_speedFixMuted = st.muted;
        g_cfg.fixStickDrift = st.enabled != 0;
        // the watcher's two updates, as updateSpeedFix and the loop run them
        bool on = g_fps60 && !g_speedFixMuted;
        updateStickDrift(on && g_cfg.fixStickDrift, patchTimeScale());
        updateModeConstants();
        fprintf(f, "%s,%d,%d,%d,%.9g,%.9g,%.9g\n", st.name, st.fps, st.muted, st.enabled,
                (double)(g_fps60 ? patchTimeScale() : 1.0f), (double)*g_driftScale,
                (double)*(const float*)(g_eng.main + kStickDriftKRva - 4));
    }
    fclose(f);
    fprintf(rep, "PASS\n");
    fclose(rep);
    return 0;
}

// Offline, for tools/verify_draw_distance.py: map main.dll without running it,
// run the real install with DrawDistance = factor (0 = auto, DrawDistanceMax
// 32767), and write the cave and the sites' bytes (8 each, what the site
// holds after the install).
extern "C" __declspec(dllexport) int OkamiDrawDistanceSelfTest(const char* mainPath,
                                                              const char* outDir, int factor) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) {
        fprintf(rep, "FAIL load %s (%lu)\n", mainPath, GetLastError());
        fclose(rep);
        return 1;
    }
    g_eng.main = (uint8_t*)m;
    const size_t caveSize = 4096;
    uint8_t* cave = allocNear(g_eng.main, caveSize);
    if (!cave) {
        fprintf(rep, "FAIL no cave\n");
        fclose(rep);
        return 1;
    }
    installDrawDistanceSites(cave, caveSize, factor, 32767);
    const int sites = (int)(sizeof(kDrawDistanceSites) / sizeof(kDrawDistanceSites[0]));
    fprintf(rep, "main %p\ncave %p\nfactor %d\ndone %d\n", (void*)m, (void*)cave, factor,
            g_drawDistanceDone);
    snprintf(path, sizeof(path), "%s\\cave.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(cave, 1, caveSize, f);
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s\\sites.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        for (const auto& site : kDrawDistanceSites) {
            fwrite(g_eng.main + site[0], 1, 8, f);
        }
        fclose(f);
    }
    if (g_drawDistanceDone == sites) {
        fprintf(rep, "PASS\n");
    } else {
        fprintf(rep, "FAIL install %d of %d\n", g_drawDistanceDone, sites);
    }
    fclose(rep);
    return g_drawDistanceDone == sites ? 0 : 1;
}

extern "C" __declspec(dllexport) int OkamiInstallFailSelfTest(const char* mainPath,
                                                              const char* outDir) {
    const FixedRateScope fixedRate;
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    uint8_t* tick = m ? (uint8_t*)GetProcAddress(m, "?flower_tick@@YA_NXZ") : nullptr;
    g_eng.main = (uint8_t*)m;
    g_cfg.fixTurnRate = true;
    g_cfg.fixModeConstants = true;
    g_cfg.fixFrameClocks = true;
    g_cfg.fixFrameGates = true;
    if (!tick || !resolveFrameConfig(tick)) {
        fprintf(rep, "FAIL load or resolve\n");
        fclose(rep);
        return 1;
    }
    uint8_t* main = g_eng.main;
    installModeConstants();
    const size_t caveSize = 8192;
    uint8_t* cave = allocNear(main, caveSize);
    uint32_t* slots = frameClockSlots();
    if (!cave || !slots || !g_modeTablesOk) {
        fprintf(rep, "FAIL %s\n", !g_modeTablesOk ? "mode constants did not verify" : "no cave");
        fclose(rep);
        return 1;
    }
    uint8_t* end = cave + caveSize;
    float* one = (float*)(cave + 64);
    float* zero = (float*)(cave + 68);
    uint8_t* count = cave + 72;
    uint8_t* start = cave + 80;
    static uint8_t shadow = 2;
    g_shadowMode = &shadow;
    volatile uint8_t* real = g_eng.modeByte;
    volatile uint32_t* counter = g_eng.frameCounter;
    fprintf(rep, "main %p\ncave %p\ncount %p\none %p\nzero %p\nslots %p\nfcstub %p\ngstubs %p\n",
            (void*)m, (void*)cave, (void*)count, (void*)one, (void*)zero, (void*)slots,
            (void*)(g_fcPage + kFcStubOff), (void*)(g_fcPage + kFcGateStubOff));

    auto failAt = [](int k, bool rest) {
        g_writeCount = 0;
        g_writeFailAt = k;
        g_writeFailRest = rest;
    };
    auto noFail = []() {
        g_writeFailAt = -1;
        g_writeFailRest = false;
    };
    auto turnSites = [&](FILE* f) {
        fwrite(main + kTurnRva, 1, sizeof(kTurnOrig), f);
        for (int i = 0; i < kTurnReads; i++) {
            fwrite(main + kTurnTableReads[i].rva, 1, kTurnTableReads[i].len, f);
        }
        for (int i = 0; i < kTurnBypasses; i++) {
            fwrite(main + kTurnBypass[i].rva, 1, 5, f);
        }
    };
    auto clockSites = [&](FILE* f) {
        fwrite(main + kFrameClockTickRva, 1, sizeof(kFrameClockTickOrig), f);
        for (int i = 0; i < kFcReads; i++) {
            fwrite(main + kFrameClockReads[i].rva, 1, kFrameClockReads[i].len, f);
        }
        for (int i = 0; i < kFcGates; i++) {
            fwrite(main + kFrameClockGates[i].rva, 1, kFrameClockGates[i].len, f);
        }
        for (int i = 0; i < kFrameGateCount; i++) {
            fwrite(main + kFrameGates[i].rva, 1, sizeof(kFrameGates[i].orig), f);
        }
    };
    // between cases, as a test harness: the original bytes back and the state
    // from before any install. The script has already seen what the failed
    // install itself left.
    auto resetTurn = [&]() {
        writeProtected(main + kTurnRva, kTurnOrig, sizeof(kTurnOrig));
        for (int i = 0; i < kTurnReads; i++) {
            writeProtected(main + kTurnTableReads[i].rva, kTurnTableReads[i].orig,
                           kTurnTableReads[i].len);
        }
        for (int i = 0; i < kTurnBypasses; i++) {
            writeProtected(main + kTurnBypass[i].rva, kTurnBypass[i].orig, 5);
        }
        g_turnSqrtCount = nullptr;
        g_turnScale = nullptr;
        g_turnPairs = nullptr;
        g_turnPlain = nullptr;
        g_turnInstalled = false;
        g_turnStranded = false;
        g_fps60 = 0;
        g_fpsImmsFast = 0;
        updateModeConstants();  // the shipped table
        memset(start, 0, (size_t)(end - start));
    };
    auto resetClocks = [&]() {
        writeProtected(main + kFrameClockTickRva, kFrameClockTickOrig,
                       sizeof(kFrameClockTickOrig));
        for (int i = 0; i < kFcReads; i++) {
            writeProtected(main + kFrameClockReads[i].rva, kFrameClockReads[i].orig,
                           kFrameClockReads[i].len);
        }
        for (int i = 0; i < kFcGates; i++) {
            writeProtected(main + kFrameClockGates[i].rva, kFrameClockGates[i].orig,
                           kFrameClockGates[i].len);
        }
        for (int i = 0; i < kFrameGateCount; i++) {
            writeProtected(main + kFrameGates[i].rva, kFrameGates[i].orig,
                           sizeof(kFrameGates[i].orig));
        }
        g_fcHooked = false;
        g_frameGateOk = 0;
        g_fcStranded = false;
        g_fcGatesOk = false;
        g_fcReadsPatched = 0;
        g_fcs = FrameClockState{};
    };

    // the turn rate: each write rejected with the undo working, then the undo
    // failing too after the entry hook alone, half the table reads, and all
    // but the last bypass
    const int turnWrites = 1 + kTurnReads + kTurnBypasses;
    const int turnStrand[] = {1, 1 + kTurnReads / 2, turnWrites - 1};
    snprintf(path, sizeof(path), "%s\\turn.csv", outDir);
    FILE* tc = fopen(path, "w");
    snprintf(path, sizeof(path), "%s\\turn_sites.bin", outDir);
    FILE* ts = fopen(path, "wb");
    if (!tc || !ts) {
        fclose(rep);
        return 2;
    }
    fprintf(tc, "case,k,ok,writes,cur,installed,stranded,count,plain,pairs");
    for (int i = 0; i < kTurnPairs; i++) {
        fprintf(tc, ",table%d,stock%d", i, i);
    }
    fprintf(tc, "\n");
    for (int pass = 0; pass < turnWrites + 3; pass++) {
        bool strand = pass >= turnWrites;
        int k = strand ? turnStrand[pass - turnWrites] : pass;
        uint8_t* cur = start;
        failAt(k, strand);
        bool ok = installTurnRate(cur, end, count, one, zero);
        int writes = g_writeCount;
        noFail();
        turnSites(ts);
        bool installed = g_turnInstalled, stranded = g_turnStranded;
        if (strand) {
            // the installers after it, writing every byte they were given
            memset(cur, 0xCC, (size_t)(end - cur));
            // and the watcher at 120 fps with the fixes on
            g_fps60 = 1;
            g_fpsImmsFast = 1;
            g_speedFixMuted = 0;
            updateTurnRate(true, patchTimeScale());
            updateModeConstants();
            snprintf(path, sizeof(path), "%s\\turn_cave_%d.bin", outDir, k);
            if (FILE* f = fopen(path, "wb")) {
                fwrite(cave, 1, caveSize, f);
                fclose(f);
            }
        }
        fprintf(tc, "%s,%d,%d,%d,%d,%d,%d,%u,%d,%d", strand ? "stranded" : "rollback", k,
                (int)ok, writes, (int)(cur - cave), (int)installed, (int)stranded,
                (unsigned)*count, g_turnPlain ? (int)(g_turnPlain - cave) : -1,
                g_turnPairs ? (int)((uint8_t*)g_turnPairs - cave) : -1);
        for (int i = 0; i < kTurnPairs; i++) {
            uint32_t t, s;
            memcpy(&t, main + kTurnPairEntries[i], 4);
            memcpy(&s, main + kTurnPairEntries[i] + 4, 4);
            fprintf(tc, ",%08X,%08X", t, s);
        }
        fprintf(tc, "\n");
        resetTurn();
    }
    fclose(tc);
    fclose(ts);

    // the frame clocks: the same, stranding after the hook alone, half the
    // writes, and all but the last (the hook, the reads, the gates, the frame
    // gates)
    const int clockWrites = 1 + kFcReads + kFcGates + kFrameGateCount;
    const int clockStrand[] = {1, 1 + (clockWrites - 1) / 2, clockWrites - 1};
    snprintf(path, sizeof(path), "%s\\clocks.csv", outDir);
    FILE* cc = fopen(path, "w");
    snprintf(path, sizeof(path), "%s\\clocks_sites.bin", outDir);
    FILE* cs = fopen(path, "wb");
    snprintf(path, sizeof(path), "%s\\clocks_ticks.csv", outDir);
    FILE* ct = fopen(path, "w");
    if (!cc || !cs || !ct) {
        fclose(rep);
        return 2;
    }
    fprintf(cc, "case,k,hooked,stranded,writes,reads,gates,fgates\n");
    fprintf(ct, "k,tick,vdt,fps,mode,muted,counter");
    for (int i = 0; i <= (int)kFcSkip30Slot; i++) {
        fprintf(ct, ",slot%d", i);
    }
    fprintf(ct, "\n");
    *counter = 5000;
    auto recordClocks = [&](const char* name, int k) {
        noFail();
        clockSites(cs);
        fprintf(cc, "%s,%d,%d,%d,%d,%d,%d,%d\n", name, k, (int)g_fcHooked,
                (int)g_fcStranded, g_writeCount, g_fcReadsPatched, (int)g_fcGatesOk,
                g_frameGateOk);
    };
    // Keep the real suspend/resume pairs. The verifier supplies a waiting
    // thread. Change only the recorded stopping points, never a live context.
    auto pauseCase = [&](const char* name, void (*inject)(int, SuspendFailure*)) {
        failAt(clockWrites + 1, false);  // count writes without failing any
        installFrameClocks(inject);
        recordClocks(name, 0);
        resetClocks();
    };
    pauseCase("recover", [](int attempt, SuspendFailure* failure) {
        if (attempt == 1) {
            *failure = {"OpenThread", 42, ERROR_INVALID_PARAMETER};
        } else if (g_susCount) {
            auto& rip = g_susRip[g_susCount - 1];
            if (attempt == 2) {
                rip = (DWORD64)(g_eng.main + kFrameClockTickRva + 1);
                return;
            }
            int at = 3;
            for (const auto& g : kFrameClockGates) {
                if (g.kind != kFcGateTest && at++ == attempt) {
                    rip = (DWORD64)(g_eng.main + g.rva + 6);  // the test after the read
                    return;
                }
            }
        }
    });
    pauseCase("context", [](int, SuspendFailure* failure) {
        *failure = {"GetThreadContext", 43, ERROR_ACCESS_DENIED};
    });
    pauseCase("busy", [](int, SuspendFailure*) {
        if (g_susCount) g_susRip[0] = (DWORD64)(g_eng.main + kFrameClockTickRva + 1);
    });
    pauseCase("changed", [](int, SuspendFailure*) {
        // A competing edit to the opcode, outside the four bytes we write.
        const auto& r = kFrameClockReads[0];
        uint8_t other = r.orig[0] ^ 1;
        writeProtected(g_eng.main + r.rva, &other, 1);
    });
    for (int pass = 0; pass < clockWrites + 3; pass++) {
        bool strand = pass >= clockWrites;
        int k = strand ? clockStrand[pass - clockWrites] : pass;
        g_fps60 = 1;
        g_fpsImmsFast = 1;
        g_shadowOn = true;
        failAt(k, strand);
        installFrameClocks();
        recordClocks(strand ? "stranded" : "rollback", k);
        if (strand) {
            // the hook left in, at every fps mode and in both stock contexts,
            // with the fix on and muted
            // (and the same under VariableDt, at 144 and 240 Hz)
            static const struct { int ticks, fps, mode, muted, vdt; } kSegs[] = {
                {100, 120, 2, 0, 0}, {100, 120, 1, 0, 0}, {100, 60, 2, 0, 0}, {60, 30, 2, 0, 0},
                {60, 30, 1, 0, 0},   {100, 120, 2, 1, 0}, {100, 60, 1, 0, 0}, {100, 144, 2, 0, 1},
                {100, 240, 1, 0, 1}, {60, 30, 2, 0, 1},   {100, 165, 2, 1, 1},
            };
            int t = 0;
            for (const auto& s : kSegs) {
                bool patched = s.fps != 30;
                g_cfg.variableDt = s.vdt != 0;
                g_fps60 = patched;
                g_fpsImmsFast = !s.vdt && s.fps == 120;
                g_shadowOn = patched;
                shadow = (uint8_t)s.mode;
                *real = patched ? (uint8_t)1 : (uint8_t)s.mode;
                g_timerFixMuted = s.muted;
                for (int i = 0; i < s.ticks; i++, t++) {
                    (*counter)++;
                    frameClockOnTick();
                    fprintf(ct, "%d,%d,%d,%d,%d,%d,%u", k, t, s.vdt, s.fps, s.mode, s.muted,
                            *counter);
                    for (int j = 0; j <= (int)kFcSkip30Slot; j++) {
                        fprintf(ct, ",%u", slots[j]);
                    }
                    fprintf(ct, "\n");
                }
            }
            g_cfg.variableDt = false;
            g_frameClock = FrameTimeClock{};
            g_timerFixMuted = 0;
        }
        resetClocks();
    }
    fclose(cc);
    fclose(cs);
    fclose(ct);
    fprintf(rep, "turn writes %d\nclock writes %d\nPASS\n", turnWrites, clockWrites);
    fclose(rep);
    return 0;
}

static void installSpeedFix() {
    if (g_speedFixTried || !g_eng.main) {
        return;
    }
    if (!g_cfg.fixRunSpeed && !g_cfg.fixJumpHeight) {
        return;
    }
    g_speedFixTried = true;
    // one page near main.dll: [0..32) the scale floats, [32..) the detours
    uint8_t* cave = allocNear(g_eng.main, 8192);
    if (!cave) {
        logf("movement fix: no code cave near main.dll, not patched");
        return;
    }
    g_playerScale = (float*)cave;
    g_animScale = (float*)(cave + 4);
    g_jumpScale = (float*)(cave + 8);
    g_gateScale = (float*)(cave + 12);
    g_gateInvScale = (float*)(cave + 16);
    g_driftScale = (float*)(cave + 20);
    *g_driftScale = 1.0f;
    *g_playerScale = 1.0f;
    *g_animScale = 1.0f;
    *g_jumpScale = 1.0f;
    *g_gateScale = 1.0f;
    *g_gateInvScale = 1.0f;
    // [32..64) is the hoisted-decay pool, one k^ts per site
    float* hoistSlots = (float*)(cave + 32);
    // [64..80) the turn-rate constants and its square-root count
    float* turnOne = (float*)(cave + 64);
    float* turnZero = (float*)(cave + 68);
    uint8_t* turnCount = cave + 72;
    uint8_t* cur = cave + 80;
    uint8_t* end = cave + 8192;
    if (g_cfg.fixRunSpeed) {
        // run target speed: xmm2 holds the target constant at this point
        if (installScaleDetour(cur, end, kRunPatchRva, kRunResumeRva, kRunOrig, sizeof(kRunOrig), 2,
                               g_playerScale, "run speed")) {
            g_speedFixInstalled = true;
        }
        if (g_cfg.fixAirAccel) {
            int done = 0;
            const int accels = (int)(sizeof(kAirAccelSites) / sizeof(kAirAccelSites[0]));
            for (int i = 0; i < accels; i++) {
                // xmm0 already holds a*ts here, so the extra multiply goes after
                if (installScaleDetour(cur, end, kAirAccelSites[i][0], kAirAccelSites[i][1],
                                       kAirAccelOrig[i], sizeof(kAirAccelOrig[i]), 0,
                                       g_playerScale, nullptr, /*scaleAfter=*/true)) {
                    done++;
                }
            }
            logf("airborne acceleration: %d of %d sites scaled to ts^2", done, accels);
            done = 0;
            const int swims = (int)(sizeof(kSwimAccelSites) / sizeof(kSwimAccelSites[0]));
            for (int i = 0; i < swims; i++) {
                // the displaced load fills the register, so the multiply goes after
                if (installScaleDetour(cur, end, kSwimAccelSites[i][0], kSwimAccelSites[i][1],
                                       kSwimAccelOrig[i], sizeof(kSwimAccelOrig[i]),
                                       kSwimAccelReg[i], g_playerScale, nullptr,
                                       /*scaleAfter=*/true)) {
                    done++;
                }
            }
            logf("swimming acceleration: %d of %d sites scaled to ts^2", done, swims);
        }
        if (g_cfg.fixStickDrift) {
            installStickDrift(cur, end, g_driftScale);
        }
        if (g_cfg.fixAirGates) {
            int done = 0;
            const int gates = (int)(sizeof(kAirGateSites) / sizeof(kAirGateSites[0]));
            for (int i = 0; i < gates; i++) {
                // every one of these loads the constant into xmm0, so the
                // multiply goes after the displaced instruction
                if (installScaleDetour(cur, end, kAirGateSites[i][0], kAirGateSites[i][1],
                                       kAirGateOrig[i], sizeof(kAirGateOrig[i]), 0, g_gateScale,
                                       nullptr, /*scaleAfter=*/true)) {
                    done++;
                }
            }
            bool pick = installJumpPickDetour(cur, end);
            logf("jump path thresholds: %d of %d scaled, variant select %s", done, gates,
                 pick ? "scaled" : "NOT patched");
        }
        installHoistDecay(cur, end, hoistSlots);
        // installed or not, cur comes back past anything of the cave that
        // patched code still points into
        installTurnRate(cur, end, turnCount, turnOne, turnZero);
        if (g_cfg.fixSlopeTerm) {
            int done = 0;
            for (auto& site : kSlopeSites) {
                // xmm1 is the destination of the displaced load, so the
                // multiply has to come after it
                if (installScaleDetour(cur, end, site[0], site[1], kSlopeOrig,
                                       sizeof(kSlopeOrig), 1, g_playerScale, nullptr,
                                       /*scaleAfter=*/true)) {
                    done++;
                }
            }
            logf("slope speed term: %d of %d sites scaled", done,
                 (int)(sizeof(kSlopeSites) / sizeof(kSlopeSites[0])));
        }
        if (g_cfg.fixAnimRate) {
            installPlayerAnimRates(cur, end, g_animScale);
        }
    }
    if (g_cfg.fixJumpHeight) {
        // xmm0 holds timeScale * 5.0 on its way into the launch accumulator
        installScaleDetour(cur, end, kJumpSiteRva, kJumpResumeRva, kJumpOrig, sizeof(kJumpOrig), 0,
                           g_jumpScale, "jump height");
    }
    if (g_cfg.fixLaunchVelocity) {
        int done = 0;
        const int launches = (int)(sizeof(kLaunchSites) / sizeof(kLaunchSites[0]));
        for (int i = 0; i < launches; i++) {
            const LaunchSite& ls = kLaunchSites[i];
            // scale the register on its way into the store, so the detour has
            // to emit the multiply before the displaced instruction
            if (installScaleDetour(cur, end, ls.rva, ls.rva + ls.len, ls.orig, ls.len,
                                   ls.reg, g_jumpScale, nullptr)) {
                done++;
            }
        }
        logf("launch velocities: %d of %d sites patched", done, launches);
    }
}

// Scale the jog block for 60 fps, or put the stock values back.
static int g_jogReapplied = 0;

// VariableDt: per tick on the game thread, with ts changing every tick. The
// block sits in main.dll's .data, so where its pages take a plain store there
// is no protection change per tick; the wanted values are recomputed only when
// (scaled, ts) changes; and "overwritten by the game" means the memory no
// longer holds what was written last, not that ts moved.
static int g_jogDirectWrite = -1;  // -1 not yet checked

static void applyJogParamsVariable(bool scaled, float ts) {
    static const int kN = (int)(sizeof(kJogParams) / sizeof(kJogParams[0]));
    static float want[kN];
    static int32_t wantFrames = kChargeFramesStock;
    static bool cached = false, cachedScaled = false;
    static float cachedTs = 0.0f;
    if (g_jogDirectWrite < 0) {
        uint32_t lo = kChargeFramesRva, hi = kChargeFramesRva;
        for (const auto& p : kJogParams) {
            lo = p.rva < lo ? p.rva : lo;
            hi = p.rva > hi ? p.rva : hi;
        }
        g_jogDirectWrite = directWritable(g_eng.main + lo, g_eng.main + hi + 4) ? 1 : 0;
        logf("run speed: jog block %s", g_jogDirectWrite ? "written directly per tick"
                                                         : "needs a protection change per write");
    }
    float last[kN];
    memcpy(last, want, sizeof(last));
    int32_t lastFrames = wantFrames;
    bool hadCache = cached;
    if (!cached || cachedScaled != scaled || cachedTs != ts) {
        for (int i = 0; i < kN; i++) {
            const JogParam& p = kJogParams[i];
            float w = p.stock;
            if (scaled) {
                if (p.tsPower == JOG_BLEND) {
                    w = 1.0f - powf(1.0f - p.stock, ts);
                } else {
                    for (int k = 0; k < p.tsPower; k++) {
                        w *= ts;
                    }
                }
            }
            want[i] = w;
        }
        wantFrames = scaled ? (int32_t)(kChargeFramesStock / ts + 0.5f) : kChargeFramesStock;
        cached = true;
        cachedScaled = scaled;
        cachedTs = ts;
    }
    bool overwritten = false;
    for (int i = 0; i < kN; i++) {
        float* addr = (float*)(g_eng.main + kJogParams[i].rva);
        float cur = *(volatile float*)addr;
        if (cur == want[i]) {
            continue;
        }
        overwritten |= hadCache && cur != last[i];
        if (g_jogDirectWrite) {
            *(volatile float*)addr = want[i];
        } else {
            writeProtected(addr, &want[i], sizeof(float));
        }
    }
    int32_t* frames = (int32_t*)(g_eng.main + kChargeFramesRva);
    int32_t curFrames = *(volatile int32_t*)frames;
    if (curFrames != wantFrames) {
        overwritten |= hadCache && curFrames != lastFrames;
        if (g_jogDirectWrite) {
            *(volatile int32_t*)frames = wantFrames;
        } else {
            writeProtected(frames, &wantFrames, sizeof(wantFrames));
        }
    }
    if (scaled != g_jogParamsScaled) {
        g_jogParamsScaled = scaled;
        g_jogReapplied = 0;
        logf("run speed: jog parameters %s",
             scaled ? "scaled by the frame clock" : "restored to stock");
    } else if (overwritten && g_jogReapplied < 8) {
        g_jogReapplied++;
        logf("run speed: jog parameters were overwritten by the game, re-applied (%d)",
             g_jogReapplied);
    }
}

static void applyJogParams(bool scaled, float ts) {
    if (!g_cfg.fixRunSpeed || !g_eng.main) {
        return;
    }
    if (g_cfg.variableDt) {
        applyJogParamsVariable(scaled, ts);
        return;
    }
    bool changed = false;
    for (auto& p : kJogParams) {
        float* addr = (float*)(g_eng.main + p.rva);
        float want = p.stock;
        if (scaled) {
            if (p.tsPower == JOG_BLEND) {
                want = 1.0f - powf(1.0f - p.stock, ts);
            } else {
                for (int i = 0; i < p.tsPower; i++) {
                    want *= ts;
                }
            }
        }
        if (*addr == want) {
            continue;
        }
        // the game reloads this block on some transitions, so keep it applied
        // rather than assuming one write sticks
        writeProtected(addr, &want, sizeof(want));
        changed = true;
    }
    int32_t* frames = (int32_t*)(g_eng.main + kChargeFramesRva);
    int32_t wantFrames = scaled ? (int32_t)(kChargeFramesStock / ts + 0.5f) : kChargeFramesStock;
    if (*frames != wantFrames) {
        writeProtected(frames, &wantFrames, sizeof(wantFrames));
        changed = true;
    }
    if (scaled != g_jogParamsScaled) {
        g_jogParamsScaled = scaled;
        g_jogReapplied = 0;
        logf("run speed: jog parameters %s", scaled ? "scaled for 60 fps" : "restored to stock");
    } else if (changed && g_jogReapplied < 8) {
        g_jogReapplied++;
        logf("run speed: jog parameters were overwritten by the game, re-applied (%d)",
             g_jogReapplied);
    }
}

// Called from the watcher: the detour's multiplier follows the engine's own
// time scale while the fix is active, and is 1.0 (a no-op) otherwise.
static void updateSpeedFix() {
    if (!g_playerScale) {
        return;
    }
    bool on = g_cfg.fixRunSpeed && g_fps60 && !g_speedFixMuted;
    float want = on ? patchTimeScale() : 1.0f;
    if (*g_playerScale != want) {
        *g_playerScale = want;
    }
    if (g_animScale) {
        float animWant = (on && g_cfg.fixAnimRate && want > 0.05f) ? 1.0f / want : 1.0f;
        if (*g_animScale != animWant) {
            *g_animScale = animWant;
        }
    }
    if (g_jumpScale) {
        // the jump fix has its own config flag and its own key, so that a
        // movement A/B never silently changes the jump as well
        bool jumpOn = g_cfg.fixJumpHeight && g_fps60 && !g_jumpFixMuted;
        float jumpWant = jumpOn ? (1.0f / patchTimeScale()) : 1.0f;
        if (*g_jumpScale != jumpWant) {
            *g_jumpScale = jumpWant;
        }
    }
    // rides the movement A/B: it is how fast she moves while she recoils
    updateStickDrift(on && g_cfg.fixStickDrift, patchTimeScale());
    if (g_gateScale) {
        // the thresholds ride the movement A/B, because they are part of how
        // fast she moves and A/B-ing half of that would measure nothing
        bool gateOn = on && g_cfg.fixAirGates;
        float gateWant = gateOn ? patchTimeScale() : 1.0f;
        if (*g_gateScale != gateWant) {
            *g_gateScale = gateWant;
        }
        // ride the movement A/B, for the same reason the gates do
        updateHoistDecay(on && g_cfg.fixHoistDecay, patchTimeScale());
        updateTurnRate(on && g_cfg.fixTurnRate, patchTimeScale());
        if (g_gateInvScale) {
            float inv = (gateWant > 0.05f) ? 1.0f / gateWant : 1.0f;
            if (*g_gateInvScale != inv) {
                *g_gateInvScale = inv;
            }
        }
    }
    applyJogParams(on, want > 0.05f ? want : 1.0f);
}

// ---------------------------------------------------------------------------
// Offline animation-rate install and the real F9/A-B scale update.
extern "C" __declspec(dllexport) int OkamiPlayerAnimRateSelfTest(const char* mainPath,
                                                               const char* outDir) {
    const FixedRateScope fixedRate;
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) return 2;
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) { fclose(rep); return 1; }
    g_eng.main = (uint8_t*)m;
    const size_t caveSize = 4096;
    uint8_t* cave = allocNear(g_eng.main, caveSize);
    if (!cave) { fclose(rep); return 1; }
    g_playerScale = (float*)cave;
    g_animScale = (float*)(cave + 4);
    *g_playerScale = *g_animScale = 1.0f;
    uint8_t* cur = cave + 64;
    const size_t count = sizeof(kAnimSites) / sizeof(kAnimSites[0]);
    if (installPlayerAnimRates(cur, cave + caveSize, g_animScale) != (int)count) {
        fprintf(rep, "FAIL install\n"); fclose(rep); return 1;
    }
    fprintf(rep, "main %p\ncave %p\n", (void*)m, (void*)cave);
    snprintf(path, sizeof(path), "%s\\cave.bin", outDir);
    FILE* f = fopen(path, "wb");
    if (!f) { fclose(rep); return 2; }
    fwrite(cave, 1, caveSize, f); fclose(f);
    snprintf(path, sizeof(path), "%s\\sites.bin", outDir);
    f = fopen(path, "wb");
    if (!f) { fclose(rep); return 2; }
    for (const auto& site : kAnimSites) fwrite(g_eng.main + site[0], 1, 8, f);
    fclose(f);
    snprintf(path, sizeof(path), "%s\\states.csv", outDir);
    f = fopen(path, "w");
    if (!f) { fclose(rep); return 2; }
    fprintf(f, "fps,muted,run,anim,scale\n");
    static const int states[][4] = {
        {30,0,1,1}, {60,0,1,1}, {120,0,1,1}, {120,1,1,1},
        {120,0,1,0}, {120,0,0,1}, {60,0,1,1}, {30,0,1,1},
    };
    for (const auto& state : states) {
        g_fps60 = state[0] != 30;
        g_fpsImmsFast = state[0] == 120;
        g_speedFixMuted = state[1] != 0;
        g_cfg.fixRunSpeed = state[2] != 0;
        g_cfg.fixAnimRate = state[3] != 0;
        updateSpeedFix();
        fprintf(f, "%d,%d,%d,%d,%.9g\n", state[0], state[1], state[2], state[3],
                (double)*g_animScale);
    }
    fclose(f); fprintf(rep, "PASS\n"); fclose(rep);
    return 0;
}

// ---------------------------------------------------------------------------
// Scripted input harness
//
// Why this exists
// ---------------
// Every measurement in this project came from playing the game and reading the
// log, and the noise in that is larger than most of the effects being chased.
// Three consecutive 30 fps jumps in one test log launched at 3.049, 1.793 and
// 3.373 per tick -- a 1.9x spread from human variation alone -- while the bugs
// being hunted are 20-50% effects. Two of the three diagnoses I made against
// that baseline were wrong, and one "confirmed" fix turned out to be a detour
// that had never executed correctly at all.
//
// So the harness replaces the player for the duration of a test. It writes the
// analog stick and the action bits directly, on a fixed wall-clock script, and
// samples the result once per tick. Two runs at different frame rates are then
// directly comparable, because the script means the same thing in real time at
// every rate -- which is exactly the property the whole patch is trying to
// establish.
//
// Where it hooks
// --------------
// main+3AF020 is the player's per-tick state dispatcher: a jump table at
// main+3AF8A0 over pl00+0xE35 that calls main+3B2CF0 for ground movement,
// main+3B3FF0 for the jump, and so on. Its first five bytes are one
// relocatable instruction, and rcx holds the player object. Hooking its entry
// puts the harness after the pad update for the tick and before anything reads
// the stick, which is the only place an injected input is deterministic.
//
// An external input tool (AutoHotkey, a virtual pad driver, a Cheat Engine
// timer) cannot get that ordering, and could not do the sampling half at all:
// only code inside the tick can sample once per tick. Since the sampler has to
// live here regardless, driving the input from the same place costs nothing.
//
// Cost control
// ------------
// The hook does no I/O and takes no locks -- it writes into a static array and
// returns. The report is written afterwards, from the watcher thread, so a run
// is not perturbed by its own measurement.
// ---------------------------------------------------------------------------

// Pad state, as the player code reads it. The stick bytes are signed; the
// action words are bitfields, one "held" and one edge-triggered, and the jump
// is bit 33 in both (main+3B4B2E tests 0x200000000 against the held word to
// keep charging a jump, main+3B497B tests it against the pressed word to start
// one).
static const uint32_t kPadStickX = 0xB6B128;
static const uint32_t kPadStickY = 0xB6B129;
static const uint32_t kPadHeld = 0xB6B0A8;
static const uint32_t kPadPress = 0xB6B0D8;
static const uint64_t kActJump = 0x200000000ull;
// main+B6B134 is the *target heading*: the world-space direction the stick is
// asking for, which is the stick deflection combined with the camera. The
// ground handler turns pl00+0xB4 (the facing) towards it through a mode-indexed
// turn-rate table at main+7A82F0, and the airborne steering scales its
// acceleration by (PI - 1.7*|facing - heading|)/PI.
//
// I first labelled this the camera angle. It is not, and the difference matters
// for where it is sampled: with the stick centred it holds whatever it last
// held, so reading it on the first tick of a run -- during `settle`, stick at
// zero -- captures a stale value from before the run began. It is sampled on
// the first tick the script actually deflects the stick instead.
//
// Two runs with the same script but a different camera produce different
// headings, which makes them different experiments however identical the stick
// input was. That is what the comparison warns about.
//
// An open question, and the reason travelDir below exists: the pad block at
// main+B6B0A0..B6B168 is filled through a base pointer, so I have not found the
// code that computes this heading from the stick. If it is computed by the pad
// task earlier in the tick, then writing the stick bytes at the top of the
// player update raises the magnitude the movement code sees without updating
// the direction it turns towards -- she would move, but along whatever heading
// was last computed rather than the one the script asked for.
//
// Rather than guess, the run records the direction she actually travelled. That
// detects the problem whatever causes it, and it is the thing that has to match
// between two runs for the comparison to mean anything.
static const uint32_t kHeadingRef = 0xB6B134;
static const uint32_t kPlayerFacing = 0xB4;  // pl00+0xB4, turned towards the heading

// The smoothed position offsets at pl00+0x10A0 (x), +0x10A4 (y) and +0x10A8
// (z). main+3A77B9 adds them straight onto the transform once per tick:
//
//     transform.x += pl00+0x10A0
//     transform.z += pl00+0x10A8
//
// so they are a per-tick displacement -- a velocity -- and they are produced by
// a blend toward a freshly computed target whose coefficient is per-tick too
// (0.3 at main+3A76C4, 0.03 at main+3A766F, 0.1 at main+3A77EE). None of those
// constants is in any patch table.
//
// That is two compounding frame-rate dependencies in the middle of ground
// movement, which is where the remaining "it is almost right but something is
// off" lives. Rather than patch it on a reading of the disassembly -- which has
// already been wrong twice in this area -- the run records the offsets and the
// animation rate, so the two rates can be compared directly.
static const uint32_t kPlayerOfsX = 0x10A0;
static const uint32_t kPlayerOfsY = 0x10A4;
static const uint32_t kPlayerOfsZ = 0x10A8;
static const uint32_t kPlayerAnimRate = 0xF54;

struct HarnessStep {
    uint32_t ms;       // wall-clock duration, so the script is rate-independent
    int8_t dirX;       // -1, 0, +1; scaled by HarnessStick
    int8_t dirY;
    uint64_t actions;  // held this step; the press edge is synthesised
    // Radians to add to the heading captured at the start of the run. The
    // injected stick sets how HARD she is asked to move but not WHICH WAY:
    // the direction comes from main+B6B134, which the pad task computes from
    // the real stick and the camera, and with the real stick centred it holds
    // whatever it last held. Writing the stick alone therefore produces a run
    // in a stale direction that no script step can change -- the first version
    // of the ground-turn step moved her facing by 0.0002 rad in 700 ms.
    //
    // So the run commands the heading directly. A turn is then the same turn at
    // every frame rate and from any camera, which is also what finally makes
    // two runs comparable: the old "these runs travelled in different
    // directions" warning fired on every single cross-rate comparison.
    float dHeading;
    const char* label;
};

// A run, a jump out of that run, and a stop. Long enough for the airborne
// steering block to reach equilibrium (its time constant is 0.22 s) and short
// enough to fit comfortably in one clear patch of ground.
// The ground turn is step 3. Until it was added the script ran dead straight
// on the ground and only ever turned in the air, so the one thing a player
// could see wrong -- a judder when rounding a corner on foot -- was the one
// thing the test never did.
static const HarnessStep kHarnessDefault[] = {
    {600, 0, 0, 0, 0.0f, "settle"},
    {1200, 0, 1, 0, 0.0f, "run straight"},
    // the symptom is a SLIGHT turn, so these are gentle and go both ways
    {600, 0, 1, 0, -0.35f, "slight turn left"},
    {600, 0, 1, 0, +0.35f, "slight turn right"},
    {600, 0, 1, 0, 0.0f, "straight again"},
    {300, 0, 1, kActJump, 0.0f, "jump"},
    {500, 0, 1, 0, 0.0f, "airborne, holding forward"},
    // Steering in mid-air is the whole point of the block fixed at main+3B547C
    // and its three duplicates, and of the v < 3.0 gate in front of it. A script
    // that only ever holds one direction never exercises any of it, so the turn
    // is deliberate: it forces the airborne accelerate path to run with a large
    // camera-alignment term instead of the near-zero one a straight run gives.
    {900, 0, 1, 0, +1.2f, "airborne, steering across"},
    {600, 0, 0, 0, 0.0f, "stop"},
};

// The live script. It is the default above unless the ini overrides it, because
// the two things worth testing next -- a slope, and a dash rather than a run --
// need a different script and nothing else, and rebuilding the DLL to change a
// test is a good way to end up testing the build instead of the game.
// samples one run can hold: 800 is 6.6 s at 120 fps, which bounds how long a
// custom script may usefully be
#define HARNESS_MAX 800
#define HARNESS_STEPS_MAX 16
static HarnessStep g_script[HARNESS_STEPS_MAX];
static char g_scriptLabel[HARNESS_STEPS_MAX][28];
static int g_scriptN = 0;
static bool g_scriptCustom = false;
static uint32_t g_scriptTotalMs = 0;

// Step<n>=<ms>,<dirX>,<dirY>,<action>,<label>
//   dirX/dirY are -1, 0 or +1 and are scaled by HarnessStick
//   action is `none` or `jump`
// A malformed step anywhere discards the whole custom script, steps already
// parsed included, and the built-in one runs instead -- with its own length,
// which is what the rest of the run is sized from.
// The script from `ini`: in the game the config's own (configIniIn). Until
// 2026-11-27 it was always okami.ini, so a script in okami_hackfix.ini was
// ignored and the built-in one ran.
static void harnessLoadScript(const char* ini) {
    g_scriptN = 0;
    g_scriptCustom = false;
    for (int i = 1; i <= HARNESS_STEPS_MAX; i++) {
        char key[16], val[160];
        snprintf(key, sizeof(key), "Step%d", i);
        GetPrivateProfileStringA("Harness", key, "", val, sizeof(val), ini);
        if (!val[0]) {
            break;
        }
        int ms = 0, dx = 0, dy = 0;
        float dh = 0.0f;
        char act[24] = {0}, lab[28] = {0};
        // the turn is optional and comes after the action, so a script written
        // before the heading command still parses -- it simply never turns
        int got = sscanf(val, "%d,%d,%d,%23[^,],%f,%27[^\r\n]", &ms, &dx, &dy, act, &dh, lab);
        if (got < 5) {
            dh = 0.0f;
            got = sscanf(val, "%d,%d,%d,%23[^,],%27[^\r\n]", &ms, &dx, &dy, act, lab);
        }
        if (got < 4 || ms <= 0 || dx < -1 || dx > 1 || dy < -1 || dy > 1) {
            logf("harness: %s=%s is malformed -- using the built-in script instead", key, val);
            g_scriptN = 0;
            break;
        }
        uint64_t actions = 0;
        if (!_stricmp(act, "jump")) {
            actions = kActJump;
        } else if (_stricmp(act, "none") && strcmp(act, "-") && strcmp(act, "0")) {
            logf("harness: %s has unknown action '%s' (want none or jump) -- using the"
                 " built-in script instead", key, act);
            g_scriptN = 0;
            break;
        }
        snprintf(g_scriptLabel[g_scriptN], sizeof(g_scriptLabel[0]), "%s", lab[0] ? lab : act);
        g_script[g_scriptN].ms = (uint32_t)ms;
        g_script[g_scriptN].dirX = (int8_t)dx;
        g_script[g_scriptN].dirY = (int8_t)dy;
        g_script[g_scriptN].actions = actions;
        g_script[g_scriptN].dHeading = dh;
        g_script[g_scriptN].label = g_scriptLabel[g_scriptN];
        g_scriptN++;
    }
    g_scriptCustom = g_scriptN > 0;
    if (!g_scriptCustom) {
        g_scriptN = (int)(sizeof(kHarnessDefault) / sizeof(kHarnessDefault[0]));
        for (int i = 0; i < g_scriptN; i++) {
            g_script[i] = kHarnessDefault[i];
        }
    }
    g_scriptTotalMs = 0;
    for (int i = 0; i < g_scriptN; i++) {
        g_scriptTotalMs += g_script[i].ms;
    }
    logf("harness: %s script, %d steps, %u ms total",
         g_scriptCustom ? "CUSTOM (from okami.ini)" : "built-in", g_scriptN, g_scriptTotalMs);
    // 800 samples is 6.6 s at 120 fps; a longer script loses its tail exactly
    // at the rate the test exists to measure
    uint32_t capMs = (uint32_t)(HARNESS_MAX * 1000.0 / 120.0);
    if (g_scriptTotalMs > capMs) {
        logf("harness: WARNING this script is %u ms but only %u ms of it fits in the sample"
             " buffer at 120 fps -- the tail will be dropped there and kept at 30,"
             " which makes the two runs incomparable. Shorten it.",
             g_scriptTotalMs, capMs);
    }
    for (int i = 0; i < g_scriptN; i++) {
        logf("harness:   %2d. %5u ms  stick(%+d,%+d) turn %+.2f rad %-6s %s", i + 1,
             g_script[i].ms, g_script[i].dirX, g_script[i].dirY,
             (double)g_script[i].dHeading,
             g_script[i].actions ? "JUMP" : "-", g_script[i].label);
    }
}

// Offline self-test, driven by tools/verify_harness_script.py: loads the
// script from <dir>'s config ini (okami_hackfix.ini, else okami.ini: the
// game's rule) exactly as F3 does and writes what it chose to
// <outDir>\script.txt -- the source, the step count and total length, then one
// line per step.
extern "C" __declspec(dllexport) int OkamiHarnessScriptSelfTest(const char* dir,
                                                               const char* outDir) {
    char base[MAX_PATH], ini[MAX_PATH];
    snprintf(base, sizeof(base), "%s\\", dir);
    configIniIn(base, ini, sizeof(ini));
    harnessLoadScript(ini);
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\script.txt", outDir);
    FILE* f = fopen(path, "w");
    if (!f) {
        return 2;
    }
    fprintf(f, "%s %d %u\n", g_scriptCustom ? "custom" : "builtin", g_scriptN, g_scriptTotalMs);
    for (int i = 0; i < g_scriptN; i++) {
        const HarnessStep& s = g_script[i];
        fprintf(f, "%u,%d,%d,%s,%.2f,%s\n", s.ms, s.dirX, s.dirY, s.actions ? "jump" : "none",
                (double)s.dHeading, s.label);
    }
    fclose(f);
    return 0;
}

struct HarnessSample {
    float ms;
    float x, y, z;
    float hs, vy;
    // pl00+0xB0 is the slope term: it is 0 on flat ground, which is exactly
    // where FixSlopeTerm has no effect, so a run that never sees it non-zero
    // has not tested that fix at all. pl00+0xE14 is the jump launch velocity,
    // 5.4 on the running jump and 4.2 on the standing one -- reading it back
    // is the direct observable for the variant selector at main+3B41E6.
    float b0, launch;
    float facing;  // pl00+0xB4, so the trace shows whether she turned at all
    float ofsX, ofsY, ofsZ;  // pl00+0x10A0/A4/A8, added to the transform each tick
    float animRate;          // pl00+0xF54
    uint8_t st, sub;
};

struct HarnessRun {
    bool used;
    int fps;          // the mode the ladder was in
    float tickRate;   // the rate actually achieved, which is not the same thing
    int n;
    float heading;    // the target heading, sampled under real stick input
    float startX, startZ;
    bool jumped;      // did she ever reach the airborne state
    bool headingSet;  // the target heading has been sampled under real input
    bool truncated;   // ran out of sample space
    HarnessSample s[HARNESS_MAX];
};
// slot 3 is the passthrough control. It is nominally 30 fps, but it is NOT the
// same measurement as slot 0: slot 0 is the patched DLL with its fixes restored,
// slot 3 is the game with no patches in it at all. Keeping them apart is the
// whole point of having a control, so they never share a slot or a file.
static HarnessRun g_hruns[4];  // 0 = 30 fps, 1 = 60, 2 = 120, 3 = stock

// What a comparison actually needs, small enough to write to a file.
//
// Keeping only this means a baseline survives the game closing -- which matters
// because the workflow is "run at 30, toggle, run at 120", and anything that
// ends the process in between (a crash, an ini edit, a rebuild) otherwise
// throws the baseline away. It also makes runs comparable across *builds*:
// the previous build's 120 fps run is still on disk to diff the next one
// against, which is the only way to tell a fix from a no-op without holding
// both in one session.
// The comparison grid spans whatever the script is, so a custom script is
// still comparable with itself. gridMs goes into the record: two runs taken
// with different scripts are not comparable at all, and without this they would
// silently line up column for column and look like they were.
#define HARNESS_GRID 12
struct HarnessSummary {
    bool used;
    bool stock;   // recorded with Passthrough=1: the unpatched control
    float gridMs;  // script length / HARNESS_GRID -- identifies the script
    int fps;
    float tickRate;
    float heading, startX, startZ;
    float travelDir;  // atan2 of the net displacement: which way she actually went
    bool jumped;
    float totalDist, groundPeak, airPeak, rise, airMs, airDist;
    // travelled / intended. pl00+0xE48 IS the per-tick displacement the
    // movement code asked for, so this ratio is 1.0 when she is free and
    // collapses when she is pressed against geometry. A run at 0.05 still
    // looks like a completed run in every other number.
    float moveEff;
    float dist[HARNESS_GRID];
    float height[HARNESS_GRID];
    char stamp[24];
};
static HarnessSummary g_hsum[4];   // most recent per rate, loaded from disk
static HarnessSummary g_hprevSum[4];  // the one before it, for the noise floor

// main+3AF020's prologue: `mov [rsp+10h], rbx`, one relocatable instruction of
// exactly the five bytes a jump needs, with no branch target inside it.
static const uint32_t kHarnessHookRva = 0x3AF020;
static const uint8_t kHarnessHookOrig[5] = {0x48, 0x89, 0x5C, 0x24, 0x10};

// The entry stub, as one template so it can be read back and disassembled
// rather than trusted. tools/check_patch_sites.py checks that this decodes to
// the instructions the comments claim, that every push has its matching pop in
// reverse order, and that rsp is 16-byte aligned at the call -- all three are
// things a hand-assembled stub gets wrong silently, and this one had never run
// when it was written.
//
// rcx already holds the player object on entry, so it doubles as the callback's
// first argument. rsp is 16n+8 at a function entry; seven pushes take it to
// 16n, and 0x20 of shadow space keeps it there, which is what the ABI wants at
// the call. Only rcx is live at this point (the dispatcher takes one integer
// argument and no floats), so the volatile xmm registers need no saving.
static const uint8_t kHarnessStub[] = {
    0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53,
    // push rax, rcx, rdx, r8, r9, r10, r11
    0x48, 0x83, 0xEC, 0x20,                                // sub rsp, 0x20
    0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                    // movabs rax, <callback>
    0xFF, 0xD0,                                            // call rax
    0x48, 0x83, 0xC4, 0x20,                                // add rsp, 0x20
    0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58,
    // pop r11, r10, r9, r8, rdx, rcx, rax
};
static const size_t kHarnessStubFnAt = 17;  // offset of the imm64 inside it

static volatile LONG g_harnessActive = 0;
static volatile LONG g_harnessDone = 0;
static volatile LONG g_harnessAbort = 0;
static LONGLONG g_harnessStart = 0;
static int g_harnessFps = 0;
static int g_harnessSlot = 0;
static uint64_t g_harnessPrevActions = 0;
static uint8_t* g_harnessTramp = nullptr;
// Set only once the entry hook is actually in place. Without it a run can be
// started that nothing will ever advance or finish: the callback is what ends
// a run, so with Harness=0 (or a prologue that did not match) F3 would leave
// the overlay reading "HARNESS starting" forever and never write a report.
static bool g_harnessHooked = false;
static volatile LONG g_harnessStepIdx = -1;  // written by the tick, read by the overlay
static volatile LONG g_harnessMs = 0;
static char g_harnessOverlay[128] = "";

static void harnessPath(char* out, size_t n) {
    snprintf(out, n, "%sokami_harness.csv", g_baseDir);
}

static void harnessSave() {
    char path[MAX_PATH];
    harnessPath(path, sizeof(path));
    FILE* f = fopen(path, "w");
    if (!f) {
        logf("harness: could not write %s", path);
        return;
    }
    fprintf(f, "# okami harness runs -- one line per rate, newest wins on load\n");
    fprintf(f, "# fps,stock,gridMs,tickRate,heading,travelDir,startX,startZ,jumped,total,"
               "groundPeak,airPeak,rise,airMs,airDist,moveEff,stamp,dist[12],height[12]\n");
    for (int i = 0; i < 4; i++) {
        const HarnessSummary& h = g_hsum[i];
        if (!h.used) {
            continue;
        }
        fprintf(f, "%d,%d,%.1f,%.3f,%.4f,%.4f,%.2f,%.2f,%d,%.3f,%.3f,%.3f,%.3f,%.1f,"
                   "%.3f,%.4f,%s",
                h.fps, h.stock ? 1 : 0, (double)h.gridMs, (double)h.tickRate,
                (double)h.heading, (double)h.travelDir, (double)h.startX,
                (double)h.startZ, h.jumped ? 1 : 0, (double)h.totalDist,
                (double)h.groundPeak, (double)h.airPeak, (double)h.rise,
                (double)h.airMs, (double)h.airDist, (double)h.moveEff, h.stamp);
        for (int g = 0; g < HARNESS_GRID; g++) {
            fprintf(f, ",%.3f", (double)h.dist[g]);
        }
        for (int g = 0; g < HARNESS_GRID; g++) {
            fprintf(f, ",%.3f", (double)h.height[g]);
        }
        fprintf(f, "\n");
    }
    fclose(f);
}

static void harnessLoad() {
    char path[MAX_PATH];
    harnessPath(path, sizeof(path));
    FILE* f = fopen(path, "r");
    if (!f) {
        return;
    }
    char line[2048];
    int loaded = 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n') {
            continue;
        }
        HarnessSummary h;
        memset(&h, 0, sizeof(h));
        int jumped = 0;
        char* p2 = line;
        // fixed-width prefix, then the two float runs
        int stock = 0;
        int got = sscanf(p2, "%d,%d,%f,%f,%f,%f,%f,%f,%d,%f,%f,%f,%f,%f,%f,%f,%23[^,]",
                         &h.fps, &stock, &h.gridMs, &h.tickRate, &h.heading, &h.travelDir,
                         &h.startX, &h.startZ, &jumped, &h.totalDist, &h.groundPeak,
                         &h.airPeak, &h.rise, &h.airMs, &h.airDist, &h.moveEff, h.stamp);
        // an older file has no moveEff: it parses 15 and stops, and every field
        // from there on would be shifted, so it is discarded rather than read
        if (got < 16) {
            continue;
        }
        h.stock = stock != 0;
        h.jumped = jumped != 0;
        // walk past the 17 prefix fields to the grids
        int commas = 0;
        while (*p2 && commas < 17) {
            if (*p2 == ',') {
                commas++;
            }
            p2++;
        }
        for (int g = 0; g < HARNESS_GRID * 2 && *p2; g++) {
            float v = (float)atof(p2);
            if (g < HARNESS_GRID) {
                h.dist[g] = v;
            } else {
                h.height[g - HARNESS_GRID] = v;
            }
            char* comma = strchr(p2, ',');
            if (!comma) {
                break;
            }
            p2 = comma + 1;
        }
        h.used = true;
        int slot = h.stock ? 3 : (h.fps >= 120 ? 2 : (h.fps >= 60 ? 1 : 0));
        g_hsum[slot] = h;
        loaded++;
    }
    fclose(f);
    if (loaded) {
        logf("harness: loaded %d earlier run(s) from okami_harness.csv -- a baseline"
             " from a previous session is still usable", loaded);
    }
}

static int harnessFpsNow() {
    return g_fps60 ? (g_fpsImmsFast ? 120 : 60) : 30;
}

static int harnessSlotFor(int fps) {
    if (g_cfg.passthrough) {
        return 3;
    }
    return fps >= 120 ? 2 : (fps >= 60 ? 1 : 0);
}

static const char* harnessSlotName(int slot, int fps, char* buf, size_t n) {
    if (slot == 3) {
        snprintf(buf, n, "stock");
    } else {
        snprintf(buf, n, "%d", fps);
    }
    return buf;
}

static void harnessReleasePad() {
    if (!g_eng.main) {
        return;
    }
    *(volatile uint64_t*)(g_eng.main + kPadHeld) &= ~kActJump;
    *(volatile uint64_t*)(g_eng.main + kPadPress) &= ~kActJump;
    *(volatile int8_t*)(g_eng.main + kPadStickX) = 0;
    *(volatile int8_t*)(g_eng.main + kPadStickY) = 0;
}

static void harnessTickImpl(uint8_t* pl) {
    if (!g_eng.playerSlot || pl != *g_eng.playerSlot) {
        return;  // some other actor using the same dispatcher
    }
    // a run has to happen entirely in one mode or the comparison is meaningless
    if (harnessFpsNow() != g_harnessFps) {
        InterlockedExchange(&g_harnessAbort, 1);
        InterlockedExchange(&g_harnessActive, 0);
        InterlockedExchange(&g_harnessDone, 1);
        harnessReleasePad();
        return;
    }
    double ms = (double)(qpc() - g_harnessStart) * 1000.0 / (double)g_qpcFreq;

    uint32_t acc = 0;
    const HarnessStep* step = nullptr;
    for (int i = 0; i < g_scriptN; i++) {
        if (ms < (double)(acc + g_script[i].ms)) {
            step = &g_script[i];
            break;
        }
        acc += g_script[i].ms;
    }
    if (!step) {
        InterlockedExchange(&g_harnessActive, 0);
        InterlockedExchange(&g_harnessDone, 1);
        harnessReleasePad();
        return;
    }

    InterlockedExchange(&g_harnessStepIdx, (LONG)(step - g_script));
    InterlockedExchange(&g_harnessMs, (LONG)ms);

    // sample before driving: this is what the previous tick produced
    HarnessRun& r = g_hruns[g_harnessSlot];
    uint8_t* xf = *(uint8_t**)(pl + 0xa8);
    if (xf && r.n >= HARNESS_MAX) {
        r.truncated = true;
    }
    // outside the buffer check: a truncated run still jumped, and reporting
    // otherwise would look like the variant-selector bug rather than a full
    // sample buffer
    if (pl[0xe35] == 3) {
        r.jumped = true;
    }
    if (xf && r.n < HARNESS_MAX) {
        if (r.n == 0) {
            r.startX = *(volatile float*)(xf + 0);
            r.startZ = *(volatile float*)(xf + 8);
        }
        // the base heading is whatever the camera had when the run began;
        // every turn after that is commanded relative to it
        if (!r.headingSet && (step->dirX || step->dirY)) {
            r.heading = *(volatile float*)(g_eng.main + kHeadingRef);
            r.headingSet = true;
        }
        HarnessSample& smp = r.s[r.n++];
        smp.ms = (float)ms;
        smp.x = *(volatile float*)(xf + 0);
        smp.y = *(volatile float*)(xf + 4);
        smp.z = *(volatile float*)(xf + 8);
        smp.hs = *(volatile float*)(pl + 0xe48);
        smp.vy = *(volatile float*)(pl + 0xe54);
        smp.b0 = *(volatile float*)(pl + 0xb0);
        smp.launch = *(volatile float*)(pl + 0xe14);
        smp.facing = *(volatile float*)(pl + kPlayerFacing);
        smp.ofsX = *(volatile float*)(pl + kPlayerOfsX);
        smp.ofsY = *(volatile float*)(pl + kPlayerOfsY);
        smp.ofsZ = *(volatile float*)(pl + kPlayerOfsZ);
        smp.animRate = *(volatile float*)(pl + kPlayerAnimRate);
        smp.st = pl[0xe35];
        smp.sub = pl[0xe36];
    }

    int mag = g_cfg.harnessStick;
    *(volatile int8_t*)(g_eng.main + kPadStickX) = (int8_t)(step->dirX * mag);
    *(volatile int8_t*)(g_eng.main + kPadStickY) = (int8_t)(step->dirY * mag);
    // command the direction as well as the magnitude, every tick
    if (r.headingSet && (step->dirX || step->dirY)) {
        float want = r.heading + step->dHeading;
        while (want > 3.14159265f) {
            want -= 6.28318531f;
        }
        while (want < -3.14159265f) {
            want += 6.28318531f;
        }
        *(volatile float*)(g_eng.main + kHeadingRef) = want;
    }
    if (step->actions) {
        *(volatile uint64_t*)(g_eng.main + kPadHeld) |= step->actions;
        uint64_t edge = step->actions & ~g_harnessPrevActions;
        if (edge) {
            *(volatile uint64_t*)(g_eng.main + kPadPress) |= edge;
        }
    }
    g_harnessPrevActions = step->actions;
}

extern "C" void harnessOnPlayerUpdate(uint8_t* pl) {
    if (!g_harnessActive) {
        return;
    }
    if (guardedCall([](void* p) { harnessTickImpl((uint8_t*)p); }, pl)) {
        InterlockedExchange(&g_harnessActive, 0);
        InterlockedExchange(&g_harnessAbort, 1);
        InterlockedExchange(&g_harnessDone, 1);
    }
}

// entry hook: save the volatiles, call the callback with rcx (the player) as
// its argument, restore, run the displaced instruction, continue. Written as
// bytes rather than a naked function so the MSVC build gets it too.
static bool installHarnessHook() {
    if (!g_cfg.harness || !g_eng.main) {
        return false;
    }
    uint8_t* site = g_eng.main + kHarnessHookRva;
    if (memcmp(site, kHarnessHookOrig, sizeof(kHarnessHookOrig)) != 0) {
        logf("harness: main+%X does not hold the expected prologue, not hooked",
             kHarnessHookRva);
        return false;
    }
    uint8_t* cave = allocNear(g_eng.main, 4096);
    if (!cave) {
        logf("harness: no code cave near main.dll");
        return false;
    }
    uint8_t* c = cave;
    size_t n = 0;
    memcpy(c + n, kHarnessStub, sizeof(kHarnessStub));
    uint64_t fn = (uint64_t)&harnessOnPlayerUpdate;
    memcpy(c + n + kHarnessStubFnAt, &fn, 8);
    n += sizeof(kHarnessStub);
    if (!copyDisplaced(c + n, kHarnessHookOrig, sizeof(kHarnessHookOrig), site)) {
        logf("harness: prologue cannot be relocated");
        return false;
    }
    n += sizeof(kHarnessHookOrig);
    c[n++] = 0xE9;
    int32_t back = (int32_t)((int64_t)(site + sizeof(kHarnessHookOrig)) - (int64_t)(c + n + 4));
    memcpy(c + n, &back, 4);
    n += 4;
    g_harnessTramp = cave;

    uint8_t patch[5];
    patch[0] = 0xE9;
    int64_t rel = (int64_t)cave - (int64_t)(site + 5);
    if (rel != (int32_t)rel) {
        logf("harness: cave out of reach");
        return false;
    }
    int32_t rel32 = (int32_t)rel;
    memcpy(patch + 1, &rel32, 4);
    if (!writeProtected(site, patch, sizeof(patch))) {
        logf("harness: could not write the hook");
        return false;
    }
    g_harnessHooked = true;
    harnessLoadScript(g_cfg.iniPath);
    harnessLoad();
    logf("harness: player update hooked at main+%X (press %s to run the input script)",
         kHarnessHookRva, g_cfg.harnessName);
    return true;
}

static void harnessStart() {
    if (g_harnessActive) {
        return;
    }
    if (!g_harnessHooked) {
        logf("harness: not hooked (Harness=0, or the prologue at main+%X did not match),"
             " so there is nothing to run", kHarnessHookRva);
        snprintf(g_harnessOverlay, sizeof(g_harnessOverlay), "HARNESS NOT INSTALLED");
        return;
    }
    if (!g_eng.playerSlot || !*g_eng.playerSlot) {
        logf("harness: no player object -- load a save and stand on flat ground first");
        return;
    }
    g_harnessFps = harnessFpsNow();
    g_harnessSlot = harnessSlotFor(g_harnessFps);
    // keep the last run at this rate: running the same rate twice is the only
    // way to know the harness's own noise floor, and a delta smaller than that
    // floor means nothing
    if (g_hsum[g_harnessSlot].used) {
        g_hprevSum[g_harnessSlot] = g_hsum[g_harnessSlot];
    }
    HarnessRun& r = g_hruns[g_harnessSlot];
    r.used = true;
    r.fps = g_harnessFps;
    r.tickRate = 0.0f;
    r.n = 0;
    r.jumped = false;
    r.headingSet = false;
    r.truncated = false;
    r.heading = 0.0f;
    r.startX = r.startZ = 0.0f;
    g_harnessPrevActions = 0;
    InterlockedExchange(&g_harnessAbort, 0);
    InterlockedExchange(&g_harnessDone, 0);
    g_harnessStart = qpc();
    InterlockedExchange(&g_harnessActive, 1);
    logf("harness: run started at %d fps (%s script, %u ms) -- hands off the controller",
         g_harnessFps, g_scriptCustom ? "custom" : "built-in", g_scriptTotalMs);
    snprintf(g_harnessOverlay, sizeof(g_harnessOverlay), "HARNESS starting");
}

// distance travelled in the xz plane up to each sample
static double harnessDistAt(const HarnessRun& r, double ms, double* height) {
    if (r.n <= 0) {
        return 0.0;
    }
    double d = 0.0;
    double y0 = (double)r.s[0].y;
    double h = 0.0;
    for (int i = 1; i < r.n; i++) {
        if ((double)r.s[i].ms > ms) {
            break;
        }
        double dx = (double)r.s[i].x - (double)r.s[i - 1].x;
        double dz = (double)r.s[i].z - (double)r.s[i - 1].z;
        double step = sqrt(dx * dx + dz * dz);
        if (step < 300.0) {  // ignore warps
            d += step;
        }
        h = (double)r.s[i].y - y0;
    }
    if (height) {
        *height = h;
    }
    return d;
}

static void harnessReport() {
    if (g_harnessAbort) {
        logf("harness: run ABORTED (frame rate changed or the player went away) -- discarded");
        snprintf(g_harnessOverlay, sizeof(g_harnessOverlay), "HARNESS ABORTED");
        InterlockedExchange(&g_harnessStepIdx, -1);
        g_hruns[g_harnessSlot].used = false;
        InterlockedExchange(&g_harnessAbort, 0);
        return;
    }
    HarnessRun& r = g_hruns[g_harnessSlot];
    InterlockedExchange(&g_harnessStepIdx, -1);
    if (r.n < 8) {
        logf("harness: run produced only %d samples -- discarded", r.n);
        snprintf(g_harnessOverlay, sizeof(g_harnessOverlay), "HARNESS FAILED (no samples)");
        r.used = false;
        return;
    }
    // the rate the game actually ran at, which is what the numbers mean --
    // a 120 fps run that only reached 90 is not a 120 fps measurement
    double span = (double)r.s[r.n - 1].ms - (double)r.s[0].ms;
    r.tickRate = (span > 1.0) ? (float)((r.n - 1) * 1000.0 / span) : 0.0f;

    // summary
    double peak = 0.0, groundPeak = 0.0, airDist = 0.0, rise = 0.0;
    double airStartMs = -1.0, airEndMs = -1.0, launchY = 0.0;
    double wantSum = 0.0, gotSum = 0.0, blockedFromMs = -1.0;
    int lowRun = 0;
    for (int i = 1; i < r.n; i++) {
        double dt = ((double)r.s[i].ms - (double)r.s[i - 1].ms) / 1000.0;
        if (dt <= 1e-6) {
            continue;
        }
        double dx = (double)r.s[i].x - (double)r.s[i - 1].x;
        double dz = (double)r.s[i].z - (double)r.s[i - 1].z;
        double step = sqrt(dx * dx + dz * dz);
        if (step > 300.0) {
            continue;
        }
        // what the movement code asked for on this tick, against what it got
        double want = (double)r.s[i - 1].hs;
        if (want > 0.02) {
            wantSum += want;
            gotSum += step;
            if (step < want * 0.5) {
                if (++lowRun >= 5 && blockedFromMs < 0.0) {
                    blockedFromMs = (double)r.s[i - 4].ms;
                }
            } else {
                lowRun = 0;
            }
        }
        double v = step / dt;
        if (v > peak) {
            peak = v;
        }
        if (r.s[i].st != 3 && v > groundPeak) {
            groundPeak = v;
        }
        if (r.s[i].st == 3) {
            if (airStartMs < 0.0) {
                airStartMs = (double)r.s[i].ms;
                launchY = (double)r.s[i].y;
            }
            airEndMs = (double)r.s[i].ms;
            airDist += step;
            double up = (double)r.s[i].y - launchY;
            if (up > rise) {
                rise = up;
            }
        }
    }
    double totalDist = harnessDistAt(r, 1e9, nullptr);

    // A run where nothing moved compares against another such run as a perfect
    // 0% match, which is the most dangerous possible output: it reads as a
    // pass. Anything that could produce it gets called out before the numbers.
    bool moved = totalDist > 5.0;
    if (!moved) {
        logf("harness: *** RUN INVALID -- Amaterasu did not move (%.1f units) ***", totalDist);
        logf("harness:     the input injection did not reach the movement code, or she was");
        logf("harness:     not free to move (cutscene, menu, water, wall). Do NOT compare");
        logf("harness:     this run: two runs that both fail this way report a 0%% delta.");
        snprintf(g_harnessOverlay, sizeof(g_harnessOverlay), "HARNESS INVALID (no movement)");
        r.used = false;
        return;
    }
    double moveEff = (wantSum > 1e-6) ? gotSum / wantSum : 1.0;
    bool blocked = moveEff < 0.70;
    if (blocked) {
        logf("harness: *** RUN BLOCKED -- she only travelled %.0f%% of what the movement"
             " code asked for ***", moveEff * 100.0);
        logf("harness:     pl00+0xE48 is the displacement the code requested for each tick,"
             " and she covered %.1f of an intended %.1f units.", gotSum, wantSum);
        if (blockedFromMs >= 0.0) {
            logf("harness:     first pinned at %.0f ms into the run.", blockedFromMs);
        }
        logf("harness:     She was against geometry. Every DISTANCE in this run is wrong --"
             " total, air distance and the grid. The per-tick speed field is still valid,"
             " because a wall does not change what the controller asks for. Re-run on open"
             " ground before comparing distances.");
    } else if (moveEff < 0.92) {
        logf("harness:   NOTE travelled %.0f%% of the requested distance -- she brushed"
             " something; treat small distance deltas with suspicion", moveEff * 100.0);
    }
    if (!r.jumped) {
        logf("harness: WARNING -- she never left the ground; the jump half of this run is"
             " meaningless (wrong action bit, or no room to jump)");
    }
    if (r.truncated) {
        logf("harness: WARNING -- sample buffer full, the tail of this run was dropped");
    }
    double nominal = (double)r.fps;
    if (r.tickRate > 1.0f && fabs((double)r.tickRate - nominal) > nominal * 0.10) {
        logf("harness: WARNING -- configured %d fps but the run actually ticked at %.1f/s;"
             " the comparison is against the achieved rate, not the intended one",
             r.fps, (double)r.tickRate);
    }
    char myName[16];
    harnessSlotName(g_harnessSlot, r.fps, myName, sizeof(myName));
    logf("harness: [%s] run complete -- %d ticks at %.1f/s, %.1f total dist, "
         "ground peak %.1f/s, air peak %.1f/s", myName, r.n, (double)r.tickRate, totalDist,
         groundPeak, peak);
    logf("harness:   start (%.1f, %.1f) target heading %.3f rad%s", (double)r.startX,
         (double)r.startZ, (double)r.heading,
         r.headingSet ? "" : " (never sampled -- the stick never left centre)");
    double travelDir = atan2((double)r.s[r.n - 1].z - (double)r.s[0].z,
                             (double)r.s[r.n - 1].x - (double)r.s[0].x);
    logf("harness:   travelled %.3f rad from start, facing %.3f -> %.3f",
         travelDir, (double)r.s[0].facing, (double)r.s[r.n - 1].facing);
    // Did the commanded turns actually happen? If the heading write is not
    // reaching the movement code this is the line that says so, rather than the
    // run quietly measuring a straight line and calling it a turn.
    {
        float fmin = r.s[0].facing, fmax = r.s[0].facing;
        for (int i = 1; i < r.n; i++) {
            if (r.s[i].facing < fmin) {
                fmin = r.s[i].facing;
            }
            if (r.s[i].facing > fmax) {
                fmax = r.s[i].facing;
            }
        }
        float swept = fmax - fmin;
        float asked = 0.0f;
        for (int i = 0; i < g_scriptN; i++) {
            float d = g_script[i].dHeading;
            if (d < 0.0f) {
                d = -d;
            }
            if (d > asked) {
                asked = d;
            }
        }
        logf("harness:   facing swept %.3f rad, script asked for %.3f%s", (double)swept,
             (double)(asked * 2.0f),
             (swept < asked) ? "  *** SHE DID NOT TURN -- heading command not reaching"
                               " the movement code, every turn result is void ***"
                             : "");
    }

    // Tick regularity. A run with a stall in it is not comparable with a clean
    // one however close the totals land, and the totals alone will not show it.
    double dtMin = 1e9, dtMax = 0.0, dtSum = 0.0, dtSum2 = 0.0;
    for (int i = 1; i < r.n; i++) {
        double dt = (double)r.s[i].ms - (double)r.s[i - 1].ms;
        if (dt < dtMin) {
            dtMin = dt;
        }
        if (dt > dtMax) {
            dtMax = dt;
        }
        dtSum += dt;
        dtSum2 += dt * dt;
    }
    int nd = r.n - 1;
    double dtMean = nd > 0 ? dtSum / nd : 0.0;
    double dtSd = (nd > 1) ? sqrt(fabs(dtSum2 / nd - dtMean * dtMean)) : 0.0;
    logf("harness:   tick interval %.2f ms mean, %.2f-%.2f, sd %.2f%s", dtMean, dtMin, dtMax,
         dtSd, (dtMax > dtMean * 3.0 && dtMax > 20.0) ? "   <- STALLED, run is suspect" : "");

    // What the run actually exercised. "We tested it and it was fine" is worth
    // nothing if the script never reached the code, and every fix in this patch
    // has a condition under which it does nothing at all.
    float b0Max = 0.0f, launchMax = 0.0f, hsMax = 0.0f;
    int airTicks = 0;
    uint8_t subSeen[256];
    memset(subSeen, 0, sizeof(subSeen));
    for (int i = 0; i < r.n; i++) {
        if (fabs((double)r.s[i].b0) > (double)b0Max) {
            b0Max = (float)fabs((double)r.s[i].b0);
        }
        if (r.s[i].launch > launchMax) {
            launchMax = r.s[i].launch;
        }
        if (r.s[i].hs > hsMax) {
            hsMax = r.s[i].hs;
        }
        if (r.s[i].st == 3) {
            airTicks++;
        }
        subSeen[r.s[i].sub] = 1;
    }
    char subs[96];
    size_t sn = 0;
    for (int i = 0; i < 256 && sn + 5 < sizeof(subs); i++) {
        if (subSeen[i]) {
            sn += (size_t)snprintf(subs + sn, sizeof(subs) - sn, "%s%02X", sn ? "," : "", i);
        }
    }
    logf("harness:   coverage: peak per-tick speed %.3f, %d airborne ticks, sub-states {%s}",
         (double)hsMax, airTicks, subs);
    logf("harness:   coverage: launch velocity peaked at %.2f (%s)", (double)launchMax,
         launchMax > 5.0f ? "running jump -- the fast variant was reached"
                          : (launchMax > 0.1f ? "STANDING jump only -- the running variant"
                                                " was never selected"
                                              : "no jump recorded"));
    if (b0Max < 0.01f) {
        logf("harness:   coverage: pl00+0xB0 stayed at 0, so this run was entirely on flat"
             " ground -- FixSlopeTerm and the takeoff slope term were NOT exercised."
             " Repeat on a hill to test those.");
    } else {
        logf("harness:   coverage: pl00+0xB0 reached %.3f, so the slope terms were"
             " exercised", (double)b0Max);
    }
    logf("harness:   jump rise %.1f, airborne %.0f ms, air distance %.1f (%.1f/s)",
         rise, (airEndMs >= 0.0 ? airEndMs - airStartMs : 0.0), airDist,
         (airEndMs > airStartMs) ? airDist * 1000.0 / (airEndMs - airStartMs) : 0.0);

    // condense to the record that outlives the process
    HarnessSummary sum;
    memset(&sum, 0, sizeof(sum));
    sum.used = true;
    sum.stock = g_cfg.passthrough;
    sum.fps = r.fps;
    sum.tickRate = r.tickRate;
    sum.heading = r.heading;
    sum.startX = r.startX;
    sum.startZ = r.startZ;
    sum.jumped = r.jumped;
    sum.totalDist = (float)totalDist;
    sum.groundPeak = (float)groundPeak;
    sum.airPeak = (float)peak;
    sum.rise = (float)rise;
    sum.airMs = (float)(airEndMs >= 0.0 ? airEndMs - airStartMs : 0.0);
    sum.airDist = (float)airDist;
    sum.travelDir = (float)travelDir;
    sum.moveEff = (float)moveEff;
    sum.gridMs = (float)g_scriptTotalMs / (float)HARNESS_GRID;
    for (int g = 0; g < HARNESS_GRID; g++) {
        double h = 0.0;
        sum.dist[g] = (float)harnessDistAt(r, (double)(g + 1) * (double)sum.gridMs, &h);
        sum.height[g] = (float)h;
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(sum.stamp, sizeof(sum.stamp), "%04u-%02u-%02u_%02u:%02u:%02u", st.wYear,
             st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    g_hsum[g_harnessSlot] = sum;
    harnessSave();

    // the full per-tick trace, so a run can be taken apart offline instead of
    // only compared against another run through the summary
    {
        char tpath[MAX_PATH];
        if (g_cfg.passthrough) {
            snprintf(tpath, sizeof(tpath), "%sokami_harness_stock.csv", g_baseDir);
        } else {
            snprintf(tpath, sizeof(tpath), "%sokami_harness_%dfps.csv", g_baseDir, r.fps);
        }
        // Do not overwrite the last trace at this rate. Two runs in a row is
        // the documented procedure for the noise floor, and losing the first
        // one to the second is exactly what happened on the first real session.
        char prev[MAX_PATH];
        snprintf(prev, sizeof(prev), "%.*s.prev.csv", (int)(strlen(tpath) - 4), tpath);
        remove(prev);
        rename(tpath, prev);
        FILE* tf = fopen(tpath, "w");
        if (tf) {
            fprintf(tf, "# %s  %d fps nominal, %.1f/s achieved, heading %.4f,"
                        " moveEff %.3f%s\n", sum.stamp, r.fps, (double)r.tickRate,
                    (double)r.heading, moveEff, blocked ? " BLOCKED" : "");
            fprintf(tf, "tick,ms,x,y,z,hspeed,vy,b0,launch,facing,ofsx,ofsy,ofsz,animrate,state,sub\n");
            for (int i = 0; i < r.n; i++) {
                const HarnessSample& q = r.s[i];
                fprintf(tf,
                        "%d,%.2f,%.3f,%.3f,%.3f,%.5f,%.5f,%.5f,%.3f,%.4f,"
                        "%.5f,%.5f,%.5f,%.5f,%02X,%02X\n",
                        i, (double)q.ms, (double)q.x, (double)q.y, (double)q.z,
                        (double)q.hs, (double)q.vy, (double)q.b0, (double)q.launch,
                        (double)q.facing, (double)q.ofsX, (double)q.ofsY, (double)q.ofsZ,
                        (double)q.animRate, q.st, q.sub);
            }
            fclose(tf);
            logf("harness:   per-tick trace written to %s (%d rows)",
                 g_cfg.passthrough ? "okami_harness_stock.csv" : tpath, r.n);
        }
    }

    // the same rate run twice: this is the noise floor, and nothing smaller
    // than it is a result
    const HarnessSummary& pv = g_hprevSum[g_harnessSlot];
    if (pv.used) {
        double spread = (pv.totalDist > 0.5)
                            ? fabs((double)sum.totalDist - (double)pv.totalDist) * 100.0 /
                                  (double)pv.totalDist
                            : 0.0;
        logf("harness: repeatability at [%s] -- %.1f (%s) then %.1f, spread %.1f%%."
             " Treat any cross-rate delta below this as noise.",
             myName, (double)pv.totalDist, pv.stamp, (double)sum.totalDist, spread);
    } else {
        logf("harness: no repeat run at [%s] yet -- press the key twice in the same mode"
             " to establish the noise floor before trusting a cross-rate delta", myName);
    }

    // compare against every other rate on record, including runs loaded from
    // disk -- an earlier session, or an earlier build
    for (int other = 0; other < 4; other++) {
        if (other == g_harnessSlot || !g_hsum[other].used) {
            continue;
        }
        const HarnessSummary& b = g_hsum[other];
        char bName[16];
        harnessSlotName(other, b.fps, bName, sizeof(bName));
        logf("harness: ==== [%s] %s vs [%s] %s ====", bName, b.stamp, myName, sum.stamp);
        if (b.stock != sum.stock) {
            logf("harness:   (this is the comparison that matters: one side is the"
                 " unpatched game)");
        }
        if (b.tickRate > 1.0f &&
            fabs((double)b.tickRate - (double)b.fps) > (double)b.fps * 0.10) {
            logf("harness:   WARNING the [%s] baseline actually ticked at %.1f/s",
                 bName, (double)b.tickRate);
        }
        double dh = fabs((double)b.heading - (double)sum.heading);
        if (dh > 3.14159) {
            dh = 6.28318 - dh;
        }
        if (dh > 0.20) {
            logf("harness:   WARNING target heading differed by %.2f rad between these"
                 " runs -- same stick, different camera, so she was asked to run in a"
                 " different direction. Airborne acceleration is scaled by how well the"
                 " facing matches it, so this comparison is confounded.", dh);
        }
        double dx0 = (double)b.startX - (double)sum.startX;
        double dz0 = (double)b.startZ - (double)sum.startZ;
        double dstart = sqrt(dx0 * dx0 + dz0 * dz0);
        if (dstart > 30.0) {
            logf("harness:   WARNING runs started %.0f units apart; different ground means"
                 " different slope terms", dstart);
        }
        if (!b.jumped || !sum.jumped) {
            logf("harness:   WARNING one of these runs never left the ground");
        }
        if (b.moveEff < 0.70f || sum.moveEff < 0.70f) {
            logf("harness:   *** one of these runs was BLOCKED ([%s] %.0f%%, [%s] %.0f%%) --"
                 " every distance below is meaningless ***", bName, (double)b.moveEff * 100.0,
                 myName, (double)sum.moveEff * 100.0);
        }
        double dTravel = fabs((double)b.travelDir - (double)sum.travelDir);
        if (dTravel > 3.14159) {
            dTravel = 6.28318 - dTravel;
        }
        if (dTravel > 0.25) {
            logf("harness:   *** these runs travelled in DIFFERENT DIRECTIONS (%.2f rad"
                 " apart) ***", dTravel);
            logf("harness:       The script drives the stick, but the direction she turns"
                 " towards comes from main+B6B134, which the pad task may compute before"
                 " the injected stick is written. Same distance in different directions"
                 " is not the same experiment -- re-run both with the camera untouched"
                 " and from the same spot.");
        }
        if (b.gridMs > 0.1f && fabs((double)b.gridMs - (double)sum.gridMs) > 1.0) {
            logf("harness:   *** these two runs used DIFFERENT SCRIPTS (%.0f ms vs %.0f ms"
                 " total) -- the columns line up but they are not the same experiment ***",
                 (double)b.gridMs * HARNESS_GRID, (double)sum.gridMs * HARNESS_GRID);
        }
        logf("harness:    t(ms)  dist%-5s dist%-5s  delta   height%-5s height%-5s",
             bName, myName, bName, myName);
        for (int g = 0; g < HARNESS_GRID; g++) {
            double db = (double)b.dist[g];
            double dr = (double)sum.dist[g];
            double delta = (db > 0.5) ? (dr - db) * 100.0 / db : 0.0;
            logf("harness:   %6u  %8.1f  %8.1f  %+6.1f%%  %9.1f %9.1f",
                 (unsigned)((g + 1) * (double)sum.gridMs), db, dr, delta,
                 (double)b.height[g], (double)sum.height[g]);
        }
        double pct = (b.totalDist > 0.5)
                         ? ((double)sum.totalDist - (double)b.totalDist) * 100.0 /
                               (double)b.totalDist
                         : 0.0;
        logf("harness:   TOTAL   %8.1f  %8.1f  %+6.1f%%   <- 0%% means the two rates match"
             " (at %.1f/s vs %.1f/s actual)",
             (double)b.totalDist, (double)sum.totalDist, pct, (double)b.tickRate,
             (double)sum.tickRate);
        logf("harness:   jump    rise %.1f vs %.1f, air %.0f ms vs %.0f ms,"
             " air dist %.1f vs %.1f",
             (double)b.rise, (double)sum.rise, (double)b.airMs, (double)sum.airMs,
             (double)b.airDist, (double)sum.airDist);
        if (b.moveEff < 0.70f || sum.moveEff < 0.70f) {
            snprintf(g_harnessOverlay, sizeof(g_harnessOverlay),
                     "HARNESS BLOCKED (%.0f%% travelled) -- MOVE TO OPEN GROUND",
                     (double)(sum.moveEff < b.moveEff ? sum.moveEff : b.moveEff) * 100.0);
            break;
        }
        snprintf(g_harnessOverlay, sizeof(g_harnessOverlay), "HARNESS %s vs %s: %+.1f%%",
                 bName, myName, pct);
    }
}

// ---------------------------------------------------------------------------
// Jump measurement
//
// "Can I clear this wall" is a question about how far she rises, so measure
// exactly that: from the sample where the vertical velocity turns positive to
// the one where it turns negative again. That definition also covers the wall
// jump, whose impulse lands part-way through a fall. The launch velocity is
// reported back out of the rise (v0 = sqrt(2 * g * rise)) rather than sampled
// directly, because the sampler can only ever catch it a few milliseconds
// late, by which point gravity has already eaten into it.
// ---------------------------------------------------------------------------

static volatile LONG g_lastJumpRise = 0;  // units x 10, for the overlay

// The wind-up is the window in which holding the button charges the launch
// accumulator: pl00+0xE3C counts it down and pl00+0xE14 grows while it lasts.
// Recording how long it really ran, and how far the accumulator actually got,
// is the only way to tell a window that is too short from a charge rate that
// is too low -- the launch velocity alone cannot separate them.
static double g_windupMs = 0.0;    // duration of the last wind-up
static float g_windupPeak = 0.0f;  // the accumulator's value at its end

static void trackWindup(uint16_t timer, float launch) {
    static bool winding = false;
    static LONGLONG start = 0;
    static float peak = 0.0f;
    if (timer > 0) {
        if (!winding) {
            winding = true;
            start = qpc();
            peak = launch;
        } else if (launch > peak) {
            peak = launch;
        }
    } else if (winding) {
        winding = false;
        g_windupMs = (double)(qpc() - start) * 1000.0 / (double)g_qpcFreq;
        g_windupPeak = peak;
    }
}

// Tracing a jump
//
// Three sessions of static analysis produced two confident fixes that changed
// nothing measurable, because I was reading the ground movement target while
// every `peak=` in the log was tagged `@03` -- airborne. The way out of that is
// not another hypothesis, it is a measurement that distinguishes them.
//
// So the trace records both sides at once: the world-space distance actually
// covered since the previous sample, and the velocity fields that are supposed
// to explain it. If `world` matches `E48 * ticks_per_second`, the overspeed is
// in the speed field and the target is the place to look. If it does not,
// something else is moving her and no amount of work on the target will help.
static void trackJump(float y, float vy, const uint8_t st[2]) {
    static bool airborne = false;
    static float baseY = 0.0f;
    static float peakY = 0.0f;
    static float prevVy = 0.0f;
    static float peakVy = 0.0f;
    static int traced = 0;
    static LONGLONG launchAt = 0;
    static uint8_t launchState[2] = {0, 0};
    // horizontal speed at take-off, so a jump that feels wrong can be
    // attributed to the arc rather than to how fast she was already moving
    static float launchSpeed = 0.0f;
    // previous sample's world position, for the trace's ground-truth speed
    static float traceX = 0.0f, traceZ = 0.0f;
    static LONGLONG traceAt = 0;
    if (!airborne) {
        if (prevVy <= 0.0f && vy > 0.5f) {
            airborne = true;
            baseY = y;
            peakY = y;
            peakVy = vy;
            traced = 0;
            launchAt = qpc();
            launchState[0] = st[0];
            launchState[1] = st[1];
            launchSpeed = g_plVel[0];
            traceX = g_plPos[0];
            traceZ = g_plPos[2];
            traceAt = qpc();
        }
    } else {
        if (y > peakY) {
            peakY = y;
        }
        if (vy > peakVy) {
            peakVy = vy;
        }
        // the per-sample climb: enough to recover the real per-tick gravity in
        // each mode and to see any stretch where it is suppressed
        if (g_cfg.jumpTrace && traced < 80) {
            traced++;
            int hz = g_fps60 ? (g_fpsImmsFast ? 120 : 60) : 30;
            double dx = (double)g_plPos[0] - (double)traceX;
            double dz = (double)g_plPos[2] - (double)traceZ;
            double dt = (double)(qpc() - traceAt) / (double)g_qpcFreq;
            double world = (dt > 1e-6) ? sqrt(dx * dx + dz * dz) / dt : 0.0;
            logf("  jtrace %2d y %+8.2f vy %6.3f | world %7.1f/s | E48 %6.3f (%6.1f/s) "
                 "E4C %6.3f E50 %6.3f E58 %6.3f E5C %6.3f | b0 %5.3f sub %02X flags %08X",
                 traced, (double)(y - baseY), (double)vy, world,
                 (double)g_plVel[0], (double)g_plVel[0] * hz,
                 (double)g_plVel[1], (double)g_plVel[2],
                 (double)g_plVel[4], (double)g_plVel[5],
                 (double)g_plB0, g_plSub, g_plFlags);
            traceX = g_plPos[0];
            traceZ = g_plPos[2];
            traceAt = qpc();
        }
        if (vy <= 0.0f) {
            airborne = false;
            double rise = (double)peakY - (double)baseY;
            double climbMs = (double)(qpc() - launchAt) * 1000.0 / (double)g_qpcFreq;
            // a room change moves her hundreds of units in one sample
            if (rise > 0.5 && rise < 500.0) {
                InterlockedExchange(&g_lastJumpRise, (LONG)(rise * 10.0));
                // vy at launch and the time spent climbing separate a weaker
                // launch from a stronger gravity: both would shorten the rise
                // vy at launch and the time spent climbing separate a weaker
                // launch from a stronger gravity: both shorten the rise. "want"
                // is the rise that launch velocity should give against the
                // engine's own gravity, so rise/want below 1 means the flight
                // is losing height that the launch had paid for.
                double want = (double)peakVy * (double)peakVy / (2.0 * (double)kGravityPerTick);
                // the horizontal speed field is in units per tick, so the
                // real-world figure needs the tick rate this mode runs at
                // (under VariableDt the frame clock's measured rate)
                const double dtNow = g_frameClock.dtSec;
                int hz = g_fps60 ? (g_cfg.variableDt && dtNow > 0.0 ? (int)(1.0 / dtNow + 0.5)
                                    : g_fpsImmsFast ? 120 : 60)
                                 : 30;
                // the fingerprint, not one flag: this is the line that gets
                // compared across modes, so it has to say for itself which
                // state it was measured in
                char fp[64];
                fixFingerprint(fp, sizeof(fp));
                logf("jump: rise %.1f (want %.1f) vy %.2f climb %.0f ms | hs %.3f/tick "
                     "(%.0f/s) | windup %.0f ms -> %.2f | state %02X/%02X fps=%d %s",
                     rise, want, (double)peakVy, climbMs,
                     (double)launchSpeed, (double)launchSpeed * hz,
                     g_windupMs, (double)g_windupPeak,
                     launchState[0], launchState[1], hz, fp);
            }
        }
    }
    prevVy = vy;
}

// ---------------------------------------------------------------------------
// On-screen overlay (a small topmost layered window over the game)
//
// The game runs borderless, so a click-through topmost window is enough to
// show which mode and which experimental gate set is active without having
// to read the log. GDI only: it never touches the swap chain.
// ---------------------------------------------------------------------------

static HWND g_overlayWnd = nullptr;
static SRWLOCK g_overlayLock = SRWLOCK_INIT;
static char g_overlayText[640] = "";
// up to three lines: the status; while one is up, the loading screen's rates
// (the tracer build puts its step and instruction there instead), otherwise
// the integer family's check; and the day/night clock's
static const int kOverlayH = 86;
static const int kOverlayWarnH = 26;  // one more line for the red NOT INSTALLED one
static char g_installProblems[240] = "";  // noteInstallProblems
static const int kOverlayW = 1200;  // ~100 characters: the whole loading line fits
static const int kNoticeW = 760, kNoticeH = 40;  // a notice's window (the width if unmeasured)
static HWND g_gameWnd = nullptr;
// horizontal player speed over the last second, for the overlay: an objective
// readout of whether an experimental gate set has slowed gameplay down
static volatile LONG g_liveSpeed = 0;

// Rolling tick and present rate, updated about once a second.
//
// Without this on screen there is no way to tell a 120 fps run from a 120 fps
// run that only achieved 95 because something else was loading -- and the two
// produce completely different numbers from an identical script. The status
// line has carried these for a while, but only every five seconds and only in
// the log, which is no use while deciding whether the run you just did counts.
static volatile LONG g_liveTicks = 0;    // ticks per second x10
static volatile LONG g_livePresents = 0;  // presents per second x10

static BOOL CALLBACK findGameWnd(HWND h, LPARAM) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) {
        return TRUE;
    }
    RECT r;
    if (!GetWindowRect(h, &r) || (r.right - r.left) < 320 || (r.bottom - r.top) < 240) {
        return TRUE;
    }
    g_gameWnd = h;
    return FALSE;
}

static void setOverlayText(const char* text) {
    AcquireSRWLockExclusive(&g_overlayLock);
    snprintf(g_overlayText, sizeof(g_overlayText), "%s", text);
    ReleaseSRWLockExclusive(&g_overlayLock);
    if (g_overlayWnd) {
        InvalidateRect(g_overlayWnd, nullptr, TRUE);
    }
}

// A notice for a few seconds (the frame rate after F9, a failed install),
// shown by the same window when the status overlay is off: then the window is
// only up while a notice is. With the overlay on, notices go to the log only:
// the status line already carries the mode and the red NOT INSTALLED line.
static char g_noticeText[200] = "";
static volatile LONG g_noticeSerial = 0;  // bumped per notice, so the window refits its text
static volatile LONGLONG g_noticeUntilMs = 0;
static volatile LONG g_noticeDeferMs = 0;  // a start-up notice's length, timed from the window
static bool g_noticeWarn = false;

// `deferred`: the notice's time starts when the game window is first found
// (the start-up notice is raised before the game has a window)
static void showNotice(const char* text, int ms, bool warn = false, bool deferred = false) {
    AcquireSRWLockExclusive(&g_overlayLock);
    snprintf(g_noticeText, sizeof(g_noticeText), "%s", text);
    g_noticeWarn = warn;
    ReleaseSRWLockExclusive(&g_overlayLock);
    InterlockedIncrement(&g_noticeSerial);
    if (deferred) {
        InterlockedExchange(&g_noticeDeferMs, ms);
    } else {
        InterlockedExchange(&g_noticeDeferMs, 0);
        InterlockedExchange64(&g_noticeUntilMs, (LONGLONG)GetTickCount64() + ms);
    }
    logf("notice: %s", text);
    if (g_overlayWnd) {
        InvalidateRect(g_overlayWnd, nullptr, TRUE);
    }
}

static bool noticeActive() {
    return !g_cfg.overlay &&
           (g_noticeDeferMs > 0 || (LONGLONG)GetTickCount64() < g_noticeUntilMs);
}

static HFONT overlayFont() {
    return CreateFontA(22, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FF_DONTCARE,
                       "Consolas");
}

// the notice's window fits its text; a fixed width cut the install warning off
static int noticeWidth() {
    char text[sizeof(g_noticeText)];
    AcquireSRWLockShared(&g_overlayLock);
    snprintf(text, sizeof(text), "%s", g_noticeText);
    ReleaseSRWLockShared(&g_overlayLock);
    int w = kNoticeW;
    HDC dc = GetDC(g_overlayWnd);
    if (dc) {
        HFONT font = overlayFont();
        HGDIOBJ old = SelectObject(dc, font);
        SIZE sz;
        if (GetTextExtentPoint32A(dc, text, (int)strlen(text), &sz)) {
            w = sz.cx + 24;  // the 10 px the text is drawn in by, and a margin
        }
        SelectObject(dc, old);
        DeleteObject(font);
        ReleaseDC(g_overlayWnd, dc);
    }
    return w;
}

static LRESULT CALLBACK overlayProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HBRUSH bg = CreateSolidBrush(RGB(8, 8, 8));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);
        HFONT font = overlayFont();
        HGDIOBJ oldFont = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 210, 70));
        char text[sizeof(g_overlayText)];
        bool warn = false;
        AcquireSRWLockShared(&g_overlayLock);
        if (!g_cfg.overlay) {
            snprintf(text, sizeof(text), "%s", g_noticeText);
            warn = g_noticeWarn;
        } else {
            memcpy(text, g_overlayText, sizeof(text));
        }
        ReleaseSRWLockShared(&g_overlayLock);
        text[sizeof(text) - 1] = 0;
        RECT tr = rc;
        tr.left += 10;
        const char* nl = strchr(text, '\n');
        if (!g_cfg.overlay) {
            SetTextColor(dc, warn ? RGB(255, 80, 80) : RGB(255, 210, 70));
            DrawTextA(dc, text, -1, &tr, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        } else if (nl && !strncmp(text, "!! ", 3)) {
            // the NOT INSTALLED line in red, the rest as usual below it
            tr.top += 4;
            SetTextColor(dc, RGB(255, 80, 80));
            DrawTextA(dc, text, (int)(nl - text), &tr, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
            SetTextColor(dc, RGB(255, 210, 70));
            tr.top += kOverlayWarnH;
            DrawTextA(dc, nl + 1, -1, &tr, DT_LEFT | DT_NOPREFIX);
        } else if (nl) {
            tr.top += 4;
            DrawTextA(dc, text, -1, &tr, DT_LEFT | DT_NOPREFIX);
        } else {
            DrawTextA(dc, text, -1, &tr, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        }
        SelectObject(dc, oldFont);
        DeleteObject(font);
        EndPaint(h, &ps);
        return 0;
    }
    if (msg == WM_DESTROY) {
        g_overlayWnd = nullptr;
        return 0;
    }
    return DefWindowProcA(h, msg, wp, lp);
}

static DWORD WINAPI overlayThread(LPVOID) {
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = overlayProc;
    wc.hInstance = g_ourInstance;
    wc.hCursor = LoadCursorA(nullptr, (LPCSTR)IDC_ARROW);
    wc.lpszClassName = "OkamiHackfixOverlay";
    if (!RegisterClassExA(&wc)) {
        logf("overlay: RegisterClass failed (%lu)", GetLastError());
        return 0;
    }
    g_overlayWnd = CreateWindowExA(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, "okami hackfix", WS_POPUP, 40, 40, kOverlayW, kOverlayH, nullptr, nullptr,
        g_ourInstance, nullptr);
    if (!g_overlayWnd) {
        logf("overlay: CreateWindow failed (%lu)", GetLastError());
        return 0;
    }
    SetLayeredWindowAttributes(g_overlayWnd, 0, 205, LWA_ALPHA);
    if (g_cfg.overlay) {
        ShowWindow(g_overlayWnd, SW_SHOWNA);
    }
    logf("overlay: window created%s", g_cfg.overlay ? "" : " (notices only)");
    int reposition = 0;
    bool shown = g_cfg.overlay;
    LONG shownSerial = 0;
    for (;;) {
        MSG m;
        while (PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
        if (!g_cfg.overlay) {
            // notices only: up while one lasts, placed over the game window
            bool want = noticeActive();
            LONG serial = g_noticeSerial;
            if (want && (!shown || serial != shownSerial)) {
                g_gameWnd = nullptr;
                EnumWindows(findGameWnd, 0);
                RECT r;
                if (g_gameWnd && GetWindowRect(g_gameWnd, &r)) {
                    LONG defer = InterlockedExchange(&g_noticeDeferMs, 0);
                    if (defer > 0) {
                        InterlockedExchange64(&g_noticeUntilMs,
                                              (LONGLONG)GetTickCount64() + defer);
                    }
                    SetWindowPos(g_overlayWnd, HWND_TOPMOST, r.left + 40, r.top + 40,
                                 noticeWidth(), kNoticeH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    InvalidateRect(g_overlayWnd, nullptr, TRUE);
                    shown = true;
                    shownSerial = serial;
                }
            } else if (!want && shown) {
                ShowWindow(g_overlayWnd, SW_HIDE);
                shown = false;
            }
            Sleep(50);
            continue;
        }
        if (--reposition <= 0) {
            reposition = 20;  // ~1 s
            g_gameWnd = nullptr;
            EnumWindows(findGameWnd, 0);
            RECT r;
            if (g_gameWnd && GetWindowRect(g_gameWnd, &r)) {
                int h = kOverlayH + (g_installProblems[0] ? kOverlayWarnH : 0);
                SetWindowPos(g_overlayWnd, HWND_TOPMOST, r.left + 40, r.top + 40, kOverlayW, h,
                             SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
        Sleep(50);
    }
}

// label for gate set n (1-based) from GateSetNames, or "set n"
static const char* gateSetLabel(int n, char* buf, size_t bufLen) {
    const char* p = g_cfg.gateSetNames;
    for (int i = 1; i < n && *p; i++) {
        const char* bar = strchr(p, '|');
        if (!bar) {
            p = "";
            break;
        }
        p = bar + 1;
    }
    if (n <= 0 || !*p) {
        // an unnamed set still needs a label; "set %d" had no argument here
        if (n > 0) {
            snprintf(buf, bufLen, "set %d", n);
        } else {
            snprintf(buf, bufLen, "off");
        }
        return buf;
    }
    const char* bar = strchr(p, '|');
    size_t len = bar ? (size_t)(bar - p) : strlen(p);
    if (len >= bufLen) {
        len = bufLen - 1;
    }
    memcpy(buf, p, len);
    buf[len] = 0;
    return buf;
}

// ---------------------------------------------------------------------------
// Loading-screen field watch
//
// cCockLoading (vtable main+6AFF88) animates two things the eye reads as speed:
//   +0x6C  the sign's phase: +0.3 per update, wrapped into +-pi by 13F2E0; the
//          draw scales the sign by 1 + 0.1 sin(phase), one pulse per 2pi/0.3
//          updates, 0.70 s at the stock 30 Hz (phase_steps.h, main+4003AF)
//   +0x70  the dot count: +1 when the frame counter's % 10 gate fires, back to 0
//          after 8, one dot per 10 stock ticks, 0.33 s (frame_clocks.h, 4003E0)
// Slot 3 of the vtable, its update (main+400370), is the only pointer to that
// function in the image, so pointing it at a wrapper sees every live instance
// without touching code. The wrapper runs the original, then times both fields
// in real seconds. The overlay shows them on a second line while a loading
// screen is up, and the log gets one line per screen. Installed in every mode,
// Passthrough included, so the stock run is measured the same way.
// ---------------------------------------------------------------------------

static const uint32_t kLoadingVtableSlotRva = 0x6AFFA0;  // vtable 6AFF88, slot 3
static const uint32_t kLoadingUpdateRva = 0x400370;
static const double kStockDotSecs = 10.0 / 30.0;
static const double kStockSignSecs = 6.283185307179586 / 0.3 / 30.0;

typedef void (*LoadingUpdateFn)(void*);
static LoadingUpdateFn g_loadingUpdateOrig = nullptr;

struct LoadingWatch {
    LONGLONG startedAt, lastSeen;  // qpc; lastSeen 0 = no screen up
    uint32_t updates;
    float phase;
    int dots;
    LONGLONG dotAt, wrapAt;  // qpc of the last dot and the last sign wrap, 0 = none yet
    uint32_t dotFc;          // the frame counter at the last dot
    double dotSum, wrapSum, dotTicks;
    int dotN, wrapN;
    const void* obj;     // the screen's object (its first update's this)
    const void* caller;  // where that update was called from
    uint32_t states;     // the +68 states seen, one bit each (0..31)
    int objects;         // other objects updated during the same screen
    LONG fast0, skipped0;  // g_fastLoadFrames and g_fastLoadSkipped at its first update
};
static LoadingWatch g_lw = {};
static SRWLOCK g_lwLock = SRWLOCK_INIT;

// One update's fields at time `now` (qpc) and frame counter `fc`; `caller`
// is the update's return address, when known.
static void loadingSample(const uint8_t* p, LONGLONG now, uint32_t fc,
                          const void* caller = nullptr) {
    float phase = *(const volatile float*)(p + 0x6C);
    int dots = *(const volatile int*)(p + 0x70);
    const uint32_t state = *(const volatile uint32_t*)(p + 0x68);
    AcquireSRWLockExclusive(&g_lwLock);
    LoadingWatch& w = g_lw;
    if (!w.lastSeen) {
        w = LoadingWatch{};  // a new screen: nothing to time against yet
        w.startedAt = now;
        w.obj = p;
        w.caller = caller;
        w.fast0 = g_fastLoadFrames;
        w.skipped0 = g_fastLoadSkipped;
    } else {
        if (p != w.obj) {
            w.objects++;
        }
        // any change of the count is one firing of the gate, 7 -> 0 included;
        // the first one only starts the clock
        if (dots != w.dots) {
            if (w.dotAt) {
                w.dotSum += (double)(now - w.dotAt) / (double)g_qpcFreq;
                w.dotTicks += (double)(uint32_t)(fc - w.dotFc);
                w.dotN++;
            }
            w.dotAt = now;
            w.dotFc = fc;
        }
        // the phase only ever goes up, so going down is the wrap: one pulse
        if (phase < w.phase - 1.0f) {
            if (w.wrapAt) {
                w.wrapSum += (double)(now - w.wrapAt) / (double)g_qpcFreq;
                w.wrapN++;
            }
            w.wrapAt = now;
        }
    }
    w.phase = phase;
    w.dots = dots;
    w.states |= 1u << (state & 31);
    w.lastSeen = now;
    w.updates++;
    ReleaseSRWLockExclusive(&g_lwLock);
}

// While fast loading makes frames faster than the rate, the screen's update
// (its sign, its fade, its paws: all a step per update) runs once per slot,
// on the slot's cadence, and the frames between draw it as it is.
static LONGLONG g_loadingUpdatedAt = 0;  // qpc of the last update run fast, 0 = none

// The paws (the "dots", +70) step once per 10 stock ticks: H(10,0) at
// 4003E0 reads 0 on the first tick of such a stock tick, and world_anims.h's
// count at 40059A takes the step on that tick only. Once a slot, an update
// would meet that one tick of the fast frames by chance, so while they run
// the hook keeps the count: update k is tick k of a clock at the rate, from
// the frame clock's S and phase when they started, and the count steps where
// that clock's stock tick starts on 0 mod 10, back to 0 after 7 as 4003D0
// does (the qword store: the count and +74). Only with the frame clock in,
// and in the states with paws (0 and 1, 400370 -> 4003D0; the boot's, 4, has
// none); the loading screen's game, which uses +74, never runs fast.
struct FastPaws {
    bool on;
    uint32_t s0, r0, n, k;  // S and the tick within its stock tick at the start; ticks per step
    int paws;
};
static FastPaws g_fastPaws = {};

// The count after update k (then k + 1), and whether 4003D0's wrap ran
// (its qword store of 0 at +70 clears +74 as well).
static int fastPawsNext(FastPaws& f, bool* wrapped) {
    const uint32_t t = f.r0 + f.k++;
    *wrapped = false;
    if (t % f.n == 0 && (f.s0 + t / f.n) % 10 == 0 && ++f.paws > 7) {
        f.paws = 0;
        *wrapped = true;
    }
    return f.paws;
}

static void loadingUpdateHook(void* self) {
    const void* caller = __builtin_return_address(0);
    uint8_t* p = (uint8_t*)self;
    // Under VariableDt every frame's steps already follow the frame clock (s30
    // of that frame, the paws on its pulses), fast frames included, so the
    // update runs on every frame. Held to one a slot, its steps would be the
    // fast frames' few-ms shares, and the paws' pulse ticks would be met only
    // by chance: the screen would all but stand still.
    if (g_fastLoadNow && !g_cfg.variableDt) {
        if (!slotDue(g_loadingUpdatedAt, qpc(), fastLoadSlot())) {
            return;
        }
        const uint32_t* slots = (const uint32_t*)g_fcPage;
        const uint32_t state = *(const volatile uint32_t*)(p + 0x68);
        if (!g_fastPaws.on && state <= 1 && g_fcHooked && slots && g_fcs.sN &&
            g_eng.frameCounter) {
            const uint32_t fc = *(volatile uint32_t*)g_eng.frameCounter;
            g_fastPaws = {true, slots[0], (fc - g_fcs.sFc0) % g_fcs.sN, g_fcs.sN, 0,
                          *(volatile int*)(p + 0x70)};
        }
        g_loadingUpdateOrig(self);
        if (g_fastPaws.on) {
            bool wrapped;
            const int paws = fastPawsNext(g_fastPaws, &wrapped);
            if (wrapped) {
                *(volatile uint64_t*)(p + 0x70) = 0;
            }
            *(volatile int*)(p + 0x70) = paws;
        }
    } else {
        g_loadingUpdatedAt = 0;
        g_fastPaws.on = false;
        g_loadingUpdateOrig(self);
    }
    loadingSample(p, qpc(), g_eng.frameCounter ? *(volatile uint32_t*)g_eng.frameCounter : 0,
                  caller);
}

static void installLoadingWatch() {
    uint8_t* main = g_eng.main;
    if (!main) {
        return;
    }
    uint64_t* slot = (uint64_t*)(main + kLoadingVtableSlotRva);
    if (*slot != (uint64_t)(main + kLoadingUpdateRva)) {
        logf("loading watch: vtable slot main+%X does not hold main+%X in this build, not "
             "installed", kLoadingVtableSlotRva, kLoadingUpdateRva);
        return;
    }
    g_loadingUpdateOrig = (LoadingUpdateFn)(main + kLoadingUpdateRva);
    // one aligned 8-byte store: a thread reading the slot sees the old or the new
    // pointer, both of which run the update
    uint64_t hook = (uint64_t)&loadingUpdateHook;
    if (!writeProtected(slot, &hook, sizeof(hook))) {
        logf("loading watch: the vtable slot could not be written, not installed");
        return;
    }
    logf("loading watch: cCockLoading's update wrapped at vtable main+%X (stock: a dot every "
         "%.3f s, a sign pulse every %.3f s)", kLoadingVtableSlotRva, kStockDotSecs,
         kStockSignSecs);
}

// "0.33 s (stock 0.33) OK", or how far off, from a sum of n intervals
static void loadingRate(char* out, size_t n, double sum, int count, double stock) {
    if (count <= 0) {
        snprintf(out, n, "-- (stock %.2f)", stock);
        return;
    }
    double mean = sum / count;
    double r = stock / mean;  // > 1: faster than stock
    if (r > 1.1) {
        snprintf(out, n, "%.2f s (stock %.2f) %.1fx FAST", mean, stock, r);
    } else if (r < 0.9) {
        snprintf(out, n, "%.2f s (stock %.2f) %.1fx SLOW", mean, stock, 1.0 / r);
    } else {
        snprintf(out, n, "%.2f s (stock %.2f) OK", mean, stock);
    }
}

// The overlay's second line while a screen is up; false when none is.
static bool loadingOverlayLine(char* out, size_t n) {
    if (!g_loadingUpdateOrig) {
        return false;
    }
    AcquireSRWLockShared(&g_lwLock);
    LoadingWatch w = g_lw;
    ReleaseSRWLockShared(&g_lwLock);
    if (!w.lastSeen || qpc() - w.lastSeen > g_qpcFreq / 2) {
        return false;
    }
    char dot[64], sign[64];
    loadingRate(dot, sizeof(dot), w.dotSum, w.dotN, kStockDotSecs);
    loadingRate(sign, sizeof(sign), w.wrapSum, w.wrapN, kStockSignSecs);
    snprintf(out, n, "LOADING  dot every %s | sign pulse %s", dot, sign);
    return true;
}

static void appendLoadingLine(char* line, size_t n) {
    char second[200];
    // a loading screen while one is up, otherwise the integer family's check
    if (loadingOverlayLine(second, sizeof(second)) ||
        menuOverlayLine(second, sizeof(second)) ||
        (!g_cfg.passthrough && integerOverlayLine(second, sizeof(second)))) {
        size_t u = strlen(line);
        snprintf(line + u, n - u, "\n%s", second);
    }
    // then the day/night clock's time and rate
    if (!g_cfg.passthrough && dayOverlayLine(second, sizeof(second))) {
        size_t u = strlen(line);
        snprintf(line + u, n - u, "\n%s", second);
    }
}

// From the watcher loop: once a screen has been gone for half a second, log
// what it measured and start over.
static void pollLoadingWatch(LONGLONG now) {
    if (!g_loadingUpdateOrig) {
        return;
    }
    AcquireSRWLockExclusive(&g_lwLock);
    LoadingWatch w = g_lw;
    bool ended = w.lastSeen && now - w.lastSeen > g_qpcFreq / 2;
    if (ended) {
        g_lw.lastSeen = 0;
    }
    ReleaseSRWLockExclusive(&g_lwLock);
    if (!ended) {
        return;
    }
    double secs = (double)(w.lastSeen - w.startedAt) / (double)g_qpcFreq;
    char dot[64], sign[64];
    loadingRate(dot, sizeof(dot), w.dotSum, w.dotN, kStockDotSecs);
    loadingRate(sign, sizeof(sign), w.wrapSum, w.wrapN, kStockSignSecs);
    const char* steps = g_cfg.passthrough        ? "none (PASSTHROUGH)"
                        : !g_phasePool.patched   ? "not installed"
                        : g_phaseFixMuted        ? "MUTED"
                                                 : "on";
    // which object, updated from where, through which states (main+RVA when
    // inside main.dll)
    char who[128];
    const uintptr_t mb = (uintptr_t)g_eng.main, o = (uintptr_t)w.obj, c = (uintptr_t)w.caller;
    const uintptr_t span = mb ? nearImageSpan(g_eng.main) : 0;
    snprintf(who, sizeof(who), "%s%llX from %s%llX, states 0x%X%s",
             o - mb < span ? "main+" : "0x", (unsigned long long)(o - mb < span ? o - mb : o),
             c - mb < span ? "main+" : "0x", (unsigned long long)(c - mb < span ? c - mb : c),
             w.states, w.objects ? " (and other objects)" : "");
    // fast loading's frames during the screen (an area change's, at 60 and 120)
    char fast[96];
    const LONG fastN = g_fastLoadFrames - w.fast0, skippedN = g_fastLoadSkipped - w.skipped0;
    if (fastN > 0) {
        snprintf(fast, sizeof(fast), "fast: %ld frames, %ld shown", (long)fastN,
                 (long)(fastN - skippedN));
    } else {
        snprintf(fast, sizeof(fast), "fast: %s", g_fastLoad ? "not this screen" : "off");
    }
    logf("loading screen: %.1f s, %u updates (%.1f/s) | dot every %s over %d, %.1f ticks "
         "each | sign pulse %s over %d | fps=%d clocks=/%u steps=%s | %s | object %s",
         secs, w.updates, secs > 0 ? w.updates / secs : 0.0, dot, w.dotN,
         w.dotN ? w.dotTicks / w.dotN : 0.0, sign, w.wrapN,
         g_fps60 ? (g_fpsImmsFast ? 120 : 60) : 30,
         g_fcHooked && g_fcs.sN ? (unsigned)g_fcs.sN : 1u, steps, fast, who);
}

// Offline self-test, driven by tools/verify_loading_watch.py without the game.
// Installs the watch on a mapped main.dll (the slot check and the write), then
// plays loadingSample a loading screen on a synthetic clock: the sign stepped
// and wrapped as 400370 does, with the step phase_steps.h leaves it, and the
// dots advanced by 4003D0's `% 10` gate on whatever frame_clocks.h gives its
// read -- the counter itself, or H(10,0) from the real frameClockStep. The
// watch must measure stock in stock and fixed runs and 4x in the unfixed 120.
// report.txt: one line per case, then the poll's reset.
extern "C" __declspec(dllexport) int OkamiLoadingWatchSelfTest(const char* mainPath,
                                                               const char* outDir) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    g_eng.main = (uint8_t*)m;
    installLoadingWatch();
    uint64_t* slot = m ? (uint64_t*)((uint8_t*)m + kLoadingVtableSlotRva) : nullptr;
    bool installed = slot && *slot == (uint64_t)&loadingUpdateHook &&
                     (uint8_t*)g_loadingUpdateOrig == (uint8_t*)m + kLoadingUpdateRva;
    fprintf(rep, "install %s\n", installed ? "ok" : "FAIL");
    int fails = installed ? 0 : 1;
    int dotSlot = -1;  // the counter the dots' read is given
    for (int i = 0; i < kFcReads; i++) {
        if (kFrameClockReads[i].rva == 0x4003E0) {
            dotSlot = kFrameClockReads[i].slot;
        }
    }
    if (dotSlot < 0) {
        fprintf(rep, "FAIL the dots' read 4003E0 is not in frame_clocks.h\n");
        fclose(rep);
        return 1;
    }
    // the dots' step itself, `inc dword [rbx+70]` at 40059A, is world_anims.h's
    // count (kind 7): in the fixed runs it is taken only on the ticks with
    // fc & (n - 1) == 0, after the read's gate
    bool pawCount = false;
    for (const WorldSite& s : kWorldSites) {
        pawCount |= s.site == 0x40059A && s.kind == 7;
    }
    fprintf(rep, "the dots' step 40059A: %s\n",
            pawCount ? "world_anims.h's count, on fc & (n - 1) == 0" : "not paced");
    g_qpcFreq = 10000000;
    struct Case {
        const char* name;
        uint32_t fps, n;  // n: ticks per stock tick
        bool fixed;
    };
    const Case cases[] = {
        {"stock30", 30, 1, false},
        {"unfixed120", 120, 4, false},
        {"fixed120", 120, 4, true},
        {"fixed60", 60, 2, true},
    };
    alignas(16) uint8_t obj[0x400];
    LONGLONG t = 0;
    for (const Case& c : cases) {
        memset(obj, 0, sizeof(obj));
        g_lw = LoadingWatch{};
        g_fcs = FrameClockState{};
        uint32_t slots[kFcSlotCount] = {};
        float phase = 0.0f;
        int dots = 0;
        uint32_t fc = 1000;
        const float step = c.fixed ? 0.3f / (float)c.n : 0.3f;
        for (uint32_t k = 0; k < c.fps * 12; k++) {  // 12 s of screen
            fc++;
            frameClockStep(fc, c.fixed ? c.n : 0u, c.fixed ? c.fps / 60u : 0u,
                           c.fixed ? 60u : c.fps, !c.fixed && c.fps == 30, slots);
            if (slots[dotSlot] % 10 == 0 && (!c.fixed || !pawCount || (fc & (c.n - 1)) == 0) &&
                ++dots > 7) {
                dots = 0;
            }
            phase += step;
            if (phase > 3.14159265f) {
                phase -= 6.28318531f;
            }
            memcpy(obj + 0x6C, &phase, 4);
            memcpy(obj + 0x70, &dots, 4);
            t = 1 + (LONGLONG)k * g_qpcFreq / c.fps;
            loadingSample(obj, t, fc);
        }
        LoadingWatch w = g_lw;
        double dot = w.dotN ? w.dotSum / w.dotN : 0.0;
        double sign = w.wrapN ? w.wrapSum / w.wrapN : 0.0;
        double speed = c.fixed ? 1.0 : (double)c.n;  // how much faster than stock
        double wantDot = kStockDotSecs / speed, wantSign = kStockSignSecs / speed;
        char vDot[64], vSign[64];
        loadingRate(vDot, sizeof(vDot), w.dotSum, w.dotN, kStockDotSecs);
        loadingRate(vSign, sizeof(vSign), w.wrapSum, w.wrapN, kStockSignSecs);
        const char* verdict = speed > 1.0 ? "4.0x FAST" : "OK";
        bool ok = w.dotN >= 20 && w.wrapN >= 10 && fabs(dot / wantDot - 1.0) < 0.01 &&
                  fabs(sign / wantSign - 1.0) < 0.01 && strstr(vDot, verdict) &&
                  strstr(vSign, verdict);
        fails += !ok;
        fprintf(rep, "%s %s dot=%.4f want=%.4f n=%d [%s] sign=%.4f want=%.4f n=%d [%s]\n",
                ok ? "ok  " : "FAIL", c.name, dot, wantDot, w.dotN, vDot, sign, wantSign,
                w.wrapN, vSign);
    }
    // half a second after the last update the screen counts as closed
    pollLoadingWatch(t + g_qpcFreq / 4);
    bool keptOpen = g_lw.lastSeen != 0;
    pollLoadingWatch(t + g_qpcFreq);
    bool closed = g_lw.lastSeen == 0;
    loadingSample(obj, t + 2 * g_qpcFreq, 0);
    bool fresh = g_lw.updates == 1 && g_lw.dotN == 0 && g_lw.wrapN == 0;
    bool pollOk = keptOpen && closed && fresh;
    fails += !pollOk;
    fprintf(rep, "%s poll: open at 0.25 s %d, closed at 1 s %d, next screen starts clean %d\n",
            pollOk ? "ok  " : "FAIL", keptOpen, closed, fresh);
    fprintf(rep, "%s\n", fails ? "FAIL" : "PASS");
    fclose(rep);
    return fails ? 1 : 0;
}

// Offline self-test of fast loading, driven by tools/verify_fast_load.py
// without the game. On a mapped main.dll (nothing of it runs):
//   * the install: its byte checks pass and it takes the four addresses;
//   * fastLoadFrame over every combination of what it tests (the ask, the
//     rate, the shim, open, done, bit 15, bit 18), with the flag words'
//     other bits all clear and all set;
//   * slotDue: frames every 1 ms let one through per slot, on the slots'
//     cadence; frames slower than the slot all go through;
//   * the paw clock against the screen's own step at the rate: the real
//     frameClockStep's H(10,0) (4003E0's read) taken on fc & (n - 1) == 0 as
//     world_anims.h's count at 40059A takes it, at 120 and at 60, after a
//     rebase on every counter value mod 10n, started on every tick of the
//     first 10n. That step must come every 10n ticks (S's stock ticks start
//     where F1's gates count), and the paw clock must give its count on
//     every tick after its start.
// mode 0: as built; 1: the paw clock started without its phase (r0 = 0),
// which must fail. report.txt: one line per check, then PASS or FAIL.
extern "C" __declspec(dllexport) int OkamiFastLoadSelfTest(const char* mainPath,
                                                           const char* outDir, int mode) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    g_eng.main = (uint8_t*)m;
    g_cfg.fastLoading = true;
    if (m) {
        installFastLoad();
    }
    const bool installed = m && g_loadOpen == g_eng.main + kLoadOpenRva &&
                           g_loadDone == g_eng.main + kLoadDoneRva &&
                           (const uint8_t*)g_areaChange == g_eng.main + kAreaChangeRva &&
                           (const uint8_t*)g_loadGame == g_eng.main + kLoadGameRva &&
                           (const uint8_t*)g_loadKind == g_eng.main + kLoadKindRva &&
                           g_fastLoad == 1;
    fprintf(rep, "%s install: open main+%X, done main+%X, area change main+%X bit 15, the "
            "boot's main+%X bit 4, the screen's game main+%X bit 18\n",
            installed ? "ok  " : "FAIL", kLoadOpenRva, kLoadDoneRva, kAreaChangeRva,
            kLoadKindRva, kLoadGameRva);
    if (!installed) {
        fprintf(rep, "FAIL\n");
        fclose(rep);
        return 1;
    }
    int fails = 0;

    // fastLoadFrame's truth table, in the mapped image's own bytes
    volatile uint8_t* open = (volatile uint8_t*)g_loadOpen;
    volatile uint8_t* done = (volatile uint8_t*)g_loadDone;
    volatile LONG* area = (volatile LONG*)g_areaChange;
    volatile LONG* game = (volatile LONG*)g_loadGame;
    volatile LONG* kind = (volatile LONG*)g_loadKind;
    DWORD oldProt;
    bool writable = VirtualProtect((void*)open, 2, PAGE_READWRITE, &oldProt) &&
                    VirtualProtect((void*)area, 4, PAGE_READWRITE, &oldProt) &&
                    VirtualProtect((void*)game, 4, PAGE_READWRITE, &oldProt) &&
                    VirtualProtect((void*)kind, 4, PAGE_READWRITE, &oldProt);
    int combos = 0, wrong = 0;
    for (int others = 0; writable && others < 2; others++) {
        for (int bits = 0; bits < 256; bits++) {
            const bool ask = bits & 1, rate = bits & 2, shim = bits & 4, op = bits & 8,
                       dn = bits & 16, b15 = bits & 32, b18 = bits & 64, boot = bits & 128;
            InterlockedExchange(&g_fastLoad, ask ? 1 : 0);
            g_fps60 = rate ? 1 : 0;
            g_presentPatched = shim ? 1 : 0;
            *open = op ? 1 : 0;
            *done = dn ? 1 : 0;
            const LONG rest = others ? -1L : 0L;
            *area = b15 ? (rest | (1L << 15)) : (rest & ~(1L << 15));
            *game = b18 ? (rest | (1L << 18)) : (rest & ~(1L << 18));
            *kind = boot ? (rest | (1L << 4)) : (rest & ~(1L << 4));
            const bool want = ask && rate && shim && op && !dn && (b15 || boot) && !b18;
            const bool got = fastLoadFrame();
            wrong += got != want || (g_fastLoadNow != 0) != want;
            combos++;
        }
    }
    *open = 0;
    *done = 0;
    InterlockedExchange(&g_fastLoadNow, 0);
    const bool tableOk = writable && combos == 512 && !wrong;
    fails += !tableOk;
    fprintf(rep, "%s fastLoadFrame: %d combinations of the ask, the rate, the shim, open, done, "
            "bit 15, bit 18 and the boot's bit 4 (the flag words' other bits clear, then set): "
            "%d wrong\n", tableOk ? "ok  " : "FAIL", combos, wrong);

    // slotDue's cadence: a 120 Hz slot on a 10 MHz clock
    {
        const LONGLONG slot = 10000000 / 120;
        LONGLONG at = 0, prev = 0;
        int through = 0;
        LONGLONG gapMin = 1LL << 62, gapMax = 0;
        for (LONGLONG t = 1; t <= 10000000; t += 10000) {  // a frame every 1 ms for 1 s
            if (slotDue(at, t, slot)) {
                if (prev) {
                    gapMin = t - prev < gapMin ? t - prev : gapMin;
                    gapMax = t - prev > gapMax ? t - prev : gapMax;
                }
                prev = t;
                through++;
            }
        }
        LONGLONG at2 = 0;
        int slowThrough = 0;
        for (LONGLONG t = 1; t <= 10000000; t += 200000) {  // a frame every 20 ms
            slowThrough += slotDue(at2, t, slot);
        }
        const bool ok = (through == 120 || through == 121) && gapMin >= 70000 &&
                        gapMax <= 90000 && slowThrough == 50;
        fails += !ok;
        fprintf(rep, "%s slotDue: frames every 1 ms, %d of 1000 through in 1 s, %.0f to %.0f us "
                "apart; frames every 20 ms, %d of 50 through\n", ok ? "ok  " : "FAIL", through,
                gapMin / 10.0, gapMax / 10.0, slowThrough);
    }

    // the paw clock
    int pawSlot = -1;
    for (int i = 0; i < kFcReads; i++) {
        if (kFrameClockReads[i].rva == 0x4003E0) {
            pawSlot = kFrameClockReads[i].slot;
        }
    }
    bool pawCount = false;
    for (const WorldSite& s : kWorldSites) {
        pawCount |= s.site == 0x40059A && s.kind == 7;
    }
    if (pawSlot < 0 || !pawCount) {
        fails++;
        fprintf(rep, "FAIL the paws' read 4003E0 (frame_clocks.h) or step 40059A (world_anims.h) "
                "is missing\n");
    } else {
        struct PawCase {
            uint32_t fps, n;
        };
        const PawCase cases[] = {{120, 4}, {60, 2}};
        static const int kLen = 10 * 4 * 30;  // 30 paw steps at 120
        static int before[kLen], after[kLen];
        static uint32_t sAt[kLen], rAt[kLen];
        int runs = 0, cadenceBad = 0, starts = 0, clockBad = 0;
        for (const PawCase& c : cases) {
            const int len = 10 * (int)c.n * 30;
            for (uint32_t rebase = 1000; rebase < 1000 + 10 * c.n; rebase++) {
                g_fcs = FrameClockState{};
                uint32_t slots[kFcSlotCount] = {};
                frameClockStep(rebase - 1, 0, 0, c.fps, false, slots);  // the fix off: no n
                int paws = 0, steps = 0, lastStep = -1;
                bool cadence = true;
                for (int i = 0; i < len; i++) {
                    const uint32_t fc = rebase + (uint32_t)i;
                    frameClockStep(fc, c.n, c.fps / 60u, 60u, false, slots);
                    sAt[i] = slots[0];
                    rAt[i] = (fc - g_fcs.sFc0) % g_fcs.sN;
                    before[i] = paws;
                    if (slots[pawSlot] % 10 == 0 && (fc & (c.n - 1)) == 0 && ++paws > 7) {
                        paws = 0;
                    }
                    after[i] = paws;
                    if (paws != before[i]) {
                        cadence &= lastStep < 0 || i - lastStep == 10 * (int)c.n;
                        lastStep = i;
                        steps++;
                    }
                }
                cadence &= steps >= 29;
                cadenceBad += !cadence;
                runs++;
                for (int s = 0; s < 10 * (int)c.n; s++) {
                    FastPaws f = {true, sAt[s], mode == 1 ? 0u : rAt[s], c.n, 0, before[s]};
                    for (int i = s; i < len; i++) {
                        bool wrapped;
                        if (fastPawsNext(f, &wrapped) != after[i] ||
                            wrapped != (after[i] == 0 && before[i] == 7)) {
                            clockBad++;
                            break;
                        }
                    }
                    starts++;
                }
            }
        }
        const bool cadenceOk = !cadenceBad, clockOk = !clockBad;
        fails += !cadenceOk + !clockOk;
        fprintf(rep, "%s the paws at the rate: %d runs (120 and 60, a rebase on every counter "
                "value mod 10n), a step every 10n ticks in %d\n", cadenceOk ? "ok  " : "FAIL",
                runs, runs - cadenceBad);
        fprintf(rep, "%s the paw clock: %d starts (every tick of the first 10n), the screen's "
                "count on every tick after in %d%s\n", clockOk ? "ok  " : "FAIL", starts,
                starts - clockBad, mode == 1 ? " (started without its phase)" : "");
    }
    fprintf(rep, "%s\n", fails ? "FAIL" : "PASS");
    fclose(rep);
    return fails ? 1 : 0;
}

// Offline self-test of NativeResolution, driven by
// tools/verify_native_resolution.py without the game. On a mapped main.dll
// (nothing of it runs; its table is zero until main.dll's initializer runs,
// so the test writes the shipped ten first):
//   * nativeSizeFor over displays from 1280x720 to 7680x4320, 16:10 and
//     ultrawide ones too;
//   * the install for a 5120x2880 display: index 9 becomes 5120x2880, the
//     other nine stay; with WindowControl built (its guard the epoch, a value
//     from INT_MIN up, as in the game) and at index 9 it asks for index 9
//     again (+28 = 9, +20 = 1), not while it is being built (-1) or before
//     (0); for a 3840x2160 display it changes nothing;
//   * the label: the ten labels built as the game's message data has them
//     (digits 000D + d, the space 0000, x 0048, p 0040, then A301 8001) behind
//     a message object at [main+79BEF8]; the poll must write "5120 x 2880px"
//     over 0x2D2 with its A301 8001 kept, leave the other nine alone, and leave
//     0x2D2 alone when a label is not "W x Hpx".
// mode 0: as built; 1: the label read with the shipped text expected, which
// must fail. report.txt: one line per check, then PASS or FAIL.
extern "C" __declspec(dllexport) int OkamiNativeResolutionSelfTest(const char* mainPath,
                                                                   const char* outDir,
                                                                   int mode) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    g_eng.main = (uint8_t*)m;
    if (!m) {
        fprintf(rep, "FAIL main.dll not mapped\nFAIL\n");
        fclose(rep);
        return 1;
    }
    int fails = 0;
    // the size for each display
    struct SizeCase {
        int32_t W, H, w, h;
    };
    const SizeCase sizes[] = {
        {1280, 720, 1280, 720},     {1920, 1080, 1920, 1080}, {2560, 1440, 2560, 1440},
        {3840, 2160, 3840, 2160},   {5120, 2880, 5120, 2880}, {6016, 3384, 6016, 3384},
        {7680, 4320, 7680, 4320},   {2560, 1600, 2560, 1440}, {3840, 2400, 3840, 2160},
        {5120, 3200, 5120, 2880},   {3440, 1440, 2560, 1440}, {5120, 2160, 3840, 2160},
        {7680, 2160, 3840, 2160},   {5000, 2813, 4992, 2808}, {4000, 4000, 4000, 2250},
    };
    int sizeBad = 0;
    for (const SizeCase& c : sizes) {
        int32_t w, h;
        nativeSizeFor(c.W, c.H, &w, &h);
        if (w != c.w || h != c.h || w * 9 != h * 16) {
            sizeBad++;
            fprintf(rep, "     %dx%d -> %dx%d, want %dx%d\n", c.W, c.H, w, h, c.w, c.h);
        }
    }
    fails += sizeBad != 0;
    fprintf(rep, "%s nativeSizeFor: %d displays, %d wrong\n", sizeBad ? "FAIL" : "ok  ",
            (int)(sizeof(sizes) / sizeof(sizes[0])), sizeBad);

    // the install, on the mapped image's own table and WindowControl
    uint8_t* mm = (uint8_t*)m;
    int32_t* table = (int32_t*)(mm + kResTableRva);
    LONG* guard = (LONG*)(mm + kWindowControlGuardRva);
    uint8_t* wc = mm + kWindowControlRva;
    uint8_t** msgObj = (uint8_t**)(mm + kMessagesRva);
    DWORD oldProt;
    const bool writable = VirtualProtect(table, 80, PAGE_READWRITE, &oldProt) &&
                          VirtualProtect(guard, 4, PAGE_READWRITE, &oldProt) &&
                          VirtualProtect(wc, 0x40, PAGE_READWRITE, &oldProt) &&
                          VirtualProtect(msgObj, 8, PAGE_READWRITE, &oldProt);
    auto stockTable = [&]() {
        for (int i = 0; i < 10; i++) {
            table[2 * i] = kResTableStock[i][0];
            table[2 * i + 1] = kResTableStock[i][1];
        }
    };
    auto othersStock = [&]() {
        bool ok = true;
        for (int i = 0; i < 9; i++) {
            ok &= table[2 * i] == kResTableStock[i][0] && table[2 * i + 1] == kResTableStock[i][1];
        }
        return ok;
    };
    bool installOk = writable;
    if (writable) {
        const bool codeOk = nativeResolutionCodeOk(mm);
        // a 4K display: nothing changes
        stockTable();
        g_nativeRes[0] = g_nativeRes[1] = 0;
        *guard = 0;
        const bool k4 = !installNativeResolutionFor(3840, 2160) && table[18] == 3840 &&
                        table[19] == 2160 && othersStock() && !g_nativeRes[0];
        // a 5K display, WindowControl not built yet: index 9 only, no request
        stockTable();
        memset(wc, 0, 0x40);
        const bool k5 = installNativeResolutionFor(5120, 2880) && table[18] == 5120 &&
                        table[19] == 2880 && othersStock() && g_nativeRes[0] == 5120 &&
                        g_nativeRes[1] == 2880 && wc[0x20] == 0;
        // being built (-1) at index 9: not asked
        stockTable();
        memset(wc, 0, 0x40);
        *guard = -1;
        *(int32_t*)(wc + 0xC) = 9;
        const bool building = installNativeResolutionFor(5120, 2880) && wc[0x20] == 0;
        // built (the guard as the running game had it) and at index 9: asked again
        stockTable();
        memset(wc, 0, 0x40);
        *guard = (LONG)0x80000008;
        *(int32_t*)(wc + 0xC) = 9;
        const bool again = installNativeResolutionFor(5120, 2880) && wc[0x20] == 1 &&
                           *(int32_t*)(wc + 0x28) == 9;
        // built at another index: not asked
        stockTable();
        memset(wc, 0, 0x40);
        *(int32_t*)(wc + 0xC) = 8;
        const bool notAgain = installNativeResolutionFor(5120, 2880) && wc[0x20] == 0;
        // a changed table is left alone
        stockTable();
        table[2] = 1;
        const bool changed = !installNativeResolutionFor(5120, 2880) && table[18] == 3840;
        installOk = codeOk && k4 && k5 && building && again && notAgain && changed;
        fprintf(rep, "%s install: code %d, 4K display untouched %d, 5K display index 9 only %d, "
                "not asked while being built %d, asked again when built at 9 %d, not at 8 %d, "
                "a changed table left alone %d\n",
                installOk ? "ok  " : "FAIL", codeOk, k4, k5, building, again, notAgain, changed);
    } else {
        fprintf(rep, "FAIL install: the mapped image's table is not writable\n");
    }
    fails += !installOk;

    // the label, on message data built as the game's
    static uint8_t bank[0x2000 * 8 + 1024];
    static uint8_t* banks[1];
    auto glyphOf = [](char c) -> uint16_t {
        return c == ' ' ? 0x0000 : c == 'x' ? 0x0048 : c == 'p' ? 0x0040 : (uint16_t)(0x0D + c - '0');
    };
    auto buildLabels = [&](bool odd) {
        memset(bank, 0, sizeof(bank));
        uint32_t at = 0x2000 * 8;  // the messages after the entries
        for (int i = 0; i < 10; i++) {
            char t[32];
            snprintf(t, sizeof(t), "%d x %dpx", kResTableStock[i][0], kResTableStock[i][1]);
            const uint32_t id = kResLabelMsg + i;
            *(uint32_t*)(bank + 4 + 8 * id) = at;
            uint16_t* g = (uint16_t*)(bank + at);
            int n = 0;
            for (const char* c = t; *c; c++) {
                g[n++] = glyphOf(*c);
            }
            if (odd && i == 2) {
                g[n++] = 0x0000;  // a label that is not "W x Hpx"
            }
            g[n++] = 0xA301;
            g[n++] = 0x8001;
            at += 2 * (n + 1);
        }
        banks[0] = bank;
        *msgObj = (uint8_t*)banks;
    };
    auto readLabel = [&](uint32_t id, char* out, size_t n, uint16_t* tail) {
        const uint16_t* g = (const uint16_t*)(bank + *(uint32_t*)(bank + 4 + 8 * id));
        size_t k = 0;
        for (; g[k] < 0x8000 && k + 1 < n; k++) {
            const uint16_t c = g[k];
            out[k] = c == 0x0000 ? ' ' : c == 0x0048 ? 'x' : c == 0x0040 ? 'p'
                   : (c >= 0x0D && c <= 0x16) ? (char)('0' + c - 0x0D) : '?';
        }
        out[k] = 0;
        tail[0] = g[k];
        tail[1] = g[k + 1];
    };
    bool labelOk = writable;
    if (writable) {
        g_nativeRes[0] = 5120;
        g_nativeRes[1] = 2880;
        buildLabels(false);
        for (int i = 0; i < 10; i++) {
            nativeLabelPoll();  // once a second: every 10th call
        }
        char top[32], other[32];
        uint16_t tail[2], tail8[2];
        readLabel(kResLabelMsg + 9, top, sizeof(top), tail);
        readLabel(kResLabelMsg + 8, other, sizeof(other), tail8);
        const char* want = mode == 1 ? "3840 x 2160px" : "5120 x 2880px";
        const bool written = !strcmp(top, want) && tail[0] == 0xA301 && tail[1] == 0x8001 &&
                             !strcmp(other, "2560 x 1440px") && tail8[0] == 0xA301;
        // and once more: already ours, left as it is
        for (int i = 0; i < 10; i++) {
            nativeLabelPoll();
        }
        char top2[32];
        uint16_t tail2[2];
        readLabel(kResLabelMsg + 9, top2, sizeof(top2), tail2);
        const bool kept = !strcmp(top2, top) && tail2[0] == 0xA301 && tail2[1] == 0x8001;
        // a label that is not "W x Hpx": 0x2D2 stays
        buildLabels(true);
        for (int i = 0; i < 10; i++) {
            nativeLabelPoll();
        }
        char top3[32];
        uint16_t tail3[2];
        readLabel(kResLabelMsg + 9, top3, sizeof(top3), tail3);
        const bool odd = !strcmp(top3, "3840 x 2160px");
        labelOk = written && kept && odd;
        fprintf(rep, "%s label: 0x2D2 reads \"%s\" (want \"%s\") with its A301 8001 %d, 0x2D1 "
                "untouched %d, the next poll leaves it %d, a label not \"W x Hpx\" leaves 0x2D2 "
                "\"%s\" %d\n", labelOk ? "ok  " : "FAIL", top, want,
                tail[0] == 0xA301 && tail[1] == 0x8001, !strcmp(other, "2560 x 1440px"), kept,
                top3, odd);
        *msgObj = nullptr;
    }
    fails += !labelOk;
    fprintf(rep, "%s\n", fails ? "FAIL" : "PASS");
    fclose(rep);
    return fails ? 1 : 0;
}

// What the ini asks for that did not go in: for the log, and for a red first
// line on the overlay (g_installProblems). On 2026-09-25 a whole session was
// played with seven families missing (no room for their caves), said only in
// the log and past the right edge of the overlay's one line.
static void noteInstallProblems() {
    char out[sizeof(g_installProblems)] = "";
    size_t u = 0;
    int n = 0;
    auto add = [&](bool missing, const char* name) {
        if (!missing) {
            return;
        }
        n++;
        if (u < sizeof(out)) {
            u += (size_t)snprintf(out + u, sizeof(out) - u, "%s%s", u ? ", " : "", name);
        }
    };
    auto missingState = [](const char* s) { return strcmp(s, "NOT INSTALLED") == 0; };
    const int timers = (int)(sizeof(kTimerSites) / sizeof(kTimerSites[0]));
    const int memTimers = (int)(sizeof(kMemTimerSites) / sizeof(kMemTimerSites[0]));
    const int leaTimers = (int)(sizeof(kLeaTimerSites) / sizeof(kLeaTimerSites[0]));
    if (!g_cfg.passthrough) {
        add((g_cfg.fixRunSpeed || g_cfg.fixJumpHeight) && !g_speedFixInstalled, "movement");
        add(g_cfg.fixActionTimers && g_timerPatched < timers, "action timers");
        add(g_cfg.fixActionTimers && g_memTimerPatched < memTimers, "memory timers");
        add(g_cfg.fixActionTimers && g_leaTimerPatched < leaTimers, "lea timers");
        add(g_cfg.fixFramePhases && !g_framePhasePatched, "frame phases");
        add(frameClockNeeded() && (!g_fcHooked || g_fcStranded), "frame clocks");
        add(g_cfg.fixModeConstants && !g_modeSelectsPatched, "mode constants");
        add(g_cfg.fixModeMultipliers && !g_modeMultPatched, "mode multipliers");
        add(g_cfg.fixPhaseSteps && !g_phasePool.patched, "phase steps");
        add(g_cfg.fixDecay && !g_decayPool.patched, "decay factors");
        add(!g_shadowOk, "shadow mode byte");
        add(g_cfg.playerContactShadow && !graphics::shadowInstalled, "player contact shadow");
        add(g_cfg.adaptiveBrushCurves && !graphics::brushInstalled, "adaptive brush curves");
        add(g_cfg.denserGrass && !graphics::grassInstalled, "denser grass");
        add(g_cfg.painterlyWater && !water::installed, "painterly water");
        add(g_cfg.swimRipples && !water::swimInstalled, "swim ripples");
        add(g_cfg.windGusts && !wind::installed, "wind gusts");
        add(g_cfg.smoothShores && !shore::installed, "smooth shores");
        add(g_cfg.driftingPetals && !petals::installed, "drifting petals");
        add(g_cfg.fixSoundPan && !audio::panInstalled, "sound panning");
        add(g_cfg.fixSoundPitch && !audio::pitchInstalled, "sound pitch");
        add(g_cfg.fixBgmFades && !audio::fadesInstalled, "bgm fades");
        add(g_cfg.sincResampler && !audio::resamplerInstalled, "sinc resampler");
        add(audio::musicWanted && !audio::musicInstalled, "custom music");
        add(audio::galleryWanted && !audio::galleryInstalled, "gallery music");
        add(g_cfg.audioBufferMs > 0 && !audio::bufferSet, "audio buffer");
        add(g_cfg.fixIntegerSkips && missingState(integerSkipState()), "integers");
        add(g_cfg.fixDayClock && missingState(dayClockState()), "day clock");
        add(g_cfg.fixMenuTransitions && missingState(menuTransitionState()), "menus");
        add(g_cfg.fixWorldAnims && missingState(worldAnimState()), "world anims");
        add(g_cfg.fixTaskWaits && missingState(taskWaitState()), "task waits");
        add(missingState(exactTriggerState()), "exact triggers");
        add((g_cfg.drawDistance != 1 || g_cfg.drawKeyVk || g_cfg.sceneControl) &&
                g_drawDistanceDone != drawDistanceSiteCount(),
            "draw distance");
        add((g_cfg.drawDistance != 1 || g_cfg.drawKeyVk || g_cfg.sceneControl) &&
                g_drawDistanceDone == drawDistanceSiteCount() && g_popDone != kPopSiteCount,
            "pop-in");
        add((g_cfg.drawDistance != 1 || g_cfg.drawKeyVk || g_cfg.sceneControl) && g_cfg.popInRoom &&
                g_popDone == kPopSiteCount && !g_popRoomDone,
            "pop-in room");
        add((g_cfg.drawDistance != 1 || g_cfg.drawKeyVk || g_cfg.sceneControl) &&
                g_cfg.sceneryAtScreenEdges && g_cfg.popInRoom &&
                g_popDone == kPopSiteCount && !g_popVt,
            "scenery at screen edges");
    }
    add(g_cfg.enemyWatch && !g_ewOn, "enemy watch");
    add(g_cfg.brushWatch && !g_bwReady, "brush watch");
    snprintf(g_installProblems, sizeof(g_installProblems), "%s", out);
    if (n) {
        logf("NOT INSTALLED (%d): %s -- the lines above say why; the overlay shows this in red",
             n, out);
    } else {
        logf("installs: everything the ini asks for went in");
    }
}

// The overlay's text, after a red NOT INSTALLED line when something is missing.
static void setOverlayWithProblems(const char* line) {
    if (!g_installProblems[0]) {
        setOverlayText(line);
        return;
    }
    char text[sizeof(g_overlayText)];
    snprintf(text, sizeof(text), "!! NOT INSTALLED: %s (see okami_hackfix.log)\n%s",
             g_installProblems, line);
    setOverlayText(text);
}

static void updateOverlay() {
    if (!g_cfg.overlay) {
        return;
    }
    char setBuf[64];
    char line[640];
    if (g_cfg.passthrough) {
        // Nothing below applies: there are no fixes to report the state of, and
        // showing "speed stock | jump stock" would read as a patched build with
        // everything muted, which is the one thing this must not be mistaken for.
        double tps0 = (double)g_liveTicks / 10.0;
#ifdef OKAMI_TRACER
        if (tracerOverlay(line, sizeof(line), tps0)) {
            setOverlayText(line);
            return;
        }
#endif
        size_t n0 = (size_t)snprintf(line, sizeof(line),
                                     "OKAMI PASSTHROUGH -- STOCK GAME, NO PATCHES"
                                     " | %.0f Hz tick", tps0);
        LONG pidx = g_harnessStepIdx;
        if (g_harnessActive && pidx >= 0 && pidx < g_scriptN) {
            snprintf(line + n0, sizeof(line) - n0, "  >>> HARNESS %d/%d %s %.1fs <<<",
                     (int)pidx + 1, g_scriptN, g_script[pidx].label,
                     (double)g_harnessMs / 1000.0);
        } else if (g_harnessOverlay[0]) {
            snprintf(line + n0, sizeof(line) - n0, "  [%s]", g_harnessOverlay);
        }
        appendLoadingLine(line, sizeof(line));
        setOverlayWithProblems(line);
        return;
    }
    const char* mode = g_fps60 ? (g_fpsImmsFast ? "120 fps" : "60 fps") : "30 fps (stock)";
    const char* speedMode = (g_playerScale && *g_playerScale < 0.99f) ? "REAL-TIME" : "stock";
    const char* jumpMode = (g_jumpScale && *g_jumpScale > 1.01f) ? "FIXED" : "stock";
    const char* timerMode = g_timerLogicalMask ? "FIXED" : "stock";
    // the steps' ticks per stock tick, as the clocks show theirs: /4 in play at
    // 120, /2 in the stock 60 Hz menus, /1 at 30 fps -- and at 60 fps in those
    // menus, where the shipped step is the right one
    char phaseBuf[16];
    snprintf(phaseBuf, sizeof(phaseBuf), "/%ld", (long)g_poolN);
    const char* phaseMode = g_phaseFixMuted ? "MUTED" : phaseBuf;
    // everything the timer key gates, and everything the phase key gates
    int timerSites = g_timerPatched + g_memTimerPatched + g_leaTimerPatched +
                     g_inputWindowOk + g_frameGateOk + g_framePhasePatched;
    int stepSites = g_phasePool.patched + g_decayPool.patched;
    double rise = (double)g_lastJumpRise / 10.0;
    if (g_setCount) {
        snprintf(line, sizeof(line),
                 "OKAMI %s | speed %s | jump %s %.1f | timers %s %d | steps %s %d | "
                 "walk %ld/s | set %d/%d: %s",
                 mode, speedMode, jumpMode, rise, timerMode, timerSites,
                 phaseMode, stepSites, (long)g_liveSpeed,
                 g_activeSet, g_setCount,
                 gateSetLabel(g_activeSet, setBuf, sizeof(setBuf)));
    } else {
        snprintf(line, sizeof(line),
                 "OKAMI %s | speed %s | jump %s %.1f | timers %s %d | steps %s %d | walk %ld/s",
                 mode, speedMode, jumpMode, rise, timerMode, timerSites,
                 phaseMode, stepSites, (long)g_liveSpeed);
    }
    // The achieved rate, because a run taken while the game was not keeping up
    // is not a measurement of the mode it was nominally in, and nothing else on
    // screen would have said so.
    {
        double tps = (double)g_liveTicks / 10.0;
        double pps = (double)g_livePresents / 10.0;
        int want = g_fps60 ? (g_fpsImmsFast ? 120 : 60) : 30;
        bool low = tps > 1.0 && tps < want * 0.92;
        size_t u0 = strlen(line);
        // the present hook is only installed in 60/120 mode, so pps is a real
        // zero at 30 fps rather than a stalled renderer -- say nothing instead
        if (pps > 0.5) {
            snprintf(line + u0, sizeof(line) - u0, " | %.0f Hz tick, %.0f present%s", tps, pps,
                     low ? " *** BELOW TARGET ***" : "");
        } else {
            snprintf(line + u0, sizeof(line) - u0, " | %.0f Hz tick%s", tps,
                     low ? " *** BELOW TARGET ***" : "");
        }
    }
    // The context the stock game would be in here, from the shadow mode byte:
    // what the animation slowdown has to follow (4x at 120 in gameplay, 2x in
    // the 60 Hz menus).
    if (g_shadowOn) {
        uint8_t sm = *g_shadowMode;
        size_t u1 = strlen(line);
        if (sm == 1 || sm == 2) {
            snprintf(line + u1, sizeof(line) - u1, " | stock %d Hz", sm == 1 ? 60 : 30);
        } else {
            snprintf(line + u1, sizeof(line) - u1, " | stock mode %u", (unsigned)sm);
        }
    }
    // the frame-counter clocks: their ticks per stock tick (1 = stock, as in
    // 30 fps mode or muted), or that the hook is missing
    if (g_cfg.fixFrameClocks && !g_cfg.passthrough) {
        size_t u2 = strlen(line);
        if (g_fcHooked) {
            snprintf(line + u2, sizeof(line) - u2, " | clocks /%u",
                     g_fcs.sN ? (unsigned)g_fcs.sN : 1u);
        } else {
            snprintf(line + u2, sizeof(line) - u2, " | CLOCKS NOT INSTALLED");
        }
    }
    if (g_cfg.fixMenuTransitions && !g_cfg.passthrough) {
        size_t u = strlen(line);
        snprintf(line + u, sizeof(line) - u, " | menus %s /%ld", menuTransitionState(),
                 (long)g_mtN);
    }
    if (g_cfg.fixWorldAnims && !g_cfg.passthrough) {
        size_t u = strlen(line);
        worldStatusTail(line + u, sizeof(line) - u);
    }
    if (g_cfg.fixIntegerSkips && !g_cfg.passthrough) {
        size_t u = strlen(line);
        snprintf(line + u, sizeof(line) - u, " | integers %s /%u", integerSkipState(),
                 g_isPool ? (unsigned)g_isPool[kIntegerSkipMaskOffset] + 1u : 1u);
    }
    // A play-tester may have the sound off, so a beep is not a signal: the
    // harness has to say what it is doing on screen or it says nothing.
    LONG idx = g_harnessStepIdx;
    size_t used = strlen(line);
    if (g_harnessActive && idx >= 0 && idx < g_scriptN) {
        snprintf(line + used, sizeof(line) - used, "  >>> HARNESS %d/%d %s %.1fs <<<",
                 (int)idx + 1, g_scriptN, g_script[idx].label,
                 (double)g_harnessMs / 1000.0);
    } else if (g_harnessOverlay[0]) {
        snprintf(line + used, sizeof(line) - used, "  [%s]", g_harnessOverlay);
    }
    appendLoadingLine(line, sizeof(line));
    setOverlayWithProblems(line);
}

#ifdef OKAMI_TRACER
#include "tracer_runtime.h"
#endif

// The overlay's window; it also carries the notices when the overlay is off.
static void startOverlayWindow() {
    HANDLE ot = CreateThread(nullptr, 0, overlayThread, nullptr, 0, nullptr);
    if (ot) {
        CloseHandle(ot);
    }
}

// The patch gave up before changing anything. The game then looks fine and
// just runs at 30, so the player is told on screen as well as in the log.
static void noticeGameUntouched(const char* why) {
    char note[200];
    snprintf(note, sizeof(note), "Okami HD high-FPS patch: %s, the game runs as shipped", why);
    showNotice(note, 12000, true, true);
    if (g_cfg.overlay) {
        setOverlayText(note);
    }
    startOverlayWindow();
}

// From the watcher, every pass: a line a minute while the patch paces, when a
// frame was late or the wake margin moved 0.1 ms or more since its last line.
// Release logs have no status lines; this is what a report of the game
// running slow needs (a PC that cannot hold the rate shows many restarts).
static void paceLog(LONGLONG now) {
    static LONGLONG since = 0;
    static LONG frames0 = 0, kept0 = 0, restarts0 = 0, stale0 = 0;
    static LONGLONG loggedMargin = 0;
    const LONG frames = g_presentCount, kept = g_paceKept, restarts = g_paceRestarts,
               stale = g_paceStale;
    const bool pacing = g_fps60 && g_presentPatched;
    if (pacing && since && now - since < 60 * g_qpcFreq) {
        return;
    }
    if (pacing && since) {
        const LONGLONG margin = g_wakeMarginTicks;
        const LONGLONG moved = margin > loggedMargin ? margin - loggedMargin : loggedMargin - margin;
        if (kept != kept0 || restarts != restarts0 || stale != stale0 ||
            moved >= g_qpcFreq / 10000) {
            logf("pacing: %ld frames in %.0f s at %ld Hz: %ld late within the tolerance, %ld grid "
                 "restarts after a late frame, %ld for a stale grid; wake margin %.2f ms",
                 (long)(frames - frames0), (double)(now - since) / (double)g_qpcFreq,
                 (long)g_targetHz, (long)(kept - kept0), (long)(restarts - restarts0),
                 (long)(stale - stale0), (double)margin * 1000.0 / (double)g_qpcFreq);
            loggedMargin = margin;
        }
    }
    // a new minute, or none while the patch does not pace (30 fps)
    since = pacing ? now : 0;
    frames0 = frames;
    kept0 = kept;
    restarts0 = restarts;
    stale0 = stale;
}

// From the watcher, every pass: a `frame work:` line a minute while the patch
// paces (paceFrame's WorkStats), with the draw distance in force when it is
// in. A window ends early when the rate changes or, with force, before the
// draw distance changes, so each setting gets lines of its own; a window cut
// short is logged if it ran 10 s.
static void workLog(LONGLONG now, bool force) {
    static LONGLONG since = 0;
    static LONG hz0 = 0;
    static int k0 = 1;
    const bool pacing = g_fps60 && g_presentPatched;
    const LONG hz = g_targetHz;
    const bool cut = since && (force || !pacing || hz != hz0);
    if (since && !cut && now - since < 60 * g_qpcFreq) {
        return;
    }
    WorkStats w;
    workTake(&w);
    const double secs = since ? (double)(now - since) / (double)g_qpcFreq : 0.0;
    if (since && w.n && (!cut || secs >= 10.0)) {
        const double slot = 1000.0 / (double)(hz0 > 0 ? hz0 : 60);
        char dd[48] = "";
        if (g_drawDistanceDone == drawDistanceSiteCount()) {
            char m[8];
            snprintf(dd, sizeof(dd), "; draw distance %s", drawModeName(k0, m, sizeof(m)));
        }
        char desc[768];
        workDescribe(w, slot, desc, sizeof(desc));
        logf("frame work: %lu frames in %.0f s at %ld Hz: %s%s", (unsigned long)w.n, secs,
             (long)hz0, desc, dd);
    }
    // the next window; none while the patch does not pace (at 30 fps the
    // engine's own wait is inside the frame)
    since = pacing ? now : 0;
    hz0 = hz;
    k0 = drawModeNow();
}

// From the watcher, on DrawDistanceKey: the next mode, 1 -> 2 -> ... -> 6
// -> auto -> 1. The stubs read it at every use, so it applies from the next
// frame; the spawners' radii from the watcher's next tick.
static void cycleDrawDistance() {
    if (!g_drawFactor || g_drawDistanceDone != drawDistanceSiteCount()) {
        showNotice("Okami HD: the draw distance is not in (see okami_hackfix.log)", 2500, true);
        return;
    }
    const LONGLONG now = qpc();
    workLog(now, true);  // the old factor's frame work, up to now
    const int cur = drawModeNow();
    const int next = cur == 0 ? 1 : cur >= 6 ? 0 : cur + 1;
    setDrawMode(next);
    workLog(now, true);  // starts the new mode's window
    char m[8];
    logf("draw distance -> %s (%s)", drawModeName(next, m, sizeof(m)), g_cfg.drawKeyName);
    fogLog(now, true);
    popInRequestLog();
    char note[96];
    snprintf(note, sizeof(note), "Okami HD: draw distance %s%s", m,
             next == 1 ? " (as shipped)" : next == 0 ? " (to the fog's end)" : "");
    showNotice(note, 2500);
    // remembered for the next launch, in okami_hackfix.ini only, as F9 does
    if (!g_cfg.iniLegacy && g_cfg.iniPath[0]) {
        char v[8];
        snprintf(v, sizeof(v), "%d", next);
        if (!WritePrivateProfileStringA("Main", "DrawDistance", v, g_cfg.iniPath)) {
            logf("draw distance: could not save DrawDistance=%s to %s (%lu)", v, g_cfg.iniPath,
                 GetLastError());
        }
    }
    if (g_cfg.beep) {
        MessageBeep(MB_OK);
    }
}

// The rate in force (30, 60 or 120), and F9's switch to another, without
// F9's notice, beep or save.
static int frameRateNow() {
    if (g_cfg.variableDt && g_fps60) {
        return (int)variableTargetHz();
    }
    return !g_fps60 ? 30 : (g_fast120 && g_fpsImmsOk) ? 120 : 60;
}

static void setFrameRate(int next, bool enableVariableDt = false) {
    const bool active = next != 30 || enableVariableDt;
    InterlockedExchange(&g_fast120, !g_cfg.variableDt && next == 120 ? 1 : 0);
    if (active != (g_fps60 != 0)) {
        InterlockedExchange(&g_fps60, active ? 1 : 0);
        applyFpsMode(true);
    }
    // the ladder follows g_fast120 in the watcher's same pass
}

#include "variable_consumers_runtime.h"
#include "camera_follow_runtime.h"
#include "exact_triggers_runtime.h"

// ---------------------------------------------------------------------------
// Scene control: in-game tests without a player (tools/scene.py)
// ---------------------------------------------------------------------------
//
// With [Scene] Control=1 (only in the test ini tools/scene.py writes, never in
// a player's), the watcher polls <game>\okami_scene\cmd.txt. tools/scene.py
// writes a batch there (as cmd.tmp, then a rename): a line `id <token>`, then
// one command a line. The watcher takes the file, runs the commands in order
// (some over time), and writes one result line each, `ok ...` or `error ...`,
// to done-<token>.txt. Input (keys, the mouse) is tools/scene.py's, through
// SendInput while the game is in front; what needs the game's own state is
// here:
//   dd K            the draw distance factor, 1..6
//   fps R           30, 60 or 120, as F9 (not saved)
//   wait MS         nothing for MS
//   work MS         the frames' work over MS (paceFrame's measure)
//   shot NAME [W] [NITS] [auto|sdr|pq|scrgb]
//                   the frame as a W-wide sRGB PNG (default 1280) in
//                   okami_scene\shots\NAME.png; HDR shown with NITS at white
//                   (default 203) and clipped above
//   fog             the area's fog: start, end, colour
//   pos             Amaterasu's position and state bytes (pl00 +E34/+E35)
//   state           the rate, the factor, the presents so far, the engine
//                   limiter's cap, where the patch waits, the worker yields
//   limiter stock|loose
//                   the engine's limiter at the rate, the patch's wait after
//                   Present (1.0.4), or FixEngineLimiter's (not saved)
//   workers stock|sleep
//                   the two spinning worker loops at the stock 10 us or
//                   FixWorkerSpin's 1000 us (not saved)
//   devscan [stock|cached]
//                   the engine's device scan: every scan lists, or
//                   FixDeviceScan's list; with the scans and listings so far
//   mmcss on|off    the patch's MMCSS registration of the frame thread, in or
//                   out (FixWakePriority's, live; not saved)
//   log TEXT        a `scene:` line in okami_hackfix.log
//
// A shot works while the patch hooks Present (60 and 120; at F9's 30 the
// shim is out). The frame thread copies the back buffer into a staging
// texture in the shim, reads it back on a later frame without waiting
// (D3D11_MAP_FLAG_DO_NOT_WAIT), and a worker thread converts it and writes
// the PNG, so the game loses one copy of the frame and a memcpy, not the
// conversion.

enum ShotTransfer { SHOT_AUTO = 0, SHOT_SDR = 1, SHOT_PQ = 2, SHOT_SCRGB = 3 };
enum ShotKind { SHOT_NONE = 0, SHOT_BGRA8, SHOT_RGBA8, SHOT_RGB10A2, SHOT_RGBA16F };

static const GUID kIidTexture2D = {0x6f15aaf2, 0xd208, 0x4e89,
                                   {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const GUID kClsidWicFactory = {0xcacaf262, 0x9370, 0x4615,
                                      {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
static const GUID kIidWicFactory = {0xec5ec8a9, 0xc395, 0x4314,
                                    {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
static const GUID kGuidContainerPng = {0x1b7cfaf4, 0x713f, 0x473c,
                                       {0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf}};
static const GUID kGuidBgr24 = {0x6fddc324, 0x4e03, 0x4bfe,
                                {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0c}};

static ShotKind shotKindOf(int fmt) {
    switch (fmt) {
        case 87: case 88: case 90: case 91: case 92: case 93:  // B8G8R8A8/X8 (typeless, sRGB)
            return SHOT_BGRA8;
        case 27: case 28: case 29:                              // R8G8B8A8 (typeless, sRGB)
            return SHOT_RGBA8;
        case 23: case 24:                                       // R10G10B10A2 (typeless)
            return SHOT_RGB10A2;
        case 9: case 10:                                        // R16G16B16A16 (typeless, float)
            return SHOT_RGBA16F;
        default:
            return SHOT_NONE;
    }
}

static size_t shotBytesPerPixel(int fmt) {
    ShotKind k = shotKindOf(fmt);
    return k == SHOT_NONE ? 0 : k == SHOT_RGBA16F ? 8 : 4;
}

// auto: 10-bit is HDR10 (PQ, BT.2020), half float scRGB, 8-bit sRGB
static int shotResolveTransfer(int fmt, int transfer) {
    if (transfer != SHOT_AUTO) {
        return transfer;
    }
    ShotKind k = shotKindOf(fmt);
    return k == SHOT_RGB10A2 ? SHOT_PQ : k == SHOT_RGBA16F ? SHOT_SCRGB : SHOT_SDR;
}

static const char* shotTransferName(int t) {
    return t == SHOT_PQ ? "pq" : t == SHOT_SCRGB ? "scrgb" : "sdr";
}

static float srgbToLinear(float v) {
    return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

static float linearToSrgb(float v) {
    return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
}

static const float kPqM1 = 0.1593017578125f, kPqM2 = 78.84375f, kPqC1 = 0.8359375f,
                   kPqC2 = 18.8515625f, kPqC3 = 18.6875f;

static float pqToNits(float e) {
    const float p = powf(e, 1.0f / kPqM2);
    const float num = fmaxf(p - kPqC1, 0.0f), den = kPqC2 - kPqC3 * p;
    return den > 0.0f ? 10000.0f * powf(num / den, 1.0f / kPqM1) : 10000.0f;
}

static float nitsToPq(float nits) {
    const float y = powf(fmaxf(nits, 0.0f) / 10000.0f, kPqM1);
    return powf((kPqC1 + kPqC2 * y) / (1.0f + kPqC3 * y), kPqM2);
}

static float halfToFloat(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 0x1F, m = h & 0x3FF, f;
    if (e == 0) {
        if (m == 0) {
            f = s;
        } else {  // subnormal: normalise
            e = 113;
            while (!(m & 0x400)) {
                m <<= 1;
                e--;
            }
            f = s | (e << 23) | ((m & 0x3FF) << 13);
        }
    } else if (e == 31) {
        f = s | 0x7F800000 | (m << 13);
    } else {
        f = s | ((e + 112) << 23) | (m << 13);
    }
    float out;
    memcpy(&out, &f, 4);
    return out;
}

// The frame (sw x sh, pitch bytes a row, DXGI format fmt) as dw x dh 24-bit
// BGR in sRGB, box-filtered in linear light. 8-bit is decoded as sRGB, 10-bit
// as PQ (BT.2020, converted to BT.709) or with transfer sdr as sRGB, half
// float as scRGB (1.0 = 80 nits) or with sdr as linear. HDR is shown with
// `paper` nits at white and clipped above.
static bool shotConvert(const uint8_t* src, int sw, int sh, size_t pitch, int fmt, int transfer,
                        float paper, uint8_t* dst, int dw, int dh, char* why, size_t whyN) {
    const ShotKind kind = shotKindOf(fmt);
    if (kind == SHOT_NONE || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || dw > sw || dh > sh) {
        snprintf(why, whyN, "format %d or size %dx%d -> %dx%d not handled", fmt, sw, sh, dw, dh);
        return false;
    }
    const int t = shotResolveTransfer(fmt, transfer);
    if (!(paper > 1.0f)) {
        paper = 203.0f;
    }
    static float lut8[256], lut10sdr[1024], lut10pq[1024];
    static uint8_t enc[4096];
    static float* lutHalf = nullptr;
    static LONG lutsReady = 0;
    if (!InterlockedCompareExchange(&lutsReady, 0, 0)) {
        for (int i = 0; i < 256; i++) {
            lut8[i] = srgbToLinear(i / 255.0f);
        }
        for (int i = 0; i < 1024; i++) {
            lut10sdr[i] = srgbToLinear(i / 1023.0f);
            lut10pq[i] = pqToNits(i / 1023.0f);
        }
        for (int i = 0; i < 4096; i++) {
            enc[i] = (uint8_t)(linearToSrgb(i / 4095.0f) * 255.0f + 0.5f);
        }
        InterlockedExchange(&lutsReady, 1);
    }
    if (kind == SHOT_RGBA16F && !lutHalf) {
        float* l = (float*)malloc(65536 * sizeof(float));
        if (!l) {
            snprintf(why, whyN, "out of memory");
            return false;
        }
        for (int i = 0; i < 65536; i++) {
            float v = halfToFloat((uint16_t)i);
            l[i] = (v >= 0.0f && v < 1.0e5f) ? v : 0.0f;  // negatives, NaN, inf
        }
        if (InterlockedCompareExchangePointer((void* volatile*)&lutHalf, l, nullptr) != nullptr) {
            free(l);
        }
    }
    int* x0 = (int*)malloc(sizeof(int) * (size_t)(dw + 1));
    double* acc = (double*)malloc(sizeof(double) * 3 * (size_t)dw);
    if (!x0 || !acc) {
        free(x0);
        free(acc);
        snprintf(why, whyN, "out of memory");
        return false;
    }
    for (int ox = 0; ox <= dw; ox++) {
        x0[ox] = (int)((int64_t)ox * sw / dw);
    }
    for (int oy = 0; oy < dh; oy++) {
        const int y0 = (int)((int64_t)oy * sh / dh), y1 = (int)((int64_t)(oy + 1) * sh / dh);
        memset(acc, 0, sizeof(double) * 3 * (size_t)dw);
        for (int y = y0; y < y1; y++) {
            const uint8_t* row = src + (size_t)y * pitch;
            for (int ox = 0; ox < dw; ox++) {
                double r = 0, g = 0, b = 0;
                for (int x = x0[ox]; x < x0[ox + 1]; x++) {
                    if (kind == SHOT_BGRA8) {
                        const uint8_t* p = row + 4 * (size_t)x;
                        r += lut8[p[2]];
                        g += lut8[p[1]];
                        b += lut8[p[0]];
                    } else if (kind == SHOT_RGBA8) {
                        const uint8_t* p = row + 4 * (size_t)x;
                        r += lut8[p[0]];
                        g += lut8[p[1]];
                        b += lut8[p[2]];
                    } else if (kind == SHOT_RGB10A2) {
                        uint32_t v;
                        memcpy(&v, row + 4 * (size_t)x, 4);
                        const float* l = t == SHOT_PQ ? lut10pq : lut10sdr;
                        r += l[v & 0x3FF];
                        g += l[(v >> 10) & 0x3FF];
                        b += l[(v >> 20) & 0x3FF];
                    } else {
                        uint16_t h[3];
                        memcpy(h, row + 8 * (size_t)x, 6);
                        r += lutHalf[h[0]];
                        g += lutHalf[h[1]];
                        b += lutHalf[h[2]];
                    }
                }
                acc[3 * ox] += r;
                acc[3 * ox + 1] += g;
                acc[3 * ox + 2] += b;
            }
        }
        uint8_t* out = dst + (size_t)oy * dw * 3;
        for (int ox = 0; ox < dw; ox++) {
            const double n = (double)(x0[ox + 1] - x0[ox]) * (double)(y1 - y0);
            double r = acc[3 * ox] / n, g = acc[3 * ox + 1] / n, b = acc[3 * ox + 2] / n;
            if (t == SHOT_PQ) {  // nits in BT.2020 -> BT.709 relative to white
                const double r7 = 1.660491 * r - 0.587641 * g - 0.072850 * b;
                const double g7 = -0.124550 * r + 1.132900 * g - 0.008349 * b;
                const double b7 = -0.018151 * r - 0.100579 * g + 1.118730 * b;
                r = r7 / paper;
                g = g7 / paper;
                b = b7 / paper;
            } else if (t == SHOT_SCRGB) {
                r *= 80.0 / paper;
                g *= 80.0 / paper;
                b *= 80.0 / paper;
            }
            const double c[3] = {b, g, r};  // BGR
            for (int i = 0; i < 3; i++) {
                double v = c[i] > 0.0 ? (c[i] < 1.0 ? c[i] : 1.0) : 0.0;
                out[3 * ox + i] = enc[(int)(v * 4095.0 + 0.5)];
            }
        }
    }
    free(x0);
    free(acc);
    return true;
}

static bool shotWritePng(const char* path, const uint8_t* bgr, int w, int h, char* why,
                         size_t whyN) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* f = nullptr;
    IWICStream* s = nullptr;
    IWICBitmapEncoder* e = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    IPropertyBag2* props = nullptr;
    wchar_t wpath[MAX_PATH];
    MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, MAX_PATH);
    HRESULT hr = CoCreateInstance(kClsidWicFactory, nullptr, CLSCTX_INPROC_SERVER, kIidWicFactory,
                                  (void**)&f);
    if (SUCCEEDED(hr)) {
        hr = f->CreateStream(&s);
    }
    if (SUCCEEDED(hr)) {
        hr = s->InitializeFromFilename(wpath, GENERIC_WRITE);
    }
    if (SUCCEEDED(hr)) {
        hr = f->CreateEncoder(kGuidContainerPng, nullptr, &e);
    }
    if (SUCCEEDED(hr)) {
        hr = e->Initialize(s, WICBitmapEncoderNoCache);
    }
    if (SUCCEEDED(hr)) {
        hr = e->CreateNewFrame(&fr, &props);
    }
    if (SUCCEEDED(hr)) {
        hr = fr->Initialize(props);
    }
    if (SUCCEEDED(hr)) {
        hr = fr->SetSize((UINT)w, (UINT)h);
    }
    WICPixelFormatGUID pf = kGuidBgr24;
    if (SUCCEEDED(hr)) {
        hr = fr->SetPixelFormat(&pf);
    }
    if (SUCCEEDED(hr) && memcmp(&pf, &kGuidBgr24, sizeof(pf)) != 0) {
        hr = E_FAIL;  // the encoder wants a pixel format other than ours
    }
    if (SUCCEEDED(hr)) {
        hr = fr->WritePixels((UINT)h, (UINT)(w * 3), (UINT)(w * 3 * h), (BYTE*)bgr);
    }
    if (SUCCEEDED(hr)) {
        hr = fr->Commit();
    }
    if (SUCCEEDED(hr)) {
        hr = e->Commit();
    }
    if (FAILED(hr)) {
        snprintf(why, whyN, "the PNG encoder failed (hr 0x%08lX)", (unsigned long)hr);
    }
    if (props) {
        props->Release();
    }
    if (fr) {
        fr->Release();
    }
    if (e) {
        e->Release();
    }
    if (s) {
        s->Release();
    }
    if (f) {
        f->Release();
    }
    if (SUCCEEDED(co)) {
        CoUninitialize();
    }
    return SUCCEEDED(hr);
}

// Copies mip 0 of tex (resolved first if multisampled) into a new staging
// texture; *desc is tex's.
static HRESULT shotCopy(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex,
                        ID3D11Texture2D** staging, D3D11_TEXTURE2D_DESC* desc) {
    tex->GetDesc(desc);
    D3D11_TEXTURE2D_DESC sd = *desc;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* src = tex;
    ID3D11Texture2D* resolved = nullptr;
    if (desc->SampleDesc.Count > 1) {
        D3D11_TEXTURE2D_DESC rd = sd;
        rd.Usage = D3D11_USAGE_DEFAULT;
        rd.CPUAccessFlags = 0;
        HRESULT hr = dev->CreateTexture2D(&rd, nullptr, &resolved);
        if (FAILED(hr)) {
            return hr;
        }
        ctx->ResolveSubresource(resolved, 0, tex, 0, desc->Format);
        src = resolved;
    }
    HRESULT hr = dev->CreateTexture2D(&sd, nullptr, staging);
    if (SUCCEEDED(hr)) {
        ctx->CopySubresourceRegion(*staging, 0, 0, 0, 0, src, 0, nullptr);
    }
    if (resolved) {
        resolved->Release();
    }
    return hr;
}

// Maps the staging copy (flags 0 waits for the GPU, DO_NOT_WAIT does not)
// and copies its rows out, tightly packed; DXGI_ERROR_WAS_STILL_DRAWING while
// the GPU is not done with it.
static HRESULT shotRead(ID3D11DeviceContext* ctx, ID3D11Texture2D* staging,
                        const D3D11_TEXTURE2D_DESC& d, UINT flags, uint8_t** out, size_t* pitch) {
    D3D11_MAPPED_SUBRESOURCE m;
    HRESULT hr = ctx->Map(staging, 0, D3D11_MAP_READ, flags, &m);
    if (FAILED(hr)) {
        return hr;
    }
    const size_t row = shotBytesPerPixel((int)d.Format) * d.Width;
    uint8_t* buf = row ? (uint8_t*)malloc(row * d.Height) : nullptr;
    if (buf) {
        for (UINT y = 0; y < d.Height; y++) {
            memcpy(buf + (size_t)y * row, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, row);
        }
    }
    ctx->Unmap(staging, 0);
    if (!buf) {
        return E_OUTOFMEMORY;
    }
    *out = buf;
    *pitch = row;
    return S_OK;
}

struct ShotJob {
    char path[MAX_PATH];
    int width;     // the PNG's width; its height follows the frame's aspect
    float paper;   // nits shown at white (HDR)
    int transfer;  // ShotTransfer
};
static ShotJob g_shotJob;               // set by the watcher before it raises g_shotPending
static volatile LONG g_shotDone = 0;    // set with g_shotResult by whoever finishes the shot
static char g_shotResult[400];
// the frame thread's, between the copy and the read back
static ID3D11Texture2D* g_shotStaging = nullptr;
static ID3D11DeviceContext* g_shotCtx = nullptr;
static D3D11_TEXTURE2D_DESC g_shotDesc;
static int g_shotWaits = 0;

static void shotFinish(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_shotResult, sizeof(g_shotResult), fmt, ap);
    va_end(ap);
    InterlockedExchange(&g_shotPending, 0);
    InterlockedExchange(&g_shotDone, 1);
}

struct ShotWork {
    uint8_t* pixels;
    size_t pitch;
    int w, h, fmt;
    ShotJob job;
};

static DWORD WINAPI shotEncodeThread(void* arg) {
    ShotWork* w = (ShotWork*)arg;
    int dw = w->job.width > 0 ? w->job.width : 1280;
    if (dw > w->w) {
        dw = w->w;
    }
    int dh = (int)((int64_t)w->h * dw / w->w);
    if (dh < 1) {
        dh = 1;
    }
    uint8_t* bgr = (uint8_t*)malloc((size_t)dw * dh * 3);
    char why[160] = "out of memory";
    const bool ok = bgr &&
                    shotConvert(w->pixels, w->w, w->h, w->pitch, w->fmt, w->job.transfer,
                                w->job.paper, bgr, dw, dh, why, sizeof(why)) &&
                    shotWritePng(w->job.path, bgr, dw, dh, why, sizeof(why));
    if (ok) {
        shotFinish("ok shot %s %dx%d from %dx%d format %d %s", w->job.path, dw, dh, w->w, w->h,
                   w->fmt, shotTransferName(shotResolveTransfer(w->fmt, w->job.transfer)));
    } else {
        shotFinish("error shot %s: %s", w->job.path, why);
    }
    free(bgr);
    free(w->pixels);
    delete w;
    return 0;
}

static void shotDropStaging() {
    if (g_shotStaging) {
        g_shotStaging->Release();
        g_shotStaging = nullptr;
    }
    if (g_shotCtx) {
        g_shotCtx->Release();
        g_shotCtx = nullptr;
    }
}

// The frame thread, in the shim before Present, while g_shotPending is up:
// the copy on the first frame, the read back on a later one.
static void shotOnPresent(IDXGISwapChain* sc) {
    if (!g_shotStaging) {
        ID3D11Texture2D* bb = nullptr;
        HRESULT hr = sc->GetBuffer(0, kIidTexture2D, (void**)&bb);
        if (FAILED(hr) || !bb) {
            shotFinish("error the back buffer is not a D3D11 texture (hr 0x%08lX)",
                       (unsigned long)hr);
            return;
        }
        ID3D11Device* dev = nullptr;
        bb->GetDevice(&dev);
        if (!dev) {
            bb->Release();
            shotFinish("error the back buffer has no device");
            return;
        }
        dev->GetImmediateContext(&g_shotCtx);
        hr = shotCopy(dev, g_shotCtx, bb, &g_shotStaging, &g_shotDesc);
        dev->Release();
        bb->Release();
        if (FAILED(hr) || !shotBytesPerPixel((int)g_shotDesc.Format)) {
            shotDropStaging();
            shotFinish("error no copy of the back buffer (format %d, hr 0x%08lX)",
                       (int)g_shotDesc.Format, (unsigned long)hr);
            return;
        }
        g_shotWaits = 0;
        return;
    }
    uint8_t* px = nullptr;
    size_t pitch = 0;
    // a second of frames without waiting, then one that waits
    const UINT flags = ++g_shotWaits > 120 ? 0 : (UINT)D3D11_MAP_FLAG_DO_NOT_WAIT;
    HRESULT hr = shotRead(g_shotCtx, g_shotStaging, g_shotDesc, flags, &px, &pitch);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        return;
    }
    shotDropStaging();
    if (FAILED(hr)) {
        shotFinish("error no read back (hr 0x%08lX)", (unsigned long)hr);
        return;
    }
    ShotWork* w = new (std::nothrow) ShotWork;
    if (w) {
        *w = ShotWork{px, pitch, (int)g_shotDesc.Width, (int)g_shotDesc.Height,
                      (int)g_shotDesc.Format, g_shotJob};
    }
    HANDLE t = w ? CreateThread(nullptr, 0, shotEncodeThread, w, 0, nullptr) : nullptr;
    if (!t) {
        free(px);
        delete w;
        shotFinish("error no encoder thread");
        return;
    }
    CloseHandle(t);
    InterlockedExchange(&g_shotPending, 0);  // taken; the encoder finishes it
}

struct SceneCmd {
    char verb[16];
    char arg[MAX_PATH];
};
static struct {
    bool on;
    char dir[MAX_PATH];
    LONGLONG lastPoll;
    char id[64];
    SceneCmd cmds[64];
    int n, i;
    bool started;   // the current command has begun
    LONGLONG t0;    // when it began
    LONG p0;        // presents then
    char out[16384];
    size_t outN;
} g_scene;

static void sceneInit() {
    if (!g_cfg.sceneControl) {
        return;
    }
    snprintf(g_scene.dir, sizeof(g_scene.dir), "%sokami_scene\\", g_baseDir);
    CreateDirectoryA(g_scene.dir, nullptr);
    char p[MAX_PATH];
    snprintf(p, sizeof(p), "%sshots", g_scene.dir);
    CreateDirectoryA(p, nullptr);
    g_scene.on = true;
    // tools/scene.py waits for this
    snprintf(p, sizeof(p), "%sready.txt", g_scene.dir);
    FILE* f = fopen(p, "w");
    if (f) {
        fprintf(f, "pid %lu\nversion %s\nbuilt %s %s\n", GetCurrentProcessId(),
                OKAMI_HACKFIX_VERSION, __DATE__, __TIME__);
        fclose(f);
    }
    logf("scene: control on, commands from %scmd.txt", g_scene.dir);
}

// Takes cmd.txt into the queue, if it is there.
static void sceneLoad() {
    char p[MAX_PATH];
    snprintf(p, sizeof(p), "%scmd.txt", g_scene.dir);
    FILE* f = fopen(p, "rb");
    if (!f) {
        return;
    }
    static char text[16384];
    size_t n = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    DeleteFileA(p);
    text[n] = 0;
    snprintf(g_scene.id, sizeof(g_scene.id), "noid");
    g_scene.n = g_scene.i = 0;
    g_scene.outN = 0;
    g_scene.out[0] = 0;
    g_scene.started = false;
    for (char* line = strtok(text, "\r\n"); line; line = strtok(nullptr, "\r\n")) {
        while (*line == ' ' || *line == '\t') {
            line++;
        }
        if (!*line || *line == '#') {
            continue;
        }
        char verb[16] = "";
        size_t v = 0;
        while (line[v] && line[v] != ' ' && line[v] != '\t' && v + 1 < sizeof(verb)) {
            verb[v] = (char)tolower((unsigned char)line[v]);
            v++;
        }
        verb[v] = 0;
        const char* rest = line + v;
        while (*rest == ' ' || *rest == '\t') {
            rest++;
        }
        if (!strcmp(verb, "id")) {
            snprintf(g_scene.id, sizeof(g_scene.id), "%s", rest);
            continue;
        }
        if (g_scene.n < (int)(sizeof(g_scene.cmds) / sizeof(g_scene.cmds[0]))) {
            SceneCmd& c = g_scene.cmds[g_scene.n++];
            snprintf(c.verb, sizeof(c.verb), "%s", verb);
            snprintf(c.arg, sizeof(c.arg), "%s", rest);
        }
    }
    logf("scene: batch %s, %d command(s)", g_scene.id, g_scene.n);
    if (!g_scene.n) {
        // nothing to run: answer at once
        FILE* d;
        snprintf(p, sizeof(p), "%sdone-%s.txt", g_scene.dir, g_scene.id);
        if ((d = fopen(p, "w")) != nullptr) {
            fclose(d);
        }
    }
}

static void sceneWriteDone() {
    char tmp[MAX_PATH], fin[MAX_PATH];
    snprintf(tmp, sizeof(tmp), "%sdone-%s.tmp", g_scene.dir, g_scene.id);
    snprintf(fin, sizeof(fin), "%sdone-%s.txt", g_scene.dir, g_scene.id);
    FILE* f = fopen(tmp, "w");
    if (f) {
        fwrite(g_scene.out, 1, g_scene.outN, f);
        fclose(f);
        MoveFileExA(tmp, fin, MOVEFILE_REPLACE_EXISTING);
    }
    logf("scene: batch %s done", g_scene.id);
}

// One step of the current command; true when it is finished, with its result.
static bool sceneStep(SceneCmd& c, LONGLONG now, char* res, size_t resN) {
    const bool first = !g_scene.started;
    if (first) {
        g_scene.started = true;
        g_scene.t0 = now;
        g_scene.p0 = g_presentCount;
    }
    const LONGLONG elapsedMs = (now - g_scene.t0) * 1000 / g_qpcFreq;
    const bool drawIn = g_drawFactor && g_drawDistanceDone == drawDistanceSiteCount();
    if (!strcmp(c.verb, "dd")) {
        const int k = !strcmp(c.arg, "auto") ? 0 : atoi(c.arg);
        if (!drawIn) {
            snprintf(res, resN, "error dd: the draw distance is not in");
        } else if (k < 0 || k > 6 || (k == 0 && strcmp(c.arg, "auto") && strcmp(c.arg, "0"))) {
            snprintf(res, resN, "error dd %s: 1 to 6, or auto (0)", c.arg);
        } else {
            setDrawMode(k);
            char m[8];
            logf("scene: draw distance %s", drawModeName(k, m, sizeof(m)));
            fogLog(now, true);
            popInRequestLog();
            snprintf(res, resN, "ok dd %s", m);
        }
        return true;
    }
    if (!strcmp(c.verb, "fps")) {
        const int r = atoi(c.arg);
        if (g_cfg.passthrough) {
            snprintf(res, resN, "error fps: Passthrough=1");
        } else if (r != 30 && r != 60 && r != 120) {
            snprintf(res, resN, "error fps %s: 30, 60 or 120", c.arg);
        } else if (r == 120 && !g_fpsImmsOk) {
            snprintf(res, resN, "error fps 120: not offered on this build");
        } else {
            setFrameRate(r);
            logf("scene: %d fps", r);
            snprintf(res, resN, "ok fps %d", r);
        }
        return true;
    }
    if (!strcmp(c.verb, "wait")) {
        const int ms = atoi(c.arg);
        if (elapsedMs < ms) {
            return false;
        }
        snprintf(res, resN, "ok wait %d", ms);
        return true;
    }
    if (!strcmp(c.verb, "work")) {
        const int ms = atoi(c.arg);
        if (first) {
            workSceneBegin();
        }
        if (elapsedMs < ms) {
            return false;
        }
        WorkStats w;
        workSceneEnd(&w);
        const double secs = (double)elapsedMs / 1000.0;
        const LONG hz = g_targetHz;
        const double slot = 1000.0 / (double)(hz > 0 ? hz : 60);
        char desc[768];
        workDescribe(w, slot, desc, sizeof(desc));
        char mode[8];
        snprintf(res, resN, "ok work %d ms: %lu frames (%.1f presents/s) at %d fps: %s; draw "
                 "distance %s", ms, (unsigned long)w.n,
                 secs > 0 ? (double)(g_presentCount - g_scene.p0) / secs : 0.0, frameRateNow(),
                 desc, drawModeName(drawModeNow(), mode, sizeof(mode)));
        return true;
    }
    if (!strcmp(c.verb, "shot")) {
        if (first || !g_shotJob.path[0]) {
            if (g_shotPending) {  // a shot that timed out is still in flight
                if (elapsedMs < 15000) {
                    return false;
                }
                snprintf(res, resN, "error shot: the previous shot never finished");
                return true;
            }
            if (!g_presentPatched) {
                snprintf(res, resN, "error shot: Present is not hooked (30 fps?)");
                return true;
            }
            char name[96] = "", tr[16] = "auto";
            int w = 1280;
            float nits = 203.0f;
            sscanf(c.arg, "%95s %d %f %15s", name, &w, &nits, tr);
            for (char* q = name; *q; q++) {
                if (!isalnum((unsigned char)*q) && *q != '-' && *q != '_' && *q != '.') {
                    *q = '_';
                }
            }
            if (!name[0]) {
                snprintf(name, sizeof(name), "shot");
            }
            snprintf(g_shotJob.path, sizeof(g_shotJob.path), "%sshots\\%s.png", g_scene.dir,
                     name);
            g_shotJob.width = w > 0 ? w : 1280;
            g_shotJob.paper = nits;
            g_shotJob.transfer = !_stricmp(tr, "sdr")     ? SHOT_SDR
                                 : !_stricmp(tr, "pq")    ? SHOT_PQ
                                 : !_stricmp(tr, "scrgb") ? SHOT_SCRGB
                                                          : SHOT_AUTO;
            InterlockedExchange(&g_shotDone, 0);
            InterlockedExchange(&g_shotPending, 1);
            return false;
        }
        if (g_shotDone) {
            snprintf(res, resN, "%s", g_shotResult);
            g_shotJob.path[0] = 0;
            return true;
        }
        if (elapsedMs > 15000) {
            snprintf(res, resN, "error shot: no frame in 15 s (is the game drawing?)");
            g_shotJob.path[0] = 0;
            return true;
        }
        return false;
    }
    if (!strcmp(c.verb, "fog")) {
        if (!g_fogEnd) {
            snprintf(res, resN, "error fog: the fog's addresses are not known");
        } else {
            snprintf(res, resN, "ok fog start %.0f end %.0f colour %u %u %u",
                     (double)*g_fogStart, (double)*g_fogEnd,
                     g_fogColour[0] ? (unsigned)*g_fogColour[0] : 0u,
                     g_fogColour[1] ? (unsigned)*g_fogColour[1] : 0u,
                     g_fogColour[2] ? (unsigned)*g_fogColour[2] : 0u);
        }
        return true;
    }
    if (!strcmp(c.verb, "graphics")) {
        graphics::sceneCommand(c.arg, res, resN);
        return true;
    }
    if (!strcmp(c.verb, "scenery")) {
        graphics::sceneryCommand(c.arg, res, resN);
        return true;
    }
    if (!strcmp(c.verb, "audio")) {
        audio::command(c.arg, res, resN);
        return true;
    }
    if (!strcmp(c.verb, "water")) {
        water::command(c.arg, res, resN);
        return true;
    }
    if (!strcmp(c.verb, "wind")) {
        wind::command(c.arg, res, resN);
        return true;
    }
    if (!strcmp(c.verb, "shores")) {
        shore::command(c.arg, res, resN);
        return true;
    }
    if (!strcmp(c.verb, "petals")) {
        petals::command(c.arg, res, resN);
        return true;
    }
    if (!strcmp(c.verb, "pos")) {
        float p[3];
        uint8_t st[2];
        if (playerPos(p, st)) {
            snprintf(res, resN, "ok pos %.1f %.1f %.1f state %02X %02X", (double)p[0],
                     (double)p[1], (double)p[2], st[0], st[1]);
        } else {
            snprintf(res, resN, "ok pos none");
        }
        return true;
    }
    if (!strcmp(c.verb, "state")) {
        int32_t rr[2] = {0, 0};
        renderResolution(rr);
        snprintf(res, resN,
                 "ok state fps %d dd %d presents %ld hooked %d cap %u pace %s workers %s "
                 "devscan %s mmcss %s priority %ld margin %.2f render %dx%d",
                 frameRateNow(), drawModeNow(), (long)g_presentCount, (int)g_presentPatched,
                 g_engineCapNow, g_paceBefore ? "before" : "after",
                 g_workerYieldsSleep ? "sleep" : "stock",
                 !g_devScanWraps ? "none" : g_devScanMuted ? "stock" : "cached",
                 g_mmcssOurs ? "ours" : "none", (long)g_framePriority,
                 (double)g_wakeMarginTicks * 1000.0 / (double)g_qpcFreq, rr[0], rr[1]);
        return true;
    }
    if (!strcmp(c.verb, "devscan")) {
        if (!g_devScanWraps) {
            snprintf(res, resN, "error devscan: no wrapper (FixDeviceScan=0 or Passthrough)");
            return true;
        }
        if (!_stricmp(c.arg, "stock")) {
            InterlockedExchange(&g_devScanMuted, 1);
        } else if (!_stricmp(c.arg, "cached")) {
            InterlockedExchange(&g_devScanMuted, 0);
        } else if (c.arg[0]) {
            snprintf(res, resN, "error devscan %s: stock or cached", c.arg);
            return true;
        }
        const LONGLONG at = g_devChangeAt;
        snprintf(res, resN,
                 "ok devscan %s: %ld wrapper(s), %ld scans, %ld listed (%ld devices), change "
                 "notification %s, %ld changes (the last %.0f s ago)",
                 g_devScanMuted ? "stock" : "cached", (long)g_devScanWraps, (long)g_devScanCalls,
                 (long)g_devScanLists, (long)g_devScanItems, g_devNotified ? "on" : "off",
                 (long)g_devChanges, at ? (double)(qpc() - at) / (double)g_qpcFreq : -1.0);
        if (c.arg[0]) {
            logf("scene: device scan %s", g_devScanMuted ? "stock (every scan lists)" : "cached");
        }
        return true;
    }
    if (!strcmp(c.verb, "fastload")) {
        if (!g_loadOpen) {
            snprintf(res, resN, "error fastload: not installed (the loading loop's check failed)");
            return true;
        }
        if (!_stricmp(c.arg, "on") || !_stricmp(c.arg, "off")) {
            InterlockedExchange(&g_fastLoad, !_stricmp(c.arg, "on") ? 1 : 0);
            logf("scene: fast loading %s", g_fastLoad ? "on" : "off");
        } else if (c.arg[0]) {
            snprintf(res, resN, "error fastload %s: on or off", c.arg);
            return true;
        }
        snprintf(res, resN,
                 "ok fastload %s: %ld frames run fast so far, %ld of them not shown; open %d "
                 "done %d area change %d",
                 g_fastLoad ? "on" : "off", (long)g_fastLoadFrames, (long)g_fastLoadSkipped,
                 (int)*g_loadOpen, (int)*g_loadDone, (int)((*g_areaChange >> 15) & 1));
        return true;
    }
    if (!strcmp(c.verb, "mmcss")) {
        const LONG want = !_stricmp(c.arg, "on") ? 1 : !_stricmp(c.arg, "off") ? 0 : -1;
        if (want < 0) {
            snprintf(res, resN, "error mmcss %s: on or off", c.arg);
            return true;
        }
        InterlockedExchange(&g_mmcssAsk, want);  // the frame thread applies it next frame
        snprintf(res, resN, "ok mmcss %s (the frame thread applies it at its next frame)",
                 want ? "on" : "off");
        return true;
    }
    if (!strcmp(c.verb, "workers")) {
        if (!g_workerYieldOk[0] && !g_workerYieldOk[1]) {
            snprintf(res, resN, "error workers: no site passed the check (or Passthrough)");
            return true;
        }
        if (!_stricmp(c.arg, "stock")) {
            setWorkerYields(false);
        } else if (!_stricmp(c.arg, "sleep")) {
            setWorkerYields(true);
        } else if (c.arg[0]) {
            snprintf(res, resN, "error workers %s: stock or sleep", c.arg);
            return true;
        }
        logf("scene: worker yields %s", g_workerYieldsSleep ? "1000 us (sleep)" : "10 us (stock)");
        snprintf(res, resN, "ok workers %s: %u us", g_workerYieldsSleep ? "sleep" : "stock",
                 g_workerYieldsSleep ? kWorkerYieldSleep : kWorkerYieldStock);
        return true;
    }
    if (!strcmp(c.verb, "limiter")) {
        if (!_stricmp(c.arg, "stock")) {
            InterlockedExchange(&g_engineCapMuted, 1);
        } else if (!_stricmp(c.arg, "loose")) {
            InterlockedExchange(&g_engineCapMuted, 0);
        } else if (c.arg[0]) {
            snprintf(res, resN, "error limiter %s: stock or loose", c.arg);
            return true;
        }
        applyEngineCap();
        logf("scene: engine limiter %s", g_engineCapMuted ? "stock (at the rate)" : "loose");
        snprintf(res, resN, "ok limiter %s: cap %u, the patch paces %s Present",
                 g_engineCapMuted ? "stock" : "loose", g_engineCapNow,
                 g_paceBefore ? "before" : "after");
        return true;
    }
    if (!strcmp(c.verb, "log")) {
        logf("scene: %s", c.arg);
        snprintf(res, resN, "ok log");
        return true;
    }
    snprintf(res, resN, "error unknown command %s", c.verb);
    return true;
}

// From the watcher, every pass.
static void sceneTick(LONGLONG now) {
    if (!g_scene.on) {
        return;
    }
    if (g_scene.i >= g_scene.n) {
        if (now - g_scene.lastPoll < g_qpcFreq / 10) {
            return;
        }
        g_scene.lastPoll = now;
        sceneLoad();
        if (g_scene.i >= g_scene.n) {
            return;
        }
    }
    char res[1024] = "";
    SceneCmd& c = g_scene.cmds[g_scene.i];
    if (!sceneStep(c, now, res, sizeof(res))) {
        return;
    }
    const size_t len = strlen(res);
    if (g_scene.outN + len + 2 < sizeof(g_scene.out)) {
        memcpy(g_scene.out + g_scene.outN, res, len);
        g_scene.outN += len;
        g_scene.out[g_scene.outN++] = '\n';
    }
    g_scene.i++;
    g_scene.started = false;
    if (g_scene.i >= g_scene.n) {
        sceneWriteDone();
    }
}

// Offline, for tools/verify_shots.py: shotConvert on a known frame in each
// format (white, BT.709 red, linear grey 0.18 and black quarters, HDR at
// 203 nits white), then the real D3D11 path on a WARP device (a texture with
// that frame, and a 4x multisampled one cleared to white), each written as
// a PNG. Writes <outDir>\report.txt: `<case> <quarter> R G B` lines.
extern "C" __declspec(dllexport) int OkamiShotSelfTest(const char* outDir) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 1;
    }
    const int SW = 64, SH = 32, DW = 32, DH = 16;
    // the quarters, linear BT.709 relative to white
    const float quarter[4][3] = {{1, 1, 1}, {1, 0, 0}, {0.18f, 0.18f, 0.18f}, {0, 0, 0}};
    const char* qname[4] = {"white", "red", "grey", "black"};
    auto quarterOf = [&](int x, int y) { return (y < SH / 2 ? 0 : 2) + (x < SW / 2 ? 0 : 1); };
    auto to2020 = [](const float c[3], float o[3]) {
        o[0] = 0.627404f * c[0] + 0.329283f * c[1] + 0.043313f * c[2];
        o[1] = 0.069097f * c[0] + 0.919540f * c[1] + 0.011362f * c[2];
        o[2] = 0.016391f * c[0] + 0.088013f * c[1] + 0.895595f * c[2];
    };
    auto halfOf = [](float v) -> uint16_t {  // positive normal values only
        if (v <= 0.0f) {
            return 0;
        }
        uint32_t f;
        memcpy(&f, &v, 4);
        const int e = (int)((f >> 23) & 0xFF) - 127 + 15;
        uint32_t m = (f >> 13) & 0x3FF;
        if ((f >> 12) & 1) {  // round half up
            m++;
        }
        int ee = e;
        if (m == 0x400) {
            m = 0;
            ee++;
        }
        return (uint16_t)((ee << 10) | m);
    };
    struct Case {
        const char* name;
        int fmt, transfer;
    };
    const Case cases[] = {{"bgra8", 87, SHOT_AUTO}, {"rgba8srgb", 29, SHOT_AUTO},
                          {"pq", 24, SHOT_AUTO},    {"sdr10", 24, SHOT_SDR},
                          {"scrgb", 10, SHOT_AUTO}};
    std::vector<uint8_t> pqFrame;
    int failures = 0;
    for (const Case& cs : cases) {
        const size_t bpp = shotBytesPerPixel(cs.fmt);
        std::vector<uint8_t> src(bpp * SW * SH);
        for (int y = 0; y < SH; y++) {
            for (int x = 0; x < SW; x++) {
                const float* c = quarter[quarterOf(x, y)];
                uint8_t* p = &src[bpp * ((size_t)y * SW + x)];
                const int t = shotResolveTransfer(cs.fmt, cs.transfer);
                if (bpp == 4 && shotKindOf(cs.fmt) != SHOT_RGB10A2) {
                    uint8_t s8[3];
                    for (int i = 0; i < 3; i++) {
                        s8[i] = (uint8_t)(linearToSrgb(c[i]) * 255.0f + 0.5f);
                    }
                    const bool bgr = shotKindOf(cs.fmt) == SHOT_BGRA8;
                    p[0] = bgr ? s8[2] : s8[0];
                    p[1] = s8[1];
                    p[2] = bgr ? s8[0] : s8[2];
                    p[3] = 255;
                } else if (bpp == 4) {
                    float o[3];
                    uint32_t code[3];
                    if (t == SHOT_PQ) {
                        to2020(c, o);
                        for (int i = 0; i < 3; i++) {
                            code[i] = (uint32_t)(nitsToPq(o[i] * 203.0f) * 1023.0f + 0.5f);
                        }
                    } else {
                        for (int i = 0; i < 3; i++) {
                            code[i] = (uint32_t)(linearToSrgb(c[i]) * 1023.0f + 0.5f);
                        }
                    }
                    const uint32_t v = code[0] | (code[1] << 10) | (code[2] << 20) | (3u << 30);
                    memcpy(p, &v, 4);
                } else {
                    uint16_t h[4];
                    for (int i = 0; i < 3; i++) {
                        h[i] = halfOf(c[i] * 203.0f / 80.0f);
                    }
                    h[3] = halfOf(1.0f);
                    memcpy(p, h, 8);
                }
            }
        }
        if (!strcmp(cs.name, "pq")) {
            pqFrame = src;
        }
        std::vector<uint8_t> out((size_t)DW * DH * 3);
        char why[160] = "";
        if (!shotConvert(src.data(), SW, SH, bpp * SW, cs.fmt, cs.transfer, 203.0f, out.data(), DW,
                         DH, why, sizeof(why))) {
            fprintf(rep, "FAIL convert %s: %s\n", cs.name, why);
            failures++;
            continue;
        }
        for (int q = 0; q < 4; q++) {
            const int ox = (q & 1) ? DW * 3 / 4 : DW / 4, oy = (q & 2) ? DH * 3 / 4 : DH / 4;
            const uint8_t* p = &out[3 * ((size_t)oy * DW + ox)];
            fprintf(rep, "convert %s %s %u %u %u\n", cs.name, qname[q], p[2], p[1], p[0]);
        }
        snprintf(path, sizeof(path), "%s\\%s.png", outDir, cs.name);
        if (!shotWritePng(path, out.data(), DW, DH, why, sizeof(why))) {
            fprintf(rep, "FAIL png %s: %s\n", cs.name, why);
            failures++;
        } else {
            fprintf(rep, "png %s %dx%d\n", cs.name, DW, DH);
        }
    }

    // the D3D11 path, on WARP
    HMODULE d3d = LoadLibraryA("d3d11.dll");
    PFN_D3D11_CREATE_DEVICE create =
        d3d ? (PFN_D3D11_CREATE_DEVICE)(void*)GetProcAddress(d3d, "D3D11CreateDevice") : nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = create ? create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &dev, nullptr, &ctx)
                        : E_FAIL;
    if (FAILED(hr) || !dev || !ctx) {
        fprintf(rep, "FAIL d3d no WARP device (hr 0x%08lX)\n", (unsigned long)hr);
        failures++;
    } else {
        for (int pass = 0; pass < 2; pass++) {
            const bool msaa = pass == 1;
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = SW;
            td.Height = SH;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            td.SampleDesc.Count = msaa ? 4 : 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = msaa ? D3D11_BIND_RENDER_TARGET : D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init = {pqFrame.data(), (UINT)(4 * SW), 0};
            ID3D11Texture2D* tex = nullptr;
            hr = dev->CreateTexture2D(&td, msaa ? nullptr : &init, &tex);
            const char* name = msaa ? "d3d_msaa" : "d3d_pq";
            if (FAILED(hr) || !tex) {
                fprintf(rep, "FAIL %s texture (hr 0x%08lX)\n", name, (unsigned long)hr);
                failures++;
                continue;
            }
            if (msaa) {  // cleared to the PQ code of 203 nits white
                ID3D11RenderTargetView* rtv = nullptr;
                if (SUCCEEDED(dev->CreateRenderTargetView(tex, nullptr, &rtv)) && rtv) {
                    const float code = (float)(uint32_t)(nitsToPq(203.0f) * 1023.0f + 0.5f) / 1023.0f;
                    const float clear[4] = {code, code, code, 1.0f};
                    ctx->ClearRenderTargetView(rtv, clear);
                    rtv->Release();
                }
            }
            ID3D11Texture2D* staging = nullptr;
            D3D11_TEXTURE2D_DESC desc;
            hr = shotCopy(dev, ctx, tex, &staging, &desc);
            uint8_t* px = nullptr;
            size_t pitch = 0;
            if (SUCCEEDED(hr)) {
                hr = shotRead(ctx, staging, desc, 0, &px, &pitch);
            }
            if (staging) {
                staging->Release();
            }
            tex->Release();
            if (FAILED(hr) || !px) {
                fprintf(rep, "FAIL %s copy or read back (hr 0x%08lX)\n", name, (unsigned long)hr);
                failures++;
                continue;
            }
            std::vector<uint8_t> out((size_t)DW * DH * 3);
            char why[160] = "";
            if (!shotConvert(px, SW, SH, pitch, (int)desc.Format, SHOT_AUTO, 203.0f, out.data(),
                             DW, DH, why, sizeof(why))) {
                fprintf(rep, "FAIL %s convert: %s\n", name, why);
                failures++;
            } else {
                for (int q = 0; q < 4; q++) {
                    const int ox = (q & 1) ? DW * 3 / 4 : DW / 4,
                              oy = (q & 2) ? DH * 3 / 4 : DH / 4;
                    const uint8_t* p = &out[3 * ((size_t)oy * DW + ox)];
                    fprintf(rep, "convert %s %s %u %u %u\n", name, msaa ? "white" : qname[q],
                            p[2], p[1], p[0]);
                }
                snprintf(path, sizeof(path), "%s\\%s.png", outDir, name);
                if (shotWritePng(path, out.data(), DW, DH, why, sizeof(why))) {
                    fprintf(rep, "png %s %dx%d\n", name, DW, DH);
                } else {
                    fprintf(rep, "FAIL png %s: %s\n", name, why);
                    failures++;
                }
            }
            free(px);
        }
        ctx->Release();
        dev->Release();
    }
    fprintf(rep, "%s %d failure(s)\n", failures ? "FAIL" : "DONE", failures);
    fclose(rep);
    return failures ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Watcher thread
// ---------------------------------------------------------------------------

static DWORD WINAPI watcherThread(LPVOID) {
    // wait for both engine DLLs to be loaded (up to 2 minutes)
    bool loaded = false;
    for (int i = 0; i < 2400 && !loaded; i++) {
        loaded = GetModuleHandleA("flower_kernel.dll") && GetModuleHandleA("main.dll");
        if (!loaded) {
            Sleep(50);
        }
    }
    if (!loaded) {
        logf("FATAL: engine DLLs not loaded; patch inactive");
        noticeGameUntouched("the game's engine did not load");
        return 0;
    }
    {
        const uint8_t* m = (const uint8_t*)GetModuleHandleA("main.dll");
        nearPrime(m, nearImageSpan(m), "by the watcher, after main.dll loaded");
        unprimeNearPool();
        nearLogPool("main.dll loaded");
    }
    if (!resolveEngine()) {
        logf("FATAL: engine layout verification failed; game left untouched (stock 30 fps)");
        noticeGameUntouched("game version not recognised");
        return 0;
    }
    initTiming();
    logDisplayInfo();
    // Wraps the enemies' updates and changes nothing, in Passthrough too. First,
    // because its evidence is stock code the action timers rewrite (main+238B5B,
    // the +0xE76 timer): after them it never started in the game.
    installEnemyWatch();
    if (g_cfg.passthrough) {
        logf("PASSTHROUGH: no patches installed. The game runs exactly as shipped;"
             " only the harness and the overlay are active.");
        logf("PASSTHROUGH: use this to record the control run that every other"
             " measurement is compared against.");
        logf("PASSTHROUGH: F9 and the A/B keys are inert -- there is nothing installed"
             " for them to toggle, so they log nothing rather than implying they did.");
    } else {
        // first: ahead of the game's first resolution
        installNativeResolution();
        // early too: the output buffer must be set before the sound library starts
        audio::install();
        installTaskGate();
        installSlotGates();
        checkFpsImms();
        installSpeedFix();
        installActionTimers();
        installMemoryTimers();
        installLeaTimers();
        checkInputWindows();
        installFramePhases();
        installFrameClocks();
        installModeConstants();
        installModeMultipliers();
        installCameraFollow();  // after the mode constants, whose table it mirrors
        installConstPools();
        // last, so its byte check sees what the others left; applyFpsMode
        // switches it on below
        installShadowMode();
        installIntegerSkips();
        installDayClock();
        installMenuTransitions();
        installWorldAnims();
        installTaskWaits();
        installDrawDistance();
        installWorkerYields();
        installSkipIntro();
        installFastLoad();
        graphics::install();
        audio::installCalls();
    }
    installHarnessHook();
    installLoadingWatch();
    installBrushWatch();  // reads only: in Passthrough too, for the stock baseline
#ifdef OKAMI_TRACER
    tracerInstall();
#endif
    installVariableConsumers();
    installExactTriggers();
    nearLogPool("after the installs");
    noteInstallProblems();
    startOverlayWindow();
    sceneInit();

    g_fps60 = (!g_cfg.passthrough && g_cfg.defaultFps != 30) ? 1 : 0;
    // Fps120=1 with DefaultFps=60 is the development-era way to start at 120
    g_fast120 = (!g_cfg.variableDt &&
                 (g_cfg.defaultFps == 120 || (g_cfg.fps120 && g_cfg.defaultFps == 60))) ? 1 : 0;
    if (g_cfg.passthrough) {
        logf("PASSTHROUGH: stock 30 fps, nothing pinned");
    } else if (g_fps60) {
        if (g_cfg.variableDt) {
            applyFpsLadder(false);
        } else {
            setConfigRefleshRate(60.0f);
        }
        applyFpsMode(false);
        logf("60 fps mode active (PS2 display mode off, mode byte pinned to 1)");
    } else {
        logf("starting in stock 30 fps mode (DefaultFps=30)");
    }
    // the player sees the patch loaded, at which rate, or that part of it did
    // not go in (an unknown game version shows as the latter)
    if (g_installProblems[0]) {
        showNotice("Okami HD high-FPS patch: some fixes did not go in (see okami_hackfix.log)",
                   12000, true, true);
    } else if (!g_cfg.passthrough) {
        char note[160];
        const int rate = frameRateNow();
        const char* key = g_cfg.toggleVk ? g_cfg.toggleName : "no key";
        if (g_cfg.variableDt) {
            char mode[24] = "uncapped";
            if (rate > 0) {
                snprintf(mode, sizeof(mode), "%d fps", rate);
            }
            snprintf(note, sizeof(note), "Okami HD high-FPS patch: %s (%s: stock / variable dt)",
                     mode, key);
        } else {
            snprintf(note, sizeof(note), "Okami HD high-FPS patch: %d fps (%s: 30 / 60 / 120)",
                     rate, key);
        }
        showNotice(note, 5000, false, true);
    }
#ifdef OKAMI_TRACE
    installTickTrace();
    // NOTE: the body-state dispatcher hook (0x1C2880) is disabled: it hangs
    // the save loading screen. Only the motion-channel hook is safe there.
    installMotionTrace();
#endif
#ifdef OKAMI_DIAG
    installDiag();
#endif

    if (g_cfg.toggleVk && g_cfg.variableDt) {
        logf("press %s to toggle stock 30 fps and variable dt%s", g_cfg.toggleName,
             g_cfg.requireFocus ? " (game window must be focused)" : "");
    } else if (g_cfg.toggleVk) {
        logf("press %s to cycle 30 / 60 / 120 fps%s", g_cfg.toggleName,
             g_cfg.requireFocus ? " (game window must be focused)" : "");
    } else {
        logf("hotkey toggle disabled");
    }
    if (g_cfg.speedToggleVk) {
        logf("press %s to A/B the movement fixes", g_cfg.speedToggleName);
    }
    if (g_cfg.jumpToggleVk && g_cfg.fixJumpHeight) {
        logf("press %s to A/B the jump height fix", g_cfg.jumpToggleName);
    }
    if (g_cfg.timerToggleVk && g_cfg.fixActionTimers) {
        logf("press %s to A/B the action timer fix", g_cfg.timerToggleName);
    }
    if (g_cfg.phaseToggleVk && g_cfg.fixPhaseSteps) {
        logf("press %s to A/B the phase step fix", g_cfg.phaseToggleName);
    }

    uint32_t lastCounter = g_eng.frameCounter ? *g_eng.frameCounter : 0;
    LONG lastPresents = g_presentCount;
    LONGLONG lastStatus = qpc();
    float lastPos[3] = {0, 0, 0};
    bool havePos = false;
    double pathLen = 0.0;      // horizontal path length since the last status line
    double maxStep = 0.0;      // largest 100 ms horizontal displacement
    double lastStep = 0.0;     // most recent 100 ms horizontal displacement
    uint8_t lastState[2] = {0, 0};
    uint8_t peakState = 0;     // player state byte at the peak
    int sampleTick = 0;
    bool harnessKeyWasDown = false;
    double speedRing[10] = {0};   // 10 samples of 100 ms = the last second
    int speedIdx = 0;
    bool keyWasDown = false;
    bool drawKeyWasDown = false;
    bool markKeyWasDown = false;
    bool setKeyWasDown = false;
    bool speedKeyWasDown = false;
    bool jumpKeyWasDown = false;
    bool timerKeyWasDown = false;
    bool phaseKeyWasDown = false;
    bool integerKeyWasDown = false;
    LONGLONG lastMark = qpc();
    int markCount = 0;
    bool fixKeyWasDown = false;
    int lastFixStateMode = -1;  // 0 = 30, 1 = 60, 2 = 120; -1 forces a first dump
    for (;;) {
        // 100 Hz: fine enough for the jump tracker to land near the apex; the
        // speed readout below still averages over its own 100 ms grid
        Sleep(10);
        // hotkey (edge-triggered on the physical key state)
        if (g_cfg.toggleVk) {
            bool down = (GetAsyncKeyState((int)g_cfg.toggleVk) & 0x8000) != 0;
            if (down && !keyWasDown && (!g_cfg.requireFocus || gameHasFocus()) &&
                g_cfg.passthrough) {
                logf("F9 ignored: Passthrough=1, there is nothing patched to toggle");
            } else if (down && !keyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                // 30 -> 60 -> 120 -> 30; 120 only where the game's immediates
                // are the ones checkFpsImms knows (else 60 -> 30)
                int rung = frameRateNow();
                const bool enableVariableDt = g_cfg.variableDt && !g_fps60;
                const int next = g_cfg.variableDt
                                     ? (enableVariableDt ? (int)variableTargetHz() : 30)
                                     : rung == 30 ? 60 : (rung == 60 && g_fpsImmsOk) ? 120 : 30;
                setFrameRate(next, enableVariableDt);
                // the ladder follows g_fast120 below, in this same pass
                char note[96];
                if (next == 0) {
                    snprintf(note, sizeof(note), "Okami HD: uncapped");
                } else {
                    snprintf(note, sizeof(note), "Okami HD: %d fps%s", next,
                             next != 30 ? "" : enableVariableDt ? " (variable dt)"
                                                               : " (the game as shipped)");
                }
                showNotice(note, 2500);
                // remembered for the next launch, in okami_hackfix.ini only:
                // a development-era okami.ini keeps the start rate it names
                if (!g_cfg.iniLegacy && g_cfg.iniPath[0]) {
                    char v[8];
                    // DefaultFps still selects a startup mode. TargetFps stores the actual rate.
                    const int startup = enableVariableDt ? (g_cfg.defaultFps == 60 ? 60 : 120) : next;
                    snprintf(v, sizeof(v), "%d", startup);
                    if (!WritePrivateProfileStringA("Main", "DefaultFps", v, g_cfg.iniPath)) {
                        logf("F9: could not save DefaultFps=%s to %s (%lu)", v, g_cfg.iniPath,
                             GetLastError());
                    }
                }
                if (g_cfg.beep) {
                    MessageBeep(MB_OK);
                }
            }
            keyWasDown = down;
        }
        if (g_cfg.drawKeyVk) {
            bool down = (GetAsyncKeyState((int)g_cfg.drawKeyVk) & 0x8000) != 0;
            if (down && !drawKeyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                cycleDrawDistance();
            }
            drawKeyWasDown = down;
        }
        if (g_cfg.fixToggleVk && !g_cfg.passthrough) {
            bool down = (GetAsyncKeyState((int)g_cfg.fixToggleVk) & 0x8000) != 0;
            if (down && !fixKeyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                g_cfg.fixes = !g_cfg.fixes;
                InterlockedExchange(&g_fixesActive, (g_fps60 && g_cfg.fixes) ? 1 : 0);
                logf("fixes -> %s", g_cfg.fixes ? "on" : "off");
                updateOverlay();
                if (g_cfg.beep) {
                    MessageBeep(MB_ICONASTERISK);
                }
            }
            fixKeyWasDown = down;
        }
        if (g_cfg.setVk && g_setCount) {
            bool down = (GetAsyncKeyState((int)g_cfg.setVk) & 0x8000) != 0;
            if (down && !setKeyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                selectGateSet((g_activeSet + 1) % (g_setCount + 1));
                updateOverlay();
                if (g_cfg.beep) {
                    MessageBeep(MB_OK);
                }
            }
            setKeyWasDown = down;
        }
        if (g_cfg.speedToggleVk && !g_cfg.passthrough) {
            bool down = (GetAsyncKeyState((int)g_cfg.speedToggleVk) & 0x8000) != 0;
            if (down && !speedKeyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                LONG muted = InterlockedExchange(&g_speedFixMuted, g_speedFixMuted ? 0 : 1);
                logf("movement fixes -> %s", muted ? "on" : "off");
                if (!(g_cfg.variableDt && g_fcHooked)) {  // else the tick hook's
                    updateSpeedFix();
                    updateModeConstants();
                }
                logFixState("movement key");
                updateOverlay();
                if (g_cfg.beep) {
                    MessageBeep(MB_OK);
                }
            }
            speedKeyWasDown = down;
        }
        if (g_cfg.jumpToggleVk && g_cfg.fixJumpHeight && !g_cfg.passthrough) {
            bool down = (GetAsyncKeyState((int)g_cfg.jumpToggleVk) & 0x8000) != 0;
            if (down && !jumpKeyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                LONG muted = InterlockedExchange(&g_jumpFixMuted, g_jumpFixMuted ? 0 : 1);
                logf("jump height fix -> %s", muted ? "on" : "off");
                if (!(g_cfg.variableDt && g_fcHooked)) {  // else the tick hook's
                    updateSpeedFix();
                }
                logFixState("jump key");
                updateOverlay();
                if (g_cfg.beep) {
                    MessageBeep(MB_OK);
                }
            }
            jumpKeyWasDown = down;
        }
        if (g_cfg.timerToggleVk && g_cfg.fixActionTimers && !g_cfg.passthrough) {
            bool down = (GetAsyncKeyState((int)g_cfg.timerToggleVk) & 0x8000) != 0;
            if (down && !timerKeyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                InterlockedExchange(&g_timerFixMuted, g_timerFixMuted ? 0 : 1);
                logf("action timer fix -> %s", g_timerFixMuted ? "off" : "on");
                updateActionTimers();
                updateModeMultipliers();
                updateInputWindows();
                updateSlowFrame();
                logFixState("timer key");
                updateOverlay();
                if (g_cfg.beep) {
                    MessageBeep(MB_OK);
                }
            }
            timerKeyWasDown = down;
        }
        if (g_cfg.phaseToggleVk && g_cfg.fixPhaseSteps && !g_cfg.passthrough) {
            bool down = (GetAsyncKeyState((int)g_cfg.phaseToggleVk) & 0x8000) != 0;
            if (down && !phaseKeyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                InterlockedExchange(&g_phaseFixMuted, g_phaseFixMuted ? 0 : 1);
                logf("phase steps and decay -> %s", g_phaseFixMuted ? "stock" : "real time");
                updateConstPools();
                logFixState("phase key");
                updateOverlay();
                if (g_cfg.beep) {
                    MessageBeep(MB_OK);
                }
            }
            phaseKeyWasDown = down;
        }
        if (g_cfg.integerToggleVk && g_cfg.fixIntegerSkips && !g_cfg.passthrough) {
            bool down = (GetAsyncKeyState((int)g_cfg.integerToggleVk) & 0x8000) != 0;
            if (down && !integerKeyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                InterlockedExchange(&g_integerFixMuted, g_integerFixMuted ? 0 : 1);
                logFixState("integer key");
                updateOverlay();
                if (g_cfg.beep) {
                    MessageBeep(MB_OK);
                }
            }
            integerKeyWasDown = down;
        }
        if (g_cfg.harnessVk) {
            bool down = (GetAsyncKeyState((int)g_cfg.harnessVk) & 0x8000) != 0;
            if (down && !harnessKeyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                harnessStart();
                if (g_cfg.beep) {
                    MessageBeep(MB_OK);
                }
            }
            harnessKeyWasDown = down;
        }
        // Watchdog. A run is ended by the tick callback, so anything that stops
        // the player's state dispatcher from being called -- a menu, a cutscene,
        // a load -- leaves the run active forever with the overlay stuck mid
        // script. Give it the script's length plus three seconds and then bin it.
        if (g_harnessActive && g_harnessStart) {
            double aliveMs = (double)(qpc() - g_harnessStart) * 1000.0 / (double)g_qpcFreq;
            if (aliveMs > (double)g_scriptTotalMs + 3000.0) {
                logf("harness: run did not finish within %.0f ms of its %u ms script --"
                     " the player update stopped being called (menu, cutscene or load)."
                     " Discarded.", aliveMs, g_scriptTotalMs);
                InterlockedExchange(&g_harnessAbort, 1);
                InterlockedExchange(&g_harnessActive, 0);
                InterlockedExchange(&g_harnessDone, 1);
                harnessReleasePad();
            }
        }
        if (InterlockedExchange(&g_harnessDone, 0)) {
            harnessReport();
            if (g_cfg.beep) {
                MessageBeep(MB_ICONASTERISK);
            }
        }
        if (g_cfg.markVk) {
            bool down = (GetAsyncKeyState((int)g_cfg.markVk) & 0x8000) != 0;
            if (down && !markKeyWasDown && (!g_cfg.requireFocus || gameHasFocus())) {
                LONGLONG now = qpc();
                double secs = (double)(now - lastMark) / (double)g_qpcFreq;
                lastMark = now;
                markCount++;
                logf("==== MARK %d (%.1f s since the previous mark) ====", markCount, secs);
                logGateStats(secs > 0.001 ? secs : 1.0);
                if (g_cfg.beep) {
                    MessageBeep(MB_ICONEXCLAMATION);
                }
            }
            markKeyWasDown = down;
        }
#ifdef OKAMI_TRACER
        tracerPoll();
#endif
        if (g_fps60) {
            // keep mode=1 (60 fps engine config) and the present hook alive
            *(volatile uint8_t*)g_eng.modeByte = 1;
            installPresentHook();
            checkPresentHookAlive();
        }
        // the shadow mode stub at the memset's return point ran: the engine
        // start cleared its frame block after the install
        if (g_shCave && ((volatile uint8_t*)g_shCave)[1]) {
            ((volatile uint8_t*)g_shCave)[1] = 0;
            logf("shadow mode: frame block cleared (engine start after the install); the memset"
                 " stub ran, real mode=%u shadow=%u",
                 (unsigned)*(volatile uint8_t*)g_eng.modeByte, (unsigned)*g_shadowMode);
        }
        // 30 fps mode is left entirely to the game: its own writers (restored
        // to 2) and menu code (which uses 1) manage the byte as in stock
        // player sampling: every pass for the jump tracker, every tenth for
        // the 10 Hz speed readout
        float pos[3];
        uint8_t st[2];
        bool havePlayer = playerPos(pos, st);
        if (havePlayer) {
            trackWindup(g_plWindup, g_plLaunch);
            trackJump(pos[1], g_plVel[3], st);
        }
        if (++sampleTick >= 10) {
            sampleTick = 0;
            if (havePlayer) {
                if (havePos) {
                    double dx = pos[0] - lastPos[0], dz = pos[2] - lastPos[2];
                    double d = sqrt(dx * dx + dz * dz);
                    lastStep = d;
                    if (d < 300.0) {  // ignore warps
                        pathLen += d;
                        if (d > maxStep) {
                            maxStep = d;
                            peakState = st[1];
                        }
                    }
                }
                lastPos[0] = pos[0];
                lastPos[1] = pos[1];
                lastPos[2] = pos[2];
                lastState[0] = st[0];
                lastState[1] = st[1];
                havePos = true;
            } else {
                havePos = false;
            }
            // rolling 1 s speed for the overlay
            {
                double step = 0.0;
                if (havePos && lastStep < 300.0) {
                    step = lastStep;
                }
                speedRing[speedIdx] = step;
                speedIdx = (speedIdx + 1) % 10;
                double sum = 0.0;
                for (int i = 0; i < 10; i++) {
                    sum += speedRing[i];
                }
                InterlockedExchange(&g_liveSpeed, (LONG)sum);
                // per-sample trace for comparing movement speeds between modes
                if (g_cfg.speedLog && step > 0.5) {
                    logf("spd %6.1f/s st=%02X/%02X sub=%u chg=%u anim=%.3f fps=%d fix=%d vel=%.3f",
                         step * 10.0, lastState[0], lastState[1], (unsigned)g_plSub,
                         (unsigned)g_plCharge, (double)g_plAnimRate, g_fps60 ? 60 : 30,
                         (g_playerScale && *g_playerScale < 0.99f) ? 1 : 0, (double)g_plVel[0]);
                }
            }
        }
        applyFpsLadder(g_fast120 && g_fps60 != 0);
        applyEngineCap();
        if (!(g_cfg.variableDt && g_fcHooked)) {
            // under VariableDt the tick hook keeps these, per tick
            updateSpeedFix();
            updateModeConstants();
        }
        updateModeMultipliers();
        updateActionTimers();
        updateInputWindows();
        updateSlowFrame();
        updateConstPools();
        paceLog(qpc());
        workLog(qpc(), false);
        fogLog(qpc(), false);
        popInUpdate(qpc());
        popInLog(qpc(), false);
        popRoomLog();
        renderResolutionLog();
        nativeLabelPoll();
        sceneTick(qpc());
        // after every mode change, once all of the above have settled, say what
        // is actually armed -- a log that shows a toggle but not its outcome is
        // how a muted fix survived a whole session unnoticed
        {
            int modeNow = (g_fps60 ? (g_fpsImmsFast ? 2 : 1) : 0);
            if (modeNow != lastFixStateMode) {
                lastFixStateMode = modeNow;
                logFixState("fps mode");
            }
        }
        // rolling tick/present rate for the overlay, about once a second
        {
            static LONGLONG rateAt = 0;
            static uint32_t rateCounter = 0;
            static LONG ratePresents = 0;
            LONGLONG nowR = qpc();
            uint32_t cNow = g_eng.frameCounter ? *g_eng.frameCounter : 0;
            if (rateAt == 0) {
                rateAt = nowR;
                rateCounter = cNow;
                ratePresents = g_presentCount;
            } else if (nowR - rateAt >= g_qpcFreq) {
                double secs = (double)(nowR - rateAt) / (double)g_qpcFreq;
                LONG pr = g_presentCount;
                InterlockedExchange(
                    &g_liveTicks, (LONG)((double)(uint32_t)(cNow - rateCounter) / secs * 10.0));
                InterlockedExchange(
                    &g_livePresents, (LONG)((double)(pr - ratePresents) / secs * 10.0));
                rateAt = nowR;
                rateCounter = cNow;
                ratePresents = pr;
            }
        }
        pollLoadingWatch(qpc());
        pollBrushWatch(qpc());
        pollEnemyWatch(qpc());
        pollMenuTransitions(qpc());
        updateOverlay();
        if (g_cfg.statusInterval > 0) {
            LONGLONG now = qpc();
            if (now - lastStatus >= g_cfg.statusInterval * g_qpcFreq) {
                double secs = (double)(now - lastStatus) / (double)g_qpcFreq;
                measureIntegerSkips(now);
                measureDayClock(now);
                measureWorldAnims(now);
                measureTaskWaits(now);
                uint32_t c = g_eng.frameCounter ? *g_eng.frameCounter : 0;
                LONG p = g_presentCount;
                // player position and horizontal speed, so a walk test in each
                // mode measures game speed objectively
                char posInfo[192] = "";
                // anything muted by an A/B key is named here, so a status line
                // on its own is enough to know whether a measurement is valid
                char mutedInfo[64] = "";
                {
                    size_t mn = 0;
                    const struct { volatile LONG* f; const char* n; } kMutes[] = {
                        {&g_speedFixMuted, "movement"}, {&g_jumpFixMuted, "jump"},
                        {&g_timerFixMuted, "timers"},   {&g_phaseFixMuted, "phase"},
                    };
                    for (auto& mu : kMutes) {
                        if (*mu.f) {
                            mn += (size_t)snprintf(mutedInfo + mn, sizeof(mutedInfo) - mn,
                                                   "%s%s", mn ? "," : " MUTED=", mu.n);
                        }
                    }
                }
                // pos/st are the sample taken at the top of this pass
                if (havePlayer) {
                    snprintf(posInfo, sizeof(posInfo),
                             " player=(%.0f %.0f %.0f) path=%.1f/s peak=%.1f/s@%02X st=%02X/%02X fixes=%s%s",
                             (double)pos[0], (double)pos[1], (double)pos[2], pathLen / secs,
                             maxStep * 10.0, peakState, st[0], st[1],
                             g_fixesActive ? "on" : "off", mutedInfo);
                }
                char setInfo[32] = "";
                if (g_setCount) {
                    snprintf(setInfo, sizeof(setInfo), " set=%d/%d", g_activeSet, g_setCount);
                }
                pathLen = 0.0;
                maxStep = 0.0;
                char watchInfo[200] = "";
                if (g_cfg.watchBytes[0]) {
                    size_t wn = 0;
                    const char* wp = g_cfg.watchBytes;
                    while (*wp && wn + 16 < sizeof(watchInfo)) {
                        while (*wp == ' ' || *wp == ',') {
                            wp++;
                        }
                        if (!*wp) {
                            break;
                        }
                        char* endp = nullptr;
                        unsigned long rva = strtoul(wp, &endp, 16);
                        if (endp == wp) {
                            break;
                        }
                        wp = endp;
                        uint8_t* addr = g_eng.main + rva;
                        if (readableRange(addr, 1)) {
                            wn += (size_t)snprintf(watchInfo + wn, sizeof(watchInfo) - wn,
                                                   "%s%lX=%02X", wn ? " " : " watch=", rva,
                                                   *(volatile uint8_t*)addr);
                        }
                    }
                }
                if (g_fixesActive) {
                    char tk[256] = "";
                    size_t tn = 0;
                    for (int i = 0; i < g_taskClassCount && tn + 40 < sizeof(tk); i++) {
                        if (g_taskClasses[i].skipped) {
                            tn += (size_t)snprintf(tk + tn, sizeof(tk) - tn, " %s:%u/%u",
                                                   g_taskClasses[i].name,
                                                   g_taskClasses[i].skipped,
                                                   g_taskClasses[i].steps);
                            g_taskClasses[i].skipped = 0;
                            g_taskClasses[i].steps = 0;
                        }
                    }
                    if (tk[0]) {
                        logf("half-rate:%s", tk);
                    }
                }
                logGateStats(secs);
                char fp[64];
                fixFingerprint(fp, sizeof(fp));
                // the stock game's mode, while the real byte is pinned, and the
                // ticks per step of the frame counter copies (S, and U for the
                // elapsed windows) with the per-tick hook's calls per second
                // the hook's calls since the previous status line, taken on
                // every line: the line omits them with the patch off (F9), and
                // a count taken only when shown averaged the whole 30 fps
                // stretch into the first rate back (hook=197.0/s at 58.7 ticks/s)
                static LONG lastFcTicks = 0;
                LONG fcTicksNow = g_fcTicks;
                double hookRate = (double)(fcTicksNow - lastFcTicks) / secs;
                lastFcTicks = fcTicksNow;
                char shadowInfo[96] = "";
                if (g_shadowOn) {
                    size_t u = (size_t)snprintf(shadowInfo, sizeof(shadowInfo),
                                                " shadow=%u phaseN=%u stepsN=%ld",
                                                (unsigned)*g_shadowMode,
                                                (unsigned)(g_fcHooked ? g_fcs.sN : g_slowN),
                                                (long)g_poolN);
                    if (g_fcHooked) {
                        snprintf(shadowInfo + u, sizeof(shadowInfo) - u, " clockU=%u hook=%.1f/s",
                                 (unsigned)g_fcs.uN, hookRate);
                    }
                }
                logf("status: %.1f ticks/s, %.1f presents/s (cfg fps=%u tscale=%.3f "
                     "mode=%u%s ps2=%u) %s %s%s%s%s",
                     (double)(c - lastCounter) / secs, (double)(p - lastPresents) / secs,
                     (unsigned)*(volatile uint8_t*)g_eng.fpsByte,
                     g_eng.timeScale ? (double)*(volatile float*)g_eng.timeScale : 0.0,
                     (unsigned)*(volatile uint8_t*)g_eng.modeByte, shadowInfo,
                     (unsigned)g_eng.isPs2Disp(), g_fps60 ? "60fps mode" : "30fps mode",
                     fp, posInfo, setInfo, watchInfo);
                lastCounter = c;
                lastPresents = p;
                lastStatus = now;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// DirectInput8 forwarding
// ---------------------------------------------------------------------------

typedef HRESULT(WINAPI* DirectInput8CreateFn)(HINSTANCE, DWORD, REFIID, LPVOID*,
                                              LPUNKNOWN);
static DirectInput8CreateFn g_realDirectInput8Create = nullptr;
static HMODULE g_realDinput8Module = nullptr;

extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(
    HINSTANCE hinst, DWORD version, REFIID riidltf, LPVOID* ppvOut,
    LPUNKNOWN punkOuter) {
    if (!g_realDirectInput8Create) {
        return E_FAIL;  // DIERR_GENERIC equivalent; init logged the cause
    }
    const HRESULT hr = g_realDirectInput8Create(hinst, version, riidltf, ppvOut, punkOuter);
    // the engine's device scan, answered from a list (see "The engine's
    // device scan"): only the wide interface flower_kernel asks for
    if (SUCCEEDED(hr) && ppvOut && *ppvOut && !punkOuter && g_cfg.fixDeviceScan &&
        !g_cfg.passthrough && IsEqualGUID(riidltf, kIidDirectInput8W)) {
        void* w = devScanWrap(*ppvOut);
        if (w) {
            *ppvOut = w;
            devNotifyStart();
        }
    }
    return hr;
}

// ---------------------------------------------------------------------------
// DllMain
// ---------------------------------------------------------------------------

static void init() {
    LARGE_INTEGER f;
    if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
        g_qpcFreq = f.QuadPart;
    }
    g_startTicks = qpc();

    // our own directory (== game folder): config + log live there
    char path[MAX_PATH];
    if (GetModuleFileNameA(g_ourInstance, path, MAX_PATH) == 0) {
        GetModuleFileNameA(nullptr, path, MAX_PATH);
    }
    char* slash = strrchr(path, '\\');
    if (slash) {
        slash[1] = 0;
    } else {
        path[0] = 0;
    }
    strncpy(g_baseDir, path, sizeof(g_baseDir) - 1);

    char logPath[MAX_PATH];
    snprintf(logPath, sizeof(logPath), "%sokami_hackfix.log", g_baseDir);
    // Keep the previous run. A test is usually "that was fine, I changed one
    // thing, now it is not", and the run being compared against is exactly the
    // one that opening this file in "w" would have thrown away.
    {
        char prevPath[MAX_PATH];
        snprintf(prevPath, sizeof(prevPath), "%sokami_hackfix.prev.log", g_baseDir);
        remove(prevPath);
        rename(logPath, prevPath);
    }
    g_log = fopen(logPath, "w");
    if (!g_log) {
        g_log = fopen("okami_hackfix.log", "w");
    }
    // The build stamp ties a log to the binary that produced it. Without it a
    // run started before the DLL was replaced reads exactly like a run started
    // after, which is a silent way to spend an evening testing the old build.
    // The wall clock anchors the relative timestamps to when the game was
    // actually played.
    {
        SYSTEMTIME st;
        GetLocalTime(&st);
        logf("Okami HD high-FPS patch v" OKAMI_HACKFIX_VERSION " starting"
             " (built " __DATE__ " " __TIME__ " %s)"
             " at %04u-%02u-%02u %02u:%02u:%02u local -- t=0.000 is this moment",
#if defined(__clang__)
             "clang",
#elif defined(_MSC_VER)
             "msvc",
#else
             "gcc",
#endif
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    }
    // the caves' first chunk, before the game's allocations crowd main.dll
    // (see allocNear)
    primeNearPool();
    if (g_nearChunkCount) {
        nearLogPool("DllMain");
    } else {
        logf("caves: main.dll not mapped yet; %s", g_ldrCookie
                                                       ? "the loader will say when it is"
                                                       : "no loader notification, the watcher "
                                                         "will reserve them");
    }
    loadConfig();
#ifdef OKAMI_TRACER
    {
        // The records must describe the stock game, and only in the stock game
        // does the mode byte say which context (30 or 60 Hz) each tick ran in.
        // So this build is Passthrough whatever the ini says, and the overlay
        // is how the route is followed, so it is always on.
        char ini[MAX_PATH];
        snprintf(ini, sizeof(ini), "%sokami.ini", g_baseDir);
        tracerLoadConfig(ini);
        g_cfg.passthrough = true;
        g_cfg.overlay = true;
        logf("TRACER BUILD: Passthrough and Overlay forced on");
    }
#endif
    kernelPoolAtStart();  // before flower_kernel's DllMain makes its default heap
    AddVectoredExceptionHandler(0, exceptionLogger);  // last in line, log only

    char realPath[MAX_PATH];
    if (g_cfg.proxyDll[0]) {
        if (strchr(g_cfg.proxyDll, ':') || g_cfg.proxyDll[0] == '\\') {
            strncpy(realPath, g_cfg.proxyDll, sizeof(realPath) - 1);
            realPath[sizeof(realPath) - 1] = 0;
        } else {
            snprintf(realPath, sizeof(realPath), "%s%s", g_baseDir, g_cfg.proxyDll);
        }
    } else {
        GetSystemDirectoryA(realPath, MAX_PATH);
        strncat(realPath, "\\dinput8.dll", sizeof(realPath) - strlen(realPath) - 1);
    }
    HMODULE real = LoadLibraryA(realPath);
    if (!real) {
        logf("FATAL: cannot load %s (err %lu)", realPath, (unsigned long)GetLastError());
        return;
    }
    g_realDinput8Module = real;
    g_realDirectInput8Create =
        (DirectInput8CreateFn)GetProcAddress(real, "DirectInput8Create");
    if (!g_realDirectInput8Create) {
        logf("FATAL: DirectInput8Create not found in %s", realPath);
        return;
    }
    logf("forwarding DirectInput8Create to %s", realPath);

    HANDLE h = CreateThread(nullptr, 0, watcherThread, nullptr, 0, nullptr);
    if (h) {
        CloseHandle(h);
    } else {
        logf("FATAL: watcher thread creation failed (err %lu)",
             (unsigned long)GetLastError());
    }
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            g_ourInstance = hinst;
            DisableThreadLibraryCalls(hinst);
            init();
            break;
        case DLL_PROCESS_DETACH:
            if (!reserved) {
                unprimeNearPool();  // unloaded early: the loader must not call back into us
            }
#ifdef OKAMI_TRACER
            tracerAtExit();
#endif
            if (g_timePeriodSet) {
                timeEndPeriod(1);
            }
            // At process exit (reserved set) the other threads are gone, and one
            // may have died inside logf holding g_logLock or the log FILE's own
            // lock (fclose takes it): waiting on either would hang the exit.
            // logf flushes every line, so the file is complete; Windows closes
            // it. Only an early unload (FreeLibrary) closes it here.
            if (reserved) {
                break;
            }
            AcquireSRWLockExclusive(&g_logLock);
            if (g_log) {
                fclose(g_log);
                g_log = nullptr;
            }
            ReleaseSRWLockExclusive(&g_logLock);
            break;
        default:
            break;
    }
    return TRUE;
}
