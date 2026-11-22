#include "tc/render/evaluator.h"

#include <cassert>
#include <memory>
#include <vector>

namespace tc::render {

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
    TileView v;
    if (!node) return v;
    v.channels_ = node->getChannels(ctx);
    v.bounds_ = roi.intersect(node->getRegionOfDefinition(ctx));
    if (v.bounds_.empty()) {
        v.bounds_ = {};
        return v;
    }

    v.tx1_ = image::floorDiv(v.bounds_.x1, image::kTileSize);
    v.ty1_ = image::floorDiv(v.bounds_.y1, image::kTileSize);
    v.tilesX_ = image::floorDiv(v.bounds_.x2 - 1, image::kTileSize) - v.tx1_ + 1;
    const int tilesY = image::floorDiv(v.bounds_.y2 - 1, image::kTileSize) - v.ty1_ + 1;
    const auto count = static_cast<std::size_t>(v.tilesX_) * static_cast<std::size_t>(tilesY);
    const std::size_t nch = v.channels_.size();
    v.tiles_.reserve(count);
    v.slots_.reserve(count);
    v.planes_.reserve(count * nch);

    const core::Hash key = nodeHash(*node, ctx);
    image::forEachTile(v.bounds_, [&](image::TileCoord t) {  // row-major, matches the slot index
        TilePtr tile = getTile(*node, ctx, key, t);
        assert(tile->channels() == v.channels_);
        const core::Box2i& b = tile->bounds();
        v.slots_.push_back({b.x1, b.y1, b.width(), v.planes_.size()});
        for (std::size_t c = 0; c < nch; ++c) v.planes_.push_back(tile->row(static_cast<int>(c), b.y1));
        v.tiles_.push_back(std::move(tile));
    });
    return v;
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
    // TODO: memoise per request; diamond-shaped graphs rehash shared upstream nodes.
    core::Hasher h;
    h.add(node.typeName());
    h.add(ctx.frame);
    node.hashParams(h, ctx);
    h.add(node.inputCount());
    for (int i = 0; i < node.inputCount(); ++i)
        h.add(node.input(i) ? nodeHash(*node.input(i), ctx) : core::Hash{0});
    return h.value();
}

TilePtr Evaluator::getTile(const graph::Node& node, const graph::RenderContext& ctx, core::Hash nodeKey,
                           image::TileCoord t) {
    const core::Hash tileKey = core::Hasher().add(nodeKey).add(t.tx).add(t.ty).value();
    if (TilePtr hit = cache_.find(tileKey)) return hit;

    const core::Box2i box = image::tileBox(t).intersect(node.getRegionOfDefinition(ctx));
    const std::vector<core::Box2i> rois = node.getRegionsOfInterest(ctx, box);

    std::vector<image::ImageBuffer> inputs;
    inputs.reserve(static_cast<std::size_t>(node.inputCount()));
    for (int i = 0; i < node.inputCount(); ++i) {
        const core::Box2i roi = static_cast<std::size_t>(i) < rois.size() ? rois[i] : core::Box2i{};
        inputs.push_back(readRegion(node.input(i), ctx, roi));
    }

    auto out = std::make_shared<image::ImageBuffer>(box, node.getChannels(ctx));
    node.renderTile(ctx, inputs, *out);
    TilePtr tile = std::move(out);
    cache_.insert(tileKey, tile);
    return tile;
}

}  // namespace tc::render
