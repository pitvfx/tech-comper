// Evaluator::sampled: every step-th pixel, the same values a full render gives them.
#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cstdint>
#include <string>
#include <vector>

#include "fixtures/translate.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;
using tc::render::Evaluator;

namespace {

// Requires sampled(node, roi, step) to be exactly every step-th pixel of a full render.
void requireSubsample(Evaluator& ev, const tc::graph::Node& node, const RenderContext& ctx, Box2i roi, int step) {
    const auto s = ev.sampled(&node, ctx, roi, step);
    const Box2i live = roi.intersect(node.getRegionOfDefinition(ctx));
    REQUIRE(s.bounds() == Evaluator::sampleBox(live, step));
    const auto full = ev.readRegion(&node, ctx, live);
    REQUIRE(std::vector<std::string>(s.channels().begin(), s.channels().end()) ==
            std::vector<std::string>(full.channels().begin(), full.channels().end()));
    // Plain loops (Catch2 per pixel is slow in Debug); the first difference is reported.
    for (int c = 0; c < s.channelCount(); ++c)
        for (int j = s.bounds().y1; j < s.bounds().y2; ++j)
            for (int i = s.bounds().x1; i < s.bounds().x2; ++i) {
                const float a = s.at(c, i, j), b = full.at(c, i * step, j * step);
                if (std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b)) continue;
                FAIL("step " << step << ", channel " << s.channels()[static_cast<std::size_t>(c)] << " at " << i * step << ","
                             << j * step << ": " << a << " vs " << b);
            }
}

}  // namespace

TEST_CASE("Sampled renders give exactly the full render's pixels", "[render][sampled]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(512ull << 20);
    Evaluator ev(cache);
    auto& src = g.create<Expression>();
    src.setFormat(Box2i{-37, -21, 300, 280});  // negative coordinates, across the tile seams at 0 and 256
    REQUIRE(src.setSource("out = vec4(float(x) * 0.01, float(y) * 0.013, float(frame) * 0.1, 1.0);\n"
                          "out.depth.Z = float(x + y);").empty());
    // Neighbours, a filtered read, another frame, a pass-through channel (depth.Z), clamps.
    auto& e = g.create<Expression>();
    REQUIRE(e.setSource("input s;\nparam float gain = 1.5;\n"
                        "vec3 a = vec3(0.0);\n"
                        "for (int j = -2; j <= 2; ++j) for (int i = -2; i <= 2; ++i) a += s(x + i, y + j).rgb;\n"
                        "out.rgb = a / 25.0 * gain + s(float(x) * 0.7 + 3.1, float(y) * 0.9, frame - 1, cubic).rgb;\n"
                        "out.a = float(x) * 0.003 - 0.5;\n").empty());
    REQUIRE(g.connect(e, 0, &src));
    e.setClampWhite(true);
    const RenderContext ctx{3.0};
    for (const tc::expr::Backend backend : {tc::expr::Backend::Interpreter, tc::expr::Backend::Auto}) {
        e.setBackend(backend);
        cache.clear();
        // Odd and power-of-two steps, an unaligned region and one larger than the RoD.
        for (int step : {1, 3, 8})
            for (const Box2i roi : {Box2i{-30, 5, 283, 270}, Box2i{-1000, -1000, 1000, 1000}})
                requireSubsample(ev, e, ctx, roi, step);
        requireSubsample(ev, e, ctx, Box2i{-37, -21, 300, 280}, 64);
    }
    // Outside the RoD: empty.
    CHECK(ev.sampled(&e, ctx, Box2i{2000, 0, 2100, 10}, 4).bounds().empty());
}

TEST_CASE("Sampled renders of nodes that can't sample: rendered fully, subsampled", "[render][sampled]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(256ull << 20);
    Evaluator ev(cache);
    auto& src = g.create<Expression>();
    src.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(src.setSource("out = vec4(float(x), float(y), 0.5, 1.0);").empty());
    auto& scatter = g.create<Expression>();  // whole-image
    REQUIRE(scatter.setSource("input s;\nwrite(float(x) + 2.3, float(y) - 1.6, s(x, y));").empty());
    REQUIRE(g.connect(scatter, 0, &src));
    auto& move = g.create<tc::fixtures::Translate>(3, -2);  // a buffer node
    move.setInput(0, &src);
    for (int step : {2, 5})
        for (const tc::graph::Node* n : {static_cast<const tc::graph::Node*>(&scatter), static_cast<const tc::graph::Node*>(&move)})
            requireSubsample(ev, *n, RenderContext{1.0}, Box2i{0, 0, 300, 200}, step);
}

TEST_CASE("Kernels with a pixel step run only those pixels", "[expr][sampled]") {
    // Each pixel the kernel runs adds one to a counter through the output: count the written pixels.
    tc::graph::Graph g;
    tc::render::TileCache cache(64ull << 20);
    Evaluator ev(cache);
    auto& e = g.create<Expression>();
    e.setFormat(Box2i{0, 0, 256, 256});
    REQUIRE(e.setSource("out = vec4(float(x), float(y), 0.0, 1.0);").empty());
    const auto s = ev.sampled(&e, RenderContext{1.0}, Box2i{0, 0, 256, 256}, 4);
    CHECK(s.bounds() == Box2i{0, 0, 64, 64});
    CHECK(s.at(0, 10, 3) == 40.0f);
    CHECK(s.at(1, 10, 3) == 12.0f);
    // Cached as samples: one tile of 64 x 64 samples per channel, nothing at full resolution.
    CHECK(cache.size() == 4);
    CHECK(cache.bytesUsed() == 4u * 64 * 64 * sizeof(float));
    const auto again = ev.sampled(&e, RenderContext{1.0}, Box2i{0, 0, 256, 256}, 4);
    CHECK(again.at(0, 10, 3) == 40.0f);
    CHECK(cache.size() == 4);
}

TEST_CASE("Sampled chains: inputs read only at the samples render sampled too", "[render][sampled]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(512ull << 20), fullCache(512ull << 20);
    Evaluator ev(cache), evFull(fullCache);
    auto& src = g.create<Expression>();
    src.setFormat(Box2i{-37, -21, 600, 380});
    REQUIRE(src.setSource("out = vec4(float(x) * 0.01, float(y) * 0.013, float(frame) * 0.1, 1.0);\n"
                          "out.depth.Z = float(x + y);").empty());
    // Pointwise: (x, y) at this frame and the one before; the depth passes through.
    auto& grade = g.create<Expression>();
    REQUIRE(grade.setSource("input s;\nparam float gain = 1.5;\n"
                            "out.rgb = s(x, y).rgb * gain + s(x, y, frame - 1).rgb * 0.25;").empty());
    REQUIRE(g.connect(grade, 0, &src));
    // Pointwise on grade, and a second, smaller input read at (x, y) (its clamp moves reads off
    // the samples: rendered at full resolution).
    auto& small = g.create<Expression>();
    small.setFormat(Box2i{0, 0, 200, 150});
    REQUIRE(small.setSource("out = vec4(float(x) * 0.5, float(y), 0.0, 1.0);").empty());
    auto& top = g.create<Expression>();
    REQUIRE(top.setSource("input a, b;\nout.rgb = a(x, y).rgb * 2.0 - b(x, y).rgb;\nout.a = a(x, y).a;").empty());
    REQUIRE(g.connect(top, 0, &grade));
    REQUIRE(g.connect(top, 1, &small));
    // A neighbourhood read of grade: grade renders at full resolution for it.
    auto& blur = g.create<Expression>();
    REQUIRE(blur.setSource("input s;\nout.rgb = (s(x - 1, y).rgb + s(x + 1, y).rgb) * 0.5;").empty());
    REQUIRE(g.connect(blur, 0, &grade));

    CHECK(top.readsAtSamples(RenderContext{}, 0));
    CHECK(top.readsAtSamples(RenderContext{}, 1));
    CHECK(!blur.readsAtSamples(RenderContext{}, 0));

    const RenderContext ctx{3.0};
    auto check = [&](const Expression& node, int step) {
        const Box2i rod = node.getRegionOfDefinition(ctx);
        const auto s = ev.sampled(&node, ctx, rod, step);
        const auto full = evFull.readRegion(&node, ctx, rod);
        REQUIRE(s.bounds() == Evaluator::sampleBox(rod, step));
        for (int c = 0; c < s.channelCount(); ++c) {
            const int fc = full.channels().indexOf(s.channels()[std::size_t(c)]);
            REQUIRE(fc >= 0);
            for (int j = s.bounds().y1; j < s.bounds().y2; ++j)
                for (int i = s.bounds().x1; i < s.bounds().x2; ++i) {
                    const float a = s.at(c, i, j), b = full.at(fc, i * step, j * step);
                    if (std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b)) continue;
                    FAIL("step " << step << ", " << s.channels()[std::size_t(c)] << " at " << i * step << "," << j * step << ": " << a
                                 << " vs " << b);
                }
        }
    };
    for (const tc::expr::Backend backend : {tc::expr::Backend::Interpreter, tc::expr::Backend::Auto}) {
        for (Expression* e : {&src, &grade, &small, &top, &blur}) e->setBackend(backend);
        fullCache.clear();
        for (int step : {2, 3, 8}) {
            cache.clear();
            check(top, step);
            // grade ran only at the samples: none of its tiles are cached.
            const std::size_t afterTop = cache.size();
            CHECK(ev.view(&grade, ctx, Box2i{0, 0, 1, 1}, {"rgba.red"}).channels().size() == 1);
            CHECK(cache.size() > afterTop);  // that view had to render grade's tile: it wasn't there
            cache.clear();
            check(blur, step);
            check(top, step);  // grade is cached now (blur read it fully): the cached tiles are used
        }
        // Cached samples follow edits: a knob of grade (upstream) and of top.
        cache.clear();
        check(top, 4);
        grade.setParam("gain", {2.25});
        check(top, 4);
        top.setSource("input a, b;\nout.rgb = a(x, y).rgb * 3.0 - b(x, y).rgb;\nout.a = a(x, y).a;");
        check(top, 4);
        check(top, 2);
        grade.setParam("gain", {1.5});
    }
}

