#pragma once

#include <QGraphicsPathItem>

namespace tc::app {

class NodeItem;

// A pipe from a node's output down to another node's input: a vertical cubic curve.
class EdgeItem final : public QGraphicsPathItem {
public:
    enum { Type = UserType + 3 };
    EdgeItem(NodeItem* source, NodeItem* dest, int input);
    int type() const override { return Type; }

    NodeItem* source() const { return source_; }
    NodeItem* dest() const { return dest_; }
    int input() const { return input_; }
    void updatePath();

    // The pipe shape between two scene points, output end first.
    static QPainterPath pipe(QPointF from, QPointF to);

private:
    NodeItem* source_;
    NodeItem* dest_;
    int input_;
};

}  // namespace tc::app
