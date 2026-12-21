#pragma once

#include <algorithm>
#include <cmath>

namespace brush_curve {

struct Point { float x, y, width, dx, dy; };
struct Vec { float x, y, z, w; };
struct Knot { Vec a, b; float t; };
struct Strip { Knot knots[8]; int count; };

// Brush_DrawStrokeCurve fits a cubic through each side of the stroke at
// 0, 1, 2, 3 and draws only [2, 3]. On that last interval the second
// derivative starts at the second difference and varies linearly.
struct Edge {
    Vec p[4];
    float ax, ay, jx, jy;

    bool measure(float sx, float sy, float& length, float& bend) {
        ax = (p[3].x - p[2].x) - (p[2].x - p[1].x);
        ay = (p[3].y - p[2].y) - (p[2].y - p[1].y);
        jx = ax - ((p[2].x - p[1].x) - (p[1].x - p[0].x));
        jy = ay - ((p[2].y - p[1].y) - (p[1].y - p[0].y));

        // Project onto the screen-space chord normal. Varying speed on
        // a straight line doesn't need any more triangles.
        const float x = (p[3].x - p[2].x) * sx;
        const float y = (p[3].y - p[2].y) * sy;
        const float len = std::sqrt(x * x + y * y);
        if (!(len > 0) || !std::isfinite(len)) return false;
        const float start = (x * (ay * sy) - y * (ax * sx)) / len;
        const float end = start + (x * (jy * sy) - y * (jx * sx)) / len;
        if (!std::isfinite(start) || !std::isfinite(end)) return false;
        length = std::max(length, len);
        bend = std::max(bend, std::max(std::abs(start), std::abs(end)));
        return true;
    }

    Vec sample(float t) const {
        // Linear chord plus the integrated second derivative, with the
        // correction zero at both ends. Copy the endpoints exactly.
        if (t == 0) return p[2];
        if (t == 1) return p[3];
        const float f = t * (t - 1) / 6;
        return {p[2].x + t * (p[3].x - p[2].x) + f * (3 * ax + (t + 1) * jx),
                p[2].y + t * (p[3].y - p[2].y) + f * (3 * ay + (t + 1) * jy),
                0, 1};
    }
};

// False leaves the caller on the original four quads. One strip has room
// for at most eight pairs of vertices. t also drives opacity and texture V.
static inline bool build(const Point* points, float pixelsPerX, float pixelsPerY, Strip* out) {
    if (!points || !out || !(pixelsPerX > 0) || !(pixelsPerY > 0)) return false;
    Edge a, b;
    for (int i = 0; i < 4; ++i) {
        const Point& p = points[i];
        if (!(p.width > 0) || !std::isfinite(p.width) ||
            !std::isfinite(p.x) || !std::isfinite(p.y) ||
            !std::isfinite(p.dx) || !std::isfinite(p.dy)) return false;
        if (i && p.x == points[i-1].x && p.y == points[i-1].y) return false;
        const float x = p.width * p.dy * 0.5f;
        const float y = p.width * p.dx * 0.5f;
        a.p[i] = {p.x - x, p.y + y, 0, 1};
        b.p[i] = {p.x + x, p.y - y, 0, 1};
        if (a.p[i].x == b.p[i].x && a.p[i].y == b.p[i].y) return false;
    }

    // A linear piece of span 1/n has projected error <= bend / (8*n*n).
    // Leave short and nearly straight strokes alone. On visible bends aim
    // for 1/8 pixel and at most 24 pixels of chord per piece, up to the cap.
    float length = 0, bend = 0;
    if (!a.measure(pixelsPerX, pixelsPerY, length, bend) ||
        !b.measure(pixelsPerX, pixelsPerY, length, bend)) return false;
    if (length < 8 || bend <= 16) return false;
    int n = 5;
    while (n < 7 && (bend > n * n || length > 24 * n)) ++n;

    Strip strip{};
    strip.count = n + 1;
    for (int i = 0; i <= n; ++i) {
        const float t = static_cast<float>(i) / n;
        strip.knots[i] = {a.sample(t), b.sample(t), t};
    }

    // Require both edges to advance across every cross-section in the
    // same direction. This rules out inverted triangles and strips that
    // double back over an earlier quad, even on a tight taper.
    float sign = 0;
    for (int i = 0; i <= n; ++i) {
        const Knot& k = strip.knots[i];
        const float x = k.a.x - k.b.x, y = k.a.y - k.b.y;
        for (int j = 1; j <= n; ++j) {
            const Knot& prev = strip.knots[j-1];
            const Knot& next = strip.knots[j];
            const float ca = (next.a.x - prev.a.x) * y - (next.a.y - prev.a.y) * x;
            const float cb = (next.b.x - prev.b.x) * y - (next.b.y - prev.b.y) * x;
            if (!sign) sign = ca > 0 ? 1.0f : -1.0f;
            if (!std::isfinite(ca) || !std::isfinite(cb) ||
                !(sign * ca > 0 && sign * cb > 0)) return false;
        }
    }
    *out = strip;
    return true;
}

}  // namespace brush_curve
