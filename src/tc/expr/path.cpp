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

// Appends the cubic's points after p0 (p3 last) and their parameters (ta .. tb), subdividing at
// t = 1/2 until both inner control points lie within kFlatness of the chord.
void flatten(Pt p0, Pt p1, Pt p2, Pt p3, double ta, double tb, int depth, std::vector<Pt>& out, std::vector<double>& ts) {
    if (depth >= kMaxDepth || (lineDistance(p1, p0, p3) <= kFlatness && lineDistance(p2, p0, p3) <= kFlatness)) {
        out.push_back(p3);
        ts.push_back(tb);
        return;
    }
    auto mid = [](Pt a, Pt b) { return Pt{(a.x + b.x) * 0.5, (a.y + b.y) * 0.5}; };
    const Pt a = mid(p0, p1), b = mid(p1, p2), c = mid(p2, p3);
    const Pt d = mid(a, b), e = mid(b, c);
    const Pt m = mid(d, e);
    const double tm = (ta + tb) * 0.5;
    flatten(p0, a, d, m, ta, tm, depth + 1, out, ts);
    flatten(m, e, c, p3, tm, tb, depth + 1, out, ts);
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
    const ShapeSpec one{static_cast<std::int32_t>(v.size() / kPathStride), closed};
    return buildPath(v, std::span<const ShapeSpec>(&one, v.size() >= kPathStride ? 1 : 0));
}

PathData buildPath(std::span<const double> v, std::span<const ShapeSpec> shapeSpecs) {
    PathData p;
    constexpr std::size_t S = kPathStride;
    const int total = static_cast<int>(v.size() / S);
    auto at = [&](int i) { return Pt{v[std::size_t(i) * S], v[std::size_t(i) * S + 1]}; };
    auto widthOf = [&](int i) { return std::max(0.0, v[std::size_t(i) * S + 6]); };
    auto featherOf = [&](int i) { return v[std::size_t(i) * S + 7]; };
    p.closed = true;
    double s = 0.0;  // arc length so far, through the shapes end to end
    int first = 0;   // the shape's first point
    bool anyPoint = false;
    for (const ShapeSpec& spec : shapeSpecs) {
        const int n = std::min<int>(spec.points, total - first);
        if (n <= 0) continue;
        const bool shapeClosed = spec.closed;
        p.closed = p.closed && shapeClosed;
        auto pt = [&](int i) { return at(first + i); };
        auto wd = [&](int i) { return widthOf(first + i); };
        auto fe = [&](int i) { return featherOf(first + i); };
        auto num = [&](int i, int c) { return v[std::size_t(first + i) * S + std::size_t(c)]; };
        // Flattened vertices with the width and feather there (linear in the cubic's parameter
        // between its points), and which Bezier point each piece starts at.
        std::vector<Pt> pts{pt(0)};
        std::vector<double> ws{wd(0)}, fs{fe(0)};
        std::vector<std::size_t> pointStart{0};  // pointStart[i]: the index in pts of Bezier point i
        if (n == 1) {
            pts.push_back(pt(0));  // a dot: one zero-length segment
            ws.push_back(wd(0));
            fs.push_back(fe(0));
        } else {
            const int pieces = shapeClosed ? n : n - 1;
            for (int i = 0; i < pieces; ++i) {
                const int j = (i + 1) % n;
                const Pt a = pt(i), b = pt(j);
                const Pt c1{a.x + num(i, 4), a.y + num(i, 5)};
                const Pt c2{b.x + num(j, 2), b.y + num(j, 3)};
                std::vector<double> ts;
                flatten(a, c1, c2, b, 0.0, 1.0, 0, pts, ts);
                for (std::size_t k = 0; k < ts.size(); ++k) {
                    ws.push_back(wd(i) + (wd(j) - wd(i)) * ts[k]);
                    fs.push_back(fe(i) + (fe(j) - fe(i)) * ts[k]);
                }
                if (i + 1 < n) pointStart.push_back(pts.size() - 1);  // point j's vertex (the last pushed)
            }
        }
        PathData::Shape sh;
        sh.segBegin = static_cast<std::uint32_t>(p.segs.size());
        sh.s0 = s;
        sh.closed = shapeClosed;
        const std::uint32_t shapeIndex = static_cast<std::uint32_t>(p.shapes.size());
        for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
            const double dx = pts[i + 1].x - pts[i].x, dy = pts[i + 1].y - pts[i].y;
            const double len = std::sqrt(dx * dx + dy * dy);
            PathData::Seg g{pts[i].x, pts[i].y, pts[i + 1].x, pts[i + 1].y, s, len, ws[i], ws[i + 1], fs[i], fs[i + 1]};
            g.shape = shapeIndex;
            p.segs.push_back(g);
            s += len;
        }
        sh.segEnd = static_cast<std::uint32_t>(p.segs.size());
        sh.length = s - sh.s0;
        p.shapes.push_back(sh);
        if (!anyPoint) p.minWidth = wd(0);
        anyPoint = true;
        for (int i = 0; i < n; ++i) {
            p.minWidth = std::min(p.minWidth, wd(i));
            p.maxWidth = std::max(p.maxWidth, wd(i));
            p.maxFeather = std::max(p.maxFeather, std::fabs(fe(i)));
        }
        if (!shapeClosed && n >= 2) {
            PathData::Seg c{pts.back().x, pts.back().y, pts.front().x, pts.front().y, 0.0, 0.0, wd(n - 1), wd(0), fe(n - 1), fe(0)};
            c.shape = shapeIndex;
            p.closings.push_back(c);
        }
        // Corners: Bezier points where the curve's tangents in and out differ by more than ~1
        // degree (interior ones; on a closed shape every point). Their segment ends are cut flat
        // for miter and bevel joins, which add the corner's wedge. Indices local to the shape.
        const std::size_t base = sh.segBegin, count = sh.segEnd - sh.segBegin;
        if (n >= 2 && count > 0) {
            auto seg = [&](std::size_t k) -> PathData::Seg& { return p.segs[base + k]; };
            auto unit = [](double x, double y, double& ux, double& uy) {
                const double l = std::sqrt(x * x + y * y);
                if (!(l > 0.0)) return false;
                ux = x / l, uy = y / l;
                return true;
            };
            for (int i = shapeClosed ? 0 : 1; i < (shapeClosed ? n : n - 1); ++i) {
                const std::size_t vtx = pointStart[std::size_t(i)];
                // Incoming: the segment ending at vtx (for point 0 of a closed shape, the last one).
                const std::size_t in = vtx == 0 ? count - 1 : vtx - 1, out = vtx;
                if (out >= count) continue;
                // Skip zero-length neighbours: walk to the nearest segments with a length.
                std::size_t a = in, b = out;
                for (std::size_t k = 0; k < count && !(seg(a).len > 0.0); ++k) a = a == 0 ? count - 1 : a - 1;
                for (std::size_t k = 0; k < count && !(seg(b).len > 0.0); ++k) b = (b + 1) % count;
                PathData::Corner c{};
                // The curve's tangents at point i (from the Bezier, not the flattened pieces, which
                // turn a little everywhere): -in handle and out handle, or towards the neighbouring
                // control point / point when a handle is zero.
                const int prev = (i - 1 + n) % n, next = (i + 1) % n;
                const Pt P = pt(i);
                bool okIn = unit(-num(i, 2), -num(i, 3), c.ux, c.uy);
                if (!okIn) okIn = unit(P.x - (pt(prev).x + num(prev, 4)), P.y - (pt(prev).y + num(prev, 5)), c.ux, c.uy);
                if (!okIn) okIn = unit(P.x - pt(prev).x, P.y - pt(prev).y, c.ux, c.uy);
                bool okOut = unit(num(i, 4), num(i, 5), c.vx, c.vy);
                if (!okOut) okOut = unit(pt(next).x + num(next, 2) - P.x, pt(next).y + num(next, 3) - P.y, c.vx, c.vy);
                if (!okOut) okOut = unit(pt(next).x - P.x, pt(next).y - P.y, c.vx, c.vy);
                if (!okIn || !okOut) continue;
                if (c.ux * c.vx + c.uy * c.vy > 0.99985) continue;  // within ~1 degree: smooth
                // The wedge follows the flattened pieces either side (so it meets their flat ends).
                if (!unit(seg(a).x1 - seg(a).x0, seg(a).y1 - seg(a).y0, c.ux, c.uy)) continue;
                if (!unit(seg(b).x1 - seg(b).x0, seg(b).y1 - seg(b).y0, c.vx, c.vy)) continue;
                c.x = seg(out).x0;
                c.y = seg(out).y0;
                c.w = wd(i);
                c.s = seg(out).s0;
                c.shape = shapeIndex;
                p.corners.push_back(c);
                seg(in).cornerEnd = true;
                seg(out).cornerStart = true;
            }
        }
        first += n;
    }
    p.length = s;
    if (p.shapes.empty()) {
        p.closed = false;
        return p;
    }
    p.ends.reserve(p.segs.size() * 4);
    for (const auto& g : p.segs) p.ends.insert(p.ends.end(), {g.x0, g.y0, g.x1, g.y1});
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
        p.shapes.clear();
        p.closings.clear();
        p.corners.clear();
        p.closed = false;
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
    // Rows of the filled outline (segs, plus the closing segments of open shapes).
    p.outlineEnds = p.ends;
    for (const auto& g : p.closings) p.outlineEnds.insert(p.outlineEnds.end(), {g.x0, g.y0, g.x1, g.y1});
    p.rowStart.assign(std::size_t(p.ny) + 1, 0);
    auto forRows = [&](const PathData::Seg& g, auto&& f) {
        int ax, ay, bx, by;
        cellOf(g.x0, std::min(g.y0, g.y1), ax, ay);
        cellOf(g.x0, std::max(g.y0, g.y1), bx, by);
        for (int cy = ay; cy <= by; ++cy) f(std::size_t(cy));
    };
    for (const auto& g : p.segs) forRows(g, [&](std::size_t r) { ++p.rowStart[r + 1]; });
    for (const auto& g : p.closings) forRows(g, [&](std::size_t r) { ++p.rowStart[r + 1]; });
    for (std::size_t r = 1; r < p.rowStart.size(); ++r) p.rowStart[r] += p.rowStart[r - 1];
    p.rowSegs.resize(p.rowStart.back());
    {
        std::vector<std::uint32_t> fill(p.rowStart.begin(), p.rowStart.end() - 1);
        for (std::uint32_t i = 0; i < p.segs.size(); ++i) forRows(p.segs[i], [&](std::size_t r) { p.rowSegs[fill[r]++] = i; });
        for (std::size_t k = 0; k < p.closings.size(); ++k)
            forRows(p.closings[k], [&](std::size_t r) { p.rowSegs[fill[r]++] = static_cast<std::uint32_t>(p.segs.size() + k); });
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
                if (!clip) {
                    const double* e = ends.data() + std::size_t(cellSegs[k]) * 4;
                    const double vx = e[2] - e[0], vy = e[3] - e[1], wx = px - e[0], wy = py - e[1];
                    const double l2 = vx * vx + vy * vy;
                    const double t = l2 > 0.0 ? std::clamp((wx * vx + wy * vy) / l2, 0.0, 1.0) : 0.0;
                    const double dx = wx - t * vx, dy = wy - t * vy;
                    best = std::min(best, dx * dx + dy * dy);  // squared: one sqrt at the end
                    continue;
                }
                Seg part;
                if (clipSeg(segs[cellSegs[k]], s0, s1, part)) best = std::min(best, segDistance2(px, py, part));
            }
        }
    return std::sqrt(best);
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
        const double* e = outlineEnds.data() + std::size_t(rowSegs[k]) * 4;
        const double x0 = e[0], y0 = e[1], x1 = e[2], y1 = e[3];
        const double left = (x1 - x0) * (py - y0) - (px - x0) * (y1 - y0);
        if (y0 <= py) {
            if (y1 > py && left > 0.0) ++w;
        } else if (y1 <= py && left < 0.0) {
            --w;
        }
    }
    return w;
}

namespace {

// The stroke's "margin" at (px, py) for one piece of a segment (x0, y0) -> (x1, y1): positive
// inside the stroke (how far inside), negative outside. Radii r0 / r1 at its ends (linear
// between). Each end is round (a disc: the union of discs gives round joins and caps), butt
// (cut flat at the end) or square (cut flat half a width beyond it).
enum class End : std::uint8_t { Round, Butt, Square };
double pieceMargin(double px, double py, double x0, double y0, double x1, double y1, double r0, double r1, End e0, End e1) {
    const double vx = x1 - x0, vy = y1 - y0;
    const double len = std::sqrt(vx * vx + vy * vy);
    const double wx = px - x0, wy = py - y0;
    if (!(len > 0.0)) {  // a dot
        if (e0 == End::Round) return r0 - std::sqrt(wx * wx + wy * wy);
        if (e0 == End::Square) return std::min(r0 - std::fabs(wx), r0 - std::fabs(wy));
        return -kInf;
    }
    const double ux = vx / len, uy = vy / len;
    const double along = wx * ux + wy * uy, perp = std::fabs(wx * uy - wy * ux);
    if (along < 0.0) {
        if (e0 == End::Round) return r0 - std::sqrt(wx * wx + wy * wy);
        return std::min(r0 - perp, e0 == End::Butt ? along : along + r0);
    }
    if (along > len) {
        if (e1 == End::Round) {
            const double ex = px - x1, ey = py - y1;
            return r1 - std::sqrt(ex * ex + ey * ey);
        }
        return std::min(r1 - perp, e1 == End::Butt ? len - along : len - along + r1);
    }
    const double r = r0 + (r1 - r0) * (along / len);
    return r - perp;
}

// A convex polygon's margin (positive inside: the distance to its nearest edge line).
double polygonMargin(double px, double py, const double* xs, const double* ys, int n) {
    double area = 0.0;
    for (int i = 0; i < n; ++i) {
        const int j = (i + 1) % n;
        area += xs[i] * ys[j] - xs[j] * ys[i];
    }
    if (area == 0.0) return -kInf;
    const double orient = area > 0.0 ? 1.0 : -1.0;
    double m = kInf;
    for (int i = 0; i < n; ++i) {
        const int j = (i + 1) % n;
        const double ex = xs[j] - xs[i], ey = ys[j] - ys[i];
        const double l = std::sqrt(ex * ex + ey * ey);
        if (!(l > 0.0)) continue;
        m = std::min(m, orient * (ex * (py - ys[i]) - ey * (px - xs[i])) / l);
    }
    return m;
}

}  // namespace

namespace {
// The usual stroke (round caps and joins, one width all along, every point's width factor the
// same): the margin is the radius minus the distance to the path (or its drawn part).
float strokeSimple(const PathData* p, double px, double py, double width, double softness, double t0, double t1) {
    const double soft = softness > 0.0 ? softness : 0.0, half = width * 0.5 * p->maxWidth;
    const double L = p->length;
    const double s0 = std::clamp(t0, 0.0, 1.0) * L, s1 = std::clamp(t1, 0.0, 1.0) * L;
    if (L > 0.0 && !(s0 < s1)) return 0.0f;
    const double d = p->distance(px, py, half + soft * 0.5, s0, s1);
    if (!(d < kInf)) return 0.0f;
    if (soft == 0.0) return d <= half ? 1.0f : 0.0f;
    return static_cast<float>(std::clamp(0.5 + (half - d) / soft, 0.0, 1.0));
}
// The general stroke (caps, joins, widths along the path): every piece's margin, then the joins.
float strokeGeneral(const PathData* p, double px, double py, const StrokeStyle& st, double S0, double S1, double soft, double reach);
}  // namespace

float drawCoverage(const PathData* p, double px, double py, const StrokeStyle& st) {
    if (!p || p->segs.empty() || !(st.t0 <= st.t1) || !(st.w0 >= 0.0) || !(st.w1 >= 0.0)) return 0.0f;
    const double soft = st.softness > 0.0 ? st.softness : 0.0;
    const double L = p->length;
    const double S0 = std::clamp(st.t0, 0.0, 1.0) * L, S1 = std::clamp(st.t1, 0.0, 1.0) * L;
    if (L > 0.0 && !(S0 < S1)) return 0.0f;  // an empty part of a path: nothing (a dot path has L = 0)
    if (st.cap == StrokeCap::Round && st.join == StrokeJoin::Round && st.w0 == st.w1 && p->minWidth == p->maxWidth)
        return strokeSimple(p, px, py, st.w0, st.softness, st.t0, st.t1);
    const double rmax = 0.5 * std::max(st.w0, st.w1) * p->maxWidth;
    const double reach = rmax * std::max(st.join == StrokeJoin::Miter ? kMiterLimit : 1.0, st.cap == StrokeCap::Square ? 1.5 : 1.0) + soft * 0.5;
    if (px < p->bx1 - reach || px > p->bx2 + reach || py < p->by1 - reach || py > p->by2 + reach) return 0.0f;
    return strokeGeneral(p, px, py, st, S0, S1, soft, reach);
}

namespace {
float strokeGeneral(const PathData* p, double px, double py, const StrokeStyle& st, double S0, double S1, double soft, double reach) {
    const double L = p->length;
    // A closed shape drawn whole has no ends; otherwise the ends of its drawn part are caps.
    auto wholeShape = [&](const PathData::Shape& sh) { return sh.closed && S0 <= sh.s0 && S1 >= sh.s0 + sh.length; };
    const End cap = st.cap == StrokeCap::Butt ? End::Butt : st.cap == StrokeCap::Square ? End::Square : End::Round;
    const bool joinCut = st.join != StrokeJoin::Round;
    auto halfWidth = [&](double s, double factor) { return 0.5 * (st.w0 + (st.w1 - st.w0) * (L > 0.0 ? s / L : 0.0)) * factor; };
    double m = -kInf;
    // Segments in the cells within reach.
    const int ax = std::clamp(static_cast<int>(std::floor((px - reach - p->gx) / p->cell)), 0, p->nx - 1);
    const int bx = std::clamp(static_cast<int>(std::floor((px + reach - p->gx) / p->cell)), 0, p->nx - 1);
    const int ay = std::clamp(static_cast<int>(std::floor((py - reach - p->gy) / p->cell)), 0, p->ny - 1);
    const int by = std::clamp(static_cast<int>(std::floor((py + reach - p->gy) / p->cell)), 0, p->ny - 1);
    for (int cy = ay; cy <= by; ++cy)
        for (int cx = ax; cx <= bx; ++cx) {
            const std::size_t c = std::size_t(cy) * std::size_t(p->nx) + std::size_t(cx);
            for (std::uint32_t k = p->cellStart[c]; k < p->cellStart[c + 1]; ++k) {
                const PathData::Seg& g = p->segs[p->cellSegs[k]];
                const double e = g.s0 + g.len;
                if (e < S0 || g.s0 > S1) continue;
                // The part in [S0, S1]: its ends, their arc lengths and width factors.
                double fa = 0.0, fb = 1.0;
                if (g.len > 0.0) {
                    fa = std::max(0.0, (S0 - g.s0) / g.len);
                    fb = std::min(1.0, (S1 - g.s0) / g.len);
                    if (!(fa < fb)) continue;  // touches the range at one point: its neighbour draws it
                }
                const double xa = g.x0 + (g.x1 - g.x0) * fa, ya = g.y0 + (g.y1 - g.y0) * fa;
                const double xb = g.x0 + (g.x1 - g.x0) * fb, yb = g.y0 + (g.y1 - g.y0) * fb;
                const double sa = g.s0 + g.len * fa, sb = g.s0 + g.len * fb;
                const double ra = halfWidth(sa, g.w0 + (g.w1 - g.w0) * fa), rb = halfWidth(sb, g.w0 + (g.w1 - g.w0) * fb);
                // Ends: the drawn part's ends are caps; corners cut flat for miter / bevel; else round.
                const PathData::Shape& sh = p->shapes[g.shape];
                const bool whole = wholeShape(sh);
                const bool startIsEnd = !whole && sa <= std::max(S0, sh.s0);
                const bool endIsEnd = !whole && sb >= std::min(S1, sh.s0 + sh.length);
                const End e0 = startIsEnd ? cap : (joinCut && g.cornerStart && fa == 0.0) ? End::Butt : End::Round;
                const End e1 = endIsEnd ? cap : (joinCut && g.cornerEnd && fb == 1.0) ? End::Butt : End::Round;
                m = std::max(m, pieceMargin(px, py, xa, ya, xb, yb, ra, rb, e0, e1));
            }
        }
    // Miter and bevel joins: the wedge on each corner's outer side (inside the drawn range).
    if (joinCut)
        for (const PathData::Corner& c : p->corners) {
            if (!(c.s > S0 && c.s < S1) && !wholeShape(p->shapes[c.shape])) continue;
            const double r = halfWidth(c.s, c.w);
            if (!(r > 0.0) || std::fabs(px - c.x) > reach || std::fabs(py - c.y) > reach) continue;
            // The outer side: right of the directions for a left turn, left for a right turn.
            const double turn = c.ux * c.vy - c.uy * c.vx;
            const double sgn = turn > 0.0 ? 1.0 : -1.0;
            const double nix = c.uy * sgn, niy = -c.ux * sgn, nox = c.vy * sgn, noy = -c.vx * sgn;
            const double ax2 = c.x + r * nix, ay2 = c.y + r * niy, bx2 = c.x + r * nox, by2 = c.y + r * noy;
            const double dot = nix * nox + niy * noy;
            if (st.join == StrokeJoin::Miter && dot > -1.0 && std::sqrt(2.0 / (1.0 + dot)) <= kMiterLimit) {
                const double k = r / (1.0 + dot);
                const double xs[4] = {c.x, ax2, c.x + k * (nix + nox), bx2}, ys[4] = {c.y, ay2, c.y + k * (niy + noy), by2};
                m = std::max(m, polygonMargin(px, py, xs, ys, 4));
            } else {
                const double xs[3] = {c.x, ax2, bx2}, ys[3] = {c.y, ay2, by2};
                m = std::max(m, polygonMargin(px, py, xs, ys, 3));
            }
        }
    if (!(m > -kInf)) return 0.0f;
    if (soft == 0.0) return m >= 0.0 ? 1.0f : 0.0f;
    return static_cast<float>(std::clamp(0.5 + m / soft, 0.0, 1.0));
}

}  // namespace

float drawCoverage(const PathData* p, double px, double py, double width, double softness, double t0, double t1) {
    StrokeStyle st;
    st.w0 = st.w1 = width;
    st.softness = softness;
    st.t0 = t0;
    st.t1 = t1;
    return drawCoverage(p, px, py, st);
}

bool PathData::nearestOutline(double px, double py, double reach, double& d, double& feather) const {
    if (segs.empty() || !(reach >= 0.0)) return false;
    double best = kInf, bf = 0.0;
    auto consider = [&](const Seg& g) {
        const double vx = g.x1 - g.x0, vy = g.y1 - g.y0;
        const double wx = px - g.x0, wy = py - g.y0;
        const double l2 = vx * vx + vy * vy;
        const double t = l2 > 0.0 ? std::clamp((wx * vx + wy * vy) / l2, 0.0, 1.0) : 0.0;
        const double dx = wx - t * vx, dy = wy - t * vy;
        const double dd = std::sqrt(dx * dx + dy * dy);
        if (dd < best) {
            best = dd;
            bf = g.f0 + (g.f1 - g.f0) * t;
        }
    };
    if (!(px < bx1 - reach || px > bx2 + reach || py < by1 - reach || py > by2 + reach)) {
        const int ax = std::clamp(static_cast<int>(std::floor((px - reach - gx) / cell)), 0, nx - 1);
        const int bx = std::clamp(static_cast<int>(std::floor((px + reach - gx) / cell)), 0, nx - 1);
        const int ay = std::clamp(static_cast<int>(std::floor((py - reach - gy) / cell)), 0, ny - 1);
        const int by = std::clamp(static_cast<int>(std::floor((py + reach - gy) / cell)), 0, ny - 1);
        for (int cy = ay; cy <= by; ++cy)
            for (int cx = ax; cx <= bx; ++cx) {
                const std::size_t c = std::size_t(cy) * std::size_t(nx) + std::size_t(cx);
                for (std::uint32_t k = cellStart[c]; k < cellStart[c + 1]; ++k) consider(segs[cellSegs[k]]);
            }
    }
    for (const Seg& g : closings) consider(g);
    if (!(best <= reach)) return false;
    d = best;
    feather = bf;
    return true;
}

namespace {
double smooth01(double x) { return x * x * (3.0 - 2.0 * x); }
// The feather's ramp over x in [0, 1] (0 at the far end, 1 at full coverage).
double falloff01(double x, FeatherFalloff f) {
    switch (f) {
        case FeatherFalloff::Linear: return x;
        case FeatherFalloff::Smoother: return x * x * x * (x * (x * 6.0 - 15.0) + 10.0);
        default: return smooth01(x);
    }
}
}  // namespace

float fillCoverage(const PathData* p, double px, double py, double softness, bool evenOdd, FeatherFalloff falloff) {
    if (!p || p->segs.empty()) return 0.0f;
    const int w = p->winding(px, py);
    const bool inside = evenOdd ? (w & 1) != 0 : w != 0;
    const double soft = softness > 0.0 ? softness : 0.0;
    double d = 0.0, f = 0.0;
    if (!p->nearestOutline(px, py, std::max(p->maxFeather, soft * 0.5), d, f)) return inside ? 1.0f : 0.0f;
    // Feather wider than the softness: outward (f > 0) from 1 at the edge to 0 at f outside,
    // inward (f < 0) from 0 at the edge to 1 at |f| inside, smoothly (Nuke's Roto-like falloff).
    if (f > soft) {
        if (inside) return 1.0f;
        return d >= f ? 0.0f : static_cast<float>(falloff01(1.0 - d / f, falloff));
    }
    if (f < -soft) {
        if (!inside) return 0.0f;
        return d >= -f ? 1.0f : static_cast<float>(falloff01(d / -f, falloff));
    }
    if (soft == 0.0) return inside ? 1.0f : 0.0f;
    if (!(d <= soft * 0.5)) return inside ? 1.0f : 0.0f;
    const double sd = inside ? d : -d;
    return static_cast<float>(std::clamp(0.5 + sd / soft, 0.0, 1.0));
}

float signedDistance(const PathData* p, double px, double py) {
    if (!p || p->segs.empty()) return std::numeric_limits<float>::infinity();
    const double d = p->distanceUnbounded(px, py);
    return static_cast<float>(p->closed && p->winding(px, py) != 0 ? -d : d);
}

namespace {
// The segment at fraction t of the length (of one shape, or of all end to end: shape < 0), and
// the fraction along it.
const PathData::Seg* locate(const PathData& p, double t, int shape, double& f) {
    if (p.segs.empty() || p.shapes.empty()) return nullptr;
    auto b = p.segs.begin(), e = p.segs.end();
    double s0 = 0.0, len = p.length;
    bool wrap = p.closed;
    if (shape >= 0) {
        const PathData::Shape& sh = p.shapes[std::size_t(std::min<int>(shape, int(p.shapes.size()) - 1))];
        b = p.segs.begin() + sh.segBegin, e = p.segs.begin() + sh.segEnd;
        s0 = sh.s0, len = sh.length, wrap = sh.closed;
    }
    if (wrap) t = t - std::floor(t);
    else t = std::clamp(t, 0.0, 1.0);
    const double s = s0 + t * len;
    auto it = std::upper_bound(b, e, s, [](double v, const PathData::Seg& g) { return v < g.s0; });
    const PathData::Seg& g = it == b ? *b : *(it - 1);
    f = g.len > 0.0 ? std::clamp((s - g.s0) / g.len, 0.0, 1.0) : 0.0;
    return &g;
}
}  // namespace

void pointAt(const PathData* p, double t, float* out, int shape) {
    out[0] = out[1] = 0.0f;
    if (!p || p->segs.empty()) return;
    if (t != t) {
        out[0] = out[1] = std::numeric_limits<float>::quiet_NaN();
        return;
    }
    double f = 0.0;
    const PathData::Seg* g = locate(*p, t, shape, f);
    out[0] = static_cast<float>(g->x0 + (g->x1 - g->x0) * f);
    out[1] = static_cast<float>(g->y0 + (g->y1 - g->y0) * f);
}

void tangentAt(const PathData* p, double t, float* out, int shape) {
    out[0] = out[1] = 0.0f;
    if (!p || p->segs.empty()) return;
    if (t != t) {
        out[0] = out[1] = std::numeric_limits<float>::quiet_NaN();
        return;
    }
    double f = 0.0;
    const PathData::Seg* g = locate(*p, t, shape, f);
    if (!(g->len > 0.0)) return;
    out[0] = static_cast<float>((g->x1 - g->x0) / g->len);
    out[1] = static_cast<float>((g->y1 - g->y0) / g->len);
}

// --- the cache ---

namespace {
struct Cache {
    std::mutex m;
    using KeyT = std::pair<std::vector<double>, std::vector<std::int32_t>>;  // points, shapes (points * 2 + closed)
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
    const ShapeSpec one{static_cast<std::int32_t>(points.size() / kPathStride), closed};
    return pathData(points, std::span<const ShapeSpec>(&one, points.size() >= kPathStride ? 1 : 0));
}

std::shared_ptr<const PathData> pathData(std::span<const double> points, std::span<const ShapeSpec> shapes) {
    Cache& c = cache();
    Cache::KeyT key{std::vector<double>(points.begin(), points.end()), {}};
    for (const ShapeSpec& sh : shapes) key.second.push_back(sh.points * 2 + (sh.closed ? 1 : 0));
    {
        std::lock_guard lock(c.m);
        if (auto it = c.map.find(key); it != c.map.end()) {
            c.lru.splice(c.lru.begin(), c.lru, it->second.second);
            return it->second.first;
        }
    }
    auto built = std::make_shared<const PathData>(buildPath(points, shapes));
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

float pathDraw(const KernelArgs* a, std::int32_t s, float px, float py, float w0, float w1, float softness, float t0, float t1,
               std::int32_t style) {
    const PathData* p = site(a, s);
    if (style == 0 && p && !p->segs.empty() && p->minWidth == p->maxWidth) {  // the usual stroke
        if (!(t0 <= t1) || !(w0 >= 0.0f)) return 0.0f;
        return strokeSimple(p, px, py, w0, softness, t0, t1);
    }
    StrokeStyle st;
    st.w0 = w0;
    st.w1 = (style & kStrokeTaper) ? w1 : w0;
    st.softness = softness;
    st.t0 = t0;
    st.t1 = t1;
    st.cap = static_cast<StrokeCap>(std::clamp(style & 0xF, 0, 2));
    st.join = static_cast<StrokeJoin>(std::clamp((style >> 4) & 0xF, 0, 2));
    return drawCoverage(site(a, s), px, py, st);
}
float pathFill(const KernelArgs* a, std::int32_t s, float px, float py, float softness, std::int32_t rule) {
    return fillCoverage(site(a, s), px, py, softness, (rule & 1) != 0, static_cast<FeatherFalloff>((rule >> 1) & 3));
}
float pathDistance(const KernelArgs* a, std::int32_t s, float px, float py) { return signedDistance(site(a, s), px, py); }
void pathAt(const KernelArgs* a, std::int32_t s, float t, std::int32_t shape, float* out) { pointAt(site(a, s), t, out, shape); }
void pathTangent(const KernelArgs* a, std::int32_t s, float t, std::int32_t shape, float* out) { tangentAt(site(a, s), t, out, shape); }
float pathLength(const KernelArgs* a, std::int32_t s, std::int32_t shape) {
    const PathData* p = site(a, s);
    if (!p || p->shapes.empty()) return 0.0f;
    if (shape < 0) return static_cast<float>(p->length);
    return static_cast<float>(p->shapes[std::size_t(std::min<int>(shape, int(p->shapes.size()) - 1))].length);
}
std::int32_t pathShapes(const KernelArgs* a, std::int32_t s) {
    const PathData* p = site(a, s);
    return p ? static_cast<std::int32_t>(p->shapes.size()) : 0;
}

}  // namespace tc::expr
