#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "tc/expr/circle.h"
#include "tc/expr/compile.h"
#include "tc/graph/curve.h"
#include "tc/graph/graph.h"
#include "tc/graph/knob.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::Curve;
using tc::graph::Interp;
using tc::graph::Knob;
using tc::graph::KnobKind;
using tc::graph::RenderContext;

// ---- Curve ---------------------------------------------------------------------------------

TEST_CASE("Curve: keys, holding outside the range, constant and linear segments", "[knob]") {
    Curve c;
    CHECK(c.value(3.0) == 0.0);  // no keys
    c.setKey(10, 2.0, Interp::Linear);
    CHECK(c.value(-100) == 2.0);
    CHECK(c.value(100) == 2.0);
    c.setKey(20, 4.0, Interp::Constant);
    c.setKey(30, 0.0);
    REQUIRE(c.keys().size() == 3);
    CHECK(c.value(9.0) == 2.0);    // before the first key: holds
    CHECK(c.value(10.0) == 2.0);   // at keys: exactly the key
    CHECK(c.value(15.0) == 3.0);   // linear
    CHECK(c.value(12.5) == 2.5);
    CHECK(c.value(20.0) == 4.0);
    CHECK(c.value(29.99) == 4.0);  // constant until the next key
    CHECK(c.value(30.0) == 0.0);
    CHECK(c.value(31.0) == 0.0);   // after the last: holds
    c.setKey(20, 5.0, Interp::Linear);  // replaces the key at 20
    CHECK(c.keys().size() == 3);
    CHECK(c.value(25.0) == 2.5);
    CHECK(c.removeKey(20));
    CHECK_FALSE(c.removeKey(20));
    CHECK(c.value(20.0) == 1.0);  // now linear 2 -> 0 over 10..30
    CHECK(c.value(std::numeric_limits<double>::quiet_NaN()) == 2.0);
}

TEST_CASE("Curve: smooth segments are cubic Hermite with monotone Catmull-Rom tangents", "[knob]") {
    Curve c;
    c.setKey(0, 0.0);
    c.setKey(10, 10.0);
    c.setKey(20, 30.0);
    // Key 10's tangent: Catmull-Rom (30 - 0) / 20 = 1.5, within 3x either side (1 and 2).
    // Segment 0..10 at t = 0.5: h00 = 0.5, h10 = 0.125, h01 = 0.5, h11 = -0.125; tangents 0 and 1.5.
    CHECK(c.value(5.0) == Catch::Approx(0.5 * 0 + 0.125 * 10 * 0 + 0.5 * 10 + -0.125 * 10 * 1.5));
    // Segment 10..20 at t = 0.25: tangents 1.5 and 0 (last key).
    const double t = 0.25, h00 = 2 * t * t * t - 3 * t * t + 1, h10 = t * t * t - 2 * t * t + t, h01 = -2 * t * t * t + 3 * t * t;
    CHECK(c.value(12.5) == Catch::Approx(h00 * 10 + h10 * 10 * 1.5 + h01 * 30));

    // Never overshoots: an extremum key is flat, and steep neighbours are limited.
    Curve e;
    e.setKey(0, 0.0);
    e.setKey(1, 1.0);
    e.setKey(2, 1.0);
    e.setKey(3, 100.0);
    e.setKey(4, 0.0);
    for (double f = 0.0; f <= 4.0; f += 0.01) {
        const double v = e.value(f);
        const int seg = std::min(3, int(f));
        const auto keys = e.keys();
        const double lo = std::min(keys[std::size_t(seg)].value, keys[std::size_t(seg) + 1].value);
        const double hi = std::max(keys[std::size_t(seg)].value, keys[std::size_t(seg) + 1].value);
        REQUIRE(v >= lo - 1e-12);
        REQUIRE(v <= hi + 1e-12);
    }
    CHECK(e.value(1.5) == 1.0);  // flat between equal keys
}

TEST_CASE("Curve: user slopes (tied or broken) replace the automatic tangent; values keep them", "[knob]") {
    Curve c;
    c.setKey(0, 0.0);
    c.setKey(10, 10.0);
    c.setKey(20, 30.0);
    const double auto5 = c.value(5.0);
    // Key 10 tied at slope 3: both segments use it.
    REQUIRE(c.setSlopes(10, 3.0, 99.0, false));
    CHECK(c.keys()[1].slopeOut == 3.0);  // tied: out follows in
    CHECK(c.slopeIn(1) == 3.0);
    CHECK(c.slopeOut(1) == 3.0);
    CHECK(c.slopeIn(0) == 0.0);  // others stay automatic
    CHECK(c.value(5.0) == 0.5 * 0 + 0.125 * 10 * 0 + 0.5 * 10 + -0.125 * 10 * 3.0);
    const double t = 0.25, h00 = 2 * t * t * t - 3 * t * t + 1, h10 = t * t * t - 2 * t * t + t, h01 = -2 * t * t * t + 3 * t * t;
    CHECK(c.value(12.5) == h00 * 10 + h10 * 10 * 3.0 + h01 * 30);
    // Broken: in for the segment before, out for the one after.
    REQUIRE(c.setSlopes(10, -1.0, 4.0, true));
    CHECK(c.value(5.0) == 0.5 * 0 + 0.125 * 10 * 0 + 0.5 * 10 + -0.125 * 10 * -1.0);
    CHECK(c.value(12.5) == h00 * 10 + h10 * 10 * 4.0 + h01 * 30);
    // Setting the key's value keeps its slopes; the first key's user slope works too.
    c.setKey(10, 12.0, Interp::Smooth);
    CHECK(c.keys()[1].userSlope);
    CHECK(c.keys()[1].slopeOut == 4.0);
    REQUIRE(c.setSlopes(0, 2.0, 2.0, false));
    CHECK(c.slopeOut(0) == 2.0);
    // Back to automatic.
    REQUIRE(c.setAutoSlopes(10));
    REQUIRE(c.setAutoSlopes(0));
    c.setKey(10, 10.0);
    CHECK(c.value(5.0) == auto5);
    CHECK_FALSE(c.setSlopes(7, 1.0, 1.0, false));  // no key there
    // Knobs refuse non-finite slopes.
    tc::graph::Knob k("gain", tc::graph::KnobKind::Real, {1.0});
    k.setKey(1.0, 0, 0.0);
    CHECK_THROWS(k.setSlopes(1.0, 0, std::nan(""), 0.0, false));
}

// ---- Knob ----------------------------------------------------------------------------------

TEST_CASE("Knob: constants, animation per component, typed reads", "[knob]") {
    Knob pos("pos", KnobKind::Real, {1.0, 2.0});
    CHECK(pos.components() == 2);
    CHECK(pos.isDefault());
    CHECK(pos.value(5.0, 1) == 2.0);
    pos.setKey(1, 0, 0.0, Interp::Linear);
    pos.setKey(11, 0, 10.0, Interp::Linear);
    CHECK(pos.animated());
    CHECK(pos.animated(0));
    CHECK_FALSE(pos.animated(1));
    CHECK_FALSE(pos.isDefault());
    double v[2];
    pos.values(6.0, v);
    CHECK(v[0] == 5.0);
    CHECK(v[1] == 2.0);
    pos.setValue(0, 3.0);  // a constant removes the animation
    CHECK_FALSE(pos.animated());
    CHECK(pos.value(6.0, 0) == 3.0);
    CHECK_THROWS_AS(pos.setValues(std::vector<double>{1.0}), std::invalid_argument);
    CHECK_THROWS_AS(pos.setKeys(1.0, std::vector<double>{1.0, 2.0, 3.0}), std::invalid_argument);
    CHECK_THROWS_AS(pos.setKey(std::numeric_limits<double>::infinity(), 0, 1.0), std::invalid_argument);
    CHECK_THROWS_AS(pos.setValue(2, 1.0), std::out_of_range);
    pos.reset();
    CHECK(pos.isDefault());

    Knob n("n", KnobKind::Int, {0.0});
    n.setKey(0, 0, 0.0, Interp::Linear);
    n.setKey(10, 0, 3.0, Interp::Linear);
    CHECK(n.value(1.0) == 0.0);  // 0.3
    CHECK(n.value(5.0) == 2.0);  // 1.5 rounds away from 0
    n.setValue(0, 1e12);
    CHECK(n.value(0.0) == 2147483647.0);  // saturates like int() in the language
    n.setValue(0, std::numeric_limits<double>::quiet_NaN());
    CHECK(n.value(0.0) == 0.0);

    Knob b("on", KnobKind::Bool, {0.0});
    b.setValue(0, 0.7);
    CHECK(b.value(0.0) == 1.0);
}

// ---- The language --------------------------------------------------------------------------

namespace {

tc::expr::CompileResult compileGather(const std::string& src, tc::expr::HostInterface host = {.inputs = {"A"}, .uniforms = {}}) {
    return tc::expr::compile(src, host, {.jit = false});
}

std::string firstError(const tc::expr::CompileResult& r) {
    for (const auto& d : r.diagnostics)
        if (d.severity == tc::expr::Diagnostic::Severity::Error)
            return std::to_string(d.line) + ":" + std::to_string(d.column) + " " + d.message;
    return "";
}

}  // namespace

TEST_CASE("Params: declarations, defaults folded to numbers", "[expr][params]") {
    using tc::expr::Scalar;
    using tc::expr::Type;
    tc::expr::HostInterface host{.inputs = {"A"}, .uniforms = {}};
    host.uniforms = {{"cam", Type::doubleType(), 3}};
    const auto r = compileGather(
        "param float gain = 2;\n"
        "param vec2 pos = vec2(1.5, -0.25);\n"
        "param int steps = -3;\n"
        "param bool flip = !true;\n"
        "param dvec4 tint = dvec4(vec3(0.5), 1.0);\n"
        "param vec3 grey = vec3(0.1);\n"
        "param mat3 m = mat3(vec3(1.0, 2.0, 3.0), vec3(4.0), vec3(0.0, 0.0, 1.0));\n"
        "param double table[4];\n"
        "param float none;\n"
        "return vec4(gain * pos.x + float(steps) + grey.x + (m * vec3(1.0)).x * float(table[2] + cam[0]) + none);\n",
        host);
    INFO(firstError(r));
    REQUIRE(firstError(r).empty());
    const auto& p = r.program->params;
    REQUIRE(p.size() == 9);
    CHECK(p[0].name == "gain");
    CHECK(p[0].type == Type::floatType());
    CHECK(p[0].defaults == std::vector<double>{2.0});
    CHECK(p[0].uniform == 1);  // after the host's one uniform
    CHECK(p[1].defaults == std::vector<double>{1.5, -0.25});
    CHECK(p[2].defaults == std::vector<double>{-3.0});
    CHECK(p[3].defaults == std::vector<double>{0.0});
    CHECK(p[4].defaults == std::vector<double>{0.5, 0.5, 0.5, 1.0});
    CHECK(p[5].defaults == std::vector<double>(3, double(0.1f)));  // float params hold float values
    CHECK(p[6].defaults == std::vector<double>{1, 2, 3, 4, 4, 4, 0, 0, 1});
    CHECK(p[7].arrayLength == 4);
    CHECK(p[7].defaults == std::vector<double>(4, 0.0));
    CHECK(p[8].defaults == std::vector<double>{0.0});
    CHECK(r.program->host.uniforms.size() == 10);
    CHECK(r.program->host.uniforms[1].param);
    CHECK_FALSE(r.program->host.uniforms[0].param);
}

TEST_CASE("Params: errors say where and why", "[expr][params]") {
    tc::expr::HostInterface host{.inputs = {"A"}, .uniforms = {}};
    host.uniforms = {{"cam", tc::expr::Type::doubleType(), 0}};
    auto err = [&](const std::string& src) { return firstError(compileGather(src, host)); };
    CHECK(err("return vec4(0.0);\nparam float g;") == "2:1 params go at the top of the script, before the code");
    CHECK(err("if (true) { param float g; }\nreturn vec4(0.0);") ==
          "1:13 params go at the top of the script, not inside a block");
    CHECK(err("param flot g;\nreturn vec4(0.0);") == "1:7 unknown type 'flot'");
    CHECK(err("param float;\nreturn vec4(0.0);") == "1:12 expected the param's name after its type, found ';'");
    CHECK(err("param float g[0];\nreturn vec4(0.0);") == "1:15 an array param has 1 to 65536 elements");
    CHECK(err("param float g[2] = 1.0;\nreturn vec4(0.0);") == "1:20 an array param has no default: its elements start at 0");
    CHECK(err("param float x;\nreturn vec4(0.0);") == "1:13 'x' is a built-in value; pick another name");
    CHECK(err("param float A;\nreturn vec4(0.0);") == "1:13 'A' is an input; pick another name");
    CHECK(err("param float cubic;\nreturn vec4(0.0);") == "1:13 'cubic' is a filter; pick another name");
    CHECK(err("param float cam;\nreturn vec4(0.0);") == "1:13 'cam' is a uniform the node provides; pick another name");
    CHECK(err("param float g;\nparam int g;\nreturn vec4(0.0);") == "2:11 'g' is already a param (line 1)");
    CHECK(err("param int g = 1.5;\nreturn vec4(0.0);") == "1:15 the default of 'g' needs an int, found a float; convert it with int(...)");
    CHECK(err("param float g = float(y);\nreturn vec4(0.0);") ==
          "1:17 the default of 'g' must be a constant: numbers, true/false, or a constructor of them like vec2(1.0, 0.5)");
    CHECK(err("param float g = 1.0;\nparam float h = g;\nreturn vec4(0.0);").find("2:17 the default of 'h' must be a constant") == 0);
    CHECK(err("param float g = 1.0;\nfloat g = 2.0;\nreturn vec4(g);") == "2:7 'g' is a param; pick another name");
    CHECK(err("param float g;\ng = 2.0;\nreturn vec4(g);").find("2:1 ") == 0);  // read-only
}

// ---- The node ------------------------------------------------------------------------------

namespace {

// rgba = (x, y, 0, 1).
class Ramp final : public tc::graph::Node {
public:
    Ramp() : Node(0) {}
    std::string_view typeName() const override { return "test.ParamRamp"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return {-30, -20, 600, 300}; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return tc::image::rgbaChannels(); }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    void renderTile(const RenderContext&, std::span<const tc::image::ImageBuffer>, tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) {
                out.at(0, x, y) = float(x);
                out.at(1, x, y) = float(y);
                out.at(2, x, y) = 0.0f;
                out.at(3, x, y) = 1.0f;
            }
    }
};

}  // namespace

TEST_CASE("Params: an animated gain renders per frame on both backends; a key edit keeps other frames' tiles", "[expr][params][node]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>();
    auto& e = g.create<tc::nodes::Expression>();
    e.setInput("A", &ramp);
    REQUIRE(e.setSource("input A;\nparam float gain = 1.0;\nparam vec2 offset;\nreturn vec4(A(x, y).r * gain + offset.y, A(x, y).g, 0.0, 1.0);").empty());
    REQUIRE(e.knobs().size() == 2);
    CHECK(e.knob("gain")->value(0.0) == 1.0);
    CHECK(e.knob("nope") == nullptr);
    CHECK_THROWS_AS(e.setParam("nope", {1.0}), std::invalid_argument);
    CHECK_THROWS_AS(e.setParam("gain", {1.0, 2.0}), std::invalid_argument);

    e.setParamKey("gain", 1, {1.0}, Interp::Linear);
    e.setParamKey("gain", 2, {3.0}, Interp::Linear);
    e.setParamKey("gain", 10, {3.0}, Interp::Linear);
    e.setParam("offset", {0.0, 0.5});

    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    for (const auto backend : {tc::expr::Backend::Interpreter, tc::expr::Backend::Auto}) {
        e.setBackend(backend);
        for (const auto& [frame, gain] : {std::pair{1.0, 1.0f}, std::pair{1.5, 2.0f}, std::pair{2.0, 3.0f}, std::pair{7.0, 3.0f}}) {
            const auto out = ev.readRegion(&e, RenderContext{frame}, Box2i{250, 0, 262, 4});  // across x = 256
            for (int x = 250; x < 262; ++x) REQUIRE(out.at(0, x, 1) == float(x) * gain + 0.5f);
        }
    }
    // Editing a key re-renders only the frames whose value changed: frame 7 keeps its tiles.
    const auto k7 = ev.nodeHash(e, RenderContext{7.0});
    const auto k15 = ev.nodeHash(e, RenderContext{1.5});
    e.setParamKey("gain", 1, {0.0}, Interp::Linear);
    CHECK(ev.nodeHash(e, RenderContext{7.0}) == k7);
    CHECK(ev.nodeHash(e, RenderContext{1.5}) != k15);
}

TEST_CASE("Params: knobs survive recompiles; untouched ones follow the default", "[expr][params][node]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>();
    auto& e = g.create<tc::nodes::Expression>();
    e.setInput("A", &ramp);
    REQUIRE(e.setSource("input A;\nparam float gain = 1.0;\nparam float lift = 0.0;\nparam int n = 2;\nreturn vec4(A(x, y).r * gain + lift);").empty());
    e.setParam("gain", {4.0});
    e.setParamKey("lift", 1.0, {0.25});

    // Edited script: gain's default changed (the set value stays), lift unchanged (its animation
    // stays), n becomes a float (a new knob), and a new param appears.
    REQUIRE(e.setSource("input A;\nparam float gain = 2.0;\nparam float lift = 0.0;\nparam float n = 5.0;\nparam float extra = 7.0;\n"
                        "return vec4(A(x, y).r * gain + lift + extra * 0.0 + n * 0.0);").empty());
    REQUIRE(e.knobs().size() == 4);
    CHECK(e.knob("gain")->value(0.0) == 4.0);
    CHECK(e.knob("lift")->animated());
    CHECK(e.knob("n")->kind() == KnobKind::Real);
    CHECK(e.knob("n")->value(0.0) == 5.0);
    CHECK(e.knob("extra")->value(0.0) == 7.0);
    // An untouched knob takes a new default.
    REQUIRE(e.setSource("input A;\nparam float gain = 2.0;\nparam float lift = 0.0;\nparam float n = 5.0;\nparam float extra = 8.0;\n"
                        "return vec4(A(x, y).r * gain + lift + extra * 0.0 + n * 0.0);").empty());
    CHECK(e.knob("extra")->value(0.0) == 8.0);

    // A broken script keeps the knobs; fixing it keeps the values.
    CHECK_FALSE(e.setSource("input A;\nparam float gain = 2.0;\nreturn vec4(A(x, y).r * gian);").empty());
    CHECK(e.knobs().size() == 4);
    REQUIRE(e.setSource("input A;\nparam float gain = 2.0;\nreturn vec4(A(x, y).r * gain);").empty());
    CHECK(e.knobs().size() == 1);
    CHECK(e.knob("gain")->value(0.0) == 4.0);

    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    CHECK(ev.sample(e, RenderContext{1.0}, 10, 3, "rgba.red") == 40.0f);
}

TEST_CASE("Params: int, bool and array params reach the kernel; host uniforms still work", "[expr][params][node]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>();
    auto& e = g.create<tc::nodes::Expression>();
    e.setInput("A", &ramp);
    e.declareUniform("hostGain", tc::expr::Type::floatType());
    e.setUniform("hostGain", {10.0});
    REQUIRE(e.setSource("input A;\nparam int dx = 1;\nparam bool neg;\nparam vec2 table[3];\n"
                        "float v = A(x + dx, y).r * hostGain + table[2].y;\nif (neg) v = -v;\nreturn vec4(v);").empty());
    e.setParam("table", {0, 0, 0, 0, 0, 0.5});
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    for (const auto backend : {tc::expr::Backend::Interpreter, tc::expr::Backend::Auto}) {
        e.setBackend(backend);
        e.setParam("neg", {0.0});
        e.setParamKey("dx", 0, {0.0}, Interp::Linear);
        e.setParamKey("dx", 10, {10.0}, Interp::Linear);
        CHECK(ev.sample(e, RenderContext{3.0}, 20, 5, "rgba.red") == 230.5f);  // (20 + 3) * 10 + 0.5
        e.setParam("neg", {1.0});
        CHECK(ev.sample(e, RenderContext{3.0}, 20, 5, "rgba.red") == -230.5f);
        e.setParam("dx", {1.0});
    }
}

TEST_CASE("Params at other frames: param@(f)", "[expr][params]") {
    auto err = [&](const std::string& src) { return firstError(compileGather(src)); };
    CHECK(err("out = vec4(gain@(frame));") == "1:12 'gain'@(...) reads a param at another frame, but 'gain' isn't a param");
    CHECK(err("param float t[3];\nout = vec4(t@(frame));") == "2:12 array params can't be read at another frame ('t' is an array)");
    CHECK(err("param float g;\nout = vec4(g@(1.5));") == "2:15 the frame in g@(...) must be an int, found float; use int(...)");
    CHECK(err("param float g;\nout = vec4(in@(frame));").find("'in'@(...) reads a param") != std::string::npos);

    // Exact offsets give the table's frames; computed ones need the frame window.
    const auto exact = compileGather("param float g;\nparam vec2 p;\nout = vec4(g@(frame - 2) + g@(frame + 3) + p@(1 + frame).x + g);");
    REQUIRE(exact.ok());
    const auto& pf = exact.program->paramFrames;
    CHECK(pf.used());
    CHECK(pf.exact);
    CHECK_FALSE(pf.computed);
    CHECK(pf.minOffset == -2);
    CHECK(pf.maxOffset == 3);
    CHECK(pf.params.size() == 2);
    const auto computed = compileGather("param float g;\nfloat s = 0.0;\nfor (int f = frame - 4; f <= frame; f++) s += g@(f);\nout = vec4(s);");
    REQUIRE(computed.ok());
    CHECK(computed.program->paramFrames.computed);
    CHECK_FALSE(computed.program->paramFrames.exact);
}

TEST_CASE("Params at other frames render per frame; computed frames use the frame window", "[expr][params][node]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>();
    auto& e = g.create<tc::nodes::Expression>();
    e.setInput("A", &ramp);
    REQUIRE(e.setSource("input A;\nparam float g;\nout = vec4(g@(frame - 1), g, g@(frame + 2), 1.0);").empty());
    for (int f = 0; f <= 20; ++f) e.setParamKey("g", f, {double(f * f)}, Interp::Linear);
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    for (const auto backend : {tc::expr::Backend::Interpreter, tc::expr::Backend::Auto}) {
        e.setBackend(backend);
        CHECK(ev.sample(e, RenderContext{5.0}, 3, 3, "rgba.red") == 16.0f);
        CHECK(ev.sample(e, RenderContext{5.0}, 3, 3, "rgba.green") == 25.0f);
        CHECK(ev.sample(e, RenderContext{5.0}, 3, 3, "rgba.blue") == 49.0f);
    }
    // A sum over computed frames: the window decides which frames are evaluated.
    const auto& d = e.setSource("input A;\nparam float g;\nfloat s = 0.0;\nfor (int f = frame - 2; f <= frame; f++) s += g@(f);\nout = vec4(s);");
    REQUIRE(d.size() == 1);
    CHECK(d[0].severity == tc::expr::Diagnostic::Severity::Warning);
    CHECK(d[0].line == 4);
    e.setFrameWindow(-2, 0);
    CHECK(e.diagnostics().empty());
    CHECK(ev.sample(e, RenderContext{5.0}, 3, 3, "rgba.red") == 9.0f + 16.0f + 25.0f);
}

TEST_CASE("Params: color, hidden and tooltip hints, in any order after the label", "[expr][params]") {
    const auto r = compileGather(
        "param vec3 tint = vec3(1.0) [0, 2] \"Tint\" color tooltip \"Multiplies the plate\";\n"
        "param vec4 bg = vec4(0.0) colour \"Background\";\n"
        "param int seed = 7 hidden tooltip \"The \\\"noise\\\" seed\";\n"
        "param dvec3 d color;\n"
        "out = vec4(tint, 1.0) + bg + vec4(float(seed) + float(d.x));");
    INFO(firstError(r));
    REQUIRE(r.ok());
    const auto& p = r.program->params;
    CHECK(p[0].color);
    CHECK(p[0].label == "Tint");
    CHECK(p[0].tooltip == "Multiplies the plate");
    CHECK_FALSE(p[0].hidden);
    CHECK(p[1].color);
    CHECK(p[1].label == "Background");
    CHECK(p[2].hidden);
    CHECK(p[2].tooltip == "The \"noise\" seed");
    CHECK(p[3].color);
    auto err = [&](const std::string& src) { return firstError(compileGather(src)); };
    CHECK(err("param float g = 1.0 color;\nout = vec4(g);").find("`color` is for vec3 / vec4 params") != std::string::npos);
    CHECK(err("param vec3 t[2] color;\nout = vec4(0.0);").find("`color` is for vec3 / vec4") != std::string::npos);
    CHECK(err("param float g = 1.0 tooltip;\nout = vec4(g);").find("`tooltip` takes its text in quotes") != std::string::npos);
    CHECK(err("param float g = 1.0 \"A\" \"B\";\nout = vec4(g);").find("already has a label") != std::string::npos);
    CHECK(err("param float g = 1.0 wobbly;\nout = vec4(g);").find("one of its hints") != std::string::npos);
    // The knobs carry them.
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param vec3 tint = vec3(1.0) color tooltip \"T\";\nparam int s hidden;\nout = vec4(tint, float(s));").empty());
    CHECK(e.knob("tint")->hints().color);
    CHECK(e.knob("tint")->hints().tooltip == "T");
    CHECK(e.knob("s")->hints().hidden);
}

TEST_CASE("Params: choice params, an int index into named options", "[expr][params]") {
    const auto r = compileGather(
        "param choice mode {\"Min\", \"Max\", \"Average\"} = \"Average\" \"Radius fit\" tooltip \"T\";\n"
        "param choice a {\"One\"};\n"
        "param choice b {\"x\", \"y\"} = 1;\n"
        "out = vec4(float(mode), float(a), float(b), 0.0);");
    INFO(firstError(r));
    REQUIRE(r.ok());
    const auto& p = r.program->params;
    CHECK(p[0].choices == std::vector<std::string>{"Min", "Max", "Average"});
    CHECK(p[0].type == tc::expr::Type::intType());
    CHECK(p[0].defaults == std::vector<double>{2.0});
    CHECK(p[0].label == "Radius fit");
    CHECK(p[0].tooltip == "T");
    CHECK(p[0].hasRange);
    CHECK(p[0].rangeHi == 2.0);
    CHECK(p[1].defaults == std::vector<double>{0.0});
    CHECK(p[2].defaults == std::vector<double>{1.0});

    auto err = [&](const std::string& src) { return firstError(compileGather(src)); };
    CHECK(err("param choice c = 1;\nout = vec4(0.0);").find("lists its options after its name") != std::string::npos);
    CHECK(err("param choice c {};\nout = vec4(0.0);").find("texts in quotes") != std::string::npos);
    CHECK(err("param choice c {\"a\", \"a\"};\nout = vec4(0.0);").find("listed twice") != std::string::npos);
    CHECK(err("param choice c {\"a\", \"b\"} = \"z\";\nout = vec4(0.0);").find("isn't one of the options") != std::string::npos);
    CHECK(err("param choice c {\"a\", \"b\"} = 2;\nout = vec4(0.0);").find("an option's index, 0 to 1") != std::string::npos);
    CHECK(err("param choice c {\"a\"} [0, 1];\nout = vec4(0.0);").find("no array length or range") != std::string::npos);
    CHECK(err("param choice c {\"a\"} color;\nout = vec4(0.0);").find("`color` is for") != std::string::npos);
    CHECK(err("float choice = 1.0;\nout = vec4(choice);").find("a type") != std::string::npos);

    // The knob: options in its hints, values clamped to an option and rounded; renders read the index.
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 4, 4});
    REQUIRE(e.setSource("param choice mode {\"Min\", \"Max\", \"Average\"} = 1;\nout = vec4(float(mode));").empty());
    const Knob* k = e.knob("mode");
    REQUIRE(k);
    CHECK(k->kind() == KnobKind::Int);
    CHECK(k->hints().typeName == "choice");
    CHECK(k->hints().choices.size() == 3);
    tc::render::TileCache cache(64 << 20);
    tc::render::Evaluator ev(cache);
    CHECK(ev.sample(e, RenderContext{1.0}, 1, 1, "rgba.red") == 1.0f);
    e.setParam("mode", {7.0});
    CHECK(k->value(1.0, 0) == 2.0);
    CHECK(ev.sample(e, RenderContext{1.0}, 1, 1, "rgba.red") == 2.0f);
    e.setParam("mode", {-3.0});
    CHECK(ev.sample(e, RenderContext{1.0}, 1, 1, "rgba.red") == 0.0f);
    e.setParam("mode", {1.4});
    CHECK(k->value(1.0, 0) == 1.0);
}

TEST_CASE("Params: circle params, a center, a radius and a rotation in turns", "[expr][params]") {
    const auto r = compileGather(
        "param circle c = circle(vec2(50, 40), vec2(20, 10), 0.25) \"Spot\";\n"
        "param circle d = circle(vec2(1.5), 3);\n"
        "param circle e;\n"
        "out = vec4(c.center, c.radius.x + c.radius.y + d.radius.y, c.rotation + e.rotation);");
    INFO(firstError(r));
    REQUIRE(r.ok());
    const auto& p = r.program->params;
    CHECK(p[0].circle);
    CHECK(p[0].label == "Spot");
    CHECK(p[0].defaults == std::vector<double>{50, 40, 20, 10, 0.25});
    CHECK(p[1].defaults == std::vector<double>{1.5, 1.5, 3, 3, 0});
    CHECK(p[2].defaults == std::vector<double>(tc::expr::kCircleDefaults.begin(), tc::expr::kCircleDefaults.end()));

    auto err = [&](const std::string& src) { return firstError(compileGather(src)); };
    CHECK(err("param circle c;\nout = vec4(c);").find("is a circle, not a value") != std::string::npos);
    CHECK(err("param circle c;\nout = vec4(c.size.x);").find("a circle has no '.size'") != std::string::npos);
    CHECK(err("param circle c = vec2(1.0);\nout = vec4(0.0);").find("circle(center, radius[, rotation])") != std::string::npos);
    CHECK(err("param circle c = circle(vec3(1.0), 2.0);\nout = vec4(0.0);").find("the center of 'c' is a vec2") != std::string::npos);
    CHECK(err("param circle c [0, 1];\nout = vec4(0.0);").find("no array length or range") != std::string::npos);
    CHECK(err("float circle = 1.0;\nout = vec4(circle);").find("a type") != std::string::npos);

    // The knob: five numbers; renders read them per frame, c@(f) too.
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 4, 4});
    REQUIRE(e.setSource("param circle c;\nout = vec4(c.center, c.radius.y, c.rotation) - vec4(c@(frame - 1).center, 0.0, 0.0);").empty());
    const Knob* k = e.knob("c");
    REQUIRE(k);
    CHECK(k->kind() == KnobKind::Real);
    CHECK(k->components() == tc::expr::kCircleComponents);
    CHECK(k->hints().typeName == "circle");
    e.setParamKey("c", 1.0, {10, 20, 30, 40, 0.5}, tc::graph::Interp::Linear);
    e.setParamKey("c", 2.0, {13, 24, 31, 41, 0.75}, tc::graph::Interp::Linear);
    tc::render::TileCache cache(64 << 20);
    tc::render::Evaluator ev(cache);
    CHECK(ev.sample(e, RenderContext{2.0}, 1, 1, "rgba.red") == 3.0f);
    CHECK(ev.sample(e, RenderContext{2.0}, 1, 1, "rgba.green") == 4.0f);
    CHECK(ev.sample(e, RenderContext{2.0}, 1, 1, "rgba.blue") == 41.0f);
    CHECK(ev.sample(e, RenderContext{2.0}, 1, 1, "rgba.alpha") == 0.75f);
    CHECK(ev.sample(e, RenderContext{1.0}, 1, 1, "rgba.blue") == 40.0f);
}

TEST_CASE("Params: UI hints (range, label) reach the knobs", "[expr][params]") {
    const auto r = compileGather(
        "param float gain = 1.0 [0, 4] \"Gain\";\n"
        "param vec3 tint = vec3(1.0) [-1.5, 2.5f];\n"
        "param int steps [1, 64] \"Steps \\\"n\\\"\";\n"
        "param float t[3];\n"
        "param bool flip \"Flip it\";\n"
        "out = vec4(gain + float(steps) + t[0]) * vec4(tint, 1.0);");
    INFO(firstError(r));
    REQUIRE(r.ok());
    const auto& p = r.program->params;
    CHECK(p[0].hasRange);
    CHECK(p[0].rangeLo == 0.0);
    CHECK(p[0].rangeHi == 4.0);
    CHECK(p[0].label == "Gain");
    CHECK(p[1].rangeLo == -1.5);
    CHECK(p[1].rangeHi == 2.5);
    CHECK(p[2].hasRange);  // a range without a default
    CHECK(p[2].defaults == std::vector<double>{0.0});
    CHECK(p[2].label == "Steps \"n\"");
    CHECK(p[3].arrayLength == 3);  // name[N] is still an array
    CHECK_FALSE(p[3].hasRange);
    CHECK(p[4].label == "Flip it");

    auto err = [&](const std::string& src) { return firstError(compileGather(src)); };
    CHECK(err("param float g [4, 0];\nout = vec4(g);") == "1:15 a range goes from low to high, like [0, 4]");
    CHECK(err("param bool b [0, 1];\nout = vec4(0.0);") == "1:14 a bool param has no range");
    CHECK(err("param float g [0, x];\nout = vec4(g);") == "1:19 a range takes numbers, like [0, 4], found 'x'");
    CHECK(err("param float g = 1.0 \"open;\nout = vec4(g);") == "1:21 this string isn't closed with '\"' on its line");

    // The node's knobs carry them.
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param vec3 tint = vec3(1.0) [0, 2] \"Tint\";\nout = vec4(tint, 1.0);").empty());
    const auto& h = e.knob("tint")->hints();
    CHECK(h.hasRange);
    CHECK(h.rangeHi == 2.0);
    CHECK(h.label == "Tint");
    CHECK(h.typeName == "vec3");
    CHECK(h.rows == 3);
    CHECK(h.cols == 1);
}

TEST_CASE("Params: a param array passed to a user function's array parameter", "[expr][params][functions]") {
    const auto r = compileGather(
        "param float t[4] \"Taps\";\n"
        "float first(float v[4]) { return v[0] + v[3]; }\n"
        "out = vec4(first(t));");
    INFO(firstError(r));
    REQUIRE(r.ok());
    REQUIRE(r.program->params.size() == 1);
    CHECK(r.program->params[0].arrayLength == 4);
    CHECK(r.program->functions[0].second == "float first(float v[4])");
}
