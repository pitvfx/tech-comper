#pragma once

#include <string>

#include <QColor>
#include <QGraphicsEllipseItem>
#include <QGraphicsItem>
#include <QString>
#include <QStringList>

#include <vector>

#include "tc/graph/node.h"

namespace tc::app {

class NodeGraphScene;
class NodeItem;

// A connection point: the inputs along a node's top edge, its output at the bottom.
class PortItem final : public QGraphicsEllipseItem {
public:
    enum class Kind { Input, Output };
    enum { Type = UserType + 2 };
    static constexpr qreal kRadius = 5.0;

    PortItem(NodeItem* owner, Kind kind, int index);
    int type() const override { return Type; }

    NodeItem* owner() const { return owner_; }
    Kind kind() const { return kind_; }
    int index() const { return index_; }
    void setHighlighted(bool on);

private:
    NodeItem* owner_;
    Kind kind_;
    int index_;
};

// A node in the graph view: a rounded box with the node's name and a short status line
// (Read: the file; Script: gather/scatter, or the first compile error, outlined red).
// Moving it moves the graph node (Graph::setPosition).
class NodeItem final : public QGraphicsItem {
public:
    enum { Type = UserType + 1 };
    static constexpr qreal kWidth = 150.0, kHeight = 44.0;

    NodeItem(NodeGraphScene& scene, graph::Node& node);
    int type() const override { return Type; }

    graph::Node& node() const { return node_; }
    // Re-read the node: name, status, input ports.
    void refresh();

    int inputCount() const { return static_cast<int>(inputs_.size()); }
    PortItem* inputPort(int i) const { return i >= 0 && i < inputCount() ? inputs_[static_cast<std::size_t>(i)] : nullptr; }
    PortItem* outputPort() const { return output_; }
    // Scene positions where pipes attach.
    QPointF inputAnchor(int i) const;
    QPointF outputAnchor() const;
    bool hasError() const { return error_; }
    // The errors of the node's measured references it shows (another node's edit can change them).
    const std::vector<std::string>& referenceErrors() const { return referenceErrors_; }
    bool isDisabled() const { return disabled_; }
    const QString& status() const { return status_; }

    QRectF boundingRect() const override;
    void paint(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget) override;

protected:
    QVariant itemChange(GraphicsItemChange change, const QVariant& value) override;

private:
    NodeGraphScene& scene_;
    graph::Node& node_;
    QString title_, status_;
    QStringList inputLabels_;
    QColor color_;
    std::vector<std::string> referenceErrors_;
    bool error_ = false;
    bool disabled_ = false;  // a disabled Script: greyed, struck through
    bool missing_ = false;  // a required input isn't connected
    std::vector<PortItem*> inputs_;
    PortItem* output_ = nullptr;
};

}  // namespace tc::app
