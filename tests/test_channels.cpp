// Channel requests: a request names the channels it needs, renders only those (plus what a node
// computes together with them), and the cache keeps one entry per tile and channel.
#include <catch2/catch_test_macros.hpp>

#include <map>
#include <mutex>
#include <stdexcept>
#include <string>

#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::image::ChannelSet;
using tc::nodes::Expression;

namespace {

constexpr Box2i kRod{-20, -10, 600, 300};  // offset from the tile grid

// Six channels, value = c * 100000 + x + 300 * y (exact in float); counts the tiles rendered per
// channel. Renders the channels asked for.
class Source final : public tc::graph::Node {
public:
    Source() : Node(0) {}
    std::string_view typeName() const override { return "test.Source"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return kRod; }
    ChannelSet getChannels(const RenderContext&) const override { return all(); }
    static ChannelSet all() { return {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z", "motion.u"}; }
    static float value(int c, int x, int y) { return float(c * 100000 + x + 300 * y); }
    ChannelSet channelsToRender(const RenderContext&, const ChannelSet& missing) const override { return missing; }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    void renderTile(const RenderContext&, std::span<const tc::image::ImageBuffer>, tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int c = 0; c < out.channelCount(); ++c) {
            const std::string& name = out.channels()[std::size_t(c)];
            const int k = all().indexOf(name);
            if (k < 0) throw std::logic_error("asked for a channel it doesn't have: " + name);
            for (int y = b.y1; y < b.y2; ++y)
                for (int x = b.x1; x < b.x2; ++x) out.at(c, x, y) = value(k, x, y);
            std::lock_guard lock(mutex);
            ++renders[name];
        }
    }
    int rendered(const std::string& c) const {
        std::lock_guard lock(mutex);
        const auto it = renders.find(c);
        return it == renders.end() ? 0 : it->second;
    }
    void reset() {
        std::lock_guard lock(mutex);
        renders.clear();
    }
    mutable std::mutex mutex;
    mutable std::map<std::string, int> renders;
};

// The same channels, written by position: it relies on the default (every channel per render).
class ByPosition final : public tc::graph::Node {
public:
    ByPosition() : Node(0) {}
    std::string_view typeName() const override { return "test.ByPosition"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return kRod; }
    ChannelSet getChannels(const RenderContext&) const override { return Source::all(); }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    void renderTile(const RenderContext&, std::span<const tc::image::ImageBuffer>, tc::image::ImageBuffer& out) const override {
        if (out.channelCount() != 6) throw std::logic_error("expected every channel");
        const Box2i& b = out.bounds();
        for (int c = 0; c < 6; ++c)
            for (int y = b.y1; y < b.y2; ++y)
                for (int x = b.x1; x < b.x2; ++x) out.at(c, x, y) = Source::value(c, x, y);
    }
};

constexpr int kTiles = 12;  // kRod covers 4 x 3 tiles

}  // namespace

TEST_CASE("Channels: a request renders and caches only the channels it names", "[render][channels][cache]") {
    tc::graph::Graph g;
    auto& src = g.create<Source>();
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    const tc::image::TileView red = ev.view(&src, ctx, kRod, {"rgba.red"});
    CHECK(red.channels() == ChannelSet{"rgba.red"});
    CHECK(red.at(0, 123, 45) == Source::value(0, 123, 45));
    CHECK(src.rendered("rgba.red") == kTiles);
    CHECK(src.renders.size() == 1);
    CHECK(cache.size() == kTiles);

    // Asked in another order: the node's order; red comes from the cache.
    const tc::image::ImageBuffer two = ev.readRegion(&src, ctx, kRod, {"depth.Z", "rgba.red"});
    CHECK(two.channels() == ChannelSet{"rgba.red", "depth.Z"});
    CHECK(two.at(1, 599, 299) == Source::value(4, 599, 299));
    CHECK(two.at(0, -20, -10) == Source::value(0, -20, -10));
    CHECK(src.rendered("rgba.red") == kTiles);
    CHECK(src.rendered("depth.Z") == kTiles);
    CHECK(cache.size() == 2 * kTiles);

    // Everything: each channel's tiles rendered exactly once in all.
    const tc::image::ImageBuffer full = ev.readRegion(&src, ctx, kRod);
    CHECK(full.channels() == Source::all());
    for (const std::string& c : Source::all()) CHECK(src.rendered(c) == kTiles);
    for (int c = 0; c < 6; ++c) CHECK(full.at(c, 300, 200) == Source::value(c, 300, 200));
    CHECK(ev.sample(src, ctx, 255, 256, "motion.u") == Source::value(5, 255, 256));

    // A channel the node doesn't have: nothing.
    CHECK(ev.view(&src, ctx, kRod, {"nope"}).channels().empty());
    CHECK(ev.readRegion(&src, ctx, kRod, {}).channelCount() == 0);
}

TEST_CASE("Channels: a node that renders every channel has each one cached", "[render][channels][cache]") {
    tc::graph::Graph g;
    auto& n = g.create<ByPosition>();
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const tc::image::TileView v = ev.view(&n, RenderContext{}, kRod, {"depth.Z"});
    CHECK(v.channels() == ChannelSet{"depth.Z"});
    CHECK(v.at(0, 10, 10) == Source::value(4, 10, 10));
    CHECK(cache.size() == kTiles * 6);  // every channel came out of the render, and is kept
    const tc::image::ImageBuffer all = ev.readRegion(&n, RenderContext{}, kRod);
    CHECK(cache.size() == kTiles * 6);
    CHECK(all.at(2, 599, -10) == Source::value(2, 599, -10));
}

TEST_CASE("Channels: an Expression asks its inputs only for what it reads", "[render][channels][node]") {
    for (const auto backend : {tc::expr::Backend::Interpreter, tc::expr::Backend::Jit}) {
    if (backend == tc::expr::Backend::Jit && !tc::expr::kJitAvailable) continue;
    INFO("backend " << int(backend));
    tc::graph::Graph g;
    auto& src = g.create<Source>();
    auto& e = g.create<Expression>();
    e.setBackend(backend);
    REQUIRE(e.setSource("input plate;\nout.rgb = plate(x, y).rgb * 2.0 + plate(x + 1, y).motion.u;").empty());
    REQUIRE(g.connect(e, 0, &src));
    tc::render::TileCache cache(256 << 20), fresh(256 << 20);
    tc::render::Evaluator ev(cache), evFull(fresh);
    const RenderContext ctx;
    const tc::image::ImageBuffer full = evFull.readRegion(&e, ctx, kRod);
    src.reset();

    // Red: the kernel computes red, green and blue together; it reads rgb and motion.u.
    const tc::image::ImageBuffer red = ev.readRegion(&e, ctx, kRod, {"rgba.red"});
    CHECK(red.channels() == ChannelSet{"rgba.red"});
    CHECK(src.rendered("rgba.red") > 0);
    CHECK(src.rendered("rgba.green") > 0);
    CHECK(src.rendered("rgba.blue") > 0);
    CHECK(src.rendered("motion.u") > 0);
    CHECK(src.rendered("rgba.alpha") == 0);
    CHECK(src.rendered("depth.Z") == 0);
    const int fc = full.channels().indexOf("rgba.red");
    for (int y = kRod.y1; y < kRod.y2; y += 7)
        for (int x = kRod.x1; x < kRod.x2; x += 5) REQUIRE(red.at(0, x, y) == full.at(fc, x, y));
    // Green came out of the same kernel calls: cached, nothing renders.
    const int before = src.rendered("rgba.green");
    const tc::image::TileView green = ev.view(&e, ctx, kRod, {"rgba.green"});
    CHECK(src.rendered("rgba.green") == before);
    CHECK(green.at(0, 77, 88) == full.at(full.channels().indexOf("rgba.green"), 77, 88));

    // A passed-through channel: copied from the input; the kernel doesn't run (its reads aren't made).
    src.reset();
    const tc::image::TileView z = ev.view(&e, ctx, kRod, {"depth.Z"});
    CHECK(src.rendered("depth.Z") == kTiles);
    CHECK(src.renders.size() == 1);
    CHECK(z.at(0, 599, 299) == Source::value(4, 599, 299));

    // Zoomed out: what the kernel computes, at least the channel asked for.
    const tc::image::ImageBuffer s = ev.sampled(&e, ctx, kRod, 4, {"rgba.blue"});
    REQUIRE(s.channels().contains("rgba.blue"));
    CHECK(s.at(s.channels().indexOf("rgba.blue"), 25, 20) == full.at(full.channels().indexOf("rgba.blue"), 100, 80));
    }
}

TEST_CASE("Channels: a scatter reads and renders the channels asked for", "[render][channels][splat]") {
    tc::graph::Graph g;
    auto& src = g.create<Source>();
    auto& e = g.create<Expression>();
    REQUIRE(e.setSource("input A;\nwrite(float(x) + 0.5, float(y) + 0.5);").empty());
    REQUIRE(g.connect(e, 0, &src));
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;
    // A pass channel asked for: that one is read (copied through). The splat's value is the
    // source's out (rgba by default), so rgba is read too; depth.Z, asked for by nobody, isn't.
    CHECK(ev.sample(e, ctx, 10, 20, "motion.u") == Source::value(5, 10, 20));
    CHECK(src.rendered("motion.u") == kTiles);
    CHECK(src.rendered("rgba.red") == kTiles);
    CHECK(src.rendered("depth.Z") == 0);
    // Asking for other channels reads those; the output holds only what was asked for.
    const auto v = ev.view(&e, ctx, kRod, {"rgba.red", "write.weight"});
    CHECK(v.at(1, 10, 20) == 1.0f);
    CHECK(src.rendered("rgba.red") == kTiles);
    CHECK(!v.channels().contains("motion.u"));
}

TEST_CASE("Channels: a written channel starts at the input's value, which is then read", "[render][channels][node]") {
    tc::graph::Graph g;
    auto& src = g.create<Source>();
    auto& e = g.create<Expression>();
    REQUIRE(e.setSource("input plate;\nout.r += 1.0;\nout.depth.Z *= 2.0;").empty());
    REQUIRE(g.connect(e, 0, &src));
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;
    CHECK(ev.sample(e, ctx, 40, 50, "rgba.red") == Source::value(0, 40, 50) + 1.0f);
    CHECK(src.rendered("rgba.red") == 1);
    CHECK(src.rendered("depth.Z") == 1);  // written with red: the kernel needs both
    CHECK(src.rendered("rgba.green") == 0);
    CHECK(ev.sample(e, ctx, 40, 50, "depth.Z") == Source::value(4, 40, 50) * 2.0f);
    CHECK(ev.sample(e, ctx, 40, 50, "rgba.green") == Source::value(1, 40, 50));  // passed through
    CHECK(src.rendered("rgba.green") == 1);
}
