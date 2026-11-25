#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QKeyEvent>
#include <QCoreApplication>
#include <QImage>

#include <cmath>

#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/node_item.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::app::ViewerWidget;
using tc::core::Box2i;

namespace {

int srgb8(double v) { return int(std::lround(255.0 * (v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055))); }

// The displayed colour of image pixel (x, y) (y up).
QRgb shown(const ViewerWidget& v, int x, int y) { return v.displayed(x, y); }

}  // namespace

TEST_CASE("Viewer: renders a node, y up, sRGB display, channels, exposure, inspector", "[app][viewer]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(e.setSource("out = vec4(0.5, y < 100 ? 0.0 : 1.0, 0.25, 0.125);\nout.depth.Z = float(x);").empty());
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&e);
    REQUIRE_FALSE(v.image().isNull());
    CHECK(v.imageBox() == Box2i{0, 0, 300, 200});
    CHECK(v.message().isEmpty());
    CHECK(v.channels().contains("depth.Z"));
    // y up: the top rows (y >= 100) are green.
    CHECK(qRed(shown(v, 10, 150)) == srgb8(0.5));
    CHECK(qGreen(shown(v, 10, 150)) == 255);
    CHECK(qGreen(shown(v, 10, 50)) == 0);
    CHECK(qBlue(shown(v, 10, 50)) == srgb8(0.25));
    // One channel as grey; exposure +1 doubles; gamma 2 is the square root first.
    v.setChannel("A");
    CHECK(qRed(shown(v, 10, 50)) == srgb8(0.125));
    CHECK(qBlue(shown(v, 10, 50)) == srgb8(0.125));
    v.setExposure(1.0);
    CHECK(qRed(shown(v, 10, 50)) == srgb8(0.25));
    v.setExposure(0.0);
    v.setGamma(2.0);
    CHECK(qRed(shown(v, 10, 50)) == srgb8(std::sqrt(0.125)));
    v.setGamma(1.0);
    v.setChannel("depth.Z");  // 0 .. 299: clamps to white past 1
    CHECK(qRed(shown(v, 0, 0)) == 0);
    CHECK(qRed(shown(v, 200, 0)) == 255);
    // Exact values of every channel under the cursor.
    const QString info = v.inspect(123, 45);
    CHECK(info.startsWith("x 123  y 45"));
    CHECK(info.contains("rgba.red 0.5"));
    CHECK(info.contains("rgba.alpha 0.125"));
    CHECK(info.contains("depth.Z 123"));
    CHECK(v.inspect(500, 5) == "x 500  y 5");
    // Widget <-> image coordinates round-trip.
    const QPointF w = v.toWidget(QPointF(42.5, 17.25));
    CHECK(std::abs(v.toImage(w).x() - 42.5) < 1e-9);
    CHECK(std::abs(v.toImage(w).y() - 17.25) < 1e-9);

    // Errors: a broken script says so.
    e.setSource("out = gian;");
    v.refresh();
    CHECK(v.message().contains("errors"));
    // An empty image says why.
    auto& comp = g.create<tc::nodes::Expression>();
    REQUIRE(comp.setSource("input plate;\nout = plate(x, y);").empty());
    v.setNode(&comp);
    CHECK(v.message() == "Nothing to show: 'plate' needs to be connected (or declared optional: optional input name;).");
    // An optional first input that isn't connected: the format is the image.
    REQUIRE(comp.setSource("optional input plate;\nout = plate(x, y);").empty());
    v.refresh();
    CHECK(v.message() == "Nothing to show: input 'plate' isn't connected.");
    v.setNode(nullptr);
    CHECK(v.image().isNull());
    CHECK(v.message().contains("Select a node"));
}

TEST_CASE("Viewer in the window: shows what key 1 asks for, follows edits, removal", "[app][viewer]") {
    tc::app::MainWindow window;
    window.resize(1200, 800);
    tc::app::ViewerWidget* v = window.viewer()->viewer();
    // The start graph shows its test pattern.
    REQUIRE(v->node());
    CHECK_FALSE(v->image().isNull());
    tc::graph::Node* start = v->node();

    tc::graph::Node* n = window.scene()->createNode("Expression", QPointF(400, 0));
    auto* e = static_cast<tc::nodes::Expression*>(n);
    e->setSource("out = vec4(1.0, 0.0, 0.0, 1.0);");
    // Selecting doesn't change the viewer; key 1 in the graph shows the selected node.
    window.scene()->clearSelection();
    window.scene()->itemFor(n)->setSelected(true);
    CHECK(v->node() == start);
    QKeyEvent one(QEvent::KeyPress, Qt::Key_1, Qt::NoModifier, "1");
    QApplication::sendEvent(window.view(), &one);
    CHECK(v->node() == n);
    CHECK(qRed(shown(*v, 5, 5)) == 255);
    // An edit re-renders once the event loop runs, also from another node's panel.
    e->setSource("out = vec4(0.0, 1.0, 0.0, 1.0);");
    QCoreApplication::processEvents();
    CHECK(qGreen(shown(*v, 5, 5)) == 255);
    CHECK(qRed(shown(*v, 5, 5)) == 0);
    // Selecting another node keeps this one shown.
    tc::graph::Node* other = window.scene()->createNode("Expression", QPointF(600, 0));
    window.scene()->clearSelection();
    window.scene()->itemFor(other)->setSelected(true);
    CHECK(v->node() == n);
    // Removing the viewed node clears the viewer.
    window.graph().remove(*n);
    CHECK(v->node() == nullptr);
    window.viewSelected();
    CHECK(v->node() == other);
}

TEST_CASE("Viewer: zoomed out renders every step-th pixel, exact values", "[app][viewer]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 2000, 1000});
    REQUIRE(e.setSource("out = vec4(float(x % 7) / 7.0, float(y % 5) / 5.0, 0.0, 1.0);\nout.depth.Z = float(x * 10000 + y);").empty());
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    v.resize(400, 300);
    v.setNode(&e);  // fits: zoom 0.19, so 1 sample per 4 pixels
    CHECK(v.step() == 4);
    CHECK(v.renderedBox() == Box2i{0, 0, 2000, 1000});
    CHECK(v.image().width() == 500);
    CHECK(v.image().height() == 250);
    // Each sample is that pixel's exact value; its block shows it.
    CHECK(qRed(shown(v, 12, 8)) == srgb8(double(12 % 7) / 7.0));
    CHECK(qRed(shown(v, 13, 9)) == srgb8(double(12 % 7) / 7.0));  // in 12's block
    CHECK(qGreen(shown(v, 12, 8)) == srgb8(double(8 % 5) / 5.0));
    const QString info = v.inspect(13, 9);
    CHECK(info.startsWith("x 12  y 8"));
    CHECK(info.contains("depth.Z 120008"));
    CHECK(info.contains("(1:4)"));

    // Zoomed in: only what's visible (plus a margin) renders, every pixel.
    v.setView(2.0, QPointF(1000, 500));
    QCoreApplication::processEvents();
    CHECK(v.step() == 1);
    const Box2i r = v.renderedBox();
    CHECK(r.width() < 400);   // 200 visible + margins
    CHECK(r.height() < 300);
    CHECK(r.contains(1000, 500));
    CHECK(v.inspect(1001, 499).contains("depth.Z 1.00105e+07"));  // 10010499, 6 digits
    CHECK(v.inspect(1001, 499).startsWith("x 1001  y 499"));
    CHECK(qRed(shown(v, 1001, 499)) == srgb8(double(1001 % 7) / 7.0));
    CHECK(r.width() <= 201);  // at step 1, just what's visible (tiles are cached)
    // A pan renders the new place.
    v.setView(2.0, QPointF(300, 200));
    QCoreApplication::processEvents();
    CHECK(v.renderedBox().contains(300, 200));
    CHECK(qGreen(shown(v, 300, 201)) == srgb8(double(201 % 5) / 5.0));
    // Zooming out again picks the step again; there a small pan stays inside the margin.
    v.setView(0.1, QPointF(1000, 500));
    QCoreApplication::processEvents();
    CHECK(v.step() == 8);
    v.setView(0.5, QPointF(1000, 500));
    QCoreApplication::processEvents();
    CHECK(v.step() == 2);
    const Box2i before = v.renderedBox();
    CHECK(before.width() > 800);  // 800 visible + margins
    v.setView(0.5, QPointF(1020, 500));
    QCoreApplication::processEvents();
    CHECK(v.renderedBox() == before);
}
