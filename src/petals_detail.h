#pragma once

#include <cstdint>
#include <cstring>
#include <iterator>

// DriftingPetals: cherry petals and leaves in seven areas that ship without them.
// The game has both as effects of single areas, a few pieces that drift around the
// camera. An area lists its effects in a table in its file. This builds a copy of
// that table with one more effect at its end.
namespace petals_detail {

enum Kind : uint8_t { Petals, Leaves };

// The groups of an area that the player restores one at a time, 1 to 14. The game
// numbers them from bit 15 down (main+4378A0). The last bit is the whole area.
constexpr uint32_t group(uint32_t n) { return 0x10000u >> n; }
constexpr uint32_t kWholeArea = 1;

// Trees, from above. The camera has to be within the radius. Until all of its groups
// are restored a grove has cursed ground, and trees that the game hides, so nothing
// drifts in it, not even where it overlaps another one.
struct Grove {
    float x, z, radius;
    uint32_t groups;
};

struct Area {
    uint16_t id;
    Kind kind;
    uint8_t copies;        // pieces around the camera, as in the game's own areas
    int8_t region;         // one of the area's own camera regions, or -1
    uint32_t from, until;  // nothing between these two save flags. from = 0: from the start
    uint32_t trees;        // cherry trees that must all bloom, the first in the top bit
    uint32_t inside;       // the area's own flag for being in a cave
    Grove groves[7];       // the first without a radius: everywhere but in the others
};

// All of them also wait until their area is restored.
constexpr Area kAreas[] = {
    // City Checkpoint, under the trees at both ends of the bridge. The 23 in the west
    // belong to groups 7 and 8, the 16 in the east to none
    {0x105, Leaves, 5, -1, 0, 0, 0, 0,
     {{-3700, -50, 1900, group(1) | group(2) | group(4) | group(5) | group(7) | group(8)}, {150, 100, 1500, 0}}},
    // Kusa Village, but not at the cursed patch that outlasts the rest
    {0x108, Leaves, 7, -1, 0, 0, 0, 0, {{}, {334, 1133, 1000, group(1)}}},
    // Sei-an, aristocratic quarter: its 16 trees outdoors, and not in the later fog.
    // Six are in group 2, which the game restores together with the whole area
    {0x200, Petals, 11, -1, 0x210007, 0x4D0031, 0xFFFA9000, 0, {}},
    // Kamiki, past: all 15 trees, and after the delivery there. Its end sets the flag
    // and brings the normal music back
    {0x302, Petals, 11, -1, 0, 0x300005, 0xFFFE0000, 0x40000000, {}},
    // Agata Forest, outside the cave. Four of its 38 trees are in groups 2 and 3
    {0xF04, Leaves, 7, 1, 0, 0, 0, 0,
     {{}, {-2374, 2634, 1000, group(1)}, {7, 5998, 1000, group(2)}, {111, 7277, 1000, group(3)}}},
    // Ryoshima Coast, near its pines, and not under the later dark sky
    {0xF0A, Leaves, 5, -1, 0x210007, 0x4D0031, 0, 0,
     {{-2920, 3590, 1100, 0}, {-1850, 250, 1500, group(4)}, {-1200, 2350, 1500, group(1) | group(2) | group(3)},
      {920, 1200, 1000, 0}, {3450, 1750, 1400, 0}}},
    // North Ryoshima Coast, the same. No tree is in a group
    {0xF0C, Leaves, 5, -1, 0x210007, 0x280001, 0, 0,
     {{-6775, -7075, 1000, 0}, {-700, -3400, 1500, 0}, {1100, -2300, 1700, 0}, {550, -5430, 1000, 0},
      {2600, -4300, 2000, 0}, {6810, -13570, 1000, 0}, {10160, -9790, 1000, 0}}},
};

inline const Area* find(uint16_t id) {
    for (const auto& a : kAreas) {
        if (a.id == id) return &a;
    }
    return nullptr;
}

// The effect's own words. The rest of its 0x2F0 bytes are zero.
struct Word {
    uint16_t at;
    uint32_t value;
};
// Kamiki's petals
constexpr Word kPetals[] = {
    {0x000, 0x1EFE8010}, {0x004, 0x04A30800}, {0x008, 0x3F800000}, {0x00C, 0x0000001E}, {0x010, 0x3F000000},
    {0x014, 0x3F000000}, {0x018, 0x3F4CCCCD}, {0x01C, 0x3F99999A}, {0x020, 0x3E4CCCCD}, {0x024, 0x3E4CCCCD},
    {0x030, 0x3F800000}, {0x034, 0x3F800000}, {0x060, 0x00000004}, {0x098, 0xBF800000}, {0x09C, 0x40000000},
    {0x0A0, 0x3F800000}, {0x0A4, 0x3F800000}, {0x0A8, 0x3ECCCCCD}, {0x0AC, 0x3F800000}, {0x0BC, 0x00FF0201},
    {0x0C0, 0x000A0000}, {0x0CC, 0x3F800000}, {0x0D0, 0x3F800000}, {0x0D4, 0x3F4CCCCD}, {0x0D8, 0x3F800000},
    {0x0DC, 0x3F800000}, {0x0E8, 0x3F800000}, {0x0EC, 0x3F800000}, {0x0F0, 0x3F800000}, {0x0F4, 0x3E99999A},
    {0x0F8, 0x3F800000}, {0x0FC, 0x3F800000}, {0x100, 0x3F800000}, {0x104, 0x3F333333}, {0x108, 0x3F800000},
    {0x10C, 0x3F800000}, {0x110, 0x3F800000}, {0x114, 0x3F800000}, {0x118, 0x3F800000}, {0x11C, 0x3F800000},
    {0x120, 0x3F800000}, {0x128, 0xFF000000}, {0x12C, 0xFF1C0404}, {0x130, 0x16000001}, {0x134, 0x0000321E},
    {0x140, 0x3E99999A}, {0x18C, 0x0000000A}, {0x19C, 0xFFFFFFFF}, {0x1A0, 0x0000001E}, {0x1C0, 0x3F800000},
    {0x1E0, 0x3F800000}, {0x1F0, 0x3F800000}, {0x1F4, 0x3F800000}, {0x1F8, 0x3F800000}, {0x1FC, 0x3F800000},
    {0x210, 0x3F800000}, {0x220, 0x3F800000}, {0x224, 0x3F800000}, {0x228, 0x3F800000}, {0x22C, 0x3F800000},
    {0x240, 0x3F800000}, {0x28C, 0x01000000}, {0x290, 0x00010102}, {0x2A4, 0x41000000}, {0x2A8, 0x40C00000},
    {0x2AC, 0x41000000}, {0x2B0, 0x00040208}, {0x2B8, 0x00140264}, {0x2BC, 0x3F800000},
};
// What Shinshu Field's leaves have instead. Theirs also lack bit 11 of the word
// at +4. It hides the effect while the player is indoors, so ours keep it.
constexpr Word kLeaves[] = {{0x09C, 0x3F800000}, {0x0E0, 0x3F800000}, {0x12C, 0xFF110404}};
constexpr uint32_t kCopies = 0x18C;  // one less than the pieces

constexpr uint32_t kRecordHead = 0x10, kRecordSize = 0x2F0;

template <typename T>
inline T load(const uint8_t* p) {
    T x;
    std::memcpy(&x, p, sizeof(x));
    return x;
}
inline void store(uint8_t* p, uint32_t x) { std::memcpy(p, &x, sizeof(x)); }

inline void writeEffect(const Area& area, uint8_t* out) {
    std::memset(out, 0, kRecordSize);
    for (const auto& w : kPetals) store(out + w.at, w.value);
    if (area.kind == Leaves) {
        for (const auto& w : kLeaves) store(out + w.at, w.value);
    }
    store(out + kCopies, area.copies - 1u);
}

// The table: 'SSD', then at +10 and +14 where its two lists start. A list has its
// magic at +10, a count at +14 and offsets from +20 on, counted from there. 'IDD'
// lists {u16 id, s16 region, u32 flags}. 'SST' lists the effects in the same order,
// each 'EST', a count at +4 and that many records of 0x2F0 bytes at +10.
constexpr uint32_t kSSD = 0x00445353, kIDD = 0x00444449, kSST = 0x00545353, kEST = 0x00545345;
constexpr uint32_t kListHead = 0x20;

// The flags: the game stops an effect with bit 2 until the area is restored, and
// one with bit 3 after that. Both stop it for good.
constexpr uint32_t kRestored = 4, kNever = 12;

// The game keeps one bit for each effect's number. The areas' own tables use 0 to
// 24 and 30, and nothing in these seven areas switches 29.
constexpr uint32_t kId = 29, kMost = 31;

constexpr uint32_t kRoom = 0x8000;  // the largest of the seven takes 0x5730

struct List {
    uint64_t base = 0;  // what its offsets count from
    uint32_t count = 0;
};

inline bool openList(const uint8_t* table, uint64_t size, uint32_t at, uint32_t magic, List& out) {
    if ((at & 3) || uint64_t(at) + kListHead > size || load<uint32_t>(table + at + 0x10) != magic) return false;
    out.base = uint64_t(at) + kListHead;
    out.count = load<uint32_t>(table + at + 0x14);
    return out.count <= kMost && out.base + 4ull * out.count <= size;
}

inline uint64_t item(const uint8_t* table, const List& list, uint32_t i) {
    return list.base + load<uint32_t>(table + list.base + 4ull * i);
}

// The size of the effect at `at`, or 0 if it does not fit into the table.
inline uint32_t effectSize(const uint8_t* table, uint64_t size, uint64_t at) {
    if ((at & 15) || at + kRecordHead > size || load<uint32_t>(table + at) != kEST) return 0;
    const auto count = load<uint32_t>(table + at + 4);
    const uint64_t bytes = kRecordHead + uint64_t(count) * kRecordSize;
    return count <= 64 && at + bytes <= size ? uint32_t(bytes) : 0;
}

enum class Built : uint8_t { Yes, Damaged, Taken, Full };

// Copies the area's table to `out` with our effect after its last. stock may be
// null, for an area without a table, and holds `size` readable bytes. flagsAt is
// where our effect's flags are; they start as kNever. Unless the result is Yes,
// out is not a table.
inline Built build(const Area& area, const uint8_t* stock, uint64_t size, uint8_t* out, uint32_t room,
                   uint32_t& flagsAt, uint32_t& used) {
    List ids, effects;
    if (stock) {
        if (size < kListHead || load<uint32_t>(stock) != kSSD ||
            !openList(stock, size, load<uint32_t>(stock + 0x10), kIDD, ids) ||
            !openList(stock, size, load<uint32_t>(stock + 0x14), kSST, effects) || effects.count < ids.count)
            return Built::Damaged;
    }
    const uint32_t n = ids.count;
    uint32_t sizes[kMost], total = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const auto entry = item(stock, ids, i);
        if (entry + 8 > size) return Built::Damaged;
        if ((load<uint16_t>(stock + entry) & 31) == kId) return Built::Taken;
        sizes[i] = effectSize(stock, size, item(stock, effects, i));
        if (!sizes[i]) return Built::Damaged;
        total += sizes[i];  // 31 * 0xBC10 at most
    }

    // Laid out as the game's own: the second list's head overlaps the last entry.
    const auto align = [](uint32_t x) { return (x + 15) & ~15u; };
    const uint32_t idsAt = 0x10, idsBase = idsAt + kListHead, entries = align(idsBase + 4 * (n + 1));
    const uint32_t effectsAt = entries + 16 * n, effectsBase = effectsAt + kListHead;
    uint32_t at = align(effectsBase + 4 * (n + 1));
    used = at + total + kRecordHead + kRecordSize;
    if (used > room) return Built::Full;
    std::memset(out, 0, at);
    store(out, kSSD);
    store(out + 4, 2);
    store(out + 0x10, idsAt);
    store(out + 0x14, effectsAt);
    store(out + idsAt + 0x10, kIDD);
    store(out + idsAt + 0x14, n + 1);
    store(out + effectsAt + 0x10, kSST);
    store(out + effectsAt + 0x14, n + 1);
    for (uint32_t i = 0; i <= n; ++i) {
        const uint32_t entry = entries + 16 * i;
        store(out + idsBase + 4 * i, entry - idsBase);
        store(out + effectsBase + 4 * i, at - effectsBase);
        if (i < n) {
            std::memcpy(out + entry, stock + item(stock, ids, i), 8);
            std::memcpy(out + at, stock + item(stock, effects, i), sizes[i]);
            at += sizes[i];
        } else {
            store(out + entry, kId | uint32_t(uint16_t(area.region)) << 16);
            store(out + entry + 4, kNever);
            flagsAt = entry + 4;
            std::memset(out + at, 0, kRecordHead);
            store(out + at, kEST);
            store(out + at + 4, 1);
            writeEffect(area, out + at + kRecordHead);
        }
    }
    return Built::Yes;
}

// What decides each tick, all of it the game's.
struct World {
    const uint8_t* flags;  // the save's flags, 256 bits for each bank, or null
    uint32_t trees;        // the cherry trees in bloom in this area
    uint32_t groups;       // the groups restored in this area
    uint32_t area;         // the area's own flags
    float x, z;            // the camera
};

inline bool isSet(const uint8_t* flags, uint32_t id) {
    const uint32_t bit = id & 0xFFFF;
    return load<uint32_t>(flags + 4 * ((id >> 16) * 8 + bit / 32)) & 0x80000000u >> bit % 32;
}

enum class State : uint8_t { Drifting, Story, Trees, Inside, Away };

// Whether the conditions are met. Story is anything the player has yet to do, such
// as restoring the area or the grove around the camera. drifting is the last answer.
// It keeps the effect from switching back and forth at the edge of a grove.
inline State judge(const Area& a, const World& w, bool drifting) {
    if (!w.flags || !(w.groups & kWholeArea)) return State::Story;
    if (a.until && (!a.from || isSet(w.flags, a.from)) && !isSet(w.flags, a.until)) return State::Story;
    if ((w.trees & a.trees) != a.trees) return State::Trees;
    if (w.area & a.inside) return State::Inside;
    State state = a.groves[0].radius ? State::Away : State::Drifting;
    for (const auto& g : a.groves) {
        const bool cursed = g.groups & ~w.groups;
        const float x = w.x - g.x, z = w.z - g.z, reach = g.radius + (drifting != cursed ? 250.f : 0.f);
        if (!g.radius || !(x * x + z * z <= reach * reach)) continue;
        if (cursed) return State::Story;
        state = State::Drifting;
    }
    return state;
}

}  // namespace petals_detail
