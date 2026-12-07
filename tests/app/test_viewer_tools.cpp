#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QComboBox>
#include <QKeyEvent>
#include <QMouseEvent>

#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/node_item.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "settle.h"

using tc::app::ViewerWidget;
using tc::core::Box2i;
using Compare = ViewerWidget::Compare;

namespace {

tc::nodes::Expression& constant(tc::graph::Graph& g, const char* rgb) {
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(e.setSource(std::string("out = vec4(") + rgb + ", 1.0);").empty());
    return e;
}

// What the widget shows (as drawn on screen) at widget position p.
QRgb onScreen(ViewerWidget& v, QPointF p) {
    const QImage shot = v.grab().toImage();
    return shot.pixel(int(p.x()), int(p.y()));
}

void settleBoth(ViewerWidget& v) {
    settle(v);
    if (v.compareViewer()) settle(*v.compareViewer());
    QCoreApplication::processEvents();
}

void key(QWidget* w, int k, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    QKeyEvent press(QEvent::KeyPress, k, mods);
    QApplication::sendEvent(w, &press);
}

}  // namespace

TEST_CASE("Viewer compare: wipe, difference, side by side, inspector", "[app][viewer][compare]") {
    tc::graph::Graph g;
    auto& a = constant(g, "1.0, 0.0, 0.0");
    auto& b = constant(g, "0.0, 0.0, 1.0");
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&a);
    settle(v);
    const QPointF left(150, 200), right(450, 200);
    CHECK(qRed(onScreen(v, left)) == 255);
    CHECK(qRed(onScreen(v, right)) == 255);

    // W does nothing without B.
    key(&v, Qt::Key_W);
    CHECK(v.compare() == Compare::Off);

    // Wipe: A left of the line, B right.
    v.setCompareNode(&b);
    v.setCompare(Compare::Wipe);
    REQUIRE(v.compareViewer());
    settleBoth(v);
    CHECK(qRed(onScreen(v, left)) == 255);
    CHECK(qBlue(onScreen(v, right)) == 255);
    CHECK(qRed(onScreen(v, right)) == 0);
    // Dragging the line.
    {
        QMouseEvent press(QEvent::MouseButtonPress, QPointF(540, 200), QPointF(540, 200), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&v, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, QPointF(540, 200), QPointF(540, 200), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(&v, &release);
    }
    CHECK(v.wipe() == 0.9);
    CHECK(qRed(onScreen(v, right)) == 255);
    // The inspector shows the image under the cursor.
    {
        QMouseEvent move(QEvent::MouseMove, QPointF(570, 200), QPointF(570, 200), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QString info;
        auto c = QObject::connect(&v, &ViewerWidget::hovered, [&](const QString& s) { info = s; });
        QApplication::sendEvent(&v, &move);
        QObject::disconnect(c);
        CHECK(info.startsWith("B  x "));
        CHECK(info.contains("rgba.blue 1"));
    }
    // W toggles it.
    key(&v, Qt::Key_W);
    CHECK(v.compare() == Compare::Off);
    key(&v, Qt::Key_W);
    CHECK(v.compare() == Compare::Wipe);

    // Difference of the displayed images: red - blue is magenta, equal images black.
    v.setCompare(Compare::Difference);
    settleBoth(v);
    CHECK(onScreen(v, right) == qRgb(255, 0, 255));
    REQUIRE(b.setSource("out = vec4(1.0, 0.0, 0.0, 1.0);").empty());
    v.compareViewer()->refresh();
    settleBoth(v);
    CHECK(onScreen(v, right) == qRgb(0, 0, 0));
    CHECK(onScreen(v, left) == qRgb(0, 0, 0));
    REQUIRE(b.setSource("out = vec4(0.0, 0.0, 1.0, 1.0);").empty());

    // Side by side: B to the right of A, both fitted, nothing overlapping.
    v.setCompare(Compare::SideBySide);
    v.compareViewer()->refresh();
    settleBoth(v);
    ViewerWidget& bv = *v.compareViewer();
    const QPointF aRight = v.toWidget(QPointF(300, 100)), bLeft = bv.toWidget(QPointF(0, 100));
    CHECK(bLeft.x() > aRight.x());
    CHECK(bv.toWidget(QPointF(300, 100)).x() <= 600);
    CHECK(v.toWidget(QPointF(0, 100)).x() >= 0);
    CHECK(qRed(onScreen(v, v.toWidget(QPointF(150, 100)))) == 255);
    CHECK(qBlue(onScreen(v, bv.toWidget(QPointF(150, 100)))) == 255);
    CHECK(qRed(onScreen(v, bv.toWidget(QPointF(150, 100)))) == 0);
    // Zooming moves both.
    v.setView(2.0, QPointF(300, 100));
    settleBoth(v);
    CHECK(bv.zoom() == 2.0);
    CHECK(bv.toWidget(QPointF(0, 100)).x() > v.toWidget(QPointF(300, 100)).x());

    // A look change reaches B.
    key(&v, Qt::Key_F);  // both fitted again
    settleBoth(v);
    v.setChannel("G");
    settleBoth(v);
    CHECK(qBlue(onScreen(v, bv.toWidget(QPointF(150, 100)))) == 0);
    v.setChannel(ViewerWidget::kRgb);

    // No B: compare off.
    v.setCompareNode(nullptr);
    CHECK(v.compare() == Compare::Off);
    CHECK(v.compareNode() == nullptr);
}

TEST_CASE("Viewer: region of interest, zoom readout and keys", "[app][viewer]") {
    tc::graph::Graph g;
    auto& a = constant(g, "0.5, 0.5, 0.5");
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&a);
    settle(v);
    CHECK(v.renderedBox() == Box2i{0, 0, 300, 200});

    // Only the region of interest renders.
    v.setRoi(Box2i{10, 20, 60, 80});
    settle(v);
    CHECK(v.renderedBox() == Box2i{10, 20, 60, 80});
    CHECK(v.displayed(30, 30) != 0);
    CHECK(v.displayed(100, 100) == 0);
    // Alt+R clears it.
    key(&v, Qt::Key_R, Qt::AltModifier);
    settle(v);
    CHECK(v.roi().empty());
    CHECK(v.renderedBox() == Box2i{0, 0, 300, 200});
    // Ctrl+drag draws one.
    {
        const QPointF p = v.toWidget(QPointF(100, 150)), q = v.toWidget(QPointF(200, 50));
        QMouseEvent press(QEvent::MouseButtonPress, p, p, Qt::LeftButton, Qt::LeftButton, Qt::ControlModifier);
        QApplication::sendEvent(&v, &press);
        QMouseEvent move(QEvent::MouseMove, q, q, Qt::NoButton, Qt::LeftButton, Qt::ControlModifier);
        QApplication::sendEvent(&v, &move);
        QMouseEvent release(QEvent::MouseButtonRelease, q, q, Qt::LeftButton, Qt::NoButton, Qt::ControlModifier);
        QApplication::sendEvent(&v, &release);
    }
    settle(v);
    const Box2i r = v.roi();
    CHECK(std::abs(r.x1 - 100) <= 1);
    CHECK(std::abs(r.x2 - 200) <= 1);
    CHECK(std::abs(r.y1 - 50) <= 1);
    CHECK(std::abs(r.y2 - 150) <= 1);
    CHECK(v.renderedBox() == r);
    v.setRoi({});

    // The zoom readout; Ctrl+= / Ctrl+- go to the next power of two.
    v.setView(1.0, QPointF(150, 100));
    CHECK(v.zoomText() == "1:1");
    key(&v, Qt::Key_Equal, Qt::ControlModifier);
    CHECK(v.zoomText() == "2:1");
    key(&v, Qt::Key_Minus, Qt::ControlModifier);
    key(&v, Qt::Key_Minus, Qt::ControlModifier);
    CHECK(v.zoomText() == "1:2");
    v.setView(0.4, QPointF(150, 100));
    CHECK(v.zoomText() == "1:2.5");
    key(&v, Qt::Key_Equal, Qt::ControlModifier);  // 0.4 -> 0.5
    CHECK(v.zoomText() == "1:2");
    v.setView(0.7, QPointF(150, 100));
    key(&v, Qt::Key_Minus, Qt::ControlModifier);  // 0.7 -> 0.5
    CHECK(v.zoomText() == "1:2");
    key(&v, Qt::Key_H);
    CHECK(v.zoomText() == "1:1");
    settle(v);
}

TEST_CASE("Viewer compare in the window: key 2 sets B (wipe), the panel's menu, removing B", "[app][viewer][compare]") {
    tc::app::MainWindow window;
    window.resize(1200, 800);
    ViewerWidget* v = window.viewer()->viewer();
    settle(*v);
    tc::graph::Node* n = window.scene()->createNode("Expression", QPointF(400, 0));
    static_cast<tc::nodes::Expression*>(n)->setSource("out = vec4(0.0, 1.0, 0.0, 1.0);");
    window.scene()->clearSelection();
    window.scene()->itemFor(n)->setSelected(true);
    key(window.view(), Qt::Key_2);
    CHECK(v->compareNode() == n);
    CHECK(v->compare() == Compare::Wipe);
    auto* combo = window.viewer()->findChild<QComboBox*>("compare");
    REQUIRE(combo);
    CHECK(combo->currentIndex() == int(Compare::Wipe));
    combo->setCurrentIndex(int(Compare::Difference));
    CHECK(v->compare() == Compare::Difference);
    settleBoth(*v);
    window.graph().remove(*n);
    CHECK(v->compareNode() == nullptr);
    CHECK(v->compare() == Compare::Off);
    CHECK(combo->currentIndex() == 0);
    // Without B the menu stays off.
    combo->setCurrentIndex(int(Compare::Wipe));
    CHECK(v->compare() == Compare::Off);
    CHECK(combo->currentIndex() == 0);
}

TEST_CASE("Viewer compare: horizontal wipe (A above the line, B below)", "[app][viewer][compare]") {
    tc::graph::Graph g;
    auto& a = constant(g, "1.0, 0.0, 0.0");
    auto& b = constant(g, "0.0, 0.0, 1.0");
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&a);
    settle(v);
    v.setCompareNode(&b);
    v.setCompare(Compare::WipeHorizontal);
    v.setWipe(0.25);  // the line at y = 100
    REQUIRE(v.compareViewer());
    settleBoth(v);
    const QPointF above(300, 50), below(300, 300);
    CHECK(qRed(onScreen(v, above)) == 255);
    CHECK(qBlue(onScreen(v, below)) == 255);
    CHECK(qRed(onScreen(v, below)) == 0);

    // Dragging the line moves it to the press's height.
    {
        QMouseEvent press(QEvent::MouseButtonPress, QPointF(300, 300), QPointF(300, 300), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&v, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, QPointF(300, 300), QPointF(300, 300), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(&v, &release);
    }
    CHECK(v.wipe() == 0.75);
    CHECK(qRed(onScreen(v, QPointF(300, 250))) == 255);
    CHECK(qBlue(onScreen(v, QPointF(300, 350))) == 255);

    // The inspector: A above the line, B below.
    {
        QString info;
        auto c = QObject::connect(&v, &ViewerWidget::hovered, [&](const QString& s) { info = s; });
        QMouseEvent moveUp(QEvent::MouseMove, QPointF(300, 250), QPointF(300, 250), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(&v, &moveUp);
        CHECK(info.startsWith("A  "));
        QMouseEvent moveDown(QEvent::MouseMove, QPointF(300, 350), QPointF(300, 350), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(&v, &moveDown);
        CHECK(info.startsWith("B  "));
        QObject::disconnect(c);
    }
    // W turns the wipe off and back on (to the vertical wipe).
    key(&v, Qt::Key_W);
    CHECK(v.compare() == Compare::Off);
    key(&v, Qt::Key_W);
    CHECK(v.compare() == Compare::Wipe);
}

TEST_CASE("Viewer compare: B at another frame (an offset from A's frame)", "[app][viewer][compare]") {
    tc::graph::Graph g;
    auto& a = constant(g, "1.0, 0.0, 0.0");
    auto& b = constant(g, "0.0, 0.0, 1.0");
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&a);
    v.setFrame(5);
    settle(v);
    v.setCompareNode(&b);
    v.setCompare(Compare::Wipe);
    REQUIRE(v.compareViewer());
    CHECK(v.compareViewer()->frame() == 5);
    v.setCompareFrameOffset(-1);
    CHECK(v.compareFrameOffset() == -1);
    CHECK(v.compareViewer()->frame() == 4);
    // A's frame changes move B with it, keeping the offset.
    v.setFrame(7);
    CHECK(v.compareViewer()->frame() == 6);
    // Back to the same frame.
    v.setCompareFrameOffset(0);
    CHECK(v.compareViewer()->frame() == 7);
    // Absolute: B shows the number itself, whatever A shows.
    v.setCompareFrameOffset(12);
    v.setCompareAbsolute(true);
    CHECK(v.compareViewer()->frame() == 12);
    v.setFrame(20);
    CHECK(v.compareViewer()->frame() == 12);
    v.setCompareAbsolute(false);
    CHECK(v.compareViewer()->frame() == 20 + 12);
    // Removing B resets the offset.
    v.setCompareFrameOffset(3);
    v.setCompareNode(nullptr);
    CHECK(v.compareFrameOffset() == 0);
}

TEST_CASE("Viewer compare: difference of linear values", "[app][viewer][compare]") {
    tc::graph::Graph g;
    auto& a = constant(g, "1.0, 0.0, 0.0");
    auto& b = constant(g, "0.0, 0.0, 1.0");
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    v.resize(600, 400);
    v.setNode(&a);
    settle(v);
    v.setCompareNode(&b);
    v.setCompare(Compare::DifferenceLinear);
    REQUIRE(v.compareViewer());
    settleBoth(v);
    // |(1, 0, 0) - (0, 0, 1)| = (1, 0, 1): magenta; values are scene-linear, so 1.0 is full on screen.
    CHECK(onScreen(v, QPointF(300, 200)) == qRgb(255, 0, 255));
    // B renders nothing of its own here (A's job renders its values); it renders again in Wipe.
    CHECK(v.compareViewer()->quiet());
    CHECK_FALSE(v.compareViewer()->isRendering());
    v.setCompare(Compare::Wipe);
    CHECK_FALSE(v.compareViewer()->quiet());
    v.setCompare(Compare::DifferenceLinear);
    settleBoth(v);
    CHECK(onScreen(v, QPointF(300, 200)) == qRgb(255, 0, 255));
    // The same node on both sides: black.
    v.setCompareNode(&a);
    settleBoth(v);
    CHECK(onScreen(v, QPointF(300, 200)) == qRgb(0, 0, 0));
    // Compare off shows A again.
    v.setCompareNode(&b);
    v.setCompare(Compare::Off);
    settleBoth(v);
    CHECK(qRed(onScreen(v, QPointF(300, 200))) == 255);
}
