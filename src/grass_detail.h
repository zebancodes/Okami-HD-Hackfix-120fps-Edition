#pragma once

#include <cmath>
#include <cstdint>

namespace grass_detail {

// The game stores local X, Y, Z and the root position in four rows.
// Vary the companion by placement alone, even as the plant bows in the
// wind. No random numbers from the simulation or frame-dependent motion.
inline uint32_t placement(const float* w) {
    uint32_t h = 2166136261u;
    for (int i = 12; i < 15; ++i) {
        h = (h ^ uint32_t(int32_t(std::round(w[i])))) * 16777619u;
    }
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    return h;
}

inline bool makeTransform(const float* w, bool cluster, float* out) {
    if (!w || !out || w == out) return false;
    for (int i = 0; i < 16; ++i) {
        if (!(std::abs(w[i]) <= 65535.f)) return false;
    }
    if (w[3] || w[7] || w[11] || w[15] != 1.f) return false;
    const auto dot = [w](int a, int b) {
        return w[a] * w[b] + w[a + 1] * w[b + 1] + w[a + 2] * w[b + 2];
    };
    const float x2 = dot(0, 0), y2 = dot(4, 4), z2 = dot(8, 8);
    // Leave flattened, mirrored or strongly skewed plants alone. WindGusts
    // tilts the up axis alone, by less than 8 degrees.
    if (x2 < .01f || x2 > 16 || y2 < .01f || y2 > 16 ||
        z2 < .01f || z2 > 16 || std::abs(x2 - z2) > .05f * x2) return false;
    const float volume = w[0] * (w[5] * w[10] - w[6] * w[9]) +
                         w[1] * (w[6] * w[8] - w[4] * w[10]) +
                         w[2] * (w[4] * w[9] - w[5] * w[8]);
    if (volume <= 0 || volume * volume < .975f * x2 * y2 * z2) return false;

    // Keep the second root within the existing patch of grass. Rotate in
    // its own ground plane so that the two sets of blades cross on slopes.
    const uint32_t h = placement(w);
    const float angle = (.52f + float(h & 255) * .0024f) * (h & 256 ? 1.f : -1.f);
    const float cs = std::cos(angle), sn = std::sin(angle);
    const float width = (cluster ? .70f : .78f) + float((h >> 9) & 63) * .002f;
    const float height = .57f + float((h >> 15) & 127) * .0018f;
    const float shift = (cluster ? 11.f : 7.f) * (h & (1u << 22) ? 1.f : -1.f);
    for (int j = 0; j < 3; ++j) {
        const float x = cs * w[j] + sn * w[8 + j];
        out[j] = width * x;
        out[4 + j] = height * w[4 + j];
        out[8 + j] = width * (cs * w[8 + j] - sn * w[j]);
        out[12 + j] = w[12 + j] + shift * x - 1.25f * w[4 + j];
    }
    out[3] = out[7] = out[11] = 0;
    out[15] = 1;
    return true;
}

}  // namespace grass_detail
