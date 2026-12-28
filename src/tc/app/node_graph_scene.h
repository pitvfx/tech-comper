#pragma once

#include <QGraphicsScene>
#include <QStringList>

#include <map>
#include <unordered_map>
#include <utility>

#include "tc/graph/graph.h"

class QGraphicsPathItem;

namespace tc::app {

class EdgeItem;
class NodeItem;
class PortItem;

// The node graph as a Qt scene: one NodeItem per node, one EdgeItem per connection. It mirrors a
// graph::Graph through GraphListener; edits (create, connect, delete) go to the Graph, and the
// scene follows its notifications, so code that edits the Graph directly is shown too.
//
// Pipes: drag from an output port to an input port (or the other way). Dragging the end of an
// existing pipe off its input re-routes it, or disconnects it when dropped on nothing. The
// Graph refuses connections that would make a cycle.
class NodeGraphScene final : public QGraphicsScene, public graph::GraphListener {
    Q_OBJECT
public:
    explicit NodeGraphScene(graph::Graph& graph, QObject* parent = nullptr);
    ~NodeGraphScene() override;

    graph::Graph& graph() const { return graph_; }
    NodeItem* itemFor(const graph::Node* node) const;
    EdgeItem* edgeInto(const graph::Node* node, int input) const;
    std::size_t edgeCount() const { return edges_.size(); }

    // The frame the view shows (status lines, e.g. a Read's file at that frame).
    double frame() const { return frame_; }
    void setFrame(double frame);

    // The node types the create menu offers.
    static QStringList nodeTypes();
    // Creates a node of `type` (one of nodeTypes()) with its top-left at `pos`.
    graph::Node* createNode(const QString& type, QPointF pos);
    // Creates a macro node: a Script with the macro's code (scene::MacroLibrary) and the
    // 1920x1080 format, named "<name>1", "<name>2"... Null if the library has no such macro.
    graph::Node* createMacro(const QString& name, QPointF pos);
    void deleteSelected();
    // Connects an output port to an input port (either order). False if the graph refuses.
    bool connectPorts(PortItem* a, PortItem* b);
    // The only selected node, else null.
    graph::Node* selectedNode() const;
    // Every selected node (in the graph's order).
    std::vector<graph::Node*> selectedNodes() const;
    // Selects exactly these nodes.
    void selectNodes(const std::vector<graph::Node*>& nodes);

    // From NodeItem: it was moved.
    void nodeItemMoved(NodeItem* item);

    // graph::GraphListener
    void nodeAdded(graph::Node& node) override;
    void nodeRemoved(graph::Node& node) override;
    void nodeChanged(graph::Node& node) override;
    void connectionChanged(graph::Node& node, int input) override;
    void nodeMoved(graph::Node& node) override;
    void ocioChanged() override {  // the scene's OCIO config setting: MainWindow loads it
        Q_EMIT sceneOcioChanged();
        Q_EMIT graphChanged();
    }
    void formatChanged() override {  // the scene format: generators re-render, panels show it
        Q_EMIT sceneFormatChanged();
        Q_EMIT graphChanged();
    }

Q_SIGNALS:
    // The graph's scene format changed (Graph::setFormat).
    void sceneFormatChanged();
    // The graph's OCIO config setting changed (Graph::setOcio).
    void sceneOcioChanged();
    void selectedNodeChanged(tc::graph::Node* node);
    void nodeAboutToBeRemoved(tc::graph::Node* node);
    void nodeUpdated(tc::graph::Node* node);
    // Something that can change pixels: a node added, removed, changed or (dis)connected.
    void graphChanged();
    // A node moved (by hand or by the graph): the scene's layout changed, not its pixels.
    void layoutChanged();
    // A node was double-clicked (open its properties).
    void nodeDoubleClicked(tc::graph::Node* node);

protected:
    void mouseDoubleClickEvent(QGraphicsSceneMouseEvent* event) override;
    void mousePressEvent(QGraphicsSceneMouseEvent* event) override;
    void mouseMoveEvent(QGraphicsSceneMouseEvent* event) override;
    void mouseReleaseEvent(QGraphicsSceneMouseEvent* event) override;
    void drawBackground(QPainter* painter, const QRectF& rect) override;

private:
    void syncEdgesInto(graph::Node& node);
    void updateEdgesOf(const NodeItem* item);
    PortItem* portAt(QPointF scenePos) const;
    void endDrag();

    // Items whose measured references broke or were mended by another node's change.
    void refreshReferences();
    graph::Graph& graph_;
    double frame_ = 1.0;
    std::unordered_map<const graph::Node*, NodeItem*> items_;
    std::map<std::pair<const graph::Node*, int>, EdgeItem*> edges_;  // by (destination, input)
    bool movingFromGraph_ = false;

    // A pipe being dragged: `fixed_` is the end that stays (an output, or an input).
    QGraphicsPathItem* dragPipe_ = nullptr;
    PortItem* fixed_ = nullptr;
    graph::Node* detachNode_ = nullptr;  // dragging an existing pipe off this input
    int detachInput_ = -1;
    PortItem* hover_ = nullptr;
};

}  // namespace tc::app
