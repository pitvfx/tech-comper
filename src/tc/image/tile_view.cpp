#include "tc/image/tile_view.h"

#include <cassert>
#include <utility>

namespace tc::image {

struct TileView::RowTables {
    explicit RowTables(std::size_t channels) : once(new std::once_flag[channels]), tables(channels) {}
    std::unique_ptr<std::once_flag[]> once;
    std::vector<std::vector<std::uintptr_t>> tables;
};

TileView::TileView(core::Box2i bounds, ChannelSet channels, std::vector<TilePtr> planes)
    : channels_(std::move(channels)) {
    if (bounds.empty()) return;
    bounds_ = bounds;
    tx1_ = floorDiv(bounds.x1, kTileSize);
    ty1_ = floorDiv(bounds.y1, kTileSize);
    tilesX_ = floorDiv(bounds.x2 - 1, kTileSize) - tx1_ + 1;
    const int tilesY = floorDiv(bounds.y2 - 1, kTileSize) - ty1_ + 1;
    const std::size_t nch = channels_.size();
    const std::size_t tiles = static_cast<std::size_t>(tilesX_) * static_cast<std::size_t>(tilesY);
    assert(planes.size() == tiles * nch);

    slots_.reserve(tiles);
    planes_.reserve(tiles * nch);
    for (std::size_t t = 0; t < tiles; ++t) {
        // Every channel of a tile has the same bounds; a view without channels has none to take
        // them from (its slots stay empty: nothing is read through them).
        const core::Box2i b = nch ? planes[t * nch]->bounds() : core::Box2i{};
        slots_.push_back({b.x1, b.y1, b.width(), 0, static_cast<std::int64_t>(planes_.size())});
        for (std::size_t c = 0; c < nch; ++c) {
            const TilePtr& p = planes[t * nch + c];
            assert(p && p->bounds() == b);
            const int pc = p->channelCount() == 1 ? 0 : p->channels().indexOf(channels_[c]);
            assert(pc >= 0 && p->channels()[static_cast<std::size_t>(pc)] == channels_[c]);
            planes_.push_back(p->row(pc, b.y1));
        }
    }
    tiles_ = std::move(planes);
    rows_ = std::make_shared<RowTables>(nch);
}

TileView TileView::withSlots(core::Box2i bounds, ChannelSet channels, std::vector<TilePtr> blocks, std::vector<SlotDesc> slots) {
    TileView v;
    v.channels_ = std::move(channels);
    if (bounds.empty()) return v;
    v.bounds_ = bounds;
    v.tx1_ = floorDiv(bounds.x1, kTileSize);
    v.ty1_ = floorDiv(bounds.y1, kTileSize);
    v.tilesX_ = floorDiv(bounds.x2 - 1, kTileSize) - v.tx1_ + 1;
    [[maybe_unused]] const int tilesY = floorDiv(bounds.y2 - 1, kTileSize) - v.ty1_ + 1;
    assert(slots.size() == blocks.size() && slots.size() == static_cast<std::size_t>(v.tilesX_) * static_cast<std::size_t>(tilesY));
    const std::size_t nch = v.channels_.size();
    v.planes_.reserve(slots.size() * nch);
    for (std::size_t t = 0; t < slots.size(); ++t) {
        slots[t].planes = static_cast<std::int64_t>(v.planes_.size());
        for (std::size_t c = 0; c < nch; ++c) {
            const TilePtr& b = blocks[t];
            const int bc = b ? b->channels().indexOf(v.channels_[c]) : -1;
            assert(!b || bc >= 0);
            v.planes_.push_back(b ? b->row(bc, b->bounds().y1) : nullptr);
        }
    }
    v.slots_ = std::move(slots);
    v.tiles_ = std::move(blocks);
    v.rows_ = std::make_shared<RowTables>(nch);
    return v;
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
                // The address of pixel x of row y is plane + (y - s.y1) * stride + (x - s.x1): kept as
                // an integer, so the row's base (outside the buffer when s.x1 > 0, or for the rows
                // between samples of a view of samples) is never a C++ pointer.
                const std::uintptr_t plane = reinterpret_cast<std::uintptr_t>(planes_[static_cast<std::size_t>(s.planes) + static_cast<std::size_t>(c)]);
                t[static_cast<std::size_t>(y - bounds_.y1) * static_cast<std::size_t>(tilesX_) + static_cast<std::size_t>(tx)] =
                    plane + static_cast<std::uintptr_t>(static_cast<std::intptr_t>(y - s.y1) * s.stride - s.x1) * sizeof(float);
            }
    });
    return r.tables[static_cast<std::size_t>(c)].data();
}

}  // namespace tc::image
