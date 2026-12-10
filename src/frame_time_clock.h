#pragma once

#include <algorithm>
#include <cstdint>

struct FrameTimeClock {
    double minDtSec = 1.0 / 1000.0;
    double maxDtSec = 1.0 / 30.0;

    int64_t lastQpc = 0;
    uint32_t lastFrameCount = 0;
    double accum30 = 0.0;
    double accum60 = 0.0;
    bool initialized = false;
    bool wasActive = false;
    uint8_t halfToggle = 0;

    double dtSec = 1.0 / 30.0;
    float s30 = 1.0f;
    float s60 = 1.0f;
    float sCtx = 1.0f;
    float invSCtx = 1.0f;
    uint8_t pulse30 = 1;
    uint8_t pulse60 = 1;
    uint8_t pulseCtx = 1;
    uint8_t pulseHalfCtx = 1;
    uint32_t virtualFc30 = 0;
    uint32_t virtualFc60 = 0;
    uint32_t virtualFcCtx = 0;
    uint8_t stockMode = 2;
};

static inline void frameTimeClockReset(FrameTimeClock& c) {
    const double minDtSec = c.minDtSec;
    const double maxDtSec = c.maxDtSec;
    c = FrameTimeClock{};
    c.minDtSec = minDtSec;
    c.maxDtSec = maxDtSec;
}

static inline void frameTimeClockStep(FrameTimeClock& c, int64_t nowQpc, int64_t qpcFreq,
                                      uint32_t frameCount, bool active, uint8_t stockMode,
                                      double seedDtSec = 1.0 / 60.0,
                                      bool disableClampForTest = false) {
    const bool ctx60 = stockMode == 1;
    c.stockMode = ctx60 ? 1 : 2;
    if (!active) {
        c.dtSec = ctx60 ? 1.0 / 60.0 : 1.0 / 30.0;
        c.s30 = c.s60 = c.sCtx = c.invSCtx = 1.0f;
        c.pulse30 = c.pulse60 = c.pulseCtx = 1;
        c.pulseHalfCtx = (frameCount & 1u) ? 0 : 1;
        c.accum30 = c.accum60 = 0.0;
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
        c.accum30 = c.accum60 = 0.0;
        c.halfToggle = 0;
        c.pulse30 = c.pulse60 = 1;
        ++c.virtualFc30;
        ++c.virtualFc60;
    } else {
        constexpr double threshold = 1.0 - 1e-9;
        c.accum30 += step30;
        c.pulse30 = c.accum30 >= threshold;
        if (c.pulse30) {
            c.accum30 = std::max(c.accum30 - 1.0, 0.0);
            ++c.virtualFc30;
        }
        c.accum60 += step60;
        c.pulse60 = c.accum60 >= threshold;
        if (c.pulse60) {
            c.accum60 = std::max(c.accum60 - 1.0, 0.0);
            ++c.virtualFc60;
        }
    }
    c.pulseCtx = ctx60 ? c.pulse60 : c.pulse30;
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
