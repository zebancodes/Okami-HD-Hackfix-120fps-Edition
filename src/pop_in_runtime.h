#pragma once
// ---------------------------------------------------------------------------
// Pop-in: the spawners that follow the draw distance
//
// The draw distance (above) only decides how far a live object is drawn.
// Four spawners (plus the animal placement spawner) decide whether the
// object exists at all, each at a fixed radius around the player, so past it
// objects still appear out of nothing:
//
//   * placed scenery and props (TRE records, ObjSpawner_UpdateTreRecord
//     210F20): spawned within 200 r + 100 of playerPos3 (r = record +14, 2 to
//     160 in the shipped data), killed past 200 r + 200; the object's limit
//     +D72 is 200 r. 210F45..210F60 computes both radii;
//   * placed animals (ANS records, ObjSpawner_UpdateAnsRecord 210870): spawned
//     within 20 r of playerPos1 (B65F90), killed past 20 r + 100 (2108A5..
//     2108BA computes both radii). Live animals already pass 1000 as
//     viewDistLimit and live in the 32-slot g_AnimalTable (9C1D30).
//     Animal_FindNear (206380) returns g_AnimalTable[31] on a miss, so
//     extended animal spawns stay strictly below slot 31;
//   * items and their hiding places (ItemSlot_ShouldSpawn 49D600 and its
//     despawn twin): within 20 r (r = 10 to 100), out past 20 r + 100; +D72
//     is 1000. 49D677 and 49D9F7 multiply r by 20;
//   * the streamed map pieces of the field areas (ObjScroll_StreamUpdate
//     376400): within 2000, out past 2100 (squared: 376493 and 376486 load
//     4.0e6 and 4.41e6, constants nothing else reads);
//   * the villagers' stand-ins (cHumanAlt, NpcEntry_WantsStandIn 313170):
//     shown within +68 of the player (1600: twice the load distance 800);
//     3131F0 loads it.
//
// At DrawDistance = k each radius follows the limit: 200 r k + 100 (+200
// out), the items' 1000 k + 100, the pieces' 2000 k (2100 k out), the stand-
// ins' +68 k. Under auto the floors follow the fog: a fogged object is drawn
// to min(fog end + 150, DrawDistanceMax) = R_auto, so the TRE records spawn
// out to R_auto (+100 out), items to R_auto + 100, pieces to max(2000,
// min(fog end + 1000, DrawDistanceMax + 2000)), stand-ins to R_auto. No
// radius ever drops below the shipped one, and at k = 1 the stubs compute
// exactly what the game does (the same float operations on the same values).
//
// The room guard. Every object lives in the world vector (9C6C18) and in one
// typed list (9C6DA8 for type 0, the map pieces; 9C6DB0 for the rest), both
// reserved at area setup from the area's RHT row and never grown:
// ObjList_HasRoom (359D60) refuses a spawn once either is full. The TRE
// spawner then retries in 30 ticks, but other spawners do not check the
// object they get back (ObjScroll_CreateFromRecord 37E570 writes through it,
// and through the part PartHeap_Alloc returns), so extra TRE objects must not
// use up the room the game's own spawns count on. Each watcher tick
// (computePopInGuard) counts, per list, the live objects that are not TRE
// records, the TRE records the game would keep anyway (inside the shipped
// radii), and the extra candidates sorted by distance, and gives the TRE
// radius a cap R_fit: the largest radius at which the records within it,
// the other live objects and a reserve of max(64, capacity / 4) still fit
// both lists. The part heap (9CED38/3C) is a third budget, counted in parts
// (the largest live TRE object's count per spawn) after the map pieces that
// could still stream in (in field areas only, one part each: the type-0 room
// left, at most kPopScrStreamMax, more than any field area streams); a joint
// heap below its reserve stops the extension outright. Objects already out keep
// a second cap from half the reserve, so a radius that shrinks does not kill
// what it just spawned. Items come first: their floor is on only when all
// the items it adds fit; the pieces' radii only while the part heap holds
// every piece still to come. The type-0 list itself always holds every
// piece (tools/verify_pop_in.py checks each area's RHT rows against its SCR
// records).
// ---------------------------------------------------------------------------

static const uint32_t kPopTreSite = 0x210F45, kPopTreResume = 0x210F60;
static const uint8_t kPopTreOrig[27] = {
    0xF3, 0x0F, 0x59, 0x35, 0x83, 0x4B, 0x46, 0x00,  // mulss xmm6, [675AD0] (200)
    0x0F, 0x28, 0xFE,                                // movaps xmm7, xmm6
    0xF3, 0x0F, 0x58, 0x3D, 0x6C, 0x4B, 0x46, 0x00,  // addss xmm7, [675AC4] (100): in
    0xF3, 0x0F, 0x58, 0x35, 0x70, 0x4B, 0x46, 0x00,  // addss xmm6, [675AD0] (200): out
};
static const uint32_t kPopItsSites[2] = {0x49D677, 0x49D9F7};
static const uint8_t kPopItsOrig[2][8] = {
    {0xF3, 0x0F, 0x59, 0x35, 0x5D, 0x58, 0x1D, 0x00},  // mulss xmm6, [672EDC] (20): in
    {0xF3, 0x0F, 0x59, 0x35, 0xDD, 0x54, 0x1D, 0x00},  // the same; 100 is added after: out
};
static const uint32_t kPopScrSites[2] = {0x376486, 0x376493};
static const uint8_t kPopScrOrig[2][8] = {
    {0xF3, 0x0F, 0x10, 0x35, 0xDA, 0x6D, 0x33, 0x00},  // movss xmm6, [6AD268] (4.41e6): out
    {0xF3, 0x0F, 0x10, 0x3D, 0xC9, 0x6D, 0x33, 0x00},  // movss xmm7, [6AD264] (4.0e6): in
};
static const uint32_t kPopAnsSite = 0x2108A5, kPopAnsResume = 0x2108BA;
static const uint8_t kPopAnsOrig[21] = {
    0xF3, 0x0F, 0x59, 0x3D, 0x2F, 0x26, 0x46, 0x00,        // mulss xmm7, [672EDC] (20): in
    0x44, 0x0F, 0x28, 0xC7,                                // movaps xmm8, xmm7
    0xF3, 0x44, 0x0F, 0x58, 0x05, 0x0A, 0x52, 0x46, 0x00,  // addss xmm8, [675AC4] (100): out
};
static const uint32_t kPopStandInSite = 0x3131F0, kPopStandInResume = 0x3131F9;
static const uint8_t kPopStandInOrig[9] = {
    0xF3, 0x0F, 0x10, 0x53, 0x68,  // movss xmm2, [rbx+68]
    0x48, 0x8D, 0x53, 0x10,        // lea rdx, [rbx+10]
};
// The room (PopInRoom): Area_CreateObjLists forms the RHT row's address at
// 494C7F (mov edi, ebx; shl rdi, 5; add rdi, rax); the hook goes there and
// resumes at 494C88, the row's first read.
static const uint32_t kPopRoomSite = 0x494C7F, kPopRoomResume = 0x494C88;
static const uint8_t kPopRoomOrig[9] = {
    0x8B, 0xFB,              // mov edi, ebx           (g_AreaVariant)
    0x48, 0xC1, 0xE7, 0x05,  // shl rdi, 5
    0x48, 0x03, 0xF8,        // add rdi, rax           (the RHT entry)
};
static const uint32_t kPopAreaDatRva = 0xB6B230;  // g_pAreaDat: TRE (and RHT)
static const uint32_t kPopAreaBinRva = 0xB6B238;  // g_pAreaBin: ITS
static const uint32_t kPopTypeRegRva = 0x7A17B0;  // g_ObjTypeRegistry: {u16 id, u16 size, u32, ctor}
static const int kPopTypeRegCount = 0x637;
static const uint32_t kPopObjHeapRva = 0x9C6A90;  // g_ObjHeap (cHeap; +0x20 its first block, +0x130 its size)
static const uint32_t kPopAreaHeapRva = 0x9A93C0;  // g_AreaHeap (cHeap, 256 MB): the encounter, NPC and item heaps
// what the guard reads
static const uint32_t kPopSpawnerRva = 0x9C1E40;   // g_ObjSpawner: +0..+18 the four TRE tables
static const uint32_t kPopWorldVecRva = 0x9C6C18;  // -> {begin, end, capacity}
static const uint32_t kPopType0VecRva = 0x9C6DA8;
static const uint32_t kPopTypedVecRva = 0x9C6DB0;
static const uint32_t kPopPlayerRva = 0xB65FB0;    // g_GameMain (B65F60) + 0x50: playerPos3
static const uint32_t kPopPlayer1Rva = 0xB65F90;   // g_GameMain (B65F60) + 0x30: playerPos1
static const uint32_t kPopAnimalCountRva = 0x9C1E30;  // u16 count in 32-slot g_AnimalTable (9C1D30)
static const uint32_t kPopAreaSaveMgrRva = 0xB321C0;  // g_AreaSaveMgr: +0 selected area save record
static const uint32_t kPopSaveClockRva = 0xB20830;    // g_SaveData.clock (period 4 when % 1800000 > 1170000)
static const uint32_t kPopAreaIdRva = 0xB6B240;    // g_AreaId (u16; 0x0Fxx = field areas)
static const uint32_t kPopPartCapRva = 0x9CED38, kPopPartFreeRva = 0x9CED3C;
static const uint32_t kPopJointCapRva = 0x9C1F08, kPopJointFreeRva = 0x9C1F0C;
static const uint32_t kPopItemMgrRva = 0xB66800;   // g_ItemObjMgr: 0x80 slots of 0x58 from +20
// when the watcher may read them: GameMain_Task (492B40) runs its state
// (g_GameMain + 0x270) while bit 31 of the system flags is set; the game
// quits when it clears
static const uint32_t kPopGameStateRva = 0xB661D0;  // 4 = GameFrame_Run (5 tears the area down)
static const uint32_t kPopSysFlagsRva = 0xB6ACC4;   // bit 31: the game-main task runs

// The float slots at the start of the pop-in cave (the stubs read them).
enum {
    kPopTreK,           // the TRE radii's factor
    kPopSpawnFloor,     // TRE spawn radius at least this (auto)...
    kPopSpawnCap,       // ...and at most R_fit
    kPopKeepFloor,
    kPopKeepCap,
    kPopC100,
    kPopC200,
    kPopItsSpawnFloor,  // items: 20 r raised to this
    kPopItsKeepFloor,   // (100 is added after, as shipped)
    kPopC20,
    kPopScrSpawnSq,     // map pieces, squared
    kPopScrKeepSq,
    kPopStandInMul,
    kPopStandInFloor,
    kPopZero,
    kPopSlots
};
static const float kPopNoCap = 1.0e30f;
static const int kPopScrStreamMax = 16;  // streamed pieces per field area, at most (census: 10)
static const int kPopAnimalCap = 32;     // g_AnimalTable capacity (slot 31 left free for Animal_FindNear)
static const int kPopAnimalReserveSpawn = 4, kPopAnimalReserveKeep = 2;
static const int kPopSiteCount = 7;      // TRE, 2 items, 2 pieces, stand-in, ANS
// Spare space after the stand-in stub, before the room hook at +0x200.
static const int kPopVtSpawn = 0x1C0 / sizeof(float), kPopVtKeep = kPopVtSpawn + 1;
static const int kPopAnsK = 0x1C8 / sizeof(float);
static const int kPopAnsSpawnFloor = kPopAnsK + 1;
static const int kPopAnsSpawnCap = kPopAnsK + 2;
static const int kPopAnsKeepFloor = kPopAnsK + 3;
static const int kPopAnsKeepCap = kPopAnsK + 4;
static bool g_popVt = false;
static uint8_t* g_popCave = nullptr;
static volatile float* g_pop = nullptr;
static int g_popDone = 0;

static void popStock(volatile float* p) {
    p[kPopTreK] = 1.0f;
    p[kPopSpawnFloor] = 0.0f;
    p[kPopSpawnCap] = kPopNoCap;
    p[kPopKeepFloor] = 0.0f;
    p[kPopKeepCap] = kPopNoCap;
    p[kPopC100] = 100.0f;
    p[kPopC200] = 200.0f;
    p[kPopItsSpawnFloor] = 0.0f;
    p[kPopItsKeepFloor] = 0.0f;
    p[kPopC20] = 20.0f;
    p[kPopScrSpawnSq] = 4.0e6f;
    p[kPopScrKeepSq] = 4.41e6f;
    p[kPopStandInMul] = 1.0f;
    p[kPopStandInFloor] = 0.0f;
    p[kPopZero] = 0.0f;
    p[kPopVtSpawn] = 0.0f;
    p[kPopVtKeep] = 0.0f;
    p[kPopAnsK] = 1.0f;
    p[kPopAnsSpawnFloor] = 0.0f;
    p[kPopAnsSpawnCap] = kPopNoCap;
    p[kPopAnsKeepFloor] = 0.0f;
    p[kPopAnsKeepCap] = kPopNoCap;
}

enum { kSseMul = 0x59, kSseAdd = 0x58, kSseMax = 0x5F, kSseMin = 0x5D };

// The stubs, from cave + 0x40. Each returns its length (jump back included).
//   TRE (xmm6 = r on entry; xmm0 is dead here, the je at 210F60 reads the ZF
//   of 210F26: preserve the flags around the optional type check):
//     xmm6 *= 200; xmm0 = xmm6 * k
//     xmm7 = min(max(xmm0 + 100, spawnFloor), spawnCap)
//     xmm0 = min(max(xmm0 + 200, keepFloor), keepCap)
//     xmm6 += 100; xmm7 = max(xmm7, xmm6)      the shipped in-radius at least
//     xmm6 += 100; xmm6 = max(xmm6, xmm0)      the shipped out-radius at least
static size_t popEmitTre(uint8_t* code, const volatile float* p, bool vt) {
    StubAsm a(code);
    auto sse = [&](uint8_t op, int reg, int slot) { a.rip({0xF3}, {0x0F, op}, reg, (const void*)&p[slot], 0); };
    sse(kSseMul, 6, kPopC200);
    a.b(0x0F); a.b(0x28); a.b(0xC6);   // movaps xmm0, xmm6
    sse(kSseMul, 0, kPopTreK);
    a.b(0x0F); a.b(0x28); a.b(0xF8);   // movaps xmm7, xmm0
    sse(kSseAdd, 7, kPopC100);
    sse(kSseMax, 7, kPopSpawnFloor);
    if (!vt) sse(kSseMin, 7, kPopSpawnCap);
    sse(kSseAdd, 0, kPopC200);
    sse(kSseMax, 0, kPopKeepFloor);
    if (vt) {
        // Only family 0B receives the additional allowance. TRE also
        // contains other records, including event and collision objects.
        a.b(0x9C);                                              // pushfq
        a.b(0x80); a.b(0x79); a.b(0x01); a.b(0x0B);             // cmp byte [rcx+1], 0x0b
        size_t other = a.jcc(kCcNe);
        sse(kSseMax, 7, kPopVtSpawn);
        sse(kSseMax, 0, kPopVtKeep);
        a.land(other);
        a.b(0x9D);                                              // popfq
        sse(kSseMin, 7, kPopSpawnCap);
    }
    sse(kSseMin, 0, kPopKeepCap);
    sse(kSseAdd, 6, kPopC100);
    a.b(0xF3); a.b(0x0F); a.b(0x5F); a.b(0xFE);  // maxss xmm7, xmm6
    sse(kSseAdd, 6, kPopC100);
    a.b(0xF3); a.b(0x0F); a.b(0x5F); a.b(0xF0);  // maxss xmm6, xmm0
    a.b(0xE9);
    a.d((int32_t)((g_eng.main + kPopTreResume) - (code + a.n + 4)));
    return a.n;
}

//   items: xmm6 = max(r * 20, floor); the flags of 49D664's cmp live on.
static size_t popEmitIts(uint8_t* code, const volatile float* p, int slot, uint32_t resume) {
    StubAsm a(code);
    a.rip({0xF3}, {0x0F, kSseMul}, 6, (const void*)&p[kPopC20], 0);
    a.rip({0xF3}, {0x0F, kSseMax}, 6, (const void*)&p[slot], 0);
    a.b(0xE9);
    a.d((int32_t)((g_eng.main + resume) - (code + a.n + 4)));
    return a.n;
}

//   stand-ins: the radius as loaded; when above 0, times the factor and at
//   least the floor. The flags are dead (a call follows), xmm2 is the call's
//   third argument.
static size_t popEmitStandIn(uint8_t* code, const volatile float* p) {
    StubAsm a(code);
    memcpy(code, kPopStandInOrig, 5);                 // movss xmm2, [rbx+68]
    a.n = 5;
    a.rip({}, {0x0F, 0x2F}, 2, (const void*)&p[kPopZero], 0);  // comiss xmm2, [0]
    size_t skip = a.jcc(6);                           // jbe: 0, below, NaN: as loaded
    a.rip({0xF3}, {0x0F, kSseMul}, 2, (const void*)&p[kPopStandInMul], 0);
    a.rip({0xF3}, {0x0F, kSseMax}, 2, (const void*)&p[kPopStandInFloor], 0);
    a.land(skip);
    memcpy(code + a.n, kPopStandInOrig + 5, 4);       // lea rdx, [rbx+10]
    a.n += 4;
    a.b(0xE9);
    a.d((int32_t)((g_eng.main + kPopStandInResume) - (code + a.n + 4)));
    return a.n;
}

//   ANS (xmm7 = r on entry; xmm0 is dead at 2108BA; flags are dead):
//     xmm7 = stock = r * 20; xmm0 = stock * k
//     xmm8 = min(max(xmm0 + 100, ansKeepFloor), ansKeepCap)
//     xmm0 = min(max(xmm0, ansSpawnFloor), ansSpawnCap)
//     xmm0 = max(xmm0, xmm7)                 the shipped in-radius at least
//     xmm7 += 100; xmm8 = max(xmm8, xmm7)    the shipped out-radius at least
//     xmm7 = xmm0
static size_t popEmitAns(uint8_t* code, const volatile float* p) {
    StubAsm a(code);
    auto sse = [&](uint8_t op, int reg, int slot) {
        a.rip({0xF3}, {0x0F, op}, reg, (const void*)&p[slot], 0);
    };
    sse(kSseMul, 7, kPopC20);
    a.b(0x0F); a.b(0x28); a.b(0xC7);                       // movaps xmm0, xmm7
    sse(kSseMul, 0, kPopAnsK);
    a.b(0x44); a.b(0x0F); a.b(0x28); a.b(0xC0);            // movaps xmm8, xmm0
    sse(kSseMax, 0, kPopAnsSpawnFloor);
    sse(kSseMin, 0, kPopAnsSpawnCap);
    sse(kSseAdd, 8, kPopC100);
    sse(kSseMax, 8, kPopAnsKeepFloor);
    sse(kSseMin, 8, kPopAnsKeepCap);
    a.b(0xF3); a.b(0x0F); a.b(0x5F); a.b(0xC7);            // maxss xmm0, xmm7
    sse(kSseAdd, 7, kPopC100);
    a.b(0xF3); a.b(0x44); a.b(0x0F); a.b(0x5F); a.b(0xC7); // maxss xmm8, xmm7
    a.b(0x0F); a.b(0x28); a.b(0xF8);                       // movaps xmm7, xmm0
    a.b(0xE9);
    a.d((int32_t)((g_eng.main + kPopAnsResume) - (code + a.n + 4)));
    return a.n;
}

static bool popVtLayout(const uint8_t* m) {
    // RCX still points at the record. RenderView_SetPerspective uses
    // g_RenderViews at +9CEDC0, each 0xC0-byte entry has projection at +40.
    return nearImageSpan(m) == 0x1150000 && peTimestamp(g_eng.main) == 0x60E54536 &&
           !memcmp(m + 0x210F2D, "\x48\x8B\xD9\x0F\xB6\x41\x14", 7) &&
           !memcmp(m + 0x210F60, "\x74\x0B", 2) &&
           !memcmp(m + 0x210F6D, "\x0F\xB6\x49\x15", 4) &&
           !memcmp(m + 0x3E526C, "\x48\x8D\x05\x4D\x9B\x5E\x00\x48\xC1\xE7\x06", 11);
}

// All or none, like the draw distance's sites. The slots start stock.
static void installPopInSites(uint8_t* cave, size_t caveSize) {
    g_popDone = 0;
    g_popVt = false;
    if (caveSize < 0x500) return;
    g_popCave = cave;
    g_pop = (volatile float*)cave;
    popStock(g_pop);
    struct Site {
        uint32_t rva;
        const uint8_t* orig;
        size_t len;
    } sites[kPopSiteCount] = {
        {kPopTreSite, kPopTreOrig, sizeof(kPopTreOrig)},
        {kPopItsSites[0], kPopItsOrig[0], 8},
        {kPopItsSites[1], kPopItsOrig[1], 8},
        {kPopScrSites[0], kPopScrOrig[0], 8},
        {kPopScrSites[1], kPopScrOrig[1], 8},
        {kPopStandInSite, kPopStandInOrig, sizeof(kPopStandInOrig)},
        {kPopAnsSite, kPopAnsOrig, sizeof(kPopAnsOrig)},
    };
    for (const Site& s : sites) {
        if (memcmp(g_eng.main + s.rva, s.orig, s.len) != 0) {
            logf("pop-in: main+%X does not hold the expected instructions, nothing patched", s.rva);
            return;
        }
    }
    if (g_cfg.sceneryAtScreenEdges && g_cfg.popInRoom) {
        g_popVt = popVtLayout(g_eng.main);
        if (!g_popVt) logf("screen edges: unexpected projection or TRE code, keeping the normal radius");
    }
    uint8_t* tre = cave + 0x40;
    uint8_t* its0 = cave + 0xC0;
    uint8_t* its1 = cave + 0x100;
    uint8_t* stand = cave + 0x140;
    uint8_t* ans = cave + 0x400;
    if (popEmitTre(tre, g_pop, g_popVt) > 0x80 || popEmitIts(its0, g_pop, kPopItsSpawnFloor, kPopItsSites[0] + 8) > 0x40 ||
        popEmitIts(its1, g_pop, kPopItsKeepFloor, kPopItsSites[1] + 8) > 0x40 ||
        popEmitStandIn(stand, g_pop) > 0x80 || popEmitAns(ans, g_pop) > 0x100) {
        logf("pop-in: a stub outgrew its room, nothing patched");
        return;
    }
    uint8_t* stubs[kPopSiteCount] = {tre, its0, its1, nullptr, nullptr, stand, ans};
    const int scrSlot[2] = {kPopScrKeepSq, kPopScrSpawnSq};
    uint8_t patch[kPopSiteCount][32];
    for (int i = 0; i < kPopSiteCount; i++) {
        const Site& s = sites[i];
        uint8_t* at = g_eng.main + s.rva;
        memcpy(patch[i], s.orig, s.len);
        int64_t rel;
        if (stubs[i]) {
            memset(patch[i], 0x90, s.len);
            patch[i][0] = 0xE9;
            rel = (int64_t)stubs[i] - (int64_t)(at + 5);
            memcpy(patch[i] + 1, &rel, 4);
        } else {
            // the pieces: the same load from the cave's slot
            rel = (int64_t)(const void*)&g_pop[scrSlot[i - 3]] - (int64_t)(at + 8);
            memcpy(patch[i] + 4, &rel, 4);
        }
        if (rel != (int32_t)rel) {
            logf("pop-in: cave out of reach, nothing patched");
            return;
        }
    }
    for (int i = 0; i < kPopSiteCount; i++) {
        if (!writeProtected(g_eng.main + sites[i].rva, patch[i], sites[i].len)) {
            logf("pop-in: could not write main+%X (%d of %d written)", sites[i].rva, g_popDone,
                 kPopSiteCount);
            return;
        }
        g_popDone++;
    }
}


// ---- the room: each area's budgets, enlarged at area setup ----
//
// The guard can only share out the room the area's RHT row gives, and the
// stock rows leave little: Kamiki (0102) uses ~400 of its 550 world slots
// before any scenery is out. Area_CreateObjLists (494C50) reads the row
// (DatContainer_FindEntry(g_pAreaDat, "RHT") + g_AreaVariant x 0x20) and makes
// from it the object lists, g_ObjHeap, the joint and part heaps and three
// heaps on g_AreaHeap. While the extension is on when an area loads, the hook
// at 494C7F hands it a copy of the row with room for every object the
// extension can bring out: each TRE record of the area's four tables (the
// scenery spawner's own: ids 1..0xFFFE) and two objects (an item and its
// hiding place) per ITS record of the area .bin (ItemObjMgr_AreaSetup, at
// most 0x80). The typed list and the world vector get one slot each, g_ObjHeap
// the object's own block (the factory's size, ObjFactory_Create 3599D0, plus
// the block header), the part and joint heaps four nodes per scenery object
// and two per item object (the scenery measured 2 to 3 parts per spawn). The
// item heap grows too (popRoomItemGrow); the rest of the row (type-0 count,
// the encounter and NPC heaps, the effect heap, rhtTableId) is copied
// unchanged. Off (or at DrawDistance=1 when the area
// loads) the hook hands back the row itself: the stub keeps every register
// but rdi and the flags as they were, and rdi is the game's own row pointer.
//
// The lists, g_ObjHeap, the joint and part heaps, g_ObjHeap_Scroll and the
// effect heap all come from flower_kernel's default heap, a fixed region
// (fk_KernelInitialize: cHeap::createHeap(.., 0x4000000, ..), 64 MB as
// shipped, 128 MB with the room on: see "The kernel pool" below) that cannot
// grow, and their allocations are not checked (ObjVec_Create,
// JointHeap_Create, PartHeap_Create write through what they get). At area
// setup it holds almost nothing else (measured: 4 or 5 blocks, under 1 KB,
// right before 494C50; the last area's budgets are freed by the teardown,
// GameMain_StateAreaTeardown state 5, before state 3 runs this). The stock
// game's largest row (rd05) takes 48.4 MB of 64, so whatever else an area
// puts there fits in the 15.6 MB that leaves. An enlarged row
// (popRoomBytes: an upper bound of the eleven blocks, headers and alignment
// included) is held to the heap's size and to the largest free block the
// hook finds, each less 24 MB (kPopRoomDynReserve), so every enlarged area
// leaves the default heap at least 8 MB more than rd05 does in the stock
// 64 MB. When the full room does not fit, it shrinks in sixteenths; a row
// already past the limit stays stock. tools/verify_pop_in.py runs this
// sizing on every RHT row of every area, at 64 and at 128 MB.

#pragma pack(push, 1)
struct PopRht {
    int16_t t0, typed;  // type-0 objects (the map pieces), the others
    int32_t objHeap8;   // g_ObjHeap, x8 bytes
    int32_t enc8, npc9, item5;  // three heaps on g_AreaHeap
    int32_t eff2;       // the effect heap, x2 bytes
    int16_t joints, parts;
    int32_t tableId;
};
#pragma pack(pop)
static_assert(sizeof(PopRht) == 0x20, "an RHT row is 0x20 bytes");

static const uint64_t kPopStockPool = 64ull << 20;  // the default heap as shipped (its size when not read)
static const uint64_t kPopRoomDynReserve = 24ull << 20;
static const int kPopRoomPartsPerTre = 4, kPopRoomPartsPerItem = 2;  // joints the same
static const int kPopRoomPartsPerAns = 4, kPopRoomJointsPerAns = 24;
static const uint32_t kPopItemCost = 0x1200 + 0x38;  // cItemObj (family 0xA) and its block
static const uint32_t kPopAnsCost = 0x1690 + 0x38;   // largest 0x5xx cAnimal subclass and its block
static const int kPopRoomMaxNodes = 21845;  // joints/parts: x1.5 (201, F0A) still an int16
static const uint64_t kPopRoomItemMax = 16ull << 20;      // the item heap grows by its own size, at most this
static const uint64_t kPopRoomEncMax = 8ull << 20;        // the encounter heap (animal models), at most this
static const uint64_t kPopRoomAreaReserve = 64ull << 20;  // g_AreaHeap keeps this past the three heaps

// Bytes a row takes from the default heap, an upper bound: each block is its
// size, the 0x28-byte header (cHeap::alloc_) and up to its alignment.
static uint64_t popRoomBytes(const PopRht& r, bool scale15) {
    auto blk = [](uint64_t n, uint64_t align) { return n + 0x28 + align; };
    const uint64_t t0 = (uint64_t)(uint16_t)r.t0, ty = (uint64_t)(uint16_t)r.typed;
    uint64_t j = (uint16_t)r.joints, p = (uint16_t)r.parts;
    if (scale15) {  // Area_CreateObjLists: (short)(int)((float)n * 1.5f)
        j = (uint64_t)(uint16_t)(int16_t)(int)((float)(int)r.joints * 1.5f);
        p = (uint64_t)(uint16_t)(int16_t)(int)((float)(int)r.parts * 1.5f);
    }
    uint64_t b = 3 * blk(0x18, 0x10);  // the three vectors (ObjVec_Create)...
    b += blk((t0 + ty) * 8, 0x10) + blk(t0 * 8, 0x10) + blk(ty * 8, 0x10);  // ...their arrays (35AB50)
    b += blk(t0 * 0xF30 + 0x30, 0x10);                        // g_ObjHeap_Scroll
    b += blk((uint64_t)(uint32_t)r.eff2 * 2, 0x10);           // the effect heap
    b += blk((uint64_t)(uint32_t)r.objHeap8 * 8, 0x10);       // g_ObjHeap
    b += blk(j * 0x140, 0x10) + blk(p * 0x680, 0x80);         // getNeedSize(0x120/0x610, n, 0x10/0x80)
    return b;
}

// DatContainer_FindEntry (1B1900), for the area files in memory: the index'th
// entry tagged `tag`, or null. size 0 = trust the container (in game, under
// the fault guard); otherwise every offset is checked against it.
static const uint8_t* popDatFind(const uint8_t* dat, size_t size, const char* tag, int index) {
    if (!dat || (size && size < 4)) {
        return nullptr;
    }
    const uint32_t n = *(const uint32_t*)dat;
    if (!n || n > 0x10000 || (size && (uint64_t)(2 * n + 1) * 4 > size)) {
        return nullptr;
    }
    int seen = 0;
    for (uint32_t i = 1; i <= n; i++) {
        const char* t = (const char*)dat + 4 * (n + i);
        int k = 0;
        while (k < 4 && t[k] == tag[k] && tag[k]) {
            k++;
        }
        if (k >= 4 || t[k] != tag[k]) {
            continue;
        }
        if (seen++ != index) {
            continue;
        }
        const uint32_t last = *(const uint32_t*)(dat + 4 * n);
        uint64_t off;
        if ((!size || (uint64_t)last + 8 * (i + 1) <= size) && !memcmp(dat + last, "RUNOFS64", 8)) {
            off = *(const uint64_t*)(dat + last + 8 * (uint64_t)i);
        } else {
            off = *(const uint32_t*)(dat + 4 * i);
        }
        if (size && off >= size) {
            return nullptr;
        }
        return dat + off;
    }
    return nullptr;
}

// ---- the kernel pool ----
//
// flower_kernel makes its default heap in fk_KernelInitialize (fk+125E0),
// which its DllMain runs on DLL_PROCESS_ATTACH: cHeap::createHeap(
// &g_KernelDefaultHeap, 0x4000000, NULL, 2), 64 MB reserved and committed in
// one VirtualAlloc region (ReserveRegion, fk+3FFC0) that never grows. With
// PopInRoom on, the immediate becomes 0x8000000 before that runs, so the heap
// is 128 MB and the room's limits (the heap's size and its largest free block,
// each less 24 MB) never bind. flower_kernel imports this DLL
// (DirectInput8Create), so the loader runs our DllMain before flower_kernel's:
// init() patches it there when flower_kernel is mapped (it is whenever we load
// as its import), else the loader's notification does when it maps it (we
// were loaded earlier by something else). The heap keeps its size in a 32-bit
// field (+0x130) and every block's size in a 32-bit one; 128 MB keeps them
// far from 2^31. main.dll only allocates from the heap and never reads its
// size. The pool cannot change after the boot, so the ini decides it once.
// tools/verify_kernel_pool.py checks the site and loads flower_kernel with
// this DLL as its import to read the heap it makes.
static const uint32_t kPoolSite = 0x125E0;  // fk_KernelInitialize, through `mov edx, 0x4000000`
static const uint8_t kPoolOrig[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20,
    0x48, 0x8B, 0xFA, 0x48, 0x8D, 0x35, 0x37, 0x8B, 0x10, 0x00, 0x48, 0x8B, 0xD9, 0x41, 0xB9,
    0x02, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xCE, 0x45, 0x33, 0xC0, 0xBA, 0x00, 0x00, 0x00, 0x04};
static const uint32_t kPoolImmAt = 0x29;  // the immediate, in kPoolOrig
static const uint32_t kPoolStock = 0x4000000, kPoolSize = 0x8000000;
static const char kPoolHeapPtrName[] = "?MemDefaultHeapPtr@mem@wk@@3PEAVcHeap@12@EA";
static int g_poolState = 0;  // 0 not yet, 1 enlarged, 2 the bytes differ, 3 off, 4 too late, 5 not written
static bool g_poolWanted = false;  // waiting for the loader to map flower_kernel

static void kernelPoolPatch(uint8_t* fk, const char* when) {
    g_poolWanted = false;
    if (memcmp(fk + kPoolSite, kPoolOrig, sizeof(kPoolOrig)) != 0) {
        g_poolState = 2;
        logf("kernel pool: flower_kernel+%X does not hold the expected instructions, its default heap "
             "stays as shipped (64 MB)", kPoolSite);
        return;
    }
    const uint32_t v = kPoolSize;
    if (!writeProtected(fk + kPoolSite + kPoolImmAt, &v, sizeof(v))) {
        g_poolState = 5;
        logf("kernel pool: could not write flower_kernel+%X, its default heap stays as shipped (64 MB)",
             kPoolSite + kPoolImmAt);
        return;
    }
    g_poolState = 1;
    logf("kernel pool: flower_kernel's default heap will be %u MB, not %u (fk_KernelInitialize's "
         "createHeap size at flower_kernel+%X, written %s)", kPoolSize >> 20, kPoolStock >> 20,
         kPoolSite + kPoolImmAt, when);
}

// From init(), in our DllMain, after the ini is read.
static void kernelPoolAtStart() {
    if (!g_cfg.popInRoom || g_cfg.passthrough) {
        g_poolState = 3;
        logf("kernel pool: flower_kernel's default heap as shipped, 64 MB (%s)",
             g_cfg.passthrough ? "Passthrough" : "PopInRoom=0");
        return;
    }
    HMODULE fk = GetModuleHandleA("flower_kernel.dll");
    if (!fk) {
        if (g_ldrCookie) {
            g_poolWanted = true;
            logf("kernel pool: flower_kernel is not mapped yet; its default heap is enlarged when the "
                 "loader maps it");
        } else {
            g_poolState = 4;
            logf("kernel pool: flower_kernel is not mapped and the loader will not say when it is; its "
                 "default heap stays as shipped (64 MB)");
        }
        return;
    }
    void* const* heapPtr = (void* const*)(void*)GetProcAddress(fk, kPoolHeapPtrName);
    if (!heapPtr || *heapPtr) {
        g_poolState = 4;
        logf("kernel pool: flower_kernel %s; its default heap stays as shipped (64 MB)",
             heapPtr ? "already made its default heap" : "has no MemDefaultHeapPtr export");
        return;
    }
    kernelPoolPatch((uint8_t*)fk, "in our DllMain, before flower_kernel's");
}

// From the loader's notification: flower_kernel mapped, its code not run yet.
static void kernelPoolMapped(uint8_t* base) {
    if (g_poolWanted && !g_poolState) {
        kernelPoolPatch(base, "when the loader mapped flower_kernel, before its code ran");
    }
}

// g_ObjHeap bytes ObjFactory_Create takes for a type (0: none, or not from it).
static uint16_t g_popTypeCost[0x10000];  // (size + 0x38) / 16, built at install
static void popBuildCosts(const uint8_t* reg) {
    memset(g_popTypeCost, 0, sizeof(g_popTypeCost));
    for (int i = kPopTypeRegCount - 1; i >= 0; i--) {  // the factory takes the first match
        const uint16_t id = *(const uint16_t*)(reg + 16 * i), size = *(const uint16_t*)(reg + 16 * i + 2);
        g_popTypeCost[id] = (uint16_t)((size + 0x38 + 15) / 16);
    }
    for (int lo = 0; lo < 0x100; lo++) {
        g_popTypeCost[0xA00 | lo] = (uint16_t)((0x1200 + 0x38 + 15) / 16);
        g_popTypeCost[0xC00 | lo] = (uint16_t)((0x10A0 + 0x38 + 15) / 16);
        g_popTypeCost[0xF00 | lo] = (uint16_t)((0x1070 + 0x38 + 15) / 16);
    }
    g_popTypeCost[0] = 0;       // objScroll: g_ObjHeap_Scroll
    g_popTypeCost[0x1000] = 0;  // sg00: g_MenuHeap
}
static uint32_t popTypeCost(uint32_t id) { return id < 0x10000 ? 16u * g_popTypeCost[id] : 0; }

struct PopRoomIn {
    PopRht stock;
    int nTre, nIts, nAns;
    uint64_t treBytes;     // the TRE records' objects in g_ObjHeap
    uint64_t largestFree;  // the default heap's largest free block (0: not known)
    uint64_t areaFree;     // g_AreaHeap's largest free block (0: not known, the item heap stays)
    uint64_t pool;         // the default heap's size (0: not known, taken as the stock 64 MB)
    bool scale15;
};
struct PopRoomOut {
    PopRht row;
    uint64_t stockBytes, bytes, limit;
    int frac16;  // the share of the full room given, in sixteenths
};

// The item heap (on g_AreaHeap, not the default heap) holds the items'
// models; with every item of the area out at once it needs more than the
// player walking past them does (Kamiki: 3.4 of its 5 MB). It doubles (by
// at most 16 MB) when the area has item slots and g_AreaHeap's largest free
// block holds the three heaps with 64 MB to spare.
static int32_t popRoomItemGrow(const PopRoomIn& in, const PopRht& r) {
    if (in.nIts <= 0 || !in.areaFree || r.item5 <= 0 || r.enc8 < 0 || r.npc9 < 0) {
        return 0;
    }
    const int64_t grow5 = std::min<int64_t>(r.item5, (int64_t)(kPopRoomItemMax / 5));
    const uint64_t need = (uint64_t)r.enc8 * 8 + (uint64_t)r.npc9 * 9 + (uint64_t)(r.item5 + grow5) * 5 +
                          3 * (0x28 + 0x80);
    return in.areaFree >= need + kPopRoomAreaReserve ? (int32_t)grow5 : 0;
}

// The encounter heap (also on g_AreaHeap) holds Kind1 animal resources when
// extra distant animals load simultaneously; double it by up to 8 MB within
// the same 64 MB g_AreaHeap reserve after item heap growth.
static int32_t popRoomEncGrow(const PopRoomIn& in, const PopRht& r) {
    if (in.nAns <= 0 || !in.areaFree || r.enc8 <= 0 || r.npc9 < 0 || r.item5 < 0) {
        return 0;
    }
    const int64_t grow8 = std::min<int64_t>(r.enc8, (int64_t)(kPopRoomEncMax / 8));
    const uint64_t need = (uint64_t)(r.enc8 + grow8) * 8 + (uint64_t)r.npc9 * 9 + (uint64_t)r.item5 * 5 +
                          3 * (0x28 + 0x80);
    return in.areaFree >= need + kPopRoomAreaReserve ? (int32_t)grow8 : 0;
}

static void popRoomSize(const PopRoomIn& in, PopRoomOut& out) {
    out.row = in.stock;
    out.stockBytes = out.bytes = popRoomBytes(in.stock, in.scale15);
    const uint64_t pool = in.pool ? in.pool : kPopStockPool;
    out.limit = pool > kPopRoomDynReserve ? pool - kPopRoomDynReserve : 0;
    if (in.largestFree) {
        const uint64_t lf = in.largestFree > kPopRoomDynReserve ? in.largestFree - kPopRoomDynReserve : 0;
        out.limit = lf < out.limit ? lf : out.limit;
    }
    out.frac16 = 0;
    const PopRht& s = in.stock;
    if (s.t0 < 0 || s.typed < 0 || s.objHeap8 < 0 || s.eff2 < 0 || s.joints < 0 || s.parts < 0) {
        return;
    }
    const int64_t objs = (int64_t)in.nTre + 2 * (int64_t)in.nIts + (int64_t)in.nAns;
    const int64_t partsNodes = (int64_t)in.nTre * kPopRoomPartsPerTre +
                               2 * (int64_t)in.nIts * kPopRoomPartsPerItem +
                               (int64_t)in.nAns * kPopRoomPartsPerAns;
    const int64_t jointNodes = (int64_t)in.nTre * kPopRoomPartsPerTre +
                               2 * (int64_t)in.nIts * kPopRoomPartsPerItem +
                               (int64_t)in.nAns * kPopRoomJointsPerAns;
    const int64_t heap = (int64_t)in.treBytes + 2 * (int64_t)in.nIts * kPopItemCost +
                         (int64_t)in.nAns * kPopAnsCost;
    if (objs <= 0) {
        return;
    }
    for (int f = 16; f > 0; f--) {
        PopRht r = s;
        r.typed = (int16_t)std::max<int64_t>(s.typed, std::min<int64_t>(s.typed + objs * f / 16,
                                                                          0x7FFF - (int64_t)s.t0));
        r.objHeap8 = (int32_t)std::min<int64_t>(s.objHeap8 + (heap * f / 16 + 7) / 8, 0x0FFFFFFF);
        r.joints = (int16_t)std::max<int64_t>(s.joints, std::min<int64_t>(s.joints + jointNodes * f / 16, kPopRoomMaxNodes));
        r.parts = (int16_t)std::max<int64_t>(s.parts, std::min<int64_t>(s.parts + partsNodes * f / 16, kPopRoomMaxNodes));
        const uint64_t b = popRoomBytes(r, in.scale15);
        if (b <= out.limit) {
            r.item5 += popRoomItemGrow(in, r);
            r.enc8 += popRoomEncGrow(in, r);
            out.row = r;
            out.bytes = b;
            out.frac16 = f;
            return;
        }
    }
}

// The area's records, from the files in memory (size 0) or offline.
static void popRoomCount(const uint8_t* dat, size_t datSize, const uint8_t* bin, size_t binSize,
                         PopRoomIn& in) {
    in.nTre = in.nIts = in.nAns = 0;
    in.treBytes = 0;
    for (int t = 0; t < 4; t++) {  // ObjSpawner_AreaSetup: TRE 0..3, empty ones dropped
        const uint8_t* tab = popDatFind(dat, datSize, "TRE", t);
        if (!tab || (datSize && (size_t)(tab - dat) + 4 > datSize)) {
            continue;
        }
        const int cnt = *(const uint16_t*)tab;
        for (int i = 0; i < cnt; i++) {
            const uint8_t* r = tab + 4 + 0x28 * i;
            if (datSize && (size_t)(r - dat) + 0x28 > datSize) {
                break;
            }
            const uint16_t id = *(const uint16_t*)r;
            if ((uint16_t)(id - 1) > 0xFFFD) {
                continue;  // ObjSpawner_Update skips ids 0 and 0xFFFF
            }
            in.nTre++;
            in.treBytes += popTypeCost(id);
        }
    }
    const uint8_t* its = popDatFind(bin, binSize, "ITS", 0);
    if (its && (!binSize || (size_t)(its - bin) + 2 <= binSize)) {
        const int cnt = *(const uint16_t*)its;
        in.nIts = cnt < 0x80 ? cnt : 0x80;  // ItemObjMgr_AreaSetup's 0x80 slots
    }
    const uint8_t* ans = popDatFind(bin, binSize, "ANS", 0);
    if (ans && (!binSize || (size_t)(ans - bin) + 4 <= binSize)) {
        const int cnt = *(const uint16_t*)ans;
        int valid = 0;
        for (int i = 0; i < cnt; i++) {
            const uint8_t* r = ans + 4 + 0x28 * i;
            if (binSize && (size_t)(r - bin) + 0x28 > binSize) {
                break;
            }
            const uint16_t id = *(const uint16_t*)r;
            if ((uint16_t)(id - 1) <= 0xFFFD) {
                valid++;
            }
        }
        in.nAns = valid < kPopAnimalCap ? valid : kPopAnimalCap;
    }
}

// The default heap's largest free block: its blocks are a list from +0x20
// (cAllocHeader: +8 next, +0x14 the free bytes after it) inside the region
// [+0x20, +0x20 + size +0x130). 0 when the list does not look right.
static uint64_t popHeapLargestFree(const uint8_t* heap, uint64_t* total) {
    const uint8_t* first = *(const uint8_t* const*)(heap + 0x20);
    const uint64_t size = *(const uint32_t*)(heap + 0x130);
    *total = 0;
    if (!first || !size) {
        return 0;
    }
    uint64_t best = 0, sum = 0;
    const uint8_t* prev = nullptr;
    int n = 0;
    for (const uint8_t* b = first; b; b = *(const uint8_t* const*)(b + 8)) {
        if (b < first || b + 0x28 > first + size || (prev && b <= prev) || ++n > (1 << 20)) {
            return 0;
        }
        const uint64_t fr = *(const uint32_t*)(b + 0x14);
        if (b + 0x28 + fr > first + size) {
            return 0;
        }
        sum += fr;
        best = fr > best ? fr : best;
        prev = b;
    }
    *total = sum;
    return best;
}

static struct {
    uint8_t* cave;
    const uint8_t* defHeapPtr;  // flower_kernel's wk::mem::MemDefaultHeapPtr
    alignas(16) PopRht row;     // the copy the game reads
    // the last area set up through the hook (the watcher logs it once)
    PopRoomIn in;
    PopRoomOut out;
    uint16_t area;
    bool on;                // enlarged
    int why;                // when not: 1 PopInRoom=0, 2 draw distance 1, 3 nothing to add, 4 over the limit
    uint64_t defFree;       // the default heap's free bytes at the hook
    DWORD fault;
    volatile LONG seq;      // bumped after each area's fields are written
} g_popRoom = {};
static int g_popRoomDone = 0;

struct PopRoomCall {
    const uint8_t* row;
    const uint8_t* ret;
};
static void popRoomWork(void* arg) {
    PopRoomCall& c = *(PopRoomCall*)arg;
    auto& R = g_popRoom;
    const uint8_t* m = g_eng.main;
    R.area = *(const volatile uint16_t*)(m + kPopAreaIdRva);
    memcpy(&R.in.stock, c.row, sizeof(PopRht));
    R.in.scale15 = R.area == 0x201 || R.area == 0xF0A;
    R.out.row = R.in.stock;
    R.out.frac16 = 0;
    R.out.stockBytes = R.out.bytes = popRoomBytes(R.in.stock, R.in.scale15);
    R.out.limit = kPopStockPool - kPopRoomDynReserve;
    R.in.nTre = R.in.nIts = R.in.nAns = 0;
    R.in.treBytes = R.in.largestFree = R.in.areaFree = R.in.pool = R.defFree = 0;
    R.on = false;
    R.why = !g_cfg.popInRoom ? 1 : drawModeNow() == 1 ? 2 : 0;
    if (R.why) {
        return;
    }
    popRoomCount(*(const uint8_t* const*)(m + kPopAreaDatRva), 0, *(const uint8_t* const*)(m + kPopAreaBinRva), 0,
                 R.in);
    R.in.largestFree = 0;
    R.defFree = 0;
    if (R.defHeapPtr) {
        const uint8_t* heap = *(const uint8_t* const*)R.defHeapPtr;
        if (heap) {
            R.in.largestFree = popHeapLargestFree(heap, &R.defFree);
            R.in.pool = R.in.largestFree ? *(const uint32_t*)(heap + 0x130) : 0;
        }
    }
    uint64_t areaTotal = 0;
    R.in.areaFree = popHeapLargestFree(m + kPopAreaHeapRva, &areaTotal);
    popRoomSize(R.in, R.out);
    if (R.out.frac16 > 0) {
        R.row = R.out.row;
        R.on = true;
        c.ret = (const uint8_t*)&R.row;
    } else {
        R.why = R.in.nTre + R.in.nIts + R.in.nAns == 0 ? 3 : 4;
    }
}

// Called by the stub with the game's row; returns the row the game reads.
static const uint8_t* popRoomRow(const uint8_t* row) {
    PopRoomCall c = {row, row};
    g_popRoom.fault = guardedCall(popRoomWork, &c);
    if (g_popRoom.fault) {
        c.ret = row;
        g_popRoom.on = false;
    }
    InterlockedIncrement(&g_popRoom.seq);
    return c.ret;
}

// The stub (cave + 0x200): the three displaced instructions, then every
// volatile register and the flags saved around popRoomRow(rdi), rdi = its
// result, back to 494C88. rsp is 16-aligned at 494C7F (Area_CreateObjLists
// pushed rdi and took 0x20), so 8 pushes and 0x80 keep it so for the call.
static size_t popEmitRoom(uint8_t* code, void* const* fnSlot) {
    StubAsm a(code);
    memcpy(code, kPopRoomOrig, sizeof(kPopRoomOrig));
    a.n = sizeof(kPopRoomOrig);
    a.b(0x9C);  // pushfq
    for (int r : {0, 1, 2, 8, 9, 10, 11}) {
        a.push(r);
    }
    a.b(0x48); a.b(0x81); a.b(0xEC); a.d(0x80);             // sub rsp, 0x80
    for (int x = 0; x < 6; x++) {                           // movdqu [rsp+20+16x], xmmx
        a.b(0xF3); a.b(0x0F); a.b(0x7F); a.b((uint8_t)(0x44 | (x << 3))); a.b(0x24); a.b((uint8_t)(0x20 + 16 * x));
    }
    a.b(0x48); a.b(0x8B); a.b(0xCF);                        // mov rcx, rdi
    a.rip({}, {0xFF}, 2, (const void*)fnSlot, 0);           // call [fnSlot]
    a.b(0x48); a.b(0x8B); a.b(0xF8);                        // mov rdi, rax
    for (int x = 0; x < 6; x++) {                           // movdqu xmmx, [rsp+20+16x]
        a.b(0xF3); a.b(0x0F); a.b(0x6F); a.b((uint8_t)(0x44 | (x << 3))); a.b(0x24); a.b((uint8_t)(0x20 + 16 * x));
    }
    a.b(0x48); a.b(0x81); a.b(0xC4); a.d(0x80);             // add rsp, 0x80
    for (int r : {11, 10, 9, 8, 2, 1, 0}) {
        a.pop(r);
    }
    a.b(0x9D);  // popfq
    a.b(0xE9);
    a.d((int32_t)((g_eng.main + kPopRoomResume) - (code + a.n + 4)));
    return a.n;
}

// After the six spawner sites, in the same cave (0x200: the stub, 0x300: the
// function pointer it calls). All or nothing.
static void installPopInRoom(uint8_t* cave, size_t caveSize) {
    g_popRoomDone = 0;
    if (caveSize < 0x310 || memcmp(g_eng.main + kPopRoomSite, kPopRoomOrig, sizeof(kPopRoomOrig)) != 0) {
        logf("pop-in room: main+%X does not hold the expected instructions, the budgets stay as shipped",
             kPopRoomSite);
        return;
    }
    g_popRoom.cave = cave;
    g_popRoom.defHeapPtr = g_eng.fk ? (const uint8_t*)GetProcAddress(
                                          (HMODULE)g_eng.fk, "?MemDefaultHeapPtr@mem@wk@@3PEAVcHeap@12@EA")
                                    : nullptr;
    void** slot = (void**)(cave + 0x300);
    *slot = (void*)&popRoomRow;
    if (popEmitRoom(cave + 0x200, slot) > 0x100) {
        logf("pop-in room: the stub outgrew its room, the budgets stay as shipped");
        return;
    }
    uint8_t patch[sizeof(kPopRoomOrig)];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    const int64_t rel = (int64_t)(cave + 0x200) - (int64_t)(g_eng.main + kPopRoomSite + 5);
    if (rel != (int32_t)rel) {
        logf("pop-in room: cave out of reach, the budgets stay as shipped");
        return;
    }
    int32_t rel32 = (int32_t)rel;
    memcpy(patch + 1, &rel32, 4);
    if (!writeProtected(g_eng.main + kPopRoomSite, patch, sizeof(patch))) {
        logf("pop-in room: could not write main+%X", kPopRoomSite);
        return;
    }
    g_popRoomDone = 1;
}

static void installPopIn() {
    uint8_t* cave = allocNear(g_eng.main, 4096);
    if (!cave) {
        logf("pop-in: no code cave near main.dll, the spawners stay as shipped");
        return;
    }
    installPopInSites(cave, 4096);
    if (g_popDone == kPopSiteCount) {
        logf("pop-in: %d sites (scenery spawner 210F45, items 49D677/49D9F7, map pieces "
             "376486/376493, stand-ins 3131F0, animals 2108A5); their radii follow the draw "
             "distance under the room guard", g_popDone);
        popBuildCosts(g_eng.main + kPopTypeRegRva);  // the guard's object heap bytes, room or not
        if (g_cfg.popInRoom) {
            installPopInRoom(cave, 4096);
            if (g_popRoomDone) {
                const uint8_t* heap = g_popRoom.defHeapPtr ? *(const uint8_t* const*)g_popRoom.defHeapPtr : nullptr;
                const uint64_t pool = heap ? *(const uint32_t*)(heap + 0x130) : 0;
                logf("pop-in room: hook at main+%X (Area_CreateObjLists' RHT row); while the draw "
                     "distance is not 1 an area loads with room for its scenery records and item slots"
                     " (the default heap is %llu MB; an area's budgets take at most that less %llu MB)%s",
                     kPopRoomSite, (unsigned long long)(pool >> 20),
                     (unsigned long long)(kPopRoomDynReserve >> 20),
                     heap ? "" : "; the default heap was not found, taken as 64 MB");
            }
        } else {
            logf("pop-in room: off (PopInRoom=0), the areas' budgets as shipped");
        }
    }
}

// ---- the guard (pure: OkamiPopInGuardTest and tools/verify_pop_in.py run it) ----

#include "scenery_coverage.h"

static bool g_sceneryEdges = true;  // scene control and popInUpdate run on the watcher

struct PopRec {
    float d;        // distance from playerPos3
    uint8_t r;      // record +14
    uint8_t state;  // +15: 0 idle, 1 resource requested, 2 alive, 3 dead
    uint16_t type;
    uint32_t cost;  // its object's g_ObjHeap bytes
};
struct PopParams {  // what the mode asks for, before the guard
    float treK, spawnFloor, keepFloor, itsFloor, scrR, standInMul, standInFloor;
    bool ext;       // anything past the shipped radii
    float vtSpawn = 0, vtKeep = 0;
    float ansK = 1.0f, ansSpawnFloor = 0.0f, ansKeepFloor = 0.0f;
};
struct PopGuardIn {
    int worldCap, worldUsed, typedCap, typedUsed, type0Cap, type0Used;
    int partCap, partFree, jointCap, jointFree;
    // the capacities the reserves are taken from: the stock row's when the
    // room enlarged this area (the game's own spawns need no more than they
    // did), else the capacities themselves (0 reads as that too)
    int worldRes, typedRes, partRes, jointRes;
    int64_t heapCap, heapUsed, heapRes;  // g_ObjHeap: bytes (heapCap 0: not counted)
    int partsPer;   // parts per TRE spawn
    int itemNeed;   // objects the items' floor would add
    bool field;     // a field area: the pieces stream
    bool scrWasOn;
    PopParams par;
    int n;
    const PopRec* rec;
    int animalCount = 0;  // g_AnimalTable live count (0..32)
    int ansPartsPer = 4;  // parts per ANS spawn
    int ansN = 0;
    const PopRec* ansRec = nullptr;
};
struct PopGuardOut {
    float spawnCap, keepCap;
    bool itemsSpawn, itemsKeep, scrOn;
    int base, cands, alive;
    int candsAlive;  // of the candidates (past the shipped radii), the ones out
    float ansSpawnCap, ansKeepCap;
    int ansBase, ansCands, ansAlive, ansCandsAlive;
};

static PopParams popInParams(int mode, float fogStart, float fogEnd, bool fogOff, int maxDepth) {
    PopParams p = {1.0f, 0.0f, 0.0f, 0.0f, 2000.0f, 1.0f, 0.0f, false};
    if (mode >= 2) {
        const float k = (float)mode;
        p.treK = k;
        p.itsFloor = 1000.0f * k + 100.0f;
        p.scrR = 2000.0f * k;
        p.standInMul = k;
        p.ansK = k;
        p.ansSpawnFloor = 1000.0f * k;
        p.ansKeepFloor = 1000.0f * k + 100.0f;
        p.ext = true;
    } else if (mode == 0) {
        const bool valid = !fogOff && fogEnd > fogStart && fogEnd > 0.0f && fogEnd <= 1.0e7f;
        if (valid) {
            const float reach = fminf(fogEnd + 150.0f, (float)maxDepth);
            p.spawnFloor = reach;
            p.keepFloor = reach + 100.0f;
            p.itsFloor = reach + 100.0f;
            p.scrR = fmaxf(2000.0f, fminf(fogEnd + 1000.0f, (float)maxDepth + 2000.0f));
            p.standInFloor = reach;
            p.ansSpawnFloor = reach;
            p.ansKeepFloor = reach + 100.0f;
            p.ext = true;
        }
    }
    return p;
}

static int popReserve(int cap, bool keep) {
    int r = cap / 4 > 64 ? cap / 4 : 64;
    return keep ? r / 2 : r;
}
static int64_t popReserveBytes(int64_t cap, bool keep) {
    int64_t r = cap / 4 > (256 << 10) ? cap / 4 : (256 << 10);
    return keep ? r / 2 : r;
}

struct PopCand {
    float d;
    int alive;
    uint32_t cost;
};
static int popCandCmp(const void* a, const void* b) {
    const PopCand* x = (const PopCand*)a;
    const PopCand* y = (const PopCand*)b;
    if (x->d != y->d) {
        return x->d < y->d ? -1 : 1;
    }
    return y->alive - x->alive;  // alive first
}

static PopCand g_popCands[4096], g_popAnsCands[256];

static void computePopInGuard(const PopGuardIn& in, PopGuardOut& out) {
    out.spawnCap = out.keepCap = out.ansSpawnCap = out.ansKeepCap = kPopNoCap;
    out.itemsSpawn = out.itemsKeep = out.scrOn = false;
    out.base = out.cands = out.alive = out.candsAlive = 0;
    out.ansBase = out.ansCands = out.ansAlive = out.ansCandsAlive = 0;
    int baseParts = 0, ansBaseParts = 0;
    int64_t aliveBytes = 0, baseBytes = 0, ansAliveBytes = 0, ansBaseBytes = 0;
    const PopParams& p = in.par;
    for (int i = 0; i < in.n; i++) {
        const PopRec& r = in.rec[i];
        out.alive += r.state == 2;
        aliveBytes += r.state == 2 ? r.cost : 0;
    }
    for (int i = 0; i < in.n; i++) {
        const PopRec& r = in.rec[i];
        const float stock = 200.0f * (float)r.r;
        const float s = stock + 100.0f, sk = s + 100.0f;
        const float e = stock * p.treK;
        const bool vt = (r.type >> 8) == 0x0B;
        const float es = fmaxf(e + 100.0f, vt ? fmaxf(p.spawnFloor, p.vtSpawn) : p.spawnFloor);
        const float ek = fmaxf(e + 200.0f, vt ? fmaxf(p.keepFloor, p.vtKeep) : p.keepFloor);
        const bool inFlight = r.state == 1 || r.state == 2;
        if (r.state == 3) {
            continue;
        }
        if (inFlight ? r.d <= sk : r.d <= s) {
            out.base++;
            baseParts += r.state == 2 ? 0 : in.partsPer;
            baseBytes += r.cost;
        } else if ((inFlight ? r.d <= ek : r.d <= es) && out.cands < (int)std::size(g_popCands)) {
            g_popCands[out.cands].d = r.d;
            g_popCands[out.cands].alive = r.state == 2;
            g_popCands[out.cands].cost = r.cost;
            out.candsAlive += r.state == 2;
            out.cands++;
        }
    }
    qsort(g_popCands, (size_t)out.cands, sizeof(PopCand), popCandCmp);
    for (int i = 0; i < in.ansN; i++) {
        const PopRec& r = in.ansRec[i];
        out.ansAlive += r.state == 2;
        ansAliveBytes += r.state == 2 ? r.cost : 0;
    }
    for (int i = 0; i < in.ansN; i++) {
        const PopRec& r = in.ansRec[i];
        if (r.state > 2) {
            continue;
        }
        const float s = 20.0f * (float)r.r, sk = s + 100.0f;
        const float e = s * p.ansK;
        const float es = fmaxf(e, p.ansSpawnFloor);
        const float ek = fmaxf(e + 100.0f, p.ansKeepFloor);
        const bool inFlight = r.state == 1 || r.state == 2;
        if (inFlight ? r.d <= sk : r.d <= s) {
            out.ansBase++;
            ansBaseParts += r.state == 2 ? 0 : in.ansPartsPer;
            ansBaseBytes += r.cost;
        } else if ((inFlight ? r.d <= ek : r.d <= es) && out.ansCands < (int)std::size(g_popAnsCands)) {
            g_popAnsCands[out.ansCands].d = r.d;
            g_popAnsCands[out.ansCands].alive = r.state == 2;
            g_popAnsCands[out.ansCands].cost = r.cost;
            out.ansCandsAlive += r.state == 2;
            out.ansCands++;
        }
    }
    qsort(g_popAnsCands, (size_t)out.ansCands, sizeof(PopCand), popCandCmp);
    int scrNeed = in.type0Cap > in.type0Used ? in.type0Cap - in.type0Used : 0;
    if (!in.field) {
        scrNeed = 0;  // the pieces are all made at area setup
    } else if (scrNeed > kPopScrStreamMax) {
        scrNeed = kPopScrStreamMax;
    }
    const int worldRes = in.worldRes > 0 ? in.worldRes : in.worldCap;
    const int typedRes = in.typedRes > 0 ? in.typedRes : in.typedCap;
    const int partRes = in.partRes > 0 ? in.partRes : in.partCap;
    const int jointRes = in.jointRes > 0 ? in.jointRes : in.jointCap;
    const int64_t heapRes = in.heapRes > 0 ? in.heapRes : in.heapCap;
    const int64_t kHeapOff = (int64_t)1 << 40;  // no heap budget: never binds
    const int totalAlive = out.alive + out.ansAlive;
    const int64_t totalAliveBytes = aliveBytes + ansAliveBytes;
    const int ansOther = in.animalCount > out.ansAlive ? in.animalCount - out.ansAlive : 0;
    for (int keep = 0; keep < 2; keep++) {
        int ob = in.worldCap - popReserve(worldRes, keep) - (in.worldUsed - totalAlive);
        int ob2 = in.typedCap - popReserve(typedRes, keep) - (in.typedUsed - totalAlive);
        ob = (ob < ob2 ? ob : ob2) - out.base - out.ansBase;
        int pb = in.partFree - popReserve(partRes, keep) - scrNeed - baseParts - ansBaseParts;
        int64_t hb = in.heapCap > 0
                         ? in.heapCap - popReserveBytes(heapRes, keep) - (in.heapUsed - totalAliveBytes) -
                               baseBytes - ansBaseBytes
                         : kHeapOff;
        const bool joints = in.jointFree >= popReserve(jointRes, keep);
        bool items = false;
        if (p.itsFloor > 0.0f && joints && ob >= in.itemNeed && pb >= in.itemNeed * in.partsPer &&
            hb >= (int64_t)in.itemNeed * kPopItemCost) {
            items = true;
            ob -= in.itemNeed;
            pb -= in.itemNeed * in.partsPer;
            hb -= (int64_t)in.itemNeed * kPopItemCost;
        }
        int ab = kPopAnimalCap - (keep ? kPopAnimalReserveKeep : kPopAnimalReserveSpawn) - ansOther - out.ansBase;
        float ansCap = kPopNoCap;
        if (!joints || ab < 0 || ob < 0 || pb < 0 || hb < 0) {
            ansCap = 0.0f;
        } else {
            for (int i = 0; i < out.ansCands; i++) {
                const int pNeed = g_popAnsCands[i].alive ? 0 : in.ansPartsPer;
                if (ab < 1 || ob < 1 || pb < pNeed || hb < (int64_t)g_popAnsCands[i].cost) {
                    ansCap = fmaxf(0.0f, g_popAnsCands[i].d - 0.5f);
                    break;
                }
                ab -= 1;
                ob -= 1;
                pb -= pNeed;
                hb -= g_popAnsCands[i].cost;
            }
        }
        float cap = kPopNoCap;
        if (!joints || ob < 0 || pb < 0 || hb < 0) {
            cap = 0.0f;
        } else {
            for (int i = 0; i < out.cands; i++) {
                const int pNeed = g_popCands[i].alive ? 0 : in.partsPer;
                if (ob < 1 || pb < pNeed || hb < (int64_t)g_popCands[i].cost) {
                    cap = fmaxf(0.0f, g_popCands[i].d - 0.5f);
                    break;
                }
                ob -= 1;
                pb -= pNeed;
                hb -= g_popCands[i].cost;
            }
        }
        if (keep) {
            out.keepCap = cap;
            out.ansKeepCap = ansCap;
            out.itemsKeep = items;
        } else {
            out.spawnCap = cap;
            out.ansSpawnCap = ansCap;
            out.itemsSpawn = items;
        }
    }
    out.spawnCap = fminf(out.spawnCap, out.keepCap);
    out.ansSpawnCap = fminf(out.ansSpawnCap, out.ansKeepCap);
    out.itemsKeep = out.itemsKeep || out.itemsSpawn;
    if (p.ext && in.field && p.scrR > 2000.0f) {
        const int room = in.partFree - popReserve(partRes, in.scrWasOn) - scrNeed;
        out.scrOn = room >= 0;
    }
}

// ---- in game: the watcher's snapshot of the spawners and the lists ----

struct PopSnap {
    int area;
    float player[3], player1[3];
    int worldCap, worldUsed, typedCap, typedUsed, type0Cap, type0Used;
    int partCap, partFree, jointCap, jointFree;
    int64_t heapCap, heapUsed;  // g_ObjHeap's size; the typed objects' blocks in it
    int n, partsMax;
    int animalCount, ansN, ansPartsMax;
    float itsFloor;  // the floor the items are counted for
    int itemNeed;
    bool lists;      // the three vectors exist (an area is loaded)
    int outside;     // 1..4 TRE, 5 ANS: that spawner table is not in g_AreaHeap
};
static PopRec g_popRecs[4096], g_popAnsRecs[256];

static bool popAreaGroupActive(const uint8_t* sel, uint8_t group) {
    if ((uint8_t)(group - 1) >= 0x1Fu) return true;
    if (group == 0x0Fu) return (*(const volatile uint8_t*)(sel + 0xA0) & 1u) != 0;
    const uint32_t bit = (uint32_t)group + 0xFu;
    const uint32_t word = *(const volatile uint32_t*)(sel + 0xA0 + 4 * (bit >> 5));
    return (word & (0x80000000u >> (bit & 31u))) != 0;
}

static void popReadVec(uint32_t rva, int* cap, int* used) {
    const uint64_t* v = *(const uint64_t* const*)(g_eng.main + rva);
    if (!v) {
        *cap = *used = -1;
        return;
    }
    *used = (int)(uint32_t)((v[1] - v[0]) >> 3);
    *cap = (int)(uint32_t)((v[2] - v[0]) >> 3);
}

static float popDist(const float* p, float x, float y, float z) {
    const float dx = x - p[0], dy = y - p[1], dz = z - p[2];
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

// Reads the lists only while an area runs: at an area's teardown and at quit
// the game releases what they point to, and at quit Mem_DestroyHeaps
// (1BE200) frees the heaps' memory itself, so a read then faults. The
// spawner's tables and the items' records are the area's data, in
// g_AreaHeap: each is read only inside that heap's region (zero once
// destroyed).
static void popSnapshot(void* arg) {
    PopSnap& s = *(PopSnap*)arg;
    const uint8_t* m = g_eng.main;
    s.lists = false;
    if (*(const volatile int32_t*)(m + kPopSysFlagsRva) >= 0 ||
        *(const volatile uint8_t*)(m + kPopGameStateRva) != 4) {
        return;  // quitting, or an area loading or being torn down
    }
    const uint8_t* aLo = *(const uint8_t* const volatile*)(m + kPopAreaHeapRva + 0x20);
    const size_t areaBytes = *(const volatile uint32_t*)(m + kPopAreaHeapRva + 0x130);
    if (!aLo || !areaBytes) {
        return;
    }
    auto inArea = [&](const uint8_t* p, size_t n) {
        return n <= areaBytes && uintptr_t(p) - uintptr_t(aLo) <= areaBytes - n;
    };
    s.area = *(const volatile uint16_t*)(m + kPopAreaIdRva);
    memcpy(s.player, (const void*)(m + kPopPlayerRva), 12);
    memcpy(s.player1, (const void*)(m + kPopPlayer1Rva), 12);
    s.animalCount = *(const volatile uint16_t*)(m + kPopAnimalCountRva);
    popReadVec(kPopWorldVecRva, &s.worldCap, &s.worldUsed);
    popReadVec(kPopType0VecRva, &s.type0Cap, &s.type0Used);
    popReadVec(kPopTypedVecRva, &s.typedCap, &s.typedUsed);
    s.lists = s.worldCap > 0 && s.typedCap > 0 && s.type0Cap >= 0;
    s.partCap = *(const volatile int32_t*)(m + kPopPartCapRva);
    s.partFree = *(const volatile int32_t*)(m + kPopPartFreeRva);
    s.jointCap = *(const volatile int32_t*)(m + kPopJointCapRva);
    s.jointFree = *(const volatile int32_t*)(m + kPopJointFreeRva);
    // g_ObjHeap: its size, and what the live typed objects take of it (each
    // its factory block; types 0 and 0x1000 live in other heaps)
    const size_t objectBytes = *(const volatile uint32_t*)(m + kPopObjHeapRva + 0x130);
    s.heapCap = objectBytes;
    s.heapUsed = 0;
    // the objects g_ObjHeap holds lie in its region; at an area change the
    // spawner's tables can point elsewhere for a few ticks (into the last
    // area's freed data), which the reads below must not follow
    const uint8_t* lo = *(const uint8_t* const*)(m + kPopObjHeapRva + 0x20);
    auto inHeap = [&](const uint8_t* o, size_t n) {
        return lo && n <= objectBytes && uintptr_t(o) - uintptr_t(lo) <= objectBytes - n;
    };
    auto abortSnap = [&](int out) {
        s.lists = false;
        s.outside = out;
        s.n = s.partsMax = s.ansN = s.ansPartsMax = 0;
    };
    if (const uint64_t* v = *(const uint64_t* const*)(m + kPopTypedVecRva)) {
        const uint8_t* const* it = (const uint8_t* const*)v[0];
        const uint8_t* const* end = (const uint8_t* const*)v[1];
        for (int k = 0; it && it < end && k < 0x8000; it++, k++) {
            const uint8_t* obj = *it;
            if (inHeap(obj, 0xE70)) {  // the others (types 0 and 0x1000) are in other heaps
                s.heapUsed += popTypeCost(*(const uint32_t*)(obj + 0xE6C));
            }
        }
    }
    s.n = 0;
    s.partsMax = 0;
    for (int t = 0; t < 4; t++) {
        const uint8_t* tab = *(const uint8_t* const*)(m + kPopSpawnerRva + 8 * t);
        if (!tab) {
            continue;
        }
        if (!inArea(tab, 4) || !inArea(tab, 4 + 0x28 * (size_t)*(const uint16_t*)tab)) {
            abortSnap(t + 1);
            return;
        }
        const int cnt = *(const uint16_t*)tab;
        for (int i = 0; i < cnt && s.n < (int)std::size(g_popRecs); i++) {
            const uint8_t* r = tab + 4 + 0x28 * i;
            const uint16_t id = *(const uint16_t*)r;
            if ((uint16_t)(id - 1) > 0xFFFD) {
                continue;
            }
            PopRec& o = g_popRecs[s.n++];
            o.type = id;
            o.d = popDist(s.player, (float)*(const int16_t*)(r + 0xA), (float)*(const int16_t*)(r + 0xC),
                          (float)*(const int16_t*)(r + 0xE));
            o.r = r[0x14];
            o.state = *(const volatile uint8_t*)(r + 0x15);
            o.cost = popTypeCost(id);
            if (o.state == 2) {
                // 21104B sets state 2 before 2114F5 publishes the object.
                // Until then +20 can still contain a retry counter in the
                // low word of an old pointer (2111B5). Reserve a pending
                // spawn until the factory type and record agree.
                const auto slot = (const uint8_t* const volatile*)(r + 0x20);
                const uint8_t* obj = *slot;
                if (!obj) {
                    o.state = 1;
                    continue;
                }
                if (!inHeap(obj, 0xE8C)) {
                    if (o.cost) {
                        abortSnap(0);  // a g_ObjHeap type outside it: the tables are being replaced
                        return;
                    }
                    continue;
                }
                // Read cModel::partCount (20C963/20D337), never the part
                // links, which the game thread may already be recycling.
                const int parts = *(const volatile uint8_t*)(obj + 0xD75);
                if (*(const volatile uint32_t*)(obj + 0xE88) != id || *slot != obj ||
                    *(const volatile uint8_t*)(r + 0x15) != 2) {
                    o.state = 1;
                    continue;
                }
                if (parts > s.partsMax) {
                    s.partsMax = parts;
                }
            }
        }
    }
    // the ANS table (+0x28 on g_ObjSpawner)
    s.ansN = 0;
    s.ansPartsMax = 0;
    if (const uint8_t* ansTab = *(const uint8_t* const*)(m + kPopSpawnerRva + 0x28)) {
        if (!inArea(ansTab, 4) || !inArea(ansTab, 4 + 0x28 * (size_t)*(const uint16_t*)ansTab)) {
            abortSnap(5);
            return;
        }
        const uint8_t* areaSel = *(const uint8_t* const volatile*)(m + kPopAreaSaveMgrRva);
        const bool isNight = (*(const volatile uint32_t*)(m + kPopSaveClockRva) % 1800000u) > 1170000u;
        const int cnt = *(const uint16_t*)ansTab;
        for (int i = 0; i < cnt && s.ansN < (int)std::size(g_popAnsRecs); i++) {
            const uint8_t* r = ansTab + 4 + 0x28 * i;
            const uint16_t id = *(const uint16_t*)r;
            if ((uint16_t)(id - 1) > 0xFFFD) {
                continue;
            }
            const uint8_t st = *(const volatile uint8_t*)(r + 0x15);
            if (st > 2) {
                continue;
            }
            if (st == 0) {
                if ((r[0x13] & (isNight ? 1u : 2u)) != 0 || (areaSel && !popAreaGroupActive(areaSel, r[0x11]))) {
                    continue;
                }
            }
            PopRec& o = g_popAnsRecs[s.ansN++];
            o.type = id;
            o.d = popDist(s.player1, (float)*(const int16_t*)(r + 0xA), (float)*(const int16_t*)(r + 0xC),
                          (float)*(const int16_t*)(r + 0xE));
            o.r = r[0x14];
            o.state = st;
            o.cost = popTypeCost(id);
            if (o.state == 2) {
                const auto slot = (const uint8_t* const volatile*)(r + 0x20);
                const uint8_t* obj = *slot;
                if (!obj) {
                    o.state = 1;
                    continue;
                }
                if (!inHeap(obj, 0xE8C)) {
                    if (o.cost) {
                        abortSnap(0);
                        return;
                    }
                    continue;
                }
                const int parts = *(const volatile uint8_t*)(obj + 0xD75);
                if (*(const volatile uint32_t*)(obj + 0xE88) != id || *slot != obj ||
                    *(const volatile uint8_t*)(r + 0x15) != 2) {
                    o.state = 1;
                    continue;
                }
                if (parts > s.ansPartsMax) {
                    s.ansPartsMax = parts;
                }
            }
        }
    }
    // the items the floor would bring out: an item and a hiding place per
    // slot, each while waiting (state 1 or 2) between 20 r and the floor
    // (slots that place by a matrix, kind 0xC, counted wherever they are)
    s.itemNeed = 0;
    if (s.itsFloor > 0.0f) {
        const uint8_t* slot = m + kPopItemMgrRva + 0x20;
        for (int i = 0; i < 0x80; i++, slot += 0x58) {
            const uint16_t fl = *(const uint16_t*)(slot + 0x2A);
            if (!(fl & 1) || (fl & 0x3C)) {
                continue;  // free, dynamic, hidden or forced
            }
            const uint8_t* rec = *(const uint8_t* const*)(slot + 0x20);
            if (!rec || !inArea(rec, 0x15)) {
                continue;
            }
            const float r20 = 20.0f * (float)rec[0x14];
            bool in = true;
            if (rec[3] != 0xC) {
                const float d = popDist(s.player, (float)*(const int16_t*)(rec + 0xA),
                                        (float)*(const int16_t*)(rec + 0xC),
                                        (float)*(const int16_t*)(rec + 0xE));
                in = d > r20 && d <= s.itsFloor;
            }
            if (!in) {
                continue;
            }
            s.itemNeed += (slot[8] == 1 || slot[8] == 2) && !*(const void* const*)slot;
            s.itemNeed += (slot[0xA] == 1 || slot[0xA] == 2) && !*(const void* const*)(slot + 0x10);
        }
    }
}

static struct {
    PopSnap snap;
    PopParams par;
    PopGuardOut out;
    int mode;
    float fogEnd;
    bool scrOn;
    int partsPer;
    bool valid;            // a snapshot went through
    int lastArea;
    LONGLONG areaAt;       // when the area last changed (0: logged)
    LONGLONG lastLog;
    // since the area loaded: the most objects other than the scenery
    // spawner's in each list, and the least free in each heap (what the
    // reserves must hold)
    int peakWorld, peakTyped, minPartFree, minJointFree;
    int64_t peakHeap;      // the most g_ObjHeap bytes the typed objects took
    bool room;             // this area's lists came from the room's row
    LONG roomSeq;          // the room's last area logged
    int outsideArea;       // the last area logged with a table outside g_AreaHeap
} g_popState = {};

// Whether the lists in force are the ones the room made for this area (the
// capacities are the enlarged row's), and if so the stock row's capacities,
// which the reserves are taken from.
static bool popRoomInForce(const PopSnap& s, PopGuardIn& in) {
    const auto& R = g_popRoom;
    if (!g_popRoomDone || !R.on || R.area != s.area) {
        return false;
    }
    const PopRht& n = R.out.row;
    const PopRht& o = R.in.stock;
    auto nodes = [&](int16_t v) {
        return R.in.scale15 ? (int)(int16_t)(int)((float)(int)v * 1.5f) : (int)v;
    };
    if (s.worldCap != n.t0 + n.typed || s.typedCap != n.typed || s.partCap != nodes(n.parts) ||
        s.jointCap != nodes(n.joints) || s.heapCap != (int64_t)n.objHeap8 * 8) {
        return false;
    }
    in.worldRes = o.t0 + o.typed;
    in.typedRes = o.typed;
    in.partRes = nodes(o.parts);
    in.jointRes = nodes(o.joints);
    in.heapRes = (int64_t)o.objHeap8 * 8;
    return true;
}

// Wider vegetation streaming only in auto, with the enlarged area's lists verified.
// Keep item, map, animal and NPC ranges independent of camera projection.
static void widenScenery(PopParams& par, int mode, bool room, float fogEnd, int limit) {
    if (mode || !room || !par.ext || !g_popVt || !g_sceneryEdges) return;
    float projection[16];
    memcpy(projection, g_eng.main + 0x9CEE00, sizeof(projection));
    const float reach = scenery_coverage::spawnReach(par.spawnFloor, fogEnd, limit, projection);
    if (reach > par.spawnFloor) {
        par.vtSpawn = reach;
        par.vtKeep = reach + 100.f;
    }
}

// Each watcher tick: the mode's radii, the guard's caps, into the cave.
static void popInUpdate(LONGLONG now) {
    volatile float* p = g_pop;
    if (!p || g_popDone != kPopSiteCount) {
        return;
    }
    const int mode = drawModeNow();
    const float fs = g_fogStart ? *g_fogStart : 0.0f, fe = g_fogEnd ? *g_fogEnd : 0.0f;
    const bool fogOff = g_drawFogOffAt && (*(const volatile uint8_t*)g_drawFogOffAt & 8);
    const int limit = g_drawMaxSlot ? (int)*g_drawMaxSlot : 32767;
    PopParams par = popInParams(mode, fs, fe, fogOff, limit);
    PopSnap snap = {};
    snap.itsFloor = par.itsFloor;
    const DWORD fault = guardedCall(popSnapshot, &snap);
    auto& st = g_popState;
    st.mode = mode;
    st.fogEnd = fe;
    st.par = par;
    if (!fault && snap.outside && snap.area != st.outsideArea) {
        st.outsideArea = snap.area;
        logf("pop-in: area %04X: spawner table %d is not in the area heap; the shipped radii "
             "here", snap.area, snap.outside);
    }
    if (fault || !snap.lists) {
        // mid-load: back to the shipped radii until this area's lists are
        // counted, so the new area's first ticks can't spawn on the last
        // area's caps
        p[kPopSpawnCap] = 0.0f;
        p[kPopKeepCap] = 0.0f;
        p[kPopVtSpawn] = 0.0f;
        p[kPopVtKeep] = 0.0f;
        p[kPopAnsSpawnCap] = 0.0f;
        p[kPopAnsKeepCap] = 0.0f;
        p[kPopItsSpawnFloor] = 0.0f;
        p[kPopItsKeepFloor] = 0.0f;
        p[kPopScrSpawnSq] = 4.0e6f;
        p[kPopScrKeepSq] = 4.41e6f;
        st.scrOn = false;
        return;
    }
    if (snap.area != st.lastArea) {
        st.lastArea = snap.area;
        st.areaAt = now ? now : 1;
        st.scrOn = false;
        st.peakWorld = st.peakTyped = 0;
        st.minPartFree = snap.partCap;
        st.minJointFree = snap.jointCap;
        st.peakHeap = 0;
    }
    st.snap = snap;
    st.valid = true;
    st.partsPer = snap.partsMax > 0 ? snap.partsMax : 8;
    PopGuardIn in = {};
    in.worldCap = snap.worldCap;
    in.worldUsed = snap.worldUsed;
    in.typedCap = snap.typedCap;
    in.typedUsed = snap.typedUsed;
    in.type0Cap = snap.type0Cap;
    in.type0Used = snap.type0Used;
    in.partCap = snap.partCap;
    in.partFree = snap.partFree;
    in.jointCap = snap.jointCap;
    in.jointFree = snap.jointFree;
    in.heapCap = snap.heapCap;
    in.heapUsed = snap.heapUsed;
    st.room = popRoomInForce(snap, in);
    widenScenery(par, mode, st.room, fe, limit);
    st.par = par;
    in.partsPer = st.partsPer;
    in.itemNeed = snap.itemNeed;
    in.field = (snap.area >> 8) == 0x0F;
    in.scrWasOn = st.scrOn;
    in.par = par;
    in.n = snap.n;
    in.rec = g_popRecs;
    in.animalCount = snap.animalCount;
    in.ansPartsPer = snap.ansPartsMax > 0 ? snap.ansPartsMax : kPopRoomPartsPerAns;
    in.ansN = snap.ansN;
    in.ansRec = g_popAnsRecs;
    computePopInGuard(in, st.out);
    st.peakWorld = std::max(st.peakWorld, snap.worldUsed - (st.out.alive + st.out.ansAlive));
    st.peakTyped = std::max(st.peakTyped, snap.typedUsed - (st.out.alive + st.out.ansAlive));
    st.minPartFree = std::min(st.minPartFree, snap.partFree);
    st.minJointFree = std::min(st.minJointFree, snap.jointFree);
    st.peakHeap = std::max(st.peakHeap, snap.heapUsed);
    st.scrOn = st.out.scrOn;
    const PopGuardOut& o = st.out;
    p[kPopTreK] = par.treK;
    p[kPopSpawnFloor] = par.spawnFloor;
    p[kPopKeepFloor] = par.keepFloor;
    p[kPopVtSpawn] = par.vtSpawn;
    p[kPopVtKeep] = par.vtKeep;
    p[kPopAnsK] = par.ansK;
    p[kPopAnsSpawnFloor] = par.ansSpawnFloor;
    p[kPopAnsKeepFloor] = par.ansKeepFloor;
    p[kPopSpawnCap] = o.spawnCap;
    p[kPopKeepCap] = o.keepCap;
    p[kPopAnsSpawnCap] = o.ansSpawnCap;
    p[kPopAnsKeepCap] = o.ansKeepCap;
    p[kPopItsSpawnFloor] = o.itemsSpawn ? par.itsFloor : 0.0f;
    p[kPopItsKeepFloor] = o.itemsKeep ? par.itsFloor : 0.0f;
    const float scrR = o.scrOn ? par.scrR : 2000.0f;
    const float scrK = o.scrOn ? (mode >= 2 ? 2100.0f * (float)mode : scrR + 100.0f) : 2100.0f;
    p[kPopScrSpawnSq] = o.scrOn ? scrR * scrR : 4.0e6f;
    p[kPopScrKeepSq] = o.scrOn ? scrK * scrK : 4.41e6f;
    p[kPopStandInMul] = par.standInMul;
    p[kPopStandInFloor] = par.standInFloor;
}

static void popCapName(float v, char* buf, size_t n) {
    if (v >= kPopNoCap) {
        snprintf(buf, n, "none");
    } else {
        snprintf(buf, n, "%.0f", (double)v);
    }
}

// On an area change (5 s after it, once the area's objects are out) and
// once a minute while the draw distance is not 1; at once with force.
// A mode change asks for a line; the watcher writes it after its next
// popInUpdate, so the line shows the new mode's radii.
static volatile LONG g_popLogPending = 0;
static void popInRequestLog() { InterlockedExchange(&g_popLogPending, 1); }

static void popInLog(LONGLONG now, bool force) {
    auto& st = g_popState;
    if (g_popLogPending && st.mode == drawModeNow()) {
        force = InterlockedExchange(&g_popLogPending, 0) != 0 || force;
    }
    if (!g_pop || g_popDone != kPopSiteCount || !st.valid) {
        return;
    }
    const bool area = st.areaAt && now - st.areaAt >= 5 * g_qpcFreq;
    const bool minute = st.mode != 1 && (!st.lastLog || now - st.lastLog >= 60 * g_qpcFreq);
    if (!force && !area && !minute) {
        return;
    }
    if (area) {
        st.areaAt = 0;
    }
    st.lastLog = now;
    const PopSnap& s = st.snap;
    const volatile float* p = g_pop;
    char m[8], sc[16], kc[16], asc[16], akc[16];
    popCapName(st.out.spawnCap, sc, sizeof(sc));
    popCapName(st.out.keepCap, kc, sizeof(kc));
    popCapName(st.out.ansSpawnCap, asc, sizeof(asc));
    popCapName(st.out.ansKeepCap, akc, sizeof(akc));
    if (st.par.vtSpawn > 0) {
        logf("screen edges: area %04X, vegetation spawn %.0f, keep %.0f, before the room caps",
             s.area, (double)st.par.vtSpawn, (double)st.par.vtKeep);
    }
    logf("pop-in: area %04X, draw distance %s, fog end %.0f; typed %d/%d, world %d/%d, parts free "
         "%d/%d (%d per spawn), joints free %d/%d, object heap used %lld/%lld KB%s; TRE alive %d of %d, "
         "%d of %d past the shipped radii out; R_fit %s (keep %s); ANS table %d/%d, alive %d of %d, "
         "%d of %d past (cap %s/%s); floors: spawn %.0f, keep %.0f, "
         "items %.0f, map pieces %.0f, stand-ins %.0f (x%.0f), animals %.0f; since the area loaded: others at most "
         "%d world, %d typed; least free %d parts, %d joints; object heap at most %lld KB",
         s.area, drawModeName(st.mode, m, sizeof(m)), (double)st.fogEnd, s.typedUsed, s.typedCap,
         s.worldUsed, s.worldCap, s.partFree, s.partCap, st.partsPer, s.jointFree, s.jointCap,
         (long long)(s.heapUsed >> 10), (long long)(s.heapCap >> 10), st.room ? " (room)" : "",
         st.out.alive, s.n, st.out.candsAlive, st.out.cands, sc, kc,
         s.animalCount, kPopAnimalCap, st.out.ansAlive, s.ansN, st.out.ansCandsAlive, st.out.ansCands,
         asc, akc, (double)p[kPopSpawnFloor], (double)p[kPopKeepFloor],
         (double)p[kPopItsSpawnFloor], (double)sqrtf(p[kPopScrSpawnSq]),
         (double)p[kPopStandInFloor], (double)p[kPopStandInMul], (double)p[kPopAnsSpawnFloor],
         st.peakWorld, st.peakTyped, st.minPartFree, st.minJointFree, (long long)(st.peakHeap >> 10));
}

// Once per area set up through the hook (from the watcher): the row the
// game got, stock -> now.
static void popRoomLog() {
    auto& R = g_popRoom;
    auto& st = g_popState;
    const LONG seq = R.seq;
    if (!g_popRoomDone || seq == st.roomSeq) {
        return;
    }
    st.roomSeq = seq;
    const PopRht& o = R.in.stock;
    const PopRht& n = R.out.row;
    const double mb = 1.0 / (1 << 20);
    if (R.fault) {
        logf("pop-in room: area %04X: fault %08lX while sizing, the stock budgets", R.area, R.fault);
    } else if (!R.on) {
        static const char* const why[] = {"?", "PopInRoom=0", "draw distance 1 when it loaded",
                                          "nothing to make room for", "no room under the limit"};
        logf("pop-in room: area %04X: stock budgets (%s; %d TRE records, %d item slots, %d animals; "
             "budgets %.1f MB of the default heap, limit %.1f)", R.area,
             why[R.why >= 1 && R.why <= 4 ? R.why : 0], R.in.nTre, R.in.nIts, R.in.nAns,
             (double)R.out.stockBytes * mb, (double)R.out.limit * mb);
    } else {
        logf("pop-in room: area %04X: typed %d -> %d, world %d -> %d, object heap %d -> %d KB, parts "
             "%d -> %d, joints %d -> %d%s, item heap %d -> %d KB, enc heap %d -> %d KB "
             "(for %d TRE records, %d item slots, %d animals; %d/16 of the full room); "
             "budgets %.1f -> %.1f MB of the %.0f MB default heap (limit %.1f; %.1f MB free before, largest block %.1f)",
             R.area, o.typed, n.typed, o.t0 + o.typed, n.t0 + n.typed, o.objHeap8 / 128, n.objHeap8 / 128,
             o.parts, n.parts, o.joints, n.joints, R.in.scale15 ? " (x1.5 after, as shipped)" : "",
             (int)((int64_t)o.item5 * 5 >> 10), (int)((int64_t)n.item5 * 5 >> 10),
             (int)((int64_t)o.enc8 * 8 >> 10), (int)((int64_t)n.enc8 * 8 >> 10),
             R.in.nTre, R.in.nIts, R.in.nAns, R.out.frac16, (double)R.out.stockBytes * mb, (double)R.out.bytes * mb,
             (double)(R.in.pool ? R.in.pool : kPopStockPool) * mb, (double)R.out.limit * mb, (double)R.defFree * mb, (double)R.in.largestFree * mb);
    }
}

// ---- offline ----

// tools/verify_pop_in.py: map main.dll without running it, run the real
// install, write the cave (cave.bin) and the eight sites' bytes (32 each,
// sites.bin: the seven spawner sites, then the room's 494C7F).
extern "C" __declspec(dllexport) int OkamiPopInSelfTest(const char* mainPath, const char* outDir) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\report.txt", outDir);
    FILE* rep = fopen(path, "w");
    if (!rep) {
        return 2;
    }
    HMODULE mod = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!mod) {
        fprintf(rep, "FAIL load %s (%lu)\n", mainPath, GetLastError());
        fclose(rep);
        return 1;
    }
    g_eng.main = (uint8_t*)mod;
    uint8_t* cave = allocNear(g_eng.main, 4096);
    if (!cave) {
        fprintf(rep, "FAIL no cave\n");
        fclose(rep);
        return 1;
    }
    // cave + 0x40 gets the normal scenery stub; the wider one is tested below.
    const bool screenEdges = g_cfg.sceneryAtScreenEdges;
    g_cfg.sceneryAtScreenEdges = false;
    installPopInSites(cave, 4096);
    g_cfg.sceneryAtScreenEdges = screenEdges;
    if (g_popDone == kPopSiteCount) {
        installPopInRoom(cave, 4096);
    }
    // The offline verifier also runs the optional vegetation variant
    // against the same slots and return address as the normal stub.
    if (!popVtLayout(g_eng.main) || popEmitTre(cave + 0x380, g_pop, true) > 0x80) {
        fprintf(rep, "FAIL vegetation layout or stub size\n");
        fclose(rep);
        return 1;
    }
    fprintf(rep, "main %p\ncave %p\ndone %d\nroom %d\nroomfn %p\n", (void*)mod, (void*)cave, g_popDone,
            g_popRoomDone, (void*)&popRoomRow);
    snprintf(path, sizeof(path), "%s\\cave.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(cave, 1, 4096, f);
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s\\sites.bin", outDir);
    if (FILE* f = fopen(path, "wb")) {
        const uint32_t at[kPopSiteCount] = {kPopTreSite, kPopItsSites[0], kPopItsSites[1],
                                            kPopScrSites[0], kPopScrSites[1], kPopStandInSite,
                                            kPopAnsSite};
        for (uint32_t a : at) {
            fwrite(g_eng.main + a, 1, 32, f);
        }
        fwrite(g_eng.main + kPopRoomSite, 1, 32, f);
        fclose(f);
    }
    const bool ok = g_popDone == kPopSiteCount && g_popRoomDone == 1;
    fprintf(rep, ok ? "PASS\n" : "FAIL install %d of %d, room %d\n", g_popDone, kPopSiteCount, g_popRoomDone);
    fclose(rep);
    return ok ? 0 : 1;
}

// tools/verify_pop_in.py: the mode's radii and the guard on cases from a
// text file. Each case:
//   params <mode> <fog start> <fog end> <fog off> <DrawDistanceMax>
//   lists <world cap> <used> <typed cap> <used> <type-0 cap> <used>
//   heaps <part cap> <free> <joint cap> <free> <parts per spawn>
//   misc <item need> <field> <pieces were on>
//   res <world> <typed> <parts> <joints>   (optional: the reserves' capacities)
//   heap <cap> <used> <reserve cap>        (optional: g_ObjHeap bytes)
//   rec <distance> <r> <state> [cost]      (any number)
//   end
// and one line out per case: the mode's eight values and the guard's.
extern "C" __declspec(dllexport) int OkamiPopInGuardTest(const char* inPath, const char* outPath) {
    FILE* f = fopen(inPath, "r");
    if (!f) {
        return 2;
    }
    FILE* o = fopen(outPath, "w");
    if (!o) {
        fclose(f);
        return 2;
    }
    static PopRec recs[4096], ansRecs[256];
    PopGuardIn in = {};
    int n = 0, ansN = 0;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        int mode, off, mx, a, b, c, e4;
        long long h1, h2, h3;
        unsigned cost;
        float fs, fe, d;
        if (sscanf(line, "params %d %f %f %d %d", &mode, &fs, &fe, &off, &mx) == 5) {
            in.par = popInParams(mode, fs, fe, off != 0, mx);
        } else if (sscanf(line, "lists %d %d %d %d %d %d", &in.worldCap, &in.worldUsed, &in.typedCap,
                          &in.typedUsed, &in.type0Cap, &in.type0Used) == 6) {
        } else if (sscanf(line, "heaps %d %d %d %d %d", &in.partCap, &in.partFree, &in.jointCap,
                          &in.jointFree, &in.partsPer) == 5) {
        } else if (sscanf(line, "misc %d %d %d", &a, &b, &c) == 3) {
            in.itemNeed = a;
            in.field = b != 0;
            in.scrWasOn = c != 0;
        } else if (sscanf(line, "animal %d %d", &a, &b) == 2) {
            in.animalCount = a;
            in.ansPartsPer = b;
        } else if (sscanf(line, "res %d %d %d %d", &a, &b, &c, &e4) == 4) {
            in.worldRes = a;
            in.typedRes = b;
            in.partRes = c;
            in.jointRes = e4;
        } else if (sscanf(line, "heap %lld %lld %lld", &h1, &h2, &h3) == 3) {
            in.heapCap = h1;
            in.heapUsed = h2;
            in.heapRes = h3;
        } else if (int k = sscanf(line, "rec %f %d %d %u", &d, &a, &b, &cost); k >= 3) {
            if (n < (int)std::size(recs)) {
                recs[n].d = d;
                recs[n].r = (uint8_t)a;
                recs[n].state = (uint8_t)b;
                recs[n].cost = k == 4 ? cost : 0;
                n++;
            }
        } else if (int k = sscanf(line, "ans %f %d %d %u", &d, &a, &b, &cost); k >= 3) {
            if (ansN < (int)std::size(ansRecs)) {
                ansRecs[ansN].d = d;
                ansRecs[ansN].r = (uint8_t)a;
                ansRecs[ansN].state = (uint8_t)b;
                ansRecs[ansN].cost = k == 4 ? cost : 0;
                ansN++;
            }
        } else if (!strncmp(line, "end", 3)) {
            in.n = n;
            in.rec = recs;
            in.ansN = ansN;
            in.ansRec = ansRecs;
            PopGuardOut out;
            computePopInGuard(in, out);
            const PopParams& p = in.par;
            fprintf(o,
                    "%.9g %.9g %.9g %.9g %.9g %.9g %.9g %d | %.9g %.9g %d %d %d %d %d %d %d | "
                    "%.9g %.9g %.9g %.9g %.9g %d %d %d %d\n",
                    (double)p.treK, (double)p.spawnFloor, (double)p.keepFloor, (double)p.itsFloor,
                    (double)p.scrR, (double)p.standInMul, (double)p.standInFloor, p.ext ? 1 : 0,
                    (double)out.spawnCap, (double)out.keepCap, out.itemsSpawn, out.itemsKeep,
                    out.scrOn, out.base, out.cands, out.alive, out.candsAlive,
                    (double)p.ansK, (double)p.ansSpawnFloor, (double)p.ansKeepFloor,
                    (double)out.ansSpawnCap, (double)out.ansKeepCap,
                    out.ansBase, out.ansCands, out.ansAlive, out.ansCandsAlive);
            in = PopGuardIn{};
            n = ansN = 0;
        }
    }
    fclose(f);
    fclose(o);
    return 0;
}

// tools/verify_pop_in.py: the watcher's snapshot on a made-up main.dll: the
// game-main flags and state, g_AreaHeap's region (three pages, then one
// reserved, unreadable), a spawner table of three records and an item's
// record in it, and g_ObjHeap with one object. Memory the snapshot must not
// read is made unreadable, so a read shows as a fault. One line per case:
// <case> <fault code> <lists> <outside> <records> <item need> <most parts> <second state>.
extern "C" __declspec(dllexport) int OkamiPopInSnapshotTest(const char* outPath) {
    FILE* o = fopen(outPath, "w");
    if (!o) {
        return 2;
    }
    const size_t imgSize = (kPopAreaIdRva + 0x1000) & ~(size_t)0xFFF;
    uint8_t* img = (uint8_t*)VirtualAlloc(nullptr, imgSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    uint8_t* area = (uint8_t*)VirtualAlloc(nullptr, 0x4000, MEM_RESERVE, PAGE_NOACCESS);
    uint8_t* objh = (uint8_t*)VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    uint8_t* vecs = (uint8_t*)VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    uint8_t* gone = (uint8_t*)VirtualAlloc(nullptr, 0x1000, MEM_RESERVE, PAGE_NOACCESS);
    if (!img || !area || !objh || !vecs || !gone || !VirtualAlloc(area, 0x3000, MEM_COMMIT, PAGE_READWRITE)) {
        fclose(o);
        return 1;
    }
    uint8_t* const savedMain = g_eng.main;
    g_eng.main = img;
    auto put64 = [](uint8_t* at, const void* p) { memcpy(at, &p, 8); };
    // three vectors {begin, end, capacity}: 2 used of 4, the typed one empty
    for (int v = 0; v < 3; v++) {
        uint8_t* b = vecs + 0x100 * (v + 1);
        put64(vecs + 0x20 * v, b);
        put64(vecs + 0x20 * v + 8, v == 2 ? b : b + 16);
        put64(vecs + 0x20 * v + 16, b + 32);
    }
    // g_ObjHeap: one object, one part
    *(uint32_t*)(img + kPopObjHeapRva + 0x130) = 0x2000;
    put64(img + kPopObjHeapRva + 0x20, objh);
    uint8_t* obj = objh + 0x100;
    uint8_t* ansObj = objh + 0x1000;
    // A stale part link must never be followed, even on a live model.
    put64(obj + 0xD48, gone);
    put64(ansObj + 0xD48, gone);
    // Area save record with group 2 set (word +0xA0 bit 14 = 0x4000) and group 3 clear; daytime clock 0.
    uint8_t* areaSel = vecs + 0x400;
    memset(areaSel, 0, 0xB0);
    *(uint32_t*)(areaSel + 0xA0) = 0x4000u;
    put64(img + kPopAreaSaveMgrRva, areaSel);
    // the spawner's table: 3 records (waiting, out with the object, empty)
    auto table = [&](uint8_t* tab) {
        memset(tab, 0, 4 + 3 * 0x28);
        *(uint16_t*)tab = 3;
        for (int i = 0; i < 2; i++) {
            uint8_t* r = tab + 4 + 0x28 * i;
            *(uint16_t*)r = 0x0B17;
            *(int16_t*)(r + 0xA) = (int16_t)(100 * i);
            r[0x14] = 10;
            r[0x15] = (uint8_t)(i + 1);
        }
        put64(tab + 4 + 0x28 + 0x20, obj);
    };
    auto ansTable = [&](uint8_t* tab) {
        memset(tab, 0, 4 + 6 * 0x28);
        *(uint16_t*)tab = 6;
        auto fill = [&](int i, uint16_t id, uint8_t grp, uint8_t dn, uint8_t st) {
            uint8_t* r = tab + 4 + 0x28 * i;
            *(uint16_t*)r = id;
            *(int16_t*)(r + 0xA) = (int16_t)(100 * i);
            r[0x11] = grp;
            r[0x13] = dn;
            r[0x14] = 10;
            r[0x15] = st;
        };
        fill(0, 0x0500, 0, 0, 1);
        fill(1, 0x0500, 0, 0, 2);
        put64(tab + 4 + 0x28 + 0x20, ansObj);
        fill(2, 0x0500, 0, 2, 0);  // night-only while clock=0 -> filtered out
        fill(3, 0x0500, 3, 0, 0);  // inactive group 3 -> filtered out
        fill(4, 0x0500, 2, 0, 0);  // active group 2 -> kept
        fill(5, 0x0000, 0, 0, 0);  // id 0 -> skipped
    };
    // the item's record: placed by a matrix (counted wherever it is)
    uint8_t* rec = area + 0x800;
    struct Case {
        const char* name;
        int32_t flags;
        uint8_t state;
        bool heapGone, vecsGone, tabOut, tabStraddles, recOut, decommit;
        enum { Normal, Multi, OldType, Unpublished, ShortItem, AnsOut, AnsStraddles } variant = Normal;
    };
    static const Case cases[] = {
        {"run", (int32_t)0x88082001u, 4, false, false, false, false, false, false},
        {"multi", (int32_t)0x88082001u, 4, false, false, false, false, false, false, Case::Multi},
        {"old_type", (int32_t)0x88082001u, 4, false, false, false, false, false, false, Case::OldType},
        {"unpublished", (int32_t)0x88082001u, 4, false, false, false, false, false, false, Case::Unpublished},
        {"short_item", (int32_t)0x88082001u, 4, false, false, false, false, false, false, Case::ShortItem},
        {"ans_outside", (int32_t)0x88082001u, 4, false, false, false, false, false, false, Case::AnsOut},
        {"ans_straddles", (int32_t)0x88082001u, 4, false, false, false, false, false, false, Case::AnsStraddles},
        {"quit", 0x08082001, 4, false, true, true, false, true, false},
        {"teardown", (int32_t)0x88082001u, 5, false, true, true, false, true, false},
        {"loading", (int32_t)0x88082001u, 2, false, true, true, false, true, false},
        {"destroyed", (int32_t)0x88082001u, 4, true, true, false, false, false, false},
        {"outside", (int32_t)0x88082001u, 4, false, false, true, false, false, false},
        {"straddles", (int32_t)0x88082001u, 4, false, false, false, true, false, false},
        {"item_outside", (int32_t)0x88082001u, 4, false, false, false, false, true, false},
        {"control", (int32_t)0x88082001u, 4, false, false, false, false, false, true},
        {"freed_quit", 0x08082001, 4, false, false, false, false, false, true},
    };
    for (const Case& c : cases) {
        memset(img + kPopItemMgrRva, 0, 0x20 + 0x80 * 0x58);
        if (!c.decommit) {
            table(area + 0x100);
            ansTable(area + 0x400);
            obj[0xD75] = c.variant == Case::Multi ? 3 : 1;
            *(uint32_t*)(obj + 0xE88) = c.variant == Case::OldType ? 0xB3E : 0xB17;
            ansObj[0xD75] = c.variant == Case::Multi ? 4 : 2;
            *(uint32_t*)(ansObj + 0xE88) = c.variant == Case::OldType ? 0x501 : 0x500;
            if (c.variant == Case::Unpublished) {
                put64(area + 0x100 + 4 + 0x28 + 0x20, nullptr);
                put64(area + 0x400 + 4 + 0x28 + 0x20, nullptr);
            }
            memset(rec, 0, 0x15);
            rec[3] = 0xC;
        }
        *(int32_t*)(img + kPopSysFlagsRva) = c.flags;
        img[kPopGameStateRva] = c.state;
        put64(img + kPopAreaHeapRva + 0x20, c.heapGone ? nullptr : area);
        *(uint32_t*)(img + kPopAreaHeapRva + 0x130) = c.heapGone ? 0 : 0x3000;
        for (int v = 0; v < 3; v++) {
            const uint32_t rv[3] = {kPopWorldVecRva, kPopType0VecRva, kPopTypedVecRva};
            put64(img + rv[v], c.vecsGone ? gone : vecs + 0x20 * v);
        }
        uint8_t* tab = area + 0x100;
        if (c.tabOut) {
            tab = gone;
        } else if (c.tabStraddles) {
            tab = area + 0x3000 - 8;  // the count in the region, the records past its end
            *(uint16_t*)tab = 3;
        }
        put64(img + kPopSpawnerRva, tab);
        uint8_t* atab = area + 0x400;
        if (c.tabOut || c.variant == Case::AnsOut) {
            atab = gone;
        } else if (c.variant == Case::AnsStraddles) {
            atab = area + 0x3000 - 8;
            *(uint16_t*)atab = 6;
        }
        put64(img + kPopSpawnerRva + 0x28, atab);
        uint8_t* slot = img + kPopItemMgrRva + 0x20;
        *(uint16_t*)(slot + 0x2A) = 1;
        slot[8] = 1;
        put64(slot + 0x20, c.recOut ? gone : c.variant == Case::ShortItem ? area + 0x3000 - 0x14 : rec);
        PopSnap snap = {};
        snap.itsFloor = 5000.0f;
        const DWORD fault = guardedCall(popSnapshot, &snap);
        fprintf(o, "%s %08lX %d %d %d %d %d %d %d %d %d\n", c.name, (unsigned long)fault, snap.lists ? 1 : 0,
                snap.outside, snap.n, snap.itemNeed, snap.partsMax, snap.n > 1 ? g_popRecs[1].state : -1,
                snap.ansN, snap.ansPartsMax, snap.ansN > 1 ? g_popAnsRecs[1].state : -1);
        if (!strcmp(c.name, "item_outside")) {
            VirtualFree(area, 0x3000, MEM_DECOMMIT);  // the heap's memory freed, its fields still set
        }
    }
    g_eng.main = savedMain;
    VirtualFree(img, 0, MEM_RELEASE);
    VirtualFree(area, 0, MEM_RELEASE);
    VirtualFree(objh, 0, MEM_RELEASE);
    VirtualFree(vecs, 0, MEM_RELEASE);
    VirtualFree(gone, 0, MEM_RELEASE);
    fclose(o);
    return 0;
}

// tools/verify_pop_in.py: the room's sizing on every area. main.dll is mapped
// (not run) for the factory's sizes; each case line is
//   case <area hex> <the default heap's size, 0: not known> <its largest free> <g_AreaHeap's largest free>
//        <dat path> <bin path or -> <row: 64 hex digits>
// and its line out: <TRE records> <item slots> <their g_ObjHeap bytes>
// <sixteenths> <stock bytes> <bytes> <limit> <row out: 64 hex digits>.
extern "C" __declspec(dllexport) int OkamiPopInRoomTest(const char* mainPath, const char* inPath,
                                                        const char* outPath) {
    HMODULE mod = LoadLibraryExA(mainPath, nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!mod) {
        return 2;
    }
    popBuildCosts((const uint8_t*)mod + kPopTypeRegRva);
    FILE* f = fopen(inPath, "r");
    FILE* o = f ? fopen(outPath, "w") : nullptr;
    if (!f || !o) {
        if (f) {
            fclose(f);
        }
        return 2;
    }
    auto slurp = [](const char* path, std::vector<uint8_t>& buf) {
        buf.clear();
        if (!strcmp(path, "-")) {
            return;
        }
        if (FILE* g = fopen(path, "rb")) {
            fseek(g, 0, SEEK_END);
            long n = ftell(g);
            fseek(g, 0, SEEK_SET);
            buf.resize(n > 0 ? (size_t)n : 0);
            if (n > 0 && fread(buf.data(), 1, (size_t)n, g) != (size_t)n) {
                buf.clear();
            }
            fclose(g);
        }
    };
    std::vector<uint8_t> dat, bin;
    std::string lastDat, lastBin;
    char line[2048], datPath[MAX_PATH], binPath[MAX_PATH], hex[80];
    unsigned area;
    unsigned long long pool, lf, af;
    int rc = 0;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "case %x %llu %llu %llu %259s %259s %79s", &area, &pool, &lf, &af, datPath, binPath,
                   hex) != 7 ||
            strlen(hex) != 64) {
            continue;
        }
        if (lastDat != datPath) {
            slurp(datPath, dat);
            lastDat = datPath;
        }
        if (lastBin != binPath) {
            slurp(binPath, bin);
            lastBin = binPath;
        }
        PopRoomIn in = {};
        uint8_t* row = (uint8_t*)&in.stock;
        for (int i = 0; i < 32; i++) {
            unsigned v;
            sscanf(hex + 2 * i, "%2x", &v);
            row[i] = (uint8_t)v;
        }
        in.scale15 = area == 0x201 || area == 0xF0A;
        popRoomCount(dat.empty() ? nullptr : dat.data(), dat.size(), bin.empty() ? nullptr : bin.data(),
                     bin.size(), in);
        in.pool = pool;
        in.largestFree = lf;
        in.areaFree = af;
        PopRoomOut out;
        popRoomSize(in, out);
        fprintf(o, "%d %d %llu %d %llu %llu %llu ", in.nTre, in.nIts, (unsigned long long)in.treBytes,
                out.frac16, (unsigned long long)out.stockBytes, (unsigned long long)out.bytes,
                (unsigned long long)out.limit);
        const uint8_t* r = (const uint8_t*)&out.row;
        for (int i = 0; i < 32; i++) {
            fprintf(o, "%02x", r[i]);
        }
        fprintf(o, " %d\n", in.nAns);
    }
    fclose(f);
    fclose(o);
    return rc;
}
