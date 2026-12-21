#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace water {

template <typename T>
inline T read(const uint8_t* p) {
    T x;
    std::memcpy(&x, p, sizeof(x));
    return x;
}

enum class Layer { None, River, Bank, Lake };

// The texture also appears on spray, the falls and unrelated scenery. Check
// the area, SCR group and row, texture, scroll and mesh sizes together.
inline Layer identify(int area, int group, int row, int texture, int u, int v,
                      uint32_t vertices, uint32_t indices) {
    if (u != 0) return Layer::None;
    struct Mesh { uint16_t verts, indices; };
    if (((area == 0x102 || area == 0x112) && texture == 20) || (area == 0x302 && texture == 21)) {
        if (group == 3 && row == 1 && !v && vertices == 252 && indices == 291)
            return Layer::River;
        if (group == 1 && row >= 1 && row <= 13 && v == 8) {
            constexpr Mesh bank[] = {{48,54}, {26,27}, {8,8}, {22,24}, {32,37}, {44,49},
                                     {54,62}, {46,50}, {30,32}, {56,63}, {24,25}, {28,32}, {30,34}};
            const auto& m = bank[row - 1];
            if (vertices == m.verts && indices == m.indices) return Layer::Bank;
        }
    }
    // The restored field. Leave the cursed lake and reveal effects alone.
    if (area == 0xF02 && group == 13) {
        if (row == 14 && texture == 17 && !v && vertices == 570 && indices == 632)
            return Layer::Lake;
        if (row >= 5 && row <= 13 && texture == 24 && v == 4) {
            constexpr Mesh bank[] = {{151,171}, {32,35}, {340,385}, {200,219}, {168,171},
                                     {220,239}, {208,227}, {96,107}, {158,182}};
            const auto& m = bank[row - 5];
            if (vertices == m.verts && indices == m.indices) return Layer::Bank;
        }
    }
    return Layer::None;
}

struct Clock {
    uint32_t frame = 0;
    double ticks = 0;
    bool started = false;

    // One phase per engine tick across every visible tile. Don't jump ahead
    // for elapsed wall time when the water is hidden or drawing is paused.
    float advance(uint32_t next, float scale) {
        if (!started || next != frame) {
            started = true;
            frame = next;
            if (scale > 0 && scale <= 4.f) ticks += scale;
            if (ticks >= 420) ticks -= 420;
        }
        return float(ticks * (6.283185307179586 / 420.0));
    }
};

struct Constants {
    float rays[3][4];
    float phase, amount, bank, calm;
};
static_assert(sizeof(Constants) == 64);

// A vertex reaches the pixel shader with its view depth in TEXCOORD3.w.
// Invert the viewport and the symmetric perspective, then the rigid view.
// World-space evaluation keeps crests continuous across UV seams.
inline bool rays(const float* view, const float* p, float left, float top,
                 float width, float height, Constants& out) {
    if (!(width >= 256 && height >= 192 && width <= 16384 && height <= 16384 &&
          std::abs(left) <= 16384 && std::abs(top) <= 16384 &&
          p[0] < -.25f && p[0] >= -32 && p[5] > .25f && p[5] <= 32 &&
          std::abs(p[10]) < .001f && std::abs(p[11] - 6) < .01f && p[14] == 1)) return false;
    for (int i = 0; i < 16; ++i) {
        if (i != 0 && i != 5 && i != 10 && i != 11 && i != 14 && p[i]) return false;
        if (!(std::abs(view[i]) <= 100000.f)) return false;
    }
    if (view[12] || view[13] || view[14] || view[15] != 1.f) return false;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j <= i; ++j) {
            float dot = 0;
            for (int k = 0; k < 3; ++k) dot += view[4*i+k] * view[4*j+k];
            if (std::abs(dot - (i == j ? 1.f : 0.f)) > .002f) return false;
        }
        auto* r = out.rays[i];
        r[0] = view[i] * 2.f / (width * p[0]);
        r[1] = view[4+i] * -2.f / (height * p[5]);
        r[2] = view[8+i] - (left + width * .5f) * r[0] - (top + height * .5f) * r[1];
        r[3] = -(view[i] * view[3] + view[4+i] * view[7] + view[8+i] * view[11]);
    }
    return true;
}

}  // namespace water
