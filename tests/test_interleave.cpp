// Interleaving and fusion (EvaluatorOptions::interleave): inputs read only at their reader's
// pixels render strip by strip inside the reader's strips. The pixels must be exactly those of
// node-by-node renders; an edited node's inputs stay in the cache.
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

// Requires a and b to hold the same channels and bits.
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

}  // namespace

TEST_CASE("Interleaving: the same pixels as node-by-node renders", "[render][interleave]") {
    tc::graph::Graph g;
    // A plate that isn't cheap (a loop), with layers, on a format that isn't a multiple of the tile.
    auto& plate = script(g, "param float k = 1.0; vec4 c = vec4(0.0);\n"
                            "for (int i = 0; i < 2; ++i) c += vec4(float(x) / 700.0, float(y) / 530.0, 0.25, 0.5) * k;\n"
                            "out = c; out.depth.Z = float(x + y); out.other.mask = float(x % 7) * 0.1;");
    plate.setFormat({0, 0, 700, 530});
    auto& small = script(g, "out = vec4(0.5, float(x) * 0.01, float(y) * 0.01, 1.0);");
    small.setFormat({0, 0, 300, 200});
    auto& grade = script(g, "input s; param float k = 1.2; out.rgb = s(x, y).rgb * k + vec3(0.01);");
    auto& layer = script(g, "input s; out.motion.u = s(x, y).r - 0.5; out.a = s(x, y).g;");
    auto& frames = script(g, "input s; out.rgb = s(x, y, frame - 1).rgb * 0.5 + s(x, y).rgb * 0.5;");
    auto& noisy = script(g, "input s; out.g = s(x, y).g + noise(vec2(float(x), float(y)) * 0.05) * 0.1;");
    auto& blur = script(g, "input s; out.rgb = (s(x - 1, y).rgb + s(x + 1, y).rgb) * 0.5;");
    auto& merge = script(g, "input a, b; optional input m;\n"
                            "out = a(x, y) * 0.5 + b(x, y) * 0.5; if (connected(m)) out.r = m(x, y).r;");
    auto& last = script(g, "input s; param float k = 1.0; out.rgb = clamp(s(x, y).rgb * k, 0.0, 2.0);");
    REQUIRE(g.connect(grade, 0, &plate));
    REQUIRE(g.connect(layer, 0, &grade));
    REQUIRE(g.connect(frames, 0, &layer));
    REQUIRE(g.connect(noisy, 0, &frames));
    REQUIRE(g.connect(blur, 0, &noisy));
    REQUIRE(g.connect(merge, 0, &blur));
    REQUIRE(g.connect(merge, 1, &small));  // a smaller image: read with clamping, so not interleaved
    REQUIRE(g.connect(last, 0, &merge));
    auto& second = script(g, "input a, b; out = a(x, y) - b(x, y);");  // a second reader of the grade
    REQUIRE(g.connect(second, 0, &last));
    REQUIRE(g.connect(second, 1, &grade));

    const RenderContext ctx{5};
    for (int threads : {0, 1}) {
        TileCache cacheA(std::size_t{1} << 30), cacheB(std::size_t{1} << 30);
        Evaluator plain(cacheA, {threads, false}), mixed(cacheB, {threads, true});
        for (const tc::graph::Node* n : {static_cast<const tc::graph::Node*>(&second), static_cast<const tc::graph::Node*>(&last)}) {
            const Box2i rod = n->getRegionOfDefinition(ctx);
            requireSame(plain.readRegion(n, ctx, rod), mixed.readRegion(n, ctx, rod), "first render");
        }
        // Edits: the edited node keeps its input cached; the pixels stay the same.
        for (int i = 0; i < 3; ++i) {
            grade.setParam("k", {1.2 + 0.1 * i});
            last.setParam("k", {1.0 + 0.2 * i});
            const Box2i rod = second.getRegionOfDefinition(ctx);
            requireSame(plain.readRegion(&second, ctx, rod), mixed.readRegion(&second, ctx, rod), "after edits");
            requireSame(plain.readRegion(&second, ctx, {37, 41, 290, 517}), mixed.readRegion(&second, ctx, {37, 41, 290, 517}), "a region");
        }
    }
}

TEST_CASE("Interleaving: cheap inputs are fused, an edited node's input is cached", "[render][interleave]") {
    tc::graph::Graph g;
    auto& plate = script(g, "param float k = 1.0; vec4 c = vec4(0.0);\n"
                            "for (int i = 0; i < 2; ++i) c += vec4(float(x), float(y), 0.5, 0.5) * k;\nout = c;");
    plate.setFormat({0, 0, 600, 400});
    auto& a = script(g, "input s; param float k = 1.0; out.rgb = s(x, y).rgb * k;");
    auto& b = script(g, "input s; param float k = 1.0; out.rgb = s(x, y).rgb + vec3(k);");
    auto& c = script(g, "input s; param float k = 1.0; out.rgb = s(x, y).rgb * k * 0.5;");
    REQUIRE(g.connect(a, 0, &plate));
    REQUIRE(g.connect(b, 0, &a));
    REQUIRE(g.connect(c, 0, &b));
    TileCache cache(std::size_t{1} << 30);
    Evaluator ev(cache);
    const RenderContext ctx{1};
    const Box2i rod{0, 0, 600, 400};
    const tc::image::ChannelSet rgba{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
    (void)ev.view(&c, ctx, rod, rgba);
    CHECK(ev.cached(&c, ctx, rod, rgba));
    CHECK(ev.cached(&plate, ctx, rod, rgba));  // not cheap: interleaved, cached
    CHECK_FALSE(ev.cached(&a, ctx, rod, rgba));  // cheap: fused
    CHECK_FALSE(ev.cached(&b, ctx, rod, rgba));
    c.setParam("k", {2.0});
    (void)ev.view(&c, ctx, rod, rgba);
    CHECK(ev.cached(&b, ctx, rod, rgba));  // c is being edited: its input is kept
    CHECK_FALSE(ev.cached(&a, ctx, rod, rgba));
    c.setParam("k", {3.0});
    (void)ev.view(&c, ctx, rod, rgba);
    CHECK(ev.cached(&b, ctx, rod, rgba));
}
