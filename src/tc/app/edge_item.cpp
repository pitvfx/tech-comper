#include "tc/app/edge_item.h"

#include <QPen>

#include <algorithm>
#include <cmath>

#include "tc/app/node_item.h"

namespace tc::app {

EdgeItem::EdgeItem(NodeItem* source, NodeItem* dest, int input) : source_(source), dest_(dest), input_(input) {
    setPen(QPen(QColor(190, 190, 195), 1.6));
    setZValue(0);
    updatePath();
}

void EdgeItem::updatePath() { setPath(pipe(source_->outputAnchor(), dest_->inputAnchor(input_))); }

QPainterPath EdgeItem::pipe(QPointF from, QPointF to) {
    QPainterPath path(from);
    const qreal bend = std::max(30.0, std::abs(to.y() - from.y()) * 0.5);
    path.cubicTo(from + QPointF(0, bend), to - QPointF(0, bend), to);
    return path;
}

}  // namespace tc::app
