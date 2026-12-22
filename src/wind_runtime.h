#pragma once

#include "water_detail.h"
#include "wind_gusts.h"

// WindGusts in the game. RenderBucket_Loop draws the queued models straight
// from their matrices, on the frame thread, while the game's tasks sleep. The
// plants lean only for that call and get every bit back after it, so the brush,
// hits, collision, culling and drops never see the wind.
namespace wind {

using water::read;

static const uint32_t kFlagsA0 = 0xB6B2A0;  // bit 31: the world stands still, 14: so do its props
static const uint32_t kFlagsB8 = 0xB6B2B8;  // bit 4: the player is down, and the props wait

static std::atomic<bool> installed{false}, enabled{true};
static std::atomic<float> pending{0};  // 30 Hz ticks the world ran since the last draw
static double seconds = 0;             // the wind's clock

// Scene control reads these from the watcher.
static std::atomic<int> plants{0}, leaning{0}, yielding{0}, left{0}, peak100{0}, clock100{0};

// The bytes to put back after the draw.
struct Run {
    float* at;
    int count;
};
static float saved[1 << 17];
static Run runs[1 << 13];
static int savedCount, runCount;

static bool keep(float* at, int count) {
    if (runCount == int(std::size(runs)) || savedCount + count > int(std::size(saved))) return false;
    memcpy(saved + savedCount, at, count * sizeof(float));
    runs[runCount++] = {at, count};
    savedCount += count;
    return true;
}

static void restore() {
    while (runCount) {
        const Run& r = runs[--runCount];
        savedCount -= r.count;
        memcpy(r.at, saved + savedCount, r.count * sizeof(float));
    }
}

// Each plant's share of the wind, carried from one draw to the next. A plant
// not in the last draw is new, and starts with all of the wind or none.
struct Share {
    const uint8_t* plant;
    uint32_t type;
    float weight;
};
static Share shares[2][1 << 12];
static int current;

static Share* shareSlot(Share* table, const uint8_t* plant) {
    uint32_t i = uint32_t(uintptr_t(plant) >> 4) * 2654435761u >> 20;
    for (int n = 0; n < 64; ++n, i = (i + 1) & 0xFFF) {
        if (!table[i].plant || table[i].plant == plant) return &table[i];
    }
    return nullptr;
}

// Standing in its idle state, not touched by the player, and without a matrix
// kept from a touch or a brush technique.
static bool resting(const uint8_t* o) {
    return o[0xE34] == 1 && o[0xE35] == 0 && !(read<uint32_t>(o + 0xD40) & 0x800) &&
           !(read<uint32_t>(o + 0x10EC) & 0x200);
}

static void leanPlants(float step) {
    const auto* m = g_eng.main;
    current ^= 1;
    memset(shares[current], 0, sizeof(shares[current]));
    int found = 0, leaned = 0, yielded = 0, skipped = 0;
    float most = 0;
    // The objects with a type, {begin, end, capacity}. Null outside an area.
    if (const auto* list = read<uint8_t** const*>(m + kPopTypedVecRva)) {
        const auto moment = wind_gusts::momentAt(
            seconds, wind_gusts::areaAmount(read<uint16_t>(m + kPopAreaIdRva)) * .01f * g_cfg.windStrength);
        for (uint8_t** it = list[0]; it != list[1]; ++it) {
            uint8_t* o = *it;
            const auto type = read<uint32_t>(o + 0xE6C);
            const auto* plant = wind_gusts::findPlant(type, read<uintptr_t>(o) - uintptr_t(m));
            if (!plant) continue;
            ++found;
            const bool rest = resting(o);
            float weight = rest;
            const auto* last = shareSlot(shares[current ^ 1], o);
            if (last && last->plant && last->type == type)
                weight = wind_gusts::ease(last->weight, rest, step);
            if (auto* now = shareSlot(shares[current], o)) *now = {o, type, weight};
            if (!rest) ++yielded;
            // Killed or hidden. Off screen still counts, for a mod that casts its shadow.
            if (!weight || (read<uint32_t>(o + 0xD40) & 0x80008002u)) continue;
            auto* world = reinterpret_cast<float*>(o + 0x50);
            const float x = world[12], y = world[13], z = world[14];
            if (!(std::abs(x) < 1e6f && std::abs(y) < 1e6f && std::abs(z) < 1e6f)) continue;
            auto lean = wind_gusts::leanAt(moment, plant->kind, x, z);
            const float share = wind_gusts::smooth(weight);
            lean.x *= share;
            lean.z *= share;
            // A rigid part is drawn from the world matrix, a skinned one from
            // the joints, which already hold the world matrix.
            const int joints = o[0xD76] <= 48 ? o[0xD76] : 0;
            auto* joint = reinterpret_cast<float*>(o + 0x120);
            if (!keep(world + 4, 3) || (joints && !keep(joint, 16 * joints))) {
                ++skipped;
                continue;
            }
            wind_gusts::leanWorld(world, lean);
            for (int i = 0; i < joints; ++i) wind_gusts::leanJoint(joint + 16 * i, y, lean);
            ++leaned;
            most = std::max(most, lean.x * lean.x + lean.z * lean.z);
        }
    }
    plants = found;
    leaning = leaned;
    yielding = yielded;
    left = skipped;
    peak100 = int(std::atan(std::sqrt(most)) * 5729.578f + .5f);
}

static void drawBuckets(void* buckets) {
    const auto draw = reinterpret_cast<void (*)(void*)>(g_eng.main + 0x3E5C90);
    if (!installed) {
        draw(buckets);
        return;
    }
    const float step = pending.exchange(0) / 30;
    seconds += step;
    clock100 = int(std::fmod(seconds, 1e7) * 100);
    runCount = savedCount = 0;
    if (enabled) leanPlants(step);
    draw(buckets);
    restore();
}

// The world's update, from both of its callers. timeScale is this frame's part
// of a 30 Hz tick, and at most one whole tick counts, so a long frame or a load
// cannot make the wind jump.
static void updateObjects() {
    const auto* m = g_eng.main;
    const float step = *g_eng.timeScale;
    if (!(read<uint32_t>(m + kFlagsA0) & 0x80004000u) && !(read<uint32_t>(m + kFlagsB8) & 0x10u) &&
        step > 0) {
        pending = std::min(pending + std::min(step, 1.f), 300.f);
    }
    reinterpret_cast<void (*)()>(g_eng.main + 0x4BA9E0)();
}

static bool layout(const uint8_t* m) {
    return !memcmp(m + 0x4B64C2, "\x48\x8D\x0D\x77\x8D\x51\x00", 7) &&  // the buckets
           !memcmp(m + 0x3E5C90, "\x40\x53\x56\x57\x48\x83\xEC\x30", 8) &&
           !memcmp(m + 0x4BA9E0, "\x40\x53\x48\x83\xEC\x20", 6) &&
           !memcmp(m + 0x4BAA26, "\x8B\x05\x74\x08\x6B\x00\xC1\xE8\x1F", 9) &&  // kFlagsA0
           !memcmp(m + 0x4BAA56, "\xF7\x81\x40\x0D\x00\x00\x00\x80\x00\x80", 10) &&
           !memcmp(m + 0x20BD20, "\x48\x8D\x51\x50", 4) &&              // the world matrix
           !memcmp(m + 0x20C424, "\x0F\xB6\x99\x76\x0D\x00\x00", 7) &&  // the joints
           !memcmp(m + 0x20C43A, "\x48\x8D\x95\x20\x01\x00\x00", 7);
}

static void command(const char* arg, char* out, size_t size) {
    if (!strcmp(arg, "on") || !strcmp(arg, "off")) {
        enabled = !strcmp(arg, "on");
        plants = leaning = yielding = left = peak100 = 0;
    } else if (*arg) {
        snprintf(out, size, "error wind: on, off or no argument for status");
        return;
    }
    snprintf(out, size, "ok wind %s installed %d clock %.2f plants %d leaning %d yielding %d "
             "left out %d peak %.2f strength %d",
             enabled ? "on" : "off", int(installed), clock100 * .01, plants.load(), leaning.load(),
             yielding.load(), left.load(), peak100 * .01, g_cfg.windStrength);
}

}  // namespace wind

// For a mod that draws more plants and wants them to sway with the game's.
// Set size to the bytes that out has room for. Returns the version, or 0 when
// size is too small for the first one; later versions only add fields. Call it
// on the frame thread while a frame is drawn: the clock then stands still.
struct OkamiWind {
    uint32_t size, version;
    double seconds;    // the wind's clock, for wind_gusts::momentAt
    float strength;    // and its amount: WindStrength and the area's share
    uint32_t running;  // 0 = WindGusts is off, and nothing else counts
};
constexpr uint32_t kOkamiWindSize1 = 24;  // the first version's
static_assert(sizeof(OkamiWind) == kOkamiWindSize1);

extern "C" __declspec(dllexport) int OkamiWindState(OkamiWind* out) {
    if (!out || out->size < kOkamiWindSize1) return 0;
    out->version = 1;
    out->seconds = wind::seconds;
    out->running = wind::installed && wind::enabled;
    out->strength = 0;
    if (out->running) {
        const auto area = wind::read<uint16_t>(g_eng.main + kPopAreaIdRva);
        out->strength = wind_gusts::areaAmount(area) * .01f * g_cfg.windStrength;
    }
    return 1;
}
