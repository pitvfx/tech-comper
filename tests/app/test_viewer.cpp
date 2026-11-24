#include <catch2/catch_test_macros.hpp>

#include <QCheckBox>
#include <QCoreApplication>
#include <QImage>

#include <cmath>

#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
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
QRgb shown(const ViewerWidget& v, int x, int y) {
    const Box2i b = v.imageBox();
    return v.image().pixel(x - b.x1, b.y2 - 1 - y);
}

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
    CHECK(v.message() == "Nothing to show: input 'plate' isn't connected.");
    v.setNode(nullptr);
    CHECK(v.image().isNull());
    CHECK(v.message().contains("Select a node"));
}

TEST_CASE("Viewer in the window: follows the selection and edits, lock, removal", "[app][viewer]") {
    tc::app::MainWindow window;
    window.resize(1200, 800);
    tc::app::ViewerWidget* v = window.viewer()->viewer();
    // The start graph shows its test pattern.
    REQUIRE(v->node());
    CHECK_FALSE(v->image().isNull());

    tc::graph::Node* n = window.scene()->createNode("Expression", QPointF(400, 0));
    auto* e = static_cast<tc::nodes::Expression*>(n);
    e->setSource("out = vec4(1.0, 0.0, 0.0, 1.0);");
    window.scene()->clearSelection();
    window.scene()->itemFor(n)->setSelected(true);
    CHECK(v->node() == n);
    CHECK(qRed(shown(*v, 5, 5)) == 255);
    // An edit re-renders once the event loop runs.
    e->setSource("out = vec4(0.0, 1.0, 0.0, 1.0);");
    QCoreApplication::processEvents();
    CHECK(qGreen(shown(*v, 5, 5)) == 255);
    CHECK(qRed(shown(*v, 5, 5)) == 0);
    // Locked: selecting another node keeps this one.
    tc::graph::Node* other = window.scene()->createNode("Expression", QPointF(600, 0));
    auto* lock = window.viewer()->findChild<QCheckBox*>();
    REQUIRE(lock);
    lock->setChecked(true);
    window.scene()->clearSelection();
    window.scene()->itemFor(other)->setSelected(true);
    CHECK(v->node() == n);
    lock->setChecked(false);
    // Removing the viewed node clears the viewer.
    window.graph().remove(*n);
    CHECK(v->node() == nullptr);
    window.scene()->clearSelection();
    window.scene()->itemFor(other)->setSelected(true);
    CHECK(v->node() == other);
}
