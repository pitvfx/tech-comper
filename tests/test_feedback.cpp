#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstring>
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

TEST_CASE("Feedback: the ink splatter example compiles and spreads", "[feedback][expr][node]") {
    tc::graph::Graph g;
    auto& e = g.create<Expression>();
    e.setFormat(Box2i{0, 0, 96, 64});
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/../../examples/scripts/ink_splatter.tcx");
    REQUIRE(file);
    const std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    REQUIRE(errorsOf(e.setSource(source)).empty());
    e.setParam("center", {48.0, 32.0});
    e.setParam("radius", {4.0});
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};
    auto inked = [&](double f) {
        const auto img = ev.readRegion(&e, RenderContext{f}, Box2i{0, 0, 96, 64});
        double sum = 0.0;
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 96; ++x) sum += img.at(3, x, y);
        return sum;
    };
    const double a1 = inked(1.0), a10 = inked(10.0), a30 = inked(30.0);
    CHECK(a1 > 30.0);
    CHECK(a10 > a1);
    CHECK(a30 > a10);  // ink only spreads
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
