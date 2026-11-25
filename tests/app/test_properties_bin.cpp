#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QLabel>
#include <QMouseEvent>
#include <QToolButton>

#include "tc/app/knobs_widget.h"
#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/node_item.h"
#include "tc/app/properties_bin.h"
#include "tc/app/properties_panel.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"

using tc::app::PropertiesBin;

TEST_CASE("Properties bin: several panels, newest on top, at most ten", "[app][bin]") {
    tc::graph::Graph g;
    PropertiesBin bin(g);
    std::vector<tc::nodes::Expression*> n;
    for (int i = 0; i < 12; ++i) {
        n.push_back(&g.create<tc::nodes::Expression>());
        REQUIRE(n.back()->setSource("param float gain = 1.0;\nout = vec4(gain);").empty());
    }
    bin.open(n[0]);
    bin.open(n[1]);
    REQUIRE(bin.panels().size() == 2);
    CHECK(bin.panels()[0]->node() == n[1]);  // newest on top
    CHECK(bin.panels()[1]->node() == n[0]);
    bin.open(n[0]);  // already open: moves to the top, no second panel
    REQUIRE(bin.panels().size() == 2);
    CHECK(bin.panels()[0]->node() == n[0]);
    for (int i = 2; i < 12; ++i) bin.open(n[std::size_t(i)]);
    CHECK(int(bin.panels().size()) == PropertiesBin::kMaxPanels);
    CHECK(bin.panelFor(n[1]) == nullptr);  // the oldest two closed
    CHECK(bin.panelFor(n[0]) == nullptr);
    CHECK(bin.panelFor(n[11]) == bin.panels()[0]);
    // Each panel edits its own node.
    REQUIRE(bin.panelFor(n[5])->knobs()->edit("gain", 0, 0.25));
    REQUIRE(bin.panelFor(n[7])->knobs()->edit("gain", 0, 0.75));
    CHECK(n[5]->knob("gain")->value(1.0) == 0.25);
    CHECK(n[7]->knob("gain")->value(1.0) == 0.75);
    // Collapse, close, removal.
    bin.setCollapsed(n[5], true);
    CHECK(bin.isCollapsed(n[5]));
    bin.open(n[5]);  // reopening expands it
    CHECK_FALSE(bin.isCollapsed(n[5]));
    bin.close(n[7]);
    CHECK(bin.panelFor(n[7]) == nullptr);
    bin.nodeAboutToBeRemoved(n[9]);  // as the window forwards it from the scene, before the removal
    g.remove(*n[9]);
    CHECK(bin.panelFor(n[9]) == nullptr);
    bin.setFrame(4);
    bin.closeAll();
    CHECK(bin.panels().empty());
}

TEST_CASE("Properties bin in the window: double-click opens, close button, title follows renames", "[app][bin]") {
    tc::app::MainWindow window;
    window.resize(1400, 900);
    window.show();
    PropertiesBin* bin = window.properties();
    tc::app::ViewerWidget* v = window.viewer()->viewer();
    tc::graph::Node* viewed = v->node();
    REQUIRE(bin->panels().size() == 1);  // the start graph's test pattern
    tc::graph::Node* n = window.scene()->createNode("Expression", QPointF(500, 300));
    QCoreApplication::processEvents();
    // Double-click the node: its panel opens on top; the viewer stays where it was.
    tc::app::NodeItem* item = window.scene()->itemFor(n);
    const QPoint at = window.view()->mapFromScene(item->sceneBoundingRect().center());
    QMouseEvent press(QEvent::MouseButtonPress, at, window.view()->viewport()->mapToGlobal(at), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease, at, window.view()->viewport()->mapToGlobal(at), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QMouseEvent dbl(QEvent::MouseButtonDblClick, at, window.view()->viewport()->mapToGlobal(at), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(window.view()->viewport(), &press);
    QApplication::sendEvent(window.view()->viewport(), &release);
    QApplication::sendEvent(window.view()->viewport(), &dbl);
    REQUIRE(bin->panels().size() == 2);
    CHECK(bin->panels()[0]->node() == n);
    CHECK(v->node() == viewed);
    // The header shows the name and follows renames.
    window.graph().rename(*n, "grade");
    bool titled = false;
    for (QLabel* l : bin->findChildren<QLabel*>()) titled = titled || l->text().contains("grade");
    CHECK(titled);
    // The header's close button closes it.
    QToolButton* closeButton = nullptr;
    for (QToolButton* b : bin->findChildren<QToolButton*>())
        if (b->toolTip() == "Close this panel" && b->parentWidget()->isAncestorOf(bin->panelFor(n))) closeButton = b;
    REQUIRE(closeButton);
    closeButton->click();
    CHECK(bin->panelFor(n) == nullptr);
}
