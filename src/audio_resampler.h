#pragma once

// A windowed-sinc replacement for the output of CRI Atom's linear resampler
// (criDspResamplerInt_Process, main+6DAA0). Nothing here depends on the game
// or Windows, so tools/test_audio.cpp runs this code as it ships.
//
// CRI's state is int margin, int step (12-bit fixed point input samples per
// output sample), int pos, int channels, then 9 floats per channel: the last
// 8 input samples and a scratch copy of the next block's first. pos is the
// position of the next output relative to the block's first sample. It runs
// from -8 samples up, because GetNumInputSamples (main+6DA6C) asks for 8
// samples more than the outputs need.
//
// process() lets CRI's own function run first, so its state, the output count
// and the channel count stay CRI's, and then writes the same outputs again
// with a 16-tap kernel. A block can end one sample after the last output's
// position (linear interpolation needs no more), so the kernel is centred 7
// input samples back: taps idx-14 .. idx+1. That delays a voice by 7 input
// samples, 0.9 ms at 8 kHz and 0.15 ms at 48 kHz.
//
// The kernel needs 22 earlier samples and CRI keeps 8, so each voice has 24
// in a table of its own. CRI's state says whether they are still the right
// ones: they are when pos is where the last block left it and CRI's 8 samples
// equal the newest 8 here. Anything else (a voice started again, the ratio
// set to 1, memory used for another voice) starts the voice over from CRI's
// samples, so no hook is needed on CRI's create, reset or ratio functions.

#include <xmmintrin.h>

#include <cmath>
#include <cstdint>
#include <cstring>

namespace resampler {

constexpr int kTaps = 16, kPhases = 64;
constexpr int kBack = 14;      // the oldest tap is idx - kBack
constexpr int kHistory = 24;   // samples kept per channel; idx is at least -8
constexpr int kCriHistory = 8, kCriStride = 9;
constexpr int kChannels = 8, kVoices = 512, kProbe = 16;
constexpr int kUnity = 0x1000;
constexpr double kBeta = 6.0, kCutoff = 0.97;  // of the input's Nyquist rate
// Table 0 is for steps up to 1. Each further one is for a step 1/16 octave
// higher and cuts off that much lower; CRI allows steps up to 8.
constexpr int kPerOctave = 16, kTables = 3 * kPerOctave + 1;

alignas(16) static float g_kernel[kTables][kPhases + 1][kTaps];

static double besselI0(double x) {
    double sum = 1, term = 1;
    for (int k = 1; k < 40; ++k) {
        term *= (x / 2 / k) * (x / 2 / k);
        sum += term;
    }
    return sum;
}

static void buildKernels() {
    const double pi = 3.14159265358979323846;
    for (int t = 0; t < kTables; ++t) {
        const double cut = kCutoff * std::pow(2.0, -double(t) / kPerOctave);
        for (int p = 0; p <= kPhases; ++p) {
            double row[kTaps], sum = 0;
            for (int k = 0; k < kTaps; ++k) {
                const double x = kTaps / 2 - 1 - k + double(p) / kPhases;  // output minus tap
                const double u = x / (kTaps / 2);
                // zero at both ends: the tap at -8 can lie past the block's end
                row[k] = std::fabs(u) >= 1 ? 0
                         : besselI0(kBeta * std::sqrt(1 - u * u)) *
                               (x == 0 ? cut : std::sin(pi * cut * x) / (pi * x));
                sum += row[k];
            }
            for (int k = 0; k < kTaps; ++k) g_kernel[t][p][k] = float(row[k] / sum);
        }
    }
}

static int tableFor(int step) {
    if (step <= kUnity) return 0;
    const int t = int(std::ceil(kPerOctave * std::log2(double(step) / kUnity) - 1e-9));
    return t < kTables ? t : kTables - 1;
}

struct Voice {
    const void* owner = nullptr;  // CRI's resampler
    uint32_t used = 0;
    int pos = 0, channels = 0;
    int real = 0;  // how many of the newest 8 samples came from CRI (the rest are filled in)
    float history[kChannels][kHistory] = {};
};

static Voice g_voices[kVoices];
static uint32_t g_clock;

static Voice* voiceFor(const void* owner) {
    const uint32_t h = uint32_t((uint64_t(uintptr_t(owner) >> 4) * 0x9E3779B97F4A7C15ull) >> 32);
    Voice* oldest = nullptr;
    for (int i = 0; i < kProbe; ++i) {
        Voice* v = &g_voices[(h + uint32_t(i)) % kVoices];
        if (v->owner == owner) {
            oldest = v;
            break;
        }
        if (!oldest || (oldest->owner && (!v->owner || int32_t(v->used - oldest->used) < 0)))
            oldest = v;
    }
    if (oldest->owner != owner) {
        oldest->owner = owner;
        oldest->channels = 0;  // matches no block
    }
    oldest->used = ++g_clock;
    return oldest;
}

static const float* criHistory(const int* cri, int channel) {
    return reinterpret_cast<const float*>(cri + 4) + channel * kCriStride;
}

static bool criFresh(const int* cri, int channels) {
    if (cri[2]) return false;
    for (int c = 0; c < channels; ++c) {
        for (int i = 0; i < kCriHistory; ++i) {
            if (criHistory(cri, c)[i] != 0) return false;
        }
    }
    return true;
}

// Make the voice agree with CRI's state before the block is played.
static void sync(Voice* v, const int* cri, int channels) {
    const bool fresh = criFresh(cri, channels);
    bool same = !fresh && v->channels == channels && v->pos == cri[2];
    for (int c = 0; same && c < channels; ++c) {
        same = !memcmp(v->history[c] + kHistory - v->real, criHistory(cri, c) + kCriHistory - v->real,
                       size_t(v->real) * sizeof(float));
    }
    if (same) return;
    v->channels = channels;
    v->pos = cri[2];
    v->real = fresh ? 0 : kCriHistory;
    for (int c = 0; c < channels; ++c) {
        // A fresh voice starts from silence (CRI's kept samples are 0); a
        // mid-play resync holds the oldest kept sample across the earlier 16.
        const float* kept = criHistory(cri, c);
        for (int i = 0; i < kHistory - kCriHistory; ++i) v->history[c][i] = kept[0];
        memcpy(v->history[c] + kHistory - kCriHistory, kept, kCriHistory * sizeof(float));
    }
}

static void render(const Voice* v, int pos, int step, int channels, int count,
                   const float* const* in, int outputs, float* const* out) {
    const float(*kernel)[kTaps] = g_kernel[tableFor(step)];
    // the history, then the block's first samples (zeros past its end)
    float head[kChannels][kHistory + kTaps] = {};
    const int lead = count < kTaps ? count : kTaps;
    for (int c = 0; c < channels; ++c) {
        memcpy(head[c], v->history[c], sizeof(v->history[c]));
        if (lead > 0) memcpy(head[c] + kHistory, in[c], size_t(lead) * sizeof(float));
    }
    for (int n = 0; n < outputs; ++n, pos += step) {
        const int idx = pos >> 12;
        int first = idx - kBack;
        if (first < -kHistory) first = -kHistory;  // cannot happen with CRI's input counts
        const int phase = (pos >> 6) & (kPhases - 1);
        const __m128 mix = _mm_set1_ps(float(pos & 63) / 64.f);
        __m128 coef[kTaps / 4];
        for (int k = 0; k < kTaps / 4; ++k) {
            const __m128 a = _mm_load_ps(kernel[phase] + 4 * k);
            const __m128 b = _mm_load_ps(kernel[phase + 1] + 4 * k);
            coef[k] = _mm_add_ps(a, _mm_mul_ps(_mm_sub_ps(b, a), mix));
        }
        for (int c = 0; c < channels; ++c) {
            float tail[kTaps];
            const float* x;
            if (first < 0) {
                x = head[c] + kHistory + first;
            } else if (first + kTaps <= count) {
                x = in[c] + first;
            } else {
                // a step of 1 or more can put an output on the last sample
                for (int k = 0; k < kTaps; ++k) tail[k] = first + k < count ? in[c][first + k] : 0;
                x = tail;
            }
            __m128 sum = _mm_mul_ps(coef[0], _mm_loadu_ps(x));
            for (int k = 1; k < kTaps / 4; ++k)
                sum = _mm_add_ps(sum, _mm_mul_ps(coef[k], _mm_loadu_ps(x + 4 * k)));
            sum = _mm_add_ps(sum, _mm_movehl_ps(sum, sum));
            sum = _mm_add_ss(sum, _mm_shuffle_ps(sum, sum, 1));
            _mm_store_ss(out[c] + n, sum);
        }
    }
}

static void advance(Voice* v, int pos, int channels, int count, const float* const* in) {
    const int take = count < kHistory ? count : kHistory;
    for (int c = 0; c < channels; ++c) {
        float* h = v->history[c];
        memmove(h, h + take, size_t(kHistory - take) * sizeof(float));
        if (take > 0) memcpy(h + kHistory - take, in[c] + count - take, size_t(take) * sizeof(float));
    }
    v->pos = pos;
    v->real = v->real + take < kCriHistory ? v->real + take : kCriHistory;
}

// criDspResamplerInt_Process(state, channels, input count, inputs,
//                            &output channels, &output count, outputs)
using Process = void (*)(int*, uint32_t, uint32_t, const float* const*, uint32_t*, int*,
                         float* const*);

// One caller at a time. Off, the voice's samples are still kept, so the sinc
// can be switched on in mid-play. Returns whether it wrote the outputs.
static bool process(Process original, int* cri, uint32_t channels, uint32_t count,
                    const float* const* in, uint32_t* outChannels, int* outCount,
                    float* const* out, bool on) {
    const int pos = cri[2], step = cri[1];
    // count can be 0: CRI then plays the rest of its own samples
    if (!channels || channels > kChannels || count > 0x7FFFF || step < 1 || step == kUnity) {
        original(cri, channels, count, in, outChannels, outCount, out);
        return false;
    }
    Voice* v = voiceFor(cri);
    sync(v, cri, int(channels));
    original(cri, channels, count, in, outChannels, outCount, out);
    if (*outCount <= 0) return false;  // CRI drops the block and keeps its state
    if (on) render(v, pos, step, int(channels), int(count), in, *outCount, out);
    advance(v, cri[2], int(channels), int(count), in);
    return on;
}

}  // namespace resampler
