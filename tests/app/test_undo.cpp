#include <catch2/catch_test_macros.hpp>

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QMenuBar>
#include <QMouseEvent>

#include <filesystem>
#include <random>

#include "tc/app/knobs_widget.h"
#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/properties_bin.h"
#include "tc/app/properties_panel.h"
#include "tc/app/script_editor.h"
#include "tc/nodes/expression.h"

using tc::app::MainWindow;

namespace {

QAction* menuAction(MainWindow& w, const QString& prefix) {
    for (QAction* menu : w.menuBar()->actions())
        if (menu->menu())
            for (QAction* a : menu->menu()->actions())
                if (a->text().startsWith(prefix)) return a;
    return nullptr;
}

// One turn of the event loop: implicit undo steps close.
void turn() {
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
}

}  // namespace

TEST_CASE("Undo in the window: create, knob edits, script applies, from the Edit menu", "[app][undo]") {
    MainWindow window;
    window.resize(1200, 800);
    turn();
    CHECK_FALSE(window.history().canUndo());  // the start graph isn't a step
    QAction* undo = menuAction(window, "&Undo");
    QAction* redo = menuAction(window, "&Redo");
    REQUIRE(undo);
    REQUIRE(redo);
    CHECK_FALSE(undo->isEnabled());

    tc::graph::Node* n = window.scene()->createNode("Expression", QPointF(400, 0));
    auto* e = static_cast<tc::nodes::Expression*>(n);
    e->setSource("param float gain = 0.5 [0, 1];\nout = vec4(gain);");
    turn();
    REQUIRE(window.history().canUndo());
    CHECK(undo->isEnabled());
    CHECK(undo->text() == "&Undo Create " + QString::fromStdString(n->name()));
    const std::uint64_t id = n->id();
    const std::string name = n->name();

    // A knob edit in its panel, then undo: the value and the panel's field go back.
    tc::app::PropertiesPanel* panel = window.properties()->open(n);
    REQUIRE(panel->knobs()->edit("gain", 0, 0.9));
    turn();
    CHECK(undo->text() == "&Undo Edit " + QString::fromStdString(name));
    undo->trigger();
    CHECK(e->knob("gain")->value(1.0) == 0.5);
    CHECK(panel->knobs()->shown("gain", 0) == 0.5);
    redo->trigger();
    CHECK(e->knob("gain")->value(1.0) == 0.9);

    // A script apply, then undo: the editor shows the script before.
    panel->scriptEditor()->setPlainText("param float gain = 0.5 [0, 1];\nout = vec4(gain * 2.0);");
    panel->applyScript();
    turn();
    undo->trigger();
    CHECK(e->source() == "param float gain = 0.5 [0, 1];\nout = vec4(gain);");
    CHECK(panel->scriptEditor()->toPlainText().toStdString() == e->source());
    CHECK(e->knob("gain")->value(1.0) == 0.9);  // kept through the recompile

    // Undo the edits and the creation: the node goes; redo brings it back with its id.
    while (window.history().canUndo()) undo->trigger();
    CHECK_FALSE(window.graph().findById(id));
    while (window.history().canRedo()) redo->trigger();
    auto* back = dynamic_cast<tc::nodes::Expression*>(window.graph().findById(id));
    REQUIRE(back);
    CHECK(back->name() == name);
    CHECK(back->source() == "param float gain = 0.5 [0, 1];\nout = vec4(gain * 2.0);");
    CHECK(window.scene()->itemFor(back));  // the graph view shows it again
}

TEST_CASE("Undo in the window: a press-to-release gesture is one step; opening a scene clears the history", "[app][undo]") {
    MainWindow window;
    window.resize(1200, 800);
    window.show();
    turn();
    tc::graph::Node* n = window.scene()->createNode("Expression", QPointF(0, 300));
    turn();
    const auto steps = window.history().undoCount();
    // A drag: a press, many moves over several event-loop turns, the release.
    QWidget* target = window.view()->viewport();
    QMouseEvent press(QEvent::MouseButtonPress, QPointF(5, 5), QPointF(5, 5), Qt::RightButton, Qt::RightButton, Qt::NoModifier);
    QApplication::sendEvent(target, &press);
    for (int i = 1; i <= 10; ++i) {
        window.graph().setPosition(*n, 10.0 * i, 300);
        turn();
    }
    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(5, 5), QPointF(5, 5), Qt::RightButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(target, &release);
    turn();
    CHECK(window.history().undoCount() == steps + 1);
    CHECK(window.history().undoLabel() == "Move");
    window.undo();
    CHECK(window.graph().position(*n).x == 0.0);

    // Open: the loaded scene starts a new history.
    const auto dir = std::filesystem::temp_directory_path() / ("tc_undo_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir);
    const QString path = QString::fromStdString((dir / "s.tcs").string());
    REQUIRE(window.saveFile(path, true));
    REQUIRE(window.openFile(path, true));
    turn();
    CHECK_FALSE(window.history().canUndo());
    CHECK_FALSE(window.history().canRedo());
    std::filesystem::remove_all(dir);
}
