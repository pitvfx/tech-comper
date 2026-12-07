#pragma once

#include <QColor>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QWidget>

#include <optional>
#include <cstdint>
#include <string>
#include <vector>

#include "tc/graph/curve.h"

class QTreeWidget;
class QTreeWidgetItem;

namespace tc::nodes {
class Expression;
}

namespace tc::app {

class CurveView;

// The curve editor (a tab beside the node graph, as in Nuke): a tree of the nodes whose
// properties panels are open, their animated params and those params' components (checkboxes
// choose the curves drawn; the node opened last is expanded with its curves shown), and a view
// of the curves.
//
// Editing (CurveView): click a key to select it (Shift: add / toggle), drag empty space for a box,
// drag keys to move them (frames snap to whole frames; hold Shift for free frames), Ctrl+click on
// a curve adds a key, Delete removes the selected keys, right-click sets their interpolation
// (smooth, linear, constant) or tangents (auto, flat); selected keys show tangent handles: drag one
// to set the slope (tied), Alt+drag to break the tangent (only that side). F frames the selected keys (or all), the wheel zooms (Ctrl: frames
// only, Shift: values only), middle or Alt+drag pans; the ruler on top sets the frame. Edits go
// through the knobs (Node::aboutToChange, notifyChanged): undoable (a drag is one step), and
// renders see them. Knobs are looked up by name on every use (a recompile replaces them).
class CurveEditor final : public QWidget {
    Q_OBJECT
public:
    explicit CurveEditor(QWidget* parent = nullptr);

    // The nodes listed (properties panels' order, top first; only Expressions have knobs). The
    // first `opened` are nodes with open panels; the others are nodes of the graph with animated
    // params. The first one's curves are shown when it is new to the list or moved to the top,
    // and only when it has an open panel.
    void setNodes(const std::vector<nodes::Expression*>& nodes, std::size_t opened);
    void setNodes(const std::vector<nodes::Expression*>& nodes) { setNodes(nodes, nodes.size()); }
    // A node changed (keys, a recompile): the tree and the curves follow.
    void nodeUpdated(const nodes::Expression* node);
    void setFrame(double frame);

    CurveView* view() const { return view_; }
    QTreeWidget* tree() const { return tree_; }

    // One drawn curve: a node's param component.
    struct Shown {
        nodes::Expression* node = nullptr;
        std::string knob;
        int component = 0;
        QColor colour;
    };
    const std::vector<Shown>& shown() const { return shown_; }
    // Shows exactly the curves of (node, param) (all components), for tests and tools.
    void showOnly(const nodes::Expression* node, const std::string& knob);

Q_SIGNALS:
    void frameRequested(int frame);  // the ruler was clicked or dragged

private:
    void rebuildTree();
    void collectShown();

    QTreeWidget* tree_;
    CurveView* view_;
    std::vector<nodes::Expression*> nodes_;
    std::vector<Shown> shown_;
    bool filling_ = false;
    // What is checked, by "node address/param/component" (kept across rebuilds).
    std::vector<std::string> checked_;
};

// The drawing and editing area of the curve editor.
class CurveView final : public QWidget {
    Q_OBJECT
public:
    explicit CurveView(CurveEditor& editor);

    // Data space shown: frames [f1, f2] across, values [v1, v2] up.
    QRectF range() const { return QRectF(f1_, v1_, f2_ - f1_, v2_ - v1_); }
    void setRange(double f1, double f2, double v1, double v2);
    void frameAll(bool selectedOnly);
    void setFrame(double frame);
    void curvesChanged();  // the shown curves or their keys changed

    // Keys: (curve index in CurveEditor::shown(), frame).
    struct KeyRef {
        int curve = 0;
        double frame = 0.0;
        bool operator==(const KeyRef& o) const { return curve == o.curve && frame == o.frame; }
    };
    const std::vector<KeyRef>& selection() const { return selection_; }
    void select(std::vector<KeyRef> keys);
    // Edits on the selection (also what the mouse and menu do).
    void moveSelected(double dFrame, double dValue);
    void deleteSelected();
    void setSelectedInterp(graph::Interp interp);
    // Copy and paste of keys (Ctrl+C, Ctrl+V; an in-app clipboard). Copying keeps each key's frame
    // relative to the first; pasting puts the first at `frame` on the curves they came from (matched
    // by node id, param and component; others are skipped) and selects the pasted keys. False when
    // nothing was pasted.
    void copySelected();
    bool pasteAt(double frame);
    bool hasClip() const { return !clip_.empty(); }
    // Adds a key on curve `curve` at `frame` with the curve's value there (false: no such curve).
    bool addKey(int curve, double frame);
    // Tangents of the selected keys: a slope (value per frame, tied) or back to automatic (nullopt).
    void setSelectedSlopes(std::optional<double> slope);
    // A key's tangent handle: where it is drawn (kHandle px from the key along its in or out
    // slope; false if there is no such key), and dragging it to widget position `at` (tied unless
    // the key is broken or breakThem: Alt held when the drag began).
    bool handlePos(const KeyRef& key, bool out, QPointF& at) const;
    void dragHandle(const KeyRef& key, bool out, QPointF at, bool breakThem);
    static constexpr double kHandle = 40.0;

    // Widget <-> data coordinates.
    QPointF toWidget(double frame, double value) const;
    QPointF toData(QPointF widget) const;
    QRectF plot() const;  // the curves' area (below the ruler, right of the value labels)
    static constexpr int kRuler = 20, kLabels = 54;

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    bool event(QEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;

private:
    struct DragKey {
        KeyRef ref;
        graph::Key original;
        double current = 0.0;  // the frame it is at now
    };
    // The key under widget position p (within a few pixels), if any.
    bool keyAt(QPointF p, KeyRef& out) const;
    // The curve passing near widget position p, or -1.
    int curveAt(QPointF p) const;
    // A selected key's handle under p (within a few pixels).
    bool handleAt(QPointF p, KeyRef& key, bool& out) const;
    const graph::Curve* curveOf(int curve) const;
    void applyDrag(QPointF now, bool freeFrames);

    CurveEditor& editor_;
    double f1_ = 0.0, f2_ = 100.0, v1_ = -0.1, v2_ = 1.1;
    double frame_ = 1.0;
    bool framedOnce_ = false;
    std::vector<KeyRef> selection_;
    enum class Mode { None, Pan, Box, MoveKeys, Ruler, Handle } mode_ = Mode::None;
    KeyRef handleKey_;
    bool handleOut_ = false, handleBreak_ = false;
    QPointF pressAt_, lastAt_;
    QRectF box_;
    std::vector<DragKey> drag_;
    struct Clip {
        std::uint64_t node = 0;  // the node's id
        std::string knob;
        int component = 0;
        double dFrame = 0.0;  // from the first copied key
        graph::Key key;
    };
    std::vector<Clip> clip_;
};

}  // namespace tc::app
