#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace swim_ripples {

template <typename T>
inline T field(const uint8_t* address) {
    T value;
    std::memcpy(&value, address, sizeof(value));
    return value;
}

// Steam 6990973. The draw at main+0x191773 passes a live espBase to
// main+0x1902C0. Its 0x370-byte pool slot holds the vtable at +0, type
// byte at +0x112, borrowed EST descriptor pointer at +0x138, flags dword
// at +0x150 and set/effect words at +0x268/+0x26A. Never cache either pointer.
// Both the lily pad and the rings in set 7, effect 0x37 use esp26. Only
// PL00Eff descriptor 2 is the centered circle_03 wash. The 20-tick wake
// uses the same texture with an offset pivot. Keep the white crest intact.
inline bool ring(const uint8_t* mainBase, const uint8_t* particle) {
    if (!mainBase || !particle) return false;
    const uintptr_t offset = uintptr_t(particle) - uintptr_t(mainBase) - 0x89CDD0u;
    if (offset >= 1024u * 0x370u || offset % 0x370u != 0 ||
        field<uintptr_t>(particle) != uintptr_t(mainBase) + 0x676DA8u ||
        particle[0x112] != 0x1A || field<uint16_t>(particle + 0x268) != 7 ||
        field<uint16_t>(particle + 0x26A) != 0x37) return false;

    // No billboard or hidden sprite. Bit 10 takes a path at main+0x1905CE
    // that can leave the world corners unwritten even with the flag set.
    if ((field<uint32_t>(particle + 0x150) & 0xE1800400u) != 0x01000000u) return false;
    const auto* d = field<const uint8_t*>(particle + 0x138);
    // The 0x2F0-byte descriptor pins the native 45-tick lifetime (+0xC),
    // half-width and half-height pivot (+0x10/+0x14) and texture (+0x12E).
    return d && field<uint32_t>(d) == 0x1E300002u && field<uint32_t>(d + 4) == 0 &&
           field<uint16_t>(d + 0xC) == 45 && field<float>(d + 0x10) == .5f &&
           field<float>(d + 0x14) == .5f && d[0x12C] == 1 && d[0x12D] == 1 &&
           d[0x12E] == 0x69 && d[0x133] == 0x1A && d[0x136] == 0 &&
           field<float>(d + 0x13C) == .5f && field<uint16_t>(d + 0x28C) == 0;
}

// Only after successful projection with the world flag set. The caller
// supplies the four stack-local xyzw strip vertices (R9) and the particle
// clock's age/lifetime words at +0x264/+0x266. Keep the existing depth sort,
// center, height, homogeneous coordinates, UVs and simulation state.
inline bool spread(float* xyzw, uint16_t age, uint16_t lifetime) {
    if (!xyzw || lifetime != 45 || !age || age > lifetime) return false;
    float q[16];
    std::memcpy(q, xyzw, sizeof(q));
    for (int i = 0; i < 16; i += 4) {
        if (!(std::abs(q[i]) <= 65535.f && std::abs(q[i + 2]) <= 65535.f &&
              q[i + 1] > -17000.f && q[i + 1] <= 65535.f &&
              std::abs(q[i + 1] - q[1]) <= .1f && q[i + 3] == 1.f)) return false;
    }
    // The regular sprite has two equal perpendicular sides and matching
    // diagonals through its center. Allow for rounding at large coordinates.
    const float ax = q[4] - q[0], az = q[6] - q[2];
    const float bx = q[8] - q[0], bz = q[10] - q[2];
    const float a2 = ax * ax + az * az, b2 = bx * bx + bz * bz;
    if (a2 < 1.f || a2 > 256.f * 256.f || std::abs(a2 - b2) > .06f * a2 ||
        std::abs(ax * bx + az * bz) > .03f * a2 ||
        std::abs(q[12] - q[8] - ax) > .025f ||
        std::abs(q[14] - q[10] - az) > .025f) return false;

    // Ease the wash outward during the first 80% of its life, then hold
    // the separation while the game's opacity curve fades both layers.
    const float t = age >= 36 ? 1.f : float(age) / 36.f;
    const float growth = .095f * t * t * (3.f - 2.f * t);
    const float cx = .25f * (q[0] + q[4] + q[8] + q[12]);
    const float cz = .25f * (q[2] + q[6] + q[10] + q[14]);
    for (int i = 0; i < 16; i += 4) {
        q[i] += (q[i] - cx) * growth;
        q[i + 2] += (q[i + 2] - cz) * growth;
        if (std::abs(q[i]) > 65535.f || std::abs(q[i + 2]) > 65535.f) return false;
    }
    if (!std::memcmp(xyzw, q, sizeof(q))) return false;
    std::memcpy(xyzw, q, sizeof(q));
    return true;
}

}  // namespace swim_ripples
