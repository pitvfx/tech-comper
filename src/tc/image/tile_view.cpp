#include "tc/image/tile_view.h"

#include <cassert>
#include <utility>

namespace tc::image {

TileView::TileView(core::Box2i bounds, ChannelSet channels, std::vector<TilePtr> tiles)
    : channels_(std::move(channels)) {
    if (bounds.empty()) return;
    bounds_ = bounds;
    tx1_ = floorDiv(bounds.x1, kTileSize);
    ty1_ = floorDiv(bounds.y1, kTileSize);
    tilesX_ = floorDiv(bounds.x2 - 1, kTileSize) - tx1_ + 1;
    [[maybe_unused]] const int tilesY = floorDiv(bounds.y2 - 1, kTileSize) - ty1_ + 1;
    assert(tiles.size() == static_cast<std::size_t>(tilesX_) * static_cast<std::size_t>(tilesY));

    const std::size_t nch = channels_.size();
    slots_.reserve(tiles.size());
    planes_.reserve(tiles.size() * nch);
    for (const TilePtr& tile : tiles) {
        assert(tile && tile->channels() == channels_);
        const core::Box2i& b = tile->bounds();
        slots_.push_back({b.x1, b.y1, b.width(), 0, static_cast<std::int64_t>(planes_.size())});
        for (std::size_t c = 0; c < nch; ++c) planes_.push_back(tile->row(static_cast<int>(c), b.y1));
    }
    tiles_ = std::move(tiles);
}

}  // namespace tc::image
