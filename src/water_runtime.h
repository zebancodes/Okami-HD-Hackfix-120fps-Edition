#pragma once

#include "swim_ripples.h"
#include "water_d3d.h"

namespace graphics {

static bool inGame() {
    const auto* m = g_eng.main;
    return m[kPopGameStateRva] == 4 && !(water::read<uint32_t>(m + kAreaChangeRva) & 0x60000000u) &&
           !water::read<uint32_t>(m + kBrushRva + kBrushStateOff) &&
           !water::read<uint32_t>(m + kBrushRva + kBrushRequestOff) &&
           !water::read<uint32_t>(m + kBrushRva + 0xCCC);
}

}  // namespace graphics

namespace water {

static std::atomic<bool> installed{false}, swimInstalled{false}, swimEnabled{true};
enum class Mode { Off, Reference, On };
static std::atomic<Mode> mode{Mode::On};
static std::atomic<int> matches{0}, indexed{0}, river{0}, bank{0}, lake{0}, skipped{0},
    candidates{0}, rings{0}, expanded{0};

// Only called on objScroll, after visibility tests, on the rigid model path.
static Layer surface(const uint8_t* model, const uint8_t* part, bool* calm = nullptr) {
    const int area = read<uint16_t>(g_eng.main + kPopAreaIdRva);
    const int group = read<uint16_t>(model + 0xDA4);
    if (!(((area == 0x102 || area == 0x112 || area == 0x302) && (group == 1 || group == 3)) ||
          (area == 0xF02 && group == 13))) return Layer::None;
    if (!part || read<const uint8_t*>(model + 0xD48) != part || model[0xD75] != 1 ||
        model[0xD76] || model[0xD7E] || model[0xD80] != 0x12 || model[0xD81] ||
        part[0x80] != 1 || read<uint32_t>(part + 0xB0) ||
        part[0x5DF] || read<uintptr_t>(part + 0x5F8)) return Layer::None;
    const float alpha = read<float>(part + 0x4C);
    if (read<uint32_t>(part + 0x608) != 5 || read<uint32_t>(part + 0x70) != 0x01003000 ||
        !(alpha >= 1.f / 255 && alpha <= 1.f)) return Layer::None;
    const auto* record = read<const uint8_t*>(model + 0xED8);
    const auto* mesh = read<const uint8_t*>(part + 0x68);
    if (!record || !mesh || read<uint32_t>(mesh) != 0x0062646D ||
        read<uint32_t>(mesh + 4) != 0x30) return Layer::None;
    // A shore that SmoothShores rounded has more points than its original.
    const auto* copy = shore::copyOf(mesh);
    const auto layer = identify(area, group, read<uint16_t>(model + 0xE38), mesh[0x30 + 0x16],
                                read<int8_t>(record + 0x14), read<int8_t>(record + 0x15),
                                copy ? copy->points : read<uint32_t>(part + 0xA4),
                                copy ? copy->indices : read<uint32_t>(part + 0xAC));
    // SCR flag 0x10 selects bucket 3 on the base, 15 on the moving tiles.
    if (read<uint32_t>(model + 0xD84) != (layer == Layer::Bank ? 15u : 3u)) return Layer::None;
    if (calm) *calm = layer == Layer::Lake || area == 0xF02;
    return layer;
}

struct Pending {
    Layer layer;
    uint32_t count, start;
    bool calm;
};
static thread_local Pending pending{};

// GXPacket has just selected the textured shader. Check the actual binding
// as well as the requested material. preDraw still updates the alpha test.
using DrawIndexed = void (*)(uint8_t*, uint32_t, uint32_t, int32_t);
static int paint(uint8_t* context, Pending pass, DrawIndexed draw, Mode setting) {
    const auto* gx = g_eng.fk + 0x11FC30;
    const auto* ps = read<const uint8_t*>(gx + 0x1A0);
    if (!ps || read<uint32_t>(gx + 0x438) != 1 || read<uint32_t>(gx + 0x43C) != 3 ||
        read<uint32_t>(gx + 0x440) != 4 || read<const uint8_t*>(context + 0x4A0) != ps) return 2;
    if (gx[0x45C] || g_eng.fk[0x1269F0] || read<uint32_t>(context + 0x848)) return 3;
    if (read<uintptr_t>(context + 0x540)) return 4;
    auto* ctx = read<ID3D11DeviceContext*>(context + 0x7D8);
    if (!ctx) return 5;
    // StageRS stores the current viewport. The dirty bit at +49C clears
    // after the first draw. The deferred context has no viewport getter.
    const auto vp = read<D3D11_VIEWPORT>(context + 0x458);
    float view[16], projection[16];
    memcpy(view, g_eng.main + 0x9CEDC0, sizeof(view));
    memcpy(projection, g_eng.main + 0x9CEE00, sizeof(projection));
    if (g_eng.isPs2Disp && g_eng.isPs2Disp()) projection[5] *= 1.07142854f;
    Constants data{};
    if (!rays(view, projection, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, data)) return 6;
    static thread_local Clock clock;
    data.phase = clock.advance(*g_eng.frameCounter, *g_eng.timeScale);
    data.amount = setting == Mode::On ? 1.f : 0.f;
    data.bank = pass.layer == Layer::Bank ? 1.f : 0.f;
    data.calm = pass.calm ? 1.f : 0.f;
    if (!submit(ctx, read<ID3D11PixelShader*>(ps + 0x20), data, [&] {
            draw(context, pass.count, pass.start, 0);
        })) return 7;
    if (g_cfg.sceneControl) ++(pass.layer == Layer::Bank ? bank : pass.layer == Layer::Lake ? lake : river);
    return 0;
}

static void drawIndexed(uint8_t* context, uint32_t count, uint32_t start, int32_t base) {
    const auto draw = reinterpret_cast<DrawIndexed>(g_eng.fk + 0x16D1);
    const Pending pass = pending;
    if (pass.layer != Layer::None) {
        pending = {};  // consume only one draw, including during nested callbacks
        if (g_cfg.sceneControl) ++indexed;
        const Mode setting = mode;
        const int reason = count == pass.count && start == pass.start && !base && setting != Mode::Off
            ? paint(context, pass, draw, setting) : 1;
        if (!reason) return;
        if (g_cfg.sceneControl) skipped = reason;
    }
    draw(context, count, start, base);
}

static int32_t project(const uint8_t* particle, float* projected, int32_t* flag, float* world) {
    using Project = int32_t (*)(const uint8_t*, float*, int32_t*, float*);
    const auto result = reinterpret_cast<Project>(g_eng.main + 0x1902C0)(particle, projected, flag, world);
    if (result >= 0 && flag && *flag == 1 && swimInstalled && swimEnabled && graphics::inGame()) {
        if (g_cfg.sceneControl && read<uint16_t>(particle + 0x268) == 7 &&
            read<uint16_t>(particle + 0x26A) == 0x37) ++candidates;
        if (swim_ripples::ring(g_eng.main, particle)) {
            if (g_cfg.sceneControl) ++rings;
            if (swim_ripples::spread(world, read<uint16_t>(particle + 0x264),
                                    read<uint16_t>(particle + 0x266)) && g_cfg.sceneControl) ++expanded;
        }
    }
    return result;
}

static void command(const char* arg, char* out, size_t size) {
    if (!strcmp(arg, "on")) mode = Mode::On;
    else if (!strcmp(arg, "off")) mode = Mode::Off;
    else if (!strcmp(arg, "reference")) mode = Mode::Reference;
    else if (!strcmp(arg, "swim on") || !strcmp(arg, "swim off")) swimEnabled = !strcmp(arg, "swim on");
    else if (!strcmp(arg, "reset")) {
        matches = indexed = river = bank = lake = skipped = candidates = rings = expanded = 0;
    } else if (*arg) {
        snprintf(out, size, "error water: on, off, reference, swim on/off, reset or no argument for status");
        return;
    }
    snprintf(out, size, "ok water %s matches %d indexed %d river %d bank %d lake %d skip %d "
             "swim %d candidates %d rings %d expanded %d",
             !installed || mode == Mode::Off ? "off" : mode == Mode::Reference ? "reference" : "on",
             matches.load(), indexed.load(), river.load(), bank.load(), lake.load(), skipped.load(),
             int(swimInstalled && swimEnabled), candidates.load(), rings.load(), expanded.load());
}

}  // namespace water
