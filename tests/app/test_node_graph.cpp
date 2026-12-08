#include <catch2/catch_test_macros.hpp>

#include <QCoreApplication>
#include <QGraphicsSceneMouseEvent>
#include <QListWidget>
#include <QPlainTextEdit>

#include "settle.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/edge_item.h"
#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/node_item.h"
#include "tc/app/properties_bin.h"
#include "tc/app/properties_panel.h"
#include "tc/app/script_editor.h"
#include "tc/app/theme.h"
#include "tc/nodes/expression.h"
#ifdef TC_HAVE_IO
#include "tc/io/write.h"
#endif

using tc::app::EdgeItem;
using tc::app::NodeGraphScene;
using tc::app::NodeItem;
using tc::app::PortItem;

namespace {

tc::nodes::Expression& expression(tc::graph::Graph& g, const char* src) {
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(tc::core::Box2i{0, 0, 64, 64});
    e.setSource(src);
    return e;
}

// A left-button drag in the scene, from one scene point to another.
void drag(NodeGraphScene& scene, QPointF from, QPointF to) {
    auto send = [&](QEvent::Type type, QPointF at) {
        QGraphicsSceneMouseEvent e(type);
        e.setScenePos(at);
        e.setButton(Qt::LeftButton);
        e.setButtons(type == QEvent::GraphicsSceneMouseRelease ? Qt::NoButton : Qt::LeftButton);
        QCoreApplication::sendEvent(&scene, &e);
    };
    send(QEvent::GraphicsSceneMousePress, from);
    send(QEvent::GraphicsSceneMouseMove, (from + to) / 2);
    send(QEvent::GraphicsSceneMouseMove, to);
    send(QEvent::GraphicsSceneMouseRelease, to);
}

}  // namespace

TEST_CASE("Scene mirrors the graph: nodes, pipes, removal", "[app]") {
    tc::graph::Graph g;
    auto& a = expression(g, "out = vec4(1.0);");  // made before the scene: picked up on construction
    NodeGraphScene scene(g);
    auto& b = expression(g, "input src;\nout = src(x, y);");
    REQUIRE(scene.itemFor(&a));
    REQUIRE(scene.itemFor(&b));
    CHECK(scene.itemFor(&a)->inputCount() == 0);
    CHECK(scene.itemFor(&b)->inputCount() == 1);
    CHECK(scene.itemFor(&b)->status() == "needs src");  // a required input, not connected

    REQUIRE(g.connect(b, 0, &a));
    CHECK(scene.itemFor(&b)->status() == "gather");
    REQUIRE(scene.edgeInto(&b, 0));
    CHECK(scene.edgeInto(&b, 0)->source() == scene.itemFor(&a));
    g.setPosition(b, 30, 200);
    CHECK(scene.itemFor(&b)->pos() == QPointF(30, 200));
    scene.itemFor(&a)->setPos(-40, 10);  // moving the item moves the graph node
    CHECK(g.position(a).x == -40);

    g.remove(a);
    CHECK(scene.itemFor(&b));
    CHECK(scene.edgeCount() == 0);
    CHECK(b.input(0) == nullptr);
}

TEST_CASE("Scene: editing a script rebuilds ports, keeps pipes by input name, shows errors", "[app]") {
    tc::graph::Graph g;
    NodeGraphScene scene(g);
    auto& plate = expression(g, "out = vec4(0.5);");
    auto& comp = expression(g, "input plate;\nout = plate(x, y);");
    REQUIRE(g.connect(comp, 0, &plate));
    comp.setSource("input matte, plate;\nout = plate(x, y) * matte(x, y).a;");
    NodeItem* item = scene.itemFor(&comp);
    CHECK(item->inputCount() == 2);
    CHECK(scene.edgeInto(&comp, 0) == nullptr);
    REQUIRE(scene.edgeInto(&comp, 1));
    CHECK(scene.edgeInto(&comp, 1)->source() == scene.itemFor(&plate));
    comp.setSource("input matte, plate;\nout = plate(x, y) * gian;");
    CHECK(item->hasError());
    CHECK(item->status().contains("gian"));
    CHECK(item->inputCount() == 2);  // a broken script keeps its inputs
    CHECK(scene.edgeCount() == 1);
}

TEST_CASE("Scene: drag pipes between ports; re-route, disconnect, refuse cycles", "[app]") {
    tc::graph::Graph g;
    NodeGraphScene scene(g);
    auto& src = expression(g, "out = vec4(0.25);");
    auto& mid = expression(g, "input a;\nout = a(x, y);");
    auto& top = expression(g, "input a, b;\nout = a(x, y) + b(x, y);");
    g.setPosition(src, 0, 0);
    g.setPosition(mid, 0, 150);
    g.setPosition(top, 300, 300);

    // Output of src to mid's input.
    drag(scene, scene.itemFor(&src)->outputAnchor(), scene.itemFor(&mid)->inputAnchor(0));
    CHECK(mid.input(0) == &src);
    // From an input up to an output works too.
    drag(scene, scene.itemFor(&top)->inputAnchor(1), scene.itemFor(&mid)->outputAnchor());
    CHECK(top.input(1) == &mid);
    // Pick up mid's pipe end and drop it on top's input a: moved.
    drag(scene, scene.itemFor(&mid)->inputAnchor(0), scene.itemFor(&top)->inputAnchor(0));
    CHECK(mid.input(0) == nullptr);
    CHECK(top.input(0) == &src);
    // Drop a picked-up end on nothing: disconnected.
    drag(scene, scene.itemFor(&top)->inputAnchor(0), QPointF(900, 900));
    CHECK(top.input(0) == nullptr);
    // A cycle is refused: top's output into mid, which feeds top.
    drag(scene, scene.itemFor(&top)->outputAnchor(), scene.itemFor(&mid)->inputAnchor(0));
    CHECK(mid.input(0) == nullptr);
    CHECK(scene.edgeCount() == 1);

    // Delete selected nodes.
    scene.itemFor(&mid)->setSelected(true);
    CHECK(scene.selectedNode() == &mid);
    scene.deleteSelected();
    CHECK(g.size() == 2);
    CHECK(top.input(1) == nullptr);
    CHECK(scene.edgeCount() == 0);
}

TEST_CASE("Main window: start graph, create menu types, properties panel applies scripts", "[app]") {
    tc::app::MainWindow window;
    // Read (with I/O) -> Expression, and a test pattern.
    CHECK(window.graph().size() == (NodeGraphScene::nodeTypes().contains("Read") ? 3u : 2u));
    tc::graph::Node* n = window.scene()->createNode("Expression", QPointF(200, 0));
    REQUIRE(n);
    auto* e = dynamic_cast<tc::nodes::Expression*>(n);
    REQUIRE(e);
    tc::app::PropertiesPanel* panel = window.properties()->open(n);
    CHECK(panel->node() == n);
    CHECK(panel->scriptEditor()->toPlainText().contains("input src;"));
    panel->scriptEditor()->setPlainText("input a, b;\nout = a(x, y) * ;");
    panel->applyScript();
    CHECK_FALSE(e->ok());
    REQUIRE(panel->diagnostics()->count() >= 1);
    CHECK(panel->diagnostics()->item(0)->text().startsWith("2:"));
    panel->scriptEditor()->setPlainText("input a, b;\nout = a(x, y) * b(x, y);");
    panel->applyScript();
    CHECK(e->ok());
    CHECK(window.scene()->itemFor(n)->inputCount() == 2);
    // Removing the node closes its panel.
    window.graph().remove(*n);
    CHECK(window.properties()->panelFor(n) == nullptr);
}

// Hidden: writes a picture of the window (TC_SCREENSHOT=path.png), to look at the UI headless.
TEST_CASE("Screenshot of the main window", "[.][screenshot]") {
    tc::app::useDarkTheme(*qApp);
    tc::app::MainWindow window;
    auto& g = window.graph();
    tc::graph::Node* comp = window.scene()->createNode("Expression", QPointF(220, 140));
    auto* e = dynamic_cast<tc::nodes::Expression*>(comp);
    e->setSource("input plate, matte;\nparam float gain = 1.0;\nout.rgb = plate(x, y).rgb * matte(x, y).a * gain;\n");
    tc::graph::Node* broken = window.scene()->createNode("Expression", QPointF(220, 300));
    dynamic_cast<tc::nodes::Expression*>(broken)->setSource("input src;\nout = src(x, y) * gian;");
    for (tc::graph::Node* n : g.nodes())
        if (n->typeName() == "Read") g.connect(*comp, 0, n);
    g.connect(*broken, 0, comp);
    if (tc::graph::Node* w = window.scene()->createNode("Write", QPointF(440, 140))) {
        g.rename(*w, "out");
        g.connect(*w, 0, g.find("Expression2"));
#ifdef TC_HAVE_IO
        if (auto* write = dynamic_cast<tc::io::Write*>(w)) {
            write->setPath("/renders/pattern.####.exr");
            write->setFrameRange(1, 48);
        }
#endif
    }
    window.scene()->clearSelection();
    // The start graph's test pattern, or the node TC_SCREENSHOT_SELECT names.
    const QByteArray select = qgetenv("TC_SCREENSHOT_SELECT");
    tc::graph::Node* shown = g.find(select.isEmpty() ? "Expression2" : select.toStdString());
    REQUIRE(shown);
    window.scene()->itemFor(shown)->setSelected(true);
    window.viewSelected();
    window.properties()->open(comp);
    window.properties()->open(shown);
    window.resize(1400, 900);
    window.show();
    window.view()->frameNodes(false);
    QCoreApplication::processEvents();
    // TC_SCREENSHOT_COMPARE=name: wipe against that node (B).
    if (const QByteArray b = qgetenv("TC_SCREENSHOT_COMPARE"); !b.isEmpty()) {
        tc::graph::Node* other = g.find(b.toStdString());
        REQUIRE(other);
        window.viewer()->setCompareNode(other);
        QCoreApplication::processEvents();
        settle(*window.viewer()->viewer()->compareViewer());
    }
    settle(*window.viewer()->viewer());  // the viewer's image renders in the background
    const QByteArray path = qgetenv("TC_SCREENSHOT");
    if (!path.isEmpty()) REQUIRE(window.grab().save(QString::fromLocal8Bit(path)));
}

TEST_CASE("Scene: an input array's node grows a port per connection", "[app][inputs]") {
    tc::graph::Graph g;
    NodeGraphScene scene(g);
    auto& a = expression(g, "out = vec4(1.0);");
    auto& b = expression(g, "out = vec4(2.0);");
    auto& m = expression(g, "input plates[];\nvec4 s = vec4(0.0);\nfor (int i = 0; i < plates.length; i++) s += plates[i](x, y);\nout = s;");
    CHECK(scene.itemFor(&m)->inputCount() == 1);  // the free port
    CHECK(scene.itemFor(&m)->status() == "needs plates[]");
    REQUIRE(g.connect(m, 0, &a));
    CHECK(scene.itemFor(&m)->inputCount() == 2);
    CHECK(scene.itemFor(&m)->status() == "gather");
    REQUIRE(g.connect(m, 1, &b));
    CHECK(scene.itemFor(&m)->inputCount() == 3);
    CHECK(scene.edgeCount() == 2);
    REQUIRE(g.connect(m, 1, nullptr));  // the last one: the array shrinks, its pipe goes
    CHECK(scene.itemFor(&m)->inputCount() == 2);
    CHECK(scene.edgeCount() == 1);
    // Input hints: the port's tooltip is the name and the note.
    REQUIRE_FALSE(m.setSource("input plates[] \"Layer\" tooltip \"Summed\";\nout = plates[0](x, y);").hasErrors());
    CHECK(scene.itemFor(&m)->inputPort(0)->toolTip() == "plates[0]: Summed");
}
