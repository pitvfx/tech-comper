// Macros: scripts in folders that become node types (scene::MacroLibrary), and macro nodes in
// scenes (the file's code wins on load, the saved copy is the fallback).
#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/scene/history.h"
#include "tc/scene/macros.h"
#include "tc/scene/scene_file.h"

namespace fs = std::filesystem;
using tc::scene::MacroLibrary;

namespace {

// A fresh empty folder under the temp directory, removed when the object goes.
struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() / ("tc-macros-" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string str() const { return path.string(); }
};

void writeText(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

std::string readText(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

void setEnv(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    if (value.empty()) unsetenv(name);
    else setenv(name, value.c_str(), 1);
#endif
}

}  // namespace

TEST_CASE("Macros: library", "[macro]") {
    TempDir a, b;
    writeText(a.path / "Glow.tcx", "out = 1.0;");
    writeText(a.path / "bad name.tcx", "out = 0.0;");
    writeText(a.path / "notes.txt", "hello");
    writeText(b.path / "Glow.tcx", "out = 2.0;");
    writeText(b.path / "Ink.tcx", "out = 3.0;");
    MacroLibrary lib({a.str(), b.str()});

    CHECK(lib.names() == std::vector<std::string>{"Glow", "Ink"});
    REQUIRE(lib.find("Glow"));
    CHECK(*lib.find("Glow") == "out = 1.0;");  // the first folder wins
    CHECK_FALSE(lib.find("Nope"));
    CHECK(lib.pathOf("Ink").size() >= 7);
    CHECK(lib.pathOf("Ink").substr(lib.pathOf("Ink").size() - 7) == "Ink.tcx");
    CHECK(lib.pathOf("Nope").empty());

    SECTION("names") {
        CHECK(MacroLibrary::validName("Glow"));
        CHECK(MacroLibrary::validName("_x1"));
        CHECK_FALSE(MacroLibrary::validName(""));
        CHECK_FALSE(MacroLibrary::validName("../x"));
        CHECK_FALSE(MacroLibrary::validName("a b"));
        CHECK_FALSE(MacroLibrary::validName("1x"));
    }
    SECTION("save") {
        CHECK(lib.save("New", "out = 3.0;", false).empty());
        CHECK(readText(a.path / "New.tcx") == "out = 3.0;");
        REQUIRE(lib.find("New"));
        CHECK(*lib.find("New") == "out = 3.0;");
        CHECK_FALSE(lib.save("New", "out = 4.0;", false).empty());
        CHECK(*lib.find("New") == "out = 3.0;");
        CHECK(lib.save("New", "out = 4.0;", true).empty());
        CHECK(*lib.find("New") == "out = 4.0;");
        CHECK_FALSE(lib.save("../x", "out = 5.0;", false).empty());
        CHECK_FALSE(fs::exists(a.path.parent_path() / "x.tcx"));
        CHECK_FALSE(lib.save("a b", "out = 5.0;", false).empty());
    }
    SECTION("the first folder is made when saving") {
        TempDir root;
        MacroLibrary fresh({(root.path / "sub" / "macros").string()});
        CHECK(fresh.names().empty());
        CHECK(fresh.save("Made", "out = 1.0;", false).empty());
        CHECK(fs::exists(root.path / "sub" / "macros" / "Made.tcx"));
        CHECK(fresh.names() == std::vector<std::string>{"Made"});
    }
    SECTION("reload sees new files") {
        writeText(b.path / "Late.tcx", "out = 6.0;");
        CHECK_FALSE(lib.find("Late"));
        lib.reload();
        CHECK(lib.find("Late"));
    }
}

TEST_CASE("Macros: default folders", "[macro]") {
    const char* old = std::getenv("TC_MACRO_PATH");
    const std::string saved = old ? old : "";
#ifdef _WIN32
    const char sep = ';';
#else
    const char sep = ':';
#endif
    setEnv("TC_MACRO_PATH", std::string("/studio/macros") + sep + "/show/macros");
    const auto folders = MacroLibrary::defaultFolders();
    setEnv("TC_MACRO_PATH", saved);
    REQUIRE(folders.size() >= 3);
    // The bundled starter macros come last when there are any.
    if (folders.size() == 4) CHECK(folders[3] == MacroLibrary::bundledFolder());
    CHECK(fs::path(folders[0]).filename() == "macros");
    CHECK(fs::path(folders[0]).parent_path().filename() == ".tech-comper");
    CHECK(folders[1] == "/studio/macros");
    CHECK(folders[2] == "/show/macros");
}

namespace {

// Points the process's library at `folder` for a test, and back after.
struct UseFolders {
    std::vector<std::string> old;
    explicit UseFolders(std::vector<std::string> f) : old(MacroLibrary::instance().folders()) {
        MacroLibrary::instance().setFolders(std::move(f));
    }
    ~UseFolders() { MacroLibrary::instance().setFolders(old); }
};

const char* kSceneScript = "param float gain = 1.0;\nparam float lift = 0.0;\nout = vec4(gain + lift);\n";

// A one-node scene: a macro node named "glow" with gain 3 and lift 0.2.
std::string glowScene() {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    g.rename(e, "glow");
    e.setFormat(tc::core::Box2i{0, 0, 16, 16});
    e.setSource(kSceneScript);
    e.setMacro("Glow");
    e.setParam("gain", {3.0});
    e.setParam("lift", {0.2});
    return tc::scene::save(g);
}

}  // namespace

TEST_CASE("Macros: a scene saves the name and a copy", "[macro]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setSource("out = 1.0;");
    CHECK(e.macro().empty());
    CHECK(tc::scene::nodeToJson(g, e)["macro"].isNull());
    e.setMacro("Glow");
    CHECK(e.macro() == "Glow");
    const tc::core::Json j = tc::scene::nodeToJson(g, e);
    CHECK(j["macro"].asString() == "Glow");
    CHECK(j["script"].asString() == "out = 1.0;");
}

TEST_CASE("Macros: the file wins", "[macro]") {
    TempDir dir;
    writeText(dir.path / "Glow.tcx", "param float gain = 1.0;\nparam float lift = 0.0;\nout = vec4(gain * 2.0 + lift);\n");
    UseFolders use({dir.str()});
    tc::graph::Graph g;
    const auto r = tc::scene::load(glowScene(), g);
    REQUIRE(r.ok);
    CHECK(r.warnings.empty());
    auto* e = dynamic_cast<tc::nodes::Expression*>(g.find("glow"));
    REQUIRE(e);
    CHECK(e->macro() == "Glow");
    CHECK(e->source() == *MacroLibrary::instance().find("Glow"));
    CHECK(e->knob("gain")->value(1.0, 0) == 3.0);
}

TEST_CASE("Macros: the saved copy when the file is missing", "[macro]") {
    TempDir dir;
    UseFolders use({dir.str()});
    tc::graph::Graph g;
    const auto r = tc::scene::load(glowScene(), g);
    REQUIRE(r.ok);
    REQUIRE(r.warnings.size() == 1);
    CHECK(r.warnings[0].find("macro 'Glow' wasn't found") != std::string::npos);
    CHECK(r.warnings[0].find(dir.str()) != std::string::npos);
    auto* e = dynamic_cast<tc::nodes::Expression*>(g.find("glow"));
    REQUIRE(e);
    CHECK(e->macro() == "Glow");
    CHECK(e->source() == kSceneScript);
}

TEST_CASE("Macros: a renamed param", "[macro]") {
    TempDir dir;
    writeText(dir.path / "Glow.tcx", "param float gain = 1.0;\nparam float offset = 0.5;\nout = vec4(gain + offset);\n");
    UseFolders use({dir.str()});
    tc::graph::Graph g;
    const auto r = tc::scene::load(glowScene(), g);
    REQUIRE(r.ok);
    auto* e = dynamic_cast<tc::nodes::Expression*>(g.find("glow"));
    REQUIRE(e);
    CHECK(e->knob("gain")->value(1.0, 0) == 3.0);
    CHECK(e->knob("offset")->value(1.0, 0) == 0.5);
    bool named = false;
    for (const auto& w : r.warnings) named = named || w.find("'lift'") != std::string::npos;
    CHECK(named);
}

TEST_CASE("Macros: paste and undo keep the macro", "[macro]") {
    TempDir dir;
    UseFolders use({dir.str()});
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setSource("out = 1.0;");
    e.setMacro("Glow");
    const auto pasted = tc::scene::pasteNodes(tc::scene::copyNodes(g, {&e}), g);
    REQUIRE(pasted.ok);
    REQUIRE(pasted.nodes.size() == 1);
    CHECK(dynamic_cast<tc::nodes::Expression*>(pasted.nodes[0])->macro() == "Glow");

    tc::scene::History h(g);
    e.setMacro("");
    h.commit();
    CHECK(e.macro().empty());
    REQUIRE(h.undo());
    CHECK(e.macro() == "Glow");
}
