// One kernel for a fused chain (Expression::renderFused, expr::fuse): fused Expressions merged
// into their reader's kernel must give exactly the pixels of node-by-node renders.
#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cstdint>
#include <string>
#include <vector>

#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;
using tc::render::Evaluator;
using tc::render::TileCache;

namespace {

void requireSame(const tc::image::ImageBuffer& a, const tc::image::ImageBuffer& b, const std::string& what) {
    REQUIRE(a.bounds() == b.bounds());
    REQUIRE(std::vector<std::string>(a.channels().begin(), a.channels().end()) ==
            std::vector<std::string>(b.channels().begin(), b.channels().end()));
    for (int c = 0; c < a.channelCount(); ++c)
        for (int y = a.bounds().y1; y < a.bounds().y2; ++y)
            for (int x = a.bounds().x1; x < a.bounds().x2; ++x) {
                const float u = a.at(c, x, y), v = b.at(c, x, y);
                if (std::bit_cast<std::uint32_t>(u) == std::bit_cast<std::uint32_t>(v)) continue;
                FAIL(what << ": " << a.channels()[static_cast<std::size_t>(c)] << " at " << x << "," << y << ": " << u << " vs " << v);
            }
}

Expression& script(tc::graph::Graph& g, const char* source) {
    auto& e = g.create<Expression>();
    REQUIRE(e.setSource(source).empty());
    return e;
}

struct FusedMode {
    explicit FusedMode(Expression::FusedKernels m) : old(Expression::fusedKernels()) { Expression::setFusedKernels(m); }
    ~FusedMode() { Expression::setFusedKernels(old); }
    Expression::FusedKernels old;
};

}  // namespace

TEST_CASE("Fused kernels: a chain merged into one kernel gives the node-by-node pixels", "[render][interleave][fusion]") {
    const FusedMode mode(Expression::FusedKernels::Now);
    tc::graph::Graph g;
    // A plate that isn't cheap (a loop), with layers, on a format that isn't a multiple of the tile.
    auto& plate = script(g, "param float k = 1.0; vec4 c = vec4(0.0);\n"
                            "for (int i = 0; i < 2; ++i) c += vec4(float(x) / 700.0 - 0.3, float(y) / 530.0, 0.25, 0.5) * k;\n"
                            "out = c; out.depth.Z = float(x + y); out.other.mask = float(x % 7) * 0.1;");
    plate.setFormat({0, 0, 700, 530});
    auto& g1 = script(g, "input s; param float k = 1.2; out.rgb = s(x, y).rgb * k - vec3(0.05);");
    g1.setClampBlack(true);
    auto& g2 = script(g, "input s; out.a = s(x, y).r * 1.7 - 0.2;");  // alpha clamped (default)
    auto& g3 = script(g, "input s; vec4 c = s(x, y); if (c.g > 0.5) return vec4(c.b, c.g, c.r, c.a);\n"
                         "out.motion.u = c.r - 0.5; out.r = c.r * 0.9;");
    auto& g4 = script(g, "input s; out.g = s(x, y).g + float(x) / float(width) * 0.1 + s(x, y).depth.Z * 0.0001;");
    auto& gen = script(g, "param float k = 0.5; out = vec4(float(x) * 0.001 * k, float(y) * 0.002, 0.3, 0.8);");
    gen.setFormat({0, 0, 700, 530});
    auto& over = script(g, "input a, b; out = a(x, y) * 0.5 + b(x, y) * 0.5; out.other.mask = b(x, y).a;");
    auto& tint = script(g, "input s; param vec3 t = vec3(1.0, 0.8, 1.1); out.rgb = s(x, y).rgb * t;");
    auto& prev = script(g, "input s; out.rgb = s(x, y, frame - 1).rgb * 0.5 + s(x, y).rgb * 0.5;");
    REQUIRE(g.connect(g1, 0, &plate));
    REQUIRE(g.connect(g2, 0, &g1));
    REQUIRE(g.connect(g3, 0, &g2));
    REQUIRE(g.connect(g4, 0, &g3));
    REQUIRE(g.connect(over, 0, &g4));
    REQUIRE(g.connect(tint, 0, &gen));
    REQUIRE(g.connect(over, 1, &tint));  // a fused input at slot 1, itself over a generator
    REQUIRE(g.connect(prev, 0, &over));  // reads `over` at two frames: not merged into prev

    const RenderContext ctx{5};
    const Box2i rod{0, 0, 700, 530};
    for (tc::expr::Backend backend : {tc::expr::Backend::Auto, tc::expr::Backend::Interpreter}) {
        for (Expression* e : {&plate, &g1, &g2, &g3, &g4, &gen, &over, &tint, &prev}) e->setBackend(backend);
        for (int threads : {0, 1}) {
            if (backend == tc::expr::Backend::Interpreter && threads == 1) continue;  // slow under sanitizers; the bits don't depend on threads
            TileCache cacheA(std::size_t{1} << 30), cacheB(std::size_t{1} << 30);
            Evaluator plain(cacheA, {threads, false}), fused(cacheB, {threads, true});
            (void)fused.view(&plate, ctx, rod);  // cached, as a Read's frame would be: the chain above fuses
            (void)fused.view(&plate, {4}, rod);
            const int before = Expression::fusedKernelCompiles();
            for (int i = 0; i < (backend == tc::expr::Backend::Auto ? 2 : 1); ++i) {
                g1.setParam("k", {1.2 + 0.1 * i});
                tint.setParam("t", {1.0, 0.8 + 0.1 * i, 1.1});
                for (const tc::graph::Node* n : {static_cast<const tc::graph::Node*>(&over), static_cast<const tc::graph::Node*>(&prev)}) {
                    requireSame(plain.readRegion(n, ctx, rod), fused.readRegion(n, ctx, rod), "full");
                    requireSame(plain.readRegion(n, ctx, {37, 41, 290, 517}), fused.readRegion(n, ctx, {37, 41, 290, 517}), "a region");
                    for (int step : {2, 4}) requireSame(plain.sampled(n, ctx, rod, step), fused.sampled(n, ctx, rod, step), "sampled");
                }
            }
            if (backend == tc::expr::Backend::Auto && threads == 0) CHECK(Expression::fusedKernelCompiles() > before);
        }
    }
}

TEST_CASE("Fused kernels: compiled in the background, renders go node by node meanwhile", "[render][interleave][fusion]") {
    const FusedMode mode(Expression::FusedKernels::Background);
    tc::graph::Graph g;
    auto& plate = script(g, "vec4 c = vec4(0.0); for (int i = 0; i < 2; ++i) c += vec4(float(x) * 0.01, float(y) * 0.01, 0.5, 0.5);\nout = c;");
    plate.setFormat({0, 0, 300, 200});
    auto& a = script(g, "input s; param float k = 1.0; out.rgb = s(x, y).rgb * k + vec3(0.125);");
    auto& b = script(g, "input s; param float k = 1.0; out.rgb = s(x, y).rgb * k * 0.5 + vec3(0.0625);");
    REQUIRE(g.connect(a, 0, &plate));
    REQUIRE(g.connect(b, 0, &a));
    TileCache cacheA(std::size_t{1} << 30), cacheB(std::size_t{1} << 30);
    Evaluator plain(cacheA, {0, false}), fused(cacheB);
    const RenderContext ctx{1};
    const Box2i rod{0, 0, 300, 200};
    (void)fused.view(&plate, ctx, rod);
    const int before = Expression::fusedKernelCompiles();
    requireSame(plain.readRegion(&b, ctx, rod), fused.readRegion(&b, ctx, rod), "while compiling");
    Expression::waitForFusedKernels();
    CHECK(Expression::fusedKernelCompiles() == before + 1);
    a.setParam("k", {1.5});  // knobs are uniforms: the same merged kernel
    requireSame(plain.readRegion(&b, ctx, rod), fused.readRegion(&b, ctx, rod), "merged");
    Expression::waitForFusedKernels();
    CHECK(Expression::fusedKernelCompiles() == before + 1);
}

TEST_CASE("Fused kernels: fused inputs of an interleaved node merge into its kernel", "[render][interleave][fusion]") {
    const FusedMode mode(Expression::FusedKernels::Now);
    tc::graph::Graph g;
    auto& plate = script(g, "param float k = 1.0; vec4 c = vec4(0.0);\n"
                            "for (int i = 0; i < 2; ++i) c += vec4(float(x) / 400.0 - 0.2, float(y) / 300.0, 0.25, 0.5) * k;\n"
                            "out = c; out.depth.Z = float(x - y);");
    plate.setFormat({0, 0, 410, 290});
    auto& g1 = script(g, "input s; param float k = 1.2; out.rgb = s(x, y).rgb * k - vec3(0.05);");
    g1.setClampBlack(true);
    auto& g2 = script(g, "input s; out.a = s(x, y).r * 1.7 - 0.2; out.motion.u = s(x, y).g;");
    // Loops: not cheap, so interleaved, not fused. heavy2 sits on top of another fused grade over heavy.
    auto& heavy = script(g, "input s; vec3 c = s(x, y).rgb;\nfor (int i = 0; i < 3; ++i) c = c * 0.9 + vec3(0.05) * c * c;\nout.rgb = c;");
    auto& g3 = script(g, "input s; param float k = 0.9; out.rgb = s(x, y).rgb * k; out.depth.Z = s(x, y).depth.Z * 2.0;");
    auto& heavy2 = script(g, "input s; vec4 c = s(x, y);\nfor (int i = 0; i < 2; ++i) c = c * 0.95 + vec4(0.01);\nout = c;");
    auto& g4 = script(g, "input s; out.g = s(x, y).g * 0.5 + s(x, y).motion.u * 0.1;");
    REQUIRE(g.connect(g1, 0, &plate));
    REQUIRE(g.connect(g2, 0, &g1));
    REQUIRE(g.connect(heavy, 0, &g2));
    REQUIRE(g.connect(g3, 0, &heavy));
    REQUIRE(g.connect(heavy2, 0, &g3));
    REQUIRE(g.connect(g4, 0, &heavy2));

    const RenderContext ctx{3};
    const Box2i rod{0, 0, 410, 290};
    for (tc::expr::Backend backend : {tc::expr::Backend::Auto, tc::expr::Backend::Interpreter}) {
        for (Expression* e : {&plate, &g1, &g2, &heavy, &g3, &heavy2, &g4}) e->setBackend(backend);
        for (int threads : {0, 1}) {
            if (backend == tc::expr::Backend::Interpreter && threads == 1) continue;
            TileCache cacheA(std::size_t{1} << 30), cacheB(std::size_t{1} << 30);
            Evaluator plain(cacheA, {threads, false}), fused(cacheB, {threads, true});
            (void)fused.view(&plate, ctx, rod);
            const int before = Expression::fusedKernelCompiles();
            for (int i = 0; i < 2; ++i) {
                g1.setParam("k", {1.2 + 0.1 * i});
                requireSame(plain.readRegion(&g4, ctx, rod), fused.readRegion(&g4, ctx, rod), "full");
                g1.setParam("k", {1.25 + 0.1 * i});
                requireSame(plain.readRegion(&g4, ctx, {33, 7, 300, 280}), fused.readRegion(&g4, ctx, {33, 7, 300, 280}), "a region");
                // heavy's and heavy2's tiles were cached by the interleaved renders: the same as plain ones.
                requireSame(plain.readRegion(&heavy, ctx, rod), fused.readRegion(&heavy, ctx, rod), "heavy cached");
                requireSame(plain.readRegion(&heavy2, ctx, rod), fused.readRegion(&heavy2, ctx, rod), "heavy2 cached");
            }
            // Two merged kernels (g4 has no fused input: heavy2 is interleaved): heavy2 + g3, heavy + g2 + g1.
            if (backend == tc::expr::Backend::Auto && threads == 0) CHECK(Expression::fusedKernelCompiles() >= before + 2);
        }
    }
}

TEST_CASE("Fused kernels: a reader of several frames merges a copy of its input per frame", "[render][interleave][fusion]") {
    const FusedMode mode(Expression::FusedKernels::Now);
    tc::graph::Graph g;
    auto& plate = script(g, "vec4 c = vec4(0.0);\n"
                            "for (int i = 0; i < 2; ++i) c += vec4(float(x) / 300.0 - 0.1, float(y) / 200.0, float(frame) * 0.1, 0.5);\n"
                            "out = c; out.depth.Z = float(x + frame);");
    plate.setFormat({0, 0, 310, 190});
    // Animated knob, `frame` in the code, a read of its own input at another frame and a clamp:
    // each copy must run at its own frame.
    auto& g1 = script(g, "input s; param float k = 1.0; out.rgb = s(x, y).rgb * k + vec3(float(frame) * 0.01) - s(x, y, frame - 1).bgr * 0.25;");
    g1.setParam("k", {1.0});
    g1.setParamKey("k", 1, {0.5});
    g1.setParamKey("k", 9, {2.0});
    g1.setClampBlack(true);
    auto& g2 = script(g, "input s; out.a = s(x, y).g * 1.5; out.motion.u = s(x, y).r;");
    auto& gen = script(g, "param float k = 0.5; out = vec4(float(x) * 0.001 * k, float(y + frame) * 0.002, 0.3, 0.8);");
    gen.setFormat({0, 0, 310, 190});
    gen.setParamKey("k", 2, {0.25});
    gen.setParamKey("k", 8, {1.0});
    auto& tint = script(g, "input s; out.rgb = s(x, y).rgb * vec3(1.0, 0.8, 1.1) + vec3(float(frame) * 0.003);");
    auto& reader = script(g, "input a, b;\n"
                             "out.rgb = a(x, y, frame - 1).rgb * 0.25 + a(x, y).rgb * 0.5 + a(x, y, frame + 2).rgb * 0.25 +\n"
                             "          (b(x, y, frame + 1).rgb - b(x, y, frame - 2).rgb);\n"
                             "out.motion.v = a(x, y, frame + 2).motion.u;");
    REQUIRE(g.connect(g1, 0, &plate));
    REQUIRE(g.connect(g2, 0, &g1));
    REQUIRE(g.connect(reader, 0, &g2));
    REQUIRE(g.connect(tint, 0, &gen));
    REQUIRE(g.connect(reader, 1, &tint));
    // A reader of input 0 at other frames only: its passed-through channels come from frame + 0.
    auto& late = script(g, "input s; out.rgb = s(x, y, frame - 1).rgb;");
    REQUIRE(g.connect(late, 0, &g2));

    const Box2i rod{0, 0, 310, 190};
    for (tc::expr::Backend backend : {tc::expr::Backend::Auto, tc::expr::Backend::Interpreter}) {
        for (Expression* e : {&plate, &g1, &g2, &gen, &tint, &reader, &late}) e->setBackend(backend);
        for (int threads : {0, 1}) {
            if (backend == tc::expr::Backend::Interpreter && threads == 1) continue;
            TileCache cacheA(std::size_t{1} << 30), cacheB(std::size_t{1} << 30);
            Evaluator plain(cacheA, {threads, false}), fused(cacheB, {threads, true});
            for (int f = 0; f <= 9; ++f) (void)fused.view(&plate, {double(f)}, rod);
            const int before = Expression::fusedKernelCompiles();
            for (int f : {3, 5}) {
                const RenderContext ctx{double(f)};
                for (const tc::graph::Node* n : {static_cast<const tc::graph::Node*>(&reader), static_cast<const tc::graph::Node*>(&late)}) {
                    requireSame(plain.readRegion(n, ctx, rod), fused.readRegion(n, ctx, rod), "full");
                    requireSame(plain.readRegion(n, ctx, {21, 13, 290, 170}), fused.readRegion(n, ctx, {21, 13, 290, 170}), "a region");
                    for (int step : {2, 4}) requireSame(plain.sampled(n, ctx, rod, step), fused.sampled(n, ctx, rod, step), "sampled");
                }
            }
            if (backend == tc::expr::Backend::Auto && threads == 0) CHECK(Expression::fusedKernelCompiles() >= before + 2);
        }
    }
}
