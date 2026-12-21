#pragma once
// ---------------------------------------------------------------------------
// The player camera's follow at its stock rate
//
// The live player camera (Camera_UpdatePlayerSub00, main+47A3A0) and its
// pitch step (482B40) ease toward their targets with blends built from the
// per-mode table as g - 1. mode_constants.h makes the fast slot g^ts, the
// right value for a growth factor, but as a blend g^ts - 1 is short of the
// stock 1 - (2 - g)^ts: at ts = 0.2 the follow distance (g = 1.1) is 7% slow,
// the pitch (1.2 and 1.3) 14% and 19%.
//
// The follow rate 4818E0 is the larger error. It eases the camera's +3AC
// toward (horizSpeed - ts*3.9)(g1 - 1) + (g2 - 1), and 47A746 moves the target
// by +3AC of the way each tick. horizSpeed is a per-frame displacement, so the
// speed term carries ts twice: a dash that pulls the camera 0.45 of the way a
// stock tick pulls it 0.18 at 150 fps.
//
// src/camera_follow.h (tools/gen_camera_follow.py) holds the sites:
//   * the blend reads go to a mirror of their table pairs whose fast slot is
//     2 - (2 - g)^ts while the fix is on, so g - 1 is the stock blend for this
//     tick, and the real table's value while it is off;
//   * 4818E0, after its GetPlayer call, keeps +3AC in stock units: the target
//     from horizSpeed / ts with the stock g1 and g2, eased by the mirror's
//     1 - (2 - g1)^ts;
//   * 47A746 loads 1 - (1 - F)^ts, the stock F for this tick's share.
// Off (or at a time scale outside (0, 1)) every stub runs the instruction it
// replaced, and every mirrored read reads what the table holds. The fix
// follows the mode constants' state, at fixed 60/120 as under VariableDt.
// tools/verify_camera_follow.py checks all of it in Unicorn.
// ---------------------------------------------------------------------------

static constexpr int kCfReads = (int)(sizeof(kCameraFollowReads) / sizeof(kCameraFollowReads[0]));
static constexpr int kCfDetours =
    (int)(sizeof(kCameraFollowDetours) / sizeof(kCameraFollowDetours[0]));
static constexpr int kCfEntries =
    (int)(sizeof(kCameraFollowEntries) / sizeof(kCameraFollowEntries[0]));
static_assert(kCameraFollowPairs + 8 * kCfEntries <= kCameraFollowCodeOffset, "camera pairs");
static_assert(kCameraFollowCodeOffset + sizeof(kCameraFollowCode) <= kCameraFollowPoolSize,
              "camera follow code");
static uint8_t* g_cfPool = nullptr;
static bool g_cfInstalled = false;  // every write went in: the fix may turn on
static bool g_cfStranded = false;   // part of it is stuck in: kept off, mirrors following

// From the mode constants' update, with their state and exponent: after the
// table is written, so an off mirror copies the value just written.
static void updateCameraFollow(bool on, float ts) {
    volatile uint8_t* p = g_cfPool;
    if (!p) {
        return;
    }
    const bool active = on && g_cfInstalled && g_cfg.fixCameraFollow && ts > 0.0f && ts < 1.0f;
    // off before the mirror goes back to the table, on after it is filled
    if (!active && p[kCameraFollowActive]) {
        p[kCameraFollowActive] = 0;
    }
    volatile float* pairs = (volatile float*)(p + kCameraFollowPairs);
    for (int i = 0; i < kCfEntries; i++) {
        const float* table = (const float*)(g_eng.main + kCameraFollowEntries[i]);
        const float stock = table[1];
        const float fast =
            active ? 2.0f - powf(2.0f - stock, ts) : *(volatile const float*)&table[0];
        if (pairs[2 * i] != fast) {
            pairs[2 * i] = fast;
        }
        if (pairs[2 * i + 1] != stock) {
            pairs[2 * i + 1] = stock;
        }
    }
    if (active && !p[kCameraFollowActive]) {
        p[kCameraFollowActive] = 1;
    }
}

static void installCameraFollow() {
    if (!g_cfg.fixCameraFollow || !g_eng.main || g_cfPool) {
        return;
    }
    if (!g_modeTablesOk) {
        logf("camera follow: the mode constants are not in, not patched");
        return;
    }
    uint8_t* main = g_eng.main;
    int bad = 0;
    for (const auto& r : kCameraFollowReads) {
        bad += memcmp(main + r.rva, r.orig, r.len) != 0;
    }
    for (const auto& d : kCameraFollowDetours) {
        bad += memcmp(main + d.rva, d.orig, d.len) != 0;
    }
    if (bad) {
        logf("camera follow: %d of %d sites differ from main.dll sha1 %s, not patched", bad,
             kCfReads + kCfDetours, CAMERA_FOLLOW_MAIN_SHA1);
        return;
    }
    uint8_t* pool = allocNear(main, kCameraFollowPoolSize);
    if (!pool) {
        logf("camera follow: no reachable pool, not patched");
        return;
    }
    *(float*)(pool + kCameraFollowZero) = 0.0f;
    *(float*)(pool + kCameraFollowOne) = 1.0f;
    *(float*)(pool + kCameraFollowMinusOne) = -1.0f;
    // the mirror starts as the table: every retargeted read reads what it did
    float* pairs = (float*)(pool + kCameraFollowPairs);
    for (int i = 0; i < kCfEntries; i++) {
        memcpy(&pairs[2 * i], main + kCameraFollowEntries[i], 8);
    }
    memcpy(pool + kCameraFollowCodeOffset, kCameraFollowCode, sizeof(kCameraFollowCode));
    bool ok = true;
    for (const auto& f : kCameraFollowFixups) {
        ok &= putRel32(pool + f.next, main + f.target, pool + f.field);
    }
    int32_t disp[kCfReads];
    for (int i = 0; i < kCfReads; i++) {
        const auto& r = kCameraFollowReads[i];
        uint8_t* pair = (uint8_t*)&pairs[2 * r.entry];
        int64_t d = r.ripRel ? (int64_t)pair - (int64_t)(main + r.rva + r.len)
                             : (int64_t)pair - (int64_t)main;
        ok &= d == (int32_t)d;
        disp[i] = (int32_t)d;
    }
    uint8_t jumps[kCfDetours][sizeof(kCameraFollowDetours[0].orig)];
    for (int i = 0; i < kCfDetours; i++) {
        const auto& d = kCameraFollowDetours[i];
        memset(jumps[i], 0xCC, d.len);
        jumps[i][0] = 0xE9;
        ok &= putRel32(main + d.rva + 5, pool + d.stub, jumps[i] + 1);
    }
    if (!ok || !FlushInstructionCache(GetCurrentProcess(), pool, kCameraFollowPoolSize)) {
        freeNear(pool);
        logf("camera follow: pool out of reach, not patched");
        return;
    }
    // Any prefix of the group is harmless while the fix is off: a retargeted
    // read reads the mirror, which then follows the table, and a detour runs
    // the instruction it replaced.
    GroupWrite writes[kCfReads + kCfDetours];
    int nw = 0;
    for (int i = 0; i < kCfReads; i++) {
        const auto& r = kCameraFollowReads[i];
        writes[nw++] = {main + r.rva + r.dispOff, &disp[i], r.orig + r.dispOff, 4};
    }
    for (int i = 0; i < kCfDetours; i++) {
        const auto& d = kCameraFollowDetours[i];
        writes[nw++] = {main + d.rva, jumps[i], d.orig, d.len};
    }
    int kept = 0;
    for (int attempt = 1; attempt <= 8; attempt++) {
        SuspendFailure failure{};
        bool safe = suspendOthers(&failure);
        for (int t = 0; safe && t < g_susCount; t++) {
            DWORD64 rip = g_susRip[t];
            for (int i = 0; safe && i < kCfDetours; i++) {
                const auto& d = kCameraFollowDetours[i];
                DWORD64 at = (DWORD64)(main + d.rva);
                if (rip > at && rip < at + d.len) {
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
            freeNear(pool);
            logf("camera follow: %s (tid %lu, error %lu), not patched",
                 failure.stage ? failure.stage : "busy detour", failure.tid, failure.error);
            return;
        }
        bool match = true;
        for (int i = 0; i < kCfDetours; i++) {
            const auto& d = kCameraFollowDetours[i];
            if (memcmp(main + d.rva, d.orig, d.len) != 0) {
                match = false;
            }
        }
        if (!match) {
            resumeOthers();
            freeNear(pool);
            logf("camera follow: bytes changed before write, not patched");
            return;
        }
        kept = writeGroup(writes, nw);
        resumeOthers();
        break;
    }
    if (kept == 0) {
        freeNear(pool);
        logf("camera follow: a write failed; every write made was put back, not patched");
        return;
    }
    g_cfPool = pool;
    if (kept < nw) {
        g_cfStranded = true;
        logf("camera follow: a write failed and one could not be put back; the first %d of"
             " %d writes stay, kept off, so the camera reads as before", kept, nw);
        return;
    }
    g_cfInstalled = true;
    logf("camera follow: %d blend reads mirrored, the follow rate main+4818E0 in stock units"
         " and its consumer main+47A746 converted", kCfReads);
}

// Offline, for tools/verify_camera_follow.py: map main.dll without running it,
// run the real installs of the mode constants and the camera follow (after a
// rolled-back and a stranded attempt), and write the pool (pool.bin), the
// patched bytes (sites.bin) and, per fps state, what the mode constants'
// update leaves in the active byte, the mirror and the table (states.csv).
extern "C" __declspec(dllexport) int OkamiCameraFollowSelfTest(const char* mainPath,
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
    if (!m) {
        fprintf(rep, "FAIL load %s (%lu)\n", mainPath, GetLastError());
        fclose(rep);
        return 1;
    }
    g_eng.main = (uint8_t*)m;
    g_cfg.fixModeConstants = true;
    g_cfg.fixCameraFollow = true;
    installModeConstants();
    if (!g_modeTablesOk) {
        fprintf(rep, "FAIL mode constants did not verify\n");
        fclose(rep);
        return 1;
    }
    auto sitesStock = [&]() {
        int n = 0;
        for (const auto& r : kCameraFollowReads) n += memcmp(g_eng.main + r.rva, r.orig, r.len) != 0;
        for (const auto& d : kCameraFollowDetours) n += memcmp(g_eng.main + d.rva, d.orig, d.len) != 0;
        return n;
    };
    int fails = 0;
    // a write that fails with the rest put back: nothing changes
    g_faultLoop = true;
    for (int at = 0; at < kCfReads + kCfDetours; at++) {
        g_writeCount = 0;
        g_writeFailAt = at;
        installCameraFollow();
        g_writeFailAt = -1;
        fails += g_cfPool != nullptr || g_cfInstalled || sitesStock() != 0;
    }
    // the last write fails and cannot be undone: stranded, kept off
    g_writeCount = 0;
    g_writeFailAt = kCfReads + kCfDetours - 1;
    g_writeFailRest = true;
    installCameraFollow();
    g_writeFailAt = -1;
    g_writeFailRest = false;
    fails += g_cfPool == nullptr || g_cfInstalled || !g_cfStranded;
    if (g_cfPool) {
        g_fps60 = 1;
        g_cfg.variableDt = true;
        g_frameClock.s30 = 0.2f;
        updateCameraFollow(true, 0.2f);
        fails += g_cfPool[kCameraFollowActive] != 0;
        for (int i = 0; i < kCfEntries; i++) {
            fails += memcmp(g_cfPool + kCameraFollowPairs + 8 * i,
                            g_eng.main + kCameraFollowEntries[i], 8) != 0;
        }
        bool restored = true;
        for (const auto& r : kCameraFollowReads)
            restored &= writeProtected(g_eng.main + r.rva, r.orig, r.len);
        for (const auto& d : kCameraFollowDetours)
            restored &= writeProtected(g_eng.main + d.rva, d.orig, d.len);
        fails += !restored;
        freeNear(g_cfPool);
        g_cfPool = nullptr;
        g_cfStranded = false;
        g_cfg.variableDt = false;
        g_fps60 = 0;
    }
    g_faultLoop = false;
    installCameraFollow();
    if (!g_cfInstalled) {
        fprintf(rep, "FAIL install (%d earlier failures)\n", fails);
        fclose(rep);
        return 1;
    }
    fprintf(rep, "main %p\npool %p\n", (void*)m, (void*)g_cfPool);
    if (FILE* f = open("pool.bin", "wb")) {
        fails += fwrite(g_cfPool, 1, kCameraFollowPoolSize, f) != kCameraFollowPoolSize;
        fclose(f);
    } else {
        fails++;
    }
    if (FILE* f = open("sites.bin", "wb")) {
        for (const auto& r : kCameraFollowReads) fwrite(g_eng.main + r.rva, 1, r.len, f);
        for (const auto& d : kCameraFollowDetours) fwrite(g_eng.main + d.rva, 1, d.len, f);
        fclose(f);
    } else {
        fails++;
    }
    FILE* csv = open("states.csv", "w");
    if (!csv) {
        fclose(rep);
        return 2;
    }
    fprintf(csv, "state,vdt,fps,muted,enabled,ts,active");
    for (int i = 0; i < kCfEntries; i++) fprintf(csv, ",fast%d,stock%d,table%d", i, i, i);
    fprintf(csv, "\n");
    // the watcher's (fixed) and the tick hook's (VariableDt) mode constants
    // update, which calls this fix's
    static const struct {
        const char* name;
        int vdt, fps, muted, enabled;
    } kStates[] = {
        {"30", 0, 30, 0, 1},          {"60", 0, 60, 0, 1},        {"120", 0, 120, 0, 1},
        {"120muted", 0, 120, 1, 1},   {"120off", 0, 120, 0, 0},   {"120again", 0, 120, 0, 1},
        {"30again", 0, 30, 0, 1},     {"v60", 1, 60, 0, 1},       {"v120", 1, 120, 0, 1},
        {"v150", 1, 150, 0, 1},       {"v165", 1, 165, 0, 1},     {"v182", 1, 182, 0, 1},
        {"v240", 1, 240, 0, 1},       {"v144muted", 1, 144, 1, 1}, {"v165off", 1, 165, 0, 0},
        {"v125", 1, 125, 0, 1},       {"v30", 1, 30, 0, 1},       {"v1000", 1, 1000, 0, 1},
        {"v198", 1, 198, 0, 1},       {"v150again", 1, 150, 0, 1},
    };
    for (const auto& s : kStates) {
        g_cfg.variableDt = s.vdt != 0;
        g_cfg.fixCameraFollow = s.enabled != 0;
        g_frameClock.s30 = s.fps <= 30 ? 1.0f : 30.0f / (float)s.fps;
        g_fps60 = s.fps != 30;
        g_fpsImmsFast = !s.vdt && s.fps == 120;
        g_speedFixMuted = s.muted;
        updateModeConstants();
        const float ts = patchTimeScale();  // the engine's time scale in this state
        uint32_t tsBits;
        memcpy(&tsBits, &ts, 4);
        fprintf(csv, "%s,%d,%d,%d,%d,%08X,%u", s.name, s.vdt, s.fps, s.muted, s.enabled, tsBits,
                (unsigned)g_cfPool[kCameraFollowActive]);
        for (int i = 0; i < kCfEntries; i++) {
            uint32_t a, b, t;
            memcpy(&a, g_cfPool + kCameraFollowPairs + 8 * i, 4);
            memcpy(&b, g_cfPool + kCameraFollowPairs + 8 * i + 4, 4);
            memcpy(&t, g_eng.main + kCameraFollowEntries[i], 4);
            fprintf(csv, ",%08X,%08X,%08X", a, b, t);
        }
        fprintf(csv, "\n");
    }
    g_cfg.variableDt = false;
    g_cfg.fixCameraFollow = true;
    g_fps60 = 0;
    g_fpsImmsFast = false;
    g_speedFixMuted = 0;
    g_frameClock = FrameTimeClock{};
    fclose(csv);
    fprintf(rep, "%s (%d failures, %d rollback cases plus a stranded one)\n",
            fails ? "FAIL" : "PASS", fails, kCfReads + kCfDetours);
    fclose(rep);
    return fails ? 1 : 0;
}
