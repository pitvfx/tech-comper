#include "tc/nodes/expression.h"
#include "tc/scene/macros.h"
#include "tc/app/node_graph_view.h"

#include <QAction>
#include <QContextMenuEvent>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QScrollBar>
#include <QWheelEvent>
#include <QWidgetAction>

#include <algorithm>
#include <cmath>

#include "tc/app/node_graph_scene.h"
#include "tc/app/node_item.h"

namespace tc::app {

NodeGraphView::NodeGraphView(NodeGraphScene* scene, QWidget* parent) : QGraphicsView(scene, parent), scene_(scene) {
    setRenderHint(QPainter::Antialiasing);
    setDragMode(QGraphicsView::RubberBandDrag);
    setTransformationAnchor(QGraphicsView::AnchorUnderMouse);
    setViewportUpdateMode(QGraphicsView::FullViewportUpdate);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setFocusPolicy(Qt::StrongFocus);
}

void NodeGraphView::frameNodes(bool selectedOnly) {
    QRectF box;
    for (QGraphicsItem* i : scene_->items())
        if (i->type() == NodeItem::Type && (!selectedOnly || i->isSelected())) box |= i->sceneBoundingRect();
    if (box.isNull()) {
        if (selectedOnly) return frameNodes(false);
        return;
    }
    fitInView(box.adjusted(-80, -80, 80, 80), Qt::KeepAspectRatio);
    // Not closer than 1:1 when framing a single small node.
    if (transform().m11() > 1.0) setTransform(QTransform());
    centerOn(box.center());
}

void NodeGraphView::showCreateMenu(QPoint viewPos) {
    const QPointF at = mapToScene(viewPos);
    QMenu menu(this);
    auto* filter = new QLineEdit(&menu);
    filter->setPlaceholderText("node type");
    auto* filterAction = new QWidgetAction(&menu);
    filterAction->setDefaultWidget(filter);
    menu.addAction(filterAction);
    menu.addSeparator();
    std::vector<QAction*> types;
    for (const QString& t : NodeGraphScene::nodeTypes()) types.push_back(menu.addAction(t));
    // Macros (scene::MacroLibrary) after the built-in types; their actions carry the name as data.
    const std::vector<std::string> macros = scene::MacroLibrary::instance().names();
    if (!macros.empty()) menu.addSeparator();
    for (const std::string& m : macros) {
        QAction* a = menu.addAction(QString::fromStdString(m));
        a->setData(QString::fromStdString(m));
        types.push_back(a);
    }
    QObject::connect(filter, &QLineEdit::textChanged, &menu, [&](const QString& text) {
        for (QAction* a : types) a->setVisible(a->text().contains(text, Qt::CaseInsensitive));
    });
    QAction* chosen = nullptr;
    QObject::connect(filter, &QLineEdit::returnPressed, &menu, [&] {
        for (QAction* a : types)
            if (a->isVisible()) {
                chosen = a;
                menu.close();
                return;
            }
    });
    filter->setFocus();
    if (QAction* a = menu.exec(mapToGlobal(viewPos))) chosen = a;
    if (!chosen || chosen == filterAction) return;
    const QPointF topLeft = at - QPointF(NodeItem::kWidth / 2, NodeItem::kHeight / 2);
    graph::Node* n = chosen->data().isValid() ? scene_->createMacro(chosen->data().toString(), topLeft)
                                              : scene_->createNode(chosen->text(), topLeft);
    if (n) {
        scene_->clearSelection();
        if (NodeItem* item = scene_->itemFor(n)) item->setSelected(true);
        Q_EMIT nodeCreated(n);
    }
}

void NodeGraphView::wheelEvent(QWheelEvent* event) {
    const double factor = std::pow(1.0015, event->angleDelta().y());
    const double now = transform().m11();
    const double next = std::clamp(now * factor, 0.1, 4.0);
    scale(next / now, next / now);
    event->accept();
}

void NodeGraphView::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::MiddleButton || (event->button() == Qt::LeftButton && (event->modifiers() & Qt::AltModifier))) {
        panning_ = true;
        lastPan_ = event->pos();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }
    QGraphicsView::mousePressEvent(event);
}

void NodeGraphView::mouseMoveEvent(QMouseEvent* event) {
    if (panning_) {
        const QPoint d = event->pos() - lastPan_;
        lastPan_ = event->pos();
        horizontalScrollBar()->setValue(horizontalScrollBar()->value() - d.x());
        verticalScrollBar()->setValue(verticalScrollBar()->value() - d.y());
        event->accept();
        return;
    }
    QGraphicsView::mouseMoveEvent(event);
}

void NodeGraphView::mouseReleaseEvent(QMouseEvent* event) {
    if (panning_ && (event->button() == Qt::MiddleButton || event->button() == Qt::LeftButton)) {
        panning_ = false;
        unsetCursor();
        event->accept();
        return;
    }
    QGraphicsView::mouseReleaseEvent(event);
}

void NodeGraphView::keyPressEvent(QKeyEvent* event) {
    if (event->modifiers() == Qt::ControlModifier) {
        switch (event->key()) {
        case Qt::Key_C: Q_EMIT copyRequested(); return;
        case Qt::Key_X: Q_EMIT cutRequested(); return;
        case Qt::Key_V: Q_EMIT pasteRequested(); return;
        case Qt::Key_D: Q_EMIT duplicateRequested(); return;
        default: break;
        }
    }
    switch (event->key()) {
    case Qt::Key_Tab: showCreateMenu(mapFromGlobal(QCursor::pos())); return;
    case Qt::Key_F: frameNodes(true); return;
    case Qt::Key_1: Q_EMIT viewRequested(); return;
    case Qt::Key_2: Q_EMIT compareRequested(); return;
    case Qt::Key_D:
        if (event->modifiers() == Qt::NoModifier) {
            Q_EMIT disableRequested();
            return;
        }
        break;
    case Qt::Key_S:
        if (event->modifiers() == Qt::NoModifier) {
            Q_EMIT sceneSettingsRequested();
            return;
        }
        break;
    case Qt::Key_Delete:
    case Qt::Key_Backspace: scene_->deleteSelected(); return;
    default: QGraphicsView::keyPressEvent(event);
    }
}

void NodeGraphView::contextMenuEvent(QContextMenuEvent* event) {
    // On a macro node: its own menu; elsewhere the create menu.
    for (QGraphicsItem* i = itemAt(event->pos()); i; i = i->parentItem()) {
        if (i->type() != NodeItem::Type) continue;
        graph::Node* node = &static_cast<NodeItem*>(i)->node();
        auto* e = dynamic_cast<nodes::Expression*>(node);
        if (!e || e->macro().empty()) break;
        QMenu menu(this);
        QAction* convert = menu.addAction("Convert to Expression");
        convert->setToolTip("Make this macro node a plain script whose code shows");
        if (menu.exec(event->globalPos()) == convert) Q_EMIT convertMacroRequested(node);
        return;
    }
    showCreateMenu(event->pos());
}

}  // namespace tc::app
