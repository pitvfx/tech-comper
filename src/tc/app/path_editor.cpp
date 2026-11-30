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

#include "tc/app/viewer_widget.h"
#include "tc/graph/knob.h"
#include "tc/nodes/expression.h"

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

}  // namespace

void PathEditor::setTarget(nodes::Expression* node, const std::string& knob) {
    node_ = node;
    knob_ = node ? knob : std::string();
    selected_.clear();
    drag_ = Drag::None;
    selectionChanged();
}

bool PathEditor::active() const { return knob() != nullptr; }

void PathEditor::forget(const graph::Node* node) {
    if (node_ == node) setTarget(nullptr, {});
    overlays_.erase(std::remove_if(overlays_.begin(), overlays_.end(), [&](nodes::Expression* e) { return e == node; }), overlays_.end());
}

graph::Knob* PathEditor::knob() const {
    if (!node_) return nullptr;
    graph::Knob* k = node_->knob(knob_);
    return k && k->kind() == graph::KnobKind::Path ? k : nullptr;
}

std::vector<double> PathEditor::shape(double frame) const {
    const graph::Knob* k = knob();
    std::vector<double> v(k ? std::size_t(k->components()) : 0);
    if (k) k->values(frame, v);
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
    v_.update();
}

void PathEditor::setSelection(std::vector<int> points) {
    selected_ = std::move(points);
    selectionChanged();
}

void PathEditor::selectionChanged() {
    if (onSelection_) onSelection_();
    v_.update();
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
constexpr double kBoxPad = 10.0;  // widget pixels between the points and the transform box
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
    auto curve = [&](const std::vector<double>& v, bool closed) {
        QPainterPath path;
        const int n = int(v.size() / K);
        if (n == 0) return path;
        path.moveTo(v_.toWidget(pointOf(v, 0)));
        const int segs = closed ? n : n - 1;
        for (int i = 0; i < segs; ++i) {
            const int j = (i + 1) % n;
            path.cubicTo(v_.toWidget(outOf(v, i)), v_.toWidget(inOf(v, j)), v_.toWidget(pointOf(v, j)));
        }
        return path;
    };
    // Other paths of the nodes with open panels: thin and grey.
    for (nodes::Expression* e : overlays_)
        for (const auto& kp : e->knobs()) {
            if (kp->kind() != graph::KnobKind::Path || (e == node_ && kp->name() == knob_)) continue;
            std::vector<double> v(std::size_t(kp->components()));
            kp->values(v_.frame(), v);
            p.setPen(QPen(QColor(150, 150, 160, 170), 1.0));
            p.setBrush(Qt::NoBrush);
            p.drawPath(curve(v, kp->closed()));
        }
    const graph::Knob* k = knob();
    if (k) {
        const std::vector<double> v = shape(v_.frame());
        const int n = k->pathPoints();
        p.setPen(QPen(QColor(240, 150, 60), 1.5));
        p.setBrush(Qt::NoBrush);
        p.drawPath(curve(v, k->closed()));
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
            const double r = i == 0 ? 4.0 : 3.0;  // the first point a little larger (click it to close)
            p.setPen(QPen(QColor(240, 150, 60), 1.0));
            p.setBrush(sel ? QColor(255, 255, 255) : QColor(30, 30, 34));
            p.drawRect(QRectF(c.x() - r, c.y() - r, 2 * r, 2 * r));
            // A feather: a dashed circle of its radius around the point.
            const double f = v[std::size_t(i) * K + 7];
            if (f != 0.0) {
                p.setBrush(Qt::NoBrush);
                p.setPen(QPen(f > 0 ? QColor(240, 150, 60, 140) : QColor(120, 170, 240, 160), 1.0, Qt::DashLine));
                const double rr = std::fabs(f) * v_.zoom();
                p.drawEllipse(c, rr, rr);
            }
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
    if (!k || n < 2) return false;
    double best = kCurveHit;
    bool found = false;
    const int segs = k->closed() ? n : n - 1;
    for (int i = 0; i < segs; ++i) {
        const int j = (i + 1) % n;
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

void PathEditor::insertAt(int segment, double t) {
    graph::Knob* k = knob();
    if (!k) return;
    const int n = k->pathPoints(), i = segment, j = (segment + 1) % n;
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
    const double pt[K] = {image.x(), image.y(), 0, 0, 0, 0, 1, 0};  // width factor 1, no feather
    edit([&](graph::Knob& kk) {
        kk.insertPathPoint(n, pt);
        if (kk.animated())  // keyed with the rest of the shape at every key frame
            for (double f : kk.keyFrames()) {
                std::vector<double> v(std::size_t(kk.components()));
                kk.values(f, v);
                kk.setKeys(f, v);
            }
    });
    selected_ = {n};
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
        if (p == 0 && !k->closed() && n >= 3 && selected_ == std::vector<int>{n - 1}) {  // close the path being drawn
            edit([](graph::Knob& kk) { kk.setClosed(true); });
            selected_ = {0};
            drag_ = Drag::None;
            return true;
        }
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
        v_.update();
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
    QAction* close = m.addAction(k->closed() ? "Open path" : "Close path");
    QAction* chosen = m.exec(e->globalPos());
    if (chosen == del) removeSelected();
    else if (chosen && chosen == smooth) edit([&](graph::Knob& kk) { kk.setSmooth(p, !kk.smooth(p)); });
    else if (chosen == close) edit([](graph::Knob& kk) { kk.setClosed(!kk.closed()); });
    return true;
}

}  // namespace tc::app
