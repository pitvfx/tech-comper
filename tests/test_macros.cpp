// Macros: scripts in folders that become node types (scene::MacroLibrary), and macro nodes in
// scenes (the file's code wins on load, the saved copy is the fallback).
#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

#include "tc/scene/macros.h"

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
    REQUIRE(folders.size() == 3);
    CHECK(fs::path(folders[0]).filename() == "macros");
    CHECK(fs::path(folders[0]).parent_path().filename() == ".tech-comper");
    CHECK(folders[1] == "/studio/macros");
    CHECK(folders[2] == "/show/macros");
}
