// Knob expressions: a knob component computed from other knobs per frame (graph/knob_expr.h).
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <string>

#include "tc/graph/graph.h"
#include "tc/graph/knob_expr.h"
#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"
#include "tc/scene/history.h"
#include "tc/scene/scene_file.h"

using tc::graph::KnobExpr;
using tc::nodes::Script;

namespace {

double eval(const std::string& text, double frame = 10.0) {
    std::string error;
    const auto e = KnobExpr::parse(text, error);
    INFO(error);
    REQUIRE(e);
    const auto v = e->evaluate(frame, 0, [](const KnobExpr::Ref& r, int c, double) -> std::optional<double> {
        if (r.node == "a" && r.knob == "k") return 100.0 + (r.component >= 0 ? r.component : c);
        return std::nullopt;
    });
    REQUIRE(v);
    return *v;
}

std::string parseError(const std::string& text) {
    std::string error;
    return KnobExpr::parse(text, error) ? std::string("<ok>") : error;
}

Script& gain(tc::graph::Graph& g, const std::string& name) {
    auto& e = g.create<Script>();
    g.rename(e, name);
    e.setFormat(tc::core::Box2i{0, 0, 4, 4});
    REQUIRE(e.setSource("param float gain = 1.0;\nparam vec2 size = vec2(3.0, 5.0);\nout = vec4(gain);").empty());
    return e;
}

}  // namespace

TEST_CASE("Knob expressions: syntax, precedence, functions, references", "[knob][knobexpr]") {
    CHECK(eval("1 + 2 * 3") == 7.0);
    CHECK(eval("(1 + 2) * 3") == 9.0);
    CHECK(eval("-2 ** 2") == -4.0);      // ** above unary minus, as in the DSL
    CHECK(eval("2 ** 3 ** 2") == 512.0);  // right-associative
    CHECK(eval("-7 % 3") == 2.0);         // floored, as the DSL's mod
    CHECK(eval("frame * 0.5") == 5.0);
    CHECK(eval("frame", 3.5) == 3.5);
    CHECK(eval("max(1, 2) + clamp(5, 0, 3) + lerp(0, 10, 0.25) + abs(-1) + floor(2.7)") == 2.0 + 3.0 + 2.5 + 1.0 + 2.0);
    CHECK(std::fabs(eval("sin(pi / 2)") - 1.0) < 1e-12);
    CHECK(eval("a.k") == 100.0);    // the component being computed (0)
    CHECK(eval("a.k.y") == 101.0);
    CHECK(eval("a.k.b + a.k.3") == 102.0 + 103.0);
    CHECK(eval("1.5f + 2.0d") == 3.5);
    CHECK(parseError("1 +") == "col 4: expected a value, found the end");
    CHECK(parseError("foo(1)") == "col 1: unknown function 'foo'");
    CHECK(parseError("max(1)") == "col 1: 'max' takes 2 arguments, got 1");
    CHECK(parseError("gain") == "<ok>");  // a bare param of the node itself
    CHECK(parseError("gain.") == "col 6: expected a param's name after 'gain.'");
    CHECK(parseError("foo") == "<ok>");  // checked against the node when set (no node 'foo' param)
    CHECK(parseError("gain + 1 2") == "col 10: unexpected '2'");
    CHECK(parseError("a.k.q") == "col 6: a component is x y z w, r g b a or a number, found 'q'");
    CHECK(parseError("1 2") == "col 3: unexpected '2'");
    // Renames touch node names only (not params, components or other words).
    CHECK(KnobExpr::renameNode("grade.gain * grade2.gain + a.grade + grade . size.x", "grade", "g1") ==
          "g1.gain * grade2.gain + a.grade + g1 . size.x");
}

TEST_CASE("Knob expressions on Script nodes: renders, hashes, checks, renames, scenes, undo", "[knob][knobexpr][node]") {
    tc::graph::Graph g;
    Script& a = gain(g, "a");
    Script& b = gain(g, "b");
    tc::render::TileCache cache(16ull << 20);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{4.0};
    tc::scene::History h(g);

    CHECK(a.setParamExpression("gain", 0, "b.gain * 2 + frame") == "");
    h.commit();
    CHECK(a.knob("gain")->expression(0) == "b.gain * 2 + frame");
    CHECK(ev.sample(a, ctx, 1, 1, "rgba.red") == 6.0f);  // 1 * 2 + 4
    const auto key = ev.nodeHash(a, ctx);
    b.setParam("gain", {3.0});  // the evaluated value is hashed: a re-renders
    CHECK(ev.nodeHash(a, ctx) != key);
    CHECK(ev.sample(a, ctx, 1, 1, "rgba.red") == 10.0f);
    // A vector without a component reads the same component; with one, that one.
    CHECK(a.setParamExpression("size", -1, "b.size * 10") == "");
    CHECK(a.knob("size")->value(1.0, 1) == 50.0);
    CHECK(a.setParamExpression("size", 1, "b.size.x") == "");
    CHECK(a.knob("size")->value(1.0, 1) == 3.0);

    // Checks: nothing changes on an error.
    CHECK(a.setParamExpression("gain", 0, "nope.gain") == "no node 'nope'");
    CHECK(a.setParamExpression("gain", 0, "b.nope") == "'b' has no param 'nope' with numbers");
    CHECK(a.setParamExpression("gain", 0, "b.size.z") == "'b.size' has no component 2");
    CHECK(a.setParamExpression("gain", 0, "1 +") == "col 4: expected a value, found the end");
    CHECK(b.setParamExpression("gain", 0, "a.gain") == "this makes a cycle: 'gain' would depend on itself");
    CHECK(a.setParamExpression("gain", 0, "a.gain + 1") == "this makes a cycle: 'gain' would depend on itself");
    CHECK(a.setParamExpression("gain", 3, "1") == "'gain' has no component 3");
    CHECK(a.knob("gain")->expression(0) == "b.gain * 2 + frame");

    // Renaming b rewrites a's expressions (an undoable edit of a too).
    REQUIRE(g.rename(b, "base"));
    h.commit();
    CHECK(a.knob("gain")->expression(0) == "base.gain * 2 + frame");
    CHECK(a.knob("size")->expression(0) == "base.size * 10");
    CHECK(ev.sample(a, ctx, 1, 1, "rgba.red") == 10.0f);

    // Scenes: saved per component, loaded back, same values.
    const std::string text = tc::scene::save(g);
    CHECK(text.find("\"expr\": [\"base.gain * 2 + frame\"]") != std::string::npos);
    tc::graph::Graph g2;
    REQUIRE(tc::scene::load(text, g2).ok);
    auto* a2 = static_cast<Script*>(g2.find("a"));
    REQUIRE(a2);
    CHECK(a2->knob("gain")->value(4.0) == 10.0);
    CHECK(tc::scene::save(g2) == text);

    // Undo: the rename (both nodes), then the expression.
    REQUIRE(h.undo());
    CHECK(g.find("b"));
    CHECK(a.knob("gain")->expression(0) == "b.gain * 2 + frame");
    // A reference that no longer resolves falls back to the knob's own value.
    g.remove(b);
    CHECK(a.knob("gain")->value(4.0) == 1.0);
    CHECK(a.setParamExpression("gain", 0, "") == "");
    CHECK_FALSE(a.knob("gain")->hasExpression());
}

TEST_CASE("Knob expressions: a bare param is the node's own, and survives renames", "[knob][knobexpr][node]") {
    tc::graph::Graph g;
    Script& a = gain(g, "a");
    CHECK(a.setParamExpression("gain", 0, "size * 2") == "");  // size's component being computed: 3
    CHECK(a.knob("gain")->value(1.0) == 6.0);
    CHECK(a.setParamExpression("gain", 0, "gain + 1") == "this makes a cycle: 'gain' would depend on itself");
    CHECK(a.setParamExpression("gain", 0, "nope + 1") == "this node has no param 'nope' with numbers");
    CHECK(a.setParamExpression("gain", 0, "size.x") == "no node 'size'");  // a component goes with a node
    CHECK(a.knob("gain")->expression(0) == "size * 2");
    REQUIRE(g.rename(a, "aa"));
    CHECK(a.knob("gain")->expression(0) == "size * 2");  // no node name to rewrite
    CHECK(a.knob("gain")->value(1.0) == 6.0);
    // Saved as text, the same text loads back.
    const std::string text = tc::scene::save(g);
    CHECK(text.find("\"expr\": [\"size * 2\"]") != std::string::npos);
}

TEST_CASE("Knob expressions: colorspace and display params link to another of their kind", "[knob][knobexpr][node]") {
    tc::graph::Graph g;
    auto make = [&](const std::string& name) -> Script& {
        auto& e = g.create<Script>();
        g.rename(e, name);
        e.setFormat(tc::core::Box2i{0, 0, 4, 4});
        REQUIRE(e.setSource("param colorspace src;\nparam colorspace dst;\nparam display dv;\nparam float gain = 1.0;\nout = vec4(gain);").empty());
        return e;
    };
    Script& a = make("a");
    Script& b = make("b");
    tc::render::TileCache cache(16ull << 20);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{1.0};
    tc::scene::History h(g);

    b.knob("src")->setText("sRGB");
    CHECK(a.setParamExpression("src", -1, "b.src") == "");
    h.commit();
    CHECK(a.knob("src")->textLink() == "b.src");
    CHECK(a.knob("src")->textValue() == "sRGB");
    CHECK(a.knob("src")->text().empty());  // its own value stays
    const auto key = ev.nodeHash(a, ctx);
    b.aboutToChange();
    b.knob("src")->setText("other");
    b.notifyChanged();
    CHECK(a.knob("src")->textValue() == "other");
    CHECK(ev.nodeHash(a, ctx) != key);  // the linked value is hashed
    // A bare param is this node's; links chain.
    CHECK(a.setParamExpression("dst", -1, "src") == "");
    CHECK(a.knob("dst")->textValue() == "other");

    // Checks: nothing changes on an error.
    CHECK(a.setParamExpression("src", -1, "b.gain") == "'b.gain' isn't a colorspace param like 'src'");
    CHECK(a.setParamExpression("src", -1, "b.dv") == "'b.dv' isn't a colorspace param like 'src'");
    CHECK(a.setParamExpression("dv", -1, "b.src") == "'b.src' isn't a display param like 'dv'");
    CHECK(a.setParamExpression("src", -1, "nope.src") == "no node 'nope'");
    CHECK(a.setParamExpression("src", -1, "b.nope") == "'b' has no param 'nope'");
    CHECK(a.setParamExpression("src", -1, "b.src * 2") == "a text param links to another one by name: 'Node.param' (or 'param' on this node)");
    CHECK(b.setParamExpression("src", -1, "a.dst") == "this makes a cycle: 'src' would depend on itself");
    CHECK(a.setParamExpression("src", -1, "src") == "this makes a cycle: 'src' would depend on itself");
    CHECK(a.knob("src")->textLink() == "b.src");
    CHECK(a.setParamExpression("dv", -1, "b.dv") == "");
    b.knob("dv")->setText("sRGB\nStandard");
    CHECK(a.knob("dv")->textValue() == "sRGB\nStandard");

    // Renames follow; scenes save the link; undo restores it.
    REQUIRE(g.rename(b, "base"));
    h.commit();
    CHECK(a.knob("src")->textLink() == "base.src");
    const std::string text = tc::scene::save(g);
    CHECK(text.find("\"expr\": [\"base.src\"]") != std::string::npos);
    tc::graph::Graph g2;
    const auto loaded = tc::scene::load(text, g2);
    REQUIRE(loaded.ok);
    CHECK(loaded.warnings.empty());
    auto* a2 = static_cast<Script*>(g2.find("a"));
    REQUIRE(a2);
    CHECK(a2->knob("src")->textValue() == "other");
    CHECK(tc::scene::save(g2) == text);
    REQUIRE(h.undo());  // the rename (with the edits since the first commit)
    CHECK(a.knob("src")->textLink() == "b.src");
    CHECK(a.knob("dv")->textLink().empty());
    REQUIRE(h.undo());  // the first link
    CHECK(a.knob("src")->textLink().empty());
    // A link that no longer resolves shows the param's own value.
    CHECK(a.setParamExpression("src", -1, "b.src") == "");
    a.knob("src")->setText("mine");
    g.remove(b);
    CHECK(a.knob("src")->textValue() == "mine");
    CHECK(a.setParamExpression("src", -1, "") == "");
    CHECK_FALSE(a.knob("src")->hasExpression());
}

TEST_CASE("Knob expressions: @(f) reads a param at another frame", "[knob][knobexpr][node]") {
    std::string error;
    using tc::graph::KnobExpr;
    CHECK_FALSE(KnobExpr::parse("a.k@5", error));
    CHECK(error == "col 5: expected '(' after '@'");
    CHECK_FALSE(KnobExpr::parse("a.k@(5", error));
    const auto e = KnobExpr::parse("a.k@(a.j + 1) + b.m", error);
    REQUIRE(e);
    REQUIRE(e->refs().size() == 3);
    for (const auto& r : e->refs()) CHECK(r.choosesFrame == (r.knob == "j"));
    CHECK(KnobExpr::renameNode("a.k@(a.j) + ab.k", "a", "c") == "c.k@(c.j) + ab.k");

    tc::graph::Graph g;
    auto& a = g.create<tc::nodes::Script>();
    auto& b = g.create<tc::nodes::Script>();
    a.setSource("param vec2 k = vec2(0.0); param int j = 4; out = vec4(k.x);");
    b.setSource("param float v = 7.0; param vec2 w = vec2(0.0); param float k = 0.0; out = vec4(v);");
    g.rename(a, "a");
    g.rename(b, "b");
    for (int f : {0, 10}) {
        a.setParamKey("k", f, {double(f), 100.0 + 2.0 * f}, tc::graph::Interp::Linear);
        b.setParamKey("k", f, {3.0 * f}, tc::graph::Interp::Linear);
    }
    auto v = [&](const char* text, double frame) {
        REQUIRE(b.setParamExpression("v", 0, text) == "");
        return b.knob("v")->value(frame, 0);
    };
    CHECK(v("a.k@(5)", 9.0) == 5.0);
    CHECK(v("a.k.y@(frame - 1)", 9.0) == 116.0);
    CHECK(v("k@(frame - 1) + k", 9.0) == 24.0 + 27.0);
    CHECK(v("a.k@(a.j)", 9.0) == 4.0);
    CHECK(v("a.k@(2.6)", 9.0) == 3.0);  // whole frames
    CHECK(v("a.k@(a.k@(8) - 1)", 9.0) == 7.0);
    CHECK(v("a.k@(1 / 0)", 9.0) == 7.0);  // no such frame: its own value
    CHECK(v("a.k@(0 / 0)", 9.0) == 7.0);
    REQUIRE(b.setParamExpression("w", -1, "a.k@(5)") == "");
    CHECK(b.knob("w")->value(9.0, 1) == 110.0);
    CHECK(b.setParamExpression("v", 0, "v@(frame - 1)") == "this makes a cycle: 'v' would depend on itself");
}
