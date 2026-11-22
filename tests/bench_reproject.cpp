// Reprojection cleanup from bench/ (see bench/README.md), ported into the engine.
// Benchmarks are hidden; run in Release: tc_tests "Reprojection cleanup*"
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <thread>

#include "reproject_scene.h"
#include "tc/graph/graph.h"

namespace rp = tc_test::reproject;
using tc::core::Box2i;

namespace {

constexpr int kFrame = 210, kOffset = 10;

struct Stats {
    double coverage = 0, meanErr = 0;  // coverage = fraction of pixels with >= 1 valid sample
};

// Ground truth: the scene is static and lit view-independently, so the reprojected average must
// match the source frame itself (up to bilinear interpolation at texture edges).
Stats compare(const tc::image::ImageBuffer& out, const tc::render::TileView& src) {
    Stats s;
    long valid = 0;
    double err = 0;
    const Box2i& b = out.bounds();
    for (int y = b.y1; y < b.y2; ++y)
        for (int x = b.x1; x < b.x2; ++x) {
            if (out.at(3, x, y) <= 0) continue;
            ++valid;
            for (int c = 0; c < 3; ++c) err += std::abs(double(out.at(c, x, y)) - src.at(c, x, y));
        }
    s.coverage = double(valid) / double(b.area());
    s.meanErr = valid ? err / (3.0 * double(valid)) : 0;
    return s;
}

}  // namespace

TEST_CASE("Reprojection cleanup matches ground truth and both variants agree", "[render][reproject]") {
    constexpr int W = 320, H = 180;  // small: runs in Debug + sanitizers
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    tc::render::TileCache cache(512ull << 20);
    tc::render::Evaluator ev(cache);

    const rp::Frames fr = rp::acquire(ev, scene, kFrame, kOffset, kFrame);
    const rp::Inputs& in = fr.in;
    REQUIRE(in.views.size() == 2 * kOffset + 1);

    const tc::image::ChannelSet rgba = tc::image::rgbaChannels();
    tc::image::ImageBuffer literal(Box2i{0, 0, W, H}, rgba), hoisted(Box2i{0, 0, W, H}, rgba);
    rp::reprojectCleanup<false>(in, W, H, 1, literal);
    rp::reprojectCleanup<true>(in, W, H, 4, hoisted);

    float maxDiff = 0;
    for (int c = 0; c < 4; ++c)
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) maxDiff = std::max(maxDiff, std::abs(literal.at(c, x, y) - hoisted.at(c, x, y)));
    CHECK(maxDiff < 1e-4f);  // same math up to rounding (bench/: bit-identical in double)

    const Stats s = compare(hoisted, in.view(kFrame));
    INFO("coverage " << s.coverage << ", mean error " << s.meanErr);
    CHECK(s.coverage > 0.99);  // bench/ at 1280x720: 99.95 %
    CHECK(s.meanErr < 0.02);   // bench/ at 1280x720: 0.0039 (edges weigh more at low resolution)
}

TEST_CASE("ReprojectCleanup as a ViewNode matches the direct kernel", "[render][reproject][view]") {
    constexpr int W = 320, H = 180;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    auto& cleanup = g.create<rp::ReprojectCleanup>(kOffset, kFrame);
    cleanup.setInput(0, &scene);
    tc::render::TileCache cache(512ull << 20);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{double(kFrame)};

    // Through the evaluator: one output tile per renderTileViews call, 21 views of the scene each.
    const auto viaNode = ev.readRegion(&cleanup, ctx, Box2i{0, 0, W, H});
    REQUIRE(viaNode.channels() == tc::image::rgbaChannels());

    const rp::Frames fr = rp::acquire(ev, scene, kFrame, kOffset, kFrame);
    tc::image::ImageBuffer direct(Box2i{0, 0, W, H}, tc::image::rgbaChannels());
    rp::reprojectCleanup<true>(fr.in, W, H, 1, direct);

    for (int c = 0; c < 4; ++c)
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) REQUIRE(viaNode.at(c, x, y) == direct.at(c, x, y));

    // The node reads frames 200..220, so all of them are in its key.
    const auto key = ev.nodeHash(cleanup, ctx);
    CHECK(ev.nodeHash(cleanup, tc::graph::RenderContext{kFrame + 1.0}) != key);
    CHECK(cache.size() == 21 * 2 + 2);  // 320x180 = 2 tiles per scene frame, + 2 output tiles
}

TEST_CASE("Reprojection cleanup 1280x720, 20 samples/pixel", "[!benchmark][render][reproject]") {
    constexpr int W = 1280, H = 720;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    tc::render::TileCache cache(1ull << 30);  // 21 frames x 4 channels x 3.7 MB = 310 MB
    tc::render::Evaluator ev(cache);

    const rp::Frames fr = rp::acquire(ev, scene, kFrame, kOffset, kFrame);  // renders the scene once
    const rp::Inputs& in = fr.in;
    const int threads = int(std::max(1u, std::thread::hardware_concurrency()));
    tc::image::ImageBuffer out(Box2i{0, 0, W, H}, tc::image::rgbaChannels());

    rp::reprojectCleanup<true>(in, W, H, threads, out);
    const Stats s = compare(out, in.view(kFrame));
    CHECK(s.coverage > 0.999);
    CHECK(s.meanErr < 0.006);

    auto& cleanup = g.create<rp::ReprojectCleanup>(kOffset, kFrame);
    cleanup.setInput(0, &scene);
    const tc::graph::RenderContext ctx{double(kFrame)};
    BENCHMARK("ReprojectCleanup node via Evaluator::readRegion (output re-rendered, scene cached), 1 thread") {
        cleanup.bumpGeneration();
        return ev.readRegion(&cleanup, ctx, Box2i{0, 0, W, H}).at(0, 640, 360);
    };

    BENCHMARK("acquire 21 frames as views (warm)") {
        return rp::acquire(ev, scene, kFrame, kOffset, kFrame).views.size();
    };
    BENCHMARK("literal (sin/cos per pixel), 1 thread") {
        rp::reprojectCleanup<false>(in, W, H, 1, out);
        return out.at(0, 640, 360);
    };
    BENCHMARK("hoisted (matrix per frame), 1 thread") {
        rp::reprojectCleanup<true>(in, W, H, 1, out);
        return out.at(0, 640, 360);
    };
    const std::string all = std::to_string(threads) + " threads";
    BENCHMARK("literal (sin/cos per pixel), " + all) {
        rp::reprojectCleanup<false>(in, W, H, threads, out);
        return out.at(0, 640, 360);
    };
    BENCHMARK("hoisted (matrix per frame), " + all) {
        rp::reprojectCleanup<true>(in, W, H, threads, out);
        return out.at(0, 640, 360);
    };
}
