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

float Evaluator::sample(const graph::Node& node, const graph::RenderContext& ctx, int x, int y,
                        std::string_view channel) {
    const image::ImageBuffer px = readRegion(&node, ctx, {x, y, x + 1, y + 1});
    const int c = px.channels().indexOf(channel);
    return c < 0 ? 0.0f : px.at(c, x, y);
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
