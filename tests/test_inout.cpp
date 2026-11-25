#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstring>
#include <string>

#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::RenderContext;

// `in`, `out`, any output channel, pass-through. Every script runs on both backends and the
// results must match bit for bit.
namespace {

constexpr Box2i kRod{-20, -10, 600, 300};

// rgba = (x, y, 0.25, 0.5), depth.Z = 1000 + x: distinct per pixel, with an extra layer.
class Plate final : public tc::graph::Node {
public:
    Plate() : Node(0) {}
    std::string_view typeName() const override { return "test.Plate"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return kRod; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override {
        return {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"};
    }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    void renderTile(const RenderContext&, std::span<const tc::image::ImageBuffer>, tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) {
                out.at(0, x, y) = float(x);
                out.at(1, x, y) = float(y);
                out.at(2, x, y) = 0.25f;
                out.at(3, x, y) = 0.5f;
                out.at(4, x, y) = 1000.0f + float(x);
            }
    }
};

struct Run {
    tc::image::ImageBuffer out;
    tc::image::ChannelSet channels;
};

// Renders `src` over the whole plate on both backends; requires a clean compile and equal bits.
Run render(const std::string& src) {
    tc::graph::Graph g;
    auto& plate = g.create<Plate>();
    auto& e = g.create<tc::nodes::Expression>();
    e.setInput("A", &plate);
    const auto& d = e.setSource("input A;\n" + src);
    INFO(src);
    for (const auto& m : d) INFO(m.line << ":" << m.column << " " << m.message);
    REQUIRE(d.empty());
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx{1.0};
    e.setBackend(tc::expr::Backend::Interpreter);
    auto a = ev.readRegion(&e, ctx, kRod);
    if (tc::expr::kJitAvailable) {
        tc::render::TileCache cache2(256ull << 20);
        tc::render::Evaluator ev2(cache2);
        e.setBackend(tc::expr::Backend::Jit);
        const auto b = ev2.readRegion(&e, ctx, kRod);
        REQUIRE(a.channels() == b.channels());
        for (std::size_t c = 0; c < a.channels().size(); ++c)
            for (int y = kRod.y1; y < kRod.y2; ++y)
                for (int x = kRod.x1; x < kRod.x2; ++x) {
                    const float i = a.at(int(c), x, y), j = b.at(int(c), x, y);
                    if (std::memcmp(&i, &j, sizeof i) != 0) FAIL("JIT != interpreter at " << x << "," << y << " " << a.channels()[c]);
                }
    }
    return {std::move(a), e.getChannels(ctx)};
}

float at(const Run& r, const char* channel, int x, int y) {
    const int c = r.out.channels().indexOf(channel);
    REQUIRE(c >= 0);
    return r.out.at(c, x, y);
}

std::string firstError(const std::string& src, int numInputs = 1) {
    tc::expr::HostInterface host;
    for (int i = 0; i < numInputs; ++i) host.inputs.push_back(std::string(1, char('A' + i)));
    const auto r = tc::expr::compile(src, host, {.jit = false});
    for (const auto& d : r.diagnostics)
        if (d.severity == tc::expr::Diagnostic::Severity::Error) return std::to_string(d.line) + ":" + std::to_string(d.column) + " " + d.message;
    return "";
}

}  // namespace

TEST_CASE("out: a number fills rgba; other channels pass through", "[expr][out]") {
    const Run r = render("out = 1.0;");
    CHECK(r.channels == tc::image::ChannelSet{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
    for (int x : {-20, 255, 256, 599}) {
        CHECK(at(r, "rgba.red", x, 7) == 1.0f);
        CHECK(at(r, "rgba.alpha", x, 7) == 1.0f);
        CHECK(at(r, "depth.Z", x, 7) == 1000.0f + float(x));
    }
}

TEST_CASE("out: in * a param, partial writes keep the rest, reads see the current value", "[expr][out]") {
    const Run mul = render("param float gain = 2.0;\nout = in * gain;");
    CHECK(at(mul, "rgba.red", 300, 5) == 600.0f);
    CHECK(at(mul, "rgba.alpha", 300, 5) == 1.0f);

    const Run premult = render("out.rgb = in.rgb * in.a;");
    CHECK(at(premult, "rgba.red", 300, 5) == 150.0f);
    CHECK(at(premult, "rgba.blue", 300, 5) == 0.125f);
    CHECK(at(premult, "rgba.alpha", 300, 5) == 0.5f);  // not written: A's alpha

    const Run rw = render("float before = out.g;\nout.g = 5.0;\nout.b = before + out.g;\nout.r += 1.0;\nout.a++;");
    CHECK(at(rw, "rgba.red", 300, 5) == 301.0f);
    CHECK(at(rw, "rgba.green", 300, 5) == 5.0f);
    CHECK(at(rw, "rgba.blue", 300, 5) == 10.0f);  // 5 + 5
    CHECK(at(rw, "rgba.alpha", 300, 5) == 1.0f);  // 1.5, clamped (clampAlpha is on by default)

    const Run cond = render("if (x >= 256) out.r = -1.0;\nelse return;\nout.g = 0.0;");
    CHECK(at(cond, "rgba.red", 255, 5) == 255.0f);
    CHECK(at(cond, "rgba.green", 255, 5) == 5.0f);  // returned before the write
    CHECK(at(cond, "rgba.red", 256, 5) == -1.0f);
    CHECK(at(cond, "rgba.green", 256, 5) == 0.0f);

    const Run ret = render("if (x < 0) return vec4(9.0);\nout.a = 0.0;\nreturn;");
    CHECK(at(ret, "rgba.blue", -1, 5) == 9.0f);
    CHECK(at(ret, "rgba.alpha", -1, 5) == 1.0f);  // 9, clamped
    CHECK(at(ret, "rgba.blue", 0, 5) == 0.25f);
    CHECK(at(ret, "rgba.alpha", 0, 5) == 0.0f);
}

TEST_CASE("out: any channel; new ones are added", "[expr][out]") {
    const Run z = render("out.depth.Z = in.depth.Z * 0.01;");
    CHECK(z.channels == tc::image::ChannelSet{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
    CHECK(at(z, "depth.Z", 100, 0) == 1100.0f * 0.01f);
    CHECK(at(z, "rgba.red", 100, 0) == 100.0f);

    const Run mv = render("out.motion.u = float(x) - in.r;\nout.motion.v = 1.5;\nout.r = in.depth.Z;");
    CHECK(mv.channels == tc::image::ChannelSet{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z", "motion.u", "motion.v"});
    CHECK(at(mv, "motion.u", 400, 9) == 0.0f);
    CHECK(at(mv, "motion.v", 400, 9) == 1.5f);
    CHECK(at(mv, "rgba.red", 400, 9) == 1400.0f);
    // A new channel nobody wrote yet starts at 0 (A has none).
    const Run fresh = render("out.extra.k += 2.0;");
    CHECK(at(fresh, "extra.k", 0, 0) == 2.0f);
}

TEST_CASE("Literals: f and d suffixes type a real", "[expr][out]") {
    const Run r = render("out.r = 0.1f;\nout.g = float(0.1d);\nout.b = 1.f;");
    CHECK(at(r, "rgba.red", 0, 0) == 0.1f);
    CHECK(at(r, "rgba.green", 0, 0) == 0.1f);
    CHECK(at(r, "rgba.blue", 0, 0) == 1.0f);
    CHECK(firstError("out = 0.1d;") == "1:7 assigning to 'out' needs a float, found a double; convert it with float(...)");
    INFO(firstError("double d = 1.0;\nfloat f = d * 2.0f;"));
    CHECK(firstError("double d = 1.0;\nfloat f = d * 2.0f;").find("2:13 the initial value of 'f' needs a float, found a double") == 0);  // 2.0f is a float: d * 2.0f is double
}

TEST_CASE("in/out: errors", "[expr][out]") {
    CHECK(firstError("out.xy = vec2(1.0);") == "1:5 '.xy' isn't a channel; use r, g, b, a (e.g. out.rgb), or layer and channel like out.xy.Z");
    CHECK(firstError("out.rr = vec2(1.0);") == "1:5 this writes the channel rgba.red twice");
    CHECK(firstError("float out = 1.0;") == "1:7 'out' is a built-in value; pick another name");
    CHECK(firstError("float in = 1.0;") == "1:7 'in' is a built-in value; pick another name");
    CHECK(firstError("out = in;", 0) == "1:7 'in' is the first input at (x, y), but the script declares no inputs; declare one, e.g. 'input src;'");
    CHECK(firstError("out.rgb = vec4(1.0);") == "1:11 assigning to 'out' needs a vec3, found a vec4");
    CHECK(firstError("float v = A(x, y);") == "1:11 the initial value of 'v' needs a float, found a vec4");
    CHECK(firstError("write(0.5, 0.5, vec4(1.0));\nout = 1.0;") == "2:1 this script writes pixels with write(...), so it can't also set 'out'");
}

TEST_CASE("out: a channel overwritten on every path costs no read of A", "[expr][out]") {
    tc::expr::HostInterface host{.inputs = {"A"}, .uniforms = {}};
    const auto all = tc::expr::compile("out = vec4(1.0);", host, {.jit = false});
    REQUIRE(all.ok());
    for (const auto& I : all.program->function.insts) CHECK(I.op != tc::expr::ir::Op::Sample);
    CHECK_FALSE(all.program->access[0].read);
    const auto some = tc::expr::compile("out.r = 1.0;", host, {.jit = false});
    REQUIRE(some.ok());
    CHECK(some.program->function.outputs == std::vector<std::string>{"rgba.red"});
    CHECK_FALSE(some.program->access[0].read);  // green, blue, alpha pass through, outside the kernel
}
