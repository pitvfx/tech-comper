#include <catch2/catch_test_macros.hpp>

#include <QCoreApplication>
#include <QSpinBox>

#include <filesystem>
#include <fstream>
#include <random>

#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_item.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/graph/knob.h"
#include "tc/nodes/expression.h"

namespace fs = std::filesystem;

TEST_CASE("App: modified state, save, open into a new window, bad files", "[app][scene]") {
    const fs::path dir = fs::temp_directory_path() / ("tc_app_scene_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const QString path = QString::fromStdString((dir / "shot.tcs").string());

    tc::app::MainWindow a;
    CHECK_FALSE(a.isModified());
    CHECK(a.windowTitle() == "untitled - tech-comper");
    tc::graph::Node* n = a.scene()->createNode("Expression", QPointF(300, 50));
    auto* e = static_cast<tc::nodes::Expression*>(n);
    e->setSource("param float gain = 1.0 [0, 2];\nout = vec4(gain * 0.5);");
    e->setParamKey("gain", 1, {0.5});
    e->setParamKey("gain", 20, {2.0});
    a.graph().rename(*n, "graded");
    CHECK(a.isModified());
    CHECK(a.windowTitle() == "untitled* - tech-comper");
    a.findChild<QSpinBox*>("frame")->setValue(12);
    a.scene()->clearSelection();
    a.scene()->itemFor(n)->setSelected(true);
    a.viewSelected();  // the viewed node is saved
    REQUIRE(a.saveFile(path, true));
    CHECK_FALSE(a.isModified());
    CHECK(a.windowTitle() == "shot.tcs - tech-comper");
    a.scene()->itemFor(n)->setPos(310, 60);  // moving counts as a change
    CHECK(a.isModified());

    tc::app::MainWindow b;
    REQUIRE(b.openFile(path, true));
    CHECK_FALSE(b.isModified());
    CHECK(b.currentFile() == path);
    CHECK(b.graph().size() == a.graph().size());
    auto* e2 = dynamic_cast<tc::nodes::Expression*>(b.graph().find("graded"));
    REQUIRE(e2);
    CHECK(e2->knob("gain")->curve(0).keys().size() == 2);
    CHECK(b.graph().position(*e2).x == 300);  // saved before the move
    CHECK(b.findChild<QSpinBox*>("frame")->value() == 12);
    CHECK(b.viewer()->viewer()->node() == e2);  // the viewed node comes back
    // Every start-graph connection came back too.
    for (tc::graph::Node* orig : a.graph().nodes()) {
        tc::graph::Node* copy = b.graph().find(orig->name());
        REQUIRE(copy);
        REQUIRE(copy->inputCount() == orig->inputCount());
        for (int i = 0; i < orig->inputCount(); ++i)
            CHECK((orig->input(i) ? orig->input(i)->name() : "") == (copy->input(i) ? copy->input(i)->name() : ""));
    }

    // A bad file leaves the scene alone.
    {
        std::ofstream bad(dir / "bad.tcs");
        bad << "{ not json";
    }
    const std::size_t before = b.graph().size();
    CHECK_FALSE(b.openFile(QString::fromStdString((dir / "bad.tcs").string()), true));
    CHECK(b.graph().size() == before);
    CHECK(b.currentFile() == path);

    b.clearGraph();
    CHECK(b.graph().size() == 0);
    CHECK(b.viewer()->viewer()->node() == nullptr);
    fs::remove_all(dir);
}

TEST_CASE("App: undo back to the saved state clears the modified mark; timeline settings keep it", "[app][scene]") {
    tc::app::MainWindow a;
    CHECK_FALSE(a.isModified());
    tc::graph::Node* n = a.scene()->createNode("Expression", QPointF(300, 50));
    const std::uint64_t id = n->id();
    QCoreApplication::processEvents();
    CHECK(a.isModified());
    a.undo();
    QCoreApplication::processEvents();
    CHECK_FALSE(a.isModified());  // the start graph again
    a.redo();
    QCoreApplication::processEvents();
    CHECK(a.isModified());
    n = a.graph().findById(id);  // redo made the node again (a new object, the same id)
    REQUIRE(n);
    // Saved here: edits and their undo come back to it; redo leaves it again.
    const fs::path dir = fs::temp_directory_path() / ("tc_app_saved_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    REQUIRE(a.saveFile(QString::fromStdString((dir / "s.tcs").string()), true));
    CHECK_FALSE(a.isModified());
    a.graph().rename(*n, "renamed");
    QCoreApplication::processEvents();
    CHECK(a.isModified());
    a.undo();
    QCoreApplication::processEvents();
    CHECK_FALSE(a.isModified());
    a.undo();  // before the save
    QCoreApplication::processEvents();
    CHECK(a.isModified());
    a.redo();
    QCoreApplication::processEvents();
    CHECK_FALSE(a.isModified());
    n = a.graph().findById(id);
    REQUIRE(n);
    // An edit that changes nothing doesn't count once its step closes.
    n->aboutToChange();
    n->notifyChanged();
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
    CHECK_FALSE(a.isModified());
    // Timeline settings aren't undo steps: modified until saved.
    a.findChild<QSpinBox*>("last")->setValue(77);
    QCoreApplication::processEvents();
    CHECK(a.isModified());
    fs::remove_all(dir);
}
