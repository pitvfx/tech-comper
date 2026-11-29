#include "tc/expr/path.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <list>
#include <map>
#include <mutex>

#include "tc/expr/kernel_args.h"

// Part of tc_expr, compiled with -ffp-contract=off: the arithmetic below is the definition of
// draw(), fill() and the other path functions.
namespace tc::expr {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kFlatness = 0.05;  // pixels: how far a flattened piece may stray from the cubic
constexpr int kMaxDepth = 8;        // at most 2^8 = 256 pieces per cubic

struct Pt {
    double x, y;
};

double lineDistance(Pt p, Pt a, Pt b) {  // from p to the infinite line through a, b (a == b: to a)
    const double dx = b.x - a.x, dy = b.y - a.y;
    const double len = std::sqrt(dx * dx + dy * dy);
    if (len == 0.0) return std::sqrt((p.x - a.x) * (p.x - a.x) + (p.y - a.y) * (p.y - a.y));
    return std::fabs((p.x - a.x) * dy - (p.y - a.y) * dx) / len;
}

// Appends the cubic's points after p0 (p3 last), subdividing at t = 1/2 until both inner control
// points lie within kFlatness of the chord.
void flatten(Pt p0, Pt p1, Pt p2, Pt p3, int depth, std::vector<Pt>& out) {
    if (depth >= kMaxDepth || (lineDistance(p1, p0, p3) <= kFlatness && lineDistance(p2, p0, p3) <= kFlatness)) {
        out.push_back(p3);
        return;
    }
    auto mid = [](Pt a, Pt b) { return Pt{(a.x + b.x) * 0.5, (a.y + b.y) * 0.5}; };
    const Pt a = mid(p0, p1), b = mid(p1, p2), c = mid(p2, p3);
    const Pt d = mid(a, b), e = mid(b, c);
    const Pt m = mid(d, e);
    flatten(p0, a, d, m, depth + 1, out);
    flatten(m, e, c, p3, depth + 1, out);
}

// The squared distance (searches compare these; sqrt is monotonic, so sqrt of the smallest is the
// smallest distance, the same bits as comparing distances).
double segDistance2(double px, double py, const PathData::Seg& s) {
    const double vx = s.x1 - s.x0, vy = s.y1 - s.y0;
    const double wx = px - s.x0, wy = py - s.y0;
    const double l2 = vx * vx + vy * vy;
    double t = l2 > 0.0 ? (wx * vx + wy * vy) / l2 : 0.0;
    t = std::clamp(t, 0.0, 1.0);
    const double dx = wx - t * vx, dy = wy - t * vy;
    return dx * dx + dy * dy;
}

double segDistance(double px, double py, const PathData::Seg& s) {
    const double vx = s.x1 - s.x0, vy = s.y1 - s.y0;
    const double wx = px - s.x0, wy = py - s.y0;
    const double l2 = vx * vx + vy * vy;
    double t = l2 > 0.0 ? (wx * vx + wy * vy) / l2 : 0.0;
    t = std::clamp(t, 0.0, 1.0);
    const double dx = wx - t * vx, dy = wy - t * vy;
    return std::sqrt(dx * dx + dy * dy);
}

// The part of segment s within arc lengths [a, b] (false if none).
bool clipSeg(const PathData::Seg& s, double a, double b, PathData::Seg& out) {
    const double e = s.s0 + s.len;
    if (e < a || s.s0 > b) return false;
    out = s;
    if (s.len <= 0.0) return true;
    const double f0 = std::max(0.0, (a - s.s0) / s.len), f1 = std::min(1.0, (b - s.s0) / s.len);
    out.x0 = s.x0 + (s.x1 - s.x0) * f0;
    out.y0 = s.y0 + (s.y1 - s.y0) * f0;
    out.x1 = s.x0 + (s.x1 - s.x0) * f1;
    out.y1 = s.y0 + (s.y1 - s.y0) * f1;
    return true;
}

}  // namespace

PathData buildPath(std::span<const double> v, bool closed) {
    PathData p;
    p.closed = closed;
    const int n = static_cast<int>(v.size() / 6);
    if (n == 0) return p;
    auto at = [&](int i) { return Pt{v[std::size_t(i) * 6], v[std::size_t(i) * 6 + 1]}; };
    std::vector<Pt> pts{at(0)};
    if (n == 1) {
        pts.push_back(at(0));  // a dot: one zero-length segment
    } else {
        const int pieces = closed ? n : n - 1;
        for (int i = 0; i < pieces; ++i) {
            const int j = (i + 1) % n;
            const Pt a = at(i), b = at(j);
            const Pt c1{a.x + v[std::size_t(i) * 6 + 4], a.y + v[std::size_t(i) * 6 + 5]};
            const Pt c2{b.x + v[std::size_t(j) * 6 + 2], b.y + v[std::size_t(j) * 6 + 3]};
            flatten(a, c1, c2, b, 0, pts);
        }
    }
    double s = 0.0;
    for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
        const double dx = pts[i + 1].x - pts[i].x, dy = pts[i + 1].y - pts[i].y;
        const double len = std::sqrt(dx * dx + dy * dy);
        p.segs.push_back({pts[i].x, pts[i].y, pts[i + 1].x, pts[i + 1].y, s, len});
        s += len;
    }
    p.length = s;
    if (!closed && n >= 2) {
        p.closing = {pts.back().x, pts.back().y, pts.front().x, pts.front().y, 0.0, 0.0};
        p.hasClosing = true;
    }
    // The box and the grid.
    p.bx1 = p.by1 = kInf;
    p.bx2 = p.by2 = -kInf;
    for (const auto& g : p.segs) {
        p.bx1 = std::min({p.bx1, g.x0, g.x1});
        p.by1 = std::min({p.by1, g.y0, g.y1});
        p.bx2 = std::max({p.bx2, g.x0, g.x1});
        p.by2 = std::max({p.by2, g.y0, g.y1});
    }
    if (!(p.bx1 <= p.bx2 && p.by1 <= p.by2) || !std::isfinite(p.bx2 - p.bx1) || !std::isfinite(p.by2 - p.by1)) {
        p.nx = p.ny = 0;  // non-finite points: no grid, queries see nothing
        p.segs.clear();
        p.length = 0.0;
        return p;
    }
    const double w = p.bx2 - p.bx1, h = p.by2 - p.by1;
    p.cell = std::max(16.0, std::max(w, h) / 256.0);  // at most ~256 x 256 cells
    p.gx = p.bx1;
    p.gy = p.by1;
    p.nx = static_cast<int>(w / p.cell) + 1;
    p.ny = static_cast<int>(h / p.cell) + 1;
    auto cellOf = [&](double x, double y, int& cx, int& cy) {
        cx = std::clamp(static_cast<int>(std::floor((x - p.gx) / p.cell)), 0, p.nx - 1);
        cy = std::clamp(static_cast<int>(std::floor((y - p.gy) / p.cell)), 0, p.ny - 1);
    };
    // Cells: counts, then the lists.
    p.cellStart.assign(std::size_t(p.nx) * std::size_t(p.ny) + 1, 0);
    auto forCells = [&](const PathData::Seg& g, auto&& f) {
        int ax, ay, bx, by;
        cellOf(std::min(g.x0, g.x1), std::min(g.y0, g.y1), ax, ay);
        cellOf(std::max(g.x0, g.x1), std::max(g.y0, g.y1), bx, by);
        for (int cy = ay; cy <= by; ++cy)
            for (int cx = ax; cx <= bx; ++cx) f(std::size_t(cy) * std::size_t(p.nx) + std::size_t(cx));
    };
    for (const auto& g : p.segs) forCells(g, [&](std::size_t c) { ++p.cellStart[c + 1]; });
    for (std::size_t c = 1; c < p.cellStart.size(); ++c) p.cellStart[c] += p.cellStart[c - 1];
    p.cellSegs.resize(p.cellStart.back());
    {
        std::vector<std::uint32_t> fill(p.cellStart.begin(), p.cellStart.end() - 1);
        for (std::uint32_t i = 0; i < p.segs.size(); ++i) forCells(p.segs[i], [&](std::size_t c) { p.cellSegs[fill[c]++] = i; });
    }
    // The tree: halves of the segment range down to 8 segments (balanced: depth <= 32).
    {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> todo;
        auto make = [&](std::uint32_t b, std::uint32_t e) {
            PathData::Node nd{kInf, kInf, -kInf, -kInf, b, e, -1, -1};
            for (std::uint32_t i = b; i < e; ++i) {
                const auto& g = p.segs[i];
                nd.x1 = std::min({nd.x1, g.x0, g.x1});
                nd.y1 = std::min({nd.y1, g.y0, g.y1});
                nd.x2 = std::max({nd.x2, g.x0, g.x1});
                nd.y2 = std::max({nd.y2, g.y0, g.y1});
            }
            p.tree.push_back(nd);
            return static_cast<std::int32_t>(p.tree.size() - 1);
        };
        std::vector<std::int32_t> stack{make(0, static_cast<std::uint32_t>(p.segs.size()))};
        while (!stack.empty()) {
            const std::int32_t i = stack.back();
            stack.pop_back();
            const std::uint32_t b = p.tree[std::size_t(i)].begin, e = p.tree[std::size_t(i)].end;
            if (e - b <= 8) continue;
            const std::uint32_t m = b + (e - b) / 2;
            const std::int32_t l = make(b, m), r = make(m, e);
            p.tree[std::size_t(i)].left = l;
            p.tree[std::size_t(i)].right = r;
            stack.push_back(l);
            stack.push_back(r);
        }
    }
    // Rows of the filled outline (segs, plus the closing segment of an open path).
    const bool closing = p.hasClosing;
    p.rowStart.assign(std::size_t(p.ny) + 1, 0);
    auto forRows = [&](const PathData::Seg& g, auto&& f) {
        int ax, ay, bx, by;
        cellOf(g.x0, std::min(g.y0, g.y1), ax, ay);
        cellOf(g.x0, std::max(g.y0, g.y1), bx, by);
        for (int cy = ay; cy <= by; ++cy) f(std::size_t(cy));
    };
    for (const auto& g : p.segs) forRows(g, [&](std::size_t r) { ++p.rowStart[r + 1]; });
    if (closing) forRows(p.closing, [&](std::size_t r) { ++p.rowStart[r + 1]; });
    for (std::size_t r = 1; r < p.rowStart.size(); ++r) p.rowStart[r] += p.rowStart[r - 1];
    p.rowSegs.resize(p.rowStart.back());
    {
        std::vector<std::uint32_t> fill(p.rowStart.begin(), p.rowStart.end() - 1);
        for (std::uint32_t i = 0; i < p.segs.size(); ++i) forRows(p.segs[i], [&](std::size_t r) { p.rowSegs[fill[r]++] = i; });
        if (closing) forRows(p.closing, [&](std::size_t r) { p.rowSegs[fill[r]++] = static_cast<std::uint32_t>(p.segs.size()); });
    }
    return p;
}

double PathData::distance(double px, double py, double reach, double s0, double s1) const {
    if (segs.empty() || !(reach >= 0.0)) return kInf;
    if (px < bx1 - reach || px > bx2 + reach || py < by1 - reach || py > by2 + reach) return kInf;
    const int ax = std::clamp(static_cast<int>(std::floor((px - reach - gx) / cell)), 0, nx - 1);
    const int bx = std::clamp(static_cast<int>(std::floor((px + reach - gx) / cell)), 0, nx - 1);
    const int ay = std::clamp(static_cast<int>(std::floor((py - reach - gy) / cell)), 0, ny - 1);
    const int by = std::clamp(static_cast<int>(std::floor((py + reach - gy) / cell)), 0, ny - 1);
    const bool clip = s0 > 0.0 || s1 < length;
    double best = kInf;
    for (int cy = ay; cy <= by; ++cy)
        for (int cx = ax; cx <= bx; ++cx) {
            const std::size_t c = std::size_t(cy) * std::size_t(nx) + std::size_t(cx);
            for (std::uint32_t k = cellStart[c]; k < cellStart[c + 1]; ++k) {
                const Seg& g = segs[cellSegs[k]];
                if (!clip) {
                    best = std::min(best, segDistance(px, py, g));
                    continue;
                }
                Seg part;
                if (clipSeg(g, s0, s1, part)) best = std::min(best, segDistance(px, py, part));
            }
        }
    return best;
}

double PathData::distanceUnbounded(double px, double py) const {
    if (segs.empty() || tree.empty()) return kInf;
    auto boxDistance = [&](const Node& n) {  // squared
        const double dx = std::max({n.x1 - px, 0.0, px - n.x2}), dy = std::max({n.y1 - py, 0.0, py - n.y2});
        return dx * dx + dy * dy;
    };
    double best = kInf;  // squared
    std::int32_t stack[64];
    int top = 0;
    stack[top++] = 0;
    while (top > 0) {
        const Node& n = tree[std::size_t(stack[--top])];
        if (boxDistance(n) >= best) continue;
        if (n.left < 0) {
            for (std::uint32_t i = n.begin; i < n.end; ++i) best = std::min(best, segDistance2(px, py, segs[i]));
            continue;
        }
        // The nearer child is searched first (pushed last).
        const bool leftFirst = boxDistance(tree[std::size_t(n.left)]) <= boxDistance(tree[std::size_t(n.right)]);
        stack[top++] = leftFirst ? n.right : n.left;
        stack[top++] = leftFirst ? n.left : n.right;
    }
    return std::sqrt(best);
}

int PathData::winding(double px, double py) const {
    if (segs.empty() || ny == 0 || py < by1 || py > by2) return 0;
    const int r = std::clamp(static_cast<int>(std::floor((py - gy) / cell)), 0, ny - 1);
    int w = 0;
    for (std::uint32_t k = rowStart[std::size_t(r)]; k < rowStart[std::size_t(r) + 1]; ++k) {
        const Seg& g = rowSegs[k] == segs.size() ? closing : segs[rowSegs[k]];
        const double left = (g.x1 - g.x0) * (py - g.y0) - (px - g.x0) * (g.y1 - g.y0);
        if (g.y0 <= py) {
            if (g.y1 > py && left > 0.0) ++w;
        } else if (g.y1 <= py && left < 0.0) {
            --w;
        }
    }
    return w;
}

float drawCoverage(const PathData* p, double px, double py, double width, double softness, double t0, double t1) {
    if (!p || p->segs.empty() || !(t0 <= t1) || !(width >= 0.0)) return 0.0f;
    const double soft = softness > 0.0 ? softness : 0.0, half = width * 0.5;
    const double s0 = std::clamp(t0, 0.0, 1.0) * p->length, s1 = std::clamp(t1, 0.0, 1.0) * p->length;
    const double d = p->distance(px, py, half + soft * 0.5, s0, s1);
    if (!(d < kInf)) return 0.0f;
    if (soft == 0.0) return d <= half ? 1.0f : 0.0f;
    return static_cast<float>(std::clamp(0.5 + (half - d) / soft, 0.0, 1.0));
}

float fillCoverage(const PathData* p, double px, double py, double softness) {
    if (!p || p->segs.empty()) return 0.0f;
    const bool inside = p->winding(px, py) != 0;
    if (!(softness > 0.0)) return inside ? 1.0f : 0.0f;
    const double reach = softness * 0.5;
    double d = p->distance(px, py, reach, 0.0, p->length);
    if (p->hasClosing) d = std::min(d, segDistance(px, py, p->closing));
    if (!(d <= reach)) return inside ? 1.0f : 0.0f;
    const double sd = inside ? d : -d;
    return static_cast<float>(std::clamp(0.5 + sd / softness, 0.0, 1.0));
}

float signedDistance(const PathData* p, double px, double py) {
    if (!p || p->segs.empty()) return std::numeric_limits<float>::infinity();
    const double d = p->distanceUnbounded(px, py);
    return static_cast<float>(p->closed && p->winding(px, py) != 0 ? -d : d);
}

namespace {
// The segment holding arc length s, and the fraction along it.
const PathData::Seg* locate(const PathData& p, double t, double& f) {
    if (p.segs.empty()) return nullptr;
    if (p.closed) t = t - std::floor(t);
    else t = std::clamp(t, 0.0, 1.0);
    const double s = t * p.length;
    auto it = std::upper_bound(p.segs.begin(), p.segs.end(), s, [](double v, const PathData::Seg& g) { return v < g.s0; });
    const PathData::Seg& g = it == p.segs.begin() ? p.segs.front() : *(it - 1);
    f = g.len > 0.0 ? std::clamp((s - g.s0) / g.len, 0.0, 1.0) : 0.0;
    return &g;
}
}  // namespace

void pointAt(const PathData* p, double t, float* out) {
    out[0] = out[1] = 0.0f;
    if (!p || p->segs.empty()) return;
    if (t != t) {
        out[0] = out[1] = std::numeric_limits<float>::quiet_NaN();
        return;
    }
    double f = 0.0;
    const PathData::Seg* g = locate(*p, t, f);
    out[0] = static_cast<float>(g->x0 + (g->x1 - g->x0) * f);
    out[1] = static_cast<float>(g->y0 + (g->y1 - g->y0) * f);
}

void tangentAt(const PathData* p, double t, float* out) {
    out[0] = out[1] = 0.0f;
    if (!p || p->segs.empty()) return;
    if (t != t) {
        out[0] = out[1] = std::numeric_limits<float>::quiet_NaN();
        return;
    }
    double f = 0.0;
    const PathData::Seg* g = locate(*p, t, f);
    if (!(g->len > 0.0)) return;
    out[0] = static_cast<float>((g->x1 - g->x0) / g->len);
    out[1] = static_cast<float>((g->y1 - g->y0) / g->len);
}

// --- the cache ---

namespace {
struct Cache {
    std::mutex m;
    using KeyT = std::pair<std::vector<double>, bool>;
    std::list<KeyT> lru;  // most recent first
    std::map<KeyT, std::pair<std::shared_ptr<const PathData>, std::list<KeyT>::iterator>> map;
    static constexpr std::size_t kCapacity = 64;
};
Cache& cache() {
    static Cache c;
    return c;
}
}  // namespace

std::shared_ptr<const PathData> pathData(std::span<const double> points, bool closed) {
    Cache& c = cache();
    Cache::KeyT key{std::vector<double>(points.begin(), points.end()), closed};
    {
        std::lock_guard lock(c.m);
        if (auto it = c.map.find(key); it != c.map.end()) {
            c.lru.splice(c.lru.begin(), c.lru, it->second.second);
            return it->second.first;
        }
    }
    auto built = std::make_shared<const PathData>(buildPath(points, closed));
    std::lock_guard lock(c.m);
    if (auto it = c.map.find(key); it != c.map.end()) return it->second.first;  // another thread built it
    c.lru.push_front(key);
    c.map.emplace(std::move(key), std::make_pair(built, c.lru.begin()));
    while (c.map.size() > Cache::kCapacity) {
        c.map.erase(c.lru.back());
        c.lru.pop_back();
    }
    return built;
}

// --- the kernels' entry points ---

namespace {
const PathData* site(const KernelArgs* a, std::int32_t s) {
    return a->paths && s >= 0 ? static_cast<const PathData*>(a->paths[s]) : nullptr;
}
}  // namespace

float pathDraw(const KernelArgs* a, std::int32_t s, float px, float py, float width, float softness, float t0, float t1) {
    return drawCoverage(site(a, s), px, py, width, softness, t0, t1);
}
float pathFill(const KernelArgs* a, std::int32_t s, float px, float py, float softness) { return fillCoverage(site(a, s), px, py, softness); }
float pathDistance(const KernelArgs* a, std::int32_t s, float px, float py) { return signedDistance(site(a, s), px, py); }
void pathAt(const KernelArgs* a, std::int32_t s, float t, float* out) { pointAt(site(a, s), t, out); }
void pathTangent(const KernelArgs* a, std::int32_t s, float t, float* out) { tangentAt(site(a, s), t, out); }
float pathLength(const KernelArgs* a, std::int32_t s) {
    const PathData* p = site(a, s);
    return p ? static_cast<float>(p->length) : 0.0f;
}

}  // namespace tc::expr
