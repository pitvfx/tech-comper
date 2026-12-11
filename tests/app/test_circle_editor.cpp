// Circle params in the viewer (CircleEditor) and the knobs panel.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QDoubleSpinBox>
#include <QAction>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPixmap>
#include <QWindow>

#include <cstdlib>

#include "tc/app/circle_editor.h"
#include "tc/app/knobs_widget.h"
#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/properties_bin.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/expr/circle.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "settle.h"

using Catch::Approx;
using tc::app::CircleEditor;
using tc::app::ViewerWidget;
using tc::core::Box2i;

namespace {

void mouse(QWidget* w, QEvent::Type type, QPointF at, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    const Qt::MouseButton button = type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton;
    const Qt::MouseButtons buttons = type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton;
    QMouseEvent e(type, at, w->mapToGlobal(at), button, buttons, mods);
    QApplication::sendEvent(w, &e);
}
void drag(QWidget* w, QPointF from, QPointF to, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    mouse(w, QEvent::MouseButtonPress, from, mods);
    mouse(w, QEvent::MouseMove, (from + to) / 2, mods);
    mouse(w, QEvent::MouseMove, to, mods);
    mouse(w, QEvent::MouseButtonRelease, to, mods);
}

}  // namespace

TEST_CASE("Circle editor: handles move the centre, set the radii, scale and rotate; keys when animated", "[app][circle]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(e.setSource("param circle c = circle(vec2(150, 100), vec2(60, 30), 0.0);\n"
                        "vec2 d = vec2(float(x), float(y)) + 0.5 - c.center;\n"
                        "float a = -c.rotation * 6.2831853;\n"
                        "vec2 q = vec2(d.x * cos(a) - d.y * sin(a), d.x * sin(a) + d.y * cos(a)) / c.radius;\n"
                        "out = vec4(length(q) <= 1.0 ? 1.0 : 0.0);").empty());
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&e);
    settle(v);
    const tc::graph::Knob& k = *e.knob("c");
    auto val = [&](int i, double f = 1.0) { return k.value(f, i); };
    CircleEditor& ce = *v.circleEditor();
    using Part = CircleEditor::Part;
    // Not shown (no open panel): no handles, a press is the viewer's.
    CHECK(ce.hitAt(v.toWidget(QPointF(150, 100))).part == Part::None);
    v.setCircleOverlays({&e});
    const QPointF ctr = ce.handlePos(&e, "c", Part::Center);
    CHECK(ctr.x() == Approx(v.toWidget(QPointF(150, 100)).x()));
    CHECK(ce.hitAt(ctr).part == Part::Center);
    CHECK(ce.hitAt(ce.handlePos(&e, "c", Part::RadiusX)).part == Part::RadiusX);
    CHECK(ce.hitAt(ce.handlePos(&e, "c", Part::Rotate)).part == Part::Rotate);
    CHECK(ce.hitAt(ce.handlePos(&e, "c", Part::Outline)).part == Part::Outline);
    if (const char* file = std::getenv("TC_SCREENSHOT")) v.grab().save(file);  // a picture: TC_SCREENSHOT=/tmp/c.png

    // The centre moves by the drag (image pixels: y up).
    drag(&v, ctr, v.toWidget(QPointF(170, 110)));
    CHECK(val(0) == Approx(170).margin(0.01));
    CHECK(val(1) == Approx(110).margin(0.01));
    CHECK(val(2) == 60.0);
    // The x radius follows its handle along the circle's x axis; Shift keeps the ratio.
    drag(&v, ce.handlePos(&e, "c", Part::RadiusX), v.toWidget(QPointF(170 + 80, 140)));
    CHECK(val(2) == Approx(80).margin(0.01));
    CHECK(val(3) == 30.0);
    drag(&v, ce.handlePos(&e, "c", Part::RadiusY), v.toWidget(QPointF(170, 110 + 60)), Qt::ShiftModifier);
    CHECK(val(3) == Approx(60).margin(0.01));
    CHECK(val(2) == Approx(160).margin(0.02));
    // The outline scales both.
    const QPointF o = ce.handlePos(&e, "c", Part::Outline);
    const QPointF c2 = ce.handlePos(&e, "c", Part::Center);
    drag(&v, o, c2 + (o - c2) * 0.5);
    CHECK(val(2) == Approx(80).margin(0.2));
    CHECK(val(3) == Approx(30).margin(0.1));
    // A quarter turn counter-clockwise (y up): from +x to +y around the centre.
    const QPointF r = ce.handlePos(&e, "c", Part::Rotate);
    const double reach = std::hypot(r.x() - c2.x(), r.y() - c2.y());
    drag(&v, r, c2 + QPointF(0, -reach));
    CHECK(val(4) == Approx(0.25).margin(1e-6));
    // Shift snaps to 1/24 turn; going round past the half turn keeps counting.
    mouse(&v, QEvent::MouseButtonPress, ce.handlePos(&e, "c", Part::Rotate));
    for (int s = 1; s <= 12; ++s) {
        const double a = 0.25 * 6.283185307179586 + s * 0.5;  // half a turn and more, in steps
        mouse(&v, QEvent::MouseMove, c2 + QPointF(std::cos(a), -std::sin(a)) * reach, Qt::ShiftModifier);
    }
    mouse(&v, QEvent::MouseButtonRelease, c2, Qt::ShiftModifier);
    CHECK(val(4) == Approx(0.25 + std::round(6.0 / 6.283185307179586 * 24.0) / 24.0).margin(1e-9));
    // The render follows: the centre is inside, a point past the x radius isn't.
    settle(v);
    CHECK(ev.sample(e, tc::graph::RenderContext{1.0}, 170, 110, "rgba.red") == 1.0f);

    // Animated: a drag keys the animated components at the viewer's frame, sets the others.
    e.setParamKey("c", 1.0, {100, 100, 40, 40, 0.0}, tc::graph::Interp::Linear);
    v.setFrame(5.0);
    settle(v);
    drag(&v, ce.handlePos(&e, "c", Part::Center), v.toWidget(QPointF(120, 90)));
    CHECK(val(0, 5.0) == Approx(120).margin(0.01));
    CHECK(val(0, 1.0) == 100.0);
    CHECK(k.curve(0).keys().size() == 2);

    // A removed node's circles go.
    v.forgetNode(&e);
    CHECK(ce.overlays().empty());
}

TEST_CASE("Knobs: a circle param is center, radius and rotation fields", "[app][knobs][circle]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param circle c = circle(vec2(10, 20), vec2(5, 6), 0.125) \"Spot\";\nout = vec4(c.radius, c.center);").empty());
    tc::app::KnobsWidget k;
    k.setNode(&e);
    REQUIRE(k.rowCount() == 1);
    CHECK(k.findChildren<QDoubleSpinBox*>().size() == 5);
    CHECK(k.shown("c", tc::expr::kCircleRotation) == 0.125);
    REQUIRE(k.edit("c", tc::expr::kCircleRy, 7.5));
    CHECK(e.knob("c")->value(1.0, tc::expr::kCircleRy) == 7.5);
    CHECK(k.shown("c", tc::expr::kCircleCy) == 20.0);
}



TEST_CASE("Circle editor: the overlay's shadows on the OpenGL canvas stay on the lines", "[app][circle][gpu]") {
    // Qt's OpenGL paint engine fills wide translucent strokes through the stencil: without one the
    // canvas showed the outline's shadow as a dark box over the circle's bounding box.
    if (qEnvironmentVariableIsSet("TC_NO_GPU") || QGuiApplication::platformName() == "offscreen") SKIP("no OpenGL canvas here");
    tc::graph::Graph g;
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(e.setSource("param circle c = circle(vec2(150, 100), vec2(60), 0.0);\nout = vec4(1.0);").empty());
    ViewerWidget v(ev);
    v.resize(300, 200);
    v.show();
    for (int k = 0; k < 400 && !(v.windowHandle() && v.windowHandle()->isExposed()); ++k)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    if (!v.hasGlCanvas()) SKIP("no OpenGL canvas here");
    v.setNode(&e);
    REQUIRE(v.waitForRender());
    v.setView(1.0, QPointF(150, 100));
    QCoreApplication::processEvents();
    REQUIRE(v.waitForRender());
    v.setCircleOverlays({&e});
    QCoreApplication::processEvents();
    const QImage gl = v.canvasGrab().convertToFormat(QImage::Format_RGB32);
    REQUIRE(!gl.isNull());
    // Inside the circle's bounding box but away from its lines: the image's white.
    for (QPointF img : {QPointF(96, 46), QPointF(204, 154), QPointF(150, 120), QPointF(120, 80)}) {
        const QPoint w = v.toWidget(img).toPoint();
        INFO("at " << img.x() << ", " << img.y());
        CHECK(qGray(gl.pixel(w)) > 240);
    }
}

TEST_CASE("Viewer overlays: Q and View > Show overlays hide the circles' handles", "[app][circle]") {
    tc::app::MainWindow w;
    w.resize(1200, 800);
    w.show();
    tc::graph::Node* n = w.scene()->createNode("Expression", QPointF(0, 0));
    auto* e = dynamic_cast<tc::nodes::Expression*>(n);
    REQUIRE(e);
    REQUIRE(e->setSource("param circle c = circle(vec2(150, 100), vec2(60), 0.0);\nout = vec4(1.0);").empty());
    e->setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(w.properties()->open(n));
    QCoreApplication::processEvents();
    ViewerWidget* v = w.viewer()->viewer();
    v->setNode(n);
    settle(*v);
    CircleEditor& ce = *v->circleEditor();
    const QPointF ctr = ce.handlePos(e, "c", CircleEditor::Part::Center);
    REQUIRE(ce.hitAt(ctr).part == CircleEditor::Part::Center);
    auto* action = w.findChild<QAction*>("showOverlays");
    REQUIRE(action);
    CHECK(action->isChecked());
    // The menu hides them: a drag on the centre no longer moves the circle.
    action->trigger();
    CHECK_FALSE(v->overlaysShown());
    drag(v, ctr, ctr + QPointF(30, 0));
    CHECK(e->knob("c")->value(1.0, 0) == 150.0);
    // Q in the viewer shows them again, and the menu's check follows.
    QKeyEvent q(QEvent::KeyPress, Qt::Key_Q, Qt::NoModifier, "q");
    QApplication::sendEvent(v, &q);
    CHECK(v->overlaysShown());
    CHECK(action->isChecked());
    drag(v, ctr, ctr + QPointF(30, 0));
    CHECK(e->knob("c")->value(1.0, 0) != 150.0);
}
