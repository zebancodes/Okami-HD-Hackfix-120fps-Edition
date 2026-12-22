#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>

// The wind of WindGusts, without the game: which plants lean, how far, and
// how to lean a matrix. A plant's lean depends only on where it stands and on
// the wind's clock, so the same moment looks the same at any frame rate.
namespace wind_gusts {

enum Kind : uint8_t { Tree, Bare, Bush, Patch, Blade, KindCount };

struct Response {
    float degrees;  // the lean at the height of a gust
    float lag;      // seconds behind the gust: a tree answers later than grass
    float sway, cross;  // its own swing along and across the wind, radians a second
};
constexpr Response kResponse[KindCount] = {
    {2.0f, .50f, 2.5f, 1.7f},   // trees in leaf and bamboo
    {1.4f, .50f, 2.2f, 1.5f},   // bare trees and the curled vine plants
    {2.6f, .30f, 3.2f, 2.2f},   // bushes
    {3.0f, .10f, 3.8f, 2.7f},   // wide patches of grass and flowers
    {3.8f, .10f, 4.2f, 2.9f},   // tufts, single flowers, tall grass
};

// The type ID and the class (its vtable in main.dll) must both match. The
// same classes also build a clock, coral, a stone spire, seaweed and cut
// bamboo, which stay still. Sorted by type.
struct Plant {
    uint16_t type;
    Kind kind;
    uint32_t vtable;
};
constexpr Plant kPlants[] = {
    {0xB12, Blade, 0x691940},  // flower
    {0xB16, Tree, 0x69A790},   // trees that bloom
    {0xB17, Tree, 0x69B010},   // the common tree
    {0xB18, Tree, 0x6A7AC8},
    {0xB19, Tree, 0x6A7C30},   // bamboo stand
    {0xB1B, Tree, 0x6988A8},
    {0xB21, Tree, 0x6A80B8},
    {0xB29, Blade, 0x6A8548},  // rice
    {0xB2B, Tree, 0x69A1E0},
    {0xB3E, Blade, 0x693428},  // the common grass tuft
    {0xB3F, Patch, 0x695540},  // the common grass cluster
    {0xB40, Blade, 0x68DF48},  // iris
    {0xB42, Blade, 0x6A6F10},  // pampas grass
    {0xB46, Blade, 0x6A9740},  // flowers
    {0xB47, Blade, 0x6A9740},
    {0xB48, Patch, 0x6A98D0},  // flower patch
    {0xB56, Bare, 0x689D68},   // curled vine plants
    {0xB57, Bare, 0x68A618},
    {0xB58, Bare, 0x68B008},
    {0xB5A, Patch, 0x6A40A0},  // leaf patch and grass rows
    {0xB5B, Bare, 0x6AA820},
    {0xB5C, Bush, 0x690CC8},   // young tree
    {0xB5D, Patch, 0x6AAB40},  // withered grass
    {0xB5E, Patch, 0x6A40A0},
    {0xB5F, Patch, 0x6A40A0},
    {0xBBA, Tree, 0x698040},
    {0xBC1, Bare, 0x696570},
    {0xBC2, Tree, 0x696020},
    {0xBC3, Tree, 0x695350},   // pines and firs
    {0xBC5, Tree, 0x694CC0},
    {0xBC7, Bush, 0x690CC8},
    {0xBC8, Tree, 0x693808},
    {0xBE0, Patch, 0x694EB8},  // leafy grass
    {0xBE1, Tree, 0x693D88},
    {0xBE2, Patch, 0x68D6C0},  // fern
    {0xBE3, Tree, 0x6978E8},   // willow
    {0xBE4, Tree, 0x697068},
    {0xBE5, Tree, 0x696A60},
    {0xBE6, Bush, 0x690CC8},
    {0xBE7, Bush, 0x690CC8},
    {0xBF0, Tree, 0x694338},
    {0xBF1, Patch, 0x694718},  // purple flowers
};

inline const Plant* findPlant(uint32_t type, uint64_t vtable) {
    const auto* p = std::lower_bound(std::begin(kPlants), std::end(kPlants), type,
                                     [](const Plant& a, uint32_t t) { return a.type < t; });
    return p != std::end(kPlants) && p->type == type && p->vtable == vtable ? p : nullptr;
}

// Caves, dungeons and interiors. A draught there, not a gust.
constexpr uint16_t kEnclosed[] = {
    0x101, 0x104, 0x106, 0x10A, 0x10C, 0x10E, 0x110, 0x113, 0x114, 0x115, 0x116,
    0x117, 0x118, 0x119, 0x11A, 0x11B, 0x11C, 0x11D, 0x202, 0x203, 0x204, 0x205,
    0x206, 0x207, 0x208, 0x20E, 0x20F, 0x303, 0x305, 0x307, 0xF20,
};
inline float areaAmount(uint32_t area) {
    return std::binary_search(std::begin(kEnclosed), std::end(kEnclosed), area) ? .3f : 1.f;
}

// Three waves travel down the wind, a little apart in direction, so a gust is
// a front that crosses the land. Two long, slow ones make the lulls.
struct Wave {
    float down, across;    // direction, relative to the wind
    float length, speed;   // game units, and units a second
    float weight;
};
constexpr Wave kGusts[] = {
    {.96f, .28f, 4800, 860, .42f}, {.92f, -.39f, 3100, 660, .26f}, {1, 0, 8200, 1050, .32f}};
constexpr Wave kLulls[] = {{1, 0, 26000, 1130, .5f}, {.8f, .6f, 17000, 460, .5f}};
constexpr float kWindX = .8f, kWindZ = .6f;  // where it blows, in world x and z
constexpr float kRebound = 1.2f;             // seconds after a gust that plants swing back
constexpr double kTurn = 6.283185307179586;

inline float smooth(float x) {
    x = x < 0 ? 0 : x > 1 ? 1 : x;
    return x * x * (3 - 2 * x);
}

// What one frame needs, worked out once for each kind of plant.
struct Moment {
    struct Phases {
        float gust[2][std::size(kGusts)], lull[2][std::size(kLulls)];  // now, and kRebound ago
        float sway, cross, tangent;
    } kind[KindCount];
    float dirX, dirZ;
};

inline Moment momentAt(double seconds, float amount) {
    Moment m;
    const auto phase = [](double x) { return float(std::fmod(x, kTurn)); };
    for (int k = 0; k < KindCount; ++k) {
        const auto& r = kResponse[k];
        auto& p = m.kind[k];
        for (int late = 0; late < 2; ++late) {
            const double t = seconds - r.lag - late * kRebound;
            for (size_t i = 0; i < std::size(kGusts); ++i)
                p.gust[late][i] = phase(kTurn / kGusts[i].length * kGusts[i].speed * t);
            for (size_t i = 0; i < std::size(kLulls); ++i)
                p.lull[late][i] = phase(kTurn / kLulls[i].length * kLulls[i].speed * t);
        }
        p.sway = phase(r.sway * seconds);
        p.cross = phase(r.cross * seconds);
        p.tangent = std::tan(r.degrees * float(kTurn / 360)) * amount;
    }
    // The lean, not the waves, veers by up to 20 degrees over a minute and a half.
    const float veer = .35f * std::sin(phase(kTurn / 97 * seconds));
    const float c = std::cos(veer), s = std::sin(veer);
    m.dirX = kWindX * c - kWindZ * s;
    m.dirZ = kWindZ * c + kWindX * s;
    return m;
}

// 0 in still air, 1 at the height of the strongest gust.
inline float gustAt(const float (&gust)[std::size(kGusts)], const float (&lull)[std::size(kLulls)],
                    float x, float z) {
    const auto wave = [x, z](const Wave& w, float phase) {
        const float k = float(kTurn) / w.length;
        const float dx = kWindX * w.down - kWindZ * w.across;
        const float dz = kWindZ * w.down + kWindX * w.across;
        return w.weight * std::sin(k * (dx * x + dz * z) - phase);
    };
    float s = 0, l = 0;
    for (size_t i = 0; i < std::size(kGusts); ++i) s += wave(kGusts[i], gust[i]);
    for (size_t i = 0; i < std::size(kLulls); ++i) l += wave(kLulls[i], lull[i]);
    return smooth((s + .6f) / 1.4f) * (.1f + .9f * smooth(.6f + .8f * l));
}

// How far the plant leans, in world x and z for each unit of its height.
struct Lean {
    float x, z;
};

inline Lean leanAt(const Moment& m, Kind kind, float x, float z) {
    const auto& p = m.kind[kind];
    const float now = gustAt(p.gust[0], p.lull[0], x, z);
    const float before = gustAt(p.gust[1], p.lull[1], x, z);
    // Its own swing starts at a slightly different point from its neighbour's.
    const float own = .7f * std::sin(.019f * x + .007f * z) + .7f * std::sin(.023f * z - .011f * x);
    const float size = p.tangent * (.9f + .1f * std::sin(.013f * x + .021f * z));
    const float down = .86f * now - .15f * before + (.03f + .09f * now) * std::sin(p.sway + own);
    const float side = (.04f + .18f * now) * std::sin(p.cross + 1.3f * own);
    return {size * (m.dirX * down - m.dirZ * side), size * (m.dirZ * down + m.dirX * side)};
}

// A plant that the game bends, cuts, grows or drives loses the wind in little
// more than a second, and gets it back as gently. Until then the lean rides on top.
constexpr float kYield = 1.25f;
inline float ease(float weight, bool resting, float seconds) {
    weight += (resting ? seconds : -seconds) / kYield;
    return weight < 0 ? 0 : weight > 1 ? 1 : weight;
}

// Tilt the up axis of a world matrix (row vectors). The other rows and the
// root stay, so the ground line of a wide patch does not lift.
inline bool leanWorld(float* m, Lean lean) {
    float* up = m + 4;
    const float length = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    if (!(length > 1e-4f && length < 1e4f && up[1] > 0)) return false;
    const float drop = .5f * (lean.x * lean.x + lean.z * lean.z);  // keeps the height's length
    const float height = up[1];
    up[0] += height * lean.x;
    up[1] -= height * drop;
    up[2] += height * lean.z;
    return true;
}

// The same for a joint matrix (column vectors, three rows): every point moves
// by its height above the root.
inline bool leanJoint(float* m, float rootY, Lean lean) {
    for (int i = 0; i < 12; ++i) {
        if (!(std::abs(m[i]) < 1e6f)) return false;
    }
    if (m[12] != 0 || m[13] != 0 || m[14] != 0 || m[15] != 1) return false;
    const float drop = .5f * (lean.x * lean.x + lean.z * lean.z);
    const float height[4] = {m[4], m[5], m[6], m[7] - rootY};
    for (int i = 0; i < 4; ++i) {
        m[i] += lean.x * height[i];
        m[4 + i] -= drop * height[i];
        m[8 + i] += lean.z * height[i];
    }
    return true;
}

}  // namespace wind_gusts
