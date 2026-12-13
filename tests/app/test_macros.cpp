// Macros in the app: macro nodes from the create menu, their node items, panels without code,
// Save as macro, Convert to Expression and Reload macros.
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

#include "tc/app/node_graph_scene.h"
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
    CHECK(n->format() == tc::core::Box2i{0, 0, 1920, 1080});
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
