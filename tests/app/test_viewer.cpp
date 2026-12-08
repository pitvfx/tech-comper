#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QKeyEvent>
#include <QCoreApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QElapsedTimer>
#include <QImage>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>

#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/node_item.h"
#include "tc/app/timeline.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/color/color.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "settle.h"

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
    settle(v);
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
    // Exact values of the channels shown (and alpha) under the cursor.
    QString info = v.inspect(123, 45);
    CHECK(info.startsWith("x 123  y 45"));
    CHECK(info.contains("rgba.alpha 0.125"));
    CHECK(!info.contains("depth.Z"));  // not rendered: only the channels shown are
    CHECK(v.channels().contains("depth.Z"));  // the menu lists every channel
    v.setChannel("depth.Z");  // 0 .. 299: clamps to white past 1; not rendered yet, so it renders
    settle(v);
    CHECK(qRed(shown(v, 0, 0)) == 0);
    CHECK(qRed(shown(v, 200, 0)) == 255);
    info = v.inspect(123, 45);
    CHECK(info.contains("rgba.alpha 0.125"));
    CHECK(info.contains("depth.Z 123"));
    CHECK(!info.contains("rgba.red"));
    v.setChannel("RGB");  // from the display cache
    settle(v);
    CHECK(qBlue(shown(v, 10, 50)) == srgb8(0.25));
    CHECK(v.inspect(500, 5) == "x 500  y 5");
    // Widget <-> image coordinates round-trip.
    const QPointF w = v.toWidget(QPointF(42.5, 17.25));
    CHECK(std::abs(v.toImage(w).x() - 42.5) < 1e-9);
    CHECK(std::abs(v.toImage(w).y() - 17.25) < 1e-9);

    // Errors: a broken script says so.
    e.setSource("out = gian;");
    v.refresh();
    settle(v);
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
    settle(*v);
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
    settle(*v);
    CHECK(qRed(shown(*v, 5, 5)) == 255);
    // An edit re-renders once the event loop runs, also from another node's panel.
    e->setSource("out = vec4(0.0, 1.0, 0.0, 1.0);");
    settle(*v);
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
    settle(v);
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
    CHECK(info.contains("rgba.alpha 1"));
    CHECK(!info.contains("depth.Z"));  // only the channels shown (and alpha) are rendered
    CHECK(info.contains("(1:4)"));

    // Zoomed in: only what's visible (plus a margin) renders, every pixel.
    v.setView(2.0, QPointF(1000, 500));
    settle(v);
    CHECK(v.step() == 1);
    const Box2i r = v.renderedBox();
    CHECK(r.width() < 400);   // 200 visible + margins
    CHECK(r.height() < 300);
    CHECK(r.contains(1000, 500));
    v.setChannel("depth.Z");
    settle(v);
    CHECK(v.inspect(1001, 499).contains("depth.Z 1.00105e+07"));  // 10010499, 6 digits
    v.setChannel("RGB");
    settle(v);
    CHECK(v.inspect(1001, 499).startsWith("x 1001  y 499"));
    CHECK(qRed(shown(v, 1001, 499)) == srgb8(double(1001 % 7) / 7.0));
    CHECK(r.width() <= 201);  // at step 1, just what's visible (tiles are cached)
    // A pan renders the new place.
    v.setView(2.0, QPointF(300, 200));
    settle(v);
    CHECK(v.renderedBox().contains(300, 200));
    CHECK(qGreen(shown(v, 300, 201)) == srgb8(double(201 % 5) / 5.0));
    // Zooming out again picks the step again; there a small pan stays inside the margin.
    v.setView(0.1, QPointF(1000, 500));
    settle(v);
    CHECK(v.step() == 8);
    v.setView(0.5, QPointF(1000, 500));
    settle(v);
    CHECK(v.step() == 2);
    const Box2i before = v.renderedBox();
    CHECK(before.width() > 800);  // 800 visible + margins
    v.setView(0.5, QPointF(1020, 500));
    settle(v);
    CHECK(v.renderedBox() == before);
}

TEST_CASE("Viewer renders in the background: no waiting, edits stop the render, slow scripts preview coarse first", "[app][viewer][cancel]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    g.setEditGuard([&] { v.stopRendering(); });
    v.resize(400, 200);
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 1600, 800});
    // Slow on purpose: a long loop per pixel (s * 0.0 keeps it alive).
    REQUIRE(e.setSource("param float k = 1.0;\nfloat s = 0.0;\nfor (int i = 0; i < 1500; i++) s += sin(float(i + x) * 0.001);\n"
                        "out = vec4(k + s * 0.0, 0.0, 0.0, 1.0);")
                .empty());
    v.setNode(&e);
    CHECK(v.isRendering());  // setNode returned before the pixels
    settle(v);
    CHECK(v.step() == 4);
    CHECK(qRed(shown(v, 10, 10)) == 255);
    const bool slow = v.renderMs() > ViewerWidget::kCoarseAfterMs;

    // An edit while a render runs: the guard stops it (waiting at most a strip), the edit applies,
    // and the next render shows the new value.
    e.setParam("k", {0.25});
    v.refresh();
    REQUIRE(v.isRendering());
    const int coarseBefore = v.coarseShown();
    const auto t0 = std::chrono::steady_clock::now();
    e.setParam("k", {0.5});
    const double stopMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    INFO("stopping took " << stopMs << " ms");
    CHECK(stopMs < 2000.0);
    v.refresh();
    settle(v);
    CHECK(qRed(shown(v, 10, 10)) == srgb8(0.5));
    CHECK(v.step() == 4);  // the final image, not the preview
    // A slow script showed a coarse preview (step 16) on the way.
    if (slow) CHECK(v.coarseShown() > coarseBefore);
    else WARN("render took " << v.renderMs() << " ms: too fast for the coarse preview");
}

namespace {

// Runs the event loop until `done` or the timeout.
template <class F>
bool until(F done, int timeoutMs = 60000) {
    QElapsedTimer t;
    t.start();
    while (!done() && t.elapsed() < timeoutMs) QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    return done();
}

}  // namespace

TEST_CASE("Viewer prefetch: fills the range from the playhead, wraps, follows edits, can be turned off", "[app][viewer][prefetch]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    g.setEditGuard([&] { v.stopRendering(); });
    v.resize(400, 200);
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 800, 400});
    REQUIRE(e.setSource("param float k = 1.0;\nout = vec4(float(frame) * 0.1 * k, 0.0, 0.0, 1.0);").empty());
    std::vector<int> order;
    QObject::connect(&v, &ViewerWidget::prefetched, [&](int f) { order.push_back(f); });
    v.setNode(&e);
    v.setFrame(3);
    settle(v);
    CHECK(order.empty());  // no range yet
    v.setPrefetchRange(1, 6);
    REQUIRE(until([&] { return v.cachedFrames(1, 6).size() == 6; }));
    // After the playhead, wrapping; light frames come kPrefetchBatch per job (each job's in any order).
    auto batches = [](std::vector<int> o) {
        for (std::size_t k = 0; k < o.size(); k += ViewerWidget::kPrefetchBatch)
            std::sort(o.begin() + std::ptrdiff_t(k), o.begin() + std::ptrdiff_t(std::min(o.size(), k + ViewerWidget::kPrefetchBatch)));
        return o;
    };
    CHECK(batches(order) == std::vector<int>{4, 5, 6, 1, 2});
    REQUIRE(until([&] { return !v.isPrefetching(); }));  // then the neighbouring steps of the region
    // Those frames show from the display cache, with the right pixels.
    v.setFrame(5);
    CHECK(v.fromCache());
    CHECK_FALSE(v.isRendering());
    CHECK(qRed(shown(v, 10, 10)) == srgb8(0.5));

    // An edit changes every frame's key: the range fills again (backwards when playing backwards).
    order.clear();
    v.setPlayDirection(-1);
    e.setParam("k", {0.5});
    v.refresh();
    settle(v);
    REQUIRE(until([&] { return v.cachedFrames(1, 6).size() == 6; }));
    CHECK(batches(order) == std::vector<int>{2, 3, 4, 1, 6});  // 4 3 2, then 1 6
    v.setFrame(2);
    CHECK(v.fromCache());
    CHECK(qRed(shown(v, 10, 10)) == srgb8(0.1));

    // Off: nothing in the background.
    v.setPrefetchEnabled(false);
    order.clear();
    e.setParam("k", {0.25});
    v.refresh();
    settle(v);
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 2 * ViewerWidget::kPrefetchIdleMs) QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    CHECK(order.empty());
    CHECK(v.cachedFrames(1, 6) == std::vector<int>{2});
}

TEST_CASE("Viewer region prefetch: idle, the rest of the image goes into the tile cache, so pans view cached tiles", "[app][viewer][prefetch]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(512ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    g.setEditGuard([&] { v.stopRendering(); });
    v.resize(400, 200);
    auto& e = g.create<tc::nodes::Expression>();
    const Box2i rod{0, 0, 2000, 1000};
    e.setFormat(rod);
    REQUIRE(e.setSource("param float k = 1.0;\nout = vec4(float(x) * 0.0005 * k, float(y) * 0.001, 0.0, 1.0);").empty());
    v.setNode(&e);
    settle(v);
    v.setView(1.0, QPointF(200, 100));  // 1:1 at the bottom-left corner: a 400x200 part shows
    settle(v);
    REQUIRE(v.step() == 1);
    const auto channels = ViewerWidget::fetchChannels(ViewerWidget::kRgb, e.getChannels({1.0}));
    CHECK(ev.cached(&e, {1.0}, v.renderedBox(), channels));
    CHECK_FALSE(ev.cached(&e, {1.0}, rod, channels));
    // The rest at step 1, then the whole image at step 2 (a zoom out); no finer step than 1.
    REQUIRE(until([&] { return v.regionsPrefetched() == 2; }));
    CHECK(v.regionSteps() == std::vector<int>{1, 2});
    CHECK_FALSE(v.isPrefetching());
    CHECK(ev.cached(&e, {1.0}, rod, channels));
    // A pan to the far corner views cached tiles: the right pixels.
    v.setView(1.0, QPointF(1800, 900));
    settle(v);
    CHECK(qRed(shown(v, 1900, 950)) == srgb8(1900 * 0.0005));
    CHECK(qGreen(shown(v, 1900, 950)) == srgb8(0.95));
    // Once per view: nothing more until something changes; an edit prefetches the new version.
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 2 * ViewerWidget::kPrefetchIdleMs) QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    CHECK(v.regionsPrefetched() == 2);
    e.setParam("k", {0.5});
    v.refresh();
    settle(v);
    REQUIRE(until([&] { return v.regionsPrefetched() == 4; }));
    CHECK(ev.cached(&e, {1.0}, rod, channels));
    // Zoomed out (step 2: tiles of samples): that step's samples (the step-2 image is in already),
    // step 4, and the shown part at step 1 for a zoom in.
    v.setView(0.5, QPointF(400, 200));
    settle(v);
    REQUIRE(v.step() == 2);
    REQUIRE(until([&] { return v.regionsPrefetched() == 6; }));
    CHECK(v.regionSteps() == std::vector<int>{1, 2, 1, 2, 4, 1});
    // A zoom out to step 2's neighbour views prefetched samples: the right pixels.
    v.setView(0.25, QPointF(1000, 500));
    settle(v);
    REQUIRE(v.step() == 4);
    CHECK(qGreen(shown(v, 1000, 500)) == srgb8(0.5));
    // Off: nothing.
    v.setRegionPrefetch(false);
    const int before = v.regionsPrefetched();
    e.setParam("k", {0.25});
    v.refresh();
    settle(v);
    t.restart();
    while (t.elapsed() < 2 * ViewerWidget::kPrefetchIdleMs) QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    CHECK(v.regionsPrefetched() == before);
    CHECK_FALSE(v.isPrefetching());
}

TEST_CASE("Viewer prefetch: at once after frame changes (scrubbing, in their direction), after the idle wait after edits", "[app][viewer][prefetch]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    ViewerWidget v(ev);
    g.setEditGuard([&] { v.stopRendering(); });
    v.resize(400, 200);
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 800, 400});
    REQUIRE(e.setSource("param float k = 1.0;\nout = vec4(float(frame) * 0.1 * k, 0.0, 0.0, 1.0);").empty());
    std::vector<int> order;
    QObject::connect(&v, &ViewerWidget::prefetched, [&](int f) { order.push_back(f); });
    v.setNode(&e);
    v.setFrame(10);
    settle(v);
    v.setPrefetchRange(1, 20);
    // An edit: nothing for kPrefetchIdleMs.
    QElapsedTimer t;
    REQUIRE(until([&] { return v.cachedFrames(1, 20).size() == 20; }));
    order.clear();
    t.start();  // the wait counts from the edit
    e.setParam("k", {0.5});
    v.refresh();
    settle(v);
    while (t.elapsed() < ViewerWidget::kPrefetchIdleMs / 2) QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
    CHECK(order.empty());
    CHECK_FALSE(v.prefetchRunning());
    REQUIRE(until([&] { return !order.empty(); }));
    CHECK(t.elapsed() >= ViewerWidget::kPrefetchIdleMs * 0.94);  // Qt's coarse timers may fire up to 5% early

    // A frame change backwards (paused), once the edit's wait is over: prefetch starts at once,
    // from the playhead backwards. (No range while waiting, so nothing is prefetched before.)
    v.setPrefetchRange(1, 0);
    e.setParam("k", {0.25});
    v.refresh();
    settle(v);
    t.start();
    while (t.elapsed() < ViewerWidget::kPrefetchIdleMs + 50) QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
    v.setPrefetchRange(1, 20);
    order.clear();
    v.setFrame(9);
    settle(v);
    t.start();
    REQUIRE(until([&] { return order.size() >= 3; }));
    CHECK(t.elapsed() < ViewerWidget::kPrefetchIdleMs);
    // 8, 7, 6 (light frames: one job of kPrefetchBatch, in any order).
    std::vector<int> first(order.begin(), order.begin() + 3);
    std::sort(first.begin(), first.end());
    CHECK(first == std::vector<int>{6, 7, 8});
    // The frames ahead show from the cache.
    v.setFrame(8);
    CHECK(v.fromCache());
    CHECK(qRed(shown(v, 10, 10)) == srgb8(0.8f * 0.25f));
}

TEST_CASE("Prefetch in the window: the timeline's range fills while paused, then plays from the cache", "[app][viewer][prefetch][timeline]") {
    tc::app::MainWindow window;
    window.resize(1200, 800);
    tc::app::Timeline* t = window.timeline();
    tc::app::ViewerWidget* v = window.viewer()->viewer();
    REQUIRE(v->node());
    REQUIRE(t->prefetches());
    t->setRange(1, 8);
    t->setFrame(1);
    settle(*v);
    REQUIRE(until([&] { return v->cachedFrames(1, 8).size() == 8; }));
    std::vector<bool> cached;
    const auto conn = QObject::connect(v, &tc::app::ViewerWidget::rendered, [&] { cached.push_back(v->fromCache()); });
    t->setFps(120.0);
    t->play(1);
    REQUIRE(until([&] { return cached.size() >= 7; }));
    t->pause();
    QObject::disconnect(conn);
    CHECK(std::all_of(cached.begin(), cached.end(), [](bool c) { return c; }));
    // The checkbox turns it off.
    t->setPrefetch(false);
    CHECK_FALSE(v->prefetchEnabled());
}

TEST_CASE("Viewer with OCIO's built-in config: Display and View menus, pixels from displayProcessor", "[app][viewer][color]") {
    if (!tc::color::kOcioAvailable) return;
    std::string error;
    const auto cg = tc::color::Config::load("ocio://default", error);
    REQUIRE(cg);
    tc::color::Config::setCurrent(cg);
    struct Restore {
        ~Restore() { tc::color::Config::setCurrent(tc::color::Config::builtinSrgb()); }
    } restore;
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 200, 100});
    REQUIRE(e.setSource("out = vec4(0.18, 0.5, 2.0, 1.0);").empty());
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    // The LUT whatever the build (Auto keeps exact where the LUT isn't faster: Debug builds).
    ViewerWidget::setLutChoice(ViewerWidget::LutChoice::Always);
    struct AutoAgain {
        ~AutoAgain() { ViewerWidget::setLutChoice(ViewerWidget::LutChoice::Auto); }
    } autoAgain;
    tc::app::ViewerPanel panel(ev);
    panel.resize(500, 300);
    ViewerWidget& v = *panel.viewer();
    CHECK(v.display() == "sRGB - Display");
    CHECK(v.displayView() == "ACES 1.0 - SDR Video");
    auto* displays = panel.findChild<QComboBox*>("display");
    auto* views = panel.findChild<QComboBox*>("view");
    REQUIRE(displays);
    REQUIRE(views);
    CHECK(displays->count() == int(cg->displays().size()));
    CHECK(views->findText("Un-tone-mapped") >= 0);
    v.setNode(&e);
    settle(v);
    // What the viewer shows: the display transform, then 8 bits through the 4097-step table.
    auto expected = [&](const char* view) {
        float r = 0.18f, gg = 0.5f, b = 2.0f;
        cg->displayProcessor("sRGB - Display", view).apply(&r, &gg, &b, 1);
        auto q = [](float x) {
            const float s = x * 4096.0f;
            const int i = !(s > 0.0f) ? 0 : s >= 4096.0f ? 4096 : int(s);
            return int(std::lround(i / 4096.0 * 255.0));
        };
        return std::array<int, 3>{q(r), q(gg), q(b)};
    };
    auto shownRgb = [&] {
        const QRgb p = shown(v, 50, 50);
        return std::array<int, 3>{qRed(p), qGreen(p), qBlue(p)};
    };
    auto near = [](std::array<int, 3> a, std::array<int, 3> b, int steps = 1) {  // exact: OCIO's vector vs scalar code, a step at most
        for (int k = 0; k < 3; ++k)
            if (std::abs(a[k] - b[k]) > steps) return false;
        return true;
    };
    // By default the GPU (OCIO's shader: within a step) when there is one and it is faster, else
    // the baked LUT: close to the exact result (this colour: a few steps at most).
    CHECK((v.displayOnGpu() || v.displayBaked()));
    CHECK(near(shownRgb(), expected("ACES 1.0 - SDR Video"), v.displayOnGpu() ? 1 : 3));
    // The Exact checkbox's tooltip says which.
    CHECK(panel.findChild<QCheckBox*>("exact")->toolTip().contains(v.displayOnGpu() ? "on the GPU" : "baked"));
    // Exact: OCIO's processor.
    auto* exact = panel.findChild<QCheckBox*>("exact");
    REQUIRE(exact);
    CHECK(exact->isEnabled());
    exact->setChecked(true);
    CHECK(v.exactDisplay());
    CHECK_FALSE(v.displayBaked());
    CHECK_FALSE(v.displayOnGpu());
    CHECK(exact->toolTip().contains("OCIO's exact CPU processor"));
    const auto aces = shownRgb();
    CHECK(near(aces, expected("ACES 1.0 - SDR Video")));
    // Another view: re-displayed from the same pixels (no render), different values.
    REQUIRE(panel.setDisplayView("sRGB - Display", "Un-tone-mapped"));
    CHECK(v.displayView() == "Un-tone-mapped");
    CHECK(views->currentText() == "Un-tone-mapped");
    CHECK(near(shownRgb(), expected("Un-tone-mapped")));
    CHECK(shownRgb() != aces);
    CHECK_FALSE(panel.setDisplayView("nope", "Raw"));
    // The inspector still shows the scene-linear values.
    CHECK(v.inspect(50, 50).contains("rgba.blue 2"));
}
