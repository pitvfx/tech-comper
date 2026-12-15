#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstring>
#include <vector>
#include <cmath>
#include <fstream>
#include <iterator>
#include <string>

#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "fixtures/constant.h"

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;

// Feedback (2026-12-10): an Expression reading its own output at earlier frames,
// `feedback prev start 1001;`.

namespace {

// rgba = (x, y, frame, 1).
class Ramp final : public tc::graph::Node {
public:
    explicit Ramp(Box2i rod) : Node(0), rod_(rod) {}
    std::string_view typeName() const override { return "test.FeedbackRamp"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return rod_; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return tc::image::rgbaChannels(); }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(rod_); }
    void renderTile(const RenderContext& ctx, std::span<const tc::image::ImageBuffer>, tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) {
                out.at(0, x, y) = float(x);
                out.at(1, x, y) = float(y);
                out.at(2, x, y) = float(ctx.frame);
                out.at(3, x, y) = 1.0f;
            }
    }

private:
    Box2i rod_;
};

std::string errorsOf(const tc::expr::Diagnostics& d) {
    std::string out;
    for (const auto& i : d)
        if (i.severity == tc::expr::Diagnostic::Severity::Error) out += i.message + "\n";
    return out;
}

bool sameBits(const tc::image::ImageBuffer& a, const tc::image::ImageBuffer& b) {
    if (a.bounds() != b.bounds() || a.channels() != b.channels()) return false;
    for (int c = 0; c < a.channelCount(); ++c)
        for (int y = a.bounds().y1; y < a.bounds().y2; ++y)
            if (std::memcmp(a.row(c, y), b.row(c, y), sizeof(float) * std::size_t(a.bounds().width())) != 0) return false;
    return true;
}

}  // namespace

TEST_CASE("Feedback: a counter reaches frames far from its start without recursing", "[feedback][expr][node]") {
    tc::graph::Graph g;
    auto& e = g.create<Expression>();
    e.setFormat(Box2i{0, 0, 40, 30});
    REQUIRE(errorsOf(e.setSource("feedback prev start 1;\nreturn prev(x, y, frame - 1) + vec4(1.0);")).empty());
    REQUIRE(e.readsItself());
    tc::render::TileCache cache{256ull << 20};
    tc::render::Evaluator ev{cache};
    // Frame f counts f frames from the start (frame 0, before it, reads 0).
    for (const auto backend : {tc::expr::Backend::Interpreter, tc::expr::Backend::Jit}) {
        if (backend == tc::expr::Backend::Jit && !e.program()->jit) continue;
        e.setBackend(backend);
        cache.clear();
        CHECK(ev.sample(e, RenderContext{1.0}, 3, 4, "rgba.red") == 1.0f);
        CHECK(ev.sample(e, RenderContext{50.0}, 3, 4, "rgba.red") == 50.0f);
        CHECK(ev.sample(e, RenderContext{3000.0}, 39, 29, "rgba.green") == 3000.0f);  // 3000 frames deep, cold from frame 50
        CHECK(ev.sample(e, RenderContext{-4.0}, 3, 4, "rgba.red") == 1.0f);          // before the start: prev reads 0
    }
    // The state stays pinned: 3000 frames x 4 channels of 40x30 are in the cache whatever its budget.
    CHECK(cache.pinnedBytes() > 0);
    ev.releaseFeedback(&e);
    CHECK(cache.pinnedBytes() == 0);
}

TEST_CASE("Feedback: neighbour reads move the state; regions, threads and sampled renders agree", "[feedback][expr][node][threads]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>(Box2i{-10, -5, 300, 280});  // two tiles each way, negative coordinates
    auto& e = g.create<Expression>();
    e.setInput("A", &ramp);
    // At the start, the plate; after it, the previous frame moved right by one pixel (the left
    // edge clamps), plus a little of the plate.
    REQUIRE(errorsOf(e.setSource("input A;\nfeedback prev start 10;\n"
                                 "if (frame == 10) return A(x, y);\n"
                                 "return prev(x - 1, y, frame - 1) * 0.9 + A(x, y) * 0.1;"))
                .empty());
    const Box2i rod{-10, -5, 300, 280};
    // The reference: frame by frame, by hand.
    std::vector<float> state(std::size_t(rod.area()));
    auto at = [&](std::vector<float>& s, int x, int y) -> float& { return s[std::size_t((y - rod.y1) * rod.width() + (x - rod.x1))]; };
    for (int y = rod.y1; y < rod.y2; ++y)
        for (int x = rod.x1; x < rod.x2; ++x) at(state, x, y) = float(x);
    for (int f = 11; f <= 40; ++f) {
        std::vector<float> next(state.size());
        for (int y = rod.y1; y < rod.y2; ++y)
            for (int x = rod.x1; x < rod.x2; ++x) {
                volatile float a = at(state, std::max(x - 1, rod.x1), y) * 0.9f;  // rounded: no FMA, as the kernel
                volatile float b = float(x) * 0.1f;
                at(next, x, y) = a + b;
            }
        state = std::move(next);
    }
    tc::render::TileCache cache{512ull << 20};
    tc::render::Evaluator ev{cache};
    tc::render::Evaluator one{cache, tc::render::EvaluatorOptions{1}};
    // A small region at frame 40, cold: its earlier frames render only what it needs (growing to
    // the left by a pixel per frame).
    const Box2i region{250, 100, 262, 108};
    const auto small = ev.readRegion(&e, RenderContext{40.0}, region);
    for (int y = region.y1; y < region.y2; ++y)
        for (int x = region.x1; x < region.x2; ++x) REQUIRE(small.at(0, x, y) == at(state, x, y));
    // The whole frame, on many threads and on one, both backends: the same bits.
    const auto full = ev.readRegion(&e, RenderContext{40.0}, rod);
    for (int y = rod.y1; y < rod.y2; y += 7)
        for (int x = rod.x1; x < rod.x2; x += 5) REQUIRE(full.at(0, x, y) == at(state, x, y));
    for (const auto backend : {tc::expr::Backend::Interpreter, tc::expr::Backend::Jit}) {
        if (backend == tc::expr::Backend::Jit && !e.program()->jit) continue;
        e.setBackend(backend);
        cache.clear();
        CHECK(sameBits(full, one.readRegion(&e, RenderContext{40.0}, rod)));
        cache.clear();
        CHECK(sameBits(full, ev.readRegion(&e, RenderContext{40.0}, rod)));
    }
    // Sampled (a viewer zoomed out): the samples are the full render's pixels.
    cache.clear();
    const auto sampled = ev.sampled(&e, RenderContext{40.0}, rod, 4);
    const Box2i sb = sampled.bounds();
    for (int j = sb.y1; j < sb.y2; ++j)
        for (int i = sb.x1; i < sb.x2; ++i) REQUIRE(sampled.at(0, i, j) == full.at(0, i * 4, j * 4));
}

TEST_CASE("Feedback: an edit at a frame re-renders from there; earlier frames stay", "[feedback][expr][node][cache]") {
    tc::graph::Graph g;
    auto& e = g.create<Expression>();
    e.setFormat(Box2i{0, 0, 8, 8});
    REQUIRE(errorsOf(e.setSource("param float add = 1.0;\nparam int s = 5;\nfeedback prev start s;\n"
                                 "return prev(x, y, frame - 1) + vec4(add);"))
                .empty());
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};
    CHECK(ev.sample(e, RenderContext{20.0}, 1, 1, "rgba.red") == 16.0f);  // frames 5 .. 20
    // add keyed: 1 until frame 12, 3 from 13 on (constant keys).
    e.setParamKey("add", 1.0, {1.0}, tc::graph::Interp::Constant);
    e.setParamKey("add", 13.0, {3.0}, tc::graph::Interp::Constant);
    CHECK(ev.sample(e, RenderContext{12.0}, 1, 1, "rgba.red") == 8.0f);
    CHECK(ev.sample(e, RenderContext{20.0}, 1, 1, "rgba.red") == 8.0f + 8.0f * 3.0f);
    CHECK(ev.cached(&e, RenderContext{11.0}, Box2i{0, 0, 8, 8}, tc::image::rgbaChannels()));
    // The start as a knob: from frame 15 now.
    e.setParam("s", {15.0});
    CHECK(ev.sample(e, RenderContext{20.0}, 1, 1, "rgba.red") == 18.0f);
}

TEST_CASE("Feedback: only earlier frames, a start, and not in scatters", "[feedback][expr]") {
    auto errors = [](const std::string& src) {
        const auto r = tc::expr::compile(src, {});
        return errorsOf(r.diagnostics);
    };
    CHECK(errors("feedback prev start 1;\nreturn prev(x, y, frame - 2) + prev(x + 3, y, frame - 1);").empty());
    CHECK(errors("feedback prev start 1;\nreturn prev(x, y);").find("only be read at earlier frames") != std::string::npos);
    CHECK(errors("feedback prev start 1;\nreturn prev(x, y, frame + 1);").find("frame + 1") != std::string::npos);
    CHECK(errors("feedback prev start 1;\nreturn prev(x, y, x);").find("fixed earlier frame") != std::string::npos);
    CHECK(errors("feedback prev;\nreturn vec4(0.0);").find("needs the frame it starts at") != std::string::npos);
    CHECK(errors("feedback prev start q;\nreturn vec4(0.0);").find("not a param") != std::string::npos);
    CHECK(errors("input A;\nfeedback prev start 1;\nwrite(x, y, prev(x, y, frame - 1));").find("scatter") != std::string::npos);
    CHECK(errors("feedback prev start 1;\nreturn in;").find("'in'") != std::string::npos);  // the feedback isn't the first input
    CHECK(errors("input A;\nfeedback prev start 1;\nreturn connected(prev) ? in : vec4(0.0);").find("own output") != std::string::npos);
    // Declared anywhere among the inputs, it is the last slot (and no node input).
    const auto r = tc::expr::compile("feedback prev start -3 max 4;\ninput A;\nreturn A(x, y) + prev(x, y, frame - 1);", {});
    REQUIRE(r.ok());
    CHECK(r.program->feedback == 1);
    CHECK(r.program->feedbackStart.constant == -3);
    tc::graph::Graph g;
    auto& e = g.create<Expression>();
    REQUIRE(errorsOf(e.setSource("feedback prev start 1;\ninput A;\nreturn A(x, y) + prev(x, y, frame - 1);")).empty());
    CHECK(e.inputCount() == 1);
    CHECK(e.inputLabel(0) == "A");
}

namespace {
// A Ramp whose hash follows a file on disk (as Read's does).
class FileRamp final : public tc::graph::Node {
public:
    FileRamp() : Node(0) {}
    std::string_view typeName() const override { return "test.FileRamp"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return {0, 0, 8, 8}; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return tc::image::rgbaChannels(); }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(1); }
    bool hashFollowsFiles() const override { return true; }
    void renderTile(const RenderContext&, std::span<const tc::image::ImageBuffer>, tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int c = 0; c < 4; ++c)
            for (int y = b.y1; y < b.y2; ++y)
                for (int x = b.x1; x < b.x2; ++x) out.at(c, x, y) = 1.0f;
    }
};
}  // namespace

TEST_CASE("Feedback keys are kept across requests until anything changes", "[feedback]") {
    tc::graph::Graph g;
    auto& gen = g.create<Expression>();
    gen.setFormat(Box2i{0, 0, 8, 8});
    REQUIRE(errorsOf(gen.setSource("param float level = 1.0;\nout = vec4(level);")).empty());
    auto& acc = g.create<Expression>();
    REQUIRE(errorsOf(acc.setSource("input src;\nfeedback prev start 1;\nparam float decay = 0.5;\nout = src(x, y) + prev(x, y, frame - 1) * decay;")).empty());
    REQUIRE(g.connect(acc, 0, &gen));
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    auto fresh = [&](double f) {  // the key from scratch
        tc::render::TileCache c(16ull << 20);
        tc::render::Evaluator e(c);
        e.releaseFeedback(&acc);
        // A new evaluator keeps nothing yet: its first request hashes the whole chain.
        REQUIRE(e.keptFeedbackKeys(&acc) == 0);
        return e.nodeHash(acc, RenderContext{f});
    };
    const auto k200 = ev.nodeHash(acc, RenderContext{200.0});
    CHECK(ev.keptFeedbackKeys(&acc) >= 200);
    CHECK(ev.nodeHash(acc, RenderContext{200.0}) == k200);
    CHECK(fresh(200.0) == k200);
    CHECK(ev.nodeHash(acc, RenderContext{150.0}) == fresh(150.0));

    // A setter (through the graph's edit guard): the kept keys go, the new ones are right.
    acc.setParam("decay", {0.25});
    CHECK(ev.keptFeedbackKeys(&acc) == 0);
    const auto a = ev.nodeHash(acc, RenderContext{200.0});
    CHECK(a != k200);
    CHECK(a == fresh(200.0));
    // A knob edited directly upstream (no aboutToChange): still seen.
    gen.knob("level")->setValue(0, 2.0);
    const auto b = ev.nodeHash(acc, RenderContext{200.0});
    CHECK(b != a);
    CHECK(b == fresh(200.0));
    // A connection.
    auto& other = g.create<Expression>();
    other.setFormat(Box2i{0, 0, 8, 8});
    REQUIRE(errorsOf(other.setSource("out = vec4(3.0);")).empty());
    (void)ev.nodeHash(acc, RenderContext{200.0});
    REQUIRE(g.connect(acc, 0, &other));
    const auto c = ev.nodeHash(acc, RenderContext{200.0});
    CHECK(c != b);
    CHECK(c == fresh(200.0));
    // The pixels after the edits are the fresh ones.
    {
        tc::render::TileCache c2(16ull << 20);
        tc::render::Evaluator e2(c2);
        CHECK(sameBits(ev.readRegion(&acc, RenderContext{30.0}, Box2i{0, 0, 8, 8}), e2.readRegion(&acc, RenderContext{30.0}, Box2i{0, 0, 8, 8})));
    }

    // Upstream that follows files: not kept (a file may change without an edit).
    FileRamp& file = g.create<FileRamp>();
    REQUIRE(g.connect(acc, 0, &file));
    (void)ev.nodeHash(acc, RenderContext{100.0});
    CHECK(ev.keptFeedbackKeys(&acc) == 0);
}

TEST_CASE("Feedback 1080p: the next frame of an accumulation, and keys 1000 frames deep", "[!benchmark][feedback]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>(Box2i{0, 0, 1920, 1080});
    auto& e = g.create<Expression>();
    e.setInput("A", &ramp);
    // A running average of the plate (a temporal smoothing), and the same without the feedback.
    REQUIRE(errorsOf(e.setSource("input A;\nfeedback prev start 1;\nreturn lerp(prev(x, y, frame - 1), A(x, y), 0.1);")).empty());
    auto& plain = g.create<Expression>();
    plain.setInput("A", &ramp);
    REQUIRE(errorsOf(plain.setSource("input A;\nreturn lerp(A(x, y, frame - 1), A(x, y), 0.1);")).empty());
    tc::render::TileCache cache{4ull << 30};
    tc::render::Evaluator ev{cache};
    const Box2i all{0, 0, 1920, 1080};
    (void)ev.view(&e, RenderContext{1000.0}, all);  // frames 1 .. 1000 simulated
    double f = 1000.0;
    BENCHMARK("feedback: the next frame (the previous one cached)") {
        f += 1.0;
        return ev.view(&e, RenderContext{f}, all);
    };
    double p = 0.0;
    (void)ev.view(&ramp, RenderContext{p}, all);
    BENCHMARK("the same script reading the plate's previous frame (cached)") {
        p += 1.0;
        (void)ev.view(&ramp, RenderContext{p}, all);  // its next frame cached first, as feedback's previous one
        return ev.view(&plain, RenderContext{p}, all);
    };
    BENCHMARK("feedback: a cached frame 1000 frames from the start (the keys)") { return ev.view(&e, RenderContext{1000.0}, all); };
    BENCHMARK("plain: a cached frame") { return ev.view(&plain, RenderContext{p}, all); };
}

TEST_CASE("Feedback: the ink splatter example spreads to its area in its duration", "[feedback][expr][node]") {
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/../../examples/scripts/ink_splatter.tcx");
    REQUIRE(file);
    const std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const double cx = 64.0, cy = 64.0;
    double rx = 40.0, ry = 40.0, turns = 0.0;  // the area
    // The area's radius along the line from the centre through (px, py).
    auto edge = [&](double px, double py) {
        const double dx = px - cx, dy = py - cy, d = std::hypot(dx, dy);
        if (d == 0.0) return std::min(rx, ry);
        const double a = turns * 6.283185307179586;
        const double ux = (dx * std::cos(a) + dy * std::sin(a)) / d / rx, uy = (dy * std::cos(a) - dx * std::sin(a)) / d / ry;
        return 1.0 / std::hypot(ux, uy);
    };
    // Inked pixels further than `far` past the area's edge and missing ones more than `near` inside
    // it (pixels; 1e9: no check), at frame f.
    auto run = [&](int mode, double f, double near, double far, int& missing, int& beyond, double& total) {
        tc::graph::Graph g;
        auto& e = g.create<Expression>();
        e.setFormat(Box2i{0, 0, 128, 128});
        REQUIRE(errorsOf(e.setSource(source)).empty());
        e.setParam("area", {cx, cy, rx, ry, turns});
        e.setParam("duration", {10.0});
        e.setParam("start", {3.0});
        e.setParam("detail", {0.01});
        e.setParam("fit_to", {double(mode)});
        tc::render::TileCache cache{64ull << 20};
        tc::render::Evaluator ev{cache};
        const auto img = ev.readRegion(&e, RenderContext{f}, Box2i{0, 0, 128, 128});
        missing = beyond = 0;
        total = 0.0;
        for (int y = 0; y < 128; ++y)
            for (int x = 0; x < 128; ++x) {
                const double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy), r = edge(x + 0.5, y + 0.5), a = img.at(3, x, y);
                total += a;
                if (d < r - near && a < 0.5) ++missing;
                if (d > r + far && a > 0.5) ++beyond;
            }
    };
    int missing = 0, beyond = 0;
    double a1 = 0, a4 = 0, a8 = 0, a12 = 0, a20 = 0;
    run(2, 1.0, 1e9, 1e9, missing, beyond, a1);
    run(2, 4.0, 1e9, 1e9, missing, beyond, a4);
    run(2, 8.0, 1e9, 1e9, missing, beyond, a8);
    run(2, 12.0, 1e9, 1e9, missing, beyond, a12);
    run(2, 20.0, 1e9, 1e9, missing, beyond, a20);
    CHECK(a1 > 20.0);  // the dot
    CHECK(a4 > a1);
    CHECK(a8 > a4);
    CHECK(a12 > a8);
    CHECK(a20 == a12);  // done after the duration (counted from first + 1)
    // The time falloff (2.5): a fifth of the time (frame 4) covers more than 15% of the area (a constant
    // speed would cover 4%).
    CHECK(a4 - a1 > (a12 - a1) * 0.15);
    // Max: nothing past the edge; Min: everything within it inked.
    run(1, 12.0, 1e9, 3.0, missing, beyond, a12);
    CHECK(beyond == 0);
    run(0, 12.0, 5.0, 1e9, missing, beyond, a12);
    CHECK(missing == 0);
    // An ellipse, turned: the ink follows its shape (wide along its long axis, narrow across).
    rx = 50.0, ry = 20.0, turns = 0.125;
    run(1, 12.0, 1e9, 3.0, missing, beyond, a12);
    CHECK(beyond == 0);
    run(0, 12.0, 5.0, 1e9, missing, beyond, a12);
    CHECK(missing == 0);
}

TEST_CASE("Feedback: over the pin budget the state thins to checkpoints, and frames stay right", "[feedback][expr][node][cache]") {
    tc::graph::Graph g;
    auto& e = g.create<Expression>();
    e.setFormat(Box2i{0, 0, 64, 64});  // one tile, 4 channels: 64 KB per frame
    // Reads two frames back, so checkpoints keep two frames in a row.
    REQUIRE(errorsOf(e.setSource("feedback prev start 1;\nreturn prev(x, y, frame - 1) + prev(x, y, frame - 2) * 0.0 + vec4(1.0);")).empty());
    CHECK(e.readsItselfDepth() == 2);
    tc::render::TileCache cache{64ull << 20};
    cache.setPinBudget(40 * 64 * 64 * 4 * 4);  // 40 frames
    tc::render::Evaluator ev{cache};
    for (int f = 1; f <= 400; ++f) REQUIRE(ev.sample(e, RenderContext{double(f)}, 5, 5, "rgba.red") == float(f));
    CHECK(cache.pinnedBytes() <= cache.pinBudget());
    // Going back: frames from checkpoints (or the ordinary tiles thinned ones became).
    cache.setPinBudget(0);  // nothing more than the recent frames
    CHECK(ev.sample(e, RenderContext{401.0}, 5, 5, "rgba.red") == 401.0f);
    CHECK(cache.pinnedBytes() <= 3 * 64 * 64 * 4 * 4);
    cache.setPinBudget(40 * 64 * 64 * 4 * 4);
    for (int f : {250, 37, 399, 3}) CHECK(ev.sample(e, RenderContext{double(f)}, 5, 5, "rgba.red") == float(f));
}

TEST_CASE("Feedback: the particles example emits along its emitter path and keeps a trail", "[feedback][expr][node]") {
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/../../examples/scripts/particles.tcx");
    REQUIRE(file);
    const std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    tc::graph::Graph g;
    auto& e = g.create<Expression>();
    e.setFormat(Box2i{0, 0, 160, 90});
    REQUIRE(errorsOf(e.setSource(source)).empty());
    // The emitter: a square path through the frame (8 numbers a point: x y, handles, width, feather).
    const std::vector<double> path{20, 20, 0, 0, 0, 0, 1, 0, 140, 20, 0, 0, 0, 0, 1, 0,
                                   140, 70, 0, 0, 0, 0, 1, 0, 20, 70, 0, 0, 0, 0, 1, 0};
    e.setParamPath("emitter", path, true);
    e.setParam("count", {24.0});
    e.setParam("life", {20.0});
    e.setParam("cycle", {40.0});
    e.setParam("size", {24.0});
    e.setParam("sprite_side", {32.0});
    // Three sprites: solid squares (the particle box reads them where it covers the pixel).
    tc::fixtures::Constant* sprite[3];
    const std::array<float, 4> colours[3] = {{1.0f, 0.4f, 0.1f, 1.0f}, {0.2f, 0.8f, 1.0f, 1.0f}, {0.9f, 0.9f, 0.2f, 1.0f}};
    // The sprites input array grows as elements are connected.
    const std::string names[3] = {"sprites[0]", "sprites[1]", "sprites[2]"};
    for (int k = 0; k < 3; ++k) {
        sprite[k] = &g.create<tc::fixtures::Constant>(Box2i{0, 0, 32, 32}, colours[k]);
        e.setInput(names[k], sprite[k]);
    }
    REQUIRE(e.inputLabel(3) == "sprites[2]");
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};
    // Pixels with particles (alpha) at frame f.
    auto covered = [&](double f) {
        const auto img = ev.readRegion(&e, RenderContext{f}, Box2i{0, 0, 160, 90});
        int n = 0;
        for (int y = 0; y < 90; ++y)
            for (int x = 0; x < 160; ++x) n += img.at(3, x, y) > 0.05f;
        return n;
    };
    const int at10 = covered(10.0), at30 = covered(30.0);
    CHECK(at10 > 200);  // particles are on the frame
    CHECK(at30 > 200);
    // The trail keeps what was there: frame 2 has the old pixels that decay (feedback), so the
    // image is not the same as a fresh frame (no history) would be.
    const auto a = ev.readRegion(&e, RenderContext{10.0}, Box2i{0, 0, 160, 90});
    const auto b = ev.readRegion(&e, RenderContext{11.0}, Box2i{0, 0, 160, 90});
    int changed = 0;
    for (int y = 0; y < 90; ++y)
        for (int x = 0; x < 160; ++x) changed += std::fabs(a.at(3, x, y) - b.at(3, x, y)) > 1e-4f;
    CHECK(changed > 100);  // the particles move from frame to frame

    // A long trail doesn't build up: everything is composited over, so no pixel gets brighter
    // than the brightest sprite (1.0).
    e.setParam("trail", {0.99});
    float brightest = 0.0f;
    for (double f : {40.0, 60.0}) {
        const auto img = ev.readRegion(&e, RenderContext{f}, Box2i{0, 0, 160, 90});
        for (int c = 0; c < 4; ++c)
            for (int y = 0; y < 90; ++y)
                for (int x = 0; x < 160; ++x) brightest = std::max(brightest, img.at(c, x, y));
    }
    CHECK(brightest <= 1.0f + 1e-5f);
    CHECK(brightest > 0.5f);
    e.setParam("trail", {0.93});
    // Without sprites (or with some missing) the particles are soft dots, not black.
    for (int k = 2; k >= 0; --k) e.setInput(names[k], nullptr);
    CHECK(covered(10.0) > 200);
    e.setInput(names[1], sprite[1]);
    CHECK(covered(10.0) > 200);

    // Emission starts at the first frame, at the start of the path: an open path along the bottom,
    // left to right, slow particles. At frame 4 every particle is near the left end (it was at the
    // right end before: particles born before the first frame wrapped to the end of the path).
    const std::vector<double> line{10, 20, 0, 0, 0, 0, 1, 0, 150, 20, 0, 0, 0, 0, 1, 0};
    e.setParamPath("emitter", line, false);
    e.setParam("speed", {0.5});
    e.setParam("gravity", {0.0});
    e.setParam("trail", {0.0});
    {
        const auto img = ev.readRegion(&e, RenderContext{4.0}, Box2i{0, 0, 160, 90});
        int left = 0, right = 0;
        for (int y = 0; y < 90; ++y)
            for (int x = 0; x < 160; ++x)
                if (img.at(3, x, y) > 0.05f) ++(x < 60 ? left : right);
        CHECK(left > 50);
        CHECK(right == 0);
    }
    CHECK(covered(1.0) == 0);  // nothing is born before the first frame
    // Cycle off: the emitter goes along the path once (40 frames), so by frame 70 every particle
    // (life 20) is gone; on, it starts again at the path's start.
    REQUIRE(e.knob("repeat")->hints().typeName == "bool");
    CHECK(covered(70.0) > 50);
    e.setParam("repeat", {0.0});
    CHECK(covered(30.0) > 50);
    CHECK(covered(70.0) == 0);
}
