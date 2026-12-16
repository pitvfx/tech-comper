#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QShortcut>
#include <QSpinBox>

#include <filesystem>
#include <random>

#include "settle.h"
#include <QElapsedTimer>
#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/node_item.h"
#include "tc/app/timeline.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/nodes/expression.h"

using tc::app::Timeline;

TEST_CASE("Timeline: range, stepping, playback with and without loop", "[app][timeline]") {
    Timeline t;
    std::vector<int> seen;
    QObject::connect(&t, &Timeline::frameChanged, [&](int f) { seen.push_back(f); });
    t.setRange(20, 10);  // swapped
    CHECK(t.first() == 10);
    CHECK(t.last() == 20);
    t.setFrame(19);
    t.stepForward();
    CHECK(t.frame() == 20);
    t.stepForward();  // loops by default
    CHECK(t.frame() == 10);
    t.stepBackward();
    CHECK(t.frame() == 20);
    t.toFirst();
    CHECK(t.frame() == 10);
    t.toLast();
    CHECK(t.frame() == 20);

    // Playing forward wraps with loop on; backwards too.
    t.play(1);
    CHECK(t.isPlaying());
    REQUIRE(t.advance());
    CHECK(t.frame() == 10);
    REQUIRE(t.advance());
    CHECK(t.frame() == 11);
    t.play(-1);
    REQUIRE(t.advance());
    CHECK(t.frame() == 10);
    REQUIRE(t.advance());
    CHECK(t.frame() == 20);
    // Without loop it stops at the end.
    t.setLoop(false);
    t.setFrame(19);
    t.play(1);
    REQUIRE(t.advance());
    CHECK(t.frame() == 20);
    CHECK_FALSE(t.advance());
    CHECK_FALSE(t.isPlaying());
    CHECK(t.frame() == 20);
    // From outside the range, playback starts at its first frame.
    t.setFrame(500);
    t.play(1);
    REQUIRE(t.advance());
    CHECK(t.frame() == 10);
    t.pause();
    CHECK_FALSE(t.isPlaying());
    CHECK(seen.back() == 10);

    // Real playback on the timer, at a high target speed: frames advance and a speed is measured.
    t.setLoop(true);
    t.setFps(120.0);
    t.play(1);
    QElapsedTimer clock;
    clock.start();
    const std::size_t before = seen.size();
    while (clock.elapsed() < 300) QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    t.pause();
    CHECK(seen.size() - before >= 5);
    CHECK(t.measuredFps() == 0.0);  // paused
}

TEST_CASE("Timeline in the window: plays through the viewer, a second pass is cached, keys, scene files", "[app][timeline]") {
    tc::app::MainWindow window;
    window.resize(1200, 800);
    window.show();
    Timeline* t = window.timeline();
    tc::app::ViewerWidget* v = window.viewer()->viewer();
    REQUIRE(v->node());  // the start graph's test pattern (animated with frame)
    t->setRange(1, 5);
    t->setFrame(1);
    settle(*v);
    // Playback: each step waits for its frame (rendered in the background), then the next.
    std::vector<int> frames;
    std::vector<bool> cached;
    const auto conn = QObject::connect(v, &tc::app::ViewerWidget::rendered, [&] {
        frames.push_back(t->frame());
        cached.push_back(v->fromCache());
    });
    t->setFps(120.0);
    t->play(1);
    QElapsedTimer clock;
    clock.start();
    while (frames.size() < 6 && clock.elapsed() < 30000) QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    t->pause();
    QObject::disconnect(conn);
    settle(*v);
    REQUIRE(frames.size() >= 6);
    CHECK(std::vector<int>(frames.begin(), frames.begin() + 6) == std::vector<int>{2, 3, 4, 5, 1, 2});
    // The first pass renders (the prefetch ahead may have some frames in by then), the second shows
    // them from the cache.
    CHECK(!cached[0]);
    CHECK(cached[4]);
    CHECK(cached[5]);
    CHECK(v->cachedFrames(1, 5) == std::vector<int>{1, 2, 3, 4, 5});
    // A knob edit changes the node's key: not cached any more.
    auto* ramp = dynamic_cast<tc::nodes::Expression*>(v->node());
    REQUIRE(ramp);
    ramp->setParam("radius", {50.0});
    settle(*v);
    CHECK_FALSE(v->fromCache());
    CHECK(v->cachedFrames(1, 5) == std::vector<int>{t->frame()});

    // Keys in the node graph and the viewer (shortcuts on those widgets, so typing elsewhere is safe).
    auto shortcut = [&](QWidget* w, int k) -> QShortcut* {
        for (QShortcut* sc : w->findChildren<QShortcut*>(QString(), Qt::FindDirectChildrenOnly))
            if (sc->key() == QKeySequence(k)) return sc;
        return nullptr;
    };
    for (QWidget* w : {static_cast<QWidget*>(window.view()), static_cast<QWidget*>(window.viewer())}) {
        QShortcut* right = shortcut(w, Qt::Key_Right);
        QShortcut* left = shortcut(w, Qt::Key_Left);
        QShortcut* space = shortcut(w, Qt::Key_Space);
        REQUIRE((right && left && space && shortcut(w, Qt::Key_Home) && shortcut(w, Qt::Key_End)));
        CHECK(right->context() == Qt::WidgetWithChildrenShortcut);
        t->setFrame(3);
        Q_EMIT right->activated();
        CHECK(t->frame() == 4);
        Q_EMIT left->activated();
        CHECK(t->frame() == 3);
        Q_EMIT space->activated();
        CHECK(t->isPlaying());
        Q_EMIT space->activated();
        CHECK_FALSE(t->isPlaying());
    }

    // The range, speed and loop are saved with the scene.
    const auto dir = std::filesystem::temp_directory_path() / ("tc_timeline_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir);
    const QString path = QString::fromStdString((dir / "s.tcs").string());
    t->setRange(1001, 1048);
    t->setFps(25.0);
    t->setLoop(false);
    t->setFrame(1010);
    REQUIRE(window.saveFile(path, true));
    tc::app::MainWindow b;
    REQUIRE(b.openFile(path, true));
    CHECK(b.timeline()->first() == 1001);
    CHECK(b.timeline()->last() == 1048);
    CHECK(b.timeline()->fps() == 25.0);
    CHECK_FALSE(b.timeline()->loops());
    CHECK(b.timeline()->frame() == 1010);
    CHECK_FALSE(b.isModified());
    std::filesystem::remove_all(dir);
}

// The target speed is kept on average: frames are due at start + k / fps, not 1/fps (rounded to
// whole ms) after the previous one began (24 fps played at 23.7, 60 at 59.7).
TEST_CASE("Timeline: playback keeps the target speed exactly on average", "[app][timeline]") {
    // A busy machine (a CI runner running tests in parallel) can only make a measurement slow: up to
    // three attempts, one must hit the target. The old scheduling was slow every time.
    auto measure = [](double fps, double& measured, double& overall) {
        Timeline t;
        t.setRange(1, 100000);
        t.setFrame(1);
        t.setFps(fps);
        int steps = 0;
        QObject::connect(&t, &Timeline::frameChanged, [&](int) { ++steps; });
        t.play(1);
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < 2500) QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        measured = t.measuredFps();
        overall = double(steps - 1) * 1e9 / double(clock.nsecsElapsed());
        t.pause();
    };
    for (const double fps : {24.0, 60.0, 29.97}) {
        double measured = 0.0, overall = 0.0;
        for (int attempt = 0; attempt < 3; ++attempt) {
            measure(fps, measured, overall);
            if (std::abs(measured - fps) < fps * 0.004 && std::abs(overall - fps) < fps * 0.02) break;
        }
        INFO("target " << fps << ", measured " << measured << ", overall " << overall);
        CHECK(std::abs(measured - fps) < fps * 0.004);
        CHECK(std::abs(overall - fps) < fps * 0.02);  // includes the last frame's partial period
    }
}
