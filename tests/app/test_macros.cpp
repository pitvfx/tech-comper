// Macros in the app: macro nodes from the create menu, their node items, panels without code,
// Save as macro, Convert to Expression and Reload macros.
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

#include <QAction>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QToolButton>

#include <QCoreApplication>
#include "tc/app/knobs_widget.h"
#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/properties_bin.h"
#include "tc/app/properties_panel.h"
#include "tc/app/script_editor.h"
#include "tc/app/node_item.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/scene/macros.h"

namespace fs = std::filesystem;
using tc::app::NodeGraphScene;
using tc::scene::MacroLibrary;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() / ("tc-app-macros-" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string str() const { return path.string(); }
};

void writeText(const fs::path& p, const std::string& text) { std::ofstream(p, std::ios::binary) << text; }

std::string readText(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

// Points the process's library at `folders` for a test, and back after.
struct UseFolders {
    std::vector<std::string> old;
    explicit UseFolders(std::vector<std::string> f) : old(MacroLibrary::instance().folders()) {
        MacroLibrary::instance().setFolders(std::move(f));
    }
    ~UseFolders() { MacroLibrary::instance().setFolders(old); }
};

const char* kGlow = "param float gain = 1.0 \"Gain\";\nout = vec4(gain);\n";

}  // namespace

TEST_CASE("Macros: create from the menu's list", "[macro]") {
    TempDir dir;
    writeText(dir.path / "Glow.tcx", kGlow);
    UseFolders use({dir.str()});
    tc::graph::Graph g;
    NodeGraphScene scene(g);

    auto* n = dynamic_cast<tc::nodes::Expression*>(scene.createMacro("Glow", {}));
    REQUIRE(n);
    CHECK(n->macro() == "Glow");
    CHECK(n->source() == kGlow);
    CHECK(n->format().empty());  // follows the scene format
    CHECK(n->name() == "Glow1");
    auto* n2 = scene.createMacro("Glow", {50, 50});
    REQUIRE(n2);
    CHECK(n2->name() == "Glow2");
    CHECK(scene.createMacro("Nope", {}) == nullptr);
}

TEST_CASE("Macros: node item status", "[macro]") {
    TempDir dir, empty;
    writeText(dir.path / "Glow.tcx", kGlow);
    UseFolders use({dir.str()});
    tc::graph::Graph g;
    NodeGraphScene scene(g);
    auto* n = scene.createMacro("Glow", {});
    REQUIRE(n);
    auto* item = scene.itemFor(n);
    REQUIRE(item);
    CHECK(item->status().contains("Glow"));
    CHECK_FALSE(item->toolTip().contains("wasn't found"));

    MacroLibrary::instance().setFolders({empty.str()});
    n->notifyChanged();
    CHECK(item->status().contains("Glow"));
    CHECK(item->toolTip().contains("wasn't found"));
}

namespace {

void settle() {
    for (int i = 0; i < 5; ++i) QCoreApplication::processEvents();
}

// A main window with one macro node ("Glow1") and its panel open.
struct MacroWindow {
    tc::app::MainWindow w;
    tc::nodes::Expression* node = nullptr;
    tc::app::PropertiesPanel* panel = nullptr;
    explicit MacroWindow(const QString& macro = "Glow") {
        w.resize(1400, 900);
        node = dynamic_cast<tc::nodes::Expression*>(w.scene()->createMacro(macro, {}));
        if (node) panel = w.properties()->open(node);
        settle();
    }
    template <class T>
    T* child(const char* name) const { return panel->findChild<T*>(name); }
};

}  // namespace

TEST_CASE("Macros: the panel hides the code", "[macro]") {
    TempDir dir;
    writeText(dir.path / "Glow.tcx", kGlow);
    UseFolders use({dir.str()});
    MacroWindow m;
    REQUIRE(m.node);
    REQUIRE(m.panel);
    m.w.show();
    settle();
    auto* knobs = m.panel->findChild<tc::app::KnobsWidget*>();
    REQUIRE(knobs);
    CHECK(knobs->isVisible());
    CHECK_FALSE(m.child<tc::app::ScriptEditor>("script")->isVisible());
    CHECK_FALSE(m.child<QToolButton>("scriptMode")->isVisible());
    CHECK_FALSE(m.child<QListWidget>("diagnostics")->isVisible());
    CHECK_FALSE(m.child<QPushButton>("saveMacro")->isVisible());
    CHECK_FALSE(m.child<QLabel>("macroErrors")->isVisible());
    CHECK(m.w.properties()->titleText(m.node).contains("Glow"));
    CHECK_FALSE(m.w.properties()->titleText(m.node).contains("Expression"));

    // A plain script again: the code shows.
    m.node->setMacro("");
    settle();
    CHECK(m.child<tc::app::ScriptEditor>("script")->isVisible());
    CHECK(m.child<QToolButton>("scriptMode")->isVisible());
    CHECK(m.child<QPushButton>("saveMacro")->isVisible());
    CHECK(m.w.properties()->titleText(m.node).contains("Expression"));
}

TEST_CASE("Macros: a broken macro", "[macro]") {
    TempDir dir;
    writeText(dir.path / "Broken.tcx", "out = nope;\n");
    UseFolders use({dir.str()});
    MacroWindow m("Broken");
    REQUIRE(m.panel);
    m.w.show();
    settle();
    auto* errors = m.child<QLabel>("macroErrors");
    REQUIRE(errors);
    CHECK(errors->isVisible());
    CHECK(errors->text().contains("nope"));
    CHECK_FALSE(errors->text().contains("out ="));
}

TEST_CASE("Macros: save as macro", "[macro]") {
    TempDir dir;
    UseFolders use({dir.str()});
    tc::app::MainWindow w;
    auto* n = dynamic_cast<tc::nodes::Expression*>(w.scene()->createNode("Expression", {}));
    REQUIRE(n);
    n->setSource("param float gain = 2.0;\nout = vec4(gain);\n");
    auto* panel = w.properties()->open(n);
    settle();
    CHECK(panel->saveAsMacro("Mine", false).isEmpty());
    CHECK(readText(dir.path / "Mine.tcx") == n->source());
    CHECK(MacroLibrary::instance().find("Mine"));
    CHECK_FALSE(panel->saveAsMacro("Mine", false).isEmpty());
    CHECK(panel->saveAsMacro("Mine", true).isEmpty());
    CHECK_FALSE(panel->saveAsMacro("a b", false).isEmpty());
    CHECK_FALSE(fs::exists(dir.path / "a b.tcx"));
    CHECK(n->macro().empty());  // the node stays a plain script
}

TEST_CASE("Macros: convert", "[macro]") {
    TempDir dir;
    writeText(dir.path / "Glow.tcx", kGlow);
    UseFolders use({dir.str()});
    MacroWindow m;
    REQUIRE(m.node);
    m.w.show();
    settle();
    m.w.history().commit();
    m.w.convertMacros({m.node});
    settle();
    CHECK(m.node->macro().empty());
    CHECK(m.node->source() == kGlow);
    CHECK(m.child<tc::app::ScriptEditor>("script")->isVisible());
    CHECK(m.w.history().undoLabel() == "Convert to Expression");
    REQUIRE(m.w.history().undo());
    settle();
    CHECK(m.node->macro() == "Glow");
    CHECK_FALSE(m.child<tc::app::ScriptEditor>("script")->isVisible());
    REQUIRE(m.w.findChild<QAction*>("convertMacros"));
}

TEST_CASE("Macros: reload", "[macro]") {
    TempDir dir;
    writeText(dir.path / "Glow.tcx", kGlow);
    UseFolders use({dir.str()});
    MacroWindow m;
    REQUIRE(m.node);
    m.node->setParam("gain", {3.0});
    settle();
    m.w.history().commit();
    const std::string v2 = "param float gain = 1.0 \"Gain\";\nout = vec4(gain * 0.5);\n";
    writeText(dir.path / "Glow.tcx", v2);
    m.w.reloadMacros();
    settle();
    CHECK(m.node->source() == v2);
    CHECK(m.node->knob("gain")->value(1.0, 0) == 3.0);
    CHECK(m.w.history().undoLabel() == "Reload macros");
    REQUIRE(m.w.history().undo());
    CHECK(m.node->source() == kGlow);
    REQUIRE(m.w.findChild<QAction*>("reloadMacros"));
}

TEST_CASE("Macros: saving over a macro of another folder says it makes a personal copy", "[macro]") {
    TempDir mine, studio;
    writeText(studio.path / "Glow.tcx", kGlow);
    writeText(mine.path / "Own.tcx", kGlow);
    UseFolders use({mine.str(), studio.str()});
    CHECK(tc::app::PropertiesPanel::macroReplaceQuestion("New").isEmpty());
    const QString own = tc::app::PropertiesPanel::macroReplaceQuestion("Own");
    CHECK(own.contains("Replace"));
    const QString other = tc::app::PropertiesPanel::macroReplaceQuestion("Glow");
    CHECK(other.contains(QString::fromStdString(studio.str())));
    CHECK(other.contains("your own copy"));
    CHECK_FALSE(other.contains("Replace it"));
}

TEST_CASE("Macros: reload reports dropped values and broken scripts", "[macro]") {
    TempDir dir;
    writeText(dir.path / "Glow.tcx", "param float gain = 1.0;\nparam float lift = 0.0;\nout = vec4(gain + lift);\n");
    UseFolders use({dir.str()});
    MacroWindow m;
    REQUIRE(m.node);
    m.node->setParam("lift", {0.25});
    writeText(dir.path / "Glow.tcx", "param float gain = 1.0;\nparam float offset = 0.0;\nout = vec4(gain + offset);\n");
    QStringList report = m.w.reloadMacros();
    REQUIRE(report.size() == 1);
    CHECK(report[0].contains("Glow1"));
    CHECK(report[0].contains("'lift'"));
    writeText(dir.path / "Glow.tcx", "out = nope;\n");
    report = m.w.reloadMacros();
    REQUIRE(report.size() == 1);
    CHECK(report[0].contains("doesn't compile"));
    // Nothing changed: nothing to report.
    CHECK(m.w.reloadMacros().isEmpty());
}
