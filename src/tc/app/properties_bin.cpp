#include "tc/nodes/script.h"
#include "tc/app/properties_bin.h"

#include "tc/app/knobs_widget.h"

#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QScrollArea>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>

#include "tc/app/properties_panel.h"
#include "tc/app/scene_settings.h"
#ifdef TC_HAVE_IO
#include "tc/io/write.h"
#endif

namespace tc::app {

PropertiesBin::PropertiesBin(graph::Graph& graph, QWidget* parent) : QWidget(parent), graph_(graph) {
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* content = new QWidget;
    stack_ = new QVBoxLayout(content);
    stack_->setContentsMargins(4, 4, 4, 4);
    stack_->setSpacing(6);
    hint_ = new QLabel("Double-click a node to edit it here.\nPress 1 in the node graph to view the selected node.");
    hint_->setAlignment(Qt::AlignCenter);
    hint_->setStyleSheet("color: rgb(140, 145, 155);");
    stack_->addWidget(hint_);
    stack_->addStretch(1);
    scroll->setWidget(content);
    outer->addWidget(scroll);
}

// Owners call closeAll() while the nodes still exist (panels hold rows bound to their knobs).
PropertiesBin::~PropertiesBin() = default;

std::vector<PropertiesBin::Entry>::iterator PropertiesBin::find(const graph::Node* node) {
    return std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.node == node; });
}
std::vector<PropertiesBin::Entry>::const_iterator PropertiesBin::find(const graph::Node* node) const {
    return std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.node == node; });
}

PropertiesPanel* PropertiesBin::open(graph::Node* node) {
    if (!node) return nullptr;
    if (auto it = find(node); it != entries_.end()) {  // to the top, expanded
        Entry e = *it;
        entries_.erase(it);
        entries_.insert(entries_.begin(), e);
        stack_->removeWidget(e.frame);
        stack_->insertWidget(0, e.frame);
        setCollapsed(node, false);
        Q_EMIT panelsChanged();
        return e.panel;
    }
    if (static_cast<int>(entries_.size()) >= kMaxPanels) close(entries_.back().node);

    auto* frame = new QFrame;
    frame->setFrameShape(QFrame::StyledPanel);
    auto* fl = new QVBoxLayout(frame);
    fl->setContentsMargins(4, 2, 4, 4);
    fl->setSpacing(2);
    auto* header = new QHBoxLayout;
    auto* arrow = new QToolButton;
    arrow->setArrowType(Qt::DownArrow);
    arrow->setAutoRaise(true);
    arrow->setToolTip("Collapse / expand");
    auto* title = new QLabel;
    auto* closeButton = new QToolButton;
    closeButton->setText("x");
    closeButton->setAutoRaise(true);
    closeButton->setToolTip("Close this panel");
    header->addWidget(arrow);
    header->addWidget(title, 1);
    header->addWidget(closeButton);
    fl->addLayout(header);
    auto* panel = new PropertiesPanel(graph_);
    panel->knobs()->setMeasures(evaluator_);
    panel->setFrame(frame_);
    panel->showNode(node);
    fl->addWidget(panel);
#ifdef TC_HAVE_IO
    connect(panel, &PropertiesPanel::renderRequested, this, &PropertiesBin::renderRequested);
#endif
    connect(panel->knobs(), &KnobsWidget::pathEditToggled, this,
            [this, node](const QString& knob, bool on) { Q_EMIT pathEditToggled(node, knob, on); });
    connect(panel->knobs(), &KnobsWidget::colorPickToggled, this,
            [this, node](const QString& knob, bool on) { Q_EMIT colorPickToggled(node, knob, on); });
    connect(arrow, &QToolButton::clicked, this, [this, node] { setCollapsed(node, !isCollapsed(node)); });
    connect(closeButton, &QToolButton::clicked, this, [this, node] { close(node); });

    entries_.insert(entries_.begin(), Entry{node, frame, arrow, title, panel});
    stack_->insertWidget(0, frame);
    updateTitle(entries_.front());
    updateHint();
    Q_EMIT panelsChanged();
    return panel;
}

void PropertiesBin::refreshMeasured() {
    for (Entry& e : entries_) e.panel->refreshMeasured();
}

void PropertiesBin::setMeasureError(quint64 node, const QString& error) {
    for (Entry& e : entries_)
        if (e.panel->node() && e.panel->node()->id() == node) e.panel->knobs()->setMeasureError(error);
}

void PropertiesBin::clearMeasureErrors() {
    for (Entry& e : entries_) e.panel->knobs()->setMeasureError({});
}

void PropertiesBin::close(const graph::Node* node) {
    auto it = find(node);
    if (it == entries_.end()) return;
    it->panel->showNode(nullptr);  // drops rows bound to the node's knobs first
    stack_->removeWidget(it->frame);
    delete it->frame;
    entries_.erase(it);
    updateHint();
    Q_EMIT panelsChanged();
}

void PropertiesBin::closeAll() {
    while (!entries_.empty()) close(entries_.front().node);
    closeScene();
}

SceneSettings* PropertiesBin::openScene(bool* created) {
    if (created) *created = false;
    if (sceneFrame_) {
        stack_->removeWidget(sceneFrame_);
        stack_->insertWidget(0, sceneFrame_);
        scene_->setVisible(true);
        return scene_;
    }
    auto* frame = new QFrame;
    frame->setFrameShape(QFrame::StyledPanel);
    frame->setObjectName("sceneSettingsPanel");
    auto* fl = new QVBoxLayout(frame);
    fl->setContentsMargins(4, 2, 4, 4);
    fl->setSpacing(2);
    auto* header = new QHBoxLayout;
    auto* arrow = new QToolButton;
    arrow->setArrowType(Qt::DownArrow);
    arrow->setAutoRaise(true);
    arrow->setToolTip("Collapse / expand");
    auto* title = new QLabel("<b>Scene</b>  <span style='color: rgb(140, 145, 155);'>settings</span>");
    auto* closeButton = new QToolButton;
    closeButton->setText("x");
    closeButton->setAutoRaise(true);
    closeButton->setToolTip("Close this panel");
    header->addWidget(arrow);
    header->addWidget(title, 1);
    header->addWidget(closeButton);
    fl->addLayout(header);
    scene_ = new SceneSettings(graph_);
    fl->addWidget(scene_);
    connect(arrow, &QToolButton::clicked, this, [this, arrow] {
        scene_->setVisible(scene_->isHidden());
        arrow->setArrowType(scene_->isHidden() ? Qt::RightArrow : Qt::DownArrow);
    });
    connect(closeButton, &QToolButton::clicked, this, [this] { closeScene(); });
    sceneFrame_ = frame;
    stack_->insertWidget(0, frame);
    updateHint();
    if (created) *created = true;
    return scene_;
}

void PropertiesBin::closeScene() {
    if (!sceneFrame_) return;
    stack_->removeWidget(sceneFrame_);
    delete sceneFrame_;  // the SceneSettings with it (it stops listening to the graph)
    sceneFrame_ = nullptr;
    scene_ = nullptr;
    updateHint();
}

PropertiesPanel* PropertiesBin::panelFor(const graph::Node* node) const {
    const auto it = find(node);
    return it == entries_.end() ? nullptr : it->panel;
}

std::vector<PropertiesPanel*> PropertiesBin::panels() const {
    std::vector<PropertiesPanel*> out;
    for (const Entry& e : entries_) out.push_back(e.panel);
    return out;
}

void PropertiesBin::setCollapsed(const graph::Node* node, bool collapsed) {
    auto it = find(node);
    if (it == entries_.end()) return;
    it->panel->setVisible(!collapsed);
    it->arrow->setArrowType(collapsed ? Qt::RightArrow : Qt::DownArrow);
}

bool PropertiesBin::isCollapsed(const graph::Node* node) const {
    const auto it = find(node);
    return it != entries_.end() && it->panel->isHidden();
}

void PropertiesBin::updateTitle(Entry& e) {
    const std::string_view type = e.node->typeName();
    QString kind = QString::fromUtf8(type.data(), int(type.size()));
    if (auto* x = dynamic_cast<const nodes::Script*>(e.node); x && !x->macro().empty()) kind = QString::fromStdString(x->macro());
    e.title->setText(QString("<b>%1</b>  <span style='color: rgb(140, 145, 155);'>%2</span>")
                         .arg(QString::fromStdString(e.node->name()).toHtmlEscaped(), kind.toHtmlEscaped()));
}

QString PropertiesBin::titleText(const graph::Node* node) const {
    const auto it = find(node);
    return it == entries_.end() ? QString() : it->title->text();
}

void PropertiesBin::updateHint() { hint_->setVisible(entries_.empty() && !sceneFrame_); }

void PropertiesBin::nodeUpdated(graph::Node* node) {
    auto it = find(node);
    if (it == entries_.end()) return;
    it->panel->nodeUpdated(node);
    updateTitle(*it);
}

void PropertiesBin::nodeAboutToBeRemoved(graph::Node* node) { close(node); }

void PropertiesBin::refreshAll() {
    for (Entry& e : entries_) e.panel->nodeUpdated(e.node);
}

void PropertiesBin::setFrame(double frame) {
    frame_ = frame;
    for (Entry& e : entries_) e.panel->setFrame(frame);
}

}  // namespace tc::app
