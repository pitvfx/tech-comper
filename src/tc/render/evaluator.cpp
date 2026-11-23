#include "tc/render/evaluator.h"

#include <cassert>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace tc::render {

namespace {

graph::RenderContext atFrame(const graph::RenderContext& ctx, double frame) {
    graph::RenderContext c = ctx;
    c.frame = frame;
    return c;
}

// Resolved getFramesNeeded(): frames(i) is the list for input i. Without an override (the common
// case) every input reads ctx.frame and nothing is allocated.
class InputFrames {
public:
    InputFrames(const graph::Node& node, const graph::RenderContext& ctx)
        : custom_(node.getFramesNeeded(ctx)), self_(ctx.frame) {
        assert(!custom_ || custom_->size() == static_cast<std::size_t>(node.inputCount()));
    }
    bool custom() const { return custom_.has_value(); }
    std::span<const double> operator()(int i) const {
        if (custom_ && static_cast<std::size_t>(i) < custom_->size()) return (*custom_)[static_cast<std::size_t>(i)];
        return {&self_, 1};
    }

private:
    std::optional<graph::FramesNeeded> custom_;
    double self_;
};

}  // namespace

image::ImageBuffer Evaluator::readRegion(const graph::Node* node, const graph::RenderContext& ctx,
                                         const core::Box2i& roi) {
    if (!node) return image::ImageBuffer(roi, {});
    if (auto id = node->isIdentity(ctx)) {
        assert(*id >= 0 && *id < node->inputCount());
        return readRegion(node->input(*id), ctx, roi);
    }

    image::ImageBuffer out(roi, node->getChannels(ctx));
    const core::Box2i live = roi.intersect(node->getRegionOfDefinition(ctx));
    if (live.empty()) return out;

    const core::Hash key = nodeHash(*node, ctx);
    image::forEachTile(live, [&](image::TileCoord t) {
        TilePtr tile = getTile(*node, ctx, key, t);
        out.copyFrom(*tile, live);
    });
    return out;
}

TileView Evaluator::view(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi) {
    node = resolveIdentity(node, ctx);
    if (!node) return {};
    const core::Box2i bounds = roi.intersect(node->getRegionOfDefinition(ctx));
    image::ChannelSet channels = node->getChannels(ctx);
    if (bounds.empty()) return TileView({}, std::move(channels), {});

    std::vector<TilePtr> tiles;
    const core::Hash key = nodeHash(*node, ctx);
    image::forEachTile(bounds, [&](image::TileCoord t) { tiles.push_back(getTile(*node, ctx, key, t)); });
    return TileView(bounds, std::move(channels), std::move(tiles));
}

float Evaluator::sample(const graph::Node& node, const graph::RenderContext& ctx, int x, int y,
                        std::string_view channel) {
    // Single-tile fast path: no buffer, no view, just the cached tile.
    const graph::Node* n = resolveIdentity(&node, ctx);
    if (!n || !n->getRegionOfDefinition(ctx).contains(x, y)) return 0.0f;
    const int c = n->getChannels(ctx).indexOf(channel);
    if (c < 0) return 0.0f;
    const image::TileCoord t{image::floorDiv(x, image::kTileSize), image::floorDiv(y, image::kTileSize)};
    return getTile(*n, ctx, nodeHash(*n, ctx), t)->at(c, x, y);
}

const graph::Node* Evaluator::resolveIdentity(const graph::Node* node, const graph::RenderContext& ctx) {
    while (node) {
        const auto id = node->isIdentity(ctx);
        if (!id) break;
        assert(*id >= 0 && *id < node->inputCount());
        node = node->input(*id);
    }
    return node;
}

core::Hash Evaluator::nodeHash(const graph::Node& node, const graph::RenderContext& ctx) const {
    // TODO: memoise per request; diamond-shaped graphs and multi-frame nodes rehash shared upstream
    // nodes (a node reading 21 frames hashes its upstream chain 21 times).
    core::Hasher h;
    h.add(node.typeName());
    h.add(ctx.frame);
    node.hashParams(h, ctx);
    const InputFrames frames(node, ctx);
    h.add(node.inputCount());
    for (int i = 0; i < node.inputCount(); ++i) {
        const graph::Node* in = node.input(i);
        const std::span<const double> fs = frames(i);
        if (frames.custom()) h.add(fs.size());  // default: one frame per input, nothing to delimit
        // Upstream at every frame read: a change at frame-1 must change this key. The upstream
        // hash already includes its frame, so the frame value itself isn't hashed again.
        for (double f : fs) h.add(in ? nodeHash(*in, atFrame(ctx, f)) : core::Hash{0});
    }
    return h.value();
}

TilePtr Evaluator::getTile(const graph::Node& node, const graph::RenderContext& ctx, core::Hash nodeKey,
                           image::TileCoord t) {
    auto keyOf = [&](image::TileCoord c) { return core::Hasher().add(nodeKey).add(c.tx).add(c.ty).value(); };
    if (TilePtr hit = cache_.find(keyOf(t))) return hit;
    const core::Box2i rod = node.getRegionOfDefinition(ctx);

    if (node.rendersWholeImage()) {
        // One render of the whole RoD, cut into tiles; all of them go into the cache.
        const std::shared_ptr<image::ImageBuffer> whole = render(node, ctx, rod);
        TilePtr requested;
        image::forEachTile(rod, [&](image::TileCoord c) {
            const core::Box2i box = image::tileBox(c).intersect(rod);
            auto tile = std::make_shared<image::ImageBuffer>(box, whole->channels());
            tile->copyFrom(*whole, box);
            if (c.tx == t.tx && c.ty == t.ty) requested = tile;
            cache_.insert(keyOf(c), std::move(tile));
        });
        return requested;
    }

    TilePtr tile = render(node, ctx, image::tileBox(t).intersect(rod));
    cache_.insert(keyOf(t), tile);
    return tile;
}

std::shared_ptr<image::ImageBuffer> Evaluator::render(const graph::Node& node, const graph::RenderContext& ctx,
                                                      const core::Box2i& box) {
    const std::vector<core::Box2i> rois = node.getRegionsOfInterest(ctx, box);
    const InputFrames frames(node, ctx);
    auto roiOf = [&](int i) { return static_cast<std::size_t>(i) < rois.size() ? rois[static_cast<std::size_t>(i)] : core::Box2i{}; };

    // Inputs first, then the output buffer: allocating in this order lets the allocator reuse the
    // previous tile's (already faulted-in) input memory; the reverse order made cold renders ~1.6x slower.
    std::shared_ptr<image::ImageBuffer> out;
    if (node.inputAccess() == graph::InputAccess::Views) {
        std::vector<TileView> views;
        for (int i = 0; i < node.inputCount(); ++i)
            for (double f : frames(i)) views.push_back(view(node.input(i), atFrame(ctx, f), roiOf(i)));
        out = std::make_shared<image::ImageBuffer>(box, node.getChannels(ctx));
        static_cast<const graph::ViewNode&>(node).renderTileViews(ctx, views, *out);
    } else {
        std::vector<image::ImageBuffer> inputs;
        for (int i = 0; i < node.inputCount(); ++i)
            for (double f : frames(i)) inputs.push_back(readRegion(node.input(i), atFrame(ctx, f), roiOf(i)));
        out = std::make_shared<image::ImageBuffer>(box, node.getChannels(ctx));
        node.renderTile(ctx, inputs, *out);
    }
    return out;
}

}  // namespace tc::render
