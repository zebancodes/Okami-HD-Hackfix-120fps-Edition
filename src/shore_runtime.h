#pragma once

#include "shore_curves.h"

// SmoothShores in the game. When a piece of scenery is made from a wave strip,
// it gets a rounded copy of the strip's mesh file. Many readers use the file for
// as long as the piece exists, and Part_Release reads it once more. So a copy
// stays until the next area's part heap is made (main+494EAA): that call first
// releases every part of the last area, and no part is left to hold a copy.
namespace shore {

using shore_curves::detail::read;

static std::atomic<bool> installed{false}, enabled{true};

// The copies, one after the other, each behind a Copy. Reserved once and never
// given back: a mod may still look at the pages, and nothing is freed at quit.
static uint8_t* room = nullptr;
static uint32_t used = 0;

struct Copy {
    const uint8_t* file;       // the game's
    uint32_t points, indices;  // its counts
};
constexpr uint32_t kHead = 64;
static_assert(sizeof(Copy) <= kHead);

// The game's files seen in this area and what they became, null for a strip
// that stays as it is. Pieces that share a file or come back share the copy.
struct Seen {
    const uint8_t *file, *mesh;
};
static Seen seen[512];
static int seenCount = 0;

// Written on the frame thread. Scene control reads them from the watcher.
static std::atomic<int> pieces{0}, strips{0}, same{0}, before{0}, after{0}, full{0}, area{0};
static std::atomic<uint32_t> bytes{0};
static int logged = 0;    // strips the area's line counted
static double micros = 0;

// The copy that `mesh` is, or null for a file of the game's.
static const Copy* copyOf(const uint8_t* mesh) {
    if (!room || mesh < room + kHead || mesh >= room + used) return nullptr;
    return reinterpret_cast<const Copy*>(mesh - kHead);
}

static const uint8_t* roundedCopy(const uint8_t* file) {
    static shore_curves::Refiner refiner;
    for (int i = 0; i < seenCount; ++i) {
        if (seen[i].file == file) return seen[i].mesh;
    }
    if (seenCount == int(std::size(seen)) || used + kHead >= shore_curves::kRoom) {
        ++full;
        return nullptr;
    }
    LARGE_INTEGER start, end, rate;
    QueryPerformanceCounter(&start);
    shore_curves::Result result;
    uint8_t* mesh = room + used + kHead;
    const uint32_t left = shore_curves::kRoom - used - kHead;
    if (refiner.refine(file, mesh, left, result)) {
        const Copy head{file, uint32_t(result.before), uint32_t(refiner.indicesBefore())};
        memcpy(mesh - kHead, &head, sizeof(head));
        used += (kHead + shore_curves::Refiner::bytes(result.after) + 63) & ~63u;
        bytes = used;
        ++strips;
        before += result.before;
        after += result.after;
    } else {
        mesh = nullptr;
        ++(result.cut ? full : same);  // no room, or nothing to round
    }
    seen[seenCount++] = {file, mesh};
    QueryPerformanceCounter(&end);
    QueryPerformanceFrequency(&rate);
    micros += double(end.QuadPart - start.QuadPart) * 1e6 / double(rate.QuadPart);
    return mesh;
}

// The two calls that make scenery from an area's file. They pass no texture
// pack, and the stubs below put the piece's record there.
static uintptr_t setupPart(uint8_t* part, const uint8_t* file, const uint8_t* record, uint32_t flags,
                           bool a5, void* box, void* a7) {
    using Setup = uintptr_t (*)(uint8_t*, const uint8_t*, const void*, uint32_t, bool, void*, void*);
    const uint8_t* mesh = nullptr;
    if (installed && enabled && file && record &&
        shore_curves::isStrip(read<uint16_t>(g_eng.main + kPopAreaIdRva), record, file)) {
        mesh = roundedCopy(file);
        if (mesh) ++pieces;
    }
    return reinterpret_cast<Setup>(g_eng.main + 0x3DE890)(part, mesh ? mesh : file, nullptr, flags, a5, box, a7);
}

// The next area's heap for parts. The call releases every part there is.
static uintptr_t createParts(int count) {
    const auto result = reinterpret_cast<uintptr_t (*)(int)>(g_eng.main + 0x3DF0C0)(count);
    if (!installed) return result;
    // Field areas make some pieces when the player comes near.
    if (strips > logged)
        logf("smooth shores: area %03X, %d more strips refined later, %d -> %d points in all, %u KB",
             area.load(), strips - logged, before.load(), after.load(), (used + 1023) >> 10);
    used = 0;
    seenCount = logged = 0;
    micros = 0;
    pieces = strips = same = before = after = full = 0;
    bytes = 0;
    area = read<uint16_t>(g_eng.main + kPopAreaIdRva);
    return result;
}

static uintptr_t createScenery() {
    const auto result = reinterpret_cast<uintptr_t (*)()>(g_eng.main + 0x3761F0)();
    if (!installed) return result;
    logged = strips;
    logf("smooth shores: area %03X, %d strips refined, %d -> %d points, %d left as they are, %u KB, %.1f ms%s",
         area.load(), strips.load(), before.load(), after.load(), same.load(), (used + 1023) >> 10,
         micros * .001, full ? ", no room for some" : "");
    return result;
}

static bool layout(const uint8_t* m) {
    return !memcmp(m + 0x494EA7, "\x0F\xBF\xCB", 3) &&
           !memcmp(m + 0x3DF0C0, "\x48\x89\x5C\x24\x10\x56\x48\x83\xEC\x30", 10) &&
           !memcmp(m + 0x3DF100, "\x48\x8B\xCB\x48\x8B\xF8\xE8\x25\xD3\xFF\xFF", 11) &&  // releases the parts
           !memcmp(m + 0x494784, "\x80\x3D\xB6\x6A\x6D\x00\x0F", 7) &&                   // kPopAreaIdRva
           !memcmp(m + 0x3761F0, "\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10", 10) &&
           // No texture pack, the file in rbp and the record in rdi or rsi.
           !memcmp(m + 0x376721, "\x41\xB9\x00\x30\x00\x01\x45\x33\xC0\x48\x8B\xD5\x48\x8B\xCB", 15) &&
           !memcmp(m + 0x376754, "\x48\x89\xBE\xD8\x0E\x00\x00", 7) &&
           !memcmp(m + 0x37E605, "\x41\xB9\x00\x30\x00\x01\x45\x33\xC0\x48\x8B\xD5\x48\x8B\xCB", 15) &&
           !memcmp(m + 0x37E638, "\x48\x89\xB7\xD8\x0E\x00\x00", 7) &&
           !memcmp(m + 0x3DE890, "\x48\x89\x5C\x24\x10\x48\x89\x6C\x24\x18", 10) &&
           !memcmp(m + 0x3DE8A4, "\x49\x8B\xD8\x44\x89\x49\x70", 7);
}

// mov r8, rdi or rsi, then on to setupPart. 32 bytes each.
static void writeStub(uint8_t* at, bool fromRsi) {
    const auto target = &setupPart;
    memcpy(at, fromRsi ? "\x4C\x8B\xC6" : "\x4C\x8B\xC7", 3);
    memcpy(at + 3, "\xFF\x25\x00\x00\x00\x00", 6);
    memcpy(at + 9, &target, sizeof(target));
}

static bool reserve() {
    if (!room)
        room = static_cast<uint8_t*>(VirtualAlloc(nullptr, shore_curves::kRoom, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    return room != nullptr;
}

static void command(const char* arg, char* out, size_t size) {
    if (!strcmp(arg, "on") || !strcmp(arg, "off")) {
        enabled = !strcmp(arg, "on");  // for the pieces made from now on
    } else if (*arg) {
        snprintf(out, size, "error shores: on, off or no argument for status");
        return;
    }
    snprintf(out, size, "ok shores %s installed %d area %03X strips %d pieces %d points %d to %d as they were %d "
             "no room %d KB %u",
             enabled ? "on" : "off", int(installed), area.load(), strips.load(), pieces.load(), before.load(),
             after.load(), same.load(), full.load(), (bytes + 1023) >> 10);
}

}  // namespace shore
