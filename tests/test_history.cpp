#include <catch2/catch_test_macros.hpp>

#include <set>
#include <string>

#include "fixtures/constant.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "tc/scene/history.h"
#include "tc/scene/scene_file.h"
#if defined(TC_HAVE_IO)
#include "tc/io/read.h"
#include "tc/io/write.h"
#endif

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;
using tc::scene::History;

namespace {

Expression& script(tc::graph::Graph& g, const std::string& src) {
    auto& e = g.create<Expression>();
    e.setFormat(Box2i{0, 0, 64, 32});
    REQUIRE(e.setSource(src).empty());
    return e;
}

std::string saved(const tc::graph::Graph& g) { return tc::scene::save(g); }

}  // namespace

TEST_CASE("Node ids: random, unique, kept through renames and scene files", "[graph][scene][undo]") {
    tc::graph::Graph g;
    std::set<std::uint64_t> ids;
    for (int i = 0; i < 50; ++i) {
        auto& e = g.create<Expression>();
        CHECK(e.id() != 0);
        ids.insert(e.id());
        CHECK(g.findById(e.id()) == &e);
    }
    CHECK(ids.size() == 50);
    auto& a = *static_cast<Expression*>(g.nodes()[0]);
    const auto id = a.id();
    REQUIRE(g.rename(a, "grade"));
    CHECK(a.id() == id);
    CHECK_FALSE(g.setId(a, 0));
    CHECK_FALSE(g.setId(a, g.nodes()[1]->id()));  // taken
    CHECK(g.setId(a, 0x1234));
    CHECK(tc::scene::idString(a.id()) == "0000000000001234");
    CHECK(tc::scene::parseId("0000000000001234") == 0x1234);
    CHECK(tc::scene::parseId("xyz") == 0);
    // Saved and loaded back.
    const std::string text = saved(g);
    CHECK(text.find("\"id\": \"0000000000001234\"") != std::string::npos);
    tc::graph::Graph h;
    REQUIRE(tc::scene::load(text, h).ok);
    REQUIRE(h.find("grade"));
    CHECK(h.find("grade")->id() == 0x1234);
    CHECK(saved(h) == text);
    // A file without ids (older scenes) loads with new ones.
    tc::graph::Graph old;
    const auto r = tc::scene::load(R"({"tech-comper": 1, "nodes": [{"type": "Expression", "name": "e", "script": "out = vec4(1.0);"}]})", old);
    REQUIRE(r.ok);
    CHECK(r.warnings.empty());
    CHECK(old.find("e")->id() != 0);
}

TEST_CASE("Undo and redo knobs, scripts, settings, names and moves; a knob undo doesn't recompile", "[scene][undo]") {
    tc::graph::Graph g;
    auto& e = script(g, "param float gain = 1.0;\nout = vec4(gain);");
    History h(g);
    CHECK_FALSE(h.canUndo());
    e.setParam("gain", {2.0});
    h.commit();
    REQUIRE(h.canUndo());
    CHECK(h.undoLabel() == "Edit " + e.name());
    const auto* program = e.program();
    REQUIRE(h.undo());
    CHECK(e.knob("gain")->value(1.0) == 1.0);
    CHECK(e.program() == program);  // the script wasn't compiled again
    CHECK(h.canRedo());
    REQUIRE(h.redo());
    CHECK(e.knob("gain")->value(1.0) == 2.0);
    // Keys.
    e.setParamKey("gain", 1.0, {0.0});
    e.setParamKey("gain", 10.0, {5.0});
    h.commit();  // one step for both (one implicit step)
    CHECK(e.knob("gain")->animated());
    REQUIRE(h.undo());
    CHECK_FALSE(e.knob("gain")->animated());
    CHECK(e.knob("gain")->value(4.0) == 2.0);
    REQUIRE(h.redo());
    CHECK(e.knob("gain")->value(10.0) == 5.0);
    // A script edit, with clamps and the format.
    const std::string before = saved(g);
    e.setSource("param float gain = 1.0;\nparam vec3 tint = vec3(1.0);\nout.rgb = tint * gain;");
    e.setClampWhite(true);
    e.setFormat(Box2i{0, 0, 10, 10});
    e.setFrameWindow(-2, 2);
    h.commit();
    REQUIRE(h.undo());
    CHECK(saved(g) == before);
    REQUIRE(h.redo());
    CHECK(e.knob("tint"));
    CHECK(e.clampWhite());
    CHECK(e.frameWindow() == std::make_pair(-2, 2));
    REQUIRE(h.undo());
    CHECK_FALSE(e.frameWindow());
    // Rename and move.
    REQUIRE(g.rename(e, "grade"));
    h.commit();
    CHECK(h.undoLabel() == "Rename grade");
    g.setPosition(e, 100, 50);
    h.commit();
    CHECK(h.undoLabel() == "Move");
    REQUIRE(h.undo());
    CHECK(g.position(e).x == 0.0);
    REQUIRE(h.undo());
    CHECK(e.name() == "Expression1");
    // A new edit clears the redo steps.
    CHECK(h.canRedo());
    e.setParam("gain", {3.0});
    h.commit();
    CHECK_FALSE(h.canRedo());
}

TEST_CASE("Undo a delete: the node comes back with its id, settings and connections both ways", "[scene][undo]") {
    tc::graph::Graph g;
    auto& src = script(g, "out = vec4(float(x) * 0.25, 0.5, 0.0, 1.0);");
    auto& grade = script(g, "input plate;\nparam float gain = 2.0;\nout = plate(x, y) * gain;");
    auto& over = script(g, "input a;\noptional input b;\nout = a(x, y) + b(x, y);");
    REQUIRE(g.connect(grade, 0, &src));
    REQUIRE(g.connect(over, 0, &grade));
    REQUIRE(g.connect(over, 1, &src));
    grade.setParam("gain", {3.0});
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    const float want = ev.sample(over, RenderContext{1.0}, 9, 3, "rgba.red");
    const std::string before = saved(g);
    const auto id = grade.id();
    History h(g);
    g.remove(grade);
    h.commit();
    CHECK(h.undoLabel() == "Delete Expression2");
    CHECK(over.input(0) == nullptr);
    REQUIRE(h.undo());
    auto* back = dynamic_cast<Expression*>(g.findById(id));
    REQUIRE(back);
    CHECK(back->name() == "Expression2");
    CHECK(back->input(0) == &src);
    CHECK(over.input(0) == back);
    CHECK(back->knob("gain")->value(1.0) == 3.0);
    // The same scene, node order aside (it was re-created last), and the same pixels.
    tc::graph::Graph a, b;
    REQUIRE(tc::scene::load(before, a).ok);
    REQUIRE(tc::scene::load(saved(g), b).ok);
    CHECK(a.size() == b.size());
    for (const tc::graph::Node* n : a.nodes()) {
        const tc::graph::Node* m = b.findById(n->id());
        REQUIRE(m);
        CHECK(tc::scene::nodeToJson(a, *n).dump(0) == tc::scene::nodeToJson(b, *m).dump(0));
    }
    CHECK(ev.sample(over, RenderContext{1.0}, 9, 3, "rgba.red") == want);
    // Redo deletes it again; undo once more brings it back once more.
    REQUIRE(h.redo());
    CHECK_FALSE(g.findById(id));
    REQUIRE(h.undo());
    CHECK(g.findById(id));
}

TEST_CASE("Undo creating and connecting; input arrays; steps around gestures", "[scene][undo]") {
    tc::graph::Graph g;
    History h(g);
    auto& a = script(g, "out = vec4(1.0);");
    auto& b = script(g, "out = vec4(2.0);");
    h.commit();
    CHECK(h.undoLabel() == "Create 2 nodes");
    auto& m = script(g, "input plates[];\nvec4 s = vec4(0.0);\nfor (int i = 0; i < plates.length; i++) s += plates[i](x, y);\nout = s;");
    h.commit();
    CHECK(h.undoLabel() == "Create " + m.name());
    REQUIRE(g.connect(m, 0, &a));
    h.commit();
    CHECK(h.undoLabel() == "Connect " + m.name());
    REQUIRE(g.connect(m, 1, &b));
    h.commit();
    CHECK(m.inputNames() == std::vector<std::string>{"plates[0]", "plates[1]", "plates[2]"});
    REQUIRE(h.undo());
    CHECK(m.inputNames() == std::vector<std::string>{"plates[0]", "plates[1]"});
    CHECK(m.input(1) == nullptr);
    REQUIRE(h.undo());
    CHECK(m.input(0) == nullptr);
    REQUIRE(h.redo());
    REQUIRE(h.redo());
    CHECK(m.input(1) == &b);
    // A gesture: many changes, one step with its label.
    h.begin("Drag gain");
    for (int i = 0; i < 20; ++i) g.setPosition(a, i, i);
    h.begin();  // nested: joins
    a.setFormat(Box2i{0, 0, 8, 8});
    h.end();
    h.commit();  // inside a gesture: no-op
    h.end();
    CHECK(h.undoLabel() == "Drag gain");
    const auto steps = h.undoCount();
    REQUIRE(h.undo());
    CHECK(g.position(a).x == 0.0);
    CHECK(a.format() == (Box2i{0, 0, 64, 32}));
    CHECK(h.undoCount() == steps - 1);
    // Undoing creation removes the nodes; redo brings them back with their connections.
    const std::string mName = m.name(), bName = b.name();
    while (h.canUndo()) REQUIRE(h.undo());
    CHECK(g.size() == 0);
    while (h.canRedo()) REQUIRE(h.redo());
    CHECK(g.size() == 3);
    auto* m2 = dynamic_cast<Expression*>(g.find(mName));
    REQUIRE(m2);
    REQUIRE(m2->input(1));
    CHECK(m2->input(1)->name() == bName);
}

TEST_CASE("History: implicit steps, depth, disabled while loading, nothing recorded for no change", "[scene][undo]") {
    tc::graph::Graph g;
    auto& e = script(g, "param float k = 0.0;\nout = vec4(k);");
    History h(g, 5);
    int opened = 0, changed = 0;
    h.setImplicitCloser([&] { ++opened; });
    h.setOnChanged([&] { ++changed; });
    e.setParam("k", {1.0});
    e.setParam("k", {2.0});
    CHECK(opened == 1);  // one implicit step for both
    h.commit();
    CHECK(changed == 1);
    CHECK(h.undoCount() == 1);
    for (int i = 0; i < 10; ++i) {
        e.setParam("k", {double(10 + i)});
        h.commit();
    }
    CHECK(h.undoCount() == 5);  // the depth
    // A change back to the same value is no step.
    e.setParam("k", {19.0});
    h.commit();
    CHECK(h.undoCount() == 5);
    // Off while loading.
    h.setEnabled(false);
    REQUIRE(tc::scene::load(R"({"tech-comper": 1, "nodes": [{"type": "Expression", "name": "x", "script": "out = vec4(1.0);"}]})", g).ok);
    h.setEnabled(true);
    h.commit();
    CHECK(h.undoCount() == 5);
    h.clear();
    CHECK_FALSE(h.canUndo());
}

#if defined(TC_HAVE_IO)
TEST_CASE("Undo Read and Write settings", "[scene][undo][io]") {
    tc::graph::Graph g;
    auto& r = g.create<tc::io::Read>("/tmp/a.####.exr");
    auto& w = g.create<tc::io::Write>();
    REQUIRE(g.connect(w, 0, &r));
    History h(g);
    r.setPath("/tmp/b.####.exr");
    w.setPath("/tmp/out.####.exr");
    w.setFrameRange(5, 9);
    w.setChannels({"rgba.red"});
    w.setHalf(true);
    h.commit();
    REQUIRE(h.undo());
    CHECK(r.path() == "/tmp/a.####.exr");
    CHECK(w.path().empty());
    CHECK(w.firstFrame() == 1);
    CHECK(w.channels().empty());
    CHECK_FALSE(w.half());
    REQUIRE(h.redo());
    CHECK(w.lastFrame() == 9);
    CHECK(w.channels() == std::vector<std::string>{"rgba.red"});
}
#endif

TEST_CASE("Copy and paste of nodes: connections inside the copy, new ids and names, placed, one undo step", "[scene][undo][clipboard]") {
    tc::graph::Graph g;
    auto& src = script(g, "out = vec4(0.25);");
    auto& grade = script(g, "input plate;\nparam float gain = 1.0;\nout = plate(x, y) * gain;");
    auto& blur = script(g, "input src;\nout = src(x, y);");
    g.rename(grade, "grade");
    g.rename(blur, "blur2");
    REQUIRE(g.connect(grade, 0, &src));
    REQUIRE(g.connect(blur, 0, &grade));
    grade.setParam("gain", {2.0});
    g.setPosition(grade, 100, 200);
    g.setPosition(blur, 100, 300);

    // grade and blur: the connection between them is kept, the one from src isn't.
    const std::string text = tc::scene::copyNodes(g, {&blur, &grade});
    CHECK(text.find("\"from\": \"grade\"") != std::string::npos);
    CHECK(text.find(src.name()) == std::string::npos);
    CHECK(text.find("\"ui\"") == std::string::npos);

    History h(g);
    h.begin("Paste");
    const tc::scene::PasteResult r = tc::scene::pasteNodes(text, g, std::make_pair(500.0, 50.0));
    h.end();
    REQUIRE(r.ok);
    CHECK(r.warnings.empty());
    REQUIRE(r.nodes.size() == 2);
    CHECK(g.size() == 5);
    auto* g2 = static_cast<Expression*>(r.nodes[0]);  // the graph's order: grade first
    auto* b2 = static_cast<Expression*>(r.nodes[1]);
    CHECK(g2->name() == "grade1");
    CHECK(b2->name() == "blur3");
    CHECK(g2->id() != grade.id());
    CHECK(b2->id() != blur.id());
    CHECK(b2->input(0) == g2);
    CHECK(g2->input(0) == nullptr);
    CHECK(g2->knob("gain")->value(1.0) == 2.0);
    // Top-left at (500, 50), the layout kept.
    CHECK(g.position(*g2).x == 500.0);
    CHECK(g.position(*g2).y == 50.0);
    CHECK(g.position(*b2).y == 150.0);
    // Pasting again: more free names.
    const tc::scene::PasteResult again = tc::scene::pasteNodes(text, g);
    REQUIRE(again.nodes.size() == 2);
    CHECK(again.nodes[0]->name() == "grade2");
    CHECK(again.nodes[1]->name() == "blur4");
    CHECK(g.position(*again.nodes[0]).x == 100.0);  // no `at`: where they were
    h.commit();

    // The labels, and one step per paste.
    CHECK(h.undoLabels() == std::vector<std::string>{"Paste", h.undoLabel()});
    REQUIRE(h.undo());
    REQUIRE(h.undo());
    CHECK(g.size() == 3);
    CHECK(h.redoLabels().front() == "Paste");
    CHECK(h.redoLabels().size() == 2);
    REQUIRE(h.redo());
    CHECK(g.size() == 5);
    CHECK(g.find("grade1"));

    // Not a scene: nothing pasted.
    CHECK_FALSE(tc::scene::pasteNodes("hello", g).ok);
    CHECK(g.size() == 5);
}

TEST_CASE("Undo the scene format: one step, labelled, restoring both ways", "[scene][undo][sceneformat]") {
    tc::graph::Graph g;
    g.setFormat(tc::core::Box2i{0, 0, 1920, 1080});
    tc::scene::History h(g);
    auto& gen = g.create<tc::nodes::Expression>();
    REQUIRE_FALSE(gen.setSource("out = vec4(1.0);").hasErrors());
    h.commit();
    const std::size_t before = h.undoCount();
    g.setFormat(tc::core::Box2i{0, 0, 3840, 2160});
    g.setFormat(tc::core::Box2i{0, 0, 2048, 1080});
    h.commit();
    REQUIRE(h.undoCount() == before + 1);
    CHECK(h.undoLabel() == "Scene format");
    REQUIRE(h.undo());
    CHECK(g.format() == tc::core::Box2i{0, 0, 1920, 1080});
    CHECK(gen.getRegionOfDefinition(tc::graph::RenderContext{1.0}) == tc::core::Box2i{0, 0, 1920, 1080});
    REQUIRE(h.redo());
    CHECK(g.format() == tc::core::Box2i{0, 0, 2048, 1080});
    // Setting it back to what it was is no step.
    g.setFormat(tc::core::Box2i{0, 0, 1, 1});
    g.setFormat(tc::core::Box2i{0, 0, 2048, 1080});
    h.commit();
    CHECK(h.undoCount() == before + 1);
}

TEST_CASE("Undo the scene's OCIO config setting", "[scene][undo][sceneocio]") {
    tc::graph::Graph g;
    tc::scene::History h(g);
    g.setOcio("ocio://default");
    h.commit();
    CHECK(h.undoLabel() == "OCIO config");
    g.setOcio("/show/c.ocio");
    h.commit();
    REQUIRE(h.undo());
    CHECK(g.ocio() == "ocio://default");
    REQUIRE(h.undo());
    CHECK(g.ocio().empty());
    REQUIRE(h.redo());
    CHECK(g.ocio() == "ocio://default");
}
