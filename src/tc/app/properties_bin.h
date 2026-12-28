#pragma once

#include <QWidget>

#include <vector>

#include "tc/graph/graph.h"

class QLabel;
class QToolButton;
class QVBoxLayout;

namespace tc::io {
class Write;
}

namespace tc::render {
class Evaluator;
}

namespace tc::app {

class PropertiesPanel;
class SceneSettings;

// The Properties dock's contents, as Nuke's properties bin: a stack of node panels, newest on
// top, each with a header (collapse arrow, type and name, close button) over the node's
// PropertiesPanel. Panels open by double-clicking a node (open) and stay until closed; opening an
// open node's panel moves it to the top. At most kMaxPanels: opening one more closes the oldest.
// Panels close by themselves when their node is removed.
class PropertiesBin final : public QWidget {
    Q_OBJECT
public:
    static constexpr int kMaxPanels = 10;

    explicit PropertiesBin(graph::Graph& graph, QWidget* parent = nullptr);
    ~PropertiesBin() override;

    // Opens (or moves to the top and expands) the node's panel; returns it.
    PropertiesPanel* open(graph::Node* node);
    void close(const graph::Node* node);
    void closeAll();
    // The scene settings panel (2026-12-15): opened on top (or moved there and expanded) like a
    // node's; *created says whether it was made now (MainWindow wires it then). closeAll closes it.
    SceneSettings* openScene(bool* created = nullptr);
    void closeScene();
    SceneSettings* sceneSettings() const { return scene_; }
    // The node's panel, or null if it isn't open.
    PropertiesPanel* panelFor(const graph::Node* node) const;
    // Open panels, top (newest) first.
    std::vector<PropertiesPanel*> panels() const;
    // Collapse (true) or expand the node's panel (it stays open).
    void setCollapsed(const graph::Node* node, bool collapsed);
    bool isCollapsed(const graph::Node* node) const;
    // The header's text for the node's panel (its name, then its type or macro), empty if closed.
    QString titleText(const graph::Node* node) const;

    // Forwarded to every panel.
    void nodeUpdated(graph::Node* node);
    void nodeAboutToBeRemoved(graph::Node* node);
    // Every open panel shows its node again (the scene format changed: what they follow).
    void refreshAll();
    // Where the panels' rows look measured values up (KnobsWidget::setMeasures).
    void setMeasures(const render::Evaluator* evaluator) { evaluator_ = evaluator; }
    void refreshMeasured();
    // Why the node with this id couldn't be measured (its rows' tooltips say it); empty: it could.
    void setMeasureError(quint64 node, const QString& error);
    void clearMeasureErrors();
    void setFrame(double frame);

Q_SIGNALS:
    void renderRequested(tc::io::Write* write);
    // A panel opened, moved to the top or closed (the curve editor lists these nodes).
    void panelsChanged();
    // A path row's Edit button in the node's panel (KnobsWidget::pathEditToggled).
    void pathEditToggled(tc::graph::Node* node, const QString& knob, bool on);
    // A colour row's eyedropper in the node's panel (KnobsWidget::colorPickToggled).
    void colorPickToggled(tc::graph::Node* node, const QString& knob, bool on);

private:
    struct Entry {
        graph::Node* node;
        QWidget* frame;  // header + panel
        QToolButton* arrow;
        QLabel* title;
        PropertiesPanel* panel;
    };
    std::vector<Entry>::iterator find(const graph::Node* node);
    std::vector<Entry>::const_iterator find(const graph::Node* node) const;
    void updateTitle(Entry& e);
    void updateHint();

    graph::Graph& graph_;
    std::vector<Entry> entries_;  // top first
    QVBoxLayout* stack_;
    QLabel* hint_;
    QWidget* sceneFrame_ = nullptr;
    SceneSettings* scene_ = nullptr;
    double frame_ = 1.0;
    const render::Evaluator* evaluator_ = nullptr;
};

}  // namespace tc::app
