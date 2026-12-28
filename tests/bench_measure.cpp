// Measuring (output params): the measure block over a cached plate.
//   ./build/release-native/tests/tc_tests "[measure][!benchmark]"
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <vector>

#include "tc/graph/graph.h"
#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::nodes::Script;

TEST_CASE("Measure: cost of an output over a cached plate", "[!benchmark][measure]") {
    struct Case {
        const char* name;
        const char* source;
    };
    const Case cases[] = {
        {"count", "input p; param float t = 0.5; output int n; measure { if (min(in.r, min(in.g, in.b)) >= t) n += 1; }"},
        {"average (vec3)", "input p; param float t = 1.0; output vec3 sum; measure { sum += in.rgb * t; }"},
        {"min and max", "input p; param float t = 1.0; output float lo; output float hi;\n"
                        "measure { float v = dot(in.rgb, vec3(0.2126, 0.7152, 0.0722)) * t; lo = min(lo, v); hi = max(hi, v); }"},
    };
    for (const Box2i size : {Box2i{0, 0, 1920, 1080}, Box2i{0, 0, 3840, 2160}})
        for (int threads : {0, 1}) {
            tc::render::TileCache cache(std::size_t{2} << 30);
            tc::render::Evaluator ev(cache, {.threads = threads});
            tc::graph::Graph g;
            auto& src = g.create<Script>();
            src.setFormat(size);
            REQUIRE(src.setSource("out = vec4(float(x) / 1920.0, float(y) / 1080.0, random(x, y), 1.0);").empty());
            (void)ev.view(&src, {1}, size);
            auto best = [&](auto&& f) {
                double ms = 1e9;
                for (int i = 0; i < 10; ++i) {
                    const auto t0 = std::chrono::steady_clock::now();
                    f(i);
                    ms = std::min(ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                }
                return ms;
            };
            for (const Case& c : cases) {
                auto& m = g.create<Script>();
                REQUIRE(m.setSource(c.source).empty());
                REQUIRE(g.connect(m, 0, &src));
                const double ms = best([&](int i) {
                    m.setParam("t", {0.5 + 0.001 * i});
                    (void)ev.measure(m, {1});
                });
                std::printf("%dx%d, %2d threads, %-15s %6.2f ms\n", size.width(), size.height(), ev.threads(), c.name, ms);
            }
            if (size.width() > 1920) continue;
            // The same count without outputs: one pixel looping over the image.
            auto& loop = g.create<Script>();
            REQUIRE(loop.setSource("input p; param float t = 0.5; out = vec4(0.0); if (x == 0 && y == 0) { int n = 0;\n"
                                   "for (int j = 0; j < height; ++j) for (int i = 0; i < width; ++i) { vec3 c = p(i, j).rgb;\n"
                                   "if (min(c.r, min(c.g, c.b)) >= t) ++n; } out.r = float(n); }")
                        .empty());
            REQUIRE(g.connect(loop, 0, &src));
            const double ms = best([&](int i) {
                loop.setParam("t", {0.5 + 0.001 * i});
                (void)ev.sample(loop, {1}, 0, 0, "rgba.red");
            });
            std::printf("%dx%d, %2d threads, %-15s %6.2f ms\n", size.width(), size.height(), ev.threads(), "loop at (0, 0)", ms);
        }
}
