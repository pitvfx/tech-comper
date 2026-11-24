#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <vector>

#include "tc/graph/graph.h"
#include "tc/render/evaluator.h"
#include "tc/render/parallel.h"

using tc::core::Box2i;
using tc::graph::RenderContext;

// The evaluator with several threads. Render code here runs on worker threads, so it never uses
// Catch2 assertions: it records what happened and the test thread checks.
namespace {

// v = x + 10000 * y + frame / 8. Counts renders per (frame, tile box): any count above 1 is a
// tile rendered twice.
class CountingRamp final : public tc::graph::Node {
public:
    explicit CountingRamp(Box2i rod) : Node(0), rod_(rod) {}
    std::string_view typeName() const override { return "test.CountingRamp"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return rod_; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return {"v"}; }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(rod_); }
    void renderTile(const RenderContext& ctx, std::span<const tc::image::ImageBuffer>,
                    tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        {
            std::lock_guard lock(mutex);
            ++renders[{ctx.frame, b.x1, b.y1}];
        }
        if (failuresLeft > 0 && failuresLeft-- > 0) throw std::runtime_error("file went missing");
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) out.at(0, x, y) = float(x + 10000 * y) + float(ctx.frame) / 8.0f;
    }

    int maxRendersOfOneTile() const {
        int m = 0;
        for (const auto& [k, n] : renders) m = std::max(m, n);
        return m;
    }
    int totalRenders() const {
        int t = 0;
        for (const auto& [k, n] : renders) t += n;
        return t;
    }

    mutable std::mutex mutex;
    mutable std::map<std::tuple<double, int, int>, int> renders;
    mutable std::atomic<int> failuresLeft{0};

private:
    Box2i rod_;
};

// out = in0 + in1 at the same pixel: with both inputs on the same upstream, a diamond.
class Add final : public tc::graph::Node {
public:
    Add() : Node(2) {}
    std::string_view typeName() const override { return "test.Add"; }
    Box2i getRegionOfDefinition(const RenderContext& ctx) const override { return input(0)->getRegionOfDefinition(ctx); }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    void renderTile(const RenderContext&, std::span<const tc::image::ImageBuffer> in,
                    tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) out.at(0, x, y) = in[0].at(0, x, y) + in[1].at(0, x, y);
    }
};

// out(x, y) = in(x + 37, y) at the same frame: input tiles shared by neighbouring output tiles.
class Shift final : public tc::graph::Node {
public:
    Shift() : Node(1) {}
    std::string_view typeName() const override { return "test.Shift"; }
    Box2i getRegionOfDefinition(const RenderContext& ctx) const override { return input(0)->getRegionOfDefinition(ctx); }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    std::vector<Box2i> getRegionsOfInterest(const RenderContext&, const Box2i& roi) const override {
        return {roi.translated(37, 0)};
    }
    void renderTile(const RenderContext&, std::span<const tc::image::ImageBuffer> in,
                    tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        const Box2i& ib = in[0].bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) out.at(0, x, y) = x + 37 < ib.x2 ? in[0].at(0, x + 37, y) : 0.0f;
    }
};

// Sum over frames f-3 .. f+3 of a views input: every output tile reads the same 7 frames.
class FrameWindow final : public tc::graph::ViewNode {
public:
    FrameWindow() : ViewNode(1) {}
    std::string_view typeName() const override { return "test.FrameWindow"; }
    Box2i getRegionOfDefinition(const RenderContext& ctx) const override { return input(0)->getRegionOfDefinition(ctx); }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    std::optional<tc::graph::FramesNeeded> getFramesNeeded(const RenderContext& ctx) const override {
        std::vector<double> f;
        for (int d = -3; d <= 3; ++d) f.push_back(ctx.frame + d);
        return tc::graph::FramesNeeded{f};
    }
    std::vector<Box2i> getRegionsOfInterest(const RenderContext& ctx, const Box2i&) const override {
        return {getRegionOfDefinition(ctx)};  // as an unbounded gather would
    }
    void renderTileViews(const RenderContext&, std::span<const tc::image::TileView> in,
                         tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) {
                float s = 0;
                for (const auto& v : in) s += v.at(0, x, y);
                out.at(0, x, y) = s;
            }
    }
};

constexpr Box2i kRod{-100, -30, 1200, 700};  // 6 x 4 tiles, negative coordinates

float ramp(int x, int y, double frame) { return float(x + 10000 * y) + float(frame) / 8.0f; }

}  // namespace

TEST_CASE("Evaluator: the thread count is an option", "[render][threads]") {
    tc::render::TileCache cache(64 << 20);
    CHECK(tc::render::Evaluator(cache, {1}).threads() == 1);
    if (tc::render::kThreadsAvailable)
        CHECK(tc::render::Evaluator(cache).threads() == int(std::thread::hardware_concurrency()));
}

TEST_CASE("Evaluator: every tile renders once when many threads pull overlapping regions", "[render][threads]") {
    tc::graph::Graph g;
    auto& src = g.create<CountingRamp>(kRod);
    auto& shift = g.create<Shift>();
    shift.setInput(0, &src);
    auto& add = g.create<Add>();  // a diamond: src directly, and src through shift
    add.setInput(0, &src);
    add.setInput(1, &shift);
    auto& window = g.create<FrameWindow>();
    window.setInput(0, &add);

    tc::render::TileCache cache(1ull << 30);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx{10.0};

    // 8 callers at once, each asking for an overlapping region of the window node at frame 10
    // (which needs frames 7..13 of everything upstream).
    std::vector<tc::image::ImageBuffer> results(8);
    std::vector<std::thread> callers;
    for (int t = 0; t < 8; ++t)
        callers.emplace_back([&, t] { results[std::size_t(t)] = ev.readRegion(&window, ctx, Box2i{-100 + 40 * t, -30, 1000 + 25 * t, 600}); });
    for (auto& c : callers) c.join();

    CHECK(src.maxRendersOfOneTile() == 1);
    CHECK(src.totalRenders() == 7 * 6 * 4);  // 7 frames x 24 tiles, nothing more
    for (int t = 0; t < 8; ++t) {
        const auto& r = results[std::size_t(t)];
        for (int y : {-30, 0, 255, 256, 599})
            for (int x = r.bounds().x1; x < r.bounds().x2; x += 97) {
                float want = 0;
                for (int d = -3; d <= 3; ++d) {
                    const double f = 10.0 + d;
                    want += ramp(x, y, f) + (x + 37 < kRod.x2 ? ramp(x + 37, y, f) : 0.0f);
                }
                REQUIRE(r.at(0, x, y) == want);
            }
    }
}

TEST_CASE("Evaluator: one thread and all threads give the same pixels", "[render][threads]") {
    tc::graph::Graph g;
    auto& src = g.create<CountingRamp>(kRod);
    auto& shift = g.create<Shift>();
    shift.setInput(0, &src);
    auto& window = g.create<FrameWindow>();
    window.setInput(0, &shift);
    const RenderContext ctx{3.0};

    tc::render::TileCache c1(1ull << 30), cN(1ull << 30);
    tc::render::Evaluator serial(c1, {1}), parallel(cN);
    const auto a = serial.readRegion(&window, ctx, kRod);
    const auto b = parallel.readRegion(&window, ctx, kRod);
    for (int y = kRod.y1; y < kRod.y2; ++y)
        for (int x = kRod.x1; x < kRod.x2; ++x) REQUIRE(a.at(0, x, y) == b.at(0, x, y));
}

TEST_CASE("Evaluator: a render that throws reaches the caller; the next request renders again", "[render][threads]") {
    tc::graph::Graph g;
    auto& src = g.create<CountingRamp>(kRod);
    auto& window = g.create<FrameWindow>();
    window.setInput(0, &src);
    tc::render::TileCache cache(1ull << 30);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx{0.0};

    src.failuresLeft = 3;
    CHECK_THROWS_AS(ev.readRegion(&window, ctx, kRod), std::runtime_error);
    // Several callers at once after the failures: no hang, no stale entry, the right pixels.
    src.failuresLeft = 2;
    std::atomic<int> threw{0}, ok{0};
    std::vector<std::thread> callers;
    for (int t = 0; t < 4; ++t)
        callers.emplace_back([&] {
            try {
                const float v = ev.sample(window, ctx, 500, 300, "v");
                if (v == ramp(500, 300, -3) + ramp(500, 300, -2) + ramp(500, 300, -1) + ramp(500, 300, 0) +
                             ramp(500, 300, 1) + ramp(500, 300, 2) + ramp(500, 300, 3))
                    ++ok;
            } catch (const std::runtime_error&) {
                ++threw;
            }
        });
    for (auto& c : callers) c.join();
    CHECK(threw + ok == 4);
    CHECK(ev.sample(window, ctx, 500, 300, "v") != 0.0f);
    const auto all = ev.readRegion(&window, ctx, kRod);
    CHECK(all.at(0, -100, -30) == ramp(-100, -30, -3) + ramp(-100, -30, -2) + ramp(-100, -30, -1) + ramp(-100, -30, 0) +
                                      ramp(-100, -30, 1) + ramp(-100, -30, 2) + ramp(-100, -30, 3));
}
