// Benchmarks are hidden ([!benchmark]); run in Release: tc_tests "[!benchmark]"
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

#include "tc/graph/graph.h"
#include "tc/nodes/constant.h"
#include "tc/nodes/multiply.h"
#include "tc/render/evaluator.h"

TEST_CASE("Render 2K RGBA Constant -> Multiply", "[!benchmark][render]") {
    tc::graph::Graph g;
    auto& constant = g.create<tc::nodes::Constant>(tc::core::Box2i{0, 0, 2048, 1080},
                                                   std::array{0.5f, 0.5f, 0.5f, 1.0f});
    auto& mult = g.create<tc::nodes::Multiply>(1.5f);
    mult.setInput(0, &constant);

    tc::render::TileCache cache(1ull << 30);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx;
    const tc::core::Box2i full{0, 0, 2048, 1080};

    BENCHMARK("cold (cache cleared)") {
        cache.clear();
        return ev.readRegion(&mult, ctx, full).byteSize();
    };

    (void)ev.readRegion(&mult, ctx, full);
    BENCHMARK("warm (all tiles cached)") {
        return ev.readRegion(&mult, ctx, full).byteSize();
    };

    BENCHMARK("sample one pixel (warm)") {
        return ev.sample(mult, ctx, 1000, 500, "rgba.red");
    };
}
