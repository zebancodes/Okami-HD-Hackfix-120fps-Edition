#pragma once

// Optional engine draws. Each redirects specific calls in the Steam renderer.
// The shared shadow function, stroke points and recognition code stay intact.
#include <atomic>

#include "brush_curve.h"
#include "contact_shadow.h"
#include "grass_detail.h"
#include "petals_runtime.h"
#include "shore_runtime.h"
#include "water_runtime.h"
#include "wind_runtime.h"

namespace graphics {

using contact_shadow::Descriptor;
using brush_curve::Vec;
using Shadow = void (*)(const Descriptor*, const float*, const float*, const float*, float, int, float);
using Strokes = void (*)(int);
using Curve = void (*)(int, float, float, int, float, float);
using Sumi = void (*)(const Vec*, const Vec*, const Vec*, const Vec*, float, float, int, float, float);
using Write = void (*)(int, const int*, const int*, const int*, uint32_t,
                       const uint32_t*, const float*, const float*);

static bool shadowInstalled, brushInstalled, grassInstalled;
static std::atomic<bool> enabled{true};
static std::atomic<uint32_t> resolution{0};

// Scene control reads these from the watcher. Count only during a test session.
static std::atomic<int> shadows{0}, resized{0}, height100{0}, width100{0}, length100{0},
    visible{0}, stockCurves{0}, strips{0}, vertices{0}, lastCount{0};

static void setResolution(int w, int h) {
    resolution = w > 0 && h > 0 && w <= 65535 && h <= 65535 ? (uint32_t(w) << 16) | uint32_t(h) : 0;
}

// Only the ordinary player call at +3ACC1C. Compare the supplied ground
// with the player's matrix translation before BlobShadow_Draw projects it.
static void drawShadow(const Descriptor* desc, const float* matrix, const float* offset,
                       const float* normal, float ground, int depth, float scale) {
    Descriptor copy;
    // pl00+11F4 and pl00+FE0. Reject a different layout before reading +1010.
    if (desc && matrix && normal && uintptr_t(desc) == uintptr_t(normal) + 0x214) {
        uint32_t flags;
        memcpy(&flags, reinterpret_cast<const uint8_t*>(normal) + 0x30, sizeof(flags));
        const bool change = enabled && contact_shadow::resize(*desc, matrix[13], ground, normal,
                                                              flags, &copy);
        if (change) desc = &copy;
        if (g_cfg.sceneControl) {
            ++shadows;
            if (change) ++resized;
            const float h = matrix[13] - ground;
            height100 = h > -10000 && h < 10000 ? int(h * 100) : 0;
            width100 = desc->width > 0 && desc->width <= 128 ? int(desc->width * 100 + .5f) : 0;
            length100 = desc->length > 0 && desc->length <= 128 ? int(desc->length * 100 + .5f) : 0;
        }
    }
    reinterpret_cast<Shadow>(g_eng.main + 0x3E7E70)(desc, matrix, offset, normal, ground, depth, scale);
}

// Only the call from interactive drawing at +16FEAF opens a scope. In
// particular the recognition pass at +1747C5 also passes mode 0. It must
// still run the stock spline into bucket 0. The other caller is a replay.
struct View { float sx, sy; };
struct Stroke {
    brush_curve::Strip strip;
    float alpha0, alpha1;
};
static thread_local View view{};
static thread_local const Stroke* pending = nullptr;

static bool interactive() {
    const auto* b = g_eng.main + kBrushRva;
    return *reinterpret_cast<const uint32_t*>(b + kBrushStateOff) == 2 &&
           !*reinterpret_cast<const uint32_t*>(b + kBrushRequestOff) &&
           !*reinterpret_cast<const uint32_t*>(b + 0xCCC) &&  // readback
           !*reinterpret_cast<const uint32_t*>(b + 0x2208);  // draw mode
}

static void drawStrokes(int mode) {
    const View saved = view;
    view = {};
    const uint32_t size = resolution;
    if (size && !mode && enabled && interactive()) {
        // Orthographic view 3. The 512x448 brush canvas sits inside a wider
        // projection. PS2 display mode applies a further 480/448 scale to Y.
        const float w = *reinterpret_cast<const float*>(g_eng.main + 0xB6ACAC);
        const float h = *reinterpret_cast<const float*>(g_eng.main + 0xB6ACB4);
        if ((w == 680 || w == 512) && h == 480) {
            view = {float(size >> 16) / w, float(size & 0xffff) / (g_eng.isPs2Disp() ? 448.f : h)};
            if (g_cfg.sceneControl) ++visible;
        }
    }
    reinterpret_cast<Strokes>(g_eng.main + 0x181030)(mode);
    view = saved;
}

static void drawCurve(int index, float a0, float a1, int texture, float v0, float v1) {
    if (view.sx && !pending && index >= 3 && index < 0x600 && interactive() &&
        (texture == 0 || texture == 3 || texture == 4) &&
        a0 >= 0 && a0 <= 1 && a1 >= 0 && a1 <= 1 && v0 >= 0 && v1 <= 1 && v1 > v0) {
        brush_curve::Point points[4];
        bool valid = true;
        for (int i = 0; i < 4; ++i) {
            const auto* p = g_eng.main + kBrushPointsRva + (index - 3 + i) * kBrushPointSize;
            auto& q = points[i];
            memcpy(&q.x, p + 4, 3 * sizeof(float));
            memcpy(&q.dx, p + 0x18, 2 * sizeof(float));
            // Leave out-of-range input to the original, including any break
            // between strokes. These bounds also keep the fixed-point casts safe.
            valid &= (p[0] & 2) && (!i || !(p[1] & 1)) &&
                     std::abs(q.x) < 4096 && std::abs(q.y) < 4096 && q.width <= 512 &&
                     std::abs(q.dx) <= 2 && std::abs(q.dy) <= 2;
        }
        Stroke stroke{{}, a0, a1};
        auto& strip = stroke.strip;
        if (valid && brush_curve::build(points, view.sx, view.sy, &strip)) {
            // DrawSumiQuad owns texture selection, packet state, depth and
            // half-texel insets. Its float4 arguments need 16-byte alignment.
            const auto& first = strip.knots[0];
            const auto& last = strip.knots[strip.count - 1];
            alignas(16) const Vec corners[] = {first.a, first.b, last.a, last.b};
            pending = &stroke;
            reinterpret_cast<Sumi>(g_eng.main + 0x17FD30)(
                corners, corners + 1, corners + 2, corners + 3, a0, a1, texture, v0, v1);
            pending = nullptr;
            return;
        }
    }
    if (g_cfg.sceneControl) ++stockCurves;
    reinterpret_cast<Curve>(g_eng.main + 0x17FE80)(index, a0, a1, texture, v0, v1);
}

// Prim_DrawInkQuad calls this once per packet. Four separate stock quads
// spend 16 vertices. A strip shares interior pairs, so even seven pieces
// fit the same budget. No extra packets or vertex allocations are needed.
static void writeInk(int count, const int* x, const int* y, const int* z, uint32_t base,
                     const uint32_t* color, const float* u, const float* v) {
    auto write = reinterpret_cast<Write>(g_eng.main + 0x3E7430);
    const auto* stroke = pending;
    if (!stroke || count != 4 || !color || !u || !v) {
        write(count, x, y, z, base, color, u, v);
        return;
    }
    pending = nullptr;
    const auto* s = &stroke->strip;
    int xs[16], ys[16], zs[16];
    uint32_t colors[16];
    float us[16], vs[16];
    const int originX = x[0] - int(s->knots[0].a.x * 16);
    const int originY = y[0] - int(s->knots[0].a.y * 16);
    for (int i = 0; i < s->count; ++i) {
        const auto& k = s->knots[i];
        // DrawSumiQuad truncates once, after interpolating the float opacities.
        const float alpha = stroke->alpha0 + k.t * (stroke->alpha1 - stroke->alpha0);
        for (int j = 0; j < 2; ++j) {
            const Vec& p = j ? k.b : k.a;
            const int n = 2 * i + j;
            xs[n] = originX + int(p.x * 16);
            ys[n] = originY + int(p.y * 16);
            zs[n] = z[j];
            us[n] = u[j];
            // The engine has already inset both ends. Interpolate inside
            // that range without cutting another texel at every interior pair.
            vs[n] = v[j] + k.t * (v[j + 2] - v[j]);
            colors[n] = uint32_t(alpha * 255.f) << 24;
            if (!i || i + 1 == s->count) {
                const int end = i ? j + 2 : j;
                xs[n] = x[end];
                ys[n] = y[end];
                zs[n] = z[end];
                us[n] = u[end];
                vs[n] = v[end];
                colors[n] = color[end];
            }
        }
    }
    write(2 * s->count, xs, ys, zs, base, colors, us, vs);
    if (g_cfg.sceneControl) {
        ++strips;
        lastCount = 2 * s->count;
        vertices += 2 * s->count;
    }
}

// The normal rigid path calls Model_DrawRigidPart after the hidden-part,
// frustum and fog tests. Reuse the bound mesh, textures and material for
// one smaller plant. No object, packet, brush target or RNG call is added.
using Rigid = void (*)(const uint8_t*, uint8_t*);
static std::atomic<bool> grassEnabled{true};
static std::atomic<int> tufts{0}, clusters{0};

static bool grassPart(const uint8_t* model, const uint8_t* part, bool cluster) {
    // A single rigid mesh with the normal alpha-to-coverage material and
    // no backbuffer, override, custom shader or extra submesh state.
    auto word = [](const uint8_t* p) {
        uint32_t value;
        memcpy(&value, p, sizeof(value));
        return value;
    };
    const uint8_t* head;
    memcpy(&head, model + 0xD48, sizeof(head));
    if (head != part || !part || model[0xD75] != 1 || model[0xD76] ||
        model[0xD7E] || model[0xD81] || word(model + 0xD84) != 15 ||
        word(model + 0xE6C) != (cluster ? 0xB3Fu : 0xB3Eu)) return false;
    float alpha;
    memcpy(&alpha, part + 0x4C, sizeof(alpha));
    const uint32_t flags = word(part + 0x70);
    return (flags & ~0x80u) == 0x20001000u && alpha >= 1.f / 255 && alpha <= 1.f &&
           part[0x80] == 1 && word(part + 0xA4) == (cluster ? 144u : 24u) &&
           word(part + 0xAC) == (cluster ? 179u : 29u) && !word(part + 0xB0) &&
           !(word(part + 0xC4) & 3) && !part[0x5DF] && !word(part + 0x608) &&
           !word(part + 0x5F8) && !word(part + 0x5FC);
}

// Keep the stack copies off the hot path for every other model. The game
// uploads the matrix immediately and writes the part's colour at +0x20
// with an aligned store. Draw the original last to leave its state bound.
static __declspec(noinline) void extraGrass(Rigid draw, const uint8_t* model,
                                            const uint8_t* part, bool cluster) {
    alignas(16) uint8_t copy[0xE10], material[0x610];
    float world[16], companion[16];
    memcpy(world, model + 0x50, sizeof(world));
    if (!grass_detail::makeTransform(world, cluster, companion)) return;
    memcpy(copy, model, sizeof(copy));
    memcpy(copy + 0x50, companion, sizeof(companion));
    memcpy(material, part, sizeof(material));
    auto* head = material;
    memcpy(copy + 0xD48, &head, sizeof(head));
    draw(copy, material);
    if (g_cfg.sceneControl) ++(cluster ? clusters : tufts);
}

static void drawRigid(const uint8_t* model, uint8_t* part) {
    const auto* m = g_eng.main;
    auto draw = reinterpret_cast<Rigid>(g_eng.main + 0x20BD10);
    const uint8_t* table;
    memcpy(&table, model, sizeof(table));
    const bool cluster = table == m + 0x695540;
    // Only vt3e and vt3f. Check the class before reading past cModel.
    if ((cluster || table == m + 0x693428) && g_cfg.denserGrass && grassEnabled &&
        inGame() && grassPart(model, part, cluster)) {
        extraGrass(draw, model, part, cluster);
    } else if (table == m + 0x6A3660 && water::installed && water::mode != water::Mode::Off &&
               inGame()) {
        bool calm = false;
        auto layer = water::surface(model, part, &calm);
        if (layer != water::Layer::None) {
            if (g_cfg.sceneControl) ++water::matches;
            const auto saved = water::pending;
            water::pending = {layer, water::read<uint32_t>(part + 0xAC), water::read<uint32_t>(part + 0xA8), calm};
            draw(model, part);
            water::pending = saved;
            return;
        }
    }
    draw(model, part);
}

struct Call {
    uint32_t site, target;
    const void* draw;
};

// A prefix of the brush group is inert. The writer needs a pending strip,
// the curve needs a view, and only the final call can open that scope.
static const Call shadowCalls[] = {{0x3ACC1C, 0x3E7E70, (const void*)drawShadow}};
static const Call grassCalls[] = {{0x20BCF2, 0x20BD10, (const void*)drawRigid}};
static const Call waterCalls[] = {{0xCDEA, 0x16D1, (const void*)water::drawIndexed}};
static const Call swimCalls[] = {{0x191773, 0x1902C0, (const void*)water::project}};
// The draw alone leans nothing until the group is complete.
static const Call windCalls[] = {{0x4B64C9, 0x3E5C90, (const void*)wind::drawBuckets},
                                 {0x4BA71C, 0x4BA9E0, (const void*)wind::updateObjects},
                                 {0x4BA87E, 0x4BA9E0, (const void*)wind::updateObjects}};
// Alone, the first two do nothing more than the game does. The draw pointers of
// the others are for the stubs, which hand on the piece's record.
static const Call shoreCalls[] = {{0x494EAA, 0x3DF0C0, (const void*)shore::createParts},
                                  {0x49477A, 0x3761F0, (const void*)shore::createScenery},
                                  {0x376730, 0x3DE890, (const void*)shore::setupPart},
                                  {0x37E614, 0x3DE890, (const void*)shore::setupPart}};
// Either one alone does what the game does.
static const Call petalCalls[] = {{0x4946C9, 0x198000, (const void*)petals::setupArea},
                                  {0x18E1BF, 0x198F40, (const void*)petals::updateAmbient}};
static const Call brushCalls[] = {{0x3E9D44, 0x3E7430, (const void*)writeInk},
                                  {0x1818F2, 0x17FE80, (const void*)drawCurve},
                                  {0x16FEAF, 0x181030, (const void*)drawStrokes}};

// The rigid draw at +20BD10 is only called, through the wrapper at +20BCF2, so
// a detour at its entry works with ours. Accept the original prologue, a 5-byte
// jump that leaves the rest of it, or a 14-byte one. The longer one ends inside
// a mov and its trampoline returns to +20BD20, which grassLayout checks.
static bool rigidEntry(const uint8_t* p) {
    return !memcmp(p, "\x48\x89\x5C\x24\x08\x57\x48\x83\xEC\x60", 10) ||
           (*p == 0xE9 && !memcmp(p + 5, "\x57\x48\x83\xEC\x60", 5)) ||
           !memcmp(p, "\xFF\x25\x00\x00\x00\x00", 6);
}

static bool grassLayout(const uint8_t* m) {
    return !memcmp(m + 0x3DFEB9, "\x66\x83\x78\x08\x01\x77\x07\xE8\x2B\xBD\xE2\xFF", 12) &&
           !memcmp(m + 0x20BC79, "\xE8\xD2\xE1\xFA\xFF\x84\xC0\x74\x75", 9) &&
           !memcmp(m + 0x20BCEC, "\x48\x8B\xD7\x48\x8B\xCE", 6) &&
           rigidEntry(m + 0x20BD10) &&
           !memcmp(m + 0x20BD20, "\x48\x8D\x51\x50", 4) &&
           !memcmp(m + 0x20BD66, "\xE8\x15\x00\x00\x00", 5) &&
           !memcmp(m + 0x20BDF6, "\x0F\x28\x00\x0F\x29\x46\x20", 7);
}

static bool waterLayout(const uint8_t* fk) {
    const auto* m = g_eng.main;
    return grassLayout(m) &&
           !memcmp(m + 0x20BE06, "\x48\x8B\xD6\xFF\x15\x09\x4B\x46\x00", 9) &&
           !memcmp(m + 0x3E3FD7, "\x8B\x43\x60\x89\x43\x08\x8B\x43\x64\xEB\x20", 11) &&
           !memcmp(m + 0x3E4002, "\x89\x43\x18", 3) &&
           !memcmp(fk + 0xCDD5, "\xE8\x1A\x58\xFF\xFF\xE8\x4C\x49\xFF\xFF\x45\x33\xC9\x44\x8B\xC5\x8B\xD6\x48\x8B\xC8", 21) &&
           !memcmp(fk + 0x16D1, "\xE9\x6A\xF4\x02\x00", 5) &&
           !memcmp(fk + 0x34A00, "\x0F\x10\x02\x0F\x11\x41\x18\xF2\x0F\x10\x4A\x10\xF2\x0F\x11\x49\x28\xC7\x41\x5C\x01\x00\x00\x00", 24) &&
           !memcmp(fk + 0x30B5F, "\xE8\xC7\x15\xFD\xFF\x48\x8B\x8D\xD8\x07\x00\x00\x44\x8B\xCB\x44\x8B\xC7\x8B\xD6\x48\x8B\x01\xFF\x50\x60", 26) &&
           !memcmp(fk + 0x37D50, "\x48\x8B\x41\x20\xC3", 5) &&
           !memcmp(fk + 0xBE720, "DXBC\xF3\xB1\x9C\x14\x7A\x4A\x19\xCC\xDB\x4F\x7A\x5A\x0C\x69\x98\x07", 20) &&
           !memcmp(fk + 0x8DC40, "DXBC\x47\x00\x59\xC5\xB6\x60\xCE\xCB\x34\x8B\x02\x1A\x71\x9E\x45\x7D", 20);
}

static bool swimLayout(const uint8_t* m) {
    return !memcmp(m + 0x19175A, "\xF6\x86\x53\x01\x00\x00\x01\x75\x07", 9) &&
           !memcmp(m + 0x19176A, "\x4C\x8D\x4D\x50\x4C\x8D\x44\x24\x30", 9) &&
           !memcmp(m + 0x191778, "\x44\x8B\x7C\x24\x30", 5) &&
           !memcmp(m + 0x1902C0, "\x48\x8B\xC4\x55\x57\x41\x56\x41\x57", 9) &&
           !memcmp(m + 0x190402, "\x41\xC7\x00\x01\x00\x00\x00", 7) &&
           !memcmp(m + 0x190AAE, "\x41\xB9\x04\x00\x00\x00\xFF\x15\xBE\xFB\x4D\x00", 12) &&
           !memcmp(m + 0x191A83, "\x45\x85\xFF\x74\x1D\x0F\x28\x45\x50", 9) &&
           !memcmp(m + 0x191B09, "\xE8\x22\x5A\x25\x00", 5);
}

static bool shadowLayout(const uint8_t* m) {
    return !memcmp(m + 0x3ACB08, "\xF7\x86\x10\x10\x00\x00\x00\x40\x00\x00", 10) &&
           !memcmp(m + 0x3ACBE3, "\x4C\x8D\x8E\xE0\x0F\x00\x00", 7) &&
           !memcmp(m + 0x3ACBFD, "\x48\x8D\x8E\xF4\x11\x00\x00", 7) &&
           !memcmp(m + 0x3ACC0F, "\x48\x8D\x95\x10\x05\x00\x00\xF3\x0F\x11\x44\x24\x20", 13) &&
           !memcmp(m + 0x3E7E70, "\x4C\x8B\xDC\x55\x53\x57\x41\x57", 8);
}

static bool brushLayout(const uint8_t* m) {
    return !memcmp(m + 0x16FEAD, "\x33\xC9", 2) &&
           !memcmp(m + 0x169040, "\x8B\x81\xCC\x0C\x00\x00\xC3", 7) &&
           !memcmp(m + 0x181030, "\x48\x8B\xC4\x48\x89\x58\x18\x55", 8) &&
           !memcmp(m + 0x1818EB, "\x41\x0F\x28\xCA\x41\x8B\xCC", 7) &&
           !memcmp(m + 0x17FE80, "\x48\x8B\xC4\x48\x89\x58\x08", 7) &&
           !memcmp(m + 0x17FD30, "\x48\x81\xEC\xB8\x00\x00\x00", 7) &&
           !memcmp(m + 0x17FE4E, "\xC7\x44\x24\x28\x07\x00\x00\x00", 8) &&
           !memcmp(m + 0x17FE5F, "\xE8\x5C\x9A\x26\x00", 5) &&
           !memcmp(m + 0x3E9D3D, "\x8D\x4F\x04\x89\x7C\x24\x20", 7) &&
           !memcmp(m + 0x3E9D72, "\xBA\x05\x00\x00\x00", 5) &&
           !memcmp(m + 0x3E5E46, "\x66\x2B\x47\x30\x4C\x8B\x47\x10", 8) &&
           !memcmp(m + 0x3E7430, "\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10", 10);
}

template <size_t N>
static bool installGroup(uint8_t* page, const char* name, const Call (&calls)[N],
                         bool (*layoutOk)(const uint8_t*), uint8_t* m = g_eng.main) {
    static_assert(N <= 4);  // 64 bytes reserved per group
    constexpr int count = int(N);
    GroupWrite group[N];
    uint8_t original[N][5]{}, patched[N][5]{};
    for (int i = 0; i < count; ++i) {
        auto* site = m + calls[i].site;
        auto* relay = page + i * 16;
        // A tail jump keeps the caller's stack arguments in their original slots.
        memcpy(relay, "\xFF\x25\x00\x00\x00\x00", 6);
        memcpy(relay + 6, &calls[i].draw, sizeof(calls[i].draw));
        original[i][0] = patched[i][0] = 0xE8;
        if (!putRel32(site + 5, m + calls[i].target, original[i] + 1) ||
            !putRel32(site + 5, relay, patched[i] + 1)) {
            logf("%s: call out of reach, not patched", name);
            return false;
        }
        group[i] = {site, patched[i], original[i], 5};
    }
    FlushInstructionCache(GetCurrentProcess(), page, count * 16);
    for (int attempt = 1; attempt <= 8; ++attempt) {
        SuspendFailure failure{};
        bool safe = suspendOthers(&failure);
        for (int i = 0; safe && i < count; ++i) {
            const auto at = uintptr_t(group[i].dst);
            for (int t = 0; t < g_susCount; ++t) {
                if (g_susRip[t] > at && g_susRip[t] < at + 5) safe = false;
            }
        }
        if (!safe) {
            resumeOthers();
            if (attempt < 8) Sleep(1);
            else logf("%s: %s (tid %lu, error %lu), not patched", name,
                      failure.stage ? failure.stage : "busy call", failure.tid, failure.error);
            continue;
        }
        bool match = layoutOk(m);
        for (int i = 0; i < count; ++i) {
            if (memcmp(group[i].dst, original[i], 5)) match = false;
        }
        const int kept = match ? writeGroup(group, count) : 0;
        resumeOthers();
        if (!match) logf("%s: unexpected renderer code, not patched", name);
        else if (kept != count) logf("%s: write failed, %d inactive calls remain", name, kept);
        else logf("%s: enabled (%d calls checked)", name, count);
        return kept == count;
    }
    return false;
}

static void install() {
    if (!g_cfg.playerContactShadow && !g_cfg.adaptiveBrushCurves && !g_cfg.denserGrass &&
        !g_cfg.painterlyWater && !g_cfg.swimRipples && !g_cfg.windGusts && !g_cfg.smoothShores &&
        !g_cfg.driftingPetals) return;
    if (!g_eng.main || nearImageSpan(g_eng.main) != 0x1150000 ||
        peTimestamp(g_eng.main) != 0x60E54536) {
        logf("graphics: unexpected main.dll, keeping original draws");
        return;
    }
    uint8_t* page = allocNear(g_eng.main, 4096);
    if (!page) return;
    // Leave the page in the pool for the process lifetime, even if a failed
    // rollback left an inactive call referring to it.
    if (g_cfg.playerContactShadow)
        shadowInstalled = installGroup(page, "player contact shadow", shadowCalls, shadowLayout);
    if (g_cfg.adaptiveBrushCurves)
        brushInstalled = installGroup(page + 64, "adaptive brush curves", brushCalls, brushLayout);
    uint8_t* kernelPage = nullptr;
    auto* fk = g_eng.fk;
    if (g_cfg.painterlyWater) {
        if (fk && nearImageSpan(fk) == 0x135000 && peTimestamp(fk) == 0x60E544DD &&
            g_eng.frameCounter && g_eng.timeScale && waterLayout(fk) &&
            !memcmp(fk + 0xCDEA, "\xE8\xE2\x48\xFF\xFF", 5) && water::compileShader())
            kernelPage = allocNear(fk, 4096);
        if (!kernelPage) logf("painterly water: renderer, compiler or relay unavailable, keeping original draws");
    }
    // Both options use the same rigid call. Until the kernel hook is also
    // installed, the water path cannot open a draw scope.
    if (g_cfg.denserGrass || kernelPage) {
        const bool rigid = installGroup(page + 128, kernelPage ? "rigid scenery" : "denser grass",
                                        grassCalls, grassLayout);
        grassInstalled = rigid && g_cfg.denserGrass;
        if (rigid && kernelPage)
            water::installed = installGroup(kernelPage, "painterly water", waterCalls, waterLayout, fk);
    }
    if (g_cfg.swimRipples)
        water::swimInstalled = installGroup(page + 192, "swim ripples", swimCalls, swimLayout);
    if (g_cfg.windGusts) {
        if (g_eng.timeScale)
            wind::installed = installGroup(page + 256, "wind gusts", windCalls, wind::layout);
        else
            logf("wind gusts: no game clock, not patched");
    }
    if (g_cfg.smoothShores) {
        if (shore::reserve()) {
            Call calls[std::size(shoreCalls)];
            memcpy(calls, shoreCalls, sizeof(calls));
            for (int i : {2, 3}) {
                auto* stub = page + 512 + 32 * (i - 2);
                shore::writeStub(stub, i == 3);
                calls[i].draw = stub;
            }
            FlushInstructionCache(GetCurrentProcess(), page + 512, 64);
            shore::installed = installGroup(page + 320, "smooth shores", calls, shore::layout);
        } else {
            logf("smooth shores: no memory, not patched");
        }
    }
    if (g_cfg.driftingPetals)
        petals::installed = installGroup(page + 384, "drifting petals", petalCalls, petals::layout);
}

static void sceneryCommand(const char* arg, char* out, size_t size) {
    if (!strcmp(arg, "grass on") || !strcmp(arg, "grass off")) {
        grassEnabled = !strcmp(arg, "grass on");
    } else if (!strcmp(arg, "edges on") || !strcmp(arg, "edges off")) {
        g_sceneryEdges = !strcmp(arg, "edges on");
        popInRequestLog();
    } else if (!strcmp(arg, "reset")) {
        tufts = clusters = 0;
    } else if (*arg) {
        snprintf(out, size, "error scenery: grass on/off, edges on/off, reset or no argument for status");
        return;
    }
    const auto& s = g_popState;
    snprintf(out, size, "ok scenery grass %d tufts %d clusters %d edges %d area %04X room %d "
             "spawn %.1f keep %.1f vegetation %.1f cap %.1f alive %d of %d",
             int(grassInstalled && grassEnabled), tufts.load(), clusters.load(),
             int(g_popVt && g_sceneryEdges), s.snap.area, int(s.room),
             s.par.spawnFloor, s.par.keepFloor, std::max(s.par.vtSpawn, s.par.spawnFloor),
             s.out.spawnCap == kPopNoCap ? -1. : s.out.spawnCap,
             s.out.alive, s.snap.n);
}

// The scene tool may switch installed features back to their original draws.
// Never install code, change the player's ini or issue game inputs from here.
static void sceneCommand(const char* arg, char* out, size_t size) {
    if (!strcmp(arg, "on") || !strcmp(arg, "off")) {
        enabled = !strcmp(arg, "on");
    } else if (!strcmp(arg, "reset")) {
        shadows = resized = height100 = width100 = length100 = 0;
        visible = stockCurves = strips = vertices = lastCount = 0;
    } else if (*arg) {
        snprintf(out, size, "error graphics: on, off, reset or no argument for status");
        return;
    }
    snprintf(out, size, "ok graphics %s shadow %d calls %d resized %d height %.2f size %.2fx%.2f "
             "brush %d visible %d stock %d strips %d vertices %d last %d",
             enabled ? "on" : "off", int(shadowInstalled), shadows.load(), resized.load(),
             height100.load() * .01, width100.load() * .01, length100.load() * .01,
             int(brushInstalled), visible.load(), stockCurves.load(), strips.load(),
             vertices.load(), lastCount.load());
}

}  // namespace graphics
