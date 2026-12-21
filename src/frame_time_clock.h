#pragma once

#include <algorithm>
#include <cstdint>

// The VariableDt frame clock: one per tick, from the per-tick hook.
//
// One accumulator, in 30 Hz stock ticks, holds the time since the current
// stock tick began; its 60 Hz ticks are its halves, so the 30 and 60 Hz
// streams never drift apart. The frame on which a stock tick's time runs out
// is that tick's last frame (last30 / last60); the next frame is the next
// tick's first, and that is where the pulse fires (pulse30 / pulse60). So a
// site the stock game runs after the tick's move (the "last" kinds) runs on
// the frame before the pulse, as on a fixed rate's last frame, and every
// frame of a stock tick moves with the same velocity. A 60 Hz tick that ends
// while one is still open (a frame over 16.7 ms) is carried to the next
// frame, at most one, so a lone long frame loses no 60 Hz tick. Pulses fire
// at most once a frame; below 60 fps the 60 Hz stream falls behind (s60 is
// capped at one 60 Hz tick a frame), as before.
//
// The mode stream (ticks60, lastTicks60, sMode60, virtualFcMode60) is what the
// pinned mode byte's quantities count by (the world anims' mode and flag
// groups, the variable consumers, U). In a 60 Hz stock context it is the 60 Hz
// stream above. In a 30 Hz one every 60 Hz end counts, up to two a frame, and
// its share is min(dt * 60, 2), so down to 30 fps it keeps the 30 Hz stream's
// time. While every frame is at most 1/60 s the two are the same, bit for bit:
// a step of at most half a stock tick ends at most one 60 Hz tick (no carry),
// and 2 * min(dt * 30, 1) rounds as min(dt * 60, 1) does.
struct FrameTimeClock {
    // 0.25 ms: fast loading lifts the engine cap, and its frames can pass 1000/s
    double minDtSec = 1.0 / 4000.0;
    double maxDtSec = 1.0 / 30.0;

    int64_t lastQpc = 0;
    uint32_t lastFrameCount = 0;
    double accum30 = 0.0;  // the current stock tick's elapsed share, [0, 1)
    double accum60 = 0.0;  // the current 60 Hz tick's: frac(2 * accum30)
    double phase60 = 0.0;  // accum60 before this frame's step
    bool initialized = false;
    bool wasActive = false;
    uint8_t halfToggle = 0;
    uint8_t due60 = 0;     // 60 Hz tick ends not yet given a last frame (0..1 after a step)
    uint8_t ends60 = 1;    // 60 Hz ticks whose time ran out on this frame, uncarried (0..2)

    double dtSec = 1.0 / 30.0;
    float s30 = 1.0f;
    float s60 = 1.0f;
    float sCtx = 1.0f;
    float invSCtx = 1.0f;
    uint8_t pulse30 = 1;   // this frame is a stock tick's first
    uint8_t pulse60 = 1;
    uint8_t pulseCtx = 1;
    uint8_t pulseHalfCtx = 1;
    uint32_t virtualFc30 = 0;
    uint32_t virtualFc60 = 0;
    uint32_t virtualFcCtx = 0;
    uint8_t stockMode = 2;
    uint8_t last30 = 1;    // this frame is a stock tick's last
    uint8_t last60 = 1;
    uint8_t lastCtx = 1;
    uint8_t ticks60 = 1;      // the mode stream: 60 Hz ticks starting on this frame (0..2)
    uint8_t lastTicks60 = 1;  // ... and ending on it (0..2)
    float sMode60 = 1.0f;     // its share: s60, or min(dt * 60, 2) in a 30 Hz context
    uint32_t virtualFcMode60 = 0;  // += ticks60
};

static inline void frameTimeClockReset(FrameTimeClock& c) {
    const double minDtSec = c.minDtSec;
    const double maxDtSec = c.maxDtSec;
    c = FrameTimeClock{};
    c.minDtSec = minDtSec;
    c.maxDtSec = maxDtSec;
}

// Adds this frame's share of a stock tick and marks the ticks that end on it.
static inline void frameTimeClockAdvance(FrameTimeClock& c, double step30) {
    constexpr double eps = 1e-9;
    const double prev = c.accum30;
    c.phase60 = c.accum60;
    double a = prev + step30;
    const int end30 = a >= 1.0 - eps ? 1 : 0;
    // the 60 Hz ends: the half (if not passed already), the whole, and the
    // next half when the step carries past it
    const int end60 = end30 + (prev < 0.5 - eps && a >= 0.5 - eps ? 1 : 0) +
                      (a >= 1.5 - eps ? 1 : 0);
    if (end30) {
        a = std::max(a - 1.0, 0.0);
    }
    c.accum30 = a;
    const double twice = 2.0 * a;
    c.accum60 = twice >= 1.0 - eps ? std::max(twice - 1.0, 0.0) : twice;
    c.last30 = (uint8_t)end30;
    c.ends60 = (uint8_t)end60;
    const int due = std::min(c.due60 + end60, 2);
    c.last60 = due > 0 ? 1 : 0;
    c.due60 = (uint8_t)(due - c.last60);
}

static inline void frameTimeClockStep(FrameTimeClock& c, int64_t nowQpc, int64_t qpcFreq,
                                      uint32_t frameCount, bool active, uint8_t stockMode,
                                      double seedDtSec = 1.0 / 60.0,
                                      int breakForTest = 0) {
    // the self-test's --break modes: 1 drops the upper clamp, 2 puts the mode
    // stream on the capped 60 Hz stream in every context (both must fail)
    const bool disableClampForTest = breakForTest == 1;
    const bool ctx60 = stockMode == 1;
    c.stockMode = ctx60 ? 1 : 2;
    if (!active) {
        c.dtSec = ctx60 ? 1.0 / 60.0 : 1.0 / 30.0;
        c.s30 = c.s60 = c.sCtx = c.invSCtx = 1.0f;
        c.pulse30 = c.pulse60 = c.pulseCtx = 1;
        c.last30 = c.last60 = c.lastCtx = 1;
        c.ends60 = c.ticks60 = c.lastTicks60 = 1;
        c.sMode60 = 1.0f;
        c.pulseHalfCtx = (frameCount & 1u) ? 0 : 1;
        c.accum30 = c.accum60 = c.phase60 = 0.0;
        c.due60 = 0;
        c.halfToggle = 0;
        c.wasActive = false;
        c.lastQpc = nowQpc;
        c.lastFrameCount = frameCount;
        c.initialized = true;
        return;
    }
    if (c.initialized && c.wasActive && frameCount == c.lastFrameCount) {
        return;
    }

    const bool firstActive = !c.initialized || !c.wasActive;
    const double rawDt = firstActive || qpcFreq <= 0 || nowQpc <= c.lastQpc
                             ? seedDtSec
                             : static_cast<double>(nowQpc - c.lastQpc) / qpcFreq;
    const double dt = disableClampForTest ? std::max(rawDt, c.minDtSec)
                                          : std::clamp(rawDt, c.minDtSec, c.maxDtSec);
    c.dtSec = dt;
    const double step30 = disableClampForTest ? dt * 30.0 : std::min(dt * 30.0, 1.0);
    const double step60 = disableClampForTest ? dt * 60.0 : std::min(dt * 60.0, 1.0);
    c.s30 = static_cast<float>(step30);
    c.s60 = static_cast<float>(step60);
    c.sCtx = ctx60 ? c.s60 : c.s30;
    c.invSCtx = c.sCtx > 0.0f ? 1.0f / c.sCtx : 1.0f;

    if (firstActive) {
        // this frame starts a stock tick, and its share counts toward it
        c.accum30 = c.accum60 = 0.0;
        c.due60 = 0;
        c.halfToggle = 0;
        c.pulse30 = c.pulse60 = 1;
    } else {
        // a tick that ended on the frame before starts on this one
        c.pulse30 = c.last30;
        c.pulse60 = c.last60;
    }
    // the mode stream's ticks starting now: the 60 Hz ends of the frame before
    const uint8_t startTicks60 = firstActive ? 1 : c.ends60;
    frameTimeClockAdvance(c, disableClampForTest ? std::min(step30, 1.0) : step30);
    c.virtualFc30 += c.pulse30;
    c.virtualFc60 += c.pulse60;
    const bool same60 = ctx60 || breakForTest == 2;
    c.ticks60 = same60 ? c.pulse60 : startTicks60;
    c.lastTicks60 = same60 ? c.last60 : c.ends60;
    c.sMode60 = same60 ? c.s60 : static_cast<float>(2.0 * step30);
    c.virtualFcMode60 += c.ticks60;
    c.pulseCtx = ctx60 ? c.pulse60 : c.pulse30;
    c.lastCtx = ctx60 ? c.last60 : c.last30;
    if (c.pulseCtx) {
        ++c.virtualFcCtx;
        c.halfToggle ^= 1;
        c.pulseHalfCtx = c.halfToggle;
    } else {
        c.pulseHalfCtx = 0;
    }
    c.lastQpc = nowQpc;
    c.lastFrameCount = frameCount;
    c.initialized = true;
    c.wasActive = true;
}
