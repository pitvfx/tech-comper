#include <catch2/catch_test_macros.hpp>

#include <QCoreApplication>
#include <QPlainTextEdit>
#include <QSettings>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>

#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_item.h"
#include "tc/app/properties_bin.h"
#include "tc/app/python_console.h"
#include "tc/app/timeline.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/nodes/expression.h"

using tc::app::MainWindow;
using tc::app::PythonRuntime;

namespace {

QString output(MainWindow& w) { return w.scriptEditor()->output()->toPlainText(); }

}  // namespace

TEST_CASE("Python in the app: scripts edit the open graph as one undo step; output and errors in the Script Editor", "[app][python]") {
    if (!PythonRuntime::available()) return;
    MainWindow w;
    const auto before = w.graph().size();
    REQUIRE(w.runScript("import tech_comper as tc\n"
                        "g = tc.app.graph()\n"
                        "a = g.expression('out = vec4(0.25, 0.5, 1.0, 1.0);', name='fromPython')\n"
                        "a.position = (500.0, 40.0)\n"
                        "print('made', a.name, len(g))\n"));
    CHECK(w.graph().size() == before + 1);
    auto* made = dynamic_cast<tc::nodes::Expression*>(w.graph().find("fromPython"));
    REQUIRE(made);
    CHECK(w.scene()->itemFor(made));  // the node graph shows it
    CHECK(output(w).contains("made fromPython " + QString::number(before + 1)));
    CHECK(w.history().undoLabel() == "Script");
    // Names stay between runs; a lone expression prints its value.
    REQUIRE(w.runScript("a.get('nope') if False else a.ok"));
    CHECK(output(w).trimmed().endsWith("True"));
    // An error: the traceback, the run's earlier edits kept as one step.
    const auto steps = w.history().undoCount();
    CHECK_FALSE(w.runScript("a.position = (1.0, 2.0)\nraise ValueError('boom')\n"));
    CHECK(output(w).contains("ValueError: boom"));
    CHECK(w.history().undoCount() == steps + 1);
    CHECK(w.graph().position(*made).x == 1.0);
    w.undo();
    CHECK(w.graph().position(*made).x == 500.0);
    w.undo();  // the first run: the node goes
    CHECK_FALSE(w.graph().find("fromPython"));
    // Syntax errors too.
    CHECK_FALSE(w.runScript("def (:\n"));
    CHECK(output(w).contains("SyntaxError"));
}

TEST_CASE("Python in the app: tc.app's selection, frame, viewer and panels", "[app][python]") {
    if (!PythonRuntime::available()) return;
    MainWindow w;
    tc::graph::Node* n = w.scene()->createNode("Expression", QPointF(0, 300));
    w.scene()->clearSelection();
    w.scene()->itemFor(n)->setSelected(true);
    REQUIRE(w.runScript("import tech_comper as tc\n"
                        "sel = tc.app.selected()\n"
                        "print('selected', [s.name for s in sel])\n"
                        "tc.app.set_frame(42)\n"
                        "print('frame', tc.app.frame())\n"
                        "tc.app.view(sel[0])\n"
                        "tc.app.open(sel[0])\n"));
    CHECK(output(w).contains("selected ['" + QString::fromStdString(n->name()) + "']"));
    CHECK(w.timeline()->frame() == 42);
    CHECK(output(w).contains("frame 42.0"));
    CHECK(w.viewer()->viewer()->node() == n);
    CHECK(w.properties()->open(n));
    CHECK(tc::app::PythonRuntime::run("import tech_comper as tc\nprint(tc.app.available())", "<test>", nullptr) == true);
}

TEST_CASE("Python in the app: run files, the startup script, stale handles, the editor text kept", "[app][python]") {
    if (!PythonRuntime::available()) return;
    const auto dir = std::filesystem::temp_directory_path() / ("tc_py_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir);
    const std::string script = (dir / "make.py").string();
    std::ofstream(script) << "import tech_comper as tc\ng = tc.app.graph()\ng.expression('out = vec4(1.0);', name='fromFile')\nprint(__file__)\n";
    {
        MainWindow w;
        REQUIRE(w.runScriptFile(QString::fromStdString(script)));
        CHECK(w.graph().find("fromFile"));
        CHECK(output(w).contains(QString::fromStdString(script)));
        CHECK(QSettings().value("scriptEditor/recent").toStringList().value(0) == QString::fromStdString(script));
        // Keep a handle to this window's graph past its life.
        REQUIRE(w.runScript("kept = tc.app.graph()"));
        w.scriptEditor()->input()->setPlainText("print('kept between sessions')");
    }
    {
        MainWindow w;
        CHECK(w.scriptEditor()->input()->toPlainText() == "print('kept between sessions')");
        CHECK_FALSE(w.runScript("kept.nodes"));
        CHECK(output(w).contains("the app's graph is gone"));
        // The startup script: run once, not undoable.
        const std::string startup = (dir / "startup.py").string();
        std::ofstream(startup) << "import tech_comper as tc\ntc.app.graph().expression('out = vec4(0.5);', name='fromStartup')\n";
        ::setenv("TC_STARTUP", startup.c_str(), 1);
        CHECK(w.runStartupScript() == QString::fromStdString(startup));
        ::unsetenv("TC_STARTUP");
        CHECK(w.graph().find("fromStartup"));
        CHECK_FALSE(w.history().canUndo());
    }
    QSettings().remove("scriptEditor");
    std::filesystem::remove_all(dir);
}
