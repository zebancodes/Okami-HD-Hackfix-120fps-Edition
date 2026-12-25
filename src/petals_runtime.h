#pragma once

#include "petals_detail.h"
#include "water_detail.h"

// DriftingPetals in the game. The area's setup looks up its table of effects and
// keeps the address. We put the address of our longer copy there, so the game
// starts, fades, hides and stops the extra effect like its own. The table in the
// area's file is only read.
namespace petals {

using petals_detail::State;
using water::read;

static const uint32_t kTable = 0x838, kActive = 0x85C;      // in g_EspSys (main+799B50)
static const uint32_t kSaveData = 0xB205C0, kFlags = 0x35C;  // the save in use and its flags
static const uint32_t kGroups = 0xA0, kBloom = 0xAC;         // in the area's save record
static const uint32_t kAreaFlags = 0xB6B2C4;
static const uint32_t kCameraEye = 0xB66380;

static std::atomic<bool> installed{false}, enabled{true};

alignas(16) static uint8_t table[petals_detail::kRoom];
static const petals_detail::Area* place = nullptr;  // set while the game uses our table
static uint32_t flagsAt = 0;
static bool drifting = false;

// Scene control reads these from the watcher.
static std::atomic<int> area{0}, state{-1}, stock{0}, running{0}, starts{0};

// How much of the area's file can be read from here on.
static uint64_t readable(const uint8_t* p) {
    MEMORY_BASIC_INFORMATION info;
    if (!p || VirtualQuery(p, &info, sizeof(info)) != sizeof(info) || info.State != MEM_COMMIT || !info.Protect ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
    return static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize - p;
}

// Once for each area, after its file is loaded. The game has just stopped every
// effect, so nothing uses the last area's copy any more.
static void setupArea(uint8_t* effects) {
    reinterpret_cast<void (*)(uint8_t*)>(g_eng.main + 0x198000)(effects);
    place = nullptr;
    drifting = false;
    if (!installed) return;
    const auto id = read<uint16_t>(g_eng.main + kPopAreaIdRva);
    area = id;
    state = -1;
    stock = running = starts = 0;
    const auto* found = petals_detail::find(id);
    if (!found) return;
    using petals_detail::Built;
    const auto* original = read<const uint8_t*>(effects + kTable);
    uint32_t used = 0;
    const auto built = petals_detail::build(*found, original, readable(original), table, sizeof(table), flagsAt, used);
    if (built != Built::Yes) {
        logf("drifting petals: area %03X, %s, nothing added", id,
             built == Built::Taken ? "number 29 is in use" : built == Built::Full ? "too many effects" : "unexpected effects");
        return;
    }
    const auto* ours = table;
    memcpy(effects + kTable, &ours, sizeof(ours));
    place = found;
    stock = int(read<uint32_t>(table + 0x24)) - 1;
    logf("drifting petals: area %03X, %s after its own %d effects, %u bytes", id,
         found->kind == petals_detail::Petals ? "petals" : "leaves", stock.load(), used);
}

// Every tick, before the game decides which of the area's effects run.
static void updateAmbient(uint8_t* effects) {
    const auto update = reinterpret_cast<void (*)(uint8_t*)>(g_eng.main + 0x198F40);
    if (!place) {
        update(effects);
        return;
    }
    const auto* m = g_eng.main;
    const auto* save = read<const uint8_t*>(m + kSaveData);
    const auto* record = read<const uint8_t*>(m + kPopAreaSaveMgrRva);
    const petals_detail::World world{save ? save + kFlags : nullptr, record ? read<uint32_t>(record + kBloom) : 0,
                                     record ? read<uint32_t>(record + kGroups) : 0, read<uint32_t>(m + kAreaFlags),
                                     read<float>(m + kCameraEye), read<float>(m + kCameraEye + 8)};
    const auto now = petals_detail::judge(*place, world, drifting);
    drifting = now == State::Drifting;
    petals_detail::store(table + flagsAt, drifting && enabled ? petals_detail::kRestored : petals_detail::kNever);
    update(effects);
    const int runs = read<uint32_t>(effects + kActive) >> petals_detail::kId & 1;
    if (runs && !running) ++starts;
    running = runs;
    state = int(now);
}

static bool layout(const uint8_t* m) {
    return !memcmp(m + 0x4946C2, "\x48\x8D\x0D\x87\x54\x30\x00", 7) &&  // g_EspSys
           !memcmp(m + 0x18E1B8, "\x48\x8D\x0D\x91\xB9\x60\x00", 7) &&
           !memcmp(m + 0x198000, "\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57", 11) &&
           !memcmp(m + 0x198340, "\x48\x89\x87\x38\x08\x00\x00", 7) &&  // kTable
           !memcmp(m + 0x198F40, "\x48\x89\x5C\x24\x18\x55\x56\x57", 8) &&
           !memcmp(m + 0x198F9F, "\x48\x8D\x15\xDA\xD3\x9C\x00", 7) &&      // kCameraEye
           !memcmp(m + 0x1990B0, "\x48\x8B\x05\x09\x75\x98\x00", 7) &&      // kSaveData
           !memcmp(m + 0x1990BE, "\x42\x85\x94\x80\x5C\x03\x00\x00", 8) &&  // kFlags
           !memcmp(m + 0x199124, "\x48\x8B\x8B\x38\x08\x00\x00", 7) && !memcmp(m + 0x199134, "\x8B\x71\x10", 3) &&
           !memcmp(m + 0x199169, "\x48\x8D\x0D\x50\x90\x99\x00", 7) &&  // kPopAreaSaveMgrRva
           !memcmp(m + 0x1991F7, "\xF6\x44\x32\x24\x04", 5) &&          // kRestored
           !memcmp(m + 0x199203, "\xF6\x44\x32\x24\x08", 5) &&
           !memcmp(m + 0x1992FC, "\x8B\x82\x5C\x08\x00\x00", 6) &&  // kActive
           !memcmp(m + 0x19C184, "\x4C\x8B\x81\x38\x08\x00\x00", 7) &&
           !memcmp(m + 0x19C19A, "\x45\x8B\x48\x10", 4) && !memcmp(m + 0x19C1A7, "\x41\x8B\x58\x14", 4) &&
           !memcmp(m + 0x437770, "\x48\x8B\x01\x0F\xB6\x80\xA0\x00\x00\x00\x24\x01", 12) &&  // kWholeArea
           !memcmp(m + 0x437887, "\x44\x85\x84\x90\xAC\x00\x00\x00", 8) &&                  // kBloom
           !memcmp(m + 0x4378A0, "\x48\x8B\x01\x83\xC2\x0F\x8B\xCA\x41\xB8\x00\x00\x00\x80", 14) &&  // group()
           !memcmp(m + 0x4378B8, "\x44\x85\x84\x90\xA0\x00\x00\x00", 8) &&                          // kGroups
           !memcmp(m + 0x494784, "\x80\x3D\xB6\x6A\x6D\x00\x0F", 7) &&      // kPopAreaIdRva
           !memcmp(m + 0x597830, "\x8B\x15\x8E\x3A\x5D\x00\x8B\xCA\x0F\xBA\xE9\x1E", 12);  // kAreaFlags, bit 30
}

// state is what the conditions say. running is whether the game runs the effect. It
// does not in some battles, outside our region or after "off".
static void command(const char* arg, char* out, size_t size) {
    if (!strcmp(arg, "on") || !strcmp(arg, "off")) {
        enabled = !strcmp(arg, "on");
    } else if (!strcmp(arg, "reset")) {
        enabled = true;
        starts = 0;
    } else if (*arg) {
        snprintf(out, size, "error petals: on, off, reset or no argument for status");
        return;
    }
    static const char* const names[] = {"none", "drifting", "story", "trees", "inside", "away"};
    const auto* found = petals_detail::find(uint16_t(area));
    snprintf(out, size, "ok petals %s installed %d area %03X %s state %s running %d starts %d after %d of its own",
             enabled ? "on" : "off", int(installed), area.load(),
             !found ? "stock" : found->kind == petals_detail::Petals ? "petals" : "leaves", names[state + 1],
             running.load(), starts.load(), stock.load());
}

}  // namespace petals
