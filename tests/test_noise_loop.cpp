// The noise loop example (examples/scripts/noise_loop.tcx): 4D simplex noise along a circle, so
// the animation loops seamlessly.
#include <catch2/catch_test_macros.hpp>
#include <catch2/benchmark/catch_benchmark.hpp>

#include <cmath>
#include <fstream>
#include <iterator>
#include <string>

#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;

namespace {

std::string loopErrors(const tc::expr::Diagnostics& d) {
    std::string out;
    for (const auto& i : d)
        if (i.severity == tc::expr::Diagnostic::Severity::Error) out += std::to_string(i.line) + ": " + i.message + "\n";
    return out;
}

std::string loopSource() {
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/../../examples/scripts/noise_loop.tcx");
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

}  // namespace

TEST_CASE("Noise loop: loops, moves, stays in range", "[noiseloop][expr][node]") {
    tc::graph::Graph g;
    auto& n = g.create<Expression>();
    n.setFormat(Box2i{0, 0, 64, 48});
    REQUIRE(loopErrors(n.setSource(loopSource())).empty());
    n.setParam("size", {12.0});
    n.setParam("period", {96.0});
    n.setParam("first", {1.0});
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};
    const Box2i all{0, 0, 64, 48};
    auto frame = [&](double f) { return ev.readRegion(&n, RenderContext{f}, all); };
    const auto a = frame(1.0), b = frame(97.0), c = frame(2.0), d = frame(49.0), e = frame(-95.0);
    // Channels in order red, green, blue, alpha.
    auto px = [](const tc::image::ImageBuffer& im, int c, int i) { return im.at(c, i % 64, i / 64); };
    double moved = 0.0, half = 0.0, lo = 1.0, hi = 0.0;
    for (int i = 0; i < 64 * 48; ++i) {
        // A whole loop later (and earlier) is the same frame, bit for bit.
        REQUIRE(px(a, 0, i) == px(b, 0, i));
        REQUIRE(px(a, 0, i) == px(e, 0, i));
        REQUIRE(px(a, 0, i) >= 0.0f);
        REQUIRE(px(a, 0, i) <= 1.0f);
        REQUIRE(px(a, 0, i) == px(a, 2, i));
        REQUIRE(px(a, 3, i) == 1.0f);
        moved += std::abs(px(a, 0, i) - px(c, 0, i));
        half += std::abs(px(a, 0, i) - px(d, 0, i));
        lo = std::min(lo, double(px(a, 0, i)));
        hi = std::max(hi, double(px(a, 0, i)));
    }
    moved /= 64 * 48;
    half /= 64 * 48;
    // The next frame moves a little, half a loop later much more; the frame isn't flat.
    CHECK(moved > 0.001);
    CHECK(half > 4.0 * moved);
    CHECK(hi - lo > 0.3);
    // A radius of 0 stands still.
    n.setParam("radius", {0.0});
    const auto s1 = frame(1.0), s2 = frame(7.0);
    for (int i = 0; i < 64 * 48; ++i) REQUIRE(px(s1, 0, i) == px(s2, 0, i));
    // Colours: low and high at the ends.
    n.setParam("radius", {0.6});
    n.setParam("contrast", {100.0});
    n.setParam("low", {1.0, 0.0, 0.0});
    n.setParam("high", {0.0, 0.0, 1.0});
    const auto col = frame(1.0);
    for (int i = 0; i < 64 * 48; ++i) REQUIRE(std::abs(px(col, 0, i) + px(col, 2, i) - 1.0f) < 1e-6f);
}

// A frame change at 1080p (steps 1, 2, 4; all threads and one).
TEST_CASE("Noise loop 1080p", "[noiseloop][!benchmark]") {
    for (const int threads : {0, 1}) {
        tc::graph::Graph g;
        auto& n = g.create<Expression>();
        n.setFormat(Box2i{0, 0, 1920, 1080});
        REQUIRE(loopErrors(n.setSource(loopSource())).empty());
        tc::render::TileCache cache{2048ull << 20};
        tc::render::EvaluatorOptions opt;
        opt.threads = threads;
        tc::render::Evaluator ev{cache, opt};
        const Box2i all{0, 0, 1920, 1080};
        for (const int step : {1, 2, 4}) {
            double f = 1.0;
            BENCHMARK("noise loop, step " + std::to_string(step) + (threads == 1 ? ", 1t" : ", all threads")) {
                f += 1.0;
                return step == 1 ? ev.readRegion(&n, RenderContext{f}, all) : ev.sampled(&n, RenderContext{f}, all, step);
            };
        }
    }
}
