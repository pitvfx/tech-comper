#include "tc/graph/path_shapes.h"

#include "tc/graph/knob.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

namespace tc::graph {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kKappa = 0.5522847498307936;  // a quarter circle's handle length / radius
constexpr std::size_t K = kPathComponents;

void add(ShapePoints& s, double x, double y, double ix = 0, double iy = 0, double ox = 0, double oy = 0) {
    s.points.insert(s.points.end(), {x, y, ix, iy, ox, oy, 1.0, 0.0});
}
}  // namespace

int ShapePoints::count() const { return static_cast<int>(points.size() / K); }

ShapePoints rectShape(double x, double y, double w, double h, double radius) {
    ShapePoints s;
    const double r = std::clamp(radius, 0.0, std::min(std::fabs(w), std::fabs(h)) * 0.5);
    if (!(r > 0.0)) {
        add(s, x, y), add(s, x + w, y), add(s, x + w, y + h), add(s, x, y + h);
        return s;
    }
    const double k = kKappa * r;
    // Counter-clockwise from the bottom edge: each corner two points with handles along the edges.
    add(s, x + r, y, -k, 0, 0, 0), add(s, x + w - r, y, 0, 0, k, 0);
    add(s, x + w, y + r, 0, -k, 0, 0), add(s, x + w, y + h - r, 0, 0, 0, k);
    add(s, x + w - r, y + h, k, 0, 0, 0), add(s, x + r, y + h, 0, 0, -k, 0);
    add(s, x, y + h - r, 0, k, 0, 0), add(s, x, y + r, 0, 0, 0, -k);
    return s;
}

ShapePoints ellipseShape(double cx, double cy, double rx, double ry, double rotation) {
    ShapePoints s;
    const double kx = kKappa * rx, ky = kKappa * ry;
    add(s, cx + rx, cy, 0, -ky, 0, ky);
    add(s, cx, cy + ry, kx, 0, -kx, 0);
    add(s, cx - rx, cy, 0, ky, 0, -ky);
    add(s, cx, cy - ry, -kx, 0, kx, 0);
    return rotation == 0.0 ? s : transformedShape(s, 0, 0, 1, 1, rotation, cx, cy);
}

ShapePoints polygonShape(const std::vector<double>& xy, bool closed) {
    ShapePoints s;
    s.closed = closed;
    for (std::size_t i = 0; i + 1 < xy.size(); i += 2) add(s, xy[i], xy[i + 1]);
    return s;
}

ShapePoints starShape(double cx, double cy, double outer, double inner, int tips, double rotation) {
    ShapePoints s;
    tips = std::max(tips, 2);
    for (int i = 0; i < 2 * tips; ++i) {
        const double a = (90.0 + rotation) * kPi / 180.0 + i * kPi / tips;
        const double r = i % 2 == 0 ? outer : inner;
        add(s, cx + r * std::cos(a), cy + r * std::sin(a));
    }
    return s;
}

ShapePoints reversedShape(const ShapePoints& s) {
    ShapePoints r;
    r.closed = s.closed;
    const int n = s.count();
    if (n == 0) return r;
    // Open shapes keep their ends swapped; closed ones keep their first point first.
    for (int k = 0; k < n; ++k) {
        const int i = s.closed ? (n - k) % n : n - 1 - k;
        const double* p = s.points.data() + std::size_t(i) * K;
        r.points.insert(r.points.end(), {p[0], p[1], p[4], p[5], p[2], p[3], p[6], p[7]});
    }
    return r;
}

ShapePoints transformedShape(const ShapePoints& s, double tx, double ty, double sx, double sy, double rotation, double cx, double cy) {
    ShapePoints r = s;
    const double a = rotation * kPi / 180.0, c = std::cos(a), sn = std::sin(a);
    auto lin = [&](double x, double y, double& ox, double& oy) {  // scale, then rotate
        x *= sx, y *= sy;
        ox = c * x - sn * y;
        oy = sn * x + c * y;
    };
    for (std::size_t b = 0; b + K <= r.points.size(); b += K) {
        double x, y;
        lin(r.points[b] - cx, r.points[b + 1] - cy, x, y);
        r.points[b] = cx + x + tx, r.points[b + 1] = cy + y + ty;
        for (std::size_t h : {b + 2, b + 4}) lin(s.points[h], s.points[h + 1], r.points[h], r.points[h + 1]);
    }
    return r;
}

// --- SVG path data ---

namespace {
struct Svg {
    std::string_view d;
    std::size_t i = 0;
    void skip() {
        while (i < d.size() && (std::isspace(static_cast<unsigned char>(d[i])) || d[i] == ',')) ++i;
    }
    bool number(double& v) {
        skip();
        if (i >= d.size()) return false;
        const char c = d[i];
        if (!(std::isdigit(static_cast<unsigned char>(c)) || c == '-' || c == '+' || c == '.')) return false;
        // strtod over a copy of the number's characters ("-1-2" is two numbers, ".5.5" too).
        std::size_t j = i;
        if (d[j] == '-' || d[j] == '+') ++j;
        bool dot = false, digits = false;
        while (j < d.size() && (std::isdigit(static_cast<unsigned char>(d[j])) || (d[j] == '.' && !dot))) {
            if (d[j] == '.') dot = true;
            else digits = true;
            ++j;
        }
        if (!digits) return false;
        if (j < d.size() && (d[j] == 'e' || d[j] == 'E')) {
            std::size_t k = j + 1;
            if (k < d.size() && (d[k] == '-' || d[k] == '+')) ++k;
            if (k < d.size() && std::isdigit(static_cast<unsigned char>(d[k]))) {
                while (k < d.size() && std::isdigit(static_cast<unsigned char>(d[k]))) ++k;
                j = k;
            }
        }
        v = std::strtod(std::string(d.substr(i, j - i)).c_str(), nullptr);
        i = j;
        return true;
    }
};
}  // namespace

std::vector<ShapePoints> svgShapes(std::string_view d, double flipHeight, std::string& error) {
    std::vector<ShapePoints> out;
    Svg in{d};
    ShapePoints cur;
    double px = 0, py = 0;    // the current point (SVG coordinates)
    double sx = 0, sy = 0;    // the subpath's start
    double lcx = 0, lcy = 0;  // the last control point (for S / T)
    char last = 0;
    auto finish = [&](bool closed) {
        if (cur.count() == 0) return;
        cur.closed = closed;
        // A closing point on the first: merge (its in handle becomes the first point's).
        if (closed && cur.count() >= 2) {
            double* f = cur.points.data();
            const double* l = cur.points.data() + cur.points.size() - K;
            if (std::fabs(l[0] - f[0]) < 1e-9 && std::fabs(l[1] - f[1]) < 1e-9) {
                f[2] = l[2], f[3] = l[3];
                cur.points.resize(cur.points.size() - K);
            }
        }
        out.push_back(std::move(cur));
        cur = ShapePoints{};
    };
    auto point = [&](double x, double y) {  // a new point, no handles
        add(cur, x, y);
    };
    auto cubic = [&](double c1x, double c1y, double c2x, double c2y, double x, double y) {
        if (cur.count() == 0) point(px, py);
        double* prev = cur.points.data() + cur.points.size() - K;
        prev[4] = c1x - prev[0], prev[5] = c1y - prev[1];
        add(cur, x, y, c2x - x, c2y - y, 0, 0);
        lcx = c2x, lcy = c2y;
    };
    char cmd = 0;
    while (true) {
        in.skip();
        if (in.i >= d.size()) break;
        const char c = d[in.i];
        if (std::isalpha(static_cast<unsigned char>(c))) {
            cmd = c;
            ++in.i;
        } else if (cmd == 0) {
            error = "SVG path data starts with a command (M), got '" + std::string(1, c) + "'";
            return {};
        } else if (cmd == 'M') {
            cmd = 'L';  // numbers after M's pair are lines
        } else if (cmd == 'm') {
            cmd = 'l';
        } else if (cmd == 'Z' || cmd == 'z') {
            error = "SVG path data: numbers after Z";
            return {};
        }
        const bool rel = std::islower(static_cast<unsigned char>(cmd));
        const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(cmd)));
        auto num = [&](double& v) {
            if (in.number(v)) return true;
            error = std::string("SVG path data: '") + cmd + "' needs more numbers (at character " + std::to_string(in.i + 1) + ")";
            return false;
        };
        double a[6];
        switch (up) {
        case 'M':
            if (!num(a[0]) || !num(a[1])) return {};
            finish(false);
            px = rel ? px + a[0] : a[0], py = rel ? py + a[1] : a[1];
            sx = px, sy = py;
            point(px, py);
            break;
        case 'L':
            if (!num(a[0]) || !num(a[1])) return {};
            if (cur.count() == 0) point(px, py);
            px = rel ? px + a[0] : a[0], py = rel ? py + a[1] : a[1];
            point(px, py);
            break;
        case 'H':
        case 'V':
            if (!num(a[0])) return {};
            if (cur.count() == 0) point(px, py);
            if (up == 'H') px = rel ? px + a[0] : a[0];
            else py = rel ? py + a[0] : a[0];
            point(px, py);
            break;
        case 'C':
            for (int k = 0; k < 6; ++k)
                if (!num(a[k])) return {};
            if (rel)
                for (int k = 0; k < 6; k += 2) a[k] += px, a[k + 1] += py;
            cubic(a[0], a[1], a[2], a[3], a[4], a[5]);
            px = a[4], py = a[5];
            break;
        case 'S': {
            for (int k = 0; k < 4; ++k)
                if (!num(a[k])) return {};
            if (rel)
                for (int k = 0; k < 4; k += 2) a[k] += px, a[k + 1] += py;
            const bool smooth = last == 'C' || last == 'S';
            const double c1x = smooth ? 2 * px - lcx : px, c1y = smooth ? 2 * py - lcy : py;
            cubic(c1x, c1y, a[0], a[1], a[2], a[3]);
            px = a[2], py = a[3];
            break;
        }
        case 'Q':
        case 'T': {
            double qx, qy;
            if (up == 'Q') {
                for (int k = 0; k < 4; ++k)
                    if (!num(a[k])) return {};
                if (rel)
                    for (int k = 0; k < 4; k += 2) a[k] += px, a[k + 1] += py;
                qx = a[0], qy = a[1], a[4] = a[2], a[5] = a[3];
            } else {
                if (!num(a[4]) || !num(a[5])) return {};
                if (rel) a[4] += px, a[5] += py;
                const bool smooth = last == 'Q' || last == 'T';
                qx = smooth ? 2 * px - lcx : px, qy = smooth ? 2 * py - lcy : py;
            }
            // The quadratic as a cubic: controls 2/3 of the way to the quadratic's.
            cubic(px + 2.0 / 3.0 * (qx - px), py + 2.0 / 3.0 * (qy - py), a[4] + 2.0 / 3.0 * (qx - a[4]), a[5] + 2.0 / 3.0 * (qy - a[5]), a[4], a[5]);
            lcx = qx, lcy = qy;
            px = a[4], py = a[5];
            break;
        }
        case 'Z':
            finish(true);
            px = sx, py = sy;
            break;
        case 'A':
            error = "SVG path data: arcs (A) aren't supported; convert them to curves first";
            return {};
        default:
            error = std::string("SVG path data: unknown command '") + cmd + "'";
            return {};
        }
        last = up;
    }
    finish(false);
    if (flipHeight > 0.0)
        for (ShapePoints& s : out)
            for (std::size_t b = 0; b + K <= s.points.size(); b += K) {
                s.points[b + 1] = flipHeight - s.points[b + 1];
                s.points[b + 3] = -s.points[b + 3];
                s.points[b + 5] = -s.points[b + 5];
            }
    return out;
}

}  // namespace tc::graph
