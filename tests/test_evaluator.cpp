#include <catch2/catch_test_macros.hpp>

#include <atomic>

#include "tc/graph/graph.h"
#include "tc/nodes/constant.h"
#include "tc/nodes/multiply.h"
#include "tc/nodes/translate.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::RenderContext;

namespace {

// Test node: channel "v" = x + 10000 * y, counts rendered tiles.
class Ramp final : public tc::graph::Node {
public:
    explicit Ramp(Box2i format) : Node(0), format_(format) {}
    std::string_view typeName() const override { return "Ramp"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return format_; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return {"v"}; }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(format_); }
    void renderTile(const RenderContext&, std::span<const tc::image::ImageBuffer>,
                    tc::image::ImageBuffer& out) const override {
        ++renders;
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) out.at(0, x, y) = float(x + 10000 * y);
    }
    mutable std::atomic<int> renders{0};

private:
    Box2i format_;
};

}  // namespace

TEST_CASE("Evaluator samples through a node chain", "[render]") {
    tc::graph::Graph g;
    auto& constant = g.create<tc::nodes::Constant>(Box2i{0, 0, 1920, 1080}, std::array{0.5f, 0.25f, 1.0f, 1.0f});
    auto& mult = g.create<tc::nodes::Multiply>(2.0f);
    mult.setInput(0, &constant);

    tc::render::TileCache cache(64 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    CHECK(ev.sample(mult, ctx, 100, 100, "rgba.red") == 1.0f);
    CHECK(ev.sample(mult, ctx, 1919, 1079, "rgba.green") == 0.5f);
    CHECK(ev.sample(mult, ctx, 1920, 0, "rgba.red") == 0.0f);  // outside RoD
    CHECK(ev.sample(mult, ctx, 0, 0, "depth.Z") == 0.0f);      // unknown channel
}

TEST_CASE("Evaluator renders only the tiles a request needs and reuses them", "[render][cache]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>(Box2i{0, 0, 2048, 2048});
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    CHECK(ev.sample(ramp, ctx, 300, 300, "v") == float(300 + 10000 * 300));
    CHECK(ramp.renders == 1);  // one pixel -> one tile
    CHECK(ev.sample(ramp, ctx, 260, 500, "v") == float(260 + 10000 * 500));
    CHECK(ramp.renders == 1);  // same tile, from cache

    (void)ev.readRegion(&ramp, ctx, Box2i{0, 0, 512, 512});
    CHECK(ramp.renders == 4);
}

TEST_CASE("Translate maps ROI across tile boundaries", "[render]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>(Box2i{0, 0, 1000, 1000});
    auto& move = g.create<tc::nodes::Translate>(300, -50);
    move.setInput(0, &ramp);

    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    CHECK(move.getRegionOfDefinition(ctx) == Box2i{300, -50, 1300, 950});
    CHECK(ev.sample(move, ctx, 300, -50, "v") == float(0));
    CHECK(ev.sample(move, ctx, 555, 200, "v") == float(255 + 10000 * 250));
    CHECK(ev.sample(move, ctx, 299, 0, "v") == 0.0f);

    const auto region = ev.readRegion(&move, ctx, Box2i{500, 100, 800, 400});
    for (int y = 100; y < 400; y += 37)
        for (int x = 500; x < 800; x += 41) CHECK(region.at(0, x, y) == float((x - 300) + 10000 * (y + 50)));
}

TEST_CASE("Changing a parameter changes the cache key; identity skips the node", "[render][cache]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>(Box2i{0, 0, 256, 256});
    auto& mult = g.create<tc::nodes::Multiply>(1.0f);
    mult.setInput(0, &ramp);

    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    CHECK(ev.sample(mult, ctx, 10, 1, "v") == 10010.0f);
    CHECK(cache.size() == 1);  // identity: only the Ramp tile was cached

    const auto before = ev.nodeHash(mult, ctx);
    mult.setGain(0.5f);
    CHECK(ev.nodeHash(mult, ctx) != before);
    CHECK(ev.sample(mult, ctx, 10, 1, "v") == 5005.0f);
    CHECK(ramp.renders == 1);  // upstream tile reused
    CHECK(ev.nodeHash(mult, RenderContext{1.0}) != ev.nodeHash(mult, ctx));  // frame is part of the key
}
