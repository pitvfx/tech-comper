#pragma once

#include <QPointF>
#include <QRectF>

#include <functional>

#include <string>
#include <vector>

class QContextMenuEvent;
class QKeyEvent;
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

// Draws path params over the viewer and edits one of them (2026-11-29), as a pen tool:
// - a click on empty space appends a point; click and drag pulls out its handles (smooth);
// - a click on the curve inserts a point there (the cubic split, so the shape stays);
// - dragging a point moves it (Shift adds to the selection; the selection moves together);
// - dragging a handle moves it, mirrored on smooth points (Shift on the press: a corner; Alt pans);
// - clicking the first point while the last one is selected closes an open path;
// - Delete / Backspace removes the selected points, Escape stops editing;
// - right-click: delete the point, smooth / corner, close / open;
// - Shift+drag on empty space selects the points in a box (adding to the selection); Ctrl+A
//   selects all; the arrow keys nudge the selection by a pixel (Shift: 10);
// - with two or more points selected, a transform box: drag inside it to move them, a corner to
//   scale both ways, an edge's middle to scale one way (about the box's centre), the handle above
//   it to rotate (handles turn and scale with their points).
// Edits go through the node (aboutToChange / notifyChanged: renders stop, undo records them,
// one step per press-to-release in the app). On an animated path an edit keys the whole shape at
// the viewer's frame; an inserted point gets keys at every key frame (split at each), so the
// shape keeps its form between keys. Knobs are looked up by name each time (recompiles replace them).
class PathEditor {
public:
    explicit PathEditor(ViewerWidget& viewer) : v_(viewer) {}

    // The path to edit (null: none) and the nodes whose paths are drawn faintly.
    void setTarget(nodes::Expression* node, const std::string& knob);
    nodes::Expression* node() const { return node_; }
    const std::string& knobName() const { return knob_; }
    bool active() const;
    void setOverlays(std::vector<nodes::Expression*> nodes) { overlays_ = std::move(nodes); }
    void forget(const graph::Node* node);  // it is going away
    const std::vector<int>& selection() const { return selected_; }
    void setSelection(std::vector<int> points);
    // Called when the selection changes (the panel's width and feather fields follow it).
    void setOnSelection(std::function<void()> f) { onSelection_ = std::move(f); }

    void paint(QPainter& p) const;
    // Events in edit mode; true when used.
    bool press(QMouseEvent* e);
    bool move(QMouseEvent* e);
    bool release(QMouseEvent* e);
    bool key(QKeyEvent* e);
    bool contextMenu(QContextMenuEvent* e);

private:
    enum class Drag { None, Points, HandleIn, HandleOut, Pull, Box, Scale, Rotate };
    // The transform box of the selection (two points or more), in image coordinates; false without.
    bool selectionBox(const std::vector<double>& v, QRectF& box) const;
    // Which transform handle is under w: 0-3 corners, 4-7 edge middles, 8 rotate; -1 none.
    int hitTransform(QPointF w, const QRectF& box) const;
    void selectionChanged();
    graph::Knob* knob() const;
    std::vector<double> shape(double frame) const;  // the knob's numbers at a frame
    void write(graph::Knob& k, const std::vector<double>& values);  // a key on an animated path, else constants
    template <class F>
    void edit(F&& f);
    int hitPoint(QPointF w) const;
    int hitHandle(QPointF w, bool& out) const;
    bool hitCurve(QPointF w, int& segment, double& t) const;
    void insertAt(int segment, double t);
    void append(QPointF image);
    void removeSelected();

    ViewerWidget& v_;
    nodes::Expression* node_ = nullptr;
    std::string knob_;
    std::vector<nodes::Expression*> overlays_;
    std::vector<int> selected_;
    Drag drag_ = Drag::None;
    int handlePoint_ = -1;
    QPointF pressImage_, pressWidget_;
    std::vector<double> original_;  // the shape at the press
    bool moved_ = false;
    QRectF boxAtPress_;   // the transform box at the press
    int transformHandle_ = -1;
    QPointF bandEnd_;     // box select: the moving corner (widget)
    std::function<void()> onSelection_;
};

}  // namespace tc::app
