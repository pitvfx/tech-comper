// Benchmarks are hidden ([!benchmark]); run in Release: tc_tests "[!benchmark]"
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

#include "tc/graph/graph.h"
#include "fixtures/constant.h"
#include "tc/nodes/expression.h"
#include "fixtures/multiply.h"
#include "tc/render/evaluator.h"

#include <algorithm>
#include <random>
#include <string>
#include <vector>

TEST_CASE("Render 2K RGBA Constant -> Multiply", "[!benchmark][render]") {
    tc::graph::Graph g;
    auto& constant = g.create<tc::fixtures::Constant>(tc::core::Box2i{0, 0, 2048, 1080},
                                                   std::array{0.5f, 0.5f, 0.5f, 1.0f});
    auto& mult = g.create<tc::fixtures::Multiply>(1.5f);
    mult.setInput(0, &constant);

    tc::render::TileCache cache(1ull << 30);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx;
    const tc::core::Box2i full{0, 0, 2048, 1080};

    tc::render::Evaluator serial(cache, {1}), six(cache, {6});
    BENCHMARK("cold (cache cleared), 1 thread") {
        cache.clear();
        return serial.readRegion(&mult, ctx, full).byteSize();
    };
    BENCHMARK("cold (cache cleared), 6 threads") {
        cache.clear();
        return six.readRegion(&mult, ctx, full).byteSize();
    };
    BENCHMARK("cold (cache cleared), " + std::to_string(ev.threads()) + " threads") {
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

// Gather-heavy access as in bench/ (reprojection from +-10 frames): many frames of one node,
// read at scattered coordinates. Compares copying with readRegion against zero-copy TileView.
TEST_CASE("Multi-frame gather: readRegion copy vs TileView", "[!benchmark][render][view]") {
    tc::graph::Graph g;
    const tc::core::Box2i full{0, 0, 2048, 1080};
    auto& constant = g.create<tc::fixtures::Constant>(full, std::array{0.5f, 0.5f, 0.5f, 1.0f});
    auto& mult = g.create<tc::fixtures::Multiply>(1.5f);
    mult.setInput(0, &constant);

    constexpr int kFrames = 20;
    tc::render::TileCache cache(4ull << 30);
    tc::render::Evaluator ev(cache);
    for (int f = 0; f < kFrames; ++f) (void)ev.readRegion(&mult, tc::graph::RenderContext{double(f)}, full);

    tc::render::Evaluator serial(cache, {1});
    BENCHMARK("acquire 20 frames: readRegion (warm), 1 thread") {
        std::size_t bytes = 0;
        for (int f = 0; f < kFrames; ++f)
            bytes += serial.readRegion(&mult, tc::graph::RenderContext{double(f)}, full).byteSize();
        return bytes;
    };
    BENCHMARK("acquire 20 frames: readRegion (warm), all threads") {
        std::size_t bytes = 0;
        for (int f = 0; f < kFrames; ++f)
            bytes += ev.readRegion(&mult, tc::graph::RenderContext{double(f)}, full).byteSize();
        return bytes;
    };
    BENCHMARK("acquire 20 frames: view (warm)") {
        std::size_t tiles = 0;
        for (int f = 0; f < kFrames; ++f) tiles += ev.view(&mult, tc::graph::RenderContext{double(f)}, full).tileCount();
        return tiles;
    };

    // 1M scattered RGB reads spread over the 20 frames.
    struct Pt { int f, x, y; };
    std::vector<Pt> pts(1 << 20);
    std::mt19937 rng(42);
    for (auto& p : pts)
        p = {int(rng() % kFrames), int(rng() % 2048), int(rng() % 1080)};

    std::vector<tc::image::ImageBuffer> buffers;
    std::vector<tc::render::TileView> views;
    for (int f = 0; f < kFrames; ++f) {
        buffers.push_back(ev.readRegion(&mult, tc::graph::RenderContext{double(f)}, full));
        views.push_back(ev.view(&mult, tc::graph::RenderContext{double(f)}, full));
    }

    BENCHMARK("1M scattered RGB reads: ImageBuffer::at") {
        float sum = 0;
        for (const Pt& p : pts) {
            const auto& b = buffers[std::size_t(p.f)];
            sum += b.at(0, p.x, p.y) + b.at(1, p.x, p.y) + b.at(2, p.x, p.y);
        }
        return sum;
    };
    BENCHMARK("1M scattered RGB reads: TileView::at") {
        float sum = 0;
        for (const Pt& p : pts) {
            const auto& v = views[std::size_t(p.f)];
            sum += v.at(0, p.x, p.y) + v.at(1, p.x, p.y) + v.at(2, p.x, p.y);
        }
        return sum;
    };
    BENCHMARK("1M scattered RGB reads: TileView::pixel") {
        float sum = 0;
        for (const Pt& p : pts) {
            const auto px = views[std::size_t(p.f)].pixel(p.x, p.y);
            sum += px[0] + px[1] + px[2];
        }
        return sum;
    };

    // Same reads confined to one frame (35 MB): less memory-bound, shows per-lookup overhead.
    BENCHMARK("1M scattered RGB reads, 1 frame: ImageBuffer::at") {
        float sum = 0;
        const auto& b = buffers[0];
        for (const Pt& p : pts) sum += b.at(0, p.x, p.y) + b.at(1, p.x, p.y) + b.at(2, p.x, p.y);
        return sum;
    };
    BENCHMARK("1M scattered RGB reads, 1 frame: TileView::pixel") {
        float sum = 0;
        const auto& v = views[0];
        for (const Pt& p : pts) {
            const auto px = v.pixel(p.x, p.y);
            sum += px[0] + px[1] + px[2];
        }
        return sum;
    };

    // Reprojection-like coherent gather: for each output pixel of a 2K frame, read RGB in each
    // of the 20 frames at a per-frame offset (camera motion). Neighbouring pixels hit neighbouring
    // memory, as in bench/'s reprojection cleanup.
    int off[kFrames][2];
    for (int f = 0; f < kFrames; ++f) off[f][0] = (f - 10) * 37, off[f][1] = (f - 10) * -11;
    BENCHMARK("coherent gather 2K x 20 frames: ImageBuffer::at (clamped)") {
        float sum = 0;
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 2048; ++x)
                for (int f = 0; f < kFrames; ++f) {
                    const auto& b = buffers[std::size_t(f)];
                    const int sx = std::clamp(x + off[f][0], 0, 2047), sy = std::clamp(y + off[f][1], 0, 1079);
                    sum += b.at(0, sx, sy) + b.at(1, sx, sy) + b.at(2, sx, sy);
                }
        return sum;
    };
    BENCHMARK("coherent gather 2K x 20 frames: TileView::pixel (clamped)") {
        float sum = 0;
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 2048; ++x)
                for (int f = 0; f < kFrames; ++f) {
                    const auto& v = views[std::size_t(f)];
                    const int sx = std::clamp(x + off[f][0], 0, 2047), sy = std::clamp(y + off[f][1], 0, 1079);
                    const auto px = v.pixel(sx, sy);
                    sum += px[0] + px[1] + px[2];
                }
        return sum;
    };
}

// What script params cost per kernel call (once per 16-row strip, ~640 calls for 2K) against host
// uniforms: the same cheap kernel, upstream cached, re-rendered by bumping `generation`.
TEST_CASE("Expression 2K gain: host uniforms vs script params", "[!benchmark][render][params]") {
    tc::graph::Graph g;
    const tc::core::Box2i full{0, 0, 2048, 1080};
    auto& constant = g.create<tc::fixtures::Constant>(full, std::array{0.5f, 0.5f, 0.5f, 1.0f});
    auto& host = g.create<tc::nodes::Expression>();
    host.setInput("A", &constant);
    host.declareUniform("gain", tc::expr::Type::floatType());
    host.declareUniform("generation", tc::expr::Type::intType());
    host.setSource("input A;\nreturn A(x, y).rgba * gain;");
    host.setUniform("gain", {1.5});
    auto& script = g.create<tc::nodes::Expression>();
    script.setInput("A", &constant);
    script.setSource("input A;\nparam float gain = 1.5;\nparam int generation;\nreturn A(x, y).rgba * gain;");
    script.setParamKey("gain", 0, {1.0});  // animated: evaluated per call
    script.setParamKey("gain", 100, {2.0});

    tc::render::TileCache cache(2ull << 30);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{50.0};
    int generation = 0;
    (void)ev.readRegion(&constant, ctx, full);
    BENCHMARK("host uniforms, all threads") {
        host.setUniform("generation", {double(++generation)});
        return ev.readRegion(&host, ctx, full).byteSize();
    };
    BENCHMARK("script params (gain animated), all threads") {
        script.setParam("generation", {double(++generation)});
        return ev.readRegion(&script, ctx, full).byteSize();
    };
}

// A translate by a fractional offset, written as a gather (filtered read) and as a scatter
// (filtered write), bilinear and cubic. Upstream cached; re-rendered by bumping `generation`.
// Scatters record their writes in parallel and replay them per output tile in source order.
TEST_CASE("Translate 2K: gather vs scatter, bilinear vs cubic", "[!benchmark][render][scatter]") {
    tc::graph::Graph g;
    const tc::core::Box2i full{0, 0, 2048, 1080};
    auto& src = g.create<tc::fixtures::Constant>(full, std::array{0.5f, 0.25f, 0.125f, 1.0f});
    int generation = 0;
    for (const int threads : {0, 1}) {
        tc::render::TileCache cache(4ull << 30);
        tc::render::Evaluator ev(cache, tc::render::EvaluatorOptions{threads});
        const tc::graph::RenderContext ctx{1.0};
        (void)ev.readRegion(&src, ctx, full);
        const std::string label = threads == 0 ? ", all threads" : ", 1 thread";
        for (const char* filter : {"bilinear", "cubic"}) {
            auto& gather = g.create<tc::nodes::Expression>();
            gather.setInput("A", &src);
            gather.setSource(std::string("input A;\nparam vec2 pos = vec2(2.3, -1.6);\nparam int generation;\n"
                                         "out = A(float(x) + 0.5 - pos.x, float(y) + 0.5 - pos.y, ") + filter + ");");
            auto& scatter = g.create<tc::nodes::Expression>();
            scatter.setInput("A", &src);
            scatter.setMode(tc::nodes::Expression::Mode::Additive);
            scatter.setSource(std::string("input A;\nparam vec2 pos = vec2(2.3, -1.6);\nparam int generation;\n"
                                          "write(float(x) + 0.5 + pos.x, float(y) + 0.5 + pos.y, in, 1.0, ") + filter + ");");
            BENCHMARK(std::string("gather, ") + filter + label) {
                gather.setParam("generation", {double(++generation)});
                return ev.readRegion(&gather, ctx, full).byteSize();
            };
            BENCHMARK(std::string("scatter, ") + filter + label) {
                scatter.setParam("generation", {double(++generation)});
                return ev.readRegion(&scatter, ctx, full).byteSize();
            };
        }
    }
}
