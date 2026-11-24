#include "tc/image/tile_view.h"

#include <cassert>
#include <utility>

namespace tc::image {

struct TileView::RowTables {
    explicit RowTables(std::size_t channels) : once(new std::once_flag[channels]), tables(channels) {}
    std::unique_ptr<std::once_flag[]> once;
    std::vector<std::vector<std::uintptr_t>> tables;
};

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
    rows_ = std::make_shared<RowTables>(nch);
}

const std::uintptr_t* TileView::rowTable(int c) const {
    assert(rows_ && c >= 0 && static_cast<std::size_t>(c) < channels_.size());
    RowTables& r = *rows_;
    std::call_once(r.once[c], [&] {
        std::vector<std::uintptr_t>& t = r.tables[static_cast<std::size_t>(c)];
        const int rows = bounds_.height();
        t.resize(static_cast<std::size_t>(rows) * static_cast<std::size_t>(tilesX_));
        for (int y = bounds_.y1; y < bounds_.y2; ++y)
            for (int tx = 0; tx < tilesX_; ++tx) {
                const SlotDesc& s = slots_[static_cast<std::size_t>((floorTile(y) - ty1_) * tilesX_ + tx)];
                const float* row = planes_[static_cast<std::size_t>(s.planes) + static_cast<std::size_t>(c)] +
                                   static_cast<std::ptrdiff_t>(y - s.y1) * s.stride;
                // The address of pixel x is row + (x - s.x1): kept as an integer so the offset base
                // (outside the buffer when s.x1 > 0) is never a C++ pointer.
                t[static_cast<std::size_t>(y - bounds_.y1) * static_cast<std::size_t>(tilesX_) + static_cast<std::size_t>(tx)] =
                    reinterpret_cast<std::uintptr_t>(row) - static_cast<std::uintptr_t>(s.x1) * sizeof(float);
            }
    });
    return r.tables[static_cast<std::size_t>(c)].data();
}

}  // namespace tc::image
