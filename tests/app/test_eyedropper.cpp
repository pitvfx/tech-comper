#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QToolButton>

#include <array>
#include <vector>

#include "tc/app/knobs_widget.h"
#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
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

void mouse(QWidget* w, QEvent::Type type, QPointF at) {
    QMouseEvent e(type, at, w->mapToGlobal(at), type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                  type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(w, &e);
}
void click(QWidget* w, QPointF at) {
    mouse(w, QEvent::MouseButtonPress, at);
    mouse(w, QEvent::MouseButtonRelease, at);
}
void drag(QWidget* w, QPointF from, QPointF to) {
    mouse(w, QEvent::MouseButtonPress, from);
    mouse(w, QEvent::MouseMove, (from + to) / 2);
    mouse(w, QEvent::MouseMove, to);
    mouse(w, QEvent::MouseButtonRelease, to);
}
void key(QWidget* w, int k) {
    QKeyEvent e(QEvent::KeyPress, k, Qt::NoModifier);
    QApplication::sendEvent(w, &e);
}

// A ramp: red = x / 100, green = y / 100 (scene-linear, past 1 too), blue 0.25.
const char* kRamp = "out = vec4(float(x) / 100.0, float(y) / 100.0, 0.25, 1.0);";

}  // namespace

TEST_CASE("Eyedropper in the viewer: a click picks a pixel, a drag a box's average, Escape stops", "[app][viewer][eyedropper]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(e.setSource(kRamp).empty());
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&e);
    settle(v);
    // pickColor: the average over a box, clipped to the RoD.
    const auto avg = v.pickColor(Box2i{10, 20, 14, 22});  // x 10..13, y 20..21
    REQUIRE(avg);
    CHECK((*avg)[0] == Approx(0.115));
    CHECK((*avg)[1] == Approx(0.205));
    CHECK((*avg)[2] == Approx(0.25));
    CHECK((*avg)[3] == Approx(1.0));
    CHECK_FALSE(v.pickColor(Box2i{400, 400, 410, 410}));  // off the image
    std::vector<std::array<double, 4>> picked;
    QObject::connect(&v, &ViewerWidget::colorPicked,
                     [&](double r, double gr, double b, double a) { picked.push_back({r, gr, b, a}); });
    click(&v, v.toWidget(QPointF(150.5, 120.5)));
    CHECK(picked.empty());  // not picking: a click does nothing
    v.setColorPick(true);
    CHECK(v.colorPicking());
    click(&v, v.toWidget(QPointF(150.5, 120.5)));
    REQUIRE(picked.size() == 1);
    CHECK(picked[0][0] == Approx(1.5));
    CHECK(picked[0][1] == Approx(1.2));
    // A drag: each move picks the box so far; the last is the whole box's average.
    drag(&v, v.toWidget(QPointF(20, 60)), v.toWidget(QPointF(60, 20)));
    REQUIRE(picked.size() == 4);  // press, two moves
    CHECK(picked.back()[0] == Approx(0.4).margin(0.02));  // x ~20..59
    CHECK(picked.back()[1] == Approx(0.4).margin(0.02));
    int ended = 0;
    QObject::connect(&v, &ViewerWidget::colorPickEnded, [&] { ++ended; });
    key(&v, Qt::Key_Escape);
    CHECK(ended == 1);
    CHECK_FALSE(v.colorPicking());
}

TEST_CASE("Eyedropper in the window: the Pick button, the knob gets the picked colour (one undo step), Escape unchecks it", "[app][eyedropper]") {
    tc::app::MainWindow w;
    w.resize(1200, 800);
    w.show();
    tc::graph::Node* plate = w.scene()->createNode("Expression", QPointF(0, 0));
    auto* p = dynamic_cast<tc::nodes::Expression*>(plate);
    REQUIRE(p);
    REQUIRE(p->setSource(kRamp).empty());
    p->setFormat(Box2i{0, 0, 300, 200});
    tc::graph::Node* n = w.scene()->createNode("Expression", QPointF(0, 100));
    auto* e = dynamic_cast<tc::nodes::Expression*>(n);
    REQUIRE(e);
    REQUIRE(e->setSource("param vec3 tint = vec3(1.0) color;\nout = vec4(tint, 1.0);").empty());
    e->setFormat(Box2i{0, 0, 300, 200});
    tc::app::PropertiesPanel* panel = w.properties()->open(n);
    REQUIRE(panel);
    QCoreApplication::processEvents();
    auto* pick = panel->findChild<QToolButton*>("eyedropper");
    REQUIRE(pick);
    ViewerWidget* v = w.viewer()->viewer();
    v->setNode(plate);
    settle(*v);
    pick->click();
    CHECK(v->colorPicking());
    CHECK(panel->knobs()->colorPicking() == "tint");
    const auto steps = w.history().undoCount();
    click(v, v->toWidget(QPointF(50.5, 30.5)));
    QCoreApplication::processEvents();
    CHECK(e->knob("tint")->value(1.0, 0) == Approx(0.5));
    CHECK(e->knob("tint")->value(1.0, 1) == Approx(0.3));
    CHECK(e->knob("tint")->value(1.0, 2) == Approx(0.25));
    CHECK(w.history().undoCount() == steps + 1);
    w.undo();
    CHECK(e->knob("tint")->value(1.0, 0) == Approx(1.0));
    // Escape in the viewer unchecks the button; clicking it again starts, closing the panel stops.
    key(v, Qt::Key_Escape);
    CHECK_FALSE(pick->isChecked());
    CHECK_FALSE(v->colorPicking());
    pick->click();
    CHECK(v->colorPicking());
    w.properties()->close(n);
    CHECK_FALSE(v->colorPicking());
}
