#pragma once

#include <string_view>

#include "tc/core/box.h"
#include "tc/core/hash.h"
#include "tc/graph/node.h"
#include "tc/image/tile.h"
#include "tc/image/tile_view.h"
#include "tc/render/tile_cache.h"

namespace tc::render {

using image::TileView;

// Pull-based, ROI-driven, tiled evaluator. Single-threaded for now; tiles become TBB tasks later.
class Evaluator {
public:
    explicit Evaluator(TileCache& cache) : cache_(cache) {}

    // Pixels of `node` inside roi (zero outside its RoD). A null node yields a buffer with no channels.
    image::ImageBuffer readRegion(const graph::Node* node, const graph::RenderContext& ctx,
                                  const core::Box2i& roi);

    // Zero-copy access to `node` over roi: renders missing tiles, then pins the cached tiles
    // instead of copying them. A null node yields an empty view with no channels.
    TileView view(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi);

    // One pixel through the same cached path. Returns 0 outside the RoD or for unknown channels.
    float sample(const graph::Node& node, const graph::RenderContext& ctx, int x, int y,
                 std::string_view channel);

    // Cache key root: node type + params + frame + upstream hashes.
    core::Hash nodeHash(const graph::Node& node, const graph::RenderContext& ctx) const;

private:
    // Follows isIdentity() upstream to the node that actually renders (may return null).
    static const graph::Node* resolveIdentity(const graph::Node* node, const graph::RenderContext& ctx);

    TilePtr getTile(const graph::Node& node, const graph::RenderContext& ctx, core::Hash nodeKey,
                    image::TileCoord tile);
    // Renders `box` of `node` (inputs gathered per its ROIs and frames) into a new buffer.
    std::shared_ptr<image::ImageBuffer> render(const graph::Node& node, const graph::RenderContext& ctx,
                                               const core::Box2i& box);

    TileCache& cache_;
};

}  // namespace tc::render
