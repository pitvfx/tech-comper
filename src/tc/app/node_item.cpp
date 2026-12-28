#include "tc/scene/macros.h"
#include "tc/app/node_item.h"

#include <QFileInfo>

#include <algorithm>
#include <QFontMetricsF>
#include <QPainter>
#include <QStyleOptionGraphicsItem>

#include "tc/app/node_graph_scene.h"
#include "tc/nodes/script.h"
#ifdef TC_HAVE_IO
#include "tc/io/read.h"
#include "tc/io/write.h"
#endif

namespace tc::app {

PortItem::PortItem(NodeItem* owner, Kind kind, int index)
    : QGraphicsEllipseItem(-kRadius, -kRadius, 2 * kRadius, 2 * kRadius, owner), owner_(owner), kind_(kind), index_(index) {
    setAcceptHoverEvents(true);
    setCursor(Qt::CrossCursor);
    setZValue(1);
    setHighlighted(false);
}

void PortItem::setHighlighted(bool on) {
    setPen(QPen(on ? QColor(255, 210, 90) : QColor(30, 30, 30), on ? 2.0 : 1.0));
    setBrush(on ? QColor(255, 210, 90) : QColor(200, 200, 200));
}

NodeItem::NodeItem(NodeGraphScene& scene, graph::Node& node) : scene_(scene), node_(node) {
    setFlags(ItemIsMovable | ItemIsSelectable | ItemSendsGeometryChanges);
    setZValue(2);
    output_ = new PortItem(this, PortItem::Kind::Output, 0);
    output_->setPos(kWidth / 2, kHeight);
    refresh();
}

void NodeItem::refresh() {
    prepareGeometryChange();
    title_ = QString::fromStdString(node_.name());
    error_ = false;
    disabled_ = false;
    missing_ = false;
    status_.clear();
    color_ = QColor(90, 90, 96);
    QString tip;
    if (auto* e = dynamic_cast<const nodes::Script*>(&node_)) {
        color_ = QColor(64, 88, 120);
        if (!e->ok()) {
            error_ = true;
            for (const auto& d : e->diagnostics())
                if (d.severity == expr::Diagnostic::Severity::Error) {
                    status_ = QString("%1:%2 %3").arg(d.line).arg(d.column).arg(QString::fromStdString(d.message));
                    break;
                }
            if (status_.isEmpty()) status_ = "error";
        } else {
            status_ = e->isScatter() ? "scatter" : "gather";
            if (!e->knobs().empty()) status_ += QString(" · %1 param%2").arg(e->knobs().size()).arg(e->knobs().size() == 1 ? "" : "s");
            if (const auto missing = e->missingInputs(); !missing.empty()) {
                QStringList names;
                for (const std::string& n : missing) names << QString::fromStdString(n);
                status_ = "needs " + names.join(", ");
                missing_ = true;
            }
        }
        referenceErrors_ = e->referenceErrors();
        if (!error_ && !referenceErrors_.empty()) {
            error_ = true;
            status_ = QString::fromStdString(referenceErrors_.front());
            tip = status_;
        }
        if (e->disabled()) {
            // Disabled: greyed and struck through; it passes its first input (or black).
            disabled_ = true;
            error_ = false;
            missing_ = false;
            color_ = QColor(70, 70, 74);
            status_ = "disabled";
        }
        if (!e->macro().empty()) {
            // A macro node: its name first; amber when its file isn't in the macro folders.
            const QString macro = QString::fromStdString(e->macro());
            status_ = status_.isEmpty() ? macro : macro + " · " + status_;
            if (!scene::MacroLibrary::instance().find(e->macro())) {
                missing_ = true;
                QStringList folders;
                for (const std::string& f : scene::MacroLibrary::instance().folders()) folders << QString::fromStdString(f);
                tip = QString("macro '%1' wasn't found in %2; using the copy saved in the scene")
                          .arg(macro, folders.isEmpty() ? QString("(no macro folders)") : folders.join(", "));
            }
        }
    }
#ifdef TC_HAVE_IO
    else if (auto* r = dynamic_cast<const io::Read*>(&node_)) {
        color_ = QColor(70, 110, 78);
        if (r->path().empty()) {
            status_ = "(no file)";
        } else {
            status_ = QFileInfo(QString::fromStdString(r->path())).fileName();
            const auto h = r->header(scene_.frame());
            if (!h->error.empty()) {
                error_ = true;
                status_ += " (missing)";
            }
        }
    } else if (auto* w = dynamic_cast<const io::Write*>(&node_)) {
        color_ = QColor(128, 92, 58);
        if (w->path().empty()) {
            status_ = "(no file)";
        } else {
            status_ = QFileInfo(QString::fromStdString(w->path())).fileName();
            status_ += w->firstFrame() == w->lastFrame() ? QString(" · %1").arg(w->firstFrame())
                                                         : QString(" · %1-%2").arg(w->firstFrame()).arg(w->lastFrame());
        }
    }
#endif
    else {
        status_ = QString::fromUtf8(node_.typeName().data(), static_cast<int>(node_.typeName().size()));
    }

    setToolTip(tip);

    // Input ports: evenly along the top edge, rebuilt when their number changes.
    inputLabels_.clear();
    for (int i = 0; i < node_.inputCount(); ++i) inputLabels_ << QString::fromStdString(node_.inputTitle(i));
    if (static_cast<int>(inputs_.size()) != node_.inputCount()) {
        for (PortItem* p : inputs_) delete p;
        inputs_.clear();
        for (int i = 0; i < node_.inputCount(); ++i) inputs_.push_back(new PortItem(this, PortItem::Kind::Input, i));
    }
    // Port tooltips: the input's name (what scripts and connections use), then its note.
    for (int i = 0; i < node_.inputCount(); ++i) {
        QString tip = QString::fromStdString(node_.inputLabel(i));
        if (const std::string t = node_.inputTooltip(i); !t.empty()) tip += (tip.isEmpty() ? "" : ": ") + QString::fromStdString(t);
        inputs_[static_cast<std::size_t>(i)]->setToolTip(tip);
    }
    for (int i = 0; i < inputCount(); ++i) inputs_[static_cast<std::size_t>(i)]->setPos(kWidth * (i + 1) / (inputCount() + 1), 0);
    update();
}

QPointF NodeItem::inputAnchor(int i) const {
    const PortItem* p = inputPort(i);
    return p ? p->scenePos() : mapToScene(QPointF(kWidth / 2, 0));
}

QPointF NodeItem::outputAnchor() const { return output_->scenePos(); }

QRectF NodeItem::boundingRect() const {
    // The box, the port labels above it and a margin for the selection outline.
    return QRectF(-6, -22, kWidth + 12, kHeight + 30);
}

void NodeItem::paint(QPainter* p, const QStyleOptionGraphicsItem*, QWidget*) {
    p->setRenderHint(QPainter::Antialiasing);
    const QRectF box(0, 0, kWidth, kHeight);
    QPen outline(error_ ? QColor(230, 70, 60) : isSelected() ? QColor(255, 210, 90) : missing_ ? QColor(220, 150, 60) : QColor(20, 20, 22),
                 error_ || isSelected() || missing_ ? 2.0 : 1.0);
    p->setPen(outline);
    p->setBrush(color_);
    p->drawRoundedRect(box, 6, 6);

    if (disabled_) {  // struck through, corner to corner
        p->setPen(QPen(QColor(200, 90, 80, 200), 2.0));
        p->drawLine(box.topLeft() + QPointF(4, 4), box.bottomRight() - QPointF(4, 4));
    }

    QFont titleFont = p->font();
    titleFont.setBold(true);
    p->setFont(titleFont);
    p->setPen(disabled_ ? QColor(160, 160, 164) : QColor(240, 240, 240));
    p->drawText(box.adjusted(8, 4, -8, -kHeight / 2), Qt::AlignLeft | Qt::AlignVCenter, title_);

    QFont small = p->font();
    small.setBold(false);
    small.setPointSizeF(small.pointSizeF() * 0.85);
    p->setFont(small);
    p->setPen(error_ ? QColor(255, 170, 160) : missing_ ? QColor(240, 190, 120) : QColor(200, 205, 212));
    const QString shown = QFontMetricsF(small).elidedText(status_, Qt::ElideRight, kWidth - 16);
    p->drawText(box.adjusted(8, kHeight / 2, -8, -4), Qt::AlignLeft | Qt::AlignVCenter, shown);

    // Input labels just right of their ports, clear of the pipes coming down into them.
    p->setPen(QColor(170, 175, 182));
    const qreal room = kWidth / (inputCount() + 1) - 10;
    for (int i = 0; i < inputCount(); ++i) {
        const QPointF at = inputs_[static_cast<std::size_t>(i)]->pos();
        const QRectF label(at.x() + PortItem::kRadius + 2, -20, std::max<qreal>(room, 30), 14);
        p->drawText(label, Qt::AlignLeft | Qt::AlignBottom, QFontMetricsF(small).elidedText(inputLabels_.value(i), Qt::ElideRight, label.width()));
    }
}

QVariant NodeItem::itemChange(GraphicsItemChange change, const QVariant& value) {
    if (change == ItemPositionHasChanged) scene_.nodeItemMoved(this);
    if (change == ItemSelectedHasChanged) update();
    return QGraphicsItem::itemChange(change, value);
}

}  // namespace tc::app
