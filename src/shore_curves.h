#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <vector>

// The curves of SmoothShores, without the game: a wave strip's mesh file in, a
// file in the same format with rounder edges out. Every point of the original
// stays where it is and no block is added, so whatever reads the original can
// read the copy.
namespace shore_curves {

// The mesh file: a header, the offset of its one block, the block's header and
// three arrays. All of the game's wave strips are laid out like this.
constexpr uint32_t kMagic = 0x0062646D;  // "mdb"
constexpr uint32_t kBlock = 0x30, kArrays = 0x20;
constexpr int kMostPoints = 0x7FFF;  // the game reads the count as a signed short in places

// Where the painted shore waves are: the area and the texture's number in it.
// The same drawing comes in six colourings. Sorted.
struct Waves { uint16_t area; uint8_t texture; };
constexpr Waves kWaves[] = {
    {0x101, 13}, {0x102, 20}, {0x103, 19}, {0x104, 30}, {0x104, 32}, {0x105, 3}, {0x105, 4}, {0x106, 6},
    {0x107, 4}, {0x109, 3}, {0x10C, 15}, {0x10E, 2}, {0x110, 21}, {0x111, 28}, {0x111, 33}, {0x112, 20},
    {0x113, 1}, {0x114, 3}, {0x115, 3}, {0x116, 3}, {0x117, 3}, {0x118, 3}, {0x119, 3}, {0x11A, 1},
    {0x11B, 1}, {0x11C, 3}, {0x11D, 3}, {0x200, 13}, {0x203, 0}, {0x204, 9}, {0x206, 24}, {0x207, 9},
    {0x207, 17}, {0x208, 1}, {0x302, 21}, {0x305, 15}, {0x306, 27}, {0x306, 32}, {0x308, 1}, {0x309, 4},
    {0x309, 7}, {0xD00, 27}, {0xD01, 19}, {0xD02, 30}, {0xD03, 30}, {0xD04, 38}, {0xE00, 12}, {0xE01, 2},
    {0xE02, 20}, {0xE04, 13}, {0xF01, 24}, {0xF02, 24}, {0xF03, 24}, {0xF04, 32}, {0xF06, 5}, {0xF09, 30},
    {0xF0A, 33}, {0xF0C, 24}, {0xF21, 5},
};
constexpr uint32_t kRoom = 1 << 20;  // bytes for an area's new files. The largest needs under half

constexpr int kSlices = 5;
constexpr float kLeastBend = .75f;   // game units. Less than that is lost in the whole numbers
constexpr float kMostBend = 24;
constexpr float kLevel = 4;          // the most a strip's height may vary
constexpr float kSameTexture = .02f;
constexpr float kOpaque = .3f * 128;
constexpr float kSharpest = 100;     // degrees. A strip that turns back on itself stays as it is

struct Point {
    int16_t x, y, z, flag;  // the sign bit starts a new strip
    int16_t u, v;
    uint8_t color[4];
};
struct Result {
    int before = 0, after = 0;  // points; after is 0 when the strip stays as it is
    int cut = 0, folded = 0;    // edges
};

namespace detail {

struct Vec { float x = 0, y = 0, z = 0; };
inline Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec operator*(Vec a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline float length(Vec a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }

struct Triangle { int p[3]; };
struct Edge {
    int a, b;               // places, a < b
    int uses = 0;
    bool along = false;     // the texture runs along it, not across the strip
    bool straight = false;
    bool opaque = true;
    int next = -1;          // same first place
    Point points[kSlices + 1];
};
// Two edges along the strip with a diagonal between them, or one and a corner.
// a, b, c, d go around as the triangles do. a to b and d to c run along, and
// at a corner c is d.
struct Piece {
    int a, b, c, d;
    int first, second;      // the edges a b and d c
    int triangle, partner;  // partner is -1 at a corner
    bool fromB;             // the diagonal is b d, not a c
};

template <class T>
inline T read(const uint8_t* p) {
    T value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

}  // namespace detail

// By how much the heights of a piece differ in the world, or -1 for a file of
// another layout and for a tilted piece. `record` is the piece in the area's
// file: its scale at +22 and its turn at +28.
inline float height(const uint8_t* record, const uint8_t* file) {
    using detail::read;
    if (read<uint32_t>(file) != kMagic || read<uint32_t>(file + 4) != kBlock || file[0xA] != 1 ||
        read<uint16_t>(record + 0x28) || read<uint16_t>(record + 0x2C)) return -1;
    const uint8_t* points = file + kBlock + read<uint32_t>(file + kBlock);
    int low = 0x7FFF, high = -0x8000;
    for (int i = read<uint16_t>(file + kBlock + 0x14); i--;) {
        const int y = read<int16_t>(points + 8 * i + 2);
        low = std::min(low, y);
        high = std::max(high, y);
    }
    return float(high - low) * float(1u << (file[kBlock + 0x18] & 31)) * read<uint16_t>(record + 0x24) / 4096;
}

// A level piece with the waves on it that scrolls across, toward the shore.
inline bool isStrip(uint32_t area, const uint8_t* record, const uint8_t* file) {
    if (record[0x14] || !record[0x15] || detail::read<uint32_t>(file) != kMagic) return false;
    const uint8_t texture = file[kBlock + 0x16];
    if (std::none_of(std::begin(kWaves), std::end(kWaves),
                     [&](const Waves& w) { return w.area == area && w.texture == texture; })) return false;
    const float rise = height(record, file);
    return rise >= 0 && rise <= kLevel;
}

// Reused from strip to strip.
class Refiner {
public:
    // The arrays of a file, or false when it is not one of the strips' layout.
    static bool read(const uint8_t* file, std::vector<Point>& points) {
        const auto word = [&](uint32_t at) { uint32_t w; std::memcpy(&w, file + at, 4); return w; };
        const auto half = [&](uint32_t at) { uint16_t w; std::memcpy(&w, file + at, 2); return w; };
        if (word(0) != kMagic || word(4) != kBlock || half(8) > 1 || half(0xA) != 1 ||
            word(0x20) != kBlock) return false;
        const uint32_t count = half(kBlock + 0x14);
        const uint32_t at = word(kBlock), uv = word(kBlock + 8), color = word(kBlock + 0xC);
        if (word(kBlock + 4) || word(kBlock + 0x10) || file[kBlock + 0x18] || count < 4 || at != kArrays ||
            uv < at + 8 * count || uv >= at + 8 * count + 16 || color < uv + 4 * count ||
            color >= uv + 4 * count + 16) return false;
        points.resize(count);
        for (uint32_t i = 0; i < count; ++i) {
            std::memcpy(&points[i], file + kBlock + at + 8 * i, 8);
            std::memcpy(&points[i].u, file + kBlock + uv + 4 * i, 4);
            std::memcpy(points[i].color, file + kBlock + color + 4 * i, 4);
        }
        return true;
    }

    // The indices the game draws the last refined file's original with: one for
    // each point, and one more to end each strip but the last.
    int indicesBefore() const {
        int count = int(points.size());
        for (size_t i = 1; i < points.size(); ++i) count += points[i].flag < 0 && points[i - 1].flag >= 0;
        return count;
    }

    static uint32_t bytes(int points) { return kBlock + kArrays + 16 * uint32_t(points); }

    // Both files may be read by the game while this runs: `file` is only read,
    // `out` is new. False leaves `out` untouched.
    bool refine(const uint8_t* file, uint8_t* out, uint32_t room, Result& result) {
        result = {};
        if (!read(file, points)) return false;
        result.before = int(points.size());
        findTriangles();
        findEdges();
        findPieces();
        bend();
        straightenFolds(result);
        for (const auto& e : edges) result.cut += bent(e);
        if (!result.cut) return false;
        emit();
        if (strip.size() > size_t(kMostPoints) || bytes(int(strip.size())) > room) return false;
        write(file, out);
        result.after = int(strip.size());
        return true;
    }

private:
    using Vec = detail::Vec;
    using Triangle = detail::Triangle;
    using Edge = detail::Edge;
    using Piece = detail::Piece;

    std::vector<Point> points, strip;
    std::vector<int> order, places, firstEdge;
    std::vector<Triangle> triangles;
    std::vector<Edge> edges;
    std::vector<Piece> pieces;
    std::vector<int> pieceOf;
    std::vector<uint8_t> fixed;  // places on an opaque outer edge

    static Vec at(const Point& p) { return {float(p.x), float(p.y), float(p.z)}; }
    static bool bent(const Edge& e) { return e.along && !e.straight; }

    // As the game fills its index buffer: a flag after a point without one
    // starts a strip, and the triangles turn around in turns.
    void findTriangles() {
        const int n = int(points.size());
        order.resize(n);
        places.resize(n);
        for (int i = 0; i < n; ++i) order[i] = i;
        const auto key = [&](int i) {
            const auto& p = points[i];
            return uint64_t(uint16_t(p.x)) << 32 | uint64_t(uint16_t(p.y)) << 16 | uint16_t(p.z);
        };
        std::sort(order.begin(), order.end(), [&](int a, int b) { return key(a) < key(b); });
        for (int i = 0; i < n; ++i) places[order[i]] = i && key(order[i]) == key(order[i - 1]) ? places[order[i - 1]] : i;
        triangles.clear();
        bool flagged = true;
        for (int i = 0, start = 0; i < n; ++i) {
            const bool flag = points[i].flag < 0;
            if (flag && !flagged) start = i;
            flagged = flag;
            if (i - start < 2) continue;
            const bool turned = (i - start) & 1;
            const Triangle t{{turned ? i - 1 : i - 2, turned ? i - 2 : i - 1, i}};
            const int a = places[t.p[0]], b = places[t.p[1]], c = places[t.p[2]];
            if (a != b && b != c && a != c) triangles.push_back(t);
        }
    }

    Edge& edge(int p, int q) {
        int a = places[p], b = places[q];
        if (a > b) std::swap(a, b);
        for (int i = firstEdge[a]; i >= 0; i = edges[i].next) {
            if (edges[i].b == b) return edges[i];
        }
        Edge e{};
        e.a = a;
        e.b = b;
        e.next = firstEdge[a];
        firstEdge[a] = int(edges.size());
        edges.push_back(e);
        return edges.back();
    }

    bool along(int p, int q) const {
        return std::abs(points[p].v - points[q].v) < kSameTexture * 4096;
    }

    void findEdges() {
        edges.clear();
        firstEdge.assign(points.size(), -1);
        for (int pass = 0; pass < 2; ++pass) {
            for (const auto& t : triangles) {
                for (int i = 0; i < 3; ++i) {
                    const int p = t.p[i], q = t.p[(i + 1) % 3];
                    auto& e = edge(p, q);
                    if (pass) {
                        // Seen both ways. Leave it alone.
                        e.straight |= e.along != along(p, q);
                        continue;
                    }
                    ++e.uses;
                    e.along |= along(p, q);
                    e.opaque &= std::min(points[p].color[3], points[q].color[3]) > kOpaque;
                }
            }
        }
        // Where an opaque strip ends, a bank or another strip begins. A point
        // in whole units is not on a slanted line, so a cut would leave gaps.
        fixed.assign(points.size(), 0);
        for (auto& e : edges) {
            if (!e.along || e.uses != 1 || !e.opaque) continue;
            e.straight = true;
            fixed[e.a] = fixed[e.b] = 1;
        }
    }

    // Two triangles that share a diagonal, between two edges along the strip.
    // What is left over must have one such edge, or keeps its shape.
    void findPieces() {
        pieces.clear();
        pieceOf.assign(triangles.size(), -1);
        const auto corner = [&](const Triangle& t, int p, int q) {
            for (int c : t.p) {
                if (c != p && c != q) return c;
            }
            return -1;
        };
        const auto add = [&](Piece piece) {
            pieceOf[piece.triangle] = int(pieces.size());
            if (piece.partner >= 0) pieceOf[piece.partner] = int(pieces.size());
            pieces.push_back(piece);
        };
        // In a strip a triangle shares its diagonal with the next one or two.
        for (int i = 0; i < int(triangles.size()); ++i) {
            for (int side = 0; side < 3 && pieceOf[i] < 0; ++side) {
                const int p = triangles[i].p[side], q = triangles[i].p[(side + 1) % 3];
                if (along(p, q) || std::abs(points[p].u - points[q].u) <= kSameTexture * 4096) continue;
                for (int j = i + 1; j < std::min(i + 3, int(triangles.size())); ++j) {
                    const auto& t = triangles[j].p;
                    if (pieceOf[j] >= 0 || std::find(t, t + 3, p) == t + 3 || std::find(t, t + 3, q) == t + 3) continue;
                    const int d = corner(triangles[i], p, q), b = corner(triangles[j], p, q);
                    if (b < 0 || d < 0 || places[b] == places[d]) continue;
                    // Around as the triangle p, q, d: p, b, q, d. The strip
                    // runs from p to b or from b to q.
                    if (along(p, d) && along(b, q)) add({d, p, b, q, 0, 0, i, j, true});
                    else if (along(p, b) && along(d, q)) add({p, b, q, d, 0, 0, i, j, false});
                    else continue;
                    break;
                }
            }
        }
        for (int i = 0; i < int(triangles.size()); ++i) {
            if (pieceOf[i] >= 0) continue;
            const auto& t = triangles[i].p;
            int found = -1, count = 0;
            for (int k = 0; k < 3; ++k) {
                if (along(t[k], t[(k + 1) % 3])) found = k, ++count;
            }
            if (count == 1) {
                const int o = t[(found + 2) % 3];
                add({t[found], t[(found + 1) % 3], o, o, 0, 0, i, -1, false});
            } else {
                for (int k = 0; k < 3; ++k) edge(t[k], t[(k + 1) % 3]).straight = true;
            }
        }
        for (auto& piece : pieces) {
            piece.first = int(&edge(piece.a, piece.b) - edges.data());
            piece.second = piece.c == piece.d ? piece.first : int(&edge(piece.d, piece.c) - edges.data());
        }
    }

    // A curve through both ends of each edge. At a joint it heads between the
    // two edges that meet there, closer to the shorter one.
    void bend() {
        neighbours.assign(points.size(), {{-1, -1}, 0});
        for (const auto& e : edges) {
            if (!e.along) continue;
            for (int k = 0; k < 2; ++k) {
                auto& n = neighbours[k ? e.b : e.a];
                if (n.count < 2) n.place[n.count] = k ? e.a : e.b;
                ++n.count;
            }
        }
        for (auto& e : edges) {
            if (!bent(e)) continue;
            const Vec from = at(points[order[e.a]]), to = at(points[order[e.b]]), way = to - from;
            const float size = length(way);
            const Vec ahead = way * (1 / size);
            // How far the curve's direction is off the straight line at an end.
            const auto turn = [&](int place, int other, float sign) -> Vec {
                const auto& n = neighbours[place];
                if (fixed[place] || n.count != 2) return {};
                const Vec back = (at(points[order[place]]) - at(points[order[n.place[n.place[0] == other]]])) * sign;
                const float last = length(back);
                const Vec before = back * (1 / last);
                if (before.x * ahead.x + before.y * ahead.y + before.z * ahead.z < kStraightBack) return {};
                const Vec mean = ahead * last + before * size;
                return mean * (1 / length(mean)) - ahead;
            };
            const Vec start = turn(e.a, e.b, 1), end = turn(e.b, e.a, -1);
            Vec off[kSlices + 1];
            float most = 0;
            for (int i = 1; i < kSlices; ++i) {
                const float s = float(i) / kSlices;
                off[i] = (start * (s * (1 - s) * (1 - s)) - end * (s * s * (1 - s))) * size;
                off[i].y = 0;  // the water stays level
                most = std::max(most, length(off[i]));
            }
            if (most < kLeastBend) {
                e.straight = true;
                continue;
            }
            const float share = std::min(1.f, kMostBend / most);
            for (int i = 0; i <= kSlices; ++i) {
                const Vec p = from + way * (float(i) / kSlices) + off[i] * share;
                auto& to = e.points[i];
                to = {};
                to.x = int16_t(std::lround(p.x));
                to.y = int16_t(std::lround(p.y));
                to.z = int16_t(std::lround(p.z));
            }
        }
    }

    // Point i of the way from p to q. An edge that is not cut has only its ends.
    Point slice(const Edge& e, int p, int q, int i) const {
        if (!bent(e)) return points[2 * i > kSlices ? q : p];
        if (!i || i == kSlices) return points[i ? q : p];
        const Point &a = points[p], &b = points[q];
        Point out = e.points[places[p] == e.a ? i : kSlices - i];
        const auto mix = [&](float x, float y) { return std::lround(x + (y - x) * i / kSlices); };
        out.u = int16_t(mix(a.u, b.u));
        out.v = int16_t(mix(a.v, b.v));
        for (int k = 0; k < 4; ++k) out.color[k] = uint8_t(mix(a.color[k], b.color[k]));
        return out;
    }

    static Vec normal(const Point& a, const Point& b, const Point& c) {
        const Vec p = at(b) - at(a), q = at(c) - at(a);
        return {p.y * q.z - p.z * q.y, p.z * q.x - p.x * q.z, p.x * q.y - p.y * q.x};
    }

    // A slice that turned over would show the strip on top of itself.
    bool folds(const Piece& piece) const {
        const auto& t = triangles[piece.triangle].p;
        const Vec up = normal(points[t[0]], points[t[1]], points[t[2]]);
        const auto over = [&](const Point& a, const Point& b, const Point& c) {
            const Vec n = normal(a, b, c);
            return n.x * up.x + n.y * up.y + n.z * up.z < 0;
        };
        const auto &first = edges[piece.first], &second = edges[piece.second];
        for (int i = 0; i < kSlices; ++i) {
            const Point a = slice(first, piece.a, piece.b, i), b = slice(first, piece.a, piece.b, i + 1);
            const bool corner = piece.partner < 0;
            const Point d = corner ? points[piece.d] : slice(second, piece.d, piece.c, i);
            const Point c = corner ? points[piece.d] : slice(second, piece.d, piece.c, i + 1);
            if (over(d, a, c) || over(c, a, b)) return true;
        }
        return false;
    }

    void straightenFolds(Result& result) {
        for (bool again = true; again;) {
            again = false;
            for (const auto& piece : pieces) {
                if ((!bent(edges[piece.first]) && !bent(edges[piece.second])) || !folds(piece)) continue;
                for (int e : {piece.first, piece.second}) {
                    if (!bent(edges[e])) continue;
                    edges[e].straight = again = true;
                    ++result.folded;
                }
            }
        }
    }

    static bool same(const Point& a, const Point& b) {
        return !std::memcmp(&a.x, &b.x, 6) && !std::memcmp(&a.u, &b.u, 8);
    }

    // Two points across the strip at a time. They go on from the last two where
    // they can, and a new strip starts with two flagged points.
    void begin(const Point& a, const Point& b) {
        const size_t n = strip.size();
        if (n - start >= 2 && !((n - start) & 1) && same(strip[n - 2], a) && same(strip[n - 1], b)) return;
        start = n;
        strip.push_back(a);
        strip.push_back(b);
        strip[n].flag = strip[n + 1].flag = int16_t(0x8000);
    }
    void add(const Point& p) {
        strip.push_back(p);
        strip.back().flag = 0;
    }

    void emit() {
        strip.clear();
        start = 0;
        for (int i = 0; i < int(triangles.size()); ++i) {
            const auto& t = triangles[i].p;
            if (pieceOf[i] < 0) {
                begin(points[t[0]], points[t[1]]);
                add(points[t[2]]);
                continue;
            }
            const auto& [a, b, c, d, one, two, triangle, partner, fromB] = pieces[pieceOf[i]];
            if (triangle != i) continue;  // drawn with its partner
            const auto &first = edges[one], &second = edges[two];
            if (!bent(first) && !bent(second)) {
                // The same triangles as before.
                begin(points[fromB ? a : d], points[fromB ? b : a]);
                if (partner >= 0) add(points[fromB ? d : c]);
                add(points[fromB ? c : b]);
                continue;
            }
            for (int s = 0; s <= kSlices; ++s) {
                const Point left = partner < 0 ? points[d] : slice(second, d, c, s);
                const Point right = slice(first, a, b, s);
                if (!s) {
                    begin(left, right);
                } else {
                    add(left);
                    add(right);
                }
            }
        }
    }

    void write(const uint8_t* file, uint8_t* out) const {
        const uint32_t n = uint32_t(strip.size());
        const uint32_t uv = kArrays + 8 * n, color = uv + 4 * n;
        std::memcpy(out, file, kBlock + kArrays);
        std::memcpy(out + kBlock + 8, &uv, 4);
        std::memcpy(out + kBlock + 0xC, &color, 4);
        const uint16_t count = uint16_t(n);
        std::memcpy(out + kBlock + 0x14, &count, 2);
        for (uint32_t i = 0; i < n; ++i) {
            std::memcpy(out + kBlock + kArrays + 8 * i, &strip[i], 8);
            std::memcpy(out + kBlock + uv + 4 * i, &strip[i].u, 4);
            std::memcpy(out + kBlock + color + 4 * i, strip[i].color, 4);
        }
    }

    struct Neighbours { int place[2]; int count; };
    std::vector<Neighbours> neighbours;
    size_t start = 0;
    static constexpr float kStraightBack = -.1736482f;  // the cosine of kSharpest
};

}  // namespace shore_curves
