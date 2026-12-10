#pragma once
// Exact triggers: equality tests on per-tick clocks, kept to one firing each
// when a tick is worth a fraction of a stock tick. tools/gen_exact_triggers.py
// writes exact_triggers.h and documents the 15 sites.
//
// The event script's cut clock (main+135537) installs at every rate: it took
// world_anims.h's objects `lin` literal over, so at a fixed rate it adds the
// same 1/N that literal held. Under VariableDt it lands on every integer
// keyframe and carries the rest. The other sites run their displaced
// instructions unchanged while the pool's ACTIVE byte is 0, which it is at
// every fixed rate.

static constexpr int kEtSites = (int)(sizeof(kExactTriggerSites) / sizeof(kExactTriggerSites[0]));
static_assert(kEtSites == 15, "exact trigger sites");
static_assert(kExactTriggersDataOffset + sizeof(kExactTriggerCode) <= kExactTriggersPoolSize,
              "exact trigger code");
static uint8_t* g_etPool = nullptr;
static bool g_etReady = false;
static float g_exactCutStep = 1.0f;     // fixed rate: the objects group's 1/N
static float g_exactCutS = 1.0f;        // VariableDt: the objects group's share of a stock tick
static bool g_exactCutActive = false;   // VariableDt with the objects group paced
static bool g_exactTestNoSnap = false;  // OkamiExactTriggersSelfTest's break only
static volatile LONG g_etSnaps = 0;     // integer keyframes landed on, for the log

struct ExactCutEntry {
    void* vm;
    int32_t cut;
    float last;
    double r;
};
struct ExactAgeEntry {
    void* key;
    float last;
    double r;
};
static ExactCutEntry g_exactCuts[4] = {};
static ExactAgeEntry g_exactAges[64] = {};
static unsigned g_exactCutNext = 0, g_exactAgeNext = 0;

// t + r + step, but a step that passes an integer stops on it and carries the
// rest (at most 4 stock ticks) into the next call. Every integer is reached
// exactly once, even across a long hitch.
static float exactAdvance(float t, double& r, double step) {
    const double raw = (double)t + r + step;
    const double base = floor((double)t);
    if (step > 0.0 && !g_exactTestNoSnap && floor(raw) > base) {
        const double k = base + 1.0;
        r = std::clamp(raw - k, 0.0, 4.0);
        InterlockedIncrement(&g_etSnaps);
        return (float)k;
    }
    r = 0.0;
    return (float)raw;
}

static void* exactKey(const ExactCutEntry& e) { return e.vm; }
static void* exactKey(const ExactAgeEntry& e) { return e.key; }

// The key's entry, else a free one, else the next in turn. The game thread
// alone calls the helpers.
template <typename Entry, unsigned N>
static Entry& exactSlot(Entry (&table)[N], unsigned& next, void* key, bool& match) {
    for (Entry& e : table) {
        if (key && exactKey(e) == key) {
            match = true;
            return e;
        }
    }
    match = false;
    for (Entry& e : table) {
        if (!exactKey(e)) {
            return e;
        }
    }
    return table[next++ % N];
}

// EventVm_StepCut's nextTime = time + 1 (rcx = vm, xmm1 = time, r8d = cut).
extern "C" float exactStepCut(void* vm, float t, int32_t cut) {
    if (!g_cfg.variableDt) {
        return t + g_exactCutStep;  // world_anims.h's objects literal: 1/N
    }
    bool match = false;
    ExactCutEntry& e = exactSlot(g_exactCuts, g_exactCutNext, vm, match);
    float out;
    if (!g_exactCutActive) {
        // Stock pace (F9 at 30, the group off): back onto the integer grid.
        const double base = floor((double)t);
        out = base != (double)t ? (float)(base + 1.0) : t + 1.0f;
        e.r = 0.0;
    } else {
        if (!match || cut != e.cut || t != e.last || t == -1.0f) {
            e.r = 0.0;
        }
        out = exactAdvance(t, e.r, (double)g_exactCutS);
    }
    e.vm = vm;
    e.cut = cut;
    e.last = out;
    return out;
}

// A boss sub-object's age += the actor step (rcx = sub-object, xmm1 = age,
// xmm2 = step). Reached only while ACTIVE.
extern "C" float exactStepAge(void* key, float t, float step) {
    bool match = false;
    ExactAgeEntry& e = exactSlot(g_exactAges, g_exactAgeNext, key, match);
    if (!match || t != e.last || t <= 0.0f) {
        e.r = 0.0;
    }
    const float out = exactAdvance(t, e.r, (double)step);
    e.key = key;
    e.last = out;
    return out;
}

// The half step the motion advance 4B9C80 reads this tick: through its
// select (mode_constants.h may point it at the patch's own value) while the
// mode byte is 1, else 1.0.
static float exactMotionHalf() {
    const uint8_t* sel = g_eng.main + kExactTriggersSelectRva;
    if (*(volatile const uint8_t*)(g_eng.main + kExactTriggersModeByteRva) != 1) {
        return 1.0f;
    }
    int32_t disp;
    memcpy(&disp, sel + 4, sizeof(disp));
    return *(volatile const float*)(sel + 8 + disp);
}

// From the per-tick hook, after the world animations' update.
static void updateExactTriggers(bool dupFrame) {
    (void)dupFrame;  // a duplicate tick keeps the clock's scale, as the world animations do
    const unsigned stockHz = worldAnimsStockHz(kWaGroupObjects);
    g_exactCutStep = 1.0f / (float)worldAnimsN(stockHz);
    g_exactCutActive = g_cfg.variableDt && stockHz != 0;
    g_exactCutS = !g_exactCutActive ? 1.0f : stockHz == 60 ? g_frameClock.s60 : g_frameClock.s30;
    volatile uint8_t* p = g_etPool;
    if (!p) {
        return;
    }
    const bool clockActive = g_fps60 != 0 && !g_cfg.passthrough;
    const bool active = g_etReady && g_cfg.variableDt && clockActive && g_fcHooked && !g_fcStranded;
    *(volatile float*)(p + kExactTriggersMotion) = exactMotionHalf();
    p[kExactTriggersActive] = active;
}

static const char* exactTriggerState() {
    if (g_cfg.passthrough) return "off";
    if (!g_etReady) return "NOT INSTALLED";
    return g_etPool[kExactTriggersActive] ? "on" : "stock";
}

static void installExactTriggers() {
    if (g_cfg.passthrough || !g_eng.main || g_etPool) {
        return;
    }
    if (!g_fcHooked || g_fcStranded) {
        logf("exact triggers: shared tick hook unavailable, not patched (cutscenes keep "
             "the stock clock)");
        return;
    }
    for (const auto& s : kExactTriggerSites) {
        if (memcmp(g_eng.main + s.rva, s.orig, s.len)) {
            logf("exact triggers: main+%X differs from main.dll sha1 %s, not patched", s.rva,
                 EXACT_TRIGGERS_MAIN_SHA1);
            return;
        }
    }
    uint8_t* pool = allocNear(g_eng.main, kExactTriggersPoolSize);
    if (!pool) {
        logf("exact triggers: no reachable pool, not patched");
        return;
    }
    memcpy(pool + kExactTriggersDataOffset, kExactTriggerCode, sizeof(kExactTriggerCode));
    const uint64_t cutFn = (uint64_t)(uintptr_t)&exactStepCut;
    const uint64_t ageFn = (uint64_t)(uintptr_t)&exactStepAge;
    memcpy(pool + kExactTriggersFnCut, &cutFn, sizeof(cutFn));
    memcpy(pool + kExactTriggersFnAge, &ageFn, sizeof(ageFn));
    *(float*)(pool + kExactTriggersMotion) = 1.0f;
    pool[kExactTriggersActive] = 0;
    bool ok = true;
    for (const auto& f : kExactTriggerFixups) {
        ok &= putRel32(pool + f.next, g_eng.main + f.target, pool + f.field);
    }
    uint8_t jumps[kEtSites][sizeof(kExactTriggerSites[0].orig)];
    GroupWrite writes[kEtSites];
    for (int i = 0; i < kEtSites; i++) {
        const auto& s = kExactTriggerSites[i];
        memset(jumps[i], 0xCC, s.len);
        jumps[i][0] = 0xE9;
        ok &= putRel32(g_eng.main + s.rva + 5, pool + s.stub, jumps[i] + 1);
        writes[i] = {g_eng.main + s.rva, jumps[i], s.orig, s.len};
    }
    if (!ok || !FlushInstructionCache(GetCurrentProcess(), pool, kExactTriggersPoolSize)) {
        freeNear(pool);
        logf("exact triggers: could not prepare the pool, not patched");
        return;
    }
    // The cut clock's step before any jump exists, as world_anims.h's
    // literal would hold it now.
    updateExactTriggers(false);
    int kept = 0;
    for (int attempt = 0; attempt < 32; attempt++) {
        bool safe = suspendOthers();
        for (int t = 0; t < g_susCount && safe; t++) {
            for (const auto& s : kExactTriggerSites) {
                const DWORD64 start = (DWORD64)(g_eng.main + s.rva);
                if (g_susRip[t] > start && g_susRip[t] < start + s.len) {
                    safe = false;
                    break;
                }
            }
        }
        if (!safe) {
            resumeOthers();
            Sleep(1);
            continue;
        }
        for (const auto& s : kExactTriggerSites) {
            safe &= memcmp(g_eng.main + s.rva, s.orig, s.len) == 0;
        }
        if (safe) {
            kept = writeGroup(writes, kEtSites);
            g_etReady = kept == kEtSites;
            g_etPool = kept ? pool : nullptr;
        }
        resumeOthers();
        break;
    }
    // A failed rollback leaves its jumps on a live pool with ACTIVE at 0:
    // those stubs run the stock instructions and the cut clock the literal's step.
    if (!kept) {
        freeNear(pool);
    }
    logf("exact triggers: %d/%d sites installed, %s", kept, kEtSites,
         g_etReady ? "ready" : "inactive");
}

// Offline: map the game image without running its code. The real installers,
// tick hook, rate toggle and helpers run here. tools/verify_exact_triggers.py
// replays the helpers' calls against its own model and runs the stubs in
// Unicorn. breakMode 1 turns the integer landing off (the verifier must fail).
extern "C" __declspec(dllexport) int OkamiExactTriggersSelfTest(const char* mainPath,
                                                               const char* outDir, int breakMode) {
    char path[MAX_PATH];
    auto open = [&](const char* name, const char* mode) {
        snprintf(path, sizeof(path), "%s\\%s", outDir, name);
        return fopen(path, mode);
    };
    FILE* rep = open("report.txt", "w");
    if (!rep) {
        return 2;
    }
    HMODULE m = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    g_eng.main = (uint8_t*)m;
    uint8_t* tick = m ? (uint8_t*)GetProcAddress(m, "?flower_tick@@YA_NXZ") : nullptr;
    if (!tick || !resolveFrameConfig(tick) || !g_eng.frameCounter ||
        g_eng.modeByte != g_eng.main + kExactTriggersModeByteRva) {
        fprintf(rep, "FAIL load or resolve\n");
        fclose(rep);
        return 1;
    }
    g_cfg.passthrough = false;
    g_cfg.variableDt = false;
    g_cfg.fixWorldAnims = true;
    g_cfg.fixObjectAnims = g_cfg.fixEnemyClocks = true;
    g_cfg.fixFrameClocks = true;
    g_cfg.fixModeConstants = true;
    g_cfg.fixModeMultipliers = true;
    installFrameClocks();
    installShadowMode();
    installModeConstants();
    installModeMultipliers();
    installWorldAnims();
    if (!g_fcHooked || !g_shadowOk || !g_waReady || !g_modeSelectsPatched) {
        fprintf(rep, "FAIL prerequisite install\n");
        fclose(rep);
        return 1;
    }
    int fails = 0;
    // Fail each write once, then strand a prefix: the pool stays live, inactive.
    g_faultLoop = true;
    for (int i = 0; i < kEtSites; i++) {
        g_writeCount = 0;
        g_writeFailAt = i;
        installExactTriggers();
        g_writeFailAt = -1;
        fails += g_etReady || g_etPool != nullptr;
        for (const auto& s : kExactTriggerSites) {
            fails += memcmp(g_eng.main + s.rva, s.orig, s.len) != 0;
        }
    }
    g_writeCount = 0;
    g_writeFailAt = kEtSites - 1;
    g_writeFailRest = true;
    installExactTriggers();
    g_writeFailAt = -1;
    g_writeFailRest = false;
    fails += g_etReady || g_etPool == nullptr;
    if (g_etPool) {
        g_cfg.variableDt = true;
        g_fps60 = 1;
        updateExactTriggers(false);
        fails += g_etPool[kExactTriggersActive] != 0;  // stranded: never active
        g_cfg.variableDt = false;
        g_fps60 = 0;
        bool restored = true;
        for (const auto& s : kExactTriggerSites) {
            restored &= writeProtected(g_eng.main + s.rva, s.orig, s.len);
        }
        if (restored) {
            freeNear(g_etPool);
            g_etPool = nullptr;
        }
        fails += !restored;
    }
    g_faultLoop = false;
    installExactTriggers();
    if (!g_etReady) {
        fprintf(rep, "FAIL install\n");
        fclose(rep);
        return 1;
    }
    fprintf(rep, "main %p\npool %p\n", (void*)m, (void*)g_etPool);
    if (FILE* f = open("pool.bin", "wb")) {
        fails += fwrite(g_etPool, 1, kExactTriggersPoolSize, f) != kExactTriggersPoolSize;
        fclose(f);
    } else fails++;
    if (FILE* f = open("sites.bin", "wb")) {
        for (const auto& s : kExactTriggerSites) {
            fails += fwrite(g_eng.main + s.rva, 1, s.len, f) != s.len;
        }
        fclose(f);
    } else fails++;
    FILE* csv = open("ticks.csv", "w");
    if (!csv) {
        fclose(rep);
        return 2;
    }
    g_exactTestNoSnap = breakMode == 1;
    static uint8_t ps2Display;
    g_eng.setPs2Disp = +[](uint8_t on) { ps2Display = on; };
    auto* divider = (volatile uint32_t*)(g_eng.modeByte - 9);
    auto* shift = (volatile uint32_t*)(g_eng.modeByte - 5);
    auto* fps = (volatile uint8_t*)g_eng.fpsByte;
    auto* mode = (volatile uint8_t*)g_eng.modeByte;
    auto* counter = (volatile uint32_t*)g_eng.frameCounter;
    g_qpcFreq = 600000000;
    g_fcTestQpc = g_qpcFreq;
    *counter = 0;
    *mode = 2;
    g_fps60 = 0;
    memset(g_exactCuts, 0, sizeof(g_exactCuts));
    memset(g_exactAges, 0, sizeof(g_exactAges));

    // The simulated game: two event VMs stepping their cut clocks (time =
    // the last nextTime), three boss sub-objects ageing at speeds 1, 0.5 and
    // 0.25 (slow motion) and respawning at 40.
    static uint8_t vms[2][64], subs[3][64];
    struct CutSim { float t; int32_t cut; } cuts[2] = {{0.0f, 0}, {-1.0f, 3}};
    float ages[3] = {0.0f, 0.0f, 0.0f};
    const float speeds[3] = {1.0f, 0.5f, 0.25f};
    auto bits = [](float f) { uint32_t u; memcpy(&u, &f, 4); return u; };
    fprintf(csv, "row,case,i,vdt,fps60,stock,objhz,s30,s60,cut_active,cut_s,cut_step,active,"
                 "motion,dup\n");
    int tickNo = 0;
    auto runTick = [&](const char* name, int64_t dt, bool dup, uint8_t stock) {
        *divider = stock == 1 ? 2 : 4;
        *shift = stock == 1 ? 1 : 0;
        *fps = stock == 1 ? 60 : 30;
        *mode = stock;
        if (g_shadowOn) *g_shadowMode = stock;
        if (!dup) *counter = *counter + 1;
        g_fcTestQpc += dt;
        updateModeMultipliers();
        frameClockOnTick();
        const float motion = *(float*)(g_etPool + kExactTriggersMotion);
        fprintf(csv, "tick,%s,%d,%d,%ld,%u,%u,%08X,%08X,%d,%08X,%08X,%u,%08X,%d\n", name, tickNo,
                g_cfg.variableDt, g_fps60, stock, worldAnimsStockHz(kWaGroupObjects),
                bits(g_frameClock.s30), bits(g_frameClock.s60), g_exactCutActive,
                bits(g_exactCutS), bits(g_exactCutStep), g_etPool[kExactTriggersActive],
                bits(motion), dup);
        // the motion select read through the image, as 4B9C80 reads it
        fails += motion != (*mode == 1 ? (g_modeHalf ? *g_modeHalf : 0.5f) : 1.0f);
        for (int v = 0; v < 2; v++) {
            const float out = exactStepCut(vms[v], cuts[v].t, cuts[v].cut);
            fprintf(csv, "cut,%s,%d,%d,%d,%08X,%08X\n", name, tickNo, v, cuts[v].cut,
                    bits(cuts[v].t), bits(out));
            cuts[v].t = out;
        }
        if (g_etPool[kExactTriggersActive]) {
            const float s = stock == 1 ? g_frameClock.s60 : g_frameClock.s30;
            for (int k = 0; k < 3; k++) {
                const float step = speeds[k] * s;
                const float out = exactStepAge(subs[k], ages[k], step);
                fprintf(csv, "age,%s,%d,%d,0,%08X,%08X,%08X\n", name, tickNo, k, bits(ages[k]),
                        bits(step), bits(out));
                ages[k] = out > 40.0f ? 0.0f : out;
            }
        }
        tickNo++;
    };
    auto newCut = [&](int v, float t) {
        cuts[v].cut++;
        cuts[v].t = t;
    };

    for (int hz : {30, 60, 120}) {
        setFrameRate(hz);
        g_fpsImmsFast = hz == 120;
        g_targetHz = hz;
        const char* name = hz == 30 ? "fixed30" : hz == 60 ? "fixed60" : "fixed120";
        newCut(0, 0.0f);
        newCut(1, -1.0f);
        for (int i = 0; i < 48; i++) {
            runTick(name, g_qpcFreq / hz, false, i < 24 ? 2 : 1);
        }
    }

    g_cfg.variableDt = true;
    g_fpsImmsFast = false;
    setFrameRate(30);
    setFrameRate(60, true);
    fails += !g_fps60 || !g_shadowOn;
    constexpr const char* names[] = {"variable60", "variable144", "variable165", "variable240",
                                     "vrr", "hitch", "slowmo"};
    const int rates[] = {60, 144, 165, 240, 165, 144, 165};
    for (int s = 0; s < 7; s++) {
        g_frameClock = FrameTimeClock{};
        g_targetHz = rates[s];
        newCut(0, 0.0f);
        newCut(1, -1.0f);
        for (int k = 0; k < 3; k++) ages[k] = 0.0f;
        const int64_t step = g_qpcFreq / rates[s];
        for (int i = 0; i < 2 * rates[s]; i++) {
            int64_t dt = step;
            if (s == 4) dt = step * (65 + (i * 29 % 71)) / 100;
            if (s == 5 && i % 50 == 25) dt = g_qpcFreq / 10;  // a 100 ms hitch
            const uint8_t stock = s == 6 || i % 97 < 70 ? 2 : 1;
            runTick(names[s], dt, false, stock);
            if (i % 37 == 5) runTick(names[s], 0, true, stock);
            if (i == rates[s]) newCut(i & 1, 0.0f);  // a cut change mid-run
        }
    }
    // F9 to stock 30 mid-cutscene, then back: the clocks return to the grid.
    g_frameClock = FrameTimeClock{};
    g_targetHz = 165;
    for (int i = 0; i < 40; i++) runTick("f9_mid", g_qpcFreq / 165, false, 2);
    setFrameRate(30);
    fails += g_fps60 != 0 || ps2Display != 1;
    for (int i = 0; i < 12; i++) runTick("f9_off", g_qpcFreq / 30, false, 2);
    setFrameRate(0, true);
    fails += !g_fps60 || ps2Display != 0;
    for (int i = 0; i < 60; i++) runTick("f9_on", g_qpcFreq / 165, false, 2);

    g_exactTestNoSnap = false;
    g_fcTestQpc = 0;
    fclose(csv);
    fprintf(rep, "snaps %ld\n%s (%d failures, %d rollback cases plus stranded prefix)\n",
            (long)g_etSnaps, fails ? "FAIL" : "PASS", fails, kEtSites);
    fclose(rep);
    return fails ? 1 : 0;
}
