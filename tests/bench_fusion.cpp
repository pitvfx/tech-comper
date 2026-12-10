// Interleaving (EvaluatorOptions::interleave): a chain of per-pixel scripts, each tile rendered
// strip by strip down the chain, or node by node through memory.
//   ./build/release-native/tests/tc_tests "Fusion 1080p*"
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <vector>

#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;

TEST_CASE("Fusion 1080p: a chain of five grades", "[!benchmark][render][fusion]") {
    const Box2i hd{0, 0, 1920, 1080};
    const tc::image::ChannelSet rgba{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
    for (int threads : {0, 1})
        for (int variant : {0, 1, 2}) {  // node by node, interleaved and fused, fused into one kernel
            const bool fuse = variant > 0;
            tc::nodes::Expression::setFusedKernels(variant == 2 ? tc::nodes::Expression::FusedKernels::Now
                                                                : tc::nodes::Expression::FusedKernels::Off);
            tc::render::TileCache cache(std::size_t{2} << 30);
            tc::render::Evaluator ev(cache, {threads, fuse});
            tc::graph::Graph g;
            // The plate: a script that isn't cheap (a loop), so it stays cached as a Read's frame would.
            auto& src = g.create<tc::nodes::Expression>();
            src.setFormat(hd);
            REQUIRE(src.setSource("param float k = 1.0; vec4 c = vec4(0.0);\n"
                                  "for (int i = 0; i < 2; ++i) c += vec4(float(x) / 1920.0, float(y) / 1080.0, 0.5, 0.5) * k;\nout = c;")
                        .empty());
            std::vector<tc::nodes::Expression*> chain;
            const tc::graph::Node* prev = &src;
            for (int i = 0; i < 5; ++i) {
                auto& e = g.create<tc::nodes::Expression>();
                REQUIRE(e.setSource("input s; param float k = 1.0; out.rgb = s(x, y).rgb * vec3(1.1, 0.9, 1.05) * k + vec3(0.01);").empty());
                REQUIRE(g.connect(e, 0, prev));
                chain.push_back(&e);
                prev = &e;
            }
            (void)ev.view(prev, {1}, hd, rgba);
            if (variant == 2 && threads == 0) {  // the merged kernel's compile: a new chain, then its first render
                chain.front()->setSource("input s; param float k = 1.0; out.rgb = s(x, y).rgb * vec3(1.1, 0.9, 1.05) * k + vec3(0.02);");
                const auto t0 = std::chrono::steady_clock::now();
                (void)ev.view(prev, {1}, hd, rgba);
                std::printf("first render with a new merged kernel (compiled then): %.1f ms\n",
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
            auto time = [&](tc::nodes::Expression& edit) {
                double best = 1e9;
                for (int i = 0; i < 10; ++i) {
                    edit.setParam("k", {1.0 + 0.001 * (i + 1)});
                    const auto t0 = std::chrono::steady_clock::now();
                    (void)ev.view(prev, {1}, hd, rgba);
                    best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                }
                return best;
            };
            const double first = time(*chain.front()), all = time(src), last = time(*chain.back());  // the last edited last: it then keeps its input cached
            std::printf("%-8s %s: edit the first %6.1f ms, the last %6.1f ms, the plate (every node) %6.1f ms\n",
                        threads ? "1 thread" : "threads", variant == 2 ? "one kernel " : fuse ? "interleaved" : "plain      ", first, last, all);
        }
    tc::nodes::Expression::setFusedKernels(tc::nodes::Expression::FusedKernels::Background);
}

TEST_CASE("Fusion 1080p sampled: a chain of five grades vs one script", "[!benchmark][render][fusion]") {
    const Box2i hd{0, 0, 1920, 1080};
    const tc::image::ChannelSet rgba{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
    for (int threads : {0, 1})
      for (bool merged : {false, true}) {
        tc::nodes::Expression::setFusedKernels(merged ? tc::nodes::Expression::FusedKernels::Now : tc::nodes::Expression::FusedKernels::Off);
        tc::render::TileCache cache(std::size_t{2} << 30);
        tc::render::Evaluator ev(cache, {threads});
        tc::graph::Graph g;
        auto& src = g.create<tc::nodes::Expression>();
        src.setFormat(hd);
        REQUIRE(src.setSource("param float k = 1.0; vec4 c = vec4(0.0);\n"
                              "for (int i = 0; i < 2; ++i) c += vec4(float(x) / 1920.0, float(y) / 1080.0, 0.5, 0.5) * k;\nout = c;")
                    .empty());
        std::vector<tc::nodes::Expression*> chain;
        const tc::graph::Node* prev = &src;
        for (int i = 0; i < 5; ++i) {
            auto& e = g.create<tc::nodes::Expression>();
            REQUIRE(e.setSource("input s; param float k = 1.0; out.rgb = s(x, y).rgb * vec3(1.1, 0.9, 1.05) * k + vec3(0.01);").empty());
            REQUIRE(g.connect(e, 0, prev));
            chain.push_back(&e);
            prev = &e;
        }
        auto& one = g.create<tc::nodes::Expression>();
        REQUIRE(one.setSource("input s; param float k = 1.0; vec3 c = s(x, y).rgb;\n"
                              "for (int i = 0; i < 5; ++i) c = c * vec3(1.1, 0.9, 1.05) * k + vec3(0.01);\nout.rgb = c;")
                    .empty());
        REQUIRE(g.connect(one, 0, &src));
        for (int step : {1, 2, 4}) {
            auto time = [&](tc::nodes::Expression& edit, const tc::graph::Node* view) {
                (void)ev.sampledTiles(view, {1}, hd, step, rgba);
                double best = 1e9;
                for (int i = 0; i < 10; ++i) {
                    edit.setParam("k", {1.0 + 0.001 * (i + 1)});
                    const auto t0 = std::chrono::steady_clock::now();
                    (void)ev.sampledTiles(view, {1}, hd, step, rgba);
                    best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                }
                return best;
            };
            std::printf("%-8s %s step %d: chain, edit the first %6.2f ms; one script %6.2f ms\n", threads ? "1 thread" : "threads",
                        merged ? "one kernel" : "strips    ", step, time(*chain.front(), prev), time(one, &one));
        }
      }
    tc::nodes::Expression::setFusedKernels(tc::nodes::Expression::FusedKernels::Background);
}

// Fused inputs under an interleaved node: plate -> g1 -> g2 -> heavy (a loop: not fused, interleaved)
// -> g3 -> g4, the first grade edited. g1 and g2 render inside heavy's strips, g3 inside g4's.
TEST_CASE("Fusion 1080p: grades under an interleaved script", "[!benchmark][render][fusion]") {
    const Box2i hd{0, 0, 1920, 1080};
    const tc::image::ChannelSet rgba{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
    for (int threads : {0, 1})
        for (bool merged : {false, true}) {
            tc::nodes::Expression::setFusedKernels(merged ? tc::nodes::Expression::FusedKernels::Now : tc::nodes::Expression::FusedKernels::Off);
            tc::render::TileCache cache(std::size_t{2} << 30);
            tc::render::Evaluator ev(cache, {threads});
            tc::graph::Graph g;
            auto& src = g.create<tc::nodes::Expression>();
            src.setFormat(hd);
            REQUIRE(src.setSource("param float k = 1.0; vec4 c = vec4(0.0);\n"
                                  "for (int i = 0; i < 2; ++i) c += vec4(float(x) / 1920.0, float(y) / 1080.0, 0.5, 0.5) * k;\nout = c;")
                        .empty());
            const char* grade = "input s; param float k = 1.0; out.rgb = s(x, y).rgb * vec3(1.1, 0.9, 1.05) * k + vec3(0.01);";
            const tc::graph::Node* prev = &src;
            std::vector<tc::nodes::Expression*> nodes;
            for (int i = 0; i < 5; ++i) {
                auto& e = g.create<tc::nodes::Expression>();
                REQUIRE(e.setSource(i == 2 ? "input s; vec3 c = s(x, y).rgb;\n"
                                             "for (int i = 0; i < 3; ++i) c = c * 0.9 + vec3(0.05) * c * c;\nout.rgb = c;"
                                           : grade)
                            .empty());
                REQUIRE(g.connect(e, 0, prev));
                nodes.push_back(&e);
                prev = &e;
            }
            (void)ev.view(prev, {1}, hd, rgba);
            double best = 1e9;
            for (int i = 0; i < 10; ++i) {
                nodes.front()->setParam("k", {1.0 + 0.001 * (i + 1)});
                const auto t0 = std::chrono::steady_clock::now();
                (void)ev.view(prev, {1}, hd, rgba);
                best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
            std::printf("%-8s %s: edit the first grade %6.2f ms\n", threads ? "1 thread" : "threads", merged ? "merged" : "strips", best);
        }
    tc::nodes::Expression::setFusedKernels(tc::nodes::Expression::FusedKernels::Background);
}

// A reader of three frames (a temporal blend) over two grades, the first edited: one copy of the
// grades per frame in the merged kernel.
TEST_CASE("Fusion 1080p: a temporal blend over grades", "[!benchmark][render][fusion]") {
    const Box2i hd{0, 0, 1920, 1080};
    const tc::image::ChannelSet rgba{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
    for (int threads : {0, 1})
        for (bool merged : {false, true}) {
            tc::nodes::Expression::setFusedKernels(merged ? tc::nodes::Expression::FusedKernels::Now : tc::nodes::Expression::FusedKernels::Off);
            tc::render::TileCache cache(std::size_t{3} << 30);
            tc::render::Evaluator ev(cache, {threads});
            tc::graph::Graph g;
            auto& src = g.create<tc::nodes::Expression>();
            src.setFormat(hd);
            REQUIRE(src.setSource("vec4 c = vec4(0.0);\n"
                                  "for (int i = 0; i < 2; ++i) c += vec4(float(x) / 1920.0, float(y) / 1080.0, float(frame) * 0.01, 0.5);\nout = c;")
                        .empty());
            const char* grade = "input s; param float k = 1.0; out.rgb = s(x, y).rgb * vec3(1.1, 0.9, 1.05) * k + vec3(0.01);";
            auto& g1 = g.create<tc::nodes::Expression>();
            auto& g2 = g.create<tc::nodes::Expression>();
            auto& blend = g.create<tc::nodes::Expression>();
            REQUIRE(g1.setSource(grade).empty());
            REQUIRE(g2.setSource(grade).empty());
            REQUIRE(blend.setSource("input s; out.rgb = s(x, y, frame - 1).rgb * 0.25 + s(x, y).rgb * 0.5 + s(x, y, frame + 1).rgb * 0.25;").empty());
            REQUIRE(g.connect(g1, 0, &src));
            REQUIRE(g.connect(g2, 0, &g1));
            REQUIRE(g.connect(blend, 0, &g2));
            for (int f = 9; f <= 11; ++f) (void)ev.view(&src, {double(f)}, hd, rgba);
            (void)ev.view(&blend, {10}, hd, rgba);
            double best = 1e9;
            for (int i = 0; i < 10; ++i) {
                g1.setParam("k", {1.0 + 0.001 * (i + 1)});
                const auto t0 = std::chrono::steady_clock::now();
                (void)ev.view(&blend, {10}, hd, rgba);
                best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
            double sampled[2] = {1e9, 1e9};
            for (int s = 0; s < 2; ++s) {
                const int step = s == 0 ? 2 : 4;
                (void)ev.sampledTiles(&blend, {10}, hd, step, rgba);
                for (int i = 0; i < 10; ++i) {
                    g1.setParam("k", {1.1 + 0.001 * (i + 1) + 0.1 * s});
                    const auto t0 = std::chrono::steady_clock::now();
                    (void)ev.sampledTiles(&blend, {10}, hd, step, rgba);
                    sampled[s] = std::min(sampled[s], std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                }
            }
            std::printf("%-8s %s: edit the first grade %6.2f ms, step 2 %6.2f ms, step 4 %6.2f ms\n", threads ? "1 thread" : "threads",
                        merged ? "merged" : "strips", best, sampled[0], sampled[1]);
        }
    tc::nodes::Expression::setFusedKernels(tc::nodes::Expression::FusedKernels::Background);
}

// Long chains: the cost per node of a cached view and of re-rendering every node, as the chain
// grows (hashing and lookups per level should stay linear in the chain's length).
TEST_CASE("Long chains 1080p: cost per node", "[!benchmark][render][fusion]") {
    const Box2i hd{0, 0, 1920, 1080};
    const tc::image::ChannelSet rgba{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
    for (bool interleave : {false, true})
        for (int n : {8, 32, 96}) {
            tc::render::TileCache cache(std::size_t{6} << 30);
            tc::render::Evaluator ev(cache, {0, interleave});
            tc::graph::Graph g;
            auto& src = g.create<tc::nodes::Expression>();
            src.setFormat(hd);
            REQUIRE(src.setSource("param float k = 1.0; vec4 c = vec4(0.0);\n"
                                  "for (int i = 0; i < 2; ++i) c += vec4(float(x) / 1920.0, float(y) / 1080.0, 0.5, 0.5) * k;\nout = c;")
                        .empty());
            const tc::graph::Node* prev = &src;
            for (int i = 0; i < n; ++i) {
                auto& e = g.create<tc::nodes::Expression>();
                REQUIRE(e.setSource("input s; param float k = 1.0; out.rgb = s(x, y).rgb * k + vec3(0.001);").empty());
                REQUIRE(g.connect(e, 0, prev));
                prev = &e;
            }
            (void)ev.view(prev, {1}, hd, rgba);
            auto best = [&](auto&& fn) {
                double b = 1e9;
                for (int i = 0; i < 8; ++i) {
                    const auto t0 = std::chrono::steady_clock::now();
                    fn(i);
                    b = std::min(b, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                }
                return b;
            };
            const double cachedView = best([&](int) { (void)ev.view(prev, {1}, hd, rgba); });
            const double small = best([&](int i) {  // a 64x64 region after an edit of the plate
                src.setParam("k", {1.0 + 0.001 * (i + 1)});
                (void)ev.view(prev, {1}, Box2i{600, 400, 664, 464}, rgba);
            });
            const double every = best([&](int i) {
                src.setParam("k", {1.1 + 0.001 * (i + 1)});
                (void)ev.view(prev, {1}, hd, rgba);
            });
            std::printf("%s %3d nodes: cached view %7.3f ms (%.4f per node), 64x64 after an edit %7.2f ms (%.4f per node), "
                        "whole frame %7.1f ms (%.3f per node)\n",
                        interleave ? "interleaved" : "plain      ", n, cachedView, cachedView / n, small, small / n, every, every / n);
        }
}
