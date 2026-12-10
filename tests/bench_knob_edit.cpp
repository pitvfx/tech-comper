// Re-rendering after a knob edit: the interactive loop (the app's viewer does this per edit).
//   ./build/release-native/tests/tc_tests "Expression 1080p re-render*"
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <vector>

#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;

TEST_CASE("Expression 1080p re-render after a knob edit", "[!benchmark][expr]") {
    const Box2i hd{0, 0, 1920, 1080};
    const char* scripts[] = {
        "input s; param float gain = 1.0; out.rgb = s(x, y).rgb * gain;",
        "input s; param float gain = 1.0; out = s(x, y) * gain;",
        "param float gain = 1.0; out = vec4(gain);",
        "input s; param float gain = 1.0; vec3 a = vec3(0.0);\n"
        "for (int j = -4; j <= 4; ++j) for (int i = -4; i <= 4; ++i) a += s(x + i, y + j).rgb;\n"
        "out.rgb = a / 81.0 * gain;",
        "input s; param float gain = 1.0; out.rgb = (s(x - 1, y).rgb + s(x, y).rgb + s(x + 1, y).rgb) * gain;",
        "input s; param float gain = 1.0; vec3 a = vec3(0.0);\n"
        "for (int i = -1; i <= 1; ++i) a += s(x + i, y).rgb;\nout.rgb = a * gain;",
        "input s; param float gain = 1.0; vec3 a = vec3(0.0);\n"
        "for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) a += s(x + i, y + j).rgb;\nout.rgb = a * gain;",
    };
    for (int threads : {0, 1}) {
        tc::render::TileCache cache(std::size_t{2} << 30);
        tc::render::Evaluator ev(cache, {threads});
        tc::graph::Graph g;
        // The input: rgba + depth.Z, cached before timing (as a Read's frame would be).
        auto& src = g.create<tc::nodes::Expression>();
        src.setFormat(hd);
        REQUIRE(src.setSource("out = vec4(float(x), float(y), 0.5, 1.0); out.depth.Z = 3.0;").empty());
        (void)ev.view(&src, {1}, hd);
        // The rgba gain again with each clamp setting (none, alpha = the default, all three).
        struct Case {
            const char* script;
            int clamps;  // 0 none, 1 alpha, 2 black + white + alpha
        };
        std::vector<Case> cases;
        for (const char* s : scripts) cases.push_back({s, 1});
        cases.push_back({scripts[1], 0});
        cases.push_back({scripts[1], 2});
        for (const auto& [s, clamps] : cases) {
            auto& e = g.create<tc::nodes::Expression>();
            e.setFormat(hd);
            e.setClampAlpha(clamps >= 1);
            e.setClampBlack(clamps == 2);
            e.setClampWhite(clamps == 2);
            REQUIRE(e.setSource(s).empty());
            if (e.inputCount()) REQUIRE(g.connect(e, 0, &src));
            std::vector<double> t;
            for (int i = 0; i < 9; ++i) {
                e.setParam("gain", {1.0 + i * 0.01});
                const auto t0 = std::chrono::steady_clock::now();
                (void)ev.view(&e, {1}, hd);
                t.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
            std::sort(t.begin(), t.end());
            static const char* kClamps[] = {"no clamps", "clamp alpha", "clamp all"};
            std::printf("threads %2d  %7.2f ms  %-11s  %s\n", ev.threads(), t[t.size() / 2], kClamps[clamps], s);
            // Zoomed out (the fitted viewer): the same edit rendered at every 2nd / 4th pixel.
            if (clamps == 1 && e.inputCount())
                for (int step : {2, 4}) {
                    const tc::image::ChannelSet rgba{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
                    std::vector<double> ts;
                    for (int i = 0; i < 9; ++i) {
                        e.setParam("gain", {2.0 + i * 0.01});
                        const auto t0 = std::chrono::steady_clock::now();
                        (void)ev.sampledTiles(&e, {1}, hd, step, rgba);
                        ts.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                    }
                    std::sort(ts.begin(), ts.end());
                    std::printf("threads %2d  %7.2f ms  step %d       %s\n", ev.threads(), ts[ts.size() / 2], step, s);
                }
        }
    }
}

// A knob edit after the viewer prefetched other frames (2026-12-10): a costly generator under a
// grade at frame 1, then 11 other frames rendered through a 300 MB cache (more than it holds), then
// the grade edited at frame 1. Rendered as background work the prefetch only evicts its own tiles,
// so the generator's tiles at frame 1 are still there; as ordinary work it evicted them.
TEST_CASE("Knob edit after a prefetch of other frames", "[!benchmark][expr][cache]") {
    const Box2i hd{0, 0, 1920, 1080};
    for (const bool background : {false, true}) {
        tc::render::TileCache cache(std::size_t{300} << 20);
        tc::render::Evaluator ev(cache);
        tc::graph::Graph g;
        auto& gen = g.create<tc::nodes::Expression>();
        gen.setFormat(hd);
        REQUIRE(gen.setSource("out = vec4(fbm(vec3(float(x), float(y), float(frame) * 7.0) * 0.01, 5) * 0.5 + 0.5);").empty());
        auto& grade = g.create<tc::nodes::Expression>();
        REQUIRE(grade.setSource("input s; param float k = 1.0; out.rgb = s(x, y).rgb * k;").empty());
        REQUIRE(g.connect(grade, 0, &gen));
        std::vector<double> ts;
        for (int i = 0; i < 5; ++i) {
            (void)ev.view(&grade, {1}, hd);
            for (int f = 2; f <= 12; ++f) {
                tc::graph::RenderContext ctx{double(f)};
                ctx.background = background;
                (void)ev.view(&grade, ctx, hd);
            }
            grade.setParam("k", {1.0 + 0.01 * (i + 1)});
            const auto t0 = std::chrono::steady_clock::now();
            (void)ev.view(&grade, {1}, hd);
            ts.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        std::sort(ts.begin(), ts.end());
        std::printf("prefetch as %s work: knob edit at frame 1 %7.2f ms (median of 5), cache %zu MB, background %zu MB\n",
                    background ? "background" : "ordinary  ", ts[ts.size() / 2], cache.bytesUsed() >> 20, cache.backgroundBytes() >> 20);
    }
}
