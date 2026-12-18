#include <catch2/catch_test_macros.hpp>

#include <QAbstractItemView>
#include <QCompleter>
#include <QCoreApplication>
#include <QKeyEvent>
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
#include "tc/nodes/script.h"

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
    auto* made = dynamic_cast<tc::nodes::Script*>(w.graph().find("fromPython"));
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
    tc::graph::Node* n = w.scene()->createNode("Script", QPointF(0, 300));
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
        qputenv("TC_STARTUP", QByteArray::fromStdString(startup));
        CHECK(w.runStartupScript() == QString::fromStdString(startup));
        qunsetenv("TC_STARTUP");
        CHECK(w.graph().find("fromStartup"));
        CHECK_FALSE(w.history().canUndo());
    }
    QSettings().remove("scriptEditor");
    std::filesystem::remove_all(dir);
}

#include <QApplication>
#include <QKeyEvent>
#include <QMenuBar>
#include <QPushButton>
#include <QTimer>

#include "tc/app/node_graph_view.h"

TEST_CASE("Python in the app: long scripts keep the app responsive, input waits, Cancel stops them", "[app][python]") {
    if (!PythonRuntime::available()) return;
    MainWindow w;
    w.show();
    tc::graph::Node* n = w.scene()->createNode("Script", QPointF(0, 0));
    w.scene()->selectNodes({n});
    const auto size = w.graph().size();
    // While the script spins: timers fire (the app processes events), the bar shows after 300 ms,
    // a Delete in the node graph waits (the node stays), then Cancel stops the script.
    int ticks = 0;
    bool barShown = false, deletedMeanwhile = false;
    QTimer tick;
    QObject::connect(&tick, &QTimer::timeout, [&] { ++ticks; });
    tick.start(20);
    QTimer::singleShot(450, [&] {
        barShown = w.scriptBar()->isVisible();
        QKeyEvent del(QEvent::KeyPress, Qt::Key_Delete, Qt::NoModifier);
        QApplication::sendEvent(w.view(), &del);
        deletedMeanwhile = w.graph().size() != size;
        auto* cancel = w.findChild<QPushButton*>("cancelScript");
        REQUIRE(cancel);
        cancel->click();
    });
    QElapsedTimer t;
    t.start();
    CHECK_FALSE(w.runScript("import time\nt0 = time.time()\nwhile time.time() - t0 < 20.0:\n    x = 1 + 1\n"));
    CHECK(t.elapsed() < 5000);
    CHECK(ticks >= 2);  // the app processed events (slow CI runners gave 3-4 of ~20)
    CHECK(barShown);
    CHECK_FALSE(deletedMeanwhile);
    CHECK(output(w).contains("KeyboardInterrupt"));
    CHECK_FALSE(w.scriptBar()->isVisible());
    CHECK_FALSE(w.scriptRunning());
    // Escape cancels too; the app is usable afterwards.
    QTimer::singleShot(150, [&] {
        QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QApplication::sendEvent(w.view(), &esc);
    });
    CHECK_FALSE(w.runScript("while True:\n    pass\n"));
    REQUIRE(w.runScript("print('after', 6 * 7)"));
    CHECK(output(w).contains("after 42"));
}

TEST_CASE("Python in the app: Cancel stops a render from a script mid-frame; the app stays live meanwhile", "[app][python]") {
    if (!PythonRuntime::available()) return;
    MainWindow w;
    w.show();
    int ticks = 0;
    QTimer tick;
    QObject::connect(&tick, &QTimer::timeout, [&] { ++ticks; });
    tick.start(20);
    QTimer::singleShot(400, [&] {
        auto* cancel = w.findChild<QPushButton*>("cancelScript");
        REQUIRE(cancel);
        cancel->click();
    });
    QElapsedTimer t;
    t.start();
    // One frame of this takes many seconds on one thread.
    CHECK_FALSE(w.runScript("import tech_comper as tc\n"
                            "g = tc.Graph()\n"
                            "e = g.expression('float s = 0.0;\\nfor (int i = 0; i < 20000; i++) s += sin(float(i + x));\\nout = vec4(s);')\n"
                            "e.format = (0, 0, 1920, 1080)\n"
                            "tc.Renderer(threads=1).render(e, 1)\n"));
    CHECK(t.elapsed() < 3000);
    CHECK(ticks >= 2);  // timers ran while the render did (a slow CI runner gave 3 of ~20)
    CHECK(output(w).contains("KeyboardInterrupt"));
    CHECK_FALSE(w.scriptRunning());
    REQUIRE(w.runScript("print('after', 6 * 7)"));
    CHECK(output(w).contains("after 42"));
}

TEST_CASE("Python in the app: tc.app.add_menu entries run as one undo step each; remove_menu", "[app][python]") {
    if (!PythonRuntime::available()) return;
    MainWindow w;
    REQUIRE(w.runScript("import tech_comper as tc\n"
                        "def make():\n"
                        "    g = tc.app.graph()\n"
                        "    a = g.expression('out = vec4(1.0);', name='fromMenu')\n"
                        "    a.position = (10.0, 20.0)\n"
                        "tc.app.add_menu('Tools/Generators/Make one', make, shortcut='Ctrl+Shift+M')\n"
                        "tc.app.add_menu('Tools/Broken', lambda: 1 / 0)\n"));
    QAction* make = w.scriptMenuAction("Tools/Generators/Make one");
    REQUIRE(make);
    CHECK(make->shortcut() == QKeySequence("Ctrl+Shift+M"));
    // The Tools menu is in the menu bar.
    bool found = false;
    for (QAction* a : w.menuBar()->actions()) found = found || a->text() == "Tools";
    CHECK(found);
    const auto size = w.graph().size();
    const auto steps = w.history().undoCount();
    make->trigger();
    CHECK(w.graph().size() == size + 1);
    CHECK(w.graph().find("fromMenu"));
    CHECK(w.history().undoCount() == steps + 1);
    CHECK(w.history().undoLabel() == "Make one");
    w.undo();
    CHECK(w.graph().size() == size);
    // Errors print their traceback.
    w.scriptMenuAction("Tools/Broken")->trigger();
    CHECK(output(w).contains("ZeroDivisionError"));
    // Bad paths and shortcuts raise; removing gives the menus back.
    CHECK_FALSE(w.runScript("tc.app.add_menu('NoMenu', make)"));
    CHECK(output(w).contains("needs a menu and a name"));
    CHECK_FALSE(w.runScript("tc.app.add_menu('Tools/X', make, shortcut='Ctrl+Nope')"));
    REQUIRE(w.runScript("print(tc.app.remove_menu('Tools/Generators/Make one'), tc.app.remove_menu('Tools/Broken'), tc.app.remove_menu('Tools/Gone'))"));
    CHECK(output(w).contains("True True False"));
    CHECK_FALSE(w.scriptMenuAction("Tools/Broken"));
    found = false;
    for (QAction* a : w.menuBar()->actions()) found = found || a->text() == "Tools";
    CHECK_FALSE(found);  // made for script entries: gone when empty
}

TEST_CASE("Python in the app: the Script Editor completes names from the namespace and the text", "[app][python]") {
    if (!PythonRuntime::available()) return;
    MainWindow w;
    REQUIRE(w.runScript("import tech_comper as tc\nmy_long_name = 3\n"));
    // The runtime: rlcompleter over __main__, "(" dropped, properties not evaluated.
    const QStringList app = PythonRuntime::completions("tc.app.gr");
    CHECK(app.contains("tc.app.graph"));
    CHECK(PythonRuntime::completions("my_lo") == QStringList{"my_long_name"});
    CHECK(PythonRuntime::completions("nothing_like_this.x").isEmpty());

    tc::app::PythonInput* in = w.scriptEditor()->input();
    auto key = [&](int k, Qt::KeyboardModifiers m = Qt::NoModifier, const QString& text = {}) {
        QKeyEvent e(QEvent::KeyPress, k, m, text);
        QCoreApplication::sendEvent(in, &e);
    };
    auto type = [&](const QString& s) {
        for (QChar c : s) {
            if (c == '\n') key(Qt::Key_Return, Qt::NoModifier, "\r");
            else key(0, Qt::NoModifier, QString(c));
        }
    };
    QAbstractItemView* popup = in->completer()->popup();
    in->setPlainText("unrun_variable = 1\n");
    in->moveCursor(QTextCursor::End);
    // Two characters of a name: the namespace's and the text's names.
    type("my");
    REQUIRE(popup->isVisible());
    CHECK(in->completer()->currentCompletion() == "my_long_name");
    key(Qt::Key_Return);
    CHECK_FALSE(popup->isVisible());
    CHECK(in->toPlainText().endsWith("my_long_name"));
    type("\n");
    type("unr");
    REQUIRE(popup->isVisible());
    CHECK(in->completer()->currentCompletion() == "unrun_variable");
    key(Qt::Key_Escape);
    CHECK_FALSE(popup->isVisible());
    CHECK(in->toPlainText().endsWith("unr"));
    // After a '.': the object's attributes; Tab inserts the rest.
    type("\ntc.app.");
    REQUIRE(popup->isVisible());
    QStringList shown;
    for (int r = 0; r < in->completer()->completionCount(); ++r) {
        in->completer()->setCurrentRow(r);
        shown << in->completer()->currentCompletion();
    }
    CHECK(shown.contains("graph"));
    CHECK(shown.contains("add_menu"));
    CHECK_FALSE(shown.contains("_write"));  // private names only after '_'
    type("vi");
    REQUIRE(popup->isVisible());
    CHECK(in->completer()->currentCompletion() == "view");
    key(Qt::Key_Tab);
    CHECK(in->toPlainText().endsWith("tc.app.view"));
    // No completion after a call or a number; Ctrl+Space forces one for a single character.
    type("\nf().gr");
    CHECK_FALSE(popup->isVisible());
    type("\n3.5");
    CHECK_FALSE(popup->isVisible());
    type("\nt");
    CHECK_FALSE(popup->isVisible());
    key(Qt::Key_Space, Qt::ControlModifier);
    CHECK(popup->isVisible());
    key(Qt::Key_Escape);
    // Tab without the popup: four spaces; Ctrl+Enter runs (the panel's runRequested).
    key(Qt::Key_Tab);
    CHECK(in->toPlainText().endsWith("t    "));
}
