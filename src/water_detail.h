#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>

namespace water {

template <typename T>
inline T read(const uint8_t* p) {
    T x;
    std::memcpy(&x, p, sizeof(x));
    return x;
}

// River and Lake are whole sheets of water. Bank is for waves with clear gaps, on or just under one.
enum class Layer : uint8_t { None, River, Bank, Lake };

// One piece of scenery: where it is in the area's file, what the game reads
// from it, and the render bucket it is drawn from.
struct Surface {
    uint16_t area;
    uint8_t group, row;  // SCR group and the record's own number
    uint8_t texture;
    int8_t u, v;         // scroll
    uint16_t vertices, indices;
    Layer layer;
    uint8_t bucket;

    constexpr uint32_t key() const { return uint32_t(area) << 16 | uint32_t(group) << 8 | row; }
    // Only the river through Kamiki has strokes that follow its course.
    constexpr bool calm() const { return area != 0x102 && area != 0x112 && area != 0x302; }
};

namespace detail {
constexpr Layer River = Layer::River, Bank = Layer::Bank, Lake = Layer::Lake;

// Level, clean water, sorted. The same textures are on falls, spray, foam and
// cursed water, and several areas have other pieces at the same place for an
// earlier part of the story.
constexpr Surface kSurfaces[] = {
    // Kamiki
    {0x102, 1, 1, 20, 0, 8, 48, 54, Bank, 15}, {0x102, 1, 2, 20, 0, 8, 26, 27, Bank, 15},
    {0x102, 1, 3, 20, 0, 8, 8, 8, Bank, 15}, {0x102, 1, 4, 20, 0, 8, 22, 24, Bank, 15},
    {0x102, 1, 5, 20, 0, 8, 32, 37, Bank, 15}, {0x102, 1, 6, 20, 0, 8, 44, 49, Bank, 15},
    {0x102, 1, 7, 20, 0, 8, 54, 62, Bank, 15}, {0x102, 1, 8, 20, 0, 8, 46, 50, Bank, 15},
    {0x102, 1, 9, 20, 0, 8, 30, 32, Bank, 15}, {0x102, 1, 10, 20, 0, 8, 56, 63, Bank, 15},
    {0x102, 1, 11, 20, 0, 8, 24, 25, Bank, 15}, {0x102, 1, 12, 20, 0, 8, 28, 32, Bank, 15},
    {0x102, 1, 13, 20, 0, 8, 30, 34, Bank, 15}, {0x102, 3, 1, 20, 0, 0, 252, 291, River, 3},
    // Hana Valley
    {0x103, 5, 2, 19, 0, 12, 223, 257, Bank, 3}, {0x103, 5, 3, 19, 0, 12, 381, 437, Bank, 3},
    {0x103, 7, 0, 19, 0, 12, 173, 198, Bank, 3}, {0x103, 7, 5, 19, 0, 6, 837, 948, Bank, 3},
    {0x103, 7, 6, 19, 0, 6, 555, 614, Bank, 3},
    // Tsuta Ruins
    {0x104, 6, 2, 8, 0, 1, 44, 47, Lake, 3}, {0x104, 6, 4, 32, 0, 5, 40, 46, Bank, 3},
    {0x104, 6, 5, 32, 0, 5, 42, 47, Bank, 3}, {0x104, 6, 6, 32, 0, 5, 35, 41, Bank, 3},
    {0x104, 6, 7, 32, 0, 5, 73, 83, Bank, 3}, {0x104, 11, 2, 8, 1, 4, 284, 321, Lake, 3},
    // City Checkpoint
    {0x105, 10, 0, 4, 0, 4, 326, 377, Bank, 3}, {0x105, 10, 9, 4, 0, 4, 341, 389, Bank, 3},
    {0x105, 10, 10, 3, 10, 0, 300, 329, Lake, 3}, {0x105, 10, 11, 3, 3, 0, 544, 591, Lake, 3},
    // Gale Shrine
    {0x107, 2, 0, 4, 1, 3, 312, 339, Bank, 3}, {0x107, 2, 1, 9, 0, 0, 68, 73, Lake, 3},
    {0x107, 22, 0, 4, 0, 8, 120, 133, Bank, 3}, {0x107, 22, 1, 4, 0, 0, 10, 10, Lake, 3},
    // Kusa Village
    {0x108, 2, 0, 13, 1, 3, 404, 459, Bank, 3}, {0x108, 2, 1, 24, 0, 0, 21, 24, Lake, 3},
    // Sasa Sanctuary
    {0x109, 22, 0, 3, 0, 5, 96, 109, Bank, 3}, {0x109, 22, 1, 3, 0, 0, 58, 70, Lake, 3},
    // Dojo
    {0x10C, 1, 0, 16, 3, 0, 44, 52, Lake, 3}, {0x10C, 1, 1, 15, 0, 5, 317, 362, Bank, 3},
    // Limestone cave
    {0x10E, 1, 2, 2, 0, 5, 34, 38, Bank, 3}, {0x10E, 1, 3, 2, 0, 5, 69, 79, Bank, 3},
    // Kamiki, festival
    {0x112, 1, 1, 20, 0, 8, 48, 54, Bank, 15}, {0x112, 1, 2, 20, 0, 8, 26, 27, Bank, 15},
    {0x112, 1, 3, 20, 0, 8, 8, 8, Bank, 15}, {0x112, 1, 4, 20, 0, 8, 22, 24, Bank, 15},
    {0x112, 1, 5, 20, 0, 8, 32, 37, Bank, 15}, {0x112, 1, 6, 20, 0, 8, 44, 49, Bank, 15},
    {0x112, 1, 7, 20, 0, 8, 54, 62, Bank, 15}, {0x112, 1, 8, 20, 0, 8, 46, 50, Bank, 15},
    {0x112, 1, 9, 20, 0, 8, 30, 32, Bank, 15}, {0x112, 1, 10, 20, 0, 8, 56, 63, Bank, 15},
    {0x112, 1, 11, 20, 0, 8, 24, 25, Bank, 15}, {0x112, 1, 12, 20, 0, 8, 28, 32, Bank, 15},
    {0x112, 1, 13, 20, 0, 8, 30, 34, Bank, 15}, {0x112, 3, 1, 20, 0, 0, 252, 291, River, 3},
    // Sei-an, aristocratic quarter
    {0x200, 5, 0, 13, 0, 6, 56, 63, Bank, 3}, {0x200, 5, 1, 10, 0, 0, 4, 4, Lake, 3},
    {0x200, 25, 0, 13, 0, 5, 126, 154, Bank, 3}, {0x200, 26, 2, 13, 0, 6, 1230, 1417, Bank, 3},
    {0x200, 26, 3, 13, 0, 6, 237, 282, Bank, 3}, {0x200, 26, 6, 10, 0, 0, 170, 193, Lake, 3},
    {0x200, 26, 9, 10, 0, 0, 196, 228, Lake, 3},
    // Sei-an, commoners' quarter
    {0x201, 4, 1, 14, 0, 6, 348, 405, Bank, 3}, {0x201, 4, 2, 14, 0, 6, 340, 397, Bank, 3},
    {0x201, 4, 3, 12, 0, 0, 76, 87, Lake, 3}, {0x201, 4, 4, 12, 0, 0, 74, 80, Lake, 3},
    // Wep'keer
    {0x301, 2, 7, 10, 1, 5, 54, 60, Bank, 3}, {0x301, 2, 8, 10, 1, 5, 56, 63, Bank, 3},
    {0x301, 2, 9, 10, 1, 5, 60, 69, Bank, 3}, {0x301, 2, 10, 10, 1, 5, 104, 115, Bank, 3},
    {0x301, 2, 11, 10, 1, 5, 94, 104, Bank, 3}, {0x301, 2, 12, 10, 1, 5, 36, 41, Bank, 3},
    {0x301, 2, 13, 10, 1, 5, 24, 27, Bank, 3}, {0x301, 2, 14, 10, 1, 5, 126, 140, Bank, 3},
    {0x301, 2, 15, 8, 1, 5, 64, 73, Bank, 3}, {0x301, 2, 16, 10, 1, 5, 90, 102, Bank, 3},
    {0x301, 2, 17, 10, 1, 5, 52, 57, Bank, 3}, {0x301, 2, 18, 10, 1, 5, 62, 72, Bank, 3},
    {0x301, 2, 19, 8, 0, 0, 165, 197, Lake, 3}, {0x301, 2, 21, 8, 0, 0, 54, 63, Lake, 3},
    {0x301, 2, 22, 8, 0, 0, 43, 48, Lake, 3},
    // Kamiki, past
    {0x302, 1, 1, 21, 0, 8, 48, 54, Bank, 15}, {0x302, 1, 2, 21, 0, 8, 26, 27, Bank, 15},
    {0x302, 1, 3, 21, 0, 8, 8, 8, Bank, 15}, {0x302, 1, 4, 21, 0, 8, 22, 24, Bank, 15},
    {0x302, 1, 5, 21, 0, 8, 32, 37, Bank, 15}, {0x302, 1, 6, 21, 0, 8, 44, 49, Bank, 15},
    {0x302, 1, 7, 21, 0, 8, 54, 62, Bank, 15}, {0x302, 1, 8, 21, 0, 8, 46, 50, Bank, 15},
    {0x302, 1, 9, 21, 0, 8, 30, 32, Bank, 15}, {0x302, 1, 10, 21, 0, 8, 56, 63, Bank, 15},
    {0x302, 1, 11, 21, 0, 8, 24, 25, Bank, 15}, {0x302, 1, 12, 21, 0, 8, 28, 32, Bank, 15},
    {0x302, 1, 13, 21, 0, 8, 30, 34, Bank, 15}, {0x302, 3, 1, 21, 0, 0, 252, 291, River, 3},
    // Wawku Shrine
    {0x303, 0, 0, 17, 0, 0, 28, 35, Lake, 3}, {0x303, 1, 0, 17, 1, 8, 66, 74, Bank, 15},
    // Ponc'tan
    {0x305, 4, 0, 15, 0, 8, 116, 133, Bank, 3}, {0x305, 5, 0, 15, 0, 0, 80, 90, Lake, 3},
    {0x305, 32, 0, 43, 0, 0, 70, 80, Lake, 15}, {0x305, 32, 1, 15, 0, 4, 154, 176, Bank, 3},
    // Wep'keer, sled race
    {0x313, 1, 0, 1, 1, 5, 52, 57, Bank, 3}, {0x313, 1, 2, 0, 0, 0, 18, 21, Lake, 3},
    // Fishing: Sei-an
    {0xE00, 8, 1, 12, 0, 6, 741, 853, Bank, 3}, {0xE00, 8, 3, 9, 0, 0, 226, 263, Lake, 3},
    // Fishing: the lake at Sei-an
    {0xE01, 4, 0, 2, 0, 6, 58, 66, Bank, 3}, {0xE01, 4, 1, 0, 0, 0, 4, 4, Lake, 3},
    {0xE01, 17, 0, 2, 0, 6, 1270, 1477, Bank, 3}, {0xE01, 17, 3, 0, 0, 0, 182, 208, Lake, 3},
    // Fishing: Agata
    {0xE02, 3, 10, 20, 8, 0, 79, 91, Bank, 3}, {0xE02, 3, 12, 20, 4, 0, 79, 91, Bank, 3},
    {0xE02, 3, 16, 20, 0, 4, 102, 117, Bank, 3}, {0xE02, 3, 21, 20, 0, 4, 279, 301, Bank, 3},
    {0xE02, 10, 0, 14, 0, 0, 85, 100, Lake, 3}, {0xE02, 10, 5, 14, 0, 0, 87, 101, Lake, 3},
    {0xE02, 10, 6, 14, 10, 0, 76, 87, Lake, 3},
    // Fishing: Kamui
    {0xE03, 3, 0, 5, 0, 5, 80, 89, Bank, 3}, {0xE03, 3, 3, 21, 0, 0, 305, 335, Lake, 3},
    // Fishing: North Ryoshima
    {0xE04, 1, 12, 13, 1, 5, 2925, 3252, Bank, 3}, {0xE04, 1, 13, 13, 6, 0, 476, 569, Bank, 3},
    // Shinshu Field
    {0xF02, 13, 5, 24, 0, 4, 151, 171, Bank, 3}, {0xF02, 13, 6, 24, 0, 4, 32, 35, Bank, 3},
    {0xF02, 13, 7, 24, 0, 4, 340, 385, Bank, 3}, {0xF02, 13, 8, 24, 0, 4, 200, 219, Bank, 3},
    {0xF02, 13, 9, 24, 0, 4, 168, 171, Bank, 3}, {0xF02, 13, 10, 24, 0, 4, 220, 239, Bank, 3},
    {0xF02, 13, 11, 24, 0, 4, 208, 227, Bank, 3}, {0xF02, 13, 12, 24, 0, 4, 96, 107, Bank, 3},
    {0xF02, 13, 13, 24, 0, 4, 158, 182, Bank, 3}, {0xF02, 13, 14, 17, 0, 0, 570, 632, Lake, 3},
    // Agata Forest
    {0xF04, 15, 0, 22, 0, 0, 131, 152, Lake, 3}, {0xF04, 15, 5, 22, 0, 0, 87, 101, Lake, 3},
    {0xF04, 15, 6, 22, 10, 0, 80, 92, Lake, 3},
    // Taka Pass
    {0xF08, 9, 0, 15, 0, 0, 76, 82, Lake, 3}, {0xF08, 9, 1, 15, 0, 0, 98, 109, Lake, 3},
    {0xF08, 12, 0, 15, 2, 5, 176, 197, Bank, 15}, {0xF08, 12, 1, 15, 2, 5, 134, 146, Bank, 15},
    {0xF08, 30, 0, 15, 0, 0, 25, 29, Lake, 3},
    // Ryoshima Coast
    {0xF0A, 5, 5, 33, 0, 4, 146, 173, Bank, 3}, {0xF0A, 5, 6, 33, 0, 4, 28, 32, Bank, 3},
    {0xF0A, 5, 7, 33, 0, 4, 216, 231, Bank, 3}, {0xF0A, 5, 8, 33, 0, 4, 146, 173, Bank, 3},
    {0xF0A, 5, 9, 33, 0, 4, 386, 425, Bank, 3}, {0xF0A, 5, 10, 33, 0, 4, 346, 386, Bank, 3},
    {0xF0A, 5, 11, 33, 0, 4, 102, 112, Bank, 3}, {0xF0A, 5, 12, 33, 0, 4, 130, 142, Bank, 3},
    {0xF0A, 5, 14, 33, 0, 4, 128, 141, Bank, 3}, {0xF0A, 5, 15, 33, 0, 4, 364, 386, Bank, 3},
    {0xF0A, 5, 16, 33, 0, 4, 258, 278, Bank, 3}, {0xF0A, 5, 17, 33, 0, 4, 82, 90, Bank, 3},
    {0xF0A, 6, 1, 38, 0, 0, 161, 201, Lake, 3}, {0xF0A, 6, 2, 18, 0, 0, 110, 126, Lake, 3},
    {0xF0A, 6, 3, 18, 0, 0, 148, 171, Lake, 3}, {0xF0A, 6, 5, 18, 0, 0, 223, 247, Lake, 3},
    {0xF0A, 17, 0, 18, 0, 0, 38, 44, Lake, 3}, {0xF0A, 17, 1, 38, 0, 0, 69, 81, Lake, 3},
    {0xF0A, 17, 2, 38, 0, 0, 402, 442, Lake, 3}, {0xF0A, 34, 1, 38, 0, 0, 107, 123, Lake, 3},
    // North Ryoshima Coast
    {0xF0C, 3, 7, 24, 1, 5, 226, 245, Bank, 3}, {0xF0C, 3, 16, 24, 1, 4, 110, 122, Bank, 3},
    {0xF0C, 3, 17, 23, 0, 0, 34, 40, Lake, 3}, {0xF0C, 3, 18, 24, 1, 5, 2657, 2973, Bank, 3},
    {0xF0C, 3, 19, 24, 6, 0, 358, 392, Bank, 3},
    // Kamui
    {0xF12, 3, 0, 16, 0, 5, 80, 89, Bank, 3}, {0xF12, 3, 3, 49, 0, 0, 115, 138, Lake, 15},
    // Shinshu Field, past
    {0xF20, 9, 0, 11, 0, 0, 53, 61, Lake, 3},
};

constexpr bool sorted() {
    for (size_t i = 1; i < std::size(kSurfaces); ++i)
        if (kSurfaces[i - 1].key() >= kSurfaces[i].key()) return false;
    return true;
}
static_assert(sorted());
}  // namespace detail

constexpr const Surface* find(int area, int group, int row) {
    if ((area & ~0xFFFF) || ((group | row) & ~0xFF)) return nullptr;
    const uint32_t key = uint32_t(area) << 16 | uint32_t(group) << 8 | uint32_t(row);
    size_t low = 0, high = std::size(detail::kSurfaces);
    while (low < high) {
        const size_t middle = (low + high) / 2;
        if (detail::kSurfaces[middle].key() < key) low = middle + 1;
        else high = middle;
    }
    return low < std::size(detail::kSurfaces) && detail::kSurfaces[low].key() == key ? &detail::kSurfaces[low] : nullptr;
}

// The place alone is not enough: a changed file or a reused number must not
// match. Check the texture, the scroll and both mesh sizes as well.
constexpr bool same(const Surface& s, int texture, int u, int v, uint32_t vertices, uint32_t indices) {
    return s.texture == texture && s.u == u && s.v == v && s.vertices == vertices && s.indices == indices;
}

constexpr Layer identify(int area, int group, int row, int texture, int u, int v,
                         uint32_t vertices, uint32_t indices) {
    const auto* s = find(area, group, row);
    return s && same(*s, texture, u, v, vertices, indices) ? s->layer : Layer::None;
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
