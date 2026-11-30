// Drawing and editing path params in the viewer (PathEditor), and the panel's Edit button.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QToolButton>

#include <cstdlib>

#include "tc/app/knobs_widget.h"
#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/path_editor.h"
#include "tc/app/properties_bin.h"
#include "tc/app/properties_panel.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "settle.h"

using Catch::Approx;
using tc::app::ViewerWidget;
using tc::core::Box2i;

namespace {

void mouse(QWidget* w, QEvent::Type type, QPointF at, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    const Qt::MouseButton button = type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton;
    const Qt::MouseButtons buttons = type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton;
    QMouseEvent e(type, at, w->mapToGlobal(at), button, buttons, mods);
    QApplication::sendEvent(w, &e);
}
void click(QWidget* w, QPointF at, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    mouse(w, QEvent::MouseButtonPress, at, mods);
    mouse(w, QEvent::MouseButtonRelease, at, mods);
}
void drag(QWidget* w, QPointF from, QPointF to, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    mouse(w, QEvent::MouseButtonPress, from, mods);
    mouse(w, QEvent::MouseMove, (from + to) / 2, mods);
    mouse(w, QEvent::MouseMove, to, mods);
    mouse(w, QEvent::MouseButtonRelease, to, mods);
}
void key(QWidget* w, int k, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    QKeyEvent e(QEvent::KeyPress, k, mods);
    QApplication::sendEvent(w, &e);
}
// Point i's component c at the frame.
double comp(const tc::graph::Knob& k, int i, int c, double frame = 1.0) { return k.value(frame, i * tc::graph::kPathComponents + c); }

}  // namespace

TEST_CASE("Path editor: clicks add points, drags move them and pull handles, the curve splits, Delete, close", "[app][path]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(e.setSource("param path p;\nout = vec4(draw(p, 3.0), fill(p), 0.0, 1.0);").empty());
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&e);
    settle(v);
    v.setPathEdit(&e, "p");
    REQUIRE(v.pathEditor()->active());
    const tc::graph::Knob& k = *e.knob("p");
    auto at = [&](double x, double y) { return v.toWidget(QPointF(x, y)); };
    // Three clicks: three corner points where clicked.
    click(&v, at(50, 50));
    click(&v, at(250, 50));
    click(&v, at(150, 170));
    REQUIRE(k.pathPoints() == 3);
    CHECK(comp(k, 1, 0) == Approx(250).margin(0.6));
    CHECK(comp(k, 2, 1) == Approx(170).margin(0.6));
    CHECK(comp(k, 2, 4) == 0.0);
    // The last point is selected: clicking the first closes the path.
    CHECK(v.pathEditor()->selection() == std::vector<int>{2});
    click(&v, at(50, 50));
    CHECK(k.closed());
    // Drag a point.
    drag(&v, at(250, 50), at(270, 40));
    CHECK(comp(k, 1, 0) == Approx(270).margin(0.6));
    CHECK(comp(k, 1, 1) == Approx(40).margin(0.6));
    // A click on the curve (the bottom edge, from point 0 to 1) inserts a point there, keeping the shape.
    click(&v, at(160, 45));
    REQUIRE(k.pathPoints() == 4);
    CHECK(comp(k, 1, 0) == Approx(160).margin(2.0));
    CHECK(v.pathEditor()->selection() == std::vector<int>{1});
    // Delete removes it.
    key(&v, Qt::Key_Delete);
    CHECK(k.pathPoints() == 3);
    // Click and drag on empty space: a smooth point with its handles pulled out (mirrored).
    drag(&v, at(30, 150), at(60, 150));
    REQUIRE(k.pathPoints() == 4);
    CHECK(comp(k, 3, 4) == Approx(30).margin(0.6));   // out x
    CHECK(comp(k, 3, 2) == Approx(-30).margin(0.6));  // in x
    // Dragging one handle of a smooth point turns the other (opposite, keeping its length).
    drag(&v, at(60, 150), at(30, 180));
    CHECK(comp(k, 3, 5) == Approx(30).margin(0.6));
    CHECK(comp(k, 3, 3) == Approx(-std::hypot(30.0, 30.0) * std::sqrt(0.5)).margin(1.0));
    // The overlay is drawn in orange near a point; the render shows the stroke and the fill.
    v.refresh();
    settle(v);
    CHECK(qGreen(v.displayed(160, 100)) > 0);  // inside the shape
    const QImage shot = v.grab().toImage();
    bool orange = false;
    for (int dy = -4; dy <= 4; ++dy)
        for (int dx = -4; dx <= 4; ++dx) {
            const QColor c = shot.pixelColor(at(270, 40).toPoint() + QPoint(dx, dy));
            orange = orange || (c.red() > 200 && c.green() > 100 && c.green() < 190 && c.blue() < 110);
        }
    CHECK(orange);
    if (const char* file = std::getenv("TC_SCREENSHOT")) shot.save(file);  // a picture: TC_SCREENSHOT=/tmp/p.png
    // Escape stops editing.
    int ended = 0;
    QObject::connect(&v, &ViewerWidget::pathEditEnded, [&] { ++ended; });
    key(&v, Qt::Key_Escape);
    CHECK(ended == 1);
    CHECK_FALSE(v.pathEditor()->active());
    const int before = k.pathPoints();
    click(&v, at(100, 100));
    CHECK(k.pathPoints() == before);  // not editing: clicks don't add points
}

TEST_CASE("Path editor: on an animated path an edit keys the shape at the frame; inserts key every key frame", "[app][path]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(e.setSource("param path p;\nout = vec4(draw(p, 3.0));").empty());
    tc::graph::Knob& k = *e.knob("p");
    const double a[8] = {50, 100, 0, 0, 0, 0, 1, 0}, b[8] = {250, 100, 0, 0, 0, 0, 1, 0};
    k.insertPathPoint(0, a);
    k.insertPathPoint(1, b);
    std::vector<double> s1{50, 100, 0, 0, 0, 0, 1, 0, 250, 100, 0, 0, 0, 0, 1, 0}, s9{50, 140, 0, 0, 0, 0, 1, 0, 250, 140, 0, 0, 0, 0, 1, 0};
    k.setKeys(1.0, s1);
    k.setKeys(9.0, s9);
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&e);
    v.setFrame(5.0);
    settle(v);
    v.setPathEdit(&e, "p");
    auto at = [&](double x, double y) { return v.toWidget(QPointF(x, y)); };
    // At frame 5 the line is at y = 120: drag its first point up 10.
    drag(&v, at(50, 120), at(50, 130));
    CHECK(k.keyFrames() == std::vector<double>{1.0, 5.0, 9.0});
    CHECK(comp(k, 0, 1, 5.0) == Approx(130).margin(0.6));
    CHECK(comp(k, 0, 1, 1.0) == 100.0);
    // Insert in the middle of the line: keyed at every key frame, on the line at each.
    click(&v, at(150, 125));
    REQUIRE(k.pathPoints() == 3);
    CHECK(comp(k, 1, 1, 1.0) == Approx(100).margin(1.0));
    CHECK(comp(k, 1, 1, 9.0) == Approx(140).margin(1.0));
    CHECK(k.animated(8));
}

TEST_CASE("Path editor in the window: the Edit button, one undo step per drag, Escape unchecks Edit", "[app][path]") {
    tc::app::MainWindow w;
    w.resize(1200, 800);
    w.show();
    tc::graph::Node* n = w.scene()->createNode("Expression", QPointF(0, 0));
    auto* e = dynamic_cast<tc::nodes::Expression*>(n);
    REQUIRE(e);
    REQUIRE(e->setSource("param path p;\nout = vec4(draw(p, 3.0));").empty());
    e->setFormat(Box2i{0, 0, 300, 200});
    tc::app::PropertiesPanel* panel = w.properties()->open(n);
    REQUIRE(panel);
    QCoreApplication::processEvents();
    auto* edit = panel->findChild<QToolButton*>("editPath");
    REQUIRE(edit);
    ViewerWidget* v = w.viewer()->viewer();
    v->setNode(n);
    settle(*v);
    edit->click();
    CHECK(v->pathEditor()->active());
    CHECK(panel->knobs()->pathEditing() == "p");
    const auto steps = w.history().undoCount();
    auto at = [&](double x, double y) { return v->toWidget(QPointF(x, y)); };
    click(v, at(40, 40));
    click(v, at(200, 60));
    CHECK(e->knob("p")->pathPoints() == 2);
    drag(v, at(200, 60), at(220, 90));
    QCoreApplication::processEvents();
    CHECK(w.history().undoCount() == steps + 3);  // two clicks and a drag
    w.undo();
    CHECK(e->knob("p")->value(1.0, 8) == Approx(200).margin(0.6));
    w.undo();
    CHECK(e->knob("p")->pathPoints() == 1);
    // Escape in the viewer unchecks the panel's Edit.
    key(v, Qt::Key_Escape);
    CHECK_FALSE(edit->isChecked());
    CHECK_FALSE(v->pathEditor()->active());
    // Closing the panel stops editing too.
    edit->click();
    CHECK(v->pathEditor()->active());
    w.properties()->close(n);
    CHECK_FALSE(v->pathEditor()->active());
}

TEST_CASE("Path editor: box select, Ctrl+A, arrow nudges, the transform box moves, scales and rotates", "[app][path]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(e.setSource("param path p;\nout = vec4(draw(p, 3.0));").empty());
    // A square of four points, (100, 50) .. (200, 150), handles pointing out on point 0.
    std::vector<double> pts = {100, 50, -10, 0, 10, 0, 1, 0, 200, 50, 0, 0, 0, 0, 1, 0,
                               200, 150, 0, 0, 0, 0, 1, 0, 100, 150, 0, 0, 0, 0, 1, 0};
    {
        tc::graph::Knob& k = *e.knob("p");
        for (int i = 0; i < 4; ++i) k.insertPathPoint(i, std::span<const double>(pts.data() + i * 8, 8));
        k.setClosed(true);
    }
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&e);
    settle(v);
    v.setPathEdit(&e, "p");
    tc::app::PathEditor& pe = *v.pathEditor();
    int notified = 0;
    pe.setOnSelection([&] { ++notified; });
    const tc::graph::Knob& k = *e.knob("p");
    auto at = [&](double x, double y) { return v.toWidget(QPointF(x, y)); };
    // Shift+drag on empty space: a band around points 0 and 1.
    drag(&v, at(80, 30), at(220, 80), Qt::ShiftModifier);
    CHECK(pe.selection() == std::vector<int>{0, 1});
    CHECK(notified > 0);
    CHECK(k.pathPoints() == 4);  // no point added
    // Ctrl+A selects all.
    key(&v, Qt::Key_A, Qt::ControlModifier);
    CHECK(pe.selection().size() == 4);
    // Arrows nudge: Right 1, Shift+Up 10.
    key(&v, Qt::Key_Right);
    key(&v, Qt::Key_Up, Qt::ShiftModifier);
    CHECK(comp(k, 0, 0) == Approx(101));
    CHECK(comp(k, 2, 1) == Approx(160));
    CHECK(comp(k, 0, 2) == Approx(-10));  // handles are offsets: unchanged
    // The arrows reach the editor before window shortcuts (the timeline's Left / Right).
    QKeyEvent over(QEvent::ShortcutOverride, Qt::Key_Left, Qt::NoModifier);
    QApplication::sendEvent(&v, &over);
    CHECK(over.isAccepted());
    // Square now (101, 60) .. (201, 160), centre (151, 110). Drag inside the box (not on a point
    // or the curve): moves all.
    drag(&v, at(140, 100), at(150, 90));
    CHECK(comp(k, 0, 0) == Approx(111).margin(0.6));
    CHECK(comp(k, 0, 1) == Approx(50).margin(0.6));
    // Square (111, 50) .. (211, 150), centre (161, 100). The right edge's middle handle (16 widget
    // px out) dragged out doubles the width about the centre; y unchanged.
    const double zoom = v.zoom();
    const QPointF right = at(211, 100) + QPointF(16, 0);
    const double dxImage = (right.x() - at(161, 100).x()) / zoom;  // the handle's distance from the centre
    drag(&v, right, right + QPointF(dxImage * zoom, 0));
    CHECK(comp(k, 0, 0) == Approx(61).margin(0.8));
    CHECK(comp(k, 1, 0) == Approx(261).margin(0.8));
    CHECK(comp(k, 0, 1) == Approx(50).margin(0.6));
    CHECK(comp(k, 0, 2) == Approx(-20).margin(0.2));  // the handle scales too
    CHECK(comp(k, 0, 3) == Approx(0).margin(1e-9));
    // Undo the scale by hand, then rotate 90 degrees about the centre (161, 100) with the handle
    // above the box: dragged to the right of the centre at the same distance.
    pe.setSelection({});
    {
        tc::graph::Knob& kk = *e.knob("p");
        std::vector<double> sq = {111, 50, -10, 0, 10, 0, 1, 0, 211, 50, 0, 0, 0, 0, 1, 0,
                                  211, 150, 0, 0, 0, 0, 1, 0, 111, 150, 0, 0, 0, 0, 1, 0};
        kk.setValues(sq);
    }
    key(&v, Qt::Key_A, Qt::ControlModifier);
    const QPointF c = at(161, 100);
    const QPointF rot = QPointF(c.x(), at(161, 150).y() - 16 - 24);
    const double r = c.y() - rot.y();
    drag(&v, rot, QPointF(c.x() + r, c.y()));
    // Clockwise on screen = clockwise in the image (y up, a -90 degree turn): (111, 50) -> (111, 150).
    CHECK(comp(k, 0, 0) == Approx(111).margin(0.8));
    CHECK(comp(k, 0, 1) == Approx(150).margin(0.8));
    CHECK(comp(k, 0, 2) == Approx(0).margin(0.3));   // the handle (-10, 0) turned to (0, 10)
    CHECK(comp(k, 0, 3) == Approx(10).margin(0.3));
    // The overlay: the transform box's corner handle (light grey) and a feather circle.
    e.knob("p")->setValue(1 * tc::graph::kPathComponents + 7, 12.0);
    v.update();
    const QImage shot = v.grab().toImage();
    std::vector<double> now(std::size_t(k.components()));
    k.values(1.0, now);
    double x2 = -1e9, y2 = -1e9;
    for (int i = 0; i < 4; ++i) x2 = std::max(x2, now[std::size_t(i) * 8]), y2 = std::max(y2, now[std::size_t(i) * 8 + 1]);
    const QPoint corner = (at(x2, y2) + QPointF(16, -16)).toPoint();  // the top-right handle
    bool grey = false;
    for (int dy = -3; dy <= 3; ++dy)
        for (int dx = -3; dx <= 3; ++dx) {
            const QColor c = shot.pixelColor(corner + QPoint(dx, dy));
            grey = grey || (c.lightness() > 100 && std::abs(c.red() - c.green()) < 12 && c.blue() >= c.red());
        }
    CHECK(grey);
    if (const char* file = std::getenv("TC_SCREENSHOT")) shot.save(file);
}

TEST_CASE("Path row: Width and Feather fields set the selected points (all without a selection)", "[app][path]") {
    tc::app::MainWindow w;
    w.resize(1200, 800);
    w.show();
    tc::graph::Node* n = w.scene()->createNode("Expression", QPointF(0, 0));
    auto* e = dynamic_cast<tc::nodes::Expression*>(n);
    REQUIRE(e);
    REQUIRE(e->setSource("param path p;\nout = vec4(fill(p));").empty());
    e->setFormat(Box2i{0, 0, 300, 200});
    tc::app::PropertiesPanel* panel = w.properties()->open(n);
    QCoreApplication::processEvents();
    auto* edit = panel->findChild<QToolButton*>("editPath");
    auto* width = panel->findChild<QDoubleSpinBox*>("pathWidth");
    auto* feather = panel->findChild<QDoubleSpinBox*>("pathFeather");
    REQUIRE(edit);
    REQUIRE(width);
    REQUIRE(feather);
    ViewerWidget* v = w.viewer()->viewer();
    v->setNode(n);
    settle(*v);
    edit->click();
    auto at = [&](double x, double y) { return v->toWidget(QPointF(x, y)); };
    click(v, at(40, 40));
    click(v, at(200, 60));
    click(v, at(120, 160));
    const tc::graph::Knob& k = *e->knob("p");
    REQUIRE(k.pathPoints() == 3);
    CHECK(width->value() == 1.0);
    CHECK(feather->value() == 0.0);
    // Point 2 is selected: its width only.
    width->setValue(2.5);
    Q_EMIT width->editingFinished();
    QCoreApplication::processEvents();
    CHECK(comp(k, 2, 6) == 2.5);
    CHECK(comp(k, 0, 6) == 1.0);
    // Selecting point 0 shows its values.
    v->pathEditor()->setSelection({0});
    CHECK(width->value() == 1.0);
    // No selection: every point's feather.
    v->pathEditor()->setSelection({});
    feather->setValue(-4.0);
    Q_EMIT feather->editingFinished();
    QCoreApplication::processEvents();
    for (int i = 0; i < 3; ++i) CHECK(comp(k, i, 7) == -4.0);
    w.undo();
    for (int i = 0; i < 3; ++i) CHECK(comp(k, i, 7) == 0.0);
}

TEST_CASE("Path editor: several shapes (N, closing starts a new one), the Closed checkbox per selected shape", "[app][path]") {
    tc::app::MainWindow w;
    w.resize(1200, 800);
    w.show();
    tc::graph::Node* n = w.scene()->createNode("Expression", QPointF(0, 0));
    auto* e = dynamic_cast<tc::nodes::Expression*>(n);
    REQUIRE(e);
    REQUIRE(e->setSource("param path p;\nout = vec4(fill(p, 1.0, evenodd));").empty());
    e->setFormat(Box2i{0, 0, 300, 200});
    tc::app::PropertiesPanel* panel = w.properties()->open(n);
    QCoreApplication::processEvents();
    auto* edit = panel->findChild<QToolButton*>("editPath");
    REQUIRE(edit);
    ViewerWidget* v = w.viewer()->viewer();
    v->setNode(n);
    settle(*v);
    edit->click();
    auto at = [&](double x, double y) { return v->toWidget(QPointF(x, y)); };
    const tc::graph::Knob& k = *e->knob("p");
    // A triangle, closed by clicking its first point: the next click starts a second shape.
    click(v, at(20, 20));
    click(v, at(120, 20));
    click(v, at(70, 120));
    click(v, at(20, 20));
    REQUIRE(k.shapes().size() == 1);
    CHECK(k.closed(0));
    CHECK(v->pathEditor()->startingShape());
    click(v, at(200, 30));
    click(v, at(280, 30));
    REQUIRE(k.shapes().size() == 2);
    CHECK(k.shapes()[1].points == 2);
    CHECK(!k.closed(1));
    // N (through the window's shortcut handling) starts a third shape.
    QKeyEvent over(QEvent::ShortcutOverride, Qt::Key_N, Qt::NoModifier);
    QApplication::sendEvent(v, &over);
    CHECK(over.isAccepted());
    key(v, Qt::Key_N);
    CHECK(v->pathEditor()->startingShape());
    CHECK(v->pathEditor()->selection().empty());
    click(v, at(200, 150));
    REQUIRE(k.shapes().size() == 3);
    CHECK(k.shapes()[2].points == 1);
    // Selecting a point of shape 2 (index 1) scopes the Closed checkbox to that shape.
    auto* closed = panel->findChild<QCheckBox*>("pathClosed");
    REQUIRE(closed);
    v->pathEditor()->setSelection({4});
    CHECK_FALSE(closed->isChecked());
    closed->click();
    CHECK(k.closed(1));
    CHECK(!k.closed(2));
    v->pathEditor()->setSelection({0});
    CHECK(closed->isChecked());
    // Clicking on the second shape's closing segment inserts into that shape.
    click(v, at(240, 30));
    CHECK(k.shapes()[1].points == 3);
    CHECK(k.shapeOf(4) == 1);
}

TEST_CASE("Path editor: feather handles on the outward normal set the feathers of the selected points", "[app][path]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(e.setSource("param path p;\nout = vec4(fill(p));").empty());
    // A counter-clockwise square (100, 50) .. (200, 150).
    const std::vector<double> pts = {100, 50, 0, 0, 0, 0, 1, 0, 200, 50, 0, 0, 0, 0, 1, 0,
                                     200, 150, 0, 0, 0, 0, 1, 0, 100, 150, 0, 0, 0, 0, 1, 0};
    e.setParamPath("p", pts, true);
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&e);
    settle(v);
    v.setPathEdit(&e, "p");
    tc::app::PathEditor& pe = *v.pathEditor();
    pe.setSelection({1, 2});
    const tc::graph::Knob& k = *e.knob("p");
    const double zoom = v.zoom();
    const QPointF n(std::sqrt(0.5), -std::sqrt(0.5));  // point 1's outward normal (bottom right)
    const QPointF p1(200, 50);
    const QPointF rest = v.toWidget(p1 + n * (10.0 / zoom));
    // Outward 30 px: feather 30 on point 1, and +30 on point 2 (it was 0).
    drag(&v, rest, v.toWidget(p1 + n * 30.0));
    CHECK(comp(k, 1, 7) == Approx(30).margin(0.5));
    CHECK(comp(k, 2, 7) == Approx(30).margin(0.5));
    CHECK(comp(k, 0, 7) == 0.0);
    CHECK(comp(k, 1, 0) == 200.0);  // the point stays
    // The handle now sits at the feather: drag it inward past the point: negative.
    drag(&v, v.toWidget(p1 + n * 30.0), v.toWidget(p1 - n * 20.0));
    CHECK(comp(k, 1, 7) == Approx(-20).margin(0.5));
    // Back near the point: 0.
    drag(&v, v.toWidget(p1 - n * 20.0), v.toWidget(p1 + n * (3.0 / zoom)));
    CHECK(comp(k, 1, 7) == 0.0);
    // The offset curve is drawn: feathers of 20 put an orange dashed line 20 px below the bottom edge.
    std::vector<double> f = pts;
    for (int i = 0; i < 4; ++i) f[std::size_t(i) * 8 + 7] = 20.0;
    e.setParamPath("p", f, true);
    pe.setSelection({});
    v.update();
    const QImage shot = v.grab().toImage();
    bool orange = false;
    const QPoint below = v.toWidget(QPointF(150, 30)).toPoint();
    for (int dy = -3; dy <= 3; ++dy)
        for (int dx = -8; dx <= 8; ++dx) {
            const QColor c = shot.pixelColor(below + QPoint(dx, dy));
            orange = orange || (c.red() > 50 && c.red() > c.blue() + 25);
        }
    CHECK(orange);
    if (const char* file = std::getenv("TC_SCREENSHOT")) shot.save(file);
}
