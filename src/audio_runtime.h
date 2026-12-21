#pragma once

// Changes to the game's sound, in its own sound code and in CRI Atom (main.dll).
//
// FixSoundPan. SeVoice_Update3D (main+4457C0) gives every positioned sound
// effect an angle around the listener: atan2 of the listener-space z and x,
// so 0 is left, 90 in front, 180 right and 270 behind. For a mono effect
// SeChannel_ApplyPan (main+455870) hands angle - 90 to cAdxWork_SetPanAngle
// (main+452710), which wraps it to -180..180, divides it by 360 and sets that
// as the channel's pan (criAtomExPlayer_SetPanAdx1Compatible, main+CFAC). That
// pan runs from -1 (left only) to +1 (right only), so a sound beside the
// listener got 0.25, a sound behind got up to 0.5, and a sound passing behind
// flipped from one side to the other. The game's own curve for the same angle
// (Se_AngleToPan, main+4554C0, used for effects that take a plain pan) is -1 at
// the left, 0 in front and behind, +1 at the right, linear in the angle. The
// patch redirects the one call inside cAdxWork_SetPanAngle, recovers the angle
// from the value it was about to set and sets the game's curve instead. A
// voice on top of the listener keeps the centre, as before.
//
// AudioBufferMs. CRI opens WASAPI in shared mode with a buffer of four of its
// 60 Hz server frames (66.7 ms) unless criAtom_SetAudioClientBufferDuration_WASAPI
// (main+50F58, never called by the game) set one, and tops the buffer up every
// frame, so a new sound queues behind 43 to 55 ms of audio. The patch sets the
// duration before CRI starts.
//
// CustomMusic. StreamBank_OpenAfs2 (main+4508D0) opens the music streams as
// "%s%sbgm/bgm%02x.afs2" (the path root, then data_pc/). When
// data_pc\bgm\hq00.afs2 exists beside bgm00.afs2, the patch points that format
// at "%s%sbgm/hq%02x.afs2", so the game streams its music from the copy and
// bgm00.afs2 stays untouched. The copy must keep bgm00's stream IDs; the cue
// table (bgm00.afd) is still the game's. A stereo stream may be ADX at another
// rate: cAdxWork_Start (main+4529A0) starts it with a default player and only a
// wave ID, and the cue's rate (+0x138) is read by uncalled code alone. The
// layered four-channel streams (cAixWork_CreatePlayer) do take the cue's rate.
//
// The music gallery has its own archive (gl00.afs2), most of it copies of
// bgm00's streams. With the music from hq00, the one SetWaveId call in
// cAdxWork_Start (main+452BDC) plays a copied gallery stream from hq00 too
// (gallery_music.h). Streams that start elsewhere (cAixWork_Start's layered
// ones) and gallery streams without a copy stay the gallery's.
//
// FixSoundPitch. SeSys_Play (main+454C70) works out a sound effect's pitch
// (channel +0x2A: the effect's own plus a random offset) and clears the dirty
// bits, then starts the effect and sends its volume and pan but not its pitch.
// A positioned effect gets the pitch from its next update (SeVoice_Update3D
// sets dirty bit 4), so its first tick plays unpitched. An effect without
// updates never gets it. The patch sends the pitch with the pan, by the call
// SeSys_Update uses for dirty bit 4.
//
// FixBgmFades. The per-track levels of layered music (main+444650: the time of
// day and forced segments; main+443DF0: the gallery's mix switch) move one
// step per rendered frame, so at 120 fps a 10 s crossfade took 2.5 s. The
// patch redirects the two calls that store a new level and works the step out
// at the size of this frame, with the scale the constant steps use.
//
// SincResampler. CRI brings every voice to the mixer's 48 kHz by linear
// interpolation, which dulls the top octave and lets images of the sound
// through above it: the metallic edge of the 8 kHz speech. The patch wraps the
// mixer voices' one call (main+61597) and writes the outputs again with a
// windowed sinc (audio_resampler.h).

#include <algorithm>
#include <atomic>
#include <cmath>

#include "audio_resampler.h"
#include "gallery_music.h"

namespace audio {

static bool panInstalled;
static bool bufferSet;
static bool musicWanted;     // CustomMusic on and the copy exists
static bool musicInstalled;
static std::atomic<bool> panEnabled{true};
static bool pitchInstalled, fadesInstalled, resamplerInstalled;
static bool galleryWanted, galleryInstalled;
static std::atomic<bool> pitchEnabled{true}, fadesEnabled{true}, resamplerEnabled{true},
    galleryEnabled{true};
// counted only in test sessions
static std::atomic<int> pans{0}, widePans{0}, pitches{0}, nonZeroPitches{0}, fadeSteps{0},
    sincBlocks{0}, galleryPlays{0};

constexpr uint32_t kSetPanCall = 0x45276D;    // in cAdxWork_SetPanAngle
constexpr uint32_t kSetPanAdx1 = 0xCFAC;      // criAtomExPlayer_SetPanAdx1Compatible
constexpr uint32_t kSetBufferDuration = 0x50F58;
constexpr uint32_t kBufferDuration = 0xB776D8;  // the setter's variable, 100 ns units
constexpr uint32_t kAtomInitialized = 0xB75B6C;  // criAtom_IsInitialized's flag
constexpr uint32_t kBgmPathLea = 0x45097C;       // lea rdx, [rip+disp] in StreamBank_OpenAfs2
constexpr uint32_t kBgmPathFormat = 0x6B3370;    // "%s%sbgm/bgm%02x.afs2"
constexpr uint32_t kPlayPanCall = 0x454EA7;  // SeChannel_ApplyPan's, in SeSys_Play
constexpr uint32_t kApplyPan = 0x455870;
constexpr uint32_t kSetPitch = 0x4521A0;     // cAdx_SetPitch
constexpr uint32_t kMode2LevelCall = 0x444AB1;  // cAdx_SetBaseVolume's, in cBgm_UpdateMode2
constexpr uint32_t kMode6LevelCall = 0x444036;  // and in cBgm_UpdateMode6
constexpr uint32_t kSetBaseVolume = 0x4520C0;
constexpr uint32_t kGetBaseVolume = 0x451610;
constexpr uint32_t kResampleCall = 0x061597;  // in criAsrVoiceInt_ReadSamples
constexpr uint32_t kResample = 0x06DAA0;      // criDspResamplerInt_Process
constexpr uint32_t kSetWaveCall = 0x452BDC;   // in cAdxWork_Start
constexpr uint32_t kSetWaveId = 0xD698;       // criAtomExPlayer_SetWaveId
constexpr uint32_t kAwbHandles = 0xB4E028;    // g_SoundMgr +0x38: 0 bgm, 1 ev, 2 gl
constexpr uint32_t kAwbStatus = 0x9244;       // criAtomAwb_GetStatus, 2 = complete
constexpr uint32_t kRegionInstance = 0x6712B8;  // imports: hx::Region's instance and
constexpr uint32_t kRegionMarket = 0x671128;    // getSalesMarket, 0 = gl00_Reset.afs2
static const char kHqFormat[] = "%s%sbgm/hq%02x.afs2";  // shorter: the sprintf buffer is 64 bytes

// stock = wrap(angle - 90) / 360, -0.5..0.5, or 0 for a voice on the listener
static float gamePan(float stock) {
    float a = fmodf(stock * 360.f + 90.f, 360.f);
    if (a < 0.f) a += 360.f;
    const float fold = a <= 180.f ? a : 360.f - a;
    return fold / 90.f - 1.f;
}

using SetPan = void (*)(void*, int, float);

static void setPan(void* player, int ch, float pan) {
    if (panEnabled) {
        pan = gamePan(pan);
        if (g_cfg.sceneControl) {
            ++pans;
            if (pan < -0.5f || pan > 0.5f) ++widePans;
        }
    }
    reinterpret_cast<SetPan>(g_eng.main + kSetPanAdx1)(player, ch, pan);
}

static const graphics::Call panCalls[] = {{kSetPanCall, kSetPanAdx1, (const void*)setPan}};

static bool panLayout(const uint8_t* m) {
    // cAdxWork_SetPanAngle: prologue, the angle's fmod and /360, the call and
    // the update after it; SeChannel_ApplyPan's angle - 90 and its call to
    // cAdx_SetPanAngle (main+452030); the pan setter's first test
    return !memcmp(m + 0x452710, "\x40\x53\x48\x83\xEC\x30\x48\x83\x79\x08\x00", 11) &&
           !memcmp(m + 0x45272A, "\xF3\x0F\x10\x0D\x0E\x69\x22\x00", 8) &&
           !memcmp(m + 0x452764, "\x48\x8B\x4B\x08\x0F\x28\xD0\x33\xD2", 9) &&
           !memcmp(m + 0x452772, "\x48\x8B\x4B\x08\xE8\xDD\xB4", 7) &&
           !memcmp(m + 0x4558FB, "\x83\xEA\x5A", 3) &&
           !memcmp(m + 0x455909, "\xE8\x22\xC7\xFF\xFF", 5) &&
           !memcmp(m + kSetPanAdx1, "\x48\x85\xC9\x75\x09", 5);
}

// SeSys_Play, after the effect has started: the pan as before, then the pitch.
static void applyPanAndPitch(uint8_t* channel) {
    reinterpret_cast<void (*)(uint8_t*)>(g_eng.main + kApplyPan)(channel);
    if (!pitchEnabled) return;
    void* adx;
    int16_t pitch;
    memcpy(&adx, channel + 0x30, sizeof(adx));
    memcpy(&pitch, channel + 0x2A, sizeof(pitch));
    if (g_cfg.sceneControl) {
        ++pitches;
        if (pitch) ++nonZeroPitches;
    }
    // a new player's pitch is 0
    if (adx && pitch) reinterpret_cast<void (*)(void*, int16_t)>(g_eng.main + kSetPitch)(adx, pitch);
}

static const graphics::Call pitchCalls[] = {
    {kPlayPanCall, kApplyPan, (const void*)applyPanAndPitch}};

static bool pitchLayout(const uint8_t* m) {
    // SeSys_Play: the pitch stored at channel +0x2A, the fade target's call and
    // the channel as the argument, the return after the call; SeSys_Update:
    // dirty bit 4, the channel's +0x2A and +0x30 and its call of cAdx_SetPitch;
    // cAdx_SetPitch's tests and its signed 16-bit argument
    return !memcmp(m + 0x454D4E, "\x66\x89\x4F\x28\x66\x03\xC8\x66\x89\x4F\x2A", 11) &&
           !memcmp(m + 0x454E98, "\x48\x8B\x4F\x30\x0F\x57\xD2\xE8\x7C\xC6\xFF\xFF"
                                 "\x48\x8B\xCF", 15) &&
           !memcmp(m + 0x454EAC, "\x41\x8B\xC4\x48\x83\xC4\x48", 7) &&
           !memcmp(m + 0x455B59, "\xF6\x43\xF4\x04\x74\x0D\x0F\xB7\x53\x16"
                                 "\x48\x8B\x4B\x1C\xE8\x34\xC6\xFF\xFF", 19) &&
           !memcmp(m + kApplyPan, "\x48\x89\x5C\x24\x10\x48\x89\x6C\x24\x18", 10) &&
           !memcmp(m + kSetPitch, "\x40\x53\x48\x83\xEC\x20\x80\xB9\xF8\x02\x00\x00\x00", 13) &&
           !memcmp(m + 0x4521BB, "\x48\x8B\x49\x10\x0F\xBF\xC2", 7);
}

// The level of one track after this frame. The game took a whole step, or the
// target when it was less than a step away; that was right for a stock tick,
// of which this frame is the part `scale`.
static float fadeLevel(float stock, float current, float target, float step, float scale) {
    if (!std::isfinite(step) || step == 0 || current == target) return stock;
    const float part = step * scale;
    return fabsf(target - current) <= fabsf(part) ? target : current + part;
}

// cBgm +0x3B4: a target per track; +0x3BC: a step per track. Two tracks.
static void setFadeLevel(uint8_t* bgm, float level, int track) {
    auto* m = g_eng.main;
    if (fadesEnabled && track >= 0 && track < 2) {
        float target, step;
        memcpy(&target, bgm + 0x3B4 + track * 4, sizeof(target));
        memcpy(&step, bgm + 0x3BC + track * 4, sizeof(step));
        const float current =
            reinterpret_cast<float (*)(void*, int)>(m + kGetBaseVolume)(bgm, track);
        level = fadeLevel(level, current, target, step, std::clamp(constPoolScale(), 0.f, 4.f));
        if (g_cfg.sceneControl) ++fadeSteps;
    }
    reinterpret_cast<void (*)(void*, float, int)>(m + kSetBaseVolume)(bgm, level, track);
}

static const graphics::Call fadeCalls[] = {
    {kMode2LevelCall, kSetBaseVolume, (const void*)setFadeLevel},
    {kMode6LevelCall, kSetBaseVolume, (const void*)setFadeLevel}};

static bool fadeLayout(const uint8_t* m) {
    // Both loops: rsi = cBgm +0x3B4, the target at [rsi]; the step at [rsi+8]
    // added to the level, the cBgm, level and track as arguments; on to the
    // next track. Then the two level functions: +0x2C0 per track as floats.
    for (const uint32_t call : {kMode2LevelCall, kMode6LevelCall}) {
        if (memcmp(m + call - 0x70, "\x48\x8D\xB3\xB4\x03\x00\x00", 7) ||
            memcmp(m + call - 0x50, "\xF3\x0F\x10\x36\x8B\xD7\x48\x8B\xCB", 9) ||
            memcmp(m + call - 0x0E, "\xF3\x0F\x58\x46\x08\x48\x8B\xCB\x0F\x28\xC8\x44\x8B\xC7",
                   14) ||
            memcmp(m + call + 5, "\x48\x8B\xCB\xFF\xC7\x48\x83\xC6\x04", 9))
            return false;
    }
    return !memcmp(m + kSetBaseVolume, "\x80\xB9\xF8\x02\x00\x00\x00", 7) &&
           !memcmp(m + 0x452103, "\x49\x63\xC0\xF3\x0F\x11\x8C\x81\xC0\x02\x00\x00\xC3", 13) &&
           !memcmp(m + kGetBaseVolume, "\x80\xB9\xF8\x02\x00\x00\x00", 7) &&
           !memcmp(m + 0x451626, "\x48\x63\xC2\xF3\x0F\x10\x84\x81\xC0\x02\x00\x00\xC3", 13);
}

// The mixer runs on one of CRI's threads. The lock is for a second mixer.
static SRWLOCK resamplerLock = SRWLOCK_INIT;

static void resample(int* cri, uint32_t channels, uint32_t count, const float* const* in,
                     uint32_t* outChannels, int* outCount, float* const* out) {
    AcquireSRWLockExclusive(&resamplerLock);
    const bool sinc = resampler::process(
        reinterpret_cast<resampler::Process>(g_eng.main + kResample), cri, channels, count, in,
        outChannels, outCount, out, resamplerEnabled);
    ReleaseSRWLockExclusive(&resamplerLock);
    if (sinc && g_cfg.sceneControl) ++sincBlocks;
}

static const graphics::Call resampleCalls[] = {{kResampleCall, kResample, (const void*)resample}};

static bool resampleLayout(const uint8_t* m) {
    return
        // the caller: resampler at voice +0x50, the arguments, what it does with the count
        !memcmp(m + 0x061565, "\x8B\x55\x67\x49\x8B\x4E\x50", 7) &&
        !memcmp(m + 0x061577, "\x4D\x8B\xCF\x48\x89\x44\x24\x30", 8) &&
        !memcmp(m + 0x061586, "\x48\x89\x44\x24\x28\x48\x8D\x45\x67\x44\x8B\xC7"
                              "\x48\x89\x44\x24\x20", 17) &&
        !memcmp(m + 0x06159C, "\x8B\x55\x67\x85\xD2", 5) &&
        // the input count's 8 spare samples
        !memcmp(m + 0x06DA7C, "\x8B\x41\x08\x44\x0F\xAF\xC2\x05\x00\x80\x00\x00"
                              "\x41\x03\xC0\xC1\xE8\x0C\xC3", 19) &&
        // the state's fields, the history of 9 floats a channel, the new position
        !memcmp(m + 0x06DAD4, "\x48\x8D\x59\x10\x41\x89\x38\x8B\x49\x08\x45\x8B\x55\x04", 14) &&
        !memcmp(m + 0x06DAEE, "\x2B\xC1\x99\x41\xF7\xFA\x44\x8B\xF0\x45\x2B\x75\x00", 13) &&
        !memcmp(m + 0x06DBE7, "\x48\x83\xC3\x24", 4) &&
        !memcmp(m + 0x06DC23, "\x48\x83\xC3\x24", 4) &&
        !memcmp(m + 0x06DC30, "\x2B\x54\x24\x78\x41\x89\x55\x08\x45\x89\x37", 11) &&
        // the reset and the ratio: position and history cleared, 12-bit steps, 8 to 1 at most
        !memcmp(m + 0x06E444, "\x8B\x41\x0C\x83\x61\x08\x00\x48\x83\xC1\x10", 11) &&
        !memcmp(m + 0x06E47B, "\xC1\xE0\x03\x3B\xD0\x0F\x4F\xD0\xC1\xE2\x0C", 11);
}

// The gallery archive that is open is gl00.afs2, not the Japanese gl00_Reset:
// StreamBank_OpenAfs2's own test.
static bool galleryIsGl00() {
    void* (*instance)();
    int (*market)(void*);
    memcpy(&instance, g_eng.main + kRegionInstance, sizeof(instance));
    memcpy(&market, g_eng.main + kRegionMarket, sizeof(market));
    return market(instance()) != 0;
}

static void setWaveId(void* player, void* awb, uint32_t id) {
    void* handles[3];
    memcpy(handles, g_eng.main + kAwbHandles, sizeof(handles));
    if (galleryEnabled && awb && awb == handles[2] && handles[0] &&
        id < std::size(gallery_music::kMusicId) &&
        gallery_music::kMusicId[id] != gallery_music::kNone && galleryIsGl00() &&
        reinterpret_cast<int (*)(void*)>(g_eng.main + kAwbStatus)(handles[0]) == 2) {
        awb = handles[0];
        id = gallery_music::kMusicId[id];
        if (g_cfg.sceneControl) ++galleryPlays;
    }
    reinterpret_cast<void (*)(void*, void*, uint32_t)>(g_eng.main + kSetWaveId)(player, awb, id);
}

static const graphics::Call galleryCalls[] = {{kSetWaveCall, kSetWaveId, (const void*)setWaveId}};

static bool galleryLayout(const uint8_t* m) {
    // cAdxWork_Start: r14 = g_SoundMgr (its +0x38 is kAwbHandles), the cue's
    // wave ID, the handle and the player as arguments; StreamBank_OpenAfs2:
    // the two calls of the region's test; criAtomAwb_GetStatus
    int32_t mgr, instance, market;
    memcpy(&mgr, m + 0x4529C0, 4);
    memcpy(&instance, m + 0x450918, 4);
    memcpy(&market, m + 0x450921, 4);
    return !memcmp(m + 0x4529BD, "\x4C\x8D\x35", 3) && 0x4529C4 + mgr + 0x38 == kAwbHandles &&
           !memcmp(m + 0x452BC8, "\x44\x0F\xB7\x47\x02\x8D\x46\x80\x48\x8B\x4B\x08"
                                 "\x48\x63\xD0\x49\x8B\x54\xD6\x38", 20) &&
           !memcmp(m + 0x450916, "\xFF\x15", 2) && 0x45091C + instance == kRegionInstance &&
           !memcmp(m + 0x45091C, "\x48\x8B\xC8\xFF\x15", 5) && 0x450925 + market == kRegionMarket &&
           !memcmp(m + 0x450925, "\x85\xC0\x75\x17", 4) &&
           !memcmp(m + 0x4509CF, "\xE8\x70\x88\xBB\xFF", 5);
}

static void setBuffer() {
    int ms = g_cfg.audioBufferMs;
    if (ms <= 0) {
        logf("audio: output buffer as shipped (AudioBufferMs=0, 67 ms)");
        return;
    }
    if (ms < 30) ms = 30;
    if (ms > 200) ms = 200;
    auto* m = g_eng.main;
    // mov [rip+disp], rcx; ret, with the variable at main+B776D8
    int32_t disp = 0;
    memcpy(&disp, m + kSetBufferDuration + 3, 4);
    if (memcmp(m + kSetBufferDuration, "\x48\x89\x0D", 3) || m[kSetBufferDuration + 7] != 0xC3 ||
        kSetBufferDuration + 7 + disp != kBufferDuration) {
        logf("audio: unexpected sound library code, output buffer as shipped");
        return;
    }
    if (*reinterpret_cast<const volatile uint32_t*>(m + kAtomInitialized)) {
        logf("audio: the sound library had already started, output buffer as shipped");
        return;
    }
    reinterpret_cast<void (*)(int64_t)>(m + kSetBufferDuration)(int64_t(ms) * 10000);
    bufferSet = true;
    logf("audio: output buffer %d ms (shipped 67 ms)", ms);
}

static void installMusic() {
    if (!g_cfg.customMusic) {
        logf("audio: music as shipped (CustomMusic=0)");
        return;
    }
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%sdata_pc\\bgm\\hq00.afs2", g_baseDir);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fa) ||
        (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        logf("audio: music as shipped (no data_pc\\bgm\\hq00.afs2)");
        return;
    }
    musicWanted = true;
    auto* m = g_eng.main;
    int32_t disp = 0;
    memcpy(&disp, m + kBgmPathLea + 3, 4);
    if (memcmp(m + kBgmPathLea, "\x48\x8D\x15", 3) || kBgmPathLea + 7 + disp != kBgmPathFormat ||
        strcmp(reinterpret_cast<const char*>(m + kBgmPathFormat), "%s%sbgm/bgm%02x.afs2")) {
        logf("audio: unexpected music loader code, music as shipped");
        return;
    }
    uint8_t* page = allocNear(m, sizeof(kHqFormat));
    if (!page) return;
    memcpy(page, kHqFormat, sizeof(kHqFormat));
    const int64_t nd = page - (m + kBgmPathLea + 7);
    if (nd < INT32_MIN || nd > INT32_MAX) {
        logf("audio: no room near main.dll for the music path, music as shipped");
        return;
    }
    const int32_t nd32 = int32_t(nd);
    // Like graphics::installGroup: the other threads stopped, none of them
    // inside the lea, the old displacement still there.
    const auto at = uintptr_t(m + kBgmPathLea);
    for (int attempt = 1;; ++attempt) {
        SuspendFailure failure{};
        bool safe = suspendOthers(&failure);
        for (int t = 0; safe && t < g_susCount; ++t) {
            if (g_susRip[t] > at && g_susRip[t] < at + 7) safe = false;
        }
        if (!safe) {
            resumeOthers();
            if (attempt < 8) {
                Sleep(1);
                continue;
            }
            logf("audio: %s (tid %lu, error %lu), music as shipped",
                 failure.stage ? failure.stage : "busy music loader", failure.tid, failure.error);
            return;
        }
        int32_t now = 0;
        memcpy(&now, m + kBgmPathLea + 3, 4);
        const bool ok = now == disp && writeProtected(m + kBgmPathLea + 3, &nd32, 4);
        resumeOthers();
        if (!ok) {
            logf("audio: could not patch the music loader, music as shipped");
            return;
        }
        break;
    }
    musicInstalled = true;
    logf("audio: music from data_pc\\bgm\\hq00.afs2 (%.0f MB)",
         (double(fa.nFileSizeHigh) * 4294967296.0 + fa.nFileSizeLow) / 1e6);
}

// After installMusic: the gallery's copies need hq00 as the music archive.
static void installGallery(uint8_t* relays) {
    if (!musicInstalled) return;
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%sdata_pc\\bgm\\gl00.afs2", g_baseDir);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fa) || fa.nFileSizeHigh ||
        fa.nFileSizeLow != gallery_music::kArchiveSize) {
        logf("audio: gallery music as shipped (gl00.afs2 is not the shipped one)");
        return;
    }
    galleryWanted = true;
    galleryInstalled = relays && graphics::installGroup(relays, "gallery music", galleryCalls,
                                                        galleryLayout);
}

static bool knownMain() {
    return g_eng.main && nearImageSpan(g_eng.main) == 0x1150000 &&
           peTimestamp(g_eng.main) == 0x60E54536;
}

// What has to be in place before the sound library starts and opens the music.
static void install() {
    if (!knownMain()) {
        logf("audio: unexpected main.dll, sound left as shipped");
        return;
    }
    setBuffer();
    installMusic();
}

// The calls. Each can go in while the game plays sound.
static void installCalls() {
    if (!knownMain()) return;
    // one relay group every 64 bytes; the page stays for the process lifetime
    uint8_t* page = allocNear(g_eng.main, 4096);
    installGallery(page ? page + 64 : nullptr);
    if (!g_cfg.fixSoundPan) logf("audio: sound effect panning as shipped (FixSoundPan=0)");
    if (!g_cfg.fixSoundPitch) logf("audio: sound effect pitch as shipped (FixSoundPitch=0)");
    if (!g_cfg.fixBgmFades) logf("audio: layered music fades as shipped (FixBgmFades=0)");
    if (!page) return;
    if (g_cfg.fixSoundPan)
        panInstalled = graphics::installGroup(page, "sound effect panning", panCalls, panLayout);
    if (g_cfg.fixSoundPitch)
        pitchInstalled =
            graphics::installGroup(page + 128, "sound effect pitch", pitchCalls, pitchLayout);
    if (g_cfg.fixBgmFades)
        fadesInstalled =
            graphics::installGroup(page + 192, "layered music fades", fadeCalls, fadeLayout);
    if (g_cfg.sincResampler) {
        resampler::buildKernels();
        resamplerInstalled =
            graphics::installGroup(page + 256, "sinc resampler", resampleCalls, resampleLayout);
    }
}

// "name on" or "name off" for one of the switches
static bool setSwitch(const char* arg) {
    static const struct {
        const char* name;
        std::atomic<bool>* on;
    } switches[] = {{"pan", &panEnabled}, {"pitch", &pitchEnabled}, {"fades", &fadesEnabled},
                    {"resampler", &resamplerEnabled}, {"gallery", &galleryEnabled}};
    for (const auto& s : switches) {
        const size_t n = strlen(s.name);
        if (strncmp(arg, s.name, n) || arg[n] != ' ') continue;
        const bool on = !strcmp(arg + n + 1, "on");
        if (!on && strcmp(arg + n + 1, "off")) return false;
        *s.on = on;
        return true;
    }
    return false;
}

static void command(const char* arg, char* out, size_t size) {
    if (!strcmp(arg, "reset")) {
        pans = widePans = pitches = nonZeroPitches = fadeSteps = sincBlocks = galleryPlays = 0;
    } else if (*arg && !setSwitch(arg)) {
        snprintf(out, size, "error audio: pan, pitch, fades, resampler or gallery on/off, reset"
                 " or no argument for status");
        return;
    }
    int64_t hns = 0;
    if (g_eng.main) memcpy(&hns, g_eng.main + kBufferDuration, sizeof(hns));
    // the setter's variable stays 0 unless set; the shipped buffer is then 67 ms
    const long long ms = hns > 0 ? hns / 10000 : 67;
    auto state = [](bool installed, bool on) {
        return !installed ? "not installed" : on ? "on" : "off";
    };
    snprintf(out, size, "ok audio pan %s (%d, wide %d) pitch %s (%d, nonzero %d) fades %s (%d)"
             " resampler %s (%d) buffer %s %lld ms music %s gallery %s (%d)",
             state(panInstalled, panEnabled), pans.load(), widePans.load(),
             state(pitchInstalled, pitchEnabled), pitches.load(), nonZeroPitches.load(),
             state(fadesInstalled, fadesEnabled), fadeSteps.load(),
             state(resamplerInstalled, resamplerEnabled), sincBlocks.load(),
             bufferSet ? "set" : "shipped", ms, musicInstalled ? "hq00" : "shipped",
             state(galleryInstalled, galleryEnabled), galleryPlays.load());
}

}  // namespace audio
