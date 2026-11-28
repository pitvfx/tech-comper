// Reprojection cleanup from bench/ (see bench/README.md), ported into the engine.
// Benchmarks are hidden; run in Release: tc_tests "Reprojection cleanup*"
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstring>
#include <stdexcept>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include "reproject_scene.h"
#include "tc/expr/diagnostic.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/nodes/expression.h"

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
    const int alpha = out.channels().indexOf("rgba.alpha");  // an Expression also passes depth.Z through
    for (int y = b.y1; y < b.y2; ++y)
        for (int x = b.x1; x < b.x2; ++x) {
            if (out.at(alpha, x, y) <= 0) continue;
            ++valid;
            for (int c = 0; c < 3; ++c) err += std::abs(double(out.at(c, x, y)) - src.at(c, x, y));
        }
    s.coverage = double(valid) / double(b.area());
    s.meanErr = valid ? err / (3.0 * double(valid)) : 0;
    return s;
}

// The cleanup as an artist would build it: an Expression node running tests/data/reproject.tcx,
// with the cameras of frames frame - offset .. frame + offset passed as uniform arrays.
tc::nodes::Expression& makeDslCleanup(tc::graph::Graph& g, const rp::SceneRender& scene, int offset,
                                      const char* kernel = "reproject.tcx") {
    using tc::expr::Scalar;
    using tc::expr::Type;
    auto& e = g.create<tc::nodes::Expression>();
    e.setInput("A", &scene);
    const int n = 2 * offset + 1;
    e.declareUniform("offset", Type::intType());
    e.declareUniform("camFocal", Type::doubleType(), n);
    e.declareUniform("camSensorW", Type::doubleType(), n);
    e.declareUniform("camSensorH", Type::doubleType(), n);
    e.declareUniform("camPos", Type::vec(Scalar::Double, 3), n);
    e.declareUniform("camR", Type::mat3(Scalar::Double), n);
    e.declareUniform("generation", Type::intType());  // benchmark: re-render without changing the result
    std::vector<double> focal, sw, sh, pos, rot;
    for (int f = kFrame - offset; f <= kFrame + offset; ++f) {
        const rp::Camera c = rp::cameraForFrame(f, kFrame);
        focal.push_back(c.focal);
        sw.push_back(c.sensorW);
        sh.push_back(c.sensorH);
        pos.insert(pos.end(), c.pos.begin(), c.pos.end());
        rot.insert(rot.end(), c.R.begin(), c.R.end());
    }
    e.setUniform("offset", {double(offset)});
    e.setUniform("camFocal", focal);
    e.setUniform("camSensorW", sw);
    e.setUniform("camSensorH", sh);
    e.setUniform("camPos", pos);
    e.setUniform("camR", rot);
    e.setFrameWindow(-offset, offset);
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/" + kernel);
    std::stringstream src;
    src << file.rdbuf();
    const auto& d = e.setSource(src.str());
    INFO(tc::expr::formatDiagnostics(e.source(), d));
    REQUIRE(d.empty());
    return e;
}

// Forward warp of frame kFrame into kFrame + 1 (tests/data/forward_warp.tcx) as a Splat node.
tc::nodes::Expression& makeForwardWarp(tc::graph::Graph& g, const rp::SceneRender& scene,
                                  const char* kernel = "forward_warp.tcx", int step = 1) {
    using tc::expr::Scalar;
    using tc::expr::Type;
    auto& s = g.create<tc::nodes::Expression>();
    s.setInput("A", &scene);
    s.declareUniform("camFocal", Type::doubleType(), 2);
    s.declareUniform("camSensorW", Type::doubleType(), 2);
    s.declareUniform("camSensorH", Type::doubleType(), 2);
    s.declareUniform("camPos", Type::vec(Scalar::Double, 3), 2);
    s.declareUniform("camR", Type::mat3(Scalar::Double), 2);
    s.declareUniform("generation", Type::intType());
    std::vector<double> focal, sw, sh, pos, rot;
    for (int f : {kFrame, kFrame + step}) {
        const rp::Camera c = rp::cameraForFrame(f, kFrame);
        focal.push_back(c.focal);
        sw.push_back(c.sensorW);
        sh.push_back(c.sensorH);
        pos.insert(pos.end(), c.pos.begin(), c.pos.end());
        rot.insert(rot.end(), c.R.begin(), c.R.end());
    }
    s.setUniform("camFocal", focal);
    s.setUniform("camSensorW", sw);
    s.setUniform("camSensorH", sh);
    s.setUniform("camPos", pos);
    s.setUniform("camR", rot);
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/" + kernel);
    std::stringstream src;
    src << file.rdbuf();
    const auto& d = s.setSource(src.str());
    INFO(tc::expr::formatDiagnostics(s.source(), d));
    REQUIRE(d.empty());
    return s;
}

// Forward-warped frame vs the scene rendered at kFrame + 1, where the warp put enough weight.
struct WarpStats {
    double covered = 0, meanErr = 0, wrong = 0;  // wrong: fraction of covered pixels off by > 0.1 (mean over rgb)
};
WarpStats compareWarp(const tc::image::ImageBuffer& warped, const tc::image::ImageBuffer& truth, float minWeight = 0.5f) {
    WarpStats s;
    long n = 0, valid = 0, wrong = 0;
    double err = 0;
    const Box2i& b = warped.bounds();
    // By name: the warp's channels are the scene's (warped with it) plus write.weight and write.depth.
    const int wc = warped.channels().indexOf("write.weight");
    int rgb[3];
    for (int c = 0; c < 3; ++c) rgb[c] = warped.channels().indexOf(truth.channels()[static_cast<std::size_t>(c)]);
    for (int y = b.y1; y < b.y2; ++y)
        for (int x = b.x1; x < b.x2; ++x) {
            if (!(truth.at(3, x, y) < 1e30f)) continue;  // sky in the next frame: nothing should land
            ++n;
            if (!(warped.at(wc, x, y) >= minWeight)) continue;
            ++valid;
            double e = 0;
            for (int c = 0; c < 3; ++c) e += std::abs(double(warped.at(rgb[c], x, y)) - truth.at(c, x, y));
            err += e;
            if (e / 3.0 > 0.1) ++wrong;
        }
    s.covered = n ? double(valid) / double(n) : 0;
    s.meanErr = valid ? err / (3.0 * double(valid)) : 0;
    s.wrong = valid ? double(wrong) / double(valid) : 0;
    return s;
}

}  // namespace

TEST_CASE("Forward warp with a Splat node lands on the next frame", "[render][reproject][splat]") {
    constexpr int W = 320, H = 180;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    tc::render::TileCache cache(512ull << 20);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{double(kFrame)};
    for (int step : {1, 5}) {
        auto& plain = makeForwardWarp(g, scene, "forward_warp.tcx", step);
        auto& depth = makeForwardWarp(g, scene, "forward_warp_depth.tcx", step);  // default tolerance 2%
        const auto truth = ev.readRegion(&scene, tc::graph::RenderContext{double(kFrame + step)}, Box2i{0, 0, W, H});
        const auto a = ev.readRegion(&plain, ctx, Box2i{0, 0, W, H});
        const auto b = ev.readRegion(&depth, ctx, Box2i{0, 0, W, H});
        const WarpStats sa = compareWarp(a, truth, 1e-6f), sb = compareWarp(b, truth, 1e-6f);
        INFO(step << " frame(s) ahead. no depth test: covered " << sa.covered << ", mean error " << sa.meanErr << ", wrong "
                  << sa.wrong << "; depth test: covered " << sb.covered << ", mean error " << sb.meanErr << ", wrong " << sb.wrong);
        // The nearest splat at a pixel always passes its own test: the same pixels get something.
        CHECK(sb.covered == sa.covered);
        // Fewer clearly wrong pixels (measured 1 frame: 6.9% -> 6.0%, 5 frames: 6.7% -> 5.4%) and a lower
        // mean error (0.0175 -> 0.0163, 0.0181 -> 0.0170).
        CHECK(sb.wrong < sa.wrong * 0.92);
        CHECK(sb.meanErr < sa.meanErr * 0.97);
        if (step == 1) {
            const WarpStats st = compareWarp(a, truth);  // pixels with weight >= 0.5, as before
            CHECK(st.covered > 0.95);  // measured 0.970 (holes where the next frame sees what this one doesn't)
            CHECK(st.meanErr < 0.03);  // measured 0.017
        }
    }
}

TEST_CASE("Forward warp 1280x720 (scatter script)", "[!benchmark][render][reproject][splat]") {
    constexpr int W = 1280, H = 720;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    auto& warp = makeForwardWarp(g, scene);
    tc::render::TileCache cache(1ull << 30);
    tc::render::Evaluator ev1(cache, {1}), ev6(cache, {6}), evAll(cache);
    const tc::graph::RenderContext ctx{double(kFrame)};
    (void)ev1.readRegion(&scene, ctx, Box2i{0, 0, W, H});  // the scene stays cached
    int generation = 0;
    auto& depth = makeForwardWarp(g, scene, "forward_warp_depth.tcx");
    auto run = [&](tc::render::Evaluator& ev, tc::nodes::Expression& node) {
        node.setUniform("generation", {double(++generation)});
        return ev.readRegion(&node, ctx, Box2i{0, 0, W, H}).at(0, 640, 360);
    };
    const std::string all = std::to_string(evAll.threads()) + " threads";
    if (tc::expr::kJitAvailable) {
        warp.setBackend(tc::expr::Backend::Jit);
        depth.setBackend(tc::expr::Backend::Jit);
        BENCHMARK("JIT, bilinear, 1 thread") { return run(ev1, warp); };
        BENCHMARK("JIT, bilinear, 6 threads") { return run(ev6, warp); };
        BENCHMARK("JIT, bilinear, " + all) { return run(evAll, warp); };
        BENCHMARK("JIT, bilinear, depth-tested (2 passes), 1 thread") { return run(ev1, depth); };
        BENCHMARK("JIT, bilinear, depth-tested (2 passes), " + all) { return run(evAll, depth); };
    }
    warp.setBackend(tc::expr::Backend::Interpreter);
    depth.setBackend(tc::expr::Backend::Interpreter);
    BENCHMARK("interpreter, bilinear, 1 thread") { return run(ev1, warp); };
    BENCHMARK("interpreter, bilinear, " + all) { return run(evAll, warp); };
    BENCHMARK("interpreter, bilinear, depth-tested (2 passes), 1 thread") { return run(ev1, depth); };
}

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
    // 320x180 = 2 tiles per scene frame, + 2 output tiles; one cache entry per tile and channel (all of them:
    // the node reads and renders every channel).
    CHECK(cache.size() == 21 * 2 * cleanup.input(0)->getChannels(ctx).size() + 2 * cleanup.getChannels(ctx).size());
}

TEST_CASE("Reprojection cleanup written in the DSL matches the hand-written kernel", "[render][reproject][expr]") {
    // Small, so the interpreter runs quickly in Debug + sanitizers.
    constexpr int W = 160, H = 90, kOff = 3;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    auto& dsl = makeDslCleanup(g, scene, kOff);
    const auto backend = tc::expr::kJitAvailable ? GENERATE(tc::expr::Backend::Interpreter, tc::expr::Backend::Jit)
                                                 : tc::expr::Backend::Interpreter;
    dsl.setBackend(backend);
    INFO((backend == tc::expr::Backend::Jit ? "JIT" : "interpreter"));
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{double(kFrame)};

    // The compiler worked out what to request: the whole frame (reads land wherever the cameras
    // project them) at the 7 frames of the window.
    CHECK(dsl.getRegionsOfInterest(ctx, Box2i{0, 0, 16, 16})[0] == Box2i{0, 0, W, H});
    CHECK((*dsl.getFramesNeeded(ctx))[0].size() == 2 * kOff + 1);

    const auto viaDsl = ev.readRegion(&dsl, ctx, Box2i{0, 0, W, H});
    const rp::Frames fr = rp::acquire(ev, scene, kFrame, kOff, kFrame);
    tc::image::ImageBuffer direct(Box2i{0, 0, W, H}, tc::image::rgbaChannels());
    rp::reprojectCleanup<true>(fr.in, W, H, 1, direct);

    float maxDiff = 0;
    for (int c = 0; c < 4; ++c)
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) maxDiff = std::max(maxDiff, std::abs(viaDsl.at(viaDsl.channels().indexOf(direct.channels()[std::size_t(c)]), x, y) - direct.at(c, x, y)));
    INFO("max difference " << maxDiff);
#if defined(__FMA__)
    // -march=native lets GCC contract a*b + c into FMAs (in the C++ reference and in the
    // interpreter's own matrix code) differently, which changes the last bits.
    CHECK(maxDiff < 1e-5f);
#else
    CHECK(maxDiff == 0.0f);  // same operations in the same order: bit-identical
#endif
    const Stats st = compare(viaDsl, fr.in.view(kFrame));
    CHECK(st.coverage > 0.95);
}

TEST_CASE("Reprojection cleanup with the built-in bilinear read matches the hand-written kernel", "[render][reproject][expr]") {
    constexpr int W = 160, H = 90, kOff = 3;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    auto& dsl = makeDslCleanup(g, scene, kOff, "reproject_sample.tcx");
    const auto backend = tc::expr::kJitAvailable ? GENERATE(tc::expr::Backend::Interpreter, tc::expr::Backend::Jit)
                                                 : tc::expr::Backend::Interpreter;
    dsl.setBackend(backend);
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{double(kFrame)};
    const auto viaDsl = ev.readRegion(&dsl, ctx, Box2i{0, 0, W, H});
    const rp::Frames fr = rp::acquire(ev, scene, kFrame, kOff, kFrame);
    tc::image::ImageBuffer direct(Box2i{0, 0, W, H}, tc::image::rgbaChannels());
    rp::reprojectCleanup<true>(fr.in, W, H, 1, direct);
    float maxDiff = 0;
    for (int c = 0; c < 4; ++c)
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) maxDiff = std::max(maxDiff, std::abs(viaDsl.at(viaDsl.channels().indexOf(direct.channels()[std::size_t(c)]), x, y) - direct.at(c, x, y)));
    INFO((backend == tc::expr::Backend::Jit ? "JIT" : "interpreter") << ", max difference " << maxDiff);
    // Same pixels and weights; the separable sum rounds differently from w00*p00 + ...
    CHECK(maxDiff < 1e-5f);
}

TEST_CASE("Reprojection cleanup written with in/out is bit-identical to the return form", "[render][reproject][expr][out]") {
    constexpr int W = 160, H = 90, kOff = 3;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    auto& ret = makeDslCleanup(g, scene, kOff, "reproject_sample.tcx");
    auto& io = makeDslCleanup(g, scene, kOff, "reproject_out.tcx");
    const auto backend = tc::expr::kJitAvailable ? GENERATE(tc::expr::Backend::Interpreter, tc::expr::Backend::Jit)
                                                 : tc::expr::Backend::Interpreter;
    ret.setBackend(backend);
    io.setBackend(backend);
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{double(kFrame)};
    const auto a = ev.readRegion(&ret, ctx, Box2i{0, 0, W, H});
    const auto b = ev.readRegion(&io, ctx, Box2i{0, 0, W, H});
    REQUIRE(a.channels() == b.channels());
    for (std::size_t c = 0; c < a.channels().size(); ++c)
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const float u = a.at(int(c), x, y), v = b.at(int(c), x, y);
                REQUIRE(std::memcmp(&u, &v, sizeof u) == 0);
            }
}

// The cleanup with the cameras as knobs keyed per frame and read with param@(f)
// (tests/data/reproject_params.tcx), as tc-render --keys-file would set them up.
tc::nodes::Expression& makeParamCleanup(tc::graph::Graph& g, const rp::SceneRender& scene, int offset) {
    auto& e = g.create<tc::nodes::Expression>();
    std::ifstream f(std::string(TC_TEST_DATA_DIR) + "/reproject_params.tcx");
    std::stringstream src;
    src << f.rdbuf();
    e.setFrameWindow(-offset, offset);
    const auto& d = e.setSource(src.str());
    if (!d.empty()) throw std::runtime_error("reproject_params.tcx: " + d[0].message);
    e.setInput("plate", &scene);
    e.setParam("offset", {double(offset)});
    using tc::graph::Interp;
    for (int fr = kFrame - offset; fr <= kFrame + offset; ++fr) {
        const rp::Camera c = rp::cameraForFrame(fr, kFrame);
        e.setParamKey("focal", fr, {c.focal}, Interp::Linear);
        e.setParamKey("sensorW", fr, {c.sensorW}, Interp::Linear);
        e.setParamKey("sensorH", fr, {c.sensorH}, Interp::Linear);
        e.setParamKey("camPos", fr, {c.pos[0], c.pos[1], c.pos[2]}, Interp::Linear);
        e.setParamKey("camR", fr, std::vector<double>(c.R.begin(), c.R.end()), Interp::Linear);
    }
    return e;
}

// The cleanup with a camera knob keyed per frame and project/unproject (reproject_camera.tcx).
tc::nodes::Expression& makeCameraCleanup(tc::graph::Graph& g, const rp::SceneRender& scene, int offset) {
    auto& cam = g.create<tc::nodes::Expression>();
    std::ifstream f(std::string(TC_TEST_DATA_DIR) + "/reproject_camera.tcx");
    std::stringstream src;
    src << f.rdbuf();
    cam.setFrameWindow(-offset, offset);
    const auto& d = cam.setSource(src.str());
    if (!d.empty()) throw std::runtime_error("reproject_camera.tcx: " + d[0].message);
    cam.setInput("plate", &scene);
    cam.setParam("offset", {double(offset)});
    for (int fr = kFrame - offset; fr <= kFrame + offset; ++fr) {
        const rp::Camera c = rp::cameraForFrame(fr, kFrame);
        // The scene's cameras rotate about X, then Z, then Y: order xzy.
        cam.setParamKey("cam", fr, {c.pos[0], c.pos[1], c.pos[2], c.rotDeg[0], c.rotDeg[1], c.rotDeg[2], c.focal, c.sensorW, 1.0},
                        tc::graph::Interp::Linear);
    }
    return cam;
}

TEST_CASE("Reprojection with cameras as knobs read at other frames is bit-identical to host arrays", "[render][reproject][expr][params]") {
    constexpr int W = 160, H = 90, kOff = 3;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    auto& arrays = makeDslCleanup(g, scene, kOff, "reproject_sample.tcx");
    auto& knobs = makeParamCleanup(g, scene, kOff);
    const auto backend = tc::expr::kJitAvailable ? GENERATE(tc::expr::Backend::Interpreter, tc::expr::Backend::Jit)
                                                 : tc::expr::Backend::Interpreter;
    arrays.setBackend(backend);
    knobs.setBackend(backend);
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{double(kFrame)};
    const auto a = ev.readRegion(&arrays, ctx, Box2i{0, 0, W, H});
    const auto b = ev.readRegion(&knobs, ctx, Box2i{0, 0, W, H});
    REQUIRE(a.channels() == b.channels());
    for (std::size_t c = 0; c < a.channels().size(); ++c)
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const float u = a.at(int(c), x, y), v = b.at(int(c), x, y);
                REQUIRE(std::memcmp(&u, &v, sizeof u) == 0);
            }
    // A key change at a frame the script reads changes the cache key; one outside the window doesn't.
    const auto key = ev.nodeHash(knobs, ctx);
    knobs.setParamKey("focal", kFrame + kOff + 5, {50.0}, tc::graph::Interp::Linear);
    CHECK(ev.nodeHash(knobs, ctx) == key);
    knobs.setParamKey("focal", kFrame - 1, {36.0}, tc::graph::Interp::Linear);
    CHECK(ev.nodeHash(knobs, ctx) != key);
}

// The cleanup with a camera knob and project/unproject (tests/data/reproject_camera.tcx): the same
// pixels as the hand-written camera math up to rounding (the formulas group their operations
// differently, so occlusion and edge decisions could flip; measured: identical in float).
TEST_CASE("Reprojection with a camera knob and project/unproject matches the hand-written camera math", "[render][reproject][expr][camera]") {
    constexpr int W = 160, H = 90, kOff = 3;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    auto& ref = makeParamCleanup(g, scene, kOff);
    auto& cam = makeCameraCleanup(g, scene, kOff);
    const auto backend = tc::expr::kJitAvailable ? GENERATE(tc::expr::Backend::Interpreter, tc::expr::Backend::Jit)
                                                 : tc::expr::Backend::Interpreter;
    ref.setBackend(backend);
    cam.setBackend(backend);
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{double(kFrame)};
    const auto a = ev.readRegion(&ref, ctx, Box2i{0, 0, W, H});
    const auto b = ev.readRegion(&cam, ctx, Box2i{0, 0, W, H});
    REQUIRE(a.channels() == b.channels());
    int off = 0, covered = 0;
    double maxDiff = 0.0;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            covered += a.at(3, x, y) > 0.0f ? 1 : 0;
            double diff = 0.0;
            for (int c = 0; c < 4; ++c) diff = std::max(diff, double(std::fabs(a.at(c, x, y) - b.at(c, x, y))));
            if (diff > 1e-4) ++off;
            else maxDiff = std::max(maxDiff, diff);
        }
    INFO("pixels off: " << off << " of " << W * H << ", max diff of the others " << maxDiff);
    CHECK(covered > W * H / 2);
    CHECK(off <= W * H / 500);  // at most 0.2 %
    CHECK(maxDiff < 1e-5);
}

TEST_CASE("Reprojection cleanup in the DSL, interpreted, 320x180", "[!benchmark][render][reproject][expr]") {
    constexpr int W = 320, H = 180;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    auto& dsl = makeDslCleanup(g, scene, kOffset);
    tc::render::TileCache cache(512ull << 20);
    tc::render::Evaluator ev(cache, {1});
    const tc::graph::RenderContext ctx{double(kFrame)};

    const rp::Frames fr = rp::acquire(ev, scene, kFrame, kOffset, kFrame);  // renders the scene once
    tc::image::ImageBuffer out(Box2i{0, 0, W, H}, tc::image::rgbaChannels());
    int generation = 0;
    dsl.setBackend(tc::expr::Backend::Interpreter);
    BENCHMARK("Expression node (interpreter) via Evaluator::readRegion, 1 thread") {
        dsl.setUniform("generation", {double(++generation)});
        return ev.readRegion(&dsl, ctx, Box2i{0, 0, W, H}).at(0, 160, 90);
    };
    if (tc::expr::kJitAvailable) {
        dsl.setBackend(tc::expr::Backend::Jit);
        BENCHMARK("Expression node (JIT) via Evaluator::readRegion, 1 thread") {
            dsl.setUniform("generation", {double(++generation)});
            return ev.readRegion(&dsl, ctx, Box2i{0, 0, W, H}).at(0, 160, 90);
        };
        auto& builtin = makeDslCleanup(g, scene, kOffset, "reproject_sample.tcx");
        builtin.setBackend(tc::expr::Backend::Jit);
        BENCHMARK("Expression node (JIT), built-in bilinear read, 1 thread") {
            builtin.setUniform("generation", {double(++generation)});
            return ev.readRegion(&builtin, ctx, Box2i{0, 0, W, H}).at(0, 160, 90);
        };
    }
    BENCHMARK("hand-written kernel (hoisted), 1 thread") {
        rp::reprojectCleanup<true>(fr.in, W, H, 1, out);
        return out.at(0, 160, 90);
    };
}

TEST_CASE("Reprojection cleanup 1280x720, 20 samples/pixel", "[!benchmark][render][reproject]") {
    constexpr int W = 1280, H = 720;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    tc::render::TileCache cache(1ull << 30);  // 21 frames x 4 channels x 3.7 MB = 310 MB
    tc::render::Evaluator ev(cache, {1});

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

    if (tc::expr::kJitAvailable) {
        auto& dsl = makeDslCleanup(g, scene, kOffset);
        dsl.setBackend(tc::expr::Backend::Jit);
        int generation = 0;
        BENCHMARK("Expression node (JIT, tests/data/reproject.tcx) via Evaluator::readRegion, 1 thread") {
            dsl.setUniform("generation", {double(++generation)});
            return ev.readRegion(&dsl, ctx, Box2i{0, 0, W, H}).at(0, 640, 360);
        };
        auto& builtin = makeDslCleanup(g, scene, kOffset, "reproject_sample.tcx");
        BENCHMARK("Expression node (JIT, built-in bilinear read: reproject_sample.tcx), 1 thread") {
            builtin.setUniform("generation", {double(++generation)});
            return ev.readRegion(&builtin, ctx, Box2i{0, 0, W, H}).at(0, 640, 360);
        };
    }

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

    // The evaluator's scheduler (tiles in parallel, ViewNode tiles as 16-row strips), sharing the
    // cache: the scene stays cached, the output re-renders.
    for (int n : {6, threads}) {
        tc::render::Evaluator evN(cache, {n});
        const std::string label = std::to_string(n) + " threads (scheduler)";
        BENCHMARK("ReprojectCleanup node via Evaluator::readRegion, " + label) {
            cleanup.bumpGeneration();
            return evN.readRegion(&cleanup, ctx, Box2i{0, 0, W, H}).at(0, 640, 360);
        };
        if (tc::expr::kJitAvailable) {
            auto& dsl = makeDslCleanup(g, scene, kOffset);
            auto& builtin = makeDslCleanup(g, scene, kOffset, "reproject_sample.tcx");
            dsl.setBackend(tc::expr::Backend::Jit);
            builtin.setBackend(tc::expr::Backend::Jit);
            int generation = 1000 * n;
            BENCHMARK("Expression node (JIT, reproject.tcx), " + label) {
                dsl.setUniform("generation", {double(++generation)});
                return evN.readRegion(&dsl, ctx, Box2i{0, 0, W, H}).at(0, 640, 360);
            };
            BENCHMARK("Expression node (JIT, built-in bilinear read), " + label) {
                builtin.setUniform("generation", {double(++generation)});
                return evN.readRegion(&builtin, ctx, Box2i{0, 0, W, H}).at(0, 640, 360);
            };
            // The same with the cameras as knobs read at other frames (reproject_params.tcx).
            auto& knobs = makeParamCleanup(g, scene, kOffset);
            knobs.setBackend(tc::expr::Backend::Jit);
            knobs.declareUniform("generation", tc::expr::Type::intType());  // re-render without changing the result
            BENCHMARK("Expression node (JIT, cameras as knobs: param@(f)), " + label) {
                knobs.setUniform("generation", {double(++generation)});
                return evN.readRegion(&knobs, ctx, Box2i{0, 0, W, H}).at(0, 640, 360);
            };
            // A camera knob with project/unproject (reproject_camera.tcx).
            auto& camera = makeCameraCleanup(g, scene, kOffset);
            camera.setBackend(tc::expr::Backend::Jit);
            camera.declareUniform("generation", tc::expr::Type::intType());
            BENCHMARK("Expression node (JIT, camera knob: project/unproject), " + label) {
                camera.setUniform("generation", {double(++generation)});
                return evN.readRegion(&camera, ctx, Box2i{0, 0, W, H}).at(0, 640, 360);
            };
        }
    }
}

TEST_CASE("Reprojection in the DSL: one thread and all threads give the same pixels", "[render][reproject][expr][threads]") {
    // 320x180 is 2 tiles: with strips, 12 work items per tile, so threads really share tiles.
    constexpr int W = 320, H = 180, kOff = 3;
    tc::graph::Graph g;
    auto& scene = g.create<rp::SceneRender>(W, H, kFrame);
    auto& dsl = makeDslCleanup(g, scene, kOff, "reproject_sample.tcx");
    const auto backend = tc::expr::kJitAvailable ? GENERATE(tc::expr::Backend::Interpreter, tc::expr::Backend::Jit)
                                                 : tc::expr::Backend::Interpreter;
    dsl.setBackend(backend);
    INFO((backend == tc::expr::Backend::Jit ? "JIT" : "interpreter"));
    const tc::graph::RenderContext ctx{double(kFrame)};
    tc::render::TileCache c1(256ull << 20), cN(256ull << 20);
    tc::render::Evaluator serial(c1, {1}), parallel(cN);
    const auto a = serial.readRegion(&dsl, ctx, Box2i{0, 0, W, H});
    const auto b = parallel.readRegion(&dsl, ctx, Box2i{0, 0, W, H});
    for (int c = 0; c < 4; ++c)
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const float u = a.at(c, x, y), v = b.at(c, x, y);
                REQUIRE(std::memcmp(&u, &v, sizeof(float)) == 0);
            }
}
