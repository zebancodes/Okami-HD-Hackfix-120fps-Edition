#pragma once

#include <cstdint>

namespace contact_shadow {

struct Descriptor {
    uint32_t type, color;
    float width, length;
};
static_assert(sizeof(Descriptor) == 16);

// The ordinary player draw supplies a 10 by 25 footprint. Work on a copy
// for this draw only. On false the caller uses the original descriptor.
inline bool resize(const Descriptor& source, float playerY, float ground, const float* normal,
                   uint32_t groundFlags, Descriptor* result) {
    if (!result || result == &source || !normal || source.type != 1 || (groundFlags & 0x4000u)) {
        return false;
    }

    // Positive range checks also exclude NaNs and infinities. Stay clear of
    // fall recovery below -17000 and a failed ground query (-20000).
    if (!(source.width >= 1.0f && source.width <= 128.0f &&
          source.length >= 1.0f && source.length <= 128.0f &&
          ground > -17000.0f && ground <= 60000.0f &&
          playerY > -17000.0f && playerY <= 60000.0f)) {
        return false;
    }

    // Ignore small steps and implausibly large gaps during transitions.
    const float height = playerY - ground;
    if (!(height > 2.0f && height <= 1024.0f)) return false;

    // The engine aligns the quad to a normalized, upward-facing surface.
    const float x = normal[0], y = normal[1], z = normal[2];
    if (!(y >= 0.5f && y <= 1.001f && x >= -1.0f && x <= 1.0f && z >= -1.0f && z <= 1.0f)) {
        return false;
    }
    const float norm2 = x * x + y * y + z * z;
    if (!(norm2 >= 0.98f && norm2 <= 1.02f)) return false;

    // A full jump rises about 60 world units. Ease into a 10% reduction
    // by the apex. Leave the draw's separate scale alone as it moves the
    // offset too, and keep the color intact for the sprite alpha test.
    const float t = height >= 60.0f ? 1.0f : (height - 2.0f) / 58.0f;
    const float factor = 1.0f - 0.1f * (t * t * (3.0f - 2.0f * t));
    if (factor == 1.0f) return false;
    *result = {source.type, source.color, source.width * factor, source.length * factor};
    return true;
}

}  // namespace contact_shadow
