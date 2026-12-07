#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QTabWidget>
#include <QTreeWidget>

#include <cmath>

#include "tc/app/curve_editor.h"
#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/properties_bin.h"
#include "tc/app/timeline.h"
#include "tc/graph/graph.h"
#include "tc/graph/knob.h"
#include "tc/nodes/expression.h"

using tc::app::CurveEditor;
using tc::app::CurveView;
using tc::graph::Interp;

namespace {

void mouse(QWidget* w, QEvent::Type type, QPointF at, Qt::KeyboardModifiers mods = Qt::NoModifier, Qt::MouseButton button = Qt::LeftButton) {
    const Qt::MouseButtons buttons = type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::MouseButtons(button);
    QMouseEvent e(type, at, w->mapToGlobal(at.toPoint()), type == QEvent::MouseMove ? Qt::NoButton : button, buttons, mods);
    QApplication::sendEvent(w, &e);
}

std::vector<std::pair<double, double>> keysOf(const tc::graph::Knob& k, int comp = 0) {
    std::vector<std::pair<double, double>> out;
    for (const auto& key : k.curve(comp).keys()) out.emplace_back(key.frame, key.value);
    return out;
}

struct Fixture {
    tc::graph::Graph g;
    tc::nodes::Expression& e = g.create<tc::nodes::Expression>();
    CurveEditor editor;
    Fixture() {
        e.setFormat(tc::core::Box2i{0, 0, 8, 8});
        REQUIRE(e.setSource("param float gain = 1.0;\nparam vec3 tint = vec3(1.0);\nparam float flat = 0.5;\nout = vec4(tint * gain, 1.0);").empty());
        e.setParamKey("gain", 1.0, {0.0}, Interp::Linear);
        e.setParamKey("gain", 11.0, {10.0}, Interp::Linear);
        e.knob("tint")->setKey(5.0, 1, 0.25);  // only green animated
        e.knob("tint")->setKey(15.0, 1, 0.75);
        editor.resize(900, 400);
        editor.setNodes({&e});
    }
};

}  // namespace

TEST_CASE("Curve editor: lists animated params and components, shows the top node's curves", "[app][curves]") {
    Fixture f;
    QTreeWidget* tree = f.editor.tree();
    REQUIRE(tree->topLevelItemCount() == 1);
    QTreeWidgetItem* node = tree->topLevelItem(0);
    CHECK(node->text(0).toStdString() == f.e.name());
    REQUIRE(node->childCount() == 3);  // gain, tint and flat: every param (constant ones draw flat)
    CHECK(node->child(0)->text(0) == "gain");
    CHECK(node->child(1)->text(0) == "tint");
    CHECK(node->child(2)->text(0) == "flat");
    REQUIRE(node->child(1)->childCount() == 3);  // x, y, z
    CHECK(node->child(1)->child(1)->text(0) == "y");
    REQUIRE(f.editor.shown().size() == 2);
    CHECK(f.editor.shown()[0].knob == "gain");
    CHECK(f.editor.shown()[1].component == 1);
    // Framed around the keys.
    const QRectF r = f.editor.view()->range();
    CHECK(r.left() < 1.0);
    CHECK(r.right() > 15.0);
    CHECK(r.top() < 0.0);
    CHECK(r.bottom() > 10.0);
    // Unchecking a component hides its curve.
    node->child(1)->child(1)->setCheckState(0, Qt::Unchecked);  // y
    CHECK(f.editor.shown().size() == 1);
}

TEST_CASE("Curve editor: move, delete and add keys, change interpolation", "[app][curves]") {
    Fixture f;
    f.editor.showOnly(&f.e, "gain");
    CurveView* v = f.editor.view();
    v->select({{0, 11.0}});
    v->moveSelected(4.0, -2.0);
    CHECK(keysOf(*f.e.knob("gain")) == std::vector<std::pair<double, double>>{{1, 0}, {15, 8}});
    CHECK(v->selection().front().frame == 15.0);
    v->setSelectedInterp(Interp::Constant);
    CHECK(f.e.knob("gain")->curve(0).keys()[1].interp == Interp::Constant);
    REQUIRE(v->addKey(0, 8.0));
    CHECK(f.e.knob("gain")->curve(0).keys().size() == 3);
    CHECK(std::fabs(f.e.knob("gain")->curve(0).keys()[1].value - 8.0 * 7.0 / 14.0) < 1e-9);  // on the line from (1, 0) to (15, 8)
    v->select({{0, 8.0}, {0, 1.0}});
    v->deleteSelected();
    CHECK(keysOf(*f.e.knob("gain")) == std::vector<std::pair<double, double>>{{15, 8}});
}

TEST_CASE("Curve editor: tangent handles (tied, Alt breaks), auto and flat tangents; moves keep slopes", "[app][curves]") {
    Fixture f;
    f.e.setParamKey("gain", 6.0, {3.0}, Interp::Smooth);
    f.e.knob("gain")->setKey(1.0, 0, 0.0, Interp::Smooth);
    f.editor.showOnly(&f.e, "gain");
    CurveView* v = f.editor.view();
    v->setRange(0.0, 12.0, -2.0, 12.0);
    v->select({{0, 6.0}});
    const tc::graph::Knob& k = *f.e.knob("gain");
    auto key6 = [&] { return k.curve(0).keys()[1]; };
    QPointF out, in;
    REQUIRE(v->handlePos({0, 6.0}, true, out));
    REQUIRE(v->handlePos({0, 6.0}, false, in));
    CHECK(out.x() > v->toWidget(6.0, 3.0).x());
    CHECK(in.x() < v->toWidget(6.0, 3.0).x());
    // Drag the out handle to slope 2 (one frame right, two up): tied, both sides.
    mouse(v, QEvent::MouseButtonPress, out);
    mouse(v, QEvent::MouseMove, v->toWidget(7.0, 5.0));
    mouse(v, QEvent::MouseButtonRelease, v->toWidget(7.0, 5.0));
    REQUIRE(key6().userSlope);
    CHECK_FALSE(key6().broken);
    CHECK(std::fabs(key6().slopeOut - 2.0) < 1e-6);
    CHECK(key6().slopeIn == key6().slopeOut);
    // Alt+drag the in handle: broken, only the in side.
    REQUIRE(v->handlePos({0, 6.0}, false, in));
    mouse(v, QEvent::MouseButtonPress, in, Qt::AltModifier);
    mouse(v, QEvent::MouseMove, v->toWidget(5.0, 4.0), Qt::AltModifier);
    mouse(v, QEvent::MouseButtonRelease, v->toWidget(5.0, 4.0), Qt::AltModifier);
    CHECK(key6().broken);
    CHECK(std::fabs(key6().slopeIn - (-1.0)) < 1e-6);  // from (6, 3) to (5, 4)
    CHECK(std::fabs(key6().slopeOut - 2.0) < 1e-6);
    // The curve uses them: just after the key it climbs at the out slope.
    CHECK(std::fabs((k.value(6.001) - k.value(6.0)) / 0.001 - 2.0) < 0.05);
    // Moving the key keeps its slopes.
    v->moveSelected(1.0, 0.5);
    CHECK(key6().frame == 7.0);
    CHECK(key6().broken);
    CHECK(std::fabs(key6().slopeIn - (-1.0)) < 1e-6);
    // Flat, then auto.
    v->setSelectedSlopes(0.0);
    CHECK((key6().userSlope && key6().slopeIn == 0.0 && key6().slopeOut == 0.0 && !key6().broken));
    v->setSelectedSlopes(std::nullopt);
    CHECK_FALSE(key6().userSlope);
}

TEST_CASE("Curve editor: drag keys (snapped, or free with Shift), box select, the ruler sets the frame", "[app][curves]") {
    Fixture f;
    f.editor.showOnly(&f.e, "gain");
    CurveView* v = f.editor.view();
    v->setRange(0.0, 20.0, -1.0, 11.0);
    const QPointF key = v->toWidget(11.0, 10.0);
    const QPointF moved = v->toWidget(13.4, 9.0);  // 2.4 frames later
    mouse(v, QEvent::MouseButtonPress, key);
    mouse(v, QEvent::MouseMove, moved);
    mouse(v, QEvent::MouseButtonRelease, moved);
    REQUIRE(keysOf(*f.e.knob("gain")).size() == 2);
    CHECK(keysOf(*f.e.knob("gain"))[1].first == 13.0);  // snapped to a whole frame
    CHECK(std::fabs(keysOf(*f.e.knob("gain"))[1].second - 9.0) < 0.05);
    // Shift: free frames.
    const QPointF k2 = v->toWidget(13.0, keysOf(*f.e.knob("gain"))[1].second);
    const QPointF m2 = v->toWidget(14.5, keysOf(*f.e.knob("gain"))[1].second);
    mouse(v, QEvent::MouseButtonPress, k2);
    mouse(v, QEvent::MouseMove, m2, Qt::ShiftModifier);
    mouse(v, QEvent::MouseButtonRelease, m2, Qt::ShiftModifier);
    CHECK(std::fabs(keysOf(*f.e.knob("gain"))[1].first - 14.5) < 0.05);
    // A box around the first key selects it alone.
    const QPointF k1 = v->toWidget(1.0, 0.0);
    mouse(v, QEvent::MouseButtonPress, k1 + QPointF(-20, -20));
    mouse(v, QEvent::MouseMove, k1 + QPointF(20, 20));
    mouse(v, QEvent::MouseButtonRelease, k1 + QPointF(20, 20));
    REQUIRE(v->selection().size() == 1);
    CHECK(v->selection().front().frame == 1.0);
    // The ruler.
    std::vector<int> asked;
    QObject::connect(&f.editor, &CurveEditor::frameRequested, [&](int fr) { asked.push_back(fr); });
    mouse(v, QEvent::MouseButtonPress, QPointF(v->toWidget(7.0, 0).x(), CurveView::kRuler / 2.0));
    mouse(v, QEvent::MouseButtonRelease, QPointF(v->toWidget(7.0, 0).x(), CurveView::kRuler / 2.0));
    REQUIRE(asked.size() == 1);
    CHECK(asked[0] == 7);
}

TEST_CASE("Curve editor in the window: a tab beside the node graph, open panels' nodes, a drag is one undo step", "[app][curves]") {
    tc::app::MainWindow w;
    w.resize(1400, 900);
    REQUIRE(w.lowerTabs());
    CHECK(w.lowerTabs()->tabText(1) == "Curve Editor");
    tc::graph::Node* n = w.scene()->createNode("Expression", QPointF(600, 0));
    auto* e = static_cast<tc::nodes::Expression*>(n);
    e->setSource("param float k = 0.0;\nout = vec4(k);");
    e->setParamKey("k", 1.0, {0.0});
    e->setParamKey("k", 20.0, {1.0});
    w.properties()->open(n);
    REQUIRE(w.curveEditor()->shown().size() == 1);  // the panel opened last: its curves
    CHECK(w.curveEditor()->shown()[0].node == e);
    // The playhead follows the timeline; the ruler moves it.
    w.timeline()->setFrame(5);
    Q_EMIT w.curveEditor()->frameRequested(12);
    CHECK(w.timeline()->frame() == 12);
    // A drag (press to release) is one undo step.
    w.lowerTabs()->setCurrentIndex(1);
    w.show();
    QCoreApplication::processEvents();
    CurveView* v = w.curveEditor()->view();
    v->setRange(0.0, 25.0, -0.5, 1.5);
    const auto steps = w.history().undoCount();
    const QPointF key = v->toWidget(20.0, 1.0);
    mouse(v, QEvent::MouseButtonPress, key);
    for (int i = 1; i <= 5; ++i) mouse(v, QEvent::MouseMove, v->toWidget(20.0 - i, 1.0 - 0.1 * i));
    mouse(v, QEvent::MouseButtonRelease, v->toWidget(15.0, 0.5));
    QCoreApplication::processEvents();
    CHECK(w.history().undoCount() == steps + 1);
    CHECK(e->knob("k")->curve(0).keys()[1].frame == 15.0);
    w.undo();
    CHECK(e->knob("k")->curve(0).keys()[1].frame == 20.0);
    // Closing the panel keeps an animated node listed, with its checked curves (no panel needed).
    w.properties()->close(n);
    CHECK(w.curveEditor()->shown().size() == 1);
}

TEST_CASE("Curve editor picture", "[curves][screenshot]") {
    const QByteArray path = qgetenv("TC_SCREENSHOT_CURVES");
    if (path.isEmpty()) return;
    tc::app::MainWindow w;
    w.resize(1400, 900);
    tc::graph::Node* n = w.scene()->createNode("Expression", QPointF(600, 0));
    auto* e = static_cast<tc::nodes::Expression*>(n);
    e->setSource("param float gain = 1.0;\nparam vec3 tint = vec3(1.0);\nout = vec4(tint * gain, 1.0);");
    e->setParamKey("gain", 1.0, {0.2});
    e->setParamKey("gain", 30.0, {1.4});
    e->setParamKey("gain", 60.0, {0.6}, Interp::Linear);
    e->setParamKey("gain", 90.0, {1.0});
    e->knob("gain")->setSlopes(30.0, 0, 0.01, -0.03, true);  // a broken tangent at the selected key
    for (int i = 0; i < 3; ++i) {
        e->knob("tint")->setKey(10.0, i, 0.3 + 0.2 * i);
        e->knob("tint")->setKey(70.0, i, 1.0 - 0.25 * i, i == 2 ? Interp::Constant : Interp::Smooth);
    }
    e->notifyChanged();
    w.properties()->open(n);
    w.curveEditor()->setNodes({e});
    w.lowerTabs()->setCurrentIndex(1);
    w.timeline()->setFrame(42);
    w.show();
    QCoreApplication::processEvents();
    w.curveEditor()->view()->frameAll(false);
    w.curveEditor()->view()->select({{0, 30.0}});
    QCoreApplication::processEvents();
    REQUIRE(w.grab().save(QString::fromLocal8Bit(path)));
}

TEST_CASE("Curve editor: a path's curves grouped by point (and shape)", "[app][curves][path]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(tc::core::Box2i{0, 0, 8, 8});
    REQUIRE(e.setSource("param path p;\nout = vec4(fill(p));").empty());
    tc::graph::Knob& k = *e.knob("p");
    const double a[8] = {0, 0, 0, 0, 0, 0, 1, 0};
    for (int i = 0; i < 3; ++i) k.insertPathPoint(i, a);
    k.insertPathPoint(3, a, true);  // shape 2
    k.setKey(1.0, 1, 0.0);          // point 1's y
    k.setKey(9.0, 1, 5.0);
    k.setKey(1.0, 3 * 8 + 7, 0.0);  // shape 2's first point's feather
    k.setKey(9.0, 3 * 8 + 7, 4.0);
    k.setKey(1.0, 3 * 8 + 0, 0.0);  // and its x
    k.setKey(9.0, 3 * 8 + 0, 2.0);
    CurveEditor editor;
    editor.setNodes({&e});
    QTreeWidget* tree = editor.tree();
    QTreeWidgetItem* path = tree->topLevelItem(0)->child(0);
    CHECK(path->text(0) == "p");
    REQUIRE(path->childCount() == 2);
    CHECK(path->child(0)->text(0) == "shape 1, point 1");
    REQUIRE(path->child(0)->childCount() == 1);
    CHECK(path->child(0)->child(0)->text(0) == "y");
    CHECK(path->child(1)->text(0) == "shape 2, point 1");
    REQUIRE(path->child(1)->childCount() == 2);
    CHECK(path->child(1)->child(0)->text(0) == "x");
    CHECK(path->child(1)->child(1)->text(0) == "feather");
    CHECK(editor.shown().size() == 3);
    // Unchecking a point hides its curves.
    path->child(1)->setCheckState(0, Qt::Unchecked);
    CHECK(editor.shown().size() == 1);
}

TEST_CASE("Curve editor: arrow keys nudge the selected keys (Shift: ten times)", "[app][curves]") {
    Fixture f;
    f.editor.showOnly(&f.e, "gain");
    CurveView* v = f.editor.view();
    v->select({{0, 11.0}});
    const auto press = [&](Qt::Key key, Qt::KeyboardModifiers mods = Qt::NoModifier) {
        QKeyEvent ev(QEvent::KeyPress, key, mods);
        QApplication::sendEvent(v, &ev);
    };
    press(Qt::Key_Right);
    CHECK(keysOf(*f.e.knob("gain")) == std::vector<std::pair<double, double>>{{1, 0}, {12, 10}});
    CHECK(v->selection().front().frame == 12.0);
    press(Qt::Key_Left, Qt::ShiftModifier);
    CHECK(keysOf(*f.e.knob("gain")) == std::vector<std::pair<double, double>>{{1, 0}, {2, 10}});
    const double span = v->range().height();  // the visible value range
    press(Qt::Key_Up);
    CHECK(std::fabs(f.e.knob("gain")->curve(0).keys()[1].value - (10.0 + span / 100.0)) < 1e-9);
    press(Qt::Key_Down, Qt::ShiftModifier);
    CHECK(std::fabs(f.e.knob("gain")->curve(0).keys()[1].value - (10.0 + span / 100.0 - span / 10.0)) < 1e-9);
    v->select({});
    press(Qt::Key_Right);  // nothing selected: no change
    CHECK(keysOf(*f.e.knob("gain")) == std::vector<std::pair<double, double>>{{1, 0}, {2, 10.0 + span / 100.0 - span / 10.0}});
}

TEST_CASE("Curve editor: copy and paste keys (Ctrl+C, Ctrl+V) onto the same curve at the playhead", "[app][curves]") {
    Fixture f;
    f.editor.showOnly(&f.e, "gain");
    CurveView* v = f.editor.view();
    const auto press = [&](Qt::Key key) {
        QKeyEvent ev(QEvent::KeyPress, key, Qt::ControlModifier);
        QApplication::sendEvent(v, &ev);
    };
    CHECK_FALSE(v->hasClip());
    v->select({{0, 1.0}, {0, 11.0}});
    press(Qt::Key_C);
    CHECK(v->hasClip());
    v->setFrame(30.0);
    press(Qt::Key_V);
    // The first copied key (frame 1) lands on the playhead; the one at 11 keeps its 10-frame gap.
    CHECK(keysOf(*f.e.knob("gain")) == std::vector<std::pair<double, double>>{{1, 0}, {11, 10}, {30, 0}, {40, 10}});
    CHECK(v->selection().size() == 2);
    // Pasting onto curves the keys didn't come from changes nothing.
    f.editor.showOnly(&f.e, "flat");
    CHECK_FALSE(v->pasteAt(50.0));
    f.editor.showOnly(&f.e, "gain");
    CHECK(keysOf(*f.e.knob("gain")) == std::vector<std::pair<double, double>>{{1, 0}, {11, 10}, {30, 0}, {40, 10}});
}

TEST_CASE("Curve editor: lists the graph's nodes, animated or not, without open panels", "[app][curves]") {
    tc::app::MainWindow w;
    while (w.graph().size()) w.graph().remove(*w.graph().nodes().front());  // the start graph has panels
    auto& e = w.graph().create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param float gain = 1.0;\nout = vec4(gain);").empty());
    // Not animated yet: listed under its name (its param a flat line, to animate from here).
    REQUIRE(w.curveEditor()->tree()->topLevelItemCount() == 1);
    CHECK(w.curveEditor()->tree()->topLevelItem(0)->text(0).toStdString() == e.name());
    CHECK(w.curveEditor()->shown().empty());
    // Animated: still listed once, with no panel open.
    e.setParamKey("gain", 1.0, {0.5});
    e.setParamKey("gain", 20.0, {2.0});
    REQUIRE(w.curveEditor()->tree()->topLevelItemCount() == 1);
    // Its curves are not shown until checked (no panel opened, so no auto-show).
    CHECK(w.curveEditor()->shown().empty());
    w.curveEditor()->showOnly(&e, "gain");
    CHECK(w.curveEditor()->shown().size() == 1);
    // Removing the node empties the list.
    w.graph().remove(e);
    CHECK(w.curveEditor()->tree()->topLevelItemCount() == 0);
}
