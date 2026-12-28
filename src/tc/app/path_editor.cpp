#include "tc/app/path_editor.h"

#include <QContextMenuEvent>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>

#include <algorithm>
#include <cmath>
#include <numbers>

#include "tc/app/viewer_widget.h"
#include "tc/graph/knob.h"
#include "tc/nodes/script.h"

namespace tc::app {

namespace {

constexpr int K = graph::kPathComponents;
constexpr double kPointHit = 7.0, kHandleHit = 6.0, kCurveHit = 6.0;  // widget pixels

QPointF pointOf(const std::vector<double>& v, int i) { return {v[std::size_t(i) * K], v[std::size_t(i) * K + 1]}; }
QPointF inOf(const std::vector<double>& v, int i) { return pointOf(v, i) + QPointF(v[std::size_t(i) * K + 2], v[std::size_t(i) * K + 3]); }
QPointF outOf(const std::vector<double>& v, int i) { return pointOf(v, i) + QPointF(v[std::size_t(i) * K + 4], v[std::size_t(i) * K + 5]); }
double dist(QPointF a, QPointF b) { return std::hypot(a.x() - b.x(), a.y() - b.y()); }
QPointF lerp(QPointF a, QPointF b, double t) { return a + (b - a) * t; }
QPointF bezier(QPointF p0, QPointF p1, QPointF p2, QPointF p3, double t) {
    const double u = 1.0 - t;
    return p0 * (u * u * u) + p1 * (3 * u * u * t) + p2 * (3 * u * t * t) + p3 * (t * t * t);
}
QPointF bezierDerivative(QPointF p0, QPointF p1, QPointF p2, QPointF p3, double t) {
    const double u = 1.0 - t;
    return (p1 - p0) * (3 * u * u) + (p2 - p1) * (6 * u * t) + (p3 - p2) * (3 * t * t);
}
QPointF unit(QPointF d) {
    const double l = std::hypot(d.x(), d.y());
    return l > 0.0 ? d / l : QPointF();
}
constexpr double kFeatherRest = 10.0;  // widget pixels: where a zero feather's handle rests

// A shape's cubics as (point a, point b) pairs (the closing one on a closed shape).
std::vector<std::pair<int, int>> pieces(const graph::Knob& k, int shape) {
    const int start = k.shapeStart(shape), n = k.shapes()[std::size_t(shape)].points;
    std::vector<std::pair<int, int>> out;
    for (int i = 0; i + 1 < n; ++i) out.emplace_back(start + i, start + i + 1);
    if (k.closed(shape) && n > 1) out.emplace_back(start + n - 1, start);
    return out;
}
// +1 when a shape runs counter-clockwise (y up), -1 clockwise: which side is outside.
double orientation(const graph::Knob& k, const std::vector<double>& v, int shape) {
    double area = 0.0;
    std::vector<QPointF> poly;
    for (const auto& [a, b] : pieces(k, shape))
        for (int s = 0; s < 8; ++s) poly.push_back(bezier(pointOf(v, a), outOf(v, a), inOf(v, b), pointOf(v, b), s / 8.0));
    if (poly.empty()) return 1.0;
    for (std::size_t i = 0; i < poly.size(); ++i) {
        const QPointF p = poly[i], q = poly[(i + 1) % poly.size()];
        area += p.x() * q.y() - q.x() * p.y();
    }
    return area < 0.0 ? -1.0 : 1.0;
}
// The outward normal at point i (image coordinates): across the bisector of its tangents in and out.
QPointF outwardNormal(const graph::Knob& k, const std::vector<double>& v, int i) {
    const int s = k.shapeOf(i), start = k.shapeStart(s), n = k.shapes()[std::size_t(s)].points;
    const bool closed = k.closed(s);
    const int prev = i > start ? i - 1 : closed ? start + n - 1 : -1;
    const int next = i + 1 < start + n ? i + 1 : closed ? start : -1;
    const QPointF P = pointOf(v, i);
    QPointF tin = unit(P - inOf(v, i)), tout = unit(outOf(v, i) - P);
    if (tin.isNull() && prev >= 0) tin = unit(P - outOf(v, prev));
    if (tin.isNull() && prev >= 0) tin = unit(P - pointOf(v, prev));
    if (tout.isNull() && next >= 0) tout = unit(inOf(v, next) - P);
    if (tout.isNull() && next >= 0) tout = unit(pointOf(v, next) - P);
    QPointF t = unit(tin + tout);
    if (t.isNull()) t = !tout.isNull() ? tout : tin;
    if (t.isNull()) return QPointF(0, 1);
    const double o = orientation(k, v, s);
    return QPointF(t.y(), -t.x()) * o;  // right of the direction on a counter-clockwise shape
}

}  // namespace

void PathEditor::setTarget(nodes::Script* node, const std::string& knob) {
    node_ = node;
    knob_ = node ? knob : std::string();
    selected_.clear();
    drag_ = Drag::None;
    newShape_ = false;
    selectionChanged();
}

bool PathEditor::active() const { return knob() != nullptr; }

void PathEditor::forget(const graph::Node* node) {
    if (node_ == node) setTarget(nullptr, {});
    overlays_.erase(std::remove_if(overlays_.begin(), overlays_.end(), [&](nodes::Script* e) { return e == node; }), overlays_.end());
}

graph::Knob* PathEditor::knob() const {
    if (!node_) return nullptr;
    graph::Knob* k = node_->knob(knob_);
    return k && k->kind() == graph::KnobKind::Path ? k : nullptr;
}

std::vector<double> PathEditor::shape(double frame) const {
    const graph::Knob* k = knob();
    if (!k) return {};
    if (auto known = v_.knownValues(*k, frame)) return *known;
    std::vector<double> v(std::size_t(k->components()));  // a measured value isn't known: its own
    k->values(frame, v);
    return v;
}

void PathEditor::write(graph::Knob& k, const std::vector<double>& values) {
    if (k.animated()) k.setKeys(v_.frame(), values);  // the whole shape keyed at this frame
    else k.setValues(values);
}

template <class F>
void PathEditor::edit(F&& f) {
    graph::Knob* k = knob();
    if (!k) return;
    node_->aboutToChange();
    f(*k);
    node_->notifyChanged();
    v_.redraw();
}

void PathEditor::setSelection(std::vector<int> points) {
    selected_ = std::move(points);
    selectionChanged();
}

void PathEditor::startShape() {
    newShape_ = true;
    selected_.clear();
    selectionChanged();
}

void PathEditor::selectionChanged() {
    if (onSelection_) onSelection_();
    v_.redraw();
}

bool PathEditor::selectionBox(const std::vector<double>& v, QRectF& box) const {
    if (selected_.size() < 2) return false;
    double x1 = 1e300, y1 = 1e300, x2 = -1e300, y2 = -1e300;
    for (int i : selected_) {
        if (std::size_t(i) * K + 1 >= v.size()) return false;
        const QPointF q = pointOf(v, i);
        x1 = std::min(x1, q.x()), y1 = std::min(y1, q.y()), x2 = std::max(x2, q.x()), y2 = std::max(y2, q.y());
    }
    box = QRectF(QPointF(x1, y1), QPointF(x2, y2));  // image coordinates (y up)
    return true;
}

namespace {
constexpr double kBoxPad = 16.0;  // widget pixels between the points and the transform box
QRectF widgetBox(const ViewerWidget& v, const QRectF& box) {
    return QRectF(v.toWidget(QPointF(box.left(), box.bottom())), v.toWidget(QPointF(box.right(), box.top()))).normalized();
}
// The transform box's handles in widget coordinates: corners (0-3), edge middles (4-7), rotate (8).
std::vector<QPointF> transformHandles(const ViewerWidget& v, const QRectF& box) {
    // Padded, so the handles don't sit on the points at the box's corners.
    const QRectF w = widgetBox(v, box).adjusted(-kBoxPad, -kBoxPad, kBoxPad, kBoxPad);
    return {w.topLeft(), w.topRight(), w.bottomRight(), w.bottomLeft(),
            QPointF(w.center().x(), w.top()), QPointF(w.right(), w.center().y()), QPointF(w.center().x(), w.bottom()), QPointF(w.left(), w.center().y()),
            QPointF(w.center().x(), w.top() - 24.0)};
}
}  // namespace

int PathEditor::hitTransform(QPointF w, const QRectF& box) const {
    const std::vector<QPointF> h = transformHandles(v_, box);
    for (int i = 0; i < int(h.size()); ++i)
        if (dist(h[std::size_t(i)], w) <= kHandleHit) return i;
    return -1;
}

void PathEditor::paint(QPainter& p) const {
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    auto curve = [&](const std::vector<double>& v, const std::vector<graph::PathShape>& shapes) {
        QPainterPath path;
        int start = 0;
        for (const graph::PathShape& sh : shapes) {
            const int n = sh.points;
            if (n <= 0 || std::size_t(start + n) * K > v.size()) break;
            path.moveTo(v_.toWidget(pointOf(v, start)));
            const int segs = sh.closed ? n : n - 1;
            for (int i = 0; i < segs; ++i) {
                const int a = start + i, b = start + (i + 1) % n;
                path.cubicTo(v_.toWidget(outOf(v, a)), v_.toWidget(inOf(v, b)), v_.toWidget(pointOf(v, b)));
            }
            start += n;
        }
        return path;
    };
    // Other paths of the nodes with open panels: thin and grey.
    for (nodes::Script* e : showOverlays_ ? overlays_ : std::vector<nodes::Script*>{})
        for (const auto& kp : e->knobs()) {
            if (kp->kind() != graph::KnobKind::Path || (e == node_ && kp->name() == knob_)) continue;
            const auto known = v_.knownValues(*kp, v_.frame());
            if (!known) continue;  // waits for a measured value: not drawn
            const std::vector<double>& v = *known;
            p.setPen(QPen(QColor(150, 150, 160, 170), 1.0));
            p.setBrush(Qt::NoBrush);
            p.drawPath(curve(v, kp->shapes()));
        }
    const graph::Knob* k = knob();
    if (k && v_.knownValues(*k, v_.frame())) {
        const std::vector<double> v = shape(v_.frame());
        const int n = k->pathPoints();
        p.setPen(QPen(QColor(240, 150, 60), 1.5));
        p.setBrush(Qt::NoBrush);
        p.drawPath(curve(v, k->shapes()));
        // The selected points' handles.
        p.setPen(QPen(QColor(200, 200, 210), 1.0));
        for (int i : selected_) {
            if (i >= n) continue;
            const QPointF c = v_.toWidget(pointOf(v, i));
            for (const QPointF h : {v_.toWidget(inOf(v, i)), v_.toWidget(outOf(v, i))}) {
                if (dist(h, c) < 0.5) continue;
                p.drawLine(c, h);
                p.setBrush(QColor(200, 200, 210));
                p.drawEllipse(h, 3.0, 3.0);
                p.setBrush(Qt::NoBrush);
            }
        }
        for (int i = 0; i < n; ++i) {
            const QPointF c = v_.toWidget(pointOf(v, i));
            const bool sel = std::find(selected_.begin(), selected_.end(), i) != selected_.end();
            const double r = k->shapeStart(k->shapeOf(i)) == i ? 4.0 : 3.0;  // a shape's first point a little larger (click it to close)
            p.setPen(QPen(QColor(240, 150, 60), 1.0));
            p.setBrush(sel ? QColor(255, 255, 255) : QColor(30, 30, 34));
            p.drawRect(QRectF(c.x() - r, c.y() - r, 2 * r, 2 * r));
        }
        // Feathers: each shape's curve offset by its feathers (outward orange, inward blue), and
        // the selected points' feather handles.
        for (int s = 0; s < int(k->shapes().size()); ++s) {
            bool any = false;
            for (int i = k->shapeStart(s); i < k->shapeStart(s) + k->shapes()[std::size_t(s)].points; ++i)
                any = any || v[std::size_t(i) * K + 7] != 0.0;
            if (!any) continue;
            const double o = orientation(*k, v, s);
            const auto ps = pieces(*k, s);
            for (std::size_t q = 0; q < ps.size(); ++q) {
                const auto [a, b] = ps[q];
                const QPointF p0 = pointOf(v, a), p1 = outOf(v, a), p2 = inOf(v, b), p3 = pointOf(v, b);
                const double fa = v[std::size_t(a) * K + 7], fb = v[std::size_t(b) * K + 7];
                QPolygonF line;
                for (int t = 0; t <= 24; ++t) {
                    const double u = t / 24.0;
                    QPointF d = unit(bezierDerivative(p0, p1, p2, p3, u));
                    if (d.isNull()) d = unit(p3 - p0);
                    const double f = fa + (fb - fa) * u;
                    line << v_.toWidget(bezier(p0, p1, p2, p3, u) + QPointF(d.y(), -d.x()) * (o * f));
                }
                // Round joins: an arc around point b from this piece's end normal to the next's start
                // normal (fill's feather is a distance, round at corners).
                if (q + 1 < ps.size() || k->closed(s)) {
                    const auto [na, nb] = ps[(q + 1) % ps.size()];
                    QPointF d0 = unit(bezierDerivative(p0, p1, p2, p3, 1.0)), d1 = unit(bezierDerivative(pointOf(v, na), outOf(v, na), inOf(v, nb), pointOf(v, nb), 0.0));
                    if (d0.isNull()) d0 = unit(p3 - p0);
                    if (d1.isNull()) d1 = unit(pointOf(v, nb) - pointOf(v, na));
                    const QPointF n0 = QPointF(d0.y(), -d0.x()) * o, n1 = QPointF(d1.y(), -d1.x()) * o;
                    double a0 = std::atan2(n0.y(), n0.x()), a1 = std::atan2(n1.y(), n1.x());
                    double sweep = a1 - a0;
                    while (sweep > std::numbers::pi) sweep -= 2 * std::numbers::pi;
                    while (sweep < -std::numbers::pi) sweep += 2 * std::numbers::pi;
                    for (int t = 1; t <= 8 && std::fabs(sweep) > 1e-3; ++t) {
                        const double an = a0 + sweep * t / 8.0;
                        line << v_.toWidget(p3 + QPointF(std::cos(an), std::sin(an)) * fb);
                    }
                }
                const double fm = 0.5 * (fa + fb);
                p.setBrush(Qt::NoBrush);
                p.setPen(QPen(fm >= 0 ? QColor(240, 150, 60, 150) : QColor(120, 170, 240, 170), 1.0, Qt::DashLine));
                p.drawPolyline(line);
            }
        }
        for (int i : selected_) {
            if (i >= n) continue;
            const QPointF c = v_.toWidget(pointOf(v, i));
            const double f = v[std::size_t(i) * K + 7];
            const QPointF h = featherHandle(v, i);
            p.setPen(QPen(f < 0 ? QColor(120, 170, 240) : QColor(240, 150, 60), 1.0, f == 0.0 ? Qt::DotLine : Qt::SolidLine));
            p.drawLine(c, h);
            p.setBrush(f == 0.0 ? QColor(30, 30, 34) : (f < 0 ? QColor(120, 170, 240) : QColor(240, 150, 60)));
            p.drawPolygon(QPolygonF({h + QPointF(0, -4), h + QPointF(4, 0), h + QPointF(0, 4), h + QPointF(-4, 0)}));
        }
        // The transform box of a selection of two or more points.
        QRectF box;
        if (selectionBox(v, box)) {
            const std::vector<QPointF> h = transformHandles(v_, box);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(QColor(200, 200, 210, 200), 1.0, Qt::DashLine));
            p.drawPolygon(QPolygonF({h[0], h[1], h[2], h[3]}));
            p.drawLine(h[4], h[8]);
            p.setPen(QPen(QColor(200, 200, 210), 1.0));
            p.setBrush(QColor(30, 30, 34));
            for (int i = 0; i < 8; ++i) p.drawRect(QRectF(h[std::size_t(i)].x() - 3, h[std::size_t(i)].y() - 3, 6, 6));
            p.drawEllipse(h[8], 4.0, 4.0);
        }
        if (drag_ == Drag::Box) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(QColor(220, 220, 230), 1.0, Qt::DashLine));
            p.drawRect(QRectF(pressWidget_, bandEnd_).normalized());
        }
    }
    p.restore();
}

QPointF PathEditor::featherHandle(const std::vector<double>& v, int i) const {
    const graph::Knob* k = knob();
    const QPointF P = pointOf(v, i);
    const double f = v[std::size_t(i) * K + 7];
    const QPointF nrm = outwardNormal(*k, v, i);
    // At the feather's distance, or kFeatherRest widget pixels out when it is smaller.
    const double rest = kFeatherRest / std::max(v_.zoom(), 1e-9);
    const double d = std::fabs(f) >= rest ? f : rest;
    return v_.toWidget(P + nrm * d);
}

int PathEditor::hitFeather(QPointF w) const {
    const graph::Knob* k = knob();
    if (!k) return -1;
    const std::vector<double> v = shape(v_.frame());
    for (int i : selected_)
        if (i < int(v.size() / K) && dist(featherHandle(v, i), w) <= kHandleHit) return i;
    return -1;
}

int PathEditor::hitPoint(QPointF w) const {
    const std::vector<double> v = shape(v_.frame());
    int best = -1;
    double bd = kPointHit;
    for (int i = 0; i < int(v.size() / K); ++i)
        if (const double d = dist(v_.toWidget(pointOf(v, i)), w); d <= bd) {
            bd = d;
            best = i;
        }
    return best;
}

int PathEditor::hitHandle(QPointF w, bool& out) const {
    const std::vector<double> v = shape(v_.frame());
    for (int i : selected_) {
        if (i >= int(v.size() / K)) continue;
        const QPointF c = v_.toWidget(pointOf(v, i));
        for (const bool o : {true, false}) {
            const QPointF h = v_.toWidget(o ? outOf(v, i) : inOf(v, i));
            if (dist(h, c) >= 0.5 && dist(h, w) <= kHandleHit) {
                out = o;
                return i;
            }
        }
    }
    return -1;
}

bool PathEditor::hitCurve(QPointF w, int& segment, double& t) const {
    const graph::Knob* k = knob();
    const std::vector<double> v = shape(v_.frame());
    const int n = int(v.size() / K);
    if (!k || n < 2 || n != k->pathPoints()) return false;
    double best = kCurveHit;
    bool found = false;
    for (int i = 0; i < n; ++i) {
        const int j = nextInShape(*k, i);
        if (j < 0) continue;
        const QPointF p0 = v_.toWidget(pointOf(v, i)), p1 = v_.toWidget(outOf(v, i)), p2 = v_.toWidget(inOf(v, j)), p3 = v_.toWidget(pointOf(v, j));
        for (int s = 1; s < 64; ++s) {
            const double u = s / 64.0;
            if (const double d = dist(bezier(p0, p1, p2, p3, u), w); d <= best) {
                best = d;
                segment = i;
                t = u;
                found = true;
            }
        }
    }
    return found;
}

int PathEditor::nextInShape(const graph::Knob& k, int i) {
    const int s = k.shapeOf(i), start = k.shapeStart(s), n = k.shapes()[std::size_t(s)].points;
    if (i + 1 < start + n) return i + 1;
    return k.closed(s) && n > 1 ? start : -1;  // the closing segment, or none (an open shape's end)
}

void PathEditor::insertAt(int segment, double t) {
    graph::Knob* k = knob();
    if (!k) return;
    const int i = segment, j = nextInShape(*k, segment);
    if (j < 0) return;
    // de Casteljau at t: the halves' control points become the neighbours' handles and the new
    // point's, so the curve keeps its shape.
    auto split = [&](std::vector<double> v) {
        const QPointF p0 = pointOf(v, i), p1 = outOf(v, i), p2 = inOf(v, j), p3 = pointOf(v, j);
        const QPointF q0 = lerp(p0, p1, t), q1 = lerp(p1, p2, t), q2 = lerp(p2, p3, t);
        const QPointF r0 = lerp(q0, q1, t), r1 = lerp(q1, q2, t), s = lerp(r0, r1, t);
        v[std::size_t(i) * K + 4] = q0.x() - p0.x();
        v[std::size_t(i) * K + 5] = q0.y() - p0.y();
        v[std::size_t(j) * K + 2] = q2.x() - p3.x();
        v[std::size_t(j) * K + 3] = q2.y() - p3.y();
        const double wi = v[std::size_t(i) * K + 6], wj = v[std::size_t(j) * K + 6];
        const double fi = v[std::size_t(i) * K + 7], fj = v[std::size_t(j) * K + 7];
        const double pt[K] = {s.x(), s.y(), r0.x() - s.x(), r0.y() - s.y(), r1.x() - s.x(), r1.y() - s.y(), wi + (wj - wi) * t, fi + (fj - fi) * t};
        v.insert(v.begin() + std::ptrdiff_t(i + 1) * K, pt, pt + K);
        return v;
    };
    const std::vector<double> frames = k->animated() ? k->keyFrames() : std::vector<double>{};
    std::vector<std::vector<double>> keyed;
    for (double f : frames) keyed.push_back(split(shape(f)));
    const std::vector<double> now = split(shape(v_.frame()));
    edit([&](graph::Knob& kk) {
        kk.insertPathPoint(i + 1, std::span<const double>(now).subspan(std::size_t(i + 1) * K, K));
        if (frames.empty()) kk.setValues(now);
        for (std::size_t f = 0; f < frames.size(); ++f) kk.setKeys(frames[f], keyed[f]);
    });
    selected_ = {i + 1};
}

void PathEditor::append(QPointF image) {
    graph::Knob* k = knob();
    if (!k) return;
    const int n = k->pathPoints();
    // Where: after the selected point when it ends an open shape; else at the end of the last
    // shape when it is open; else (or after N) a new shape.
    int at = n;
    bool fresh = newShape_ || n == 0 || k->closed(int(k->shapes().size()) - 1);
    if (!newShape_ && selected_.size() == 1 && selected_[0] < n) {
        const int sel = selected_[0], s = k->shapeOf(sel);
        if (!k->closed(s) && sel == k->shapeStart(s) + k->shapes()[std::size_t(s)].points - 1) at = sel + 1, fresh = false;
    }
    if (n == 0) fresh = false;  // the first point starts the first shape anyway
    newShape_ = false;
    const double pt[K] = {image.x(), image.y(), 0, 0, 0, 0, 1, 0};  // width factor 1, no feather
    edit([&](graph::Knob& kk) {
        kk.insertPathPoint(at, pt, fresh);
        if (kk.animated())  // keyed with the rest of the shape at every key frame
            for (double f : kk.keyFrames()) {
                std::vector<double> v(std::size_t(kk.components()));
                kk.values(f, v);
                kk.setKeys(f, v);
            }
    });
    selected_ = {at};
}

void PathEditor::removeSelected() {
    std::vector<int> s = selected_;
    std::sort(s.rbegin(), s.rend());
    edit([&](graph::Knob& kk) {
        for (int i : s)
            if (i < kk.pathPoints()) kk.removePathPoint(i);
    });
    selected_.clear();
    selectionChanged();
}

bool PathEditor::press(QMouseEvent* e) {
    if (!active() || e->button() != Qt::LeftButton) return false;
    if (!v_.knownValues(*knob(), v_.frame())) return true;  // not drawn, so nothing to press
    const QPointF w = e->position();
    pressWidget_ = w;
    pressImage_ = v_.toImage(w);
    moved_ = false;
    original_ = shape(v_.frame());
    bool out = false;
    if (const int h = hitHandle(w, out); h >= 0) {
        drag_ = out ? Drag::HandleOut : Drag::HandleIn;
        handlePoint_ = h;
        if (e->modifiers() & Qt::ShiftModifier) edit([&](graph::Knob& k) { k.setSmooth(h, false); });  // a corner
        return true;
    }
    if (const int f = hitFeather(w); f >= 0) {
        drag_ = Drag::Feather;
        handlePoint_ = f;
        return true;
    }
    graph::Knob* k = knob();
    QRectF box;
    if (selectionBox(original_, box)) {
        if (const int t = hitTransform(w, box); t >= 0) {
            transformHandle_ = t;
            boxAtPress_ = box;
            drag_ = t == 8 ? Drag::Rotate : Drag::Scale;
            return true;
        }
    }
    if (const int p = hitPoint(w); p >= 0) {
        const int n = k->pathPoints();
        // Clicking a shape's first point while its last is selected closes it (and the next click
        // starts a new shape).
        const int sp = k->shapeOf(p), start = k->shapeStart(sp), count = k->shapes()[std::size_t(sp)].points;
        if (p == start && !k->closed(sp) && count >= 3 && selected_ == std::vector<int>{start + count - 1}) {
            edit([&](graph::Knob& kk) { kk.setClosed(sp, true); });
            selected_ = {p};
            newShape_ = true;
            drag_ = Drag::None;
            selectionChanged();
            return true;
        }
        (void)n;
        const auto it = std::find(selected_.begin(), selected_.end(), p);
        if (e->modifiers() & Qt::ShiftModifier) {
            if (it != selected_.end()) selected_.erase(it);
            else selected_.push_back(p);
        } else if (it == selected_.end()) {
            selected_ = {p};
        }
        drag_ = Drag::Points;
        selectionChanged();
        return true;
    }
    // Inside the selection's box: move the selection.
    if (selectionBox(original_, box)) {
        if (widgetBox(v_, box).adjusted(-kBoxPad, -kBoxPad, kBoxPad, kBoxPad).contains(w)) {
            drag_ = Drag::Points;
            return true;
        }
    }
    // Shift on empty space: a box selection.
    if (e->modifiers() & Qt::ShiftModifier) {
        drag_ = Drag::Box;
        bandEnd_ = w;
        return true;
    }
    int segment = 0;
    double t = 0.0;
    if (hitCurve(w, segment, t)) {
        insertAt(segment, t);
        original_ = shape(v_.frame());
        drag_ = Drag::Points;
        selectionChanged();
        return true;
    }
    append(pressImage_);
    original_ = shape(v_.frame());
    handlePoint_ = selected_.empty() ? -1 : selected_.front();
    drag_ = Drag::Pull;
    selectionChanged();
    return true;
}

bool PathEditor::move(QMouseEvent* e) {
    if (drag_ == Drag::None) return false;
    graph::Knob* k = knob();
    if (!k) return true;
    const QPointF w = e->position();
    if (drag_ == Drag::Box) {
        bandEnd_ = w;
        v_.redraw();
        return true;
    }
    if (!moved_ && dist(w, pressWidget_) < 2.0) return true;
    moved_ = true;
    const QPointF img = v_.toImage(w);
    std::vector<double> v = original_;
    if (v.size() != std::size_t(k->components())) return true;
    if (drag_ == Drag::Scale || drag_ == Drag::Rotate) {
        // About the box's centre: positions transformed, handles (offsets) by the linear part.
        const QPointF c = boxAtPress_.center();
        double m00 = 1, m01 = 0, m10 = 0, m11 = 1;
        if (drag_ == Drag::Rotate) {
            const double a = std::atan2(img.y() - c.y(), img.x() - c.x()) - std::atan2(pressImage_.y() - c.y(), pressImage_.x() - c.x());
            m00 = std::cos(a), m01 = -std::sin(a), m10 = std::sin(a), m11 = std::cos(a);
        } else {
            // Corners scale both axes, the top / bottom middles y only, left / right x only.
            const bool sx = transformHandle_ < 4 || transformHandle_ == 5 || transformHandle_ == 7;
            const bool sy = transformHandle_ < 4 || transformHandle_ == 4 || transformHandle_ == 6;
            const double dx = pressImage_.x() - c.x(), dy = pressImage_.y() - c.y();
            if (sx && std::fabs(dx) > 1e-6) m00 = (img.x() - c.x()) / dx;
            if (sy && std::fabs(dy) > 1e-6) m11 = (img.y() - c.y()) / dy;
        }
        for (int i : selected_) {
            if (i >= k->pathPoints()) continue;
            const std::size_t b = std::size_t(i) * K;
            const double px = original_[b] - c.x(), py = original_[b + 1] - c.y();
            v[b] = c.x() + m00 * px + m01 * py;
            v[b + 1] = c.y() + m10 * px + m11 * py;
            for (const std::size_t h : {b + 2, b + 4}) {
                const double hx = original_[h], hy = original_[h + 1];
                v[h] = m00 * hx + m01 * hy;
                v[h + 1] = m10 * hx + m11 * hy;
            }
        }
    } else if (drag_ == Drag::Feather) {
        // The feather: the distance along the point's outward normal (near the rest position:
        // 0); the other selected points change by as much.
        if (handlePoint_ < 0 || handlePoint_ >= k->pathPoints()) return true;
        const QPointF nrm = outwardNormal(*k, original_, handlePoint_);
        const QPointF d = img - pointOf(original_, handlePoint_);
        double f = d.x() * nrm.x() + d.y() * nrm.y();
        if (std::fabs(f) * v_.zoom() < kFeatherRest) f = 0.0;
        const double delta = f - original_[std::size_t(handlePoint_) * K + 7];
        for (int i : selected_)
            if (i < k->pathPoints()) v[std::size_t(i) * K + 7] = i == handlePoint_ ? f : original_[std::size_t(i) * K + 7] + delta;
    } else if (drag_ == Drag::Points) {
        const QPointF d = img - pressImage_;
        for (int i : selected_) {
            if (i >= k->pathPoints()) continue;
            v[std::size_t(i) * K] += d.x();
            v[std::size_t(i) * K + 1] += d.y();
        }
    } else if (handlePoint_ >= 0 && handlePoint_ < k->pathPoints()) {
        const std::size_t b = std::size_t(handlePoint_) * K;
        const QPointF off = img - pointOf(v, handlePoint_);
        if (drag_ == Drag::Pull) {  // a new point: both handles, mirrored
            v[b + 4] = off.x(), v[b + 5] = off.y();
            v[b + 2] = -off.x(), v[b + 3] = -off.y();
        } else {
            const bool out = drag_ == Drag::HandleOut;
            const std::size_t me = b + (out ? 4 : 2), other = b + (out ? 2 : 4);
            v[me] = off.x(), v[me + 1] = off.y();
            if (k->smooth(handlePoint_)) {  // the other handle opposite, keeping its length
                const double len = std::hypot(original_[other], original_[other + 1]), l = std::hypot(off.x(), off.y());
                if (l > 0.0) {
                    const double s = len > 0.0 ? len / l : 1.0;
                    v[other] = -off.x() * s, v[other + 1] = -off.y() * s;
                }
            }
        }
    }
    edit([&](graph::Knob& kk) { write(kk, v); });
    return true;
}

bool PathEditor::release(QMouseEvent*) {
    if (drag_ == Drag::None) return false;
    if (drag_ == Drag::Box) {  // the points inside the band join the selection
        const QRectF band = QRectF(pressWidget_, bandEnd_).normalized();
        const std::vector<double> v = shape(v_.frame());
        for (int i = 0; i < int(v.size() / K); ++i)
            if (band.contains(v_.toWidget(pointOf(v, i))) && std::find(selected_.begin(), selected_.end(), i) == selected_.end())
                selected_.push_back(i);
        drag_ = Drag::None;
        selectionChanged();
        return true;
    }
    drag_ = Drag::None;
    return true;
}

bool PathEditor::key(QKeyEvent* e) {
    if (!active()) return false;
    if ((e->key() == Qt::Key_Delete || e->key() == Qt::Key_Backspace) && !selected_.empty()) {
        removeSelected();
        return true;
    }
    if (e->key() == Qt::Key_Escape) {
        v_.endPathEdit();
        return true;
    }
    if (e->key() == Qt::Key_N && !(e->modifiers() & (Qt::ControlModifier | Qt::AltModifier))) {
        startShape();
        return true;
    }
    if (e->key() == Qt::Key_A && (e->modifiers() & Qt::ControlModifier)) {
        std::vector<int> all;
        for (int i = 0; i < knob()->pathPoints(); ++i) all.push_back(i);
        setSelection(all);
        return true;
    }
    // Arrows nudge the selection a pixel (Shift: 10).
    const int ax = e->key() == Qt::Key_Left ? -1 : e->key() == Qt::Key_Right ? 1 : 0;
    const int ay = e->key() == Qt::Key_Down ? -1 : e->key() == Qt::Key_Up ? 1 : 0;
    if ((ax || ay) && !selected_.empty()) {
        const double step = (e->modifiers() & Qt::ShiftModifier) ? 10.0 : 1.0;
        std::vector<double> v = shape(v_.frame());
        for (int i : selected_) {
            if (std::size_t(i) * K + 1 >= v.size()) continue;
            v[std::size_t(i) * K] += ax * step;
            v[std::size_t(i) * K + 1] += ay * step;
        }
        edit([&](graph::Knob& kk) { write(kk, v); });
        return true;
    }
    return false;
}

bool PathEditor::contextMenu(QContextMenuEvent* e) {
    graph::Knob* k = knob();
    if (!k) return false;
    const int p = hitPoint(e->pos());
    if (p >= 0 && std::find(selected_.begin(), selected_.end(), p) == selected_.end()) selected_ = {p};
    QMenu m(&v_);
    QAction* del = m.addAction(selected_.size() > 1 ? "Delete points" : "Delete point");
    del->setEnabled(!selected_.empty());
    QAction* smooth = nullptr;
    if (p >= 0) smooth = m.addAction(k->smooth(p) ? "Corner" : "Smooth");
    // The shape of the point under the cursor (or the selected one; else the last shape).
    const int at = p >= 0 ? p : !selected_.empty() && selected_[0] < k->pathPoints() ? selected_[0] : k->pathPoints() - 1;
    const int sh = at >= 0 ? k->shapeOf(at) : -1;
    QAction* close = nullptr;
    QAction* delShape = nullptr;
    if (sh >= 0) {
        const bool several = k->shapes().size() > 1;
        close = m.addAction(k->closed(sh) ? (several ? "Open shape" : "Open path") : (several ? "Close shape" : "Close path"));
        if (several) delShape = m.addAction("Delete shape");
    }
    QAction* newShape = m.addAction("New shape (N)");
    QAction* chosen = m.exec(e->globalPos());
    if (!chosen) return true;
    if (chosen == del) removeSelected();
    else if (chosen == smooth) edit([&](graph::Knob& kk) { kk.setSmooth(p, !kk.smooth(p)); });
    else if (chosen == close) edit([&](graph::Knob& kk) { kk.setClosed(sh, !kk.closed(sh)); });
    else if (chosen == newShape) startShape();
    else if (chosen == delShape) {
        const int start = k->shapeStart(sh), count = k->shapes()[std::size_t(sh)].points;
        std::vector<int> pts;
        for (int i = start; i < start + count; ++i) pts.push_back(i);
        selected_ = pts;
        removeSelected();
    }
    return true;
}

}  // namespace tc::app
