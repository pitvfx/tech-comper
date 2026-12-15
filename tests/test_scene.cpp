#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <random>
#include <string>

#include "tc/core/json.h"
#include "tc/graph/graph.h"
#include "tc/graph/knob.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "tc/scene/scene_file.h"

using tc::core::Box2i;
using tc::core::Json;

TEST_CASE("Json: values, round trips, errors", "[scene][json]") {
    Json o = Json::object();
    o.set("pi", 3.141592653589793);
    o.set("third", 1.0 / 3.0);
    o.set("tiny", 4.9406564584124654e-324);
    o.set("int", 42);
    o.set("text", "line\n\"quoted\" \\ tab\t\x01 \xc3\xa9");
    o.set("flag", true);
    o.set("none", nullptr);
    o.set("list", Json(Json::Array{1, 2.5, "x"}));
    Json nested = Json::object();
    nested.set("a", Json::array());
    o.set("nested", std::move(nested));
    o.set("int", 7);  // replaces, keeps its place
    std::string err;
    for (int indent : {0, 2}) {
        const Json back = Json::parse(o.dump(indent), err);
        REQUIRE(err.empty());
        CHECK(back.dump(indent) == o.dump(indent));
        const double third = back["third"].asNumber();
        const double want = 1.0 / 3.0;
        CHECK(std::memcmp(&third, &want, sizeof want) == 0);  // bit for bit
        CHECK(back["tiny"].asNumber() == 4.9406564584124654e-324);
        CHECK(back["text"].asString() == "line\n\"quoted\" \\ tab\t\x01 \xc3\xa9");
        CHECK(back["int"].asNumber() == 7);
        CHECK(back.asObject()[3].first == "int");
        CHECK(back["list"].asArray()[2].asString() == "x");
        CHECK(back["none"].isNull());
        CHECK(back["missing"].isNull());
    }
    CHECK(Json::parse(R"({"s": "é😀"})", err)["s"].asString() == "\xc3\xa9\xf0\x9f\x98\x80");
    CHECK(Json(std::numeric_limits<double>::infinity()).dump() == "null");
    Json::parse("{\n  \"a\": 1,\n  \"b\" 2\n}", err);
    CHECK(err == "3:7: expected ':' after a member name");
    Json::parse("[1, 2", err);
    CHECK(err == "1:6: unexpected end of the file");
    Json::parse("{} x", err);
    CHECK(err == "1:4: unexpected text after the end");
}

namespace {

std::string sceneText(tc::graph::Graph& g, const tc::scene::SceneUi& ui = {}) { return tc::scene::save(g, ui); }

}  // namespace

TEST_CASE("Scene: save and load give back the graph, the same file and the same pixels", "[scene]") {
    tc::graph::Graph g;
    auto& gen = g.create<tc::nodes::Expression>();
    gen.setFormat(Box2i{0, 0, 320, 180});
    REQUIRE(gen.setSource("param float gain = 1.0 [0, 4] \"Gain\";\nparam vec2 off;\nout = vec4(float(x) * 0.01 * gain + off.x, float(y) * 0.01 + off.y, 0.5, 1.0);").empty());
    gen.setParam("off", {0.125, -0.25});
    gen.setParamKey("gain", 1, {1.0}, tc::graph::Interp::Linear);
    gen.setParamKey("gain", 10, {2.5}, tc::graph::Interp::Smooth);
    g.rename(gen, "ramp");
    g.setPosition(gen, -40.5, 12.0);
    auto& comp = g.create<tc::nodes::Expression>();
    REQUIRE(comp.setSource("input matte, plate;\nout = plate(x, y) * matte(x, y).a;").empty());
    comp.setFrameWindow(-2, 3);
    comp.setMode(tc::nodes::Expression::Mode::Additive);
    comp.setDepthTolerance(0.05);
    comp.setClampWhite(true);
    comp.setClampAlpha(false);
    g.connect(comp, 1, &gen);  // plate; matte left open
    g.rename(comp, "comp");
    g.setPosition(comp, 0, 140);
    auto& broken = g.create<tc::nodes::Expression>();
    broken.setSource("out = gian;");
    tc::scene::SceneUi ui;
    ui.frame = 5;
    ui.viewed = "comp";

    const std::string text = sceneText(g, ui);
    tc::graph::Graph h;
    const auto r = tc::scene::load(text, h);
    REQUIRE(r.ok);
    REQUIRE(r.warnings.size() == 1);
    CHECK(r.warnings[0] == "node 3 (Expression1): the script doesn't compile (it renders black until fixed)");
    CHECK(r.ui.frame == 5);
    CHECK(r.ui.viewed == "comp");
    REQUIRE(h.size() == 3);
    auto* gen2 = dynamic_cast<tc::nodes::Expression*>(h.find("ramp"));
    auto* comp2 = dynamic_cast<tc::nodes::Expression*>(h.find("comp"));
    REQUIRE(gen2);
    REQUIRE(comp2);
    CHECK(h.find("Expression1"));
    CHECK(h.position(*gen2).x == -40.5);
    CHECK(gen2->format() == Box2i{0, 0, 320, 180});
    CHECK(gen2->knob("gain")->curve(0).keys().size() == 2);
    CHECK(gen2->knob("gain")->curve(0).keys()[1].interp == tc::graph::Interp::Smooth);
    CHECK(gen2->knob("off")->value(3.0, 1) == -0.25);
    CHECK(comp2->frameWindow() == std::make_pair(-2, 3));
    CHECK(comp2->mode() == tc::nodes::Expression::Mode::Additive);
    CHECK(comp2->depthTolerance() == 0.05);
    CHECK_FALSE(comp2->clampBlack());
    CHECK(comp2->clampWhite());
    CHECK_FALSE(comp2->clampAlpha());
    CHECK(gen2->clampAlpha());
    CHECK(comp2->input(1) == gen2);
    CHECK(comp2->input(0) == nullptr);
    CHECK(sceneText(h, ui) == text);  // saving the loaded scene gives the same file

    tc::render::TileCache c1(64ull << 20), c2(64ull << 20);
    tc::render::Evaluator e1(c1), e2(c2);
    for (double f : {1.0, 5.5, 12.0}) {
        const auto a = e1.readRegion(&gen, tc::graph::RenderContext{f}, Box2i{0, 0, 320, 180});
        const auto b = e2.readRegion(gen2, tc::graph::RenderContext{f}, Box2i{0, 0, 320, 180});
        for (int y = 0; y < 180; y += 7)
            for (int x = 0; x < 320; x += 11) REQUIRE(a.at(0, x, y) == b.at(0, x, y));
    }

    // Files: written atomically, read back.
    const auto dir = std::filesystem::temp_directory_path() / ("tc_scene_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "s.tcs").string();
    REQUIRE(tc::scene::saveFile(path, g, ui).empty());
    tc::graph::Graph k;
    CHECK(tc::scene::loadFile(path, k).ok);
    CHECK(k.size() == 3);
    CHECK(tc::scene::loadFile((dir / "none.tcs").string(), k).error == "can't read " + (dir / "none.tcs").string());
    std::filesystem::remove_all(dir);
}

TEST_CASE("Scene: Expressions saved before the clamps load with the defaults", "[scene]") {
    tc::graph::Graph g;
    const auto r = tc::scene::load(R"({"tech-comper": 1, "nodes": [{"type": "Expression", "name": "e", "script": "out = 2.0;"}]})", g);
    REQUIRE(r.ok);
    auto* e = dynamic_cast<tc::nodes::Expression*>(g.find("e"));
    REQUIRE(e);
    CHECK_FALSE(e->clampBlack());
    CHECK_FALSE(e->clampWhite());
    CHECK(e->clampAlpha());
}

TEST_CASE("Scene: a camera knob saves and loads, keys included", "[scene][camera]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param camera cam;\nout = vec4(float(cam.position.x));").empty());
    e.setParam("cam", {1, 2, 3, 4, 5, 6, 35, 36, 1});
    e.knob("cam")->setKey(10, 0, 7.0, tc::graph::Interp::Linear);
    e.knob("cam")->setKey(20, 0, 9.0, tc::graph::Interp::Linear);
    const std::string text = tc::scene::save(g);
    tc::graph::Graph h;
    const auto r = tc::scene::load(text, h);
    REQUIRE(r.ok);
    CHECK(r.warnings.empty());
    auto* f = dynamic_cast<tc::nodes::Expression*>(h.nodes().front());
    REQUIRE(f);
    CHECK(f->knob("cam")->value(15, 0) == 8.0);
    CHECK(f->knob("cam")->value(1, 6) == 35.0);
    CHECK(f->knob("cam")->value(1, 8) == 1.0);
    CHECK(tc::scene::save(h) == text);
}

TEST_CASE("Scene: key tangents (tied, broken, automatic) save, load and render the same", "[scene][knob]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param float gain = 1.0;\nout = vec4(gain);").empty());
    e.setParamKey("gain", 1, {0.0});
    e.setParamKey("gain", 10, {5.0});
    e.setParamKey("gain", 20, {1.0});
    REQUIRE(e.knob("gain")->setSlopes(10, 0, 0.75, 0.75, false));
    REQUIRE(e.knob("gain")->setSlopes(20, 0, -0.5, 2.0, true));
    const std::string text = tc::scene::save(g);
    CHECK(text.find("[10, 5, \"smooth\", 0.75]") != std::string::npos);
    CHECK(text.find("[20, 1, \"smooth\", -0.5, 2]") != std::string::npos);
    CHECK(text.find("[1, 0, \"smooth\"]") != std::string::npos);
    tc::graph::Graph h;
    const auto r = tc::scene::load(text, h);
    REQUIRE(r.ok);
    CHECK(r.warnings.empty());
    auto* f = dynamic_cast<tc::nodes::Expression*>(h.nodes().front());
    REQUIRE(f);
    const auto keys = f->knob("gain")->curve(0).keys();
    CHECK((keys[1].userSlope && !keys[1].broken && keys[1].slopeIn == 0.75 && keys[1].slopeOut == 0.75));
    CHECK((keys[2].userSlope && keys[2].broken && keys[2].slopeIn == -0.5 && keys[2].slopeOut == 2.0));
    CHECK_FALSE(keys[0].userSlope);
    for (double fr = 0.0; fr <= 21.0; fr += 0.37) CHECK(f->knob("gain")->value(fr) == e.knob("gain")->value(fr));
    CHECK(tc::scene::save(h) == text);
}

TEST_CASE("Scene: problems become warnings or errors, with their place", "[scene]") {
    tc::graph::Graph g;
    auto r = tc::scene::load("{ \"nodes\": [] ", g);
    CHECK_FALSE(r.ok);
    CHECK(r.error == "not a valid scene file: 1:15: unexpected end of the file");
    r = tc::scene::load("{\"nodes\": []}", g);
    CHECK(r.error.find("not a tech-comper scene") == 0);

    r = tc::scene::load(R"({"tech-comper": 1, "nodes": [
        {"type": "Blur", "name": "b"},
        {"type": "Expression", "name": "x", "script": "param float a;\ninput src;\nout = src(x, y) * a;",
         "params": {"a": {"value": [2]}, "gone": {"value": [1]}, "a2": 5},
         "inputs": [{"input": "nope", "from": "y"}, {"input": "src", "from": "missing"}]},
        {"type": "Expression", "name": "x", "script": "out = vec4(1.0);"},
        {"type": "Expression", "name": "y", "script": "param vec2 p;\nout = vec4(p, 0.0, 1.0);",
         "params": {"p": {"value": [1, 2, 3]}}}
    ]})", g);
    REQUIRE(r.ok);
    CHECK(g.size() == 3);
    CHECK(dynamic_cast<tc::nodes::Expression*>(g.find("x"))->knob("a")->value(0.0) == 2.0);
    const std::vector<std::string> want{
        "node 1 (b): unknown type 'Blur', skipped",
        "node 2 (x): param 'gone' isn't declared by the script, dropped",
        "node 2 (x): param 'a2' isn't declared by the script, dropped",
        "node 4 (y): param 'p' has 3 values, the script wants 2; kept the default",
        "node 3 (x): the name 'x' is taken, renamed Expression1",
        "node 2 (x): no input 'nope', its connection dropped",
        "node 2 (x): input 'src' came from 'missing', which isn't in the scene",
    };
    CHECK(r.warnings == want);
}

TEST_CASE("Scene format: generators without a format follow it; saved, loaded, pasted around", "[scene][sceneformat]") {
    tc::graph::Graph g;
    auto& gen = g.create<tc::nodes::Expression>();
    REQUIRE_FALSE(gen.setSource("out = vec4(float(width), float(height), 0.0, 1.0);").hasErrors());
    auto& own = g.create<tc::nodes::Expression>();
    REQUIRE_FALSE(own.setSource("out = vec4(float(width), float(height), 0.0, 1.0);").hasErrors());
    own.setFormat(Box2i{0, 0, 64, 32});
    auto& reader = g.create<tc::nodes::Expression>();
    REQUIRE_FALSE(reader.setSource("input src;\nout = src(x, y) * 2.0;").hasErrors());
    REQUIRE(g.connect(reader, 0, &gen));
    const tc::graph::RenderContext ctx{1.0};
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    // A new graph has none: the generator renders nothing.
    CHECK(g.format().empty());
    CHECK(gen.getRegionOfDefinition(ctx).empty());
    CHECK(gen.effectiveFormat().empty());
    g.setFormat(Box2i{0, 0, 200, 100});
    CHECK(gen.getRegionOfDefinition(ctx) == Box2i{0, 0, 200, 100});
    CHECK(gen.getFormat(ctx) == Box2i{0, 0, 200, 100});
    CHECK(reader.getFormat(ctx) == Box2i{0, 0, 200, 100});
    CHECK(own.getRegionOfDefinition(ctx) == Box2i{0, 0, 64, 32});
    CHECK(ev.sample(reader, ctx, 5, 5, "rgba.red") == 400.0f);
    // Changing it changes the key, so the cache doesn't serve the old image.
    g.setFormat(Box2i{0, 0, 300, 50});
    CHECK(ev.sample(reader, ctx, 5, 5, "rgba.red") == 600.0f);
    CHECK(ev.sample(own, ctx, 5, 5, "rgba.red") == 64.0f);

    // Saved at the top; loaded back; a node's own format stays its own.
    const std::string text = tc::scene::save(g);
    std::string err;
    CHECK(tc::core::Json::parse(text, err)["format"].dump(0) == "[0, 0, 300, 50]");
    tc::graph::Graph g2;
    const auto r = tc::scene::load(text, g2);
    REQUIRE(r.ok);
    CHECK(r.warnings.empty());
    CHECK(g2.format() == Box2i{0, 0, 300, 50});
    auto* gen2 = static_cast<tc::nodes::Expression*>(g2.find(gen.name()));
    REQUIRE(gen2);
    CHECK(gen2->format().empty());
    CHECK(gen2->getRegionOfDefinition(ctx) == Box2i{0, 0, 300, 50});
    CHECK(static_cast<tc::nodes::Expression*>(g2.find(own.name()))->format() == Box2i{0, 0, 64, 32});
    CHECK(tc::scene::save(g2) == text);

    // Files without one (older scenes) leave the graph's as it is.
    std::string old = text;
    const auto at = old.find("  \"format\"");
    old.erase(at, old.find("\"ui\"") - at);
    tc::graph::Graph g3;
    REQUIRE(tc::scene::load(old, g3).ok);
    CHECK(g3.format().empty());

    // Pasting keeps the graph's.
    tc::graph::Graph g4;
    g4.setFormat(Box2i{0, 0, 10, 10});
    REQUIRE(tc::scene::pasteNodes(text, g4, std::nullopt).nodes.size() == 3);
    CHECK(g4.format() == Box2i{0, 0, 10, 10});
    CHECK(tc::scene::copyNodes(g, {&gen}).find("\"format\"") == std::string::npos);
}

TEST_CASE("Scene OCIO config: saved, loaded, resolved from the scene's folder, undone", "[scene][sceneocio]") {
    tc::graph::Graph g;
    CHECK(g.ocio().empty());
    CHECK(tc::scene::save(g).find("\"ocio\"") == std::string::npos);
    g.setOcio("../config/show.ocio");
    const std::string text = tc::scene::save(g);
    tc::graph::Graph g2;
    REQUIRE(tc::scene::load(text, g2).ok);
    CHECK(g2.ocio() == "../config/show.ocio");
    CHECK(tc::scene::save(g2) == text);
    tc::graph::Graph g3;
    g3.setOcio("ocio://default");
    REQUIRE(tc::scene::pasteNodes(text, g3, std::nullopt).ok);
    CHECK(g3.ocio() == "ocio://default");  // pasting leaves it alone

    CHECK(tc::scene::resolveOcio("", "/shots/a/s.tcs").empty());
    CHECK(tc::scene::resolveOcio("ocio://default", "/shots/a/s.tcs") == "ocio://default");
    CHECK(tc::scene::resolveOcio("/show/c.ocio", "/shots/a/s.tcs") == "/show/c.ocio");
    CHECK(tc::scene::resolveOcio("../config/show.ocio", "/shots/a/s.tcs") == "/shots/config/show.ocio");
    CHECK(tc::scene::resolveOcio("c.ocio", "") == "c.ocio");

    std::string error;
    CHECK_FALSE(tc::scene::sceneConfig(tc::graph::Graph{}, "/x/s.tcs", error));
    CHECK(error.empty());
    CHECK_FALSE(tc::scene::sceneConfig(g, "/nowhere/s.tcs", error));
    INFO(error);
    CHECK(error.find("can't load the scene's OCIO config ../config/show.ocio (/config/show.ocio)") == 0);
#if defined(TC_HAS_COLOR)
    if (!tc::color::Config::builtinConfigs().empty()) {
        CHECK(tc::color::Config::builtinConfigs().front().first == "ocio://default");
        auto config = tc::scene::sceneConfig(g3, "", error);
        REQUIRE(config);
        CHECK(error.empty());
        CHECK(config->source() == "ocio://default");
    }
#endif
}
