#include "tc/app/circle_editor.h"

#include <QMouseEvent>
#include <QPainter>
#include <QPolygonF>

#include <algorithm>
#include <cmath>
#include <numbers>

#include "tc/app/viewer_widget.h"
#include "tc/expr/circle.h"
#include "tc/graph/knob.h"
#include "tc/nodes/script.h"

namespace tc::app {

namespace {

constexpr double kTau = 2.0 * std::numbers::pi;
constexpr double kHandleHit = 7.0, kOutlineHit = 5.0;  // widget pixels
constexpr double kRotateReach = 36.0;                 // the rotation handle: this far past the x radius (widget)

double dist(QPointF a, QPointF b) { return std::hypot(a.x() - b.x(), a.y() - b.y()); }
bool isCircle(const graph::Knob& k) {
    return k.hints().typeName == "circle" && k.components() == expr::kCircleComponents && !k.hints().hidden;
}

}  // namespace

void CircleEditor::setOverlays(std::vector<nodes::Script*> nodes) {
    overlays_ = std::move(nodes);
    if (dragNode_ && std::find(overlays_.begin(), overlays_.end(), dragNode_) == overlays_.end()) {
        drag_ = Part::None;
        dragNode_ = nullptr;
    }
    hover_ = {};
}

void CircleEditor::forget(const graph::Node* node) {
    overlays_.erase(std::remove_if(overlays_.begin(), overlays_.end(), [&](nodes::Script* e) { return e == node; }), overlays_.end());
    if (dragNode_ == node) {
        drag_ = Part::None;
        dragNode_ = nullptr;
    }
    if (hover_.node == node) hover_ = {};
}

graph::Knob* CircleEditor::knob(nodes::Script* node, const std::string& name) const {
    if (!node || std::find(overlays_.begin(), overlays_.end(), node) == overlays_.end()) return nullptr;
    graph::Knob* k = node->knob(name);
    return k && isCircle(*k) ? k : nullptr;
}

std::vector<CircleEditor::Circle> CircleEditor::circles() const {
    std::vector<Circle> out;
    for (nodes::Script* n : overlays_)
        for (const auto& k : n->knobs()) {
            if (!k || !isCircle(*k)) continue;
            const auto known = v_.knownValues(*k, v_.frame());
            if (!known) continue;  // waits for a measured value: not drawn
            Values v{};
            std::copy(known->begin(), known->end(), v.begin());
            out.push_back({n, k->name(), v});
        }
    return out;
}

QPointF CircleEditor::at(const Values& v, double t, double scale) const {
    const double a = v[expr::kCircleRotation] * kTau, c = std::cos(a), s = std::sin(a);
    const double x = v[expr::kCircleRx] * scale * std::cos(t), y = v[expr::kCircleRy] * scale * std::sin(t);
    return {v[expr::kCircleCx] + c * x - s * y, v[expr::kCircleCy] + s * x + c * y};
}

QPointF CircleEditor::handle(const Values& v, Part part) const {
    const QPointF c = v_.toWidget({v[expr::kCircleCx], v[expr::kCircleCy]});
    switch (part) {
    case Part::Center: return c;
    case Part::RadiusX: return v_.toWidget(at(v, 0.0));
    case Part::RadiusY: return v_.toWidget(at(v, kTau / 4.0));
    case Part::Rotate: {
        // Along the circle's x axis (whatever the radius' sign or size), past the outline.
        const double a = v[expr::kCircleRotation] * kTau;
        const QPointF dir(std::cos(a), -std::sin(a));  // widget y points down
        return c + dir * (std::abs(v[expr::kCircleRx]) * v_.zoom() + kRotateReach);
    }
    default: return c;
    }
}

QPointF CircleEditor::handlePos(nodes::Script* node, const std::string& knob, Part part) const {
    for (const Circle& c : circles())
        if (c.node == node && c.knob == knob) {
            if (part == Part::Outline) return v_.toWidget(at(c.v, kTau / 8.0));
            return handle(c.v, part);
        }
    return {};
}

CircleEditor::Hit CircleEditor::hitAt(QPointF w) const {
    const std::vector<Circle> cs = circles();
    // The last drawn is on top: test it first; handles before outlines.
    for (auto it = cs.rbegin(); it != cs.rend(); ++it)
        for (Part p : {Part::Center, Part::RadiusX, Part::RadiusY, Part::Rotate})
            if (dist(handle(it->v, p), w) <= kHandleHit) return {it->node, it->knob, p};
    for (auto it = cs.rbegin(); it != cs.rend(); ++it) {
        QPointF prev = v_.toWidget(at(it->v, 0.0));
        for (int i = 1; i <= 96; ++i) {
            const QPointF q = v_.toWidget(at(it->v, kTau * i / 96.0));
            // Distance to the segment prev-q.
            const QPointF d = q - prev;
            const double len2 = d.x() * d.x() + d.y() * d.y();
            const double t = len2 > 0.0 ? std::clamp(((w.x() - prev.x()) * d.x() + (w.y() - prev.y()) * d.y()) / len2, 0.0, 1.0) : 0.0;
            if (dist(prev + d * t, w) <= kOutlineHit) return {it->node, it->knob, Part::Outline};
            prev = q;
        }
    }
    return {};
}

void CircleEditor::paint(QPainter& p) const {
    const std::vector<Circle> cs = circles();
    if (cs.empty()) return;
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    for (const Circle& c : cs) {
        const bool active = (dragNode_ == c.node && dragKnob_ == c.knob) || (hover_.node == c.node && hover_.knob == c.knob);
        auto hot = [&](Part part) {
            return (drag_ == part && dragNode_ == c.node && dragKnob_ == c.knob) ||
                   (drag_ == Part::None && hover_.part == part && hover_.node == c.node && hover_.knob == c.knob);
        };
        const QColor line = active ? QColor(255, 220, 120) : QColor(230, 190, 90);
        // A dark line under a light one: visible on any image.
        QPolygonF outline;
        for (int i = 0; i <= 96; ++i) outline << v_.toWidget(at(c.v, kTau * i / 96.0));
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(0, 0, 0, 60), 2.5));
        p.drawPolyline(outline);
        p.setPen(QPen(hot(Part::Outline) ? QColor(255, 245, 200) : line, hot(Part::Outline) ? 2 : 1));
        p.drawPolyline(outline);
        // The axes, faint, and the rotation arm.
        const QPointF ctr = handle(c.v, Part::Center), rx = handle(c.v, Part::RadiusX), ry = handle(c.v, Part::RadiusY),
                      rot = handle(c.v, Part::Rotate);
        p.setPen(QPen(QColor(line.red(), line.green(), line.blue(), 110), 1, Qt::DashLine));
        p.drawLine(ctr, rx);
        p.drawLine(ctr, ry);
        p.setPen(QPen(QColor(line.red(), line.green(), line.blue(), 160), 1));
        p.drawLine(rx, rot);
        // Handles: small rings (filled under the cursor), the centre a thin cross; each over a dark
        // shadow so they read on any image.
        auto ring = [&](QPointF at, Part part) {
            const double r = hot(part) ? 4.0 : 3.0;
            p.setPen(QPen(QColor(0, 0, 0, 60), 2.5));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(at, r, r);
            p.setPen(QPen(hot(part) ? QColor(255, 255, 255) : QColor(225, 225, 225), 1.2));
            p.setBrush(hot(part) ? QBrush(QColor(255, 255, 255)) : QBrush(Qt::NoBrush));
            p.drawEllipse(at, r, r);
        };
        const double arm = hot(Part::Center) ? 8.0 : 6.0;
        for (const QPen& pen : {QPen(QColor(0, 0, 0, 60), 2.5), QPen(hot(Part::Center) ? QColor(255, 255, 255) : QColor(225, 225, 225), 1.2)}) {
            p.setPen(pen);
            p.drawLine(ctr + QPointF(-arm, 0), ctr + QPointF(arm, 0));
            p.drawLine(ctr + QPointF(0, -arm), ctr + QPointF(0, arm));
        }
        ring(rx, Part::RadiusX);
        ring(ry, Part::RadiusY);
        ring(rot, Part::Rotate);
        if (active || cs.size() > 1) {
            p.setPen(line);
            p.drawText(ctr + QPointF(8, -8), QString::fromStdString(c.node->name() + "." + c.knob));
        }
    }
    p.restore();
}

void CircleEditor::write(const Values& v) {
    graph::Knob* k = knob(dragNode_, dragKnob_);
    if (!k) return;
    dragNode_->aboutToChange();
    for (int i = 0; i < expr::kCircleComponents; ++i) {
        if (!k->expression(i).empty()) continue;  // computed from other knobs
        if (k->animated(i)) k->setKey(v_.frame(), i, v[std::size_t(i)]);
        else k->setValue(i, v[std::size_t(i)]);
    }
    dragNode_->notifyChanged();
    v_.redraw();
}

bool CircleEditor::press(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton) return false;
    const Hit h = hitAt(e->position());
    if (h.part == Part::None) return false;
    graph::Knob* k = knob(h.node, h.knob);
    if (!k) return false;
    const auto known = v_.knownValues(*k, v_.frame());
    if (!known) return false;
    drag_ = h.part;
    dragNode_ = h.node;
    dragKnob_ = h.knob;
    std::copy(known->begin(), known->end(), original_.begin());
    pressImage_ = v_.toImage(e->position());
    const QPointF d = pressImage_ - QPointF(original_[expr::kCircleCx], original_[expr::kCircleCy]);
    lastAngle_ = std::atan2(d.y(), d.x());
    turned_ = 0.0;
    v_.redraw();
    return true;
}

bool CircleEditor::move(QMouseEvent* e) {
    if (drag_ == Part::None) {
        // Hover: light up the part under the cursor.
        const Hit h = (e->buttons() == Qt::NoButton) ? hitAt(e->position()) : Hit{};
        if (h.node != hover_.node || h.knob != hover_.knob || h.part != hover_.part) {
            hover_ = h;
            v_.redraw();
        }
        return false;
    }
    const QPointF img = v_.toImage(e->position());
    const bool shift = e->modifiers() & Qt::ShiftModifier;
    Values v = original_;
    const QPointF ctr(original_[expr::kCircleCx], original_[expr::kCircleCy]);
    const double a = original_[expr::kCircleRotation] * kTau;
    const QPointF ax(std::cos(a), std::sin(a)), ay(-std::sin(a), std::cos(a));  // the circle's own axes (image, y up)
    auto along = [&](QPointF p, QPointF axis) { return (p.x() - ctr.x()) * axis.x() + (p.y() - ctr.y()) * axis.y(); };
    switch (drag_) {
    case Part::Center: {
        const QPointF d = img - pressImage_;
        v[expr::kCircleCx] = original_[expr::kCircleCx] + d.x();
        v[expr::kCircleCy] = original_[expr::kCircleCy] + d.y();
        break;
    }
    case Part::RadiusX:
    case Part::RadiusY: {
        const bool isX = drag_ == Part::RadiusX;
        const int i = isX ? expr::kCircleRx : expr::kCircleRy, o = isX ? expr::kCircleRy : expr::kCircleRx;
        const double r = along(img, isX ? ax : ay);
        v[std::size_t(i)] = r;
        if (shift && original_[std::size_t(i)] != 0.0) v[std::size_t(o)] = original_[std::size_t(o)] * r / original_[std::size_t(i)];
        break;
    }
    case Part::Outline: {
        // Both radii by how much farther from the centre the cursor is than at the press.
        const double d0 = dist(pressImage_, ctr), d1 = dist(img, ctr);
        if (d0 > 0.0) {
            v[expr::kCircleRx] = original_[expr::kCircleRx] * d1 / d0;
            v[expr::kCircleRy] = original_[expr::kCircleRy] * d1 / d0;
        }
        break;
    }
    case Part::Rotate: {
        // Unwrapped: each move adds its own angle (within half a turn), so going round keeps counting.
        const QPointF d1 = img - ctr;
        if (d1.x() == 0.0 && d1.y() == 0.0) return true;
        const double angle = std::atan2(d1.y(), d1.x());
        double step = angle - lastAngle_;
        step -= kTau * std::round(step / kTau);
        turned_ += step;
        lastAngle_ = angle;
        double r = original_[expr::kCircleRotation] + turned_ / kTau;
        if (shift) r = std::round(r * 24.0) / 24.0;
        v[expr::kCircleRotation] = r;
        break;
    }
    default: break;
    }
    write(v);
    return true;
}

bool CircleEditor::release(QMouseEvent* e) {
    if (drag_ == Part::None || e->button() != Qt::LeftButton) return false;
    drag_ = Part::None;
    dragNode_ = nullptr;
    dragKnob_.clear();
    hover_ = hitAt(e->position());
    v_.redraw();
    return true;
}

}  // namespace tc::app
