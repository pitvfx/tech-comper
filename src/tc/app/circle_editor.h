#pragma once

#include <QPointF>

#include <array>
#include <string>
#include <vector>

class QMouseEvent;
class QPainter;

namespace tc::graph {
class Knob;
class Node;
}
namespace tc::nodes {
class Expression;
}

namespace tc::app {

class ViewerWidget;

// Draws the circle params (`param circle c;`, expr/circle.h) of the nodes with open panels over the
// viewer, with handles (2026-12-11):
// - the centre (a cross): drag to move the circle;
// - the radius handles on the circle's own x and y axes: drag to set that radius (Shift: both,
//   keeping their ratio);
// - the outline: drag to scale both radii;
// - the rotation handle (a dot past the x radius, on a line from the centre): drag to turn it
//   (Shift: steps of 1/24 turn, 15 degrees).
// A press elsewhere is left to the viewer. Edits go through the node (aboutToChange /
// notifyChanged: renders stop, undo records them, one step per press-to-release in the app); an
// animated component gets a key at the viewer's frame (auto-key), others are set; components
// driven by an expression aren't changed. Knobs are looked up by name each time (recompiles
// replace them).
class CircleEditor {
public:
    explicit CircleEditor(ViewerWidget& viewer) : v_(viewer) {}

    void setOverlays(std::vector<nodes::Expression*> nodes);
    void forget(const graph::Node* node);  // it is going away
    const std::vector<nodes::Expression*>& overlays() const { return overlays_; }

    void paint(QPainter& p) const;
    // Mouse events; true when used (a press on a handle, and the drag that follows).
    bool press(QMouseEvent* e);
    bool move(QMouseEvent* e);
    bool release(QMouseEvent* e);
    bool dragging() const { return drag_ != Part::None; }

    // What is under a widget point (tests, the cursor): which part of which circle.
    enum class Part { None, Center, RadiusX, RadiusY, Outline, Rotate };
    struct Hit {
        nodes::Expression* node = nullptr;
        std::string knob;
        Part part = Part::None;
    };
    Hit hitAt(QPointF widget) const;
    // A part's handle position in widget coordinates (tests drive drags with them).
    QPointF handlePos(nodes::Expression* node, const std::string& knob, Part part) const;

private:
    using Values = std::array<double, 5>;
    struct Circle {
        nodes::Expression* node;
        std::string knob;
        Values v;
    };
    std::vector<Circle> circles() const;  // the visible ones, at the viewer's frame
    QPointF at(const Values& v, double t, double scale = 1.0) const;  // a point of the outline (image)
    QPointF handle(const Values& v, Part part) const;                  // widget
    graph::Knob* knob(nodes::Expression* node, const std::string& name) const;
    void write(const Values& v);

    ViewerWidget& v_;
    std::vector<nodes::Expression*> overlays_;
    Part drag_ = Part::None;
    Hit hover_;
    nodes::Expression* dragNode_ = nullptr;
    std::string dragKnob_;
    Values original_{};
    QPointF pressImage_;
    double lastAngle_ = 0.0, turned_ = 0.0;  // a rotation drag: the cursor's last angle, radians turned
};

}  // namespace tc::app
