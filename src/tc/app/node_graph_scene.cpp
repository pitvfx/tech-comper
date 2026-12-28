#include "tc/scene/macros.h"
#include "tc/app/node_graph_scene.h"

#include <QGraphicsPathItem>
#include <QGraphicsSceneMouseEvent>
#include <QPainter>

#include <cmath>
#include <vector>

#include "tc/app/edge_item.h"
#include "tc/app/node_item.h"
#include "tc/nodes/script.h"
#ifdef TC_HAVE_IO
#include "tc/io/read.h"
#include "tc/io/write.h"
#endif

namespace tc::app {

NodeGraphScene::NodeGraphScene(graph::Graph& graph, QObject* parent) : QGraphicsScene(parent), graph_(graph) {
    setSceneRect(-5000, -5000, 10000, 10000);
    graph_.addListener(this);
    for (graph::Node* n : graph_.nodes()) nodeAdded(*n);
    for (graph::Node* n : graph_.nodes()) syncEdgesInto(*n);
    connect(this, &QGraphicsScene::selectionChanged, this, [this] { Q_EMIT selectedNodeChanged(selectedNode()); });
}

NodeGraphScene::~NodeGraphScene() {
    graph_.removeListener(this);
    // Remove the items while this is still a NodeGraphScene: left to ~QGraphicsScene, removing a
    // selected item emits selectionChanged into our handler on a half-destroyed object (UBSan).
    blockSignals(true);
    clear();
    items_.clear();
    edges_.clear();
    dragPipe_ = nullptr;
    fixed_ = hover_ = nullptr;
}

NodeItem* NodeGraphScene::itemFor(const graph::Node* node) const {
    const auto it = items_.find(node);
    return it == items_.end() ? nullptr : it->second;
}

EdgeItem* NodeGraphScene::edgeInto(const graph::Node* node, int input) const {
    const auto it = edges_.find({node, input});
    return it == edges_.end() ? nullptr : it->second;
}

void NodeGraphScene::setFrame(double frame) {
    frame_ = frame;
    for (auto& [node, item] : items_) item->refresh();
}

QStringList NodeGraphScene::nodeTypes() {
    QStringList types{"Script"};
#ifdef TC_HAVE_IO
    types << "Read" << "Write";
#endif
    return types;
}

graph::Node* NodeGraphScene::createNode(const QString& type, QPointF pos) {
    graph::Node* node = nullptr;
    if (type == "Script") {
        auto& e = graph_.create<nodes::Script>();
        e.setSource("input src;\nout = src(x, y);\n");
        node = &e;
    }
#ifdef TC_HAVE_IO
    else if (type == "Read") {
        node = &graph_.create<io::Read>("");
    } else if (type == "Write") {
        node = &graph_.create<io::Write>();
    }
#endif
    if (node) graph_.setPosition(*node, pos.x(), pos.y());
    return node;
}

graph::Node* NodeGraphScene::createMacro(const QString& name, QPointF pos) {
    const std::string macro = name.toStdString();
    const auto text = scene::MacroLibrary::instance().find(macro);
    if (!text) return nullptr;
    auto& e = graph_.create<nodes::Script>();
    e.setSource(*text);
    e.setMacro(macro);
    for (int i = 1;; ++i)
        if (graph_.rename(e, macro + std::to_string(i))) break;
    graph_.setPosition(e, pos.x(), pos.y());
    return &e;
}

void NodeGraphScene::deleteSelected() {
    std::vector<graph::Node*> doomed;
    for (QGraphicsItem* i : selectedItems())
        if (i->type() == NodeItem::Type) doomed.push_back(&static_cast<NodeItem*>(i)->node());
    for (graph::Node* n : doomed) graph_.remove(*n);
}

bool NodeGraphScene::connectPorts(PortItem* a, PortItem* b) {
    if (!a || !b || a->kind() == b->kind()) return false;
    PortItem* out = a->kind() == PortItem::Kind::Output ? a : b;
    PortItem* in = out == a ? b : a;
    return graph_.connect(in->owner()->node(), in->index(), &out->owner()->node());
}

std::vector<graph::Node*> NodeGraphScene::selectedNodes() const {
    std::vector<graph::Node*> out;
    for (graph::Node* n : graph_.nodes())
        if (NodeItem* item = itemFor(n); item && item->isSelected()) out.push_back(n);
    return out;
}

void NodeGraphScene::selectNodes(const std::vector<graph::Node*>& nodes) {
    clearSelection();
    for (graph::Node* n : nodes)
        if (NodeItem* item = itemFor(n)) item->setSelected(true);
}

graph::Node* NodeGraphScene::selectedNode() const {
    graph::Node* only = nullptr;
    for (QGraphicsItem* i : selectedItems()) {
        if (i->type() != NodeItem::Type) continue;
        if (only) return nullptr;
        only = &static_cast<NodeItem*>(i)->node();
    }
    return only;
}

void NodeGraphScene::nodeItemMoved(NodeItem* item) {
    updateEdgesOf(item);
    if (movingFromGraph_) return;
    Q_EMIT layoutChanged();
    movingFromGraph_ = true;  // the graph's nodeMoved echo must not move the item again
    graph_.setPosition(item->node(), item->pos().x(), item->pos().y());
    movingFromGraph_ = false;
}

void NodeGraphScene::nodeAdded(graph::Node& node) {
    auto* item = new NodeItem(*this, node);
    items_[&node] = item;
    addItem(item);
    const auto p = graph_.position(node);
    movingFromGraph_ = true;
    item->setPos(p.x, p.y);
    movingFromGraph_ = false;
    Q_EMIT graphChanged();
}

void NodeGraphScene::nodeRemoved(graph::Node& node) {
    Q_EMIT nodeAboutToBeRemoved(&node);
    if (dragPipe_ && (fixed_ && &fixed_->owner()->node() == &node)) endDrag();
    for (auto it = edges_.begin(); it != edges_.end();) {
        if (it->first.first == &node || &it->second->source()->node() == &node) {
            delete it->second;
            it = edges_.erase(it);
        } else {
            ++it;
        }
    }
    if (NodeItem* item = itemFor(&node)) {
        items_.erase(&node);
        delete item;
    }
    Q_EMIT graphChanged();
}

void NodeGraphScene::nodeChanged(graph::Node& node) {
    NodeItem* item = itemFor(&node);
    if (!item) return;
    if (hover_ && hover_->owner() == item) hover_ = nullptr;  // its ports may be rebuilt
    if (fixed_ && fixed_->owner() == item && fixed_->kind() == PortItem::Kind::Input) endDrag();
    item->refresh();
    syncEdgesInto(node);
    updateEdgesOf(item);
    Q_EMIT nodeUpdated(&node);
    refreshReferences();
    Q_EMIT graphChanged();
}

void NodeGraphScene::refreshReferences() {
    for (auto& [n, item] : items_)
        if (auto* e = dynamic_cast<const nodes::Script*>(n); e && e->referenceErrors() != item->referenceErrors()) item->refresh();
}

void NodeGraphScene::connectionChanged(graph::Node& node, int) {
    if (NodeItem* item = itemFor(&node)) item->refresh();  // "needs ..." follows the connections
    syncEdgesInto(node);
    Q_EMIT nodeUpdated(&node);  // panels: a channel param's menu lists the new input's channels
    refreshReferences();
    Q_EMIT graphChanged();
}

void NodeGraphScene::nodeMoved(graph::Node& node) {
    if (movingFromGraph_) return;
    NodeItem* item = itemFor(&node);
    if (!item) return;
    const auto p = graph_.position(node);
    movingFromGraph_ = true;
    item->setPos(p.x, p.y);
    movingFromGraph_ = false;
}

void NodeGraphScene::syncEdgesInto(graph::Node& node) {
    NodeItem* dest = itemFor(&node);
    for (auto it = edges_.lower_bound({&node, 0}); it != edges_.end() && it->first.first == &node;) {
        const int i = it->first.second;
        const graph::Node* src = i < node.inputCount() ? node.input(i) : nullptr;
        if (!src || &it->second->source()->node() != src || !dest) {
            delete it->second;
            it = edges_.erase(it);
        } else {
            it->second->updatePath();
            ++it;
        }
    }
    if (!dest) return;
    for (int i = 0; i < node.inputCount(); ++i) {
        const graph::Node* src = node.input(i);
        if (!src || edges_.count({&node, i})) continue;
        NodeItem* source = itemFor(src);
        if (!source) continue;
        auto* e = new EdgeItem(source, dest, i);
        addItem(e);
        edges_[{&node, i}] = e;
    }
}

void NodeGraphScene::updateEdgesOf(const NodeItem* item) {
    for (auto& [key, e] : edges_)
        if (e->source() == item || e->dest() == item) e->updatePath();
}

PortItem* NodeGraphScene::portAt(QPointF scenePos) const {
    // A little slack around the small circles.
    for (QGraphicsItem* i : items(QRectF(scenePos - QPointF(6, 6), QSizeF(12, 12))))
        if (i->type() == PortItem::Type) return static_cast<PortItem*>(i);
    return nullptr;
}

void NodeGraphScene::mouseDoubleClickEvent(QGraphicsSceneMouseEvent* event) {
    if (event->button() == Qt::LeftButton && !portAt(event->scenePos()))
        for (QGraphicsItem* i = itemAt(event->scenePos(), QTransform()); i; i = i->parentItem())
            if (i->type() == NodeItem::Type) {
                Q_EMIT nodeDoubleClicked(&static_cast<NodeItem*>(i)->node());
                event->accept();
                return;
            }
    QGraphicsScene::mouseDoubleClickEvent(event);
}

void NodeGraphScene::mousePressEvent(QGraphicsSceneMouseEvent* event) {
    if (event->button() == Qt::LeftButton && !dragPipe_) {
        if (PortItem* port = portAt(event->scenePos())) {
            fixed_ = port;
            if (port->kind() == PortItem::Kind::Input) {
                graph::Node& n = port->owner()->node();
                if (const graph::Node* src = n.input(port->index()); src && itemFor(src)) {
                    // Pick up the end of an existing pipe: it now hangs from its source's output.
                    detachNode_ = &n;
                    detachInput_ = port->index();
                    fixed_ = itemFor(src)->outputPort();
                    if (EdgeItem* e = edgeInto(&n, port->index())) e->setVisible(false);
                }
            }
            dragPipe_ = addPath(QPainterPath(), QPen(QColor(255, 210, 90), 1.6, Qt::DashLine));
            dragPipe_->setZValue(5);
            mouseMoveEvent(event);
            event->accept();
            return;
        }
    }
    QGraphicsScene::mousePressEvent(event);
}

void NodeGraphScene::mouseMoveEvent(QGraphicsSceneMouseEvent* event) {
    if (!dragPipe_) return QGraphicsScene::mouseMoveEvent(event);
    const QPointF at = event->scenePos();
    const QPointF anchor = fixed_->scenePos();
    dragPipe_->setPath(fixed_->kind() == PortItem::Kind::Output ? EdgeItem::pipe(anchor, at) : EdgeItem::pipe(at, anchor));
    PortItem* over = portAt(at);
    if (over && (over->kind() == fixed_->kind() || over->owner() == fixed_->owner())) over = nullptr;
    if (over != hover_) {
        if (hover_) hover_->setHighlighted(false);
        hover_ = over;
        if (hover_) hover_->setHighlighted(true);
    }
    event->accept();
}

void NodeGraphScene::mouseReleaseEvent(QGraphicsSceneMouseEvent* event) {
    if (!dragPipe_) return QGraphicsScene::mouseReleaseEvent(event);
    PortItem* target = hover_;
    graph::Node* detached = detachNode_;
    const int detachedInput = detachInput_;
    PortItem* fixed = fixed_;
    endDrag();
    if (detached) {
        // Moving an existing pipe: drop it on another input, or on nothing to disconnect.
        const bool same = target && target->kind() == PortItem::Kind::Input && &target->owner()->node() == detached &&
                          target->index() == detachedInput;
        if (!same) {
            graph_.disconnect(*detached, detachedInput);
            if (target) connectPorts(fixed, target);
        } else if (EdgeItem* e = edgeInto(detached, detachedInput)) {
            e->setVisible(true);
        }
    } else if (target) {
        connectPorts(fixed, target);
    }
    event->accept();
}

void NodeGraphScene::endDrag() {
    if (hover_) hover_->setHighlighted(false);
    hover_ = nullptr;
    if (detachNode_)
        if (EdgeItem* e = edgeInto(detachNode_, detachInput_)) e->setVisible(true);
    detachNode_ = nullptr;
    detachInput_ = -1;
    fixed_ = nullptr;
    delete dragPipe_;
    dragPipe_ = nullptr;
}

void NodeGraphScene::drawBackground(QPainter* p, const QRectF& rect) {
    p->fillRect(rect, QColor(38, 38, 41));
    const qreal step = 25;
    QPen minor(QColor(46, 46, 50), 0), major(QColor(55, 55, 60), 0);
    for (qreal x = std::floor(rect.left() / step) * step; x < rect.right(); x += step) {
        p->setPen(std::fmod(std::abs(x), step * 4) < 0.5 ? major : minor);
        p->drawLine(QPointF(x, rect.top()), QPointF(x, rect.bottom()));
    }
    for (qreal y = std::floor(rect.top() / step) * step; y < rect.bottom(); y += step) {
        p->setPen(std::fmod(std::abs(y), step * 4) < 0.5 ? major : minor);
        p->drawLine(QPointF(rect.left(), y), QPointF(rect.right(), y));
    }
}

}  // namespace tc::app
