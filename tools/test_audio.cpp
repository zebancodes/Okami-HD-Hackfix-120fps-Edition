// Offline test of src/audio_runtime.h and src/audio_resampler.h against the
// game's own code. tools/verify_audio.py builds and runs it.
//
// It maps main.dll without starting it (no imports, no DllMain), installs the
// patch's audio calls on that copy and runs the game's functions around them:
// criAsrVoiceInt_ReadSamples with CRI's resampler, cBgm_UpdateMode2 and
// cBgm_UpdateMode6. The few functions that would reach the running game are
// replaced by recorders.
//
//   test_audio.exe main.dll check
//   test_audio.exe main.dll render in.f32 rate pitch split cents out
//     in.f32 at `rate` Hz played `cents` higher to 48 kHz; out.linear.f32 and
//     out.sinc.f32. With split > 0 the first `split` outputs are unpitched.

#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <random>
#include <string>
#include <vector>

// ---- what audio_runtime.h takes from dinput8_proxy.cpp and graphics_runtime.h

static struct { uint8_t* main; } g_eng;
static struct {
    bool fixSoundPan = true, fixSoundPitch = true, fixBgmFades = true, sincResampler = true,
         customMusic = true, sceneControl = true;
    int audioBufferMs = 0;
} g_cfg;
static char g_baseDir[MAX_PATH];
static float g_scale = 1;
static float constPoolScale() { return g_scale; }

static void logf(const char* f, ...) {
    va_list a;
    va_start(a, f);
    printf("  log: ");
    vprintf(f, a);
    printf("\n");
    va_end(a);
}

struct SuspendFailure { const char* stage; DWORD tid, error; };
static DWORD64 g_susRip[1];
static int g_susCount;
static bool suspendOthers(SuspendFailure*) { return true; }
static void resumeOthers() {}

static size_t nearImageSpan(const uint8_t* m) {
    auto* nt = (const IMAGE_NT_HEADERS*)(m + ((const IMAGE_DOS_HEADER*)m)->e_lfanew);
    return nt->OptionalHeader.SizeOfImage;
}
static DWORD peTimestamp(const uint8_t* m) {
    return ((const IMAGE_NT_HEADERS*)(m + ((const IMAGE_DOS_HEADER*)m)->e_lfanew))
        ->FileHeader.TimeDateStamp;
}
static bool writeProtected(void* at, const void* src, size_t n) {
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, src, n);
    return VirtualProtect(at, n, old, &old) && FlushInstructionCache(GetCurrentProcess(), at, n);
}
static uint8_t* allocNear(uint8_t* m, size_t n) {
    const uintptr_t end = uintptr_t(m) + nearImageSpan(m);
    for (uintptr_t p = (end + 0xFFFF) & ~uintptr_t(0xFFFF); p < end + 0x40000000; p += 0x10000) {
        if (void* r = VirtualAlloc((void*)p, n, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
            return (uint8_t*)r;
    }
    return nullptr;
}

namespace graphics {
struct Call { uint32_t site, target; const void* draw; };
template <size_t N>
static bool installGroup(uint8_t* page, const char* name, const Call (&calls)[N],
                         bool (*layoutOk)(const uint8_t*)) {
    auto* m = g_eng.main;
    if (!layoutOk(m)) {
        logf("%s: layout check failed", name);
        return false;
    }
    for (size_t i = 0; i < N; ++i) {
        uint8_t stock[5] = {0xE8}, hook[5] = {0xE8};
        auto* relay = page + i * 16;
        memcpy(relay, "\xFF\x25\0\0\0\0", 6);
        memcpy(relay + 6, &calls[i].draw, 8);
        auto* site = m + calls[i].site;
        const int32_t a = int32_t(m + calls[i].target - (site + 5)), b = int32_t(relay - (site + 5));
        memcpy(stock + 1, &a, 4);
        memcpy(hook + 1, &b, 4);
        if (memcmp(site, stock, 5) || !writeProtected(site, hook, 5)) {
            logf("%s: call %zu is not the stock one", name, i);
            return false;
        }
    }
    logf("%s: installed (%zu calls)", name, N);
    return true;
}
}  // namespace graphics

#pragma clang diagnostic ignored "-Wunused-function"  // install(), the early part
#include "audio_runtime.h"  // from src, or the broken copy of verify_audio.py --break

// ---- helpers

static int g_fails;
static void expect(bool ok, const char* f, ...) {
    char s[400];
    va_list a;
    va_start(a, f);
    vsnprintf(s, sizeof(s), f, a);
    va_end(a);
    printf("%s %s\n", ok ? "ok  " : "FAIL", s);
    if (!ok) ++g_fails;
}

static void replaceFunction(uint32_t rva, const void* to) {
    uint8_t jump[14] = {0xFF, 0x25};
    memcpy(jump + 6, &to, 8);
    if (!writeProtected(g_eng.main + rva, jump, sizeof(jump))) abort();
}

template <class T> static T& at(void* p, size_t off) { return *(T*)((uint8_t*)p + off); }

// ---- CRI's voice, reading blocks through criAsrVoiceInt_ReadSamples

struct Packet {
    uint8_t head[0x28];  // +0x24: bytes left
    const float* data[8];
};

struct Source {  // a voice's input, cut into packets
    int channels = 1;
    std::vector<std::vector<float>> x;
    size_t at = 0;
    std::function<int()> packetSize;
    Packet packet{};
    // CRI throws a block away when no output falls in it, which happens with
    // tiny ones. It then reports 0 channels, and the rest of that read goes by
    // without output, so the samples no longer follow from the input alone.
    size_t thrownAway = 0;
    int before[2 + 8 * 9];
    alignas(16) uint8_t voice[0x100] = {};
    alignas(16) int cri[4 + 8 * 9] = {};

    Source(int ch, std::vector<std::vector<float>> samples, std::function<int()> size)
        : channels(ch), x(std::move(samples)), packetSize(std::move(size)) {
        ::at<void*>(voice, 0x50) = cri;
        cri[1] = 0x1000;
        cri[3] = ch;
    }
    void next() {
        const size_t left = x[0].size() - at, n = std::min(left, size_t(std::max(1, packetSize())));
        ::at<uint32_t>(packet.head, 0x24) = uint32_t(n * 4);
        for (int c = 0; c < channels; ++c) packet.data[c] = x[size_t(c)].data() + at;
        ::at<void*>(voice, 0x38) = n ? &packet : nullptr;
    }
    void consume(uint32_t bytes) {
        uint32_t& left = ::at<uint32_t>(packet.head, 0x24);
        left -= bytes;
        at += bytes / 4;
        if (cri[1] != 0x1000 && !memcmp(before, cri + 2, sizeof(before))) ++thrownAway;
        memcpy(before, cri + 2, sizeof(before));
        for (int c = 0; c < channels; ++c) packet.data[c] += bytes / 4;
        if (!left) next();
    }
    void ratio(int rate, int out = 48000) {
        // criDspResamplerInt_SetRatio; its memset goes to criMemset below
        ((void (*)(int*, int, int))(g_eng.main + 0x6E460))(cri, rate, out);
    }
    void reset() { ((void (*)(int*))(g_eng.main + 0x6E444))(cri); }
    std::vector<std::vector<float>> read(int want) {
        std::vector<std::vector<float>> y(size_t(channels), std::vector<float>(want, 0.f));
        float* p[8] = {};
        for (int c = 0; c < channels; ++c) p[c] = y[size_t(c)].data();
        if (!::at<void*>(voice, 0x38)) next();
        using Read = uint32_t (*)(void*, uint32_t, uint32_t, uint32_t, float**);
        g_reading = this;
        memcpy(before, cri + 2, sizeof(before));
        const uint32_t n = ((Read)(g_eng.main + 0x614C0))(voice, uint32_t(channels), uint32_t(want), 0, p);
        for (auto& c : y) c.resize(n);
        return y;
    }
    static Source* g_reading;
};
Source* Source::g_reading;
static void consumePacket(void*, uint32_t bytes) { Source::g_reading->consume(bytes); }
static void* criMemset(void* p, int v, size_t n) { return memset(p, v, n); }
static void criMemcpy(void* dst, size_t, const void* src, size_t n) { memcpy(dst, src, n); }

static std::mt19937 g_rng(146);
static int pick(int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(g_rng); }
static std::vector<std::vector<float>> noise(int channels, int n) {
    std::uniform_real_distribution<float> d(-1, 1);
    std::vector<std::vector<float>> x(size_t(channels), std::vector<float>(n, 0.f));
    for (auto& c : x) {
        float y = 0;
        for (auto& s : c) s = y = .6f * y + .4f * d(g_rng);
    }
    return x;
}

// The same kernel on the whole signal at once, in double: output n is centred
// on input sample pos/4096 - 7, with silence before the start.
static double whole(const std::vector<float>& x, int64_t pos, int step) {
    const auto* k = resampler::g_kernel[resampler::tableFor(step)];
    const int64_t idx = pos >> 12;
    const int phase = int(pos >> 6) & 63;
    const double mix = double(pos & 63) / 64;
    double sum = 0;
    for (int t = 0; t < 16; ++t) {
        const int64_t j = idx - 14 + t;
        const double s = j < 0 ? 0.0 : j < int64_t(x.size()) ? x[size_t(j)] : 0;
        sum += s * (k[phase][t] + mix * (double(k[phase + 1][t]) - k[phase][t]));
    }
    return sum;
}

static void checkResampler() {
    printf("\nthe resampler, through criAsrVoiceInt_ReadSamples\n");
    // 1. CRI's state and counts with the sinc on, against stock, and the sinc
    //    against the whole-signal reference, over rates, channels and splits
    const int rates[] = {1000, 6000, 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 47990,
                         50000, 64000, 96000, 200000, 384000};
    int64_t outputs = 0;
    size_t thrownAway = 0;
    double worst = 0;
    bool state = true, counts = true, off = true;
    for (int rate : rates) {
        for (int ch : {1, 2, 4, 8}) {
            const auto x = noise(ch, 6000);
            std::vector<int> sizes;
            const int longest = ch == 2 ? 64 : ch == 4 ? 600 : 33;
            for (int i = 0; i < 7000; ++i) sizes.push_back(pick(1, longest));
            size_t ia = 0, ib = 0;
            Source a(ch, x, [&] { return sizes[ia++ % sizes.size()]; });
            Source b(ch, x, [&] { return sizes[ib++ % sizes.size()]; });
            a.ratio(rate);
            b.ratio(rate);
            const int step = a.cri[1];
            int64_t n = 0;
            for (int call = 0; call < 8000 && (a.at < x[0].size() || b.at < x[0].size()); ++call) {
                const int want = pick(1, 256);
                audio::resamplerEnabled = false;
                const auto ya = a.read(want);
                audio::resamplerEnabled = true;
                const auto yb = b.read(want);
                counts &= ya[0].size() == yb[0].size() && a.at == b.at &&
                          at<int>(a.voice, 0x2C) == at<int>(b.voice, 0x2C);
                state &= !memcmp(a.cri, b.cri, sizeof(a.cri));
                if (b.thrownAway) continue;  // only the state and the counts from here on
                for (size_t i = 0; i < yb[0].size(); ++i, ++n) {
                    const int64_t pos = n * step, k = pos >> 12;
                    for (int c = 0; c < ch; ++c) {
                        const auto& s = x[size_t(c)];
                        worst = std::max(worst, std::fabs(whole(s, pos, step) - yb[size_t(c)][i]));
                        // switched off, the output is CRI's own
                        if (k + 1 < int64_t(s.size())) {
                            const float line = (s[size_t(k) + 1] - s[size_t(k)]) *
                                                   (float(pos & 4095) / 4096) + s[size_t(k)];
                            off &= std::fabs(line - ya[size_t(c)][i]) < 1e-5;
                        }
                        ++outputs;
                    }
                }
            }
            thrownAway += b.thrownAway;
            counts &= a.at == x[0].size();
        }
    }
    expect(state, "CRI's state stays bit for bit the stock one");
    expect(counts, "inputs taken and outputs given are the stock ones");
    expect(off, "switched off, the output is the stock interpolation");
    expect(worst < 2e-5 && outputs > 1000000,
           "any split into blocks gives the whole-signal result (worst %.1e over %lld outputs; "
           "CRI threw %zu blocks away)", worst, (long long)outputs, thrownAway);

    // 2. a voice started again, its memory used for another sound, ratio 1 in
    //    mid-play: each must sound as a new voice does
    for (int how = 0; how < 4; ++how) {
        const char* names[] = {"reset (criDspResamplerInt_Reset)", "memory reused for another voice",
                               "ratio 1, then another", "reset after silence"};
        double err = 0;
        for (int round = 0; round < 60; ++round) {
            auto first = noise(1, 3000);
            if (how == 3) std::fill(first[0].begin() + 60, first[0].end(), 0.f);
            const auto second = noise(1, 3000);
            Source v(1, first, [] { return 576; });
            v.ratio(12000);
            v.read(pick(40, 2000));
            if (how == 3) v.read(2000);
            v.x = second;
            v.at = 0;
            v.next();
            if (how == 1) {  // criDspResamplerInt_Create: position, ratio, samples
                memset(v.cri, 0, sizeof(v.cri));
                v.cri[1] = 0x1000;
                v.cri[3] = 1;
            } else if (how == 2) {
                v.ratio(48000);
            } else {
                v.reset();
            }
            v.ratio(8000);
            const auto y = v.read(1500);
            for (size_t i = 0; i < y[0].size(); ++i)
                err = std::max(err, std::fabs(y[0][i] - whole(second[0], int64_t(i) * v.cri[1], v.cri[1])));
        }
        expect(err < 2e-5, "%s: plays as a new voice (worst %.1e)", names[how], err);
    }

    // 2b. silence followed by a sharp attack at a packet boundary with pos == 0 (step > 1)
    {
        std::vector<float> sig(64, 0.f);
        const auto tail = noise(1, 512)[0];
        for (float s : tail) sig.push_back(0.5f + 0.25f * s);
        Source v(1, {sig}, [] { return 64; });
        v.ratio(96000);
        const auto y1 = v.read(32);  // consumes the 64 zeros; cri[2] == 0, history all 0
        const auto y2 = v.read(200);
        double err = 0;
        size_t idx = 0;
        for (const auto& y : {y1[0], y2[0]}) {
            for (float s : y) {
                err = std::max(err, std::fabs(s - whole(sig, int64_t(idx) * v.cri[1], v.cri[1])));
                ++idx;
            }
        }
        expect(err < 2e-5 && y1[0].size() == 32 && y2[0].size() == 200,
               "silence to attack at pos 0 (worst %.1e)", err);
    }

    // 3. switched on in mid-play: the samples were kept all along
    {
        const auto x = noise(2, 4000);
        Source v(2, x, [] { return 100; });
        v.ratio(24000);
        audio::resamplerEnabled = false;
        v.read(1001);
        audio::resamplerEnabled = true;
        const auto y = v.read(2000);
        double err = 0;
        for (size_t i = 0; i < y[0].size(); ++i)
            err = std::max(err, std::fabs(y[1][i] - whole(x[1], int64_t(i + 1001) * v.cri[1], v.cri[1])));
        expect(err < 2e-5 && y[0].size() == 2000, "switched on in mid-play (worst %.1e)", err);
    }

    // 4. the pitch changed in mid-play: positions go on from where they were
    {
        const auto x = noise(1, 8000);
        Source v(1, x, [] { return 77; });
        double err = 0;
        int64_t pos = 0;
        for (int r = 0; r < 40; ++r) {
            v.ratio(pick(5000, 40000));
            const auto y = v.read(pick(1, 300));
            for (float s : y[0]) {
                err = std::max(err, std::fabs(s - whole(x[0], pos, v.cri[1])));
                pos += v.cri[1];
            }
        }
        expect(err < 2e-5 && pos > 4096000, "pitch changes in mid-play (worst %.1e)", err);
    }

    // 5. 240 voices at once, three times what the game's pool holds
    {
        std::vector<Source> v;
        v.reserve(240);
        for (int i = 0; i < 240; ++i) {
            v.emplace_back(1, noise(1, 2000), [] { return 128; });
            v.back().ratio(8000 + 100 * i);
        }
        std::vector<int64_t> n(v.size());
        double err = 0;
        for (int tick = 0; tick < 20; ++tick) {
            for (size_t i = 0; i < v.size(); ++i) {
                const auto y = v[i].read(128);
                for (float s : y[0])
                    err = std::max(err, std::fabs(s - whole(v[i].x[0], n[i]++ * v[i].cri[1], v[i].cri[1])));
            }
        }
        expect(err < 2e-5, "240 voices in turn (worst %.1e)", err);
    }

    // 6. no read outside a block: pages without access on both sides. Stock
    //    reads one sample past the end at steps of 1 and more, times 0.
    {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        const size_t page = si.dwPageSize;
        auto* mem = (uint8_t*)VirtualAlloc(nullptr, 3 * page, MEM_RESERVE, PAGE_NOACCESS);
        VirtualAlloc(mem + page, page, MEM_COMMIT, PAGE_READWRITE);
        auto* data = (float*)(mem + page);
        const int room = int(page / 4);
        int bad = 0, blocks = 0;
        alignas(16) int cri[4 + 9] = {0, 0x1000, 0, 1};
        for (int i = 0; i < 200000; ++i) {
            if (i % 50 == 0) {
                memset(cri, 0, sizeof(cri));
                cri[3] = 1;
                ((void (*)(int*, int, int))(g_eng.main + 0x6E460))(cri, pick(1000, 200000), 48000);
                if (cri[1] == 0x1000) cri[1] = 0x1001;
                if (i % 100 == 0) cri[2] = -pick(0, 0x8000);
            }
            const int n = pick(1, 64), end = pick(0, 1);
            float* in = end ? data + room - n - 1 : data;
            for (int k = 0; k < n; ++k) in[k] = .5f;
            in[n] = 1e30f;
            float out[256];
            float* o[1] = {out};
            const float* p[1] = {in};
            uint32_t ch;
            int got = pick(1, 256);
            audio::resample(cri, 1, uint32_t(n), p, &ch, &got, o);
            for (int k = 0; k < got; ++k) bad += !(std::fabs(out[k]) < 1.2f);
            ++blocks;
        }
        expect(!bad, "nothing read outside %d blocks of 1 to 64 samples", blocks);
    }

    // 7. time
    {
        const auto x = noise(1, 480000);
        for (int on = 0; on < 2; ++on) {
            Source v(1, x, [] { return 576; });
            v.ratio(24000);
            audio::resamplerEnabled = on != 0;
            LARGE_INTEGER a, b, f;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&a);
            size_t n = 0;
            for (int i = 0; i < 1000; ++i) n += v.read(800)[0].size();
            QueryPerformanceCounter(&b);
            const double s = double(b.QuadPart - a.QuadPart) / double(f.QuadPart);
            printf("     %s: %.1f ns per output, %.2f%% of a core for 80 mono voices at 48 kHz\n",
                   on ? "sinc  " : "linear", s / double(n) * 1e9, s / double(n) * 48000 * 80 * 100);
        }
        audio::resamplerEnabled = true;
    }
}

// ---- the layered music fades, through the game's own handlers

struct Bgm {
    alignas(16) uint8_t b[0x400] = {};
    uint32_t table[4] = {3, 0, 0, 0};  // rows of 3 levels, first row at 0
    Bgm() {
        b[0x2F8] = 1;                          // open
        at<int>(b, 0x308) = 2;                 // two tracks
        at<int>(b, 0x394) = 1;                 // playing
        at<void*>(b, 0x388) = table;
        memcpy(table + 3, &fade, 4);           // ticks per fade
        at<int>(b, 0x368) = 0x100;                 // not the piece the layer change is for
        at<int>(b, 0x378) = 1;
    }
    static constexpr float fade = 300;
    float& level(int t) { return at<float>(b, 0x2C0 + 4 * size_t(t)); }
    float& target(int t) { return at<float>(b, 0x3B4 + 4 * size_t(t)); }
    float& step(int t) { return at<float>(b, 0x3BC + 4 * size_t(t)); }
};

static void checkFades() {
    printf("\nlayered music fades, through cBgm_UpdateMode2 and cBgm_UpdateMode6\n");
    auto* m = g_eng.main;
    const auto mode2 = (void (*)(void*))(m + 0x444650), mode6 = (void (*)(void*))(m + 0x443DF0);
    at<uint32_t>(m, audio::kAwbHandles - 0x38 + 0xA94) = 1;  // g_SoundMgr: the tracks that play

    const double rates[] = {30, 60, 120, 144, 240, 1000};
    for (double fps : rates) {
        for (int jitter = 0; jitter < 2; ++jitter) {
            Bgm g;
            g.level(0) = 127;
            g.target(0) = 0;
            g.step(0) = -127.f / Bgm::fade;
            g.target(1) = 110;
            g.step(1) = 110.f / Bgm::fade;
            double t = 0, worst = 0, done = -1;
            for (int i = 0; i < 40000 && t < 400; ++i) {
                double s = 30 / fps;
                if (jitter) s *= pick(50, 150) / 100.0;
                g_scale = float(s);
                mode2(g.b);
                t += s;
                const double part = std::min(1.0, t / Bgm::fade);
                worst = std::max({worst, std::fabs(g.level(0) - 127 * (1 - part)),
                                  std::fabs(g.level(1) - 110 * part)});
                if (done < 0 && g.level(0) == 0 && g.level(1) == 110) done = t;
            }
            expect(worst < .06 && done > 299 && done < 303,
                   "mode 2 at %4.0f fps%s: done after %.1f s (10.0 wanted), off the line by %.4f at most",
                   fps, jitter ? ", uneven" : "", done / 30, worst);
        }
    }
    // the stock result, frame by frame: the switch off, or a whole tick a frame
    for (int on = 0; on < 2; ++on) {
        Bgm g;
        g.level(0) = 127;
        g.target(0) = 3;
        g.step(0) = -124.f / 37;
        g.target(1) = 110;
        g.step(1) = 110.f / 37;
        audio::fadesEnabled = on != 0;
        g_scale = on ? 1.f : .25f;
        float want[2] = {127, 0};
        bool same = true;
        for (int i = 0; i < 60; ++i) {
            mode2(g.b);
            for (int k = 0; k < 2; ++k) {
                const float d = g.target(k) - want[k];
                want[k] = fabsf(d) < fabsf(g.step(k)) ? g.target(k) : want[k] + g.step(k);
                same &= std::fabs(want[k] - g.level(k)) < 1e-4f;
            }
        }
        expect(same, on ? "mode 2 with a whole tick a frame: the stock levels"
                        : "mode 2 switched off: the stock levels");
    }
    audio::fadesEnabled = true;
    // mode 6 works its step out again each frame, (target - level) / 30, so the
    // level closes in by the same share per tick and never quite arrives
    for (double fps : rates) {
        Bgm g;
        g.b[0x30C] = 100;  // the mix with flag bit 15 clear
        g.b[0x30D] = 20;
        g.level(0) = 10;
        g.level(1) = 90;
        g_scale = float(30 / fps);
        const int frames = int(fps * 2);  // 60 ticks
        for (int i = 0; i < frames; ++i) mode6(g.b);
        const double left = std::pow(29.0 / 30, 60);
        const double a = 100 - 90 * left, b = 20 + 70 * left;
        expect(std::fabs(g.level(0) - a) < .4 && std::fabs(g.level(1) - b) < .4,
               "mode 6 at %4.0f fps: %.2f and %.2f after 2 s (%.2f and %.2f at 30)", fps, g.level(0),
               g.level(1), a, b);
    }
    // a fade of 0 ticks: the step is infinite and the game goes straight there
    Bgm g;
    g.target(0) = 50;
    g.step(0) = INFINITY;
    g_scale = 0;
    mode2(g.b);
    expect(g.level(0) == 50, "mode 2 with an infinite step: at the target at once");
    g_scale = 1;
}

// ---- the calls that are only checked for their arguments

static struct { void* channel; void* adx; int pitch; int order, panAt, pitchAt; } g_sent;
static void sawPan(void* c) { g_sent.channel = c; g_sent.panAt = ++g_sent.order; }
static void sawPitch(void* a, int16_t p) { g_sent.adx = a; g_sent.pitch = p; g_sent.pitchAt = ++g_sent.order; }
static struct { void* player; void* awb; uint32_t id; } g_wave;
static void sawWave(void* p, void* a, uint32_t id) { g_wave = {p, a, id}; }
static int g_market = 1, g_status = 2;
static void* region() { return &g_market; }
static int market(void* r) { return *(int*)r; }
static int awbStatus(void*) { return g_status; }

static const void* callTarget(uint32_t site) {  // where a patched call ends up
    const uint8_t* s = g_eng.main + site;
    const uint8_t* relay = s + 5 + at<int32_t>((void*)s, 1);
    return at<const void*>((void*)relay, 6);
}

static void checkCalls() {
    printf("\nthe pitch and the gallery\n");
    int adx = 0;
    uint8_t channel[0x40] = {};
    at<void*>(channel, 0x30) = &adx;
    const auto play = (void (*)(void*))callTarget(audio::kPlayPanCall);
    for (int p : {-1280, -1, 0, 1, 700, 32767}) {
        at<int16_t>(channel, 0x2A) = int16_t(p);
        g_sent = {};
        play(channel);
        expect(g_sent.channel == channel && (p ? g_sent.adx == &adx && g_sent.pitch == p &&
                                                     g_sent.pitchAt > g_sent.panAt
                                               : !g_sent.pitchAt),
               "a start at pitch %d sends the pan, then %s", p, p ? "the pitch" : "nothing more");
    }
    audio::pitchEnabled = false;
    at<int16_t>(channel, 0x2A) = 100;
    g_sent = {};
    play(channel);
    expect(g_sent.panAt && !g_sent.pitchAt, "switched off: the pan only");
    audio::pitchEnabled = true;

    int bgm = 0, ev = 0, gl = 0, player = 0;
    void** handles = (void**)(g_eng.main + audio::kAwbHandles);
    const auto wave = (void (*)(void*, void*, uint32_t))callTarget(audio::kSetWaveCall);
    auto is = [&](void* awb, uint32_t id, void* wantAwb, uint32_t wantId) {
        g_wave = {};
        wave(&player, awb, id);
        return g_wave.player == &player && g_wave.awb == wantAwb && g_wave.id == wantId;
    };
    handles[0] = &bgm, handles[1] = &ev, handles[2] = &gl;
    bool all = true;
    int moved = 0;
    for (uint32_t id = 0; id < 400; ++id) {
        const bool copy = id < std::size(gallery_music::kMusicId) &&
                          gallery_music::kMusicId[id] != gallery_music::kNone;
        all &= copy ? is(&gl, id, &bgm, gallery_music::kMusicId[id]) : is(&gl, id, &gl, id);
        all &= is(&bgm, id, &bgm, id) && is(&ev, id, &ev, id) && is(nullptr, id, nullptr, id);
        moved += copy;
    }
    expect(all && moved > 100, "%d gallery streams go to the music archive, the rest stay", moved);
    g_market = 0;
    expect(is(&gl, 0, &gl, 0), "with the Japanese gallery archive they stay");
    g_market = 1, g_status = 1;
    expect(is(&gl, 0, &gl, 0), "while the music archive is still opening they stay");
    g_status = 2, handles[0] = nullptr;
    expect(is(&gl, 0, &gl, 0), "without the music archive they stay");
    handles[0] = &bgm, handles[2] = nullptr;
    expect(is(nullptr, 0, nullptr, 0), "without the gallery archive nothing changes");
    handles[2] = &gl;
}

static int check() {
    checkResampler();
    checkFades();
    checkCalls();
    char s[512];
    audio::command("resampler off", s, sizeof(s));
    const bool a = strstr(s, "resampler off") != nullptr;
    audio::command("resampler on", s, sizeof(s));
    const bool b = strstr(s, "resampler on") != nullptr;
    audio::command("pitch maybe", s, sizeof(s));
    const bool c = !strncmp(s, "error", 5);
    audio::command("", s, sizeof(s));
    expect(a && b && c && strlen(s) < 400, "the scene command: %s", s);
    printf("\n%s: %d problem(s)\n", g_fails ? "FAIL" : "PASS", g_fails);
    return g_fails ? 1 : 0;
}

static int renderFile(char** a) {
    FILE* f = fopen(a[0], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    std::vector<float> x(size_t(ftell(f)) / 4);
    rewind(f);
    if (fread(x.data(), 4, x.size(), f) != x.size()) return 2;
    fclose(f);
    const int rate = atoi(a[1]), split = atoi(a[2]);
    const double cents = atof(a[3]);
    const int pitched = int(rate * std::pow(2, cents / 1200));
    for (int on = 0; on < 2; ++on) {
        Source v(1, {x}, [] { return 576; });
        audio::resamplerEnabled = on != 0;
        std::vector<float> y;
        if (split > 0) {
            v.ratio(rate);
            y = v.read(split)[0];
        }
        v.ratio(pitched);
        for (;;) {
            const auto more = v.read(256)[0];
            y.insert(y.end(), more.begin(), more.end());
            if (more.size() < 256) break;
        }
        f = fopen((std::string(a[4]) + (on ? ".sinc.f32" : ".linear.f32")).c_str(), "wb");
        if (!f || fwrite(y.data(), 4, y.size(), f) != y.size()) return 2;
        fclose(f);
    }
    return 0;
}

static LONG WINAPI crashed(EXCEPTION_POINTERS* e) {
    const auto* r = e->ExceptionRecord;
    printf("FAIL: exception %08lX at main+%llX, test+%llX\n", r->ExceptionCode,
           (unsigned long long)((uint8_t*)r->ExceptionAddress - g_eng.main),
           (unsigned long long)((uint8_t*)r->ExceptionAddress - (uint8_t*)GetModuleHandleA(nullptr)));
    ExitProcess(3);
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetUnhandledExceptionFilter(crashed);
    const bool checking = !strcmp(argv[2], "check");
    auto* m = (uint8_t*)LoadLibraryExA(argv[1], nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) {
        printf("FAIL: cannot map %s (error %lu)\n", argv[1], GetLastError());
        return 2;
    }
    g_eng.main = m;
    replaceFunction(0x06184C, (const void*)consumePacket);  // criAsrVoiceInt_ConsumePacket
    replaceFunction(0x65D6E2, (const void*)criMemset);
    replaceFunction(0x076A68, (const void*)criMemcpy);
    DWORD old;
    VirtualProtect(m + audio::kRegionMarket, 0x200, PAGE_READWRITE, &old);
    at<void*>(m, audio::kRegionInstance) = (void*)region;
    at<void*>(m, audio::kRegionMarket) = (void*)market;
    audio::musicInstalled = checking;
    std::string path = argv[1];
    snprintf(g_baseDir, sizeof(g_baseDir), "%s", path.substr(0, path.find_last_of("\\/") + 1).c_str());
    audio::installCalls();
    if (!audio::resamplerInstalled || (checking && (!audio::panInstalled || !audio::pitchInstalled ||
                                                    !audio::fadesInstalled || !audio::galleryInstalled))) {
        printf("FAIL: a call did not install\n");
        return 1;
    }
    // after the layout checks, which read the real code
    replaceFunction(audio::kApplyPan, (const void*)sawPan);
    replaceFunction(audio::kSetPitch, (const void*)sawPitch);
    replaceFunction(audio::kSetWaveId, (const void*)sawWave);
    replaceFunction(audio::kAwbStatus, (const void*)awbStatus);
    if (checking) return check();
    return argc == 8 ? renderFile(argv + 3) : 2;
}
