#pragma once

static constexpr int kVcSites = (int)(sizeof(kVariableConsumerSites) /
                                     sizeof(kVariableConsumerSites[0]));
static_assert(kVcSites == 16 && kVariableConsumersCounterOffset + 8 * kVcSites <=
                                   kVariableConsumersCodeOffset,
              "variable consumer counters");
static_assert(kVariableConsumersCodeOffset + sizeof(kVariableConsumerCode) <=
                  kVariableConsumersPoolSize,
              "variable consumer code");
static uint8_t* g_vcPool = nullptr;
static bool g_vcReady = false;

static void updateVariableConsumers(uint32_t fc, bool dupFrame) {
    volatile uint8_t* p = g_vcPool;
    if (!p || !g_vcReady) {
        return;
    }
    const bool clockActive = g_fps60 != 0 && !g_cfg.passthrough;
    const bool active = g_cfg.variableDt && clockActive && g_fcHooked && !g_fcStranded;
    const bool activeFlag = active && !g_phaseFixMuted;
    const bool activeMult = active && g_cfg.fixModeMultipliers && !g_timerFixMuted;
    // the clock's mode stream: the 60 Hz stream in a 60 Hz context; in a 30 Hz
    // one up to two 60 Hz ticks start on a frame (below 60 fps), and the
    // counters that can take a second step take it (the again bytes)
    const FrameTimeClock& c = g_frameClock;
    const uint8_t ticks = dupFrame ? 0 : c.ticks60;
    const bool skip = ticks == 0;
    // the audio's `count % 30 == 0` (fps / 2 at the pinned 60): the multiple of
    // 30 a frame of two ticks passed, so the half-second sound is not missed
    const uint32_t v = c.virtualFcMode60;
    const bool crossed = ticks && v / 30u != (v - ticks) / 30u;
    *(volatile float*)(p + kVariableConsumersS60) = activeFlag ? c.sMode60 : 1.0f;
    *(volatile uint32_t*)(p + kVariableConsumersVfc60) =
        activeFlag ? (crossed ? v - v % 30u : v) : fc;
    p[kVariableConsumersSkipFlag] = activeFlag && skip;
    p[kVariableConsumersSkipMult] = activeMult && skip;
    p[kVariableConsumersAgainFlag] = activeFlag && ticks > 1;
    p[kVariableConsumersAgainMult] = activeMult && ticks > 1;
    p[kVariableConsumersActiveFlag] = activeFlag;
    p[kVariableConsumersActiveMult] = activeMult;
    // the motion blend moves every frame: by this frame's share of the 60 Hz
    // ticks left, counted from the phase it starts at, and counts a tick down
    // on the frames they end on, as many as end (step 2 and phase 0 when unused)
    p[kVariableConsumersFadeHold] = activeMult && dupFrame;
    p[kVariableConsumersFadeEnd] = activeMult && !dupFrame ? c.lastTicks60 : 0;
    *(volatile float*)(p + kVariableConsumersFadeStep) =
        activeMult ? 2.0f * g_frameClock.s30 : 2.0f;
    *(volatile float*)(p + kVariableConsumersFadePhase) =
        activeMult ? (float)g_frameClock.phase60 : 0.0f;
    *(volatile float*)(p + kVariableConsumersOne) = 1.0f;
}

static void installVariableConsumers() {
    if (!g_cfg.variableDt || g_cfg.passthrough || !g_eng.main || g_vcPool) {
        return;
    }
    if (!g_fcHooked || g_fcStranded) {
        logf("variable consumers: shared tick hook unavailable, not patched");
        return;
    }
    for (const auto& s : kVariableConsumerSites) {
        if (memcmp(g_eng.main + s.rva, s.orig, s.len)) {
            logf("variable consumers: main+%X differs from main.dll sha1 %s, not patched",
                 s.rva, VARIABLE_CONSUMERS_MAIN_SHA1);
            return;
        }
    }
    uint8_t* pool = allocNear(g_eng.main, kVariableConsumersPoolSize);
    if (!pool) {
        logf("variable consumers: no reachable pool, not patched");
        return;
    }
    memcpy(pool + kVariableConsumersCodeOffset, kVariableConsumerCode, sizeof(kVariableConsumerCode));
    bool ok = true;
    for (const auto& f : kVariableConsumerFixups) {
        ok &= putRel32(pool + f.next, g_eng.main + f.target, pool + f.field);
    }
    uint8_t jumps[kVcSites][sizeof(kVariableConsumerSites[0].orig)];
    GroupWrite writes[kVcSites];
    for (int i = 0; i < kVcSites; i++) {
        const auto& s = kVariableConsumerSites[i];
        memset(jumps[i], 0xCC, s.len);
        jumps[i][0] = 0xE9;
        ok &= putRel32(g_eng.main + s.rva + 5, pool + s.stub, jumps[i] + 1);
        writes[i] = {g_eng.main + s.rva, jumps[i], s.orig, s.len};
    }
    if (!ok || !FlushInstructionCache(GetCurrentProcess(), pool, kVariableConsumersPoolSize)) {
        freeNear(pool);
        logf("variable consumers: could not prepare stub pool, not patched");
        return;
    }
    int kept = 0;
    for (int attempt = 0; attempt < 32; attempt++) {
        bool safe = suspendOthers();
        for (int t = 0; t < g_susCount && safe; t++) {
            for (const auto& s : kVariableConsumerSites) {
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
        for (const auto& s : kVariableConsumerSites) {
            safe &= memcmp(g_eng.main + s.rva, s.orig, s.len) == 0;
        }
        if (safe) {
            kept = writeGroup(writes, kVcSites);
            g_vcReady = kept == kVcSites;
            g_vcPool = kept ? pool : nullptr;
        }
        resumeOthers();
        break;
    }
    // If a failed rollback leaves any jumps in place, their pool stays live
    // with its gates and scaling disabled, so those stubs run stock code.
    if (!kept) {
        freeNear(pool);
    }
    logf("variable consumers: %d/%d sites installed, %s",
         kept, kVcSites, g_vcReady ? "ready" : "inactive");
}

// Offline: map the game image without running its code. The real installers,
// tick hook and rate toggle run here. The Python verifier executes the
// resulting trampolines and their game continuations in Unicorn.
extern "C" __declspec(dllexport) int OkamiVariableConsumersSelfTest(const char* mainPath,
                                                                   const char* outDir) {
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
        g_eng.fpsByte != g_eng.main + 0xB6AC44) {
        fprintf(rep, "FAIL load or resolve\n");
        fclose(rep);
        return 1;
    }
    g_cfg.passthrough = false;
    g_cfg.variableDt = false;
    g_cfg.fixModeMultipliers = true;
    installFrameClocks();
    installShadowMode();
    installModeMultipliers();
    if (!g_fcHooked || !g_shadowOk || !g_modeMult) {
        fprintf(rep, "FAIL prerequisite install\n");
        fclose(rep);
        return 1;
    }
    installVariableConsumers();
    int fails = g_vcPool != nullptr;

    g_cfg.variableDt = true;

    // Fail each write once, then strand a prefix to check the inactive fallback.
    g_faultLoop = true;
    for (int i = 0; i < kVcSites; i++) {
        g_writeCount = 0;
        g_writeFailAt = i;
        installVariableConsumers();
        g_writeFailAt = -1;
        fails += g_vcReady || g_vcPool != nullptr;
        for (const auto& s : kVariableConsumerSites) {
            fails += memcmp(g_eng.main + s.rva, s.orig, s.len) != 0;
        }
    }
    g_writeCount = 0;
    g_writeFailAt = kVcSites - 1;
    g_writeFailRest = true;
    installVariableConsumers();
    g_writeFailAt = -1;
    g_writeFailRest = false;
    fails += g_vcReady || g_vcPool == nullptr;
    if (g_vcPool) {
        updateVariableConsumers(10, false);
        for (uint32_t i = 0; i < kVariableConsumersCodeOffset; i++) {
            fails += g_vcPool[i] != 0;
        }
        bool restored = true;
        for (const auto& s : kVariableConsumerSites) {
            restored &= writeProtected(g_eng.main + s.rva, s.orig, s.len);
        }
        if (restored) {
            freeNear(g_vcPool);
            g_vcPool = nullptr;
        }
        fails += !restored;
    }
    g_faultLoop = false;
    installVariableConsumers();
    if (!g_vcReady || !g_shadowOk || !g_modeMult) {
        fprintf(rep, "FAIL install\n");
        fclose(rep);
        return 1;
    }
    fprintf(rep, "main %p\npool %p\n", (void*)m, (void*)g_vcPool);
    if (FILE* f = open("pool.bin", "wb")) {
        fails += fwrite(g_vcPool, 1, kVariableConsumersPoolSize, f) != kVariableConsumersPoolSize;
        fclose(f);
    } else fails++;
    if (FILE* f = open("sites.bin", "wb")) {
        for (const auto& s : kVariableConsumerSites) {
            fails += fwrite(g_eng.main + s.rva, 1, s.len, f) != s.len;
        }
        fclose(f);
    } else fails++;

    FILE* csv = open("ticks.csv", "w");
    if (!csv) {
        fclose(rep);
        return 2;
    }
    // Stub only the display-mode callback so F9's real setter can run without
    // the renderer. The code and globals it switches are in the mapped image.
    static uint8_t ps2Display;
    g_eng.setPs2Disp = +[](uint8_t on) { ps2Display = on; };
    auto* divider = (volatile uint32_t*)(g_eng.modeByte - 9);
    auto* shift = (volatile uint32_t*)(g_eng.modeByte - 5);
    auto* fps = (volatile uint8_t*)g_eng.fpsByte;
    auto* mode = (volatile uint8_t*)g_eng.modeByte;
    auto* counter = (volatile uint32_t*)g_eng.frameCounter;
    g_qpcFreq = 600000000;  // exact 60 Hz intervals
    g_fcTestQpc = g_qpcFreq;
    *counter = 0;
    *mode = 2;
    g_fps60 = 0;

    fprintf(csv, "case,vdt,active,passthrough,hook,stranded,phase_muted,mult_enabled,"
                 "timer_muted,dup,fc,dt,pulse,vfc,scale,stock,clock_stock,"
                 "divider,shift,fps,mode,mult,active_flag,skip_flag,active_mult,skip_mult,"
                 "pool_scale,pool_vfc,fade_hold,fade_end,fade_step,fade_phase,one,"
                 "ticks,vfcm,smode,last60,last_ticks,again_flag,again_mult\n");
    auto runTick = [&](const char* name, int64_t dt, bool dup, uint8_t stock) {
        // Model the writes at flower_tick before its shared tick hook.
        *divider = stock == 1 ? 2 : 4;
        *shift = stock == 1 ? 1 : 0;
        *fps = stock == 1 ? 60 : 30;
        *mode = stock;
        if (g_shadowOn) *g_shadowMode = stock;
        if (!dup) *counter = *counter + 1;
        g_fcTestQpc += dt;
        updateModeMultipliers();
        frameClockOnTick();
        fprintf(csv, "%s,%d,%ld,%d,%d,%d,%ld,%d,%ld,%d,%u,%lld,%u,%u,%.9g,%u,%u,"
                     "%u,%u,%u,%u,%d,%u,%u,%u,%u,%.9g,%u,%u,%u,%.9g,%.9g,%.9g,"
                     "%u,%u,%.9g,%u,%u,%u,%u\n",
                name, g_cfg.variableDt, g_fps60, g_cfg.passthrough, g_fcHooked, g_fcStranded,
                g_phaseFixMuted, g_cfg.fixModeMultipliers, g_timerFixMuted, dup, *counter, dt,
                g_frameClock.pulse60, g_frameClock.virtualFc60, (double)g_frameClock.s60,
                stock, g_frameClock.stockMode, *divider, *shift, *fps, *mode, *g_modeMult,
                g_vcPool[kVariableConsumersActiveFlag], g_vcPool[kVariableConsumersSkipFlag],
                g_vcPool[kVariableConsumersActiveMult], g_vcPool[kVariableConsumersSkipMult],
                (double)*(float*)(g_vcPool + kVariableConsumersS60),
                *(uint32_t*)(g_vcPool + kVariableConsumersVfc60),
                g_vcPool[kVariableConsumersFadeHold], g_vcPool[kVariableConsumersFadeEnd],
                (double)*(float*)(g_vcPool + kVariableConsumersFadeStep),
                (double)*(float*)(g_vcPool + kVariableConsumersFadePhase),
                (double)*(float*)(g_vcPool + kVariableConsumersOne),
                g_frameClock.ticks60, g_frameClock.virtualFcMode60,
                (double)g_frameClock.sMode60, g_frameClock.last60, g_frameClock.lastTicks60,
                g_vcPool[kVariableConsumersAgainFlag], g_vcPool[kVariableConsumersAgainMult]);
    };
    g_cfg.variableDt = false;
    for (int hz : {30, 60, 120}) {
        setFrameRate(hz);
        g_fpsImmsFast = hz == 120;
        g_targetHz = hz;
        const char* name = hz == 30 ? "fixed30" : hz == 60 ? "fixed60" : "fixed120";
        runTick(name, g_qpcFreq / hz, false, 2);
        runTick(name, g_qpcFreq / hz, false, 1);
    }

    g_cfg.variableDt = true;
    g_fpsImmsFast = false;
    setFrameRate(30);
    fails += g_fps60 || g_shadowOn || ps2Display != 1 || *mode != 1;
    runTick("f9_off", g_qpcFreq / 30, false, 2);
    setFrameRate(60, true);
    fails += !g_fps60 || !g_shadowOn || ps2Display != 0 || *g_shadowMode != 2 || *mode != 1;
    // the last three below 60 fps in a 30 Hz context, where two 60 Hz ticks can
    // start on one frame: 45 and 40 fps, and 17..33 ms frames; 1.25 s each
    constexpr const char* names[] = {"variable60", "variable144", "variable165",
                                     "variable240", "vrr", "variable45", "variable40",
                                     "vrr_low"};
    const int rates[] = {60, 144, 165, 240, 165, 45, 40, 40};
    for (int s = 0; s < 8; s++) {
        g_frameClock = FrameTimeClock{};
        g_targetHz = rates[s];
        const bool low = s >= 5;
        const int frames = low ? rates[s] + rates[s] / 4 : rates[s];
        for (int i = 0; i < frames; i++) {
            const int64_t step = g_qpcFreq / rates[s];
            const int64_t dt = s == 4 ? step * (65 + (i * 29 % 71)) / 100
                               : s == 7 ? g_qpcFreq * (17 + i * 7 % 17) / 1000 : step;
            const uint8_t stock = low || i % 19 < 11 ? 2 : 1;
            runTick(names[s], dt, false, stock);
            if (g_frameClock.pulse60 && i % 3 == 0) {
                runTick(names[s], 0, true, stock);
            }
        }
    }

    // Each inhibit is independent. Also show that the variable multiplier
    // stays at 2 even with the fixed-120 immediate state forced on.
    g_fpsImmsFast = true;
    g_phaseFixMuted = 1;
    runTick("phase_muted", g_qpcFreq / 165, false, 2);
    g_phaseFixMuted = 0;
    g_timerFixMuted = 1;
    runTick("timer_muted", g_qpcFreq / 165, false, 2);
    g_timerFixMuted = 0;
    g_cfg.fixModeMultipliers = false;
    runTick("mult_disabled", g_qpcFreq / 165, false, 2);
    g_cfg.fixModeMultipliers = true;
    g_cfg.passthrough = true;
    runTick("passthrough", g_qpcFreq / 30, false, 2);
    g_cfg.passthrough = false;
    g_fcHooked = false;
    runTick("unhooked", g_qpcFreq / 165, false, 2);
    g_fcHooked = true;
    g_fcStranded = true;
    runTick("stranded", g_qpcFreq / 165, false, 2);
    g_fcStranded = false;
    setFrameRate(30);
    fails += g_fps60 || g_shadowOn || ps2Display != 1 || *mode != 2;
    runTick("f9_off", g_qpcFreq / 30, false, 2);
    setFrameRate(0, true);  // F9 also enables uncapped VariableDt
    fails += !g_fps60 || !g_shadowOn || ps2Display != 0;
    runTick("f9_on", g_qpcFreq / 165, false, 2);

    g_fcTestQpc = 0;
    fclose(csv);
    fprintf(rep, "%s (%d failures, %d rollback cases plus stranded prefix)\n",
            fails ? "FAIL" : "PASS", fails, kVcSites);
    fclose(rep);
    return fails ? 1 : 0;
}

