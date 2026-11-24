#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cmath>
#include <map>
#include <stdexcept>

#include "tc/graph/graph.h"
#include "fixtures/constant.h"
#include "fixtures/multiply.h"
#include "fixtures/translate.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::RenderContext;

namespace {

// Render code may run on any of the evaluator's threads, where Catch2 assertions aren't safe: a
// failed check throws instead, and the exception reaches the test through the evaluator.
void renderCheck(bool ok, const char* what) {
    if (!ok) throw std::logic_error(what);
}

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

// Test node: "v" = x + 1000 * y + 1e6 * frame (exact in float for small images and frames).
// `version[frame]` stands in for per-frame inputs such as a file's mtime: it is hashed per frame.
class FrameSource final : public tc::graph::Node {
public:
    explicit FrameSource(Box2i format) : Node(0), format_(format) {}
    std::string_view typeName() const override { return "FrameSource"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return format_; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return {"v"}; }
    void hashParams(tc::core::Hasher& h, const RenderContext& ctx) const override {
        h.add(format_);
        auto it = version.find(static_cast<int>(std::lround(ctx.frame)));
        h.add(it == version.end() ? 0 : it->second);
    }
    void renderTile(const RenderContext& ctx, std::span<const tc::image::ImageBuffer>,
                    tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) out.at(0, x, y) = float(x + 1000 * y + 1e6 * ctx.frame);
    }
    std::map<int, int> version;

private:
    Box2i format_;
};

// Buffers path with other frames: out = in(frame - 1) + in(frame + 1).
class FrameSum final : public tc::graph::Node {
public:
    FrameSum() : Node(1) {}
    std::string_view typeName() const override { return "FrameSum"; }
    Box2i getRegionOfDefinition(const RenderContext& ctx) const override { return input(0)->getRegionOfDefinition(ctx); }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    std::optional<tc::graph::FramesNeeded> getFramesNeeded(const RenderContext& ctx) const override {
        return tc::graph::FramesNeeded{{ctx.frame - 1, ctx.frame + 1}};
    }
    void renderTile(const RenderContext&, std::span<const tc::image::ImageBuffer> inputs,
                    tc::image::ImageBuffer& out) const override {
        renderCheck(inputs.size() == 2, "FrameSum: two input frames");
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) out.at(0, x, y) = inputs[0].at(0, x, y) + inputs[1].at(0, x, y);
    }
};

// Views path: out(x, y) = in(x + 300, y - 1, frame - 1), reading across tile seams; 0 outside.
class ShiftBack final : public tc::graph::ViewNode {
public:
    ShiftBack() : ViewNode(1) {}
    std::string_view typeName() const override { return "ShiftBack"; }
    Box2i getRegionOfDefinition(const RenderContext& ctx) const override { return input(0)->getRegionOfDefinition(ctx); }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    std::optional<tc::graph::FramesNeeded> getFramesNeeded(const RenderContext& ctx) const override { return tc::graph::FramesNeeded{{ctx.frame - 1}}; }
    std::vector<Box2i> getRegionsOfInterest(const RenderContext&, const Box2i& outRoi) const override {
        return {outRoi.translated(300, -1)};  // exact bound: views need not be the whole input
    }
    void renderTileViews(const RenderContext&, std::span<const tc::image::TileView> inputs,
                         tc::image::ImageBuffer& out, const Box2i& region) const override {
        renderCheck(inputs.size() == 1, "ShiftBack: one input frame");
        renderCheck(region.intersect(out.bounds()) == region, "ShiftBack: region inside out");
        ++strips;
        if (region.y1 == out.bounds().y1) ++renders;  // a tile's first strip
        const auto& in = inputs[0];
        const int c = in.channelIndex("v");
        const Box2i& b = region;
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) out.at(0, x, y) = in.at(c, x + 300, y - 1);
    }
    mutable std::atomic<int> renders{0}, strips{0};  // tiles, and the calls rendering them
};

}  // namespace

TEST_CASE("Evaluator samples through a node chain", "[render]") {
    tc::graph::Graph g;
    auto& constant = g.create<tc::fixtures::Constant>(Box2i{0, 0, 1920, 1080}, std::array{0.5f, 0.25f, 1.0f, 1.0f});
    auto& mult = g.create<tc::fixtures::Multiply>(2.0f);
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
    auto& move = g.create<tc::fixtures::Translate>(300, -50);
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
    auto& mult = g.create<tc::fixtures::Multiply>(1.0f);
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

TEST_CASE("TileView reads the same pixels as readRegion, across tile boundaries", "[render][view]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>(Box2i{0, 0, 1000, 1000});
    auto& move = g.create<tc::fixtures::Translate>(-300, -50);  // RoD straddles negative tiles
    move.setInput(0, &ramp);

    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    const Box2i roi{-400, -100, 500, 600};
    const auto view = ev.view(&move, ctx, roi);
    const auto copy = ev.readRegion(&move, ctx, roi);
    const int c = view.channelIndex("v");
    REQUIRE(c == 0);
    CHECK(view.bounds() == roi.intersect(Box2i{-300, -50, 700, 950}));
    CHECK(view.tileCount() == 4 * 4);  // x -300..499 -> tiles -2..1, y -50..599 -> tiles -1..2
    for (int y = -100; y < 600; y += 13)
        for (int x = -400; x < 500; x += 17) CHECK(view.at(c, x, y) == copy.at(0, x, y));
    // Exactly on tile seams.
    for (int x : {-257, -256, -255, -1, 0, 1, 255, 256})
        for (int y : {-50, -1, 0, 255, 256}) CHECK(view.at(c, x, y) == copy.at(0, x, y));

    CHECK(view.at(c, -301, 0) == 0.0f);  // outside RoD
    CHECK(view.atClamped(c, -1000, -1000) == view.at(c, -300, -50));
    CHECK(view.atClamped(c, 5000, 5000) == view.at(c, 499, 599));
}

TEST_CASE("TileView pins its tiles against eviction and follows identity", "[render][view][cache]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>(Box2i{0, 0, 1024, 1024});
    auto& mult = g.create<tc::fixtures::Multiply>(1.0f);  // identity
    mult.setInput(0, &ramp);

    const std::size_t tileBytes = 256 * 256 * sizeof(float);
    tc::render::TileCache cache(2 * tileBytes);  // room for two tiles
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    const auto view = ev.view(&mult, ctx, Box2i{0, 0, 1024, 256});  // 4 tiles, over budget
    CHECK(view.tileCount() == 4);
    CHECK(cache.size() == 4);  // pinned tiles are not evicted
    (void)ev.readRegion(&ramp, ctx, Box2i{0, 512, 1024, 768});  // pressure from 4 other tiles
    CHECK(view.at(0, 1000, 100) == float(1000 + 10000 * 100));

    CHECK(ev.view(nullptr, ctx, Box2i{0, 0, 10, 10}).channels().empty());
    const auto outside = ev.view(&ramp, ctx, Box2i{2000, 2000, 2100, 2100});
    CHECK(outside.bounds().empty());
    CHECK(outside.tileCount() == 0);
    CHECK(outside.atClamped(0, 2050, 2050) == 0.0f);
}

TEST_CASE("TileView::pixel reads all channels of one location; copies stay valid", "[render][view]") {
    tc::graph::Graph g;
    auto& constant = g.create<tc::fixtures::Constant>(Box2i{0, 0, 600, 300}, std::array{0.1f, 0.2f, 0.3f, 1.0f});
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);

    tc::render::TileView copy;
    {
        const auto view = ev.view(&constant, RenderContext{}, Box2i{0, 0, 600, 300});
        copy = view;  // the original goes away; the copy must not point into it
    }
    const auto px = copy.pixel(511, 257);  // tile (1, 1), an edge tile narrower than 256
    CHECK(px[0] == 0.1f);
    CHECK(px[2] == 0.3f);
    CHECK(px[3] == 1.0f);
    CHECK(copy.pixel(600, 0)[0] == 0.0f);  // outside
}

TEST_CASE("TileView::Desc gives the same lookup as the view", "[render][view]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>(Box2i{0, 0, 1000, 1000});
    auto& move = g.create<tc::fixtures::Translate>(-300, -100);  // negative coordinates, partial tiles
    move.setInput(0, &ramp);
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const auto view = ev.view(&move, RenderContext{}, Box2i{-290, -90, 650, 600});
    const auto d = view.desc();
    CHECK(d.bounds == view.bounds());
    // The lookup the expression JIT generates, written out.
    auto lookup = [&](int x, int y) {
        const auto& slot = d.slots[((y >> tc::image::kTileShift) - d.ty1) * d.tilesX + ((x >> tc::image::kTileShift) - d.tx1)];
        return d.planes[slot.planes + 0][std::ptrdiff_t(y - slot.y1) * slot.stride + (x - slot.x1)];
    };
    for (int y = d.bounds.y1; y < d.bounds.y2; y += 7)
        for (int x = d.bounds.x1; x < d.bounds.x2; x += 5) REQUIRE(lookup(x, y) == view.at(0, x, y));
    CHECK(lookup(-1, -1) == float(299 + 10000 * 99));
    CHECK(lookup(649, 599) == view.at(0, 649, 599));
}

namespace {

// out(x, y) = in(x1 + x2 - 1 - x, y): every output tile needs input from the other side. Renders the
// whole image at once and counts how often it does.
class Mirror final : public tc::graph::Node {
public:
    Mirror() : Node(1) {}
    std::string_view typeName() const override { return "test.Mirror"; }
    bool rendersWholeImage() const override { return true; }
    Box2i getRegionOfDefinition(const RenderContext& ctx) const override {
        return input(0) ? input(0)->getRegionOfDefinition(ctx) : Box2i{};
    }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    void renderTile(const RenderContext& ctx, std::span<const tc::image::ImageBuffer> inputs,
                    tc::image::ImageBuffer& out) const override {
        ++renders;
        lastBox = out.bounds();
        const Box2i rod = getRegionOfDefinition(ctx);
        renderCheck(out.bounds() == rod, "Mirror: renders the whole RoD");
        renderCheck(inputs[0].bounds() == rod, "Mirror: gets the whole input");
        for (int y = rod.y1; y < rod.y2; ++y)
            for (int x = rod.x1; x < rod.x2; ++x) out.at(0, x, y) = inputs[0].at(0, rod.x1 + rod.x2 - 1 - x, y);
    }
    mutable std::atomic<int> renders{0};
    mutable Box2i lastBox;
};

}  // namespace

TEST_CASE("Whole-image nodes render once and cache every tile", "[render][cache]") {
    tc::graph::Graph g;
    auto& ramp = g.create<Ramp>(Box2i{-30, 0, 600, 300});  // 4 x 2 tiles, one partial column
    auto& mirror = g.create<Mirror>();
    mirror.setInput(0, &ramp);
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    CHECK(ev.sample(mirror, ctx, 10, 5, "v") == float(559 + 10000 * 5));  // source x = -30 + 600 - 1 - 10
    CHECK(mirror.renders == 1);
    CHECK(mirror.lastBox == Box2i{-30, 0, 600, 300});
    // Every other tile is now a cache hit.
    const auto all = ev.readRegion(&mirror, ctx, Box2i{-30, 0, 600, 300});
    CHECK(mirror.renders == 1);
    for (int y = 0; y < 300; y += 7)
        for (int x = -30; x < 600; x += 11) REQUIRE(all.at(0, x, y) == float((569 - x) + 10000 * y));
    // After eviction the next request renders the whole image again.
    cache.clear();
    CHECK(ev.sample(mirror, ctx, 599, 299, "v") == float(-30 + 10000 * 299));
    CHECK(mirror.renders == 2);
}

TEST_CASE("Buffer nodes can read other frames", "[render][frames]") {
    tc::graph::Graph g;
    auto& src = g.create<FrameSource>(Box2i{0, 0, 600, 600});
    auto& sum = g.create<FrameSum>();
    sum.setInput(0, &src);
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);

    const RenderContext ctx{5.0};
    for (int x : {0, 255, 256, 599})
        CHECK(ev.sample(sum, ctx, x, 300, "v") == float(2 * (x + 1000 * 300) + 1e6 * (4 + 6)));
}

TEST_CASE("View nodes read other frames across tile seams", "[render][frames][view]") {
    tc::graph::Graph g;
    auto& src = g.create<FrameSource>(Box2i{0, 0, 700, 600});
    auto& shift = g.create<ShiftBack>();
    shift.setInput(0, &src);
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx{3.0};

    const auto out = ev.readRegion(&shift, ctx, Box2i{0, 0, 700, 600});
    for (int y : {1, 255, 256, 257, 599})
        for (int x : {0, 211, 212, 255, 256, 399})  // x + 300 crosses the 512 seam
            CHECK(out.at(0, x, y) == float((x + 300) + 1000 * (y - 1) + 1e6 * 2));
    CHECK(out.at(0, 400, 10) == 0.0f);  // x + 300 = 700: outside the input
    CHECK(out.at(0, 10, 0) == 0.0f);    // y - 1 = -1: outside the input
    CHECK(shift.renders == 3 * 3);
    // Tiles are 256, 256 and 88 rows high: 16 + 16 + 6 strips of at most 16 rows, per tile column.
    CHECK(shift.strips == 3 * (16 + 16 + 6));
}

TEST_CASE("Cache keys cover every frame a node reads", "[render][frames][cache]") {
    tc::graph::Graph g;
    auto& src = g.create<FrameSource>(Box2i{0, 0, 256, 256});
    auto& shift = g.create<ShiftBack>();  // reads frame - 1
    shift.setInput(0, &src);
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx{10.0};

    const float before = ev.sample(shift, ctx, 0, 1, "v");
    const auto key = ev.nodeHash(shift, ctx);

    src.version[11] = 1;  // a frame shift doesn't read: same key, cached tile reused
    CHECK(ev.nodeHash(shift, ctx) == key);
    CHECK(ev.sample(shift, ctx, 0, 1, "v") == before);
    CHECK(shift.renders == 1);

    src.version[9] = 1;  // the frame it reads (e.g. the file was re-rendered): new key, re-render
    CHECK(ev.nodeHash(shift, ctx) != key);
    (void)ev.sample(shift, ctx, 0, 1, "v");
    CHECK(shift.renders == 2);
}
