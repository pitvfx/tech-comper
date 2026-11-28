#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include "tc/core/box.h"
#include "tc/image/channel.h"
#include "tc/image/image_buffer.h"
#include "tc/image/tile.h"

namespace tc::image {

// A rendered tile, shared between the tile cache and its readers.
using TilePtr = std::shared_ptr<const ImageBuffer>;

// Read-only, zero-copy random access to a node's output over a region. Built by
// render::Evaluator::view(), and handed to graph::ViewNode::renderTileViews().
//
// Holds references to the cached tiles covering bounds(), so they cannot be evicted while the view
// lives, and looks pixels up directly in them: no allocation, no copy, O(1) per sample. Immutable
// after construction, so it can be shared across threads. Coordinates are y-up, as everywhere.
//
// This is the access path for gather-heavy kernels (reprojection, warps, DSL lookups at
// data-dependent coordinates) where assembling a copied ImageBuffer per input would dominate.
class TileView {
public:
    TileView() = default;

    // planes: per grid tile overlapping bounds, in forEachTile order (row-major), one buffer per
    // channel: planes[tile * channels.size() + c] holds channel c (found by name: the cache's
    // one-channel tiles, or any buffer that has it), with bounds = tile ∩ (a region containing
    // `bounds`), the same for every channel of a tile. Empty bounds -> empty view.
    TileView(core::Box2i bounds, ChannelSet channels, std::vector<TilePtr> planes);

    // A view with an explicit layout (render::Evaluator's views of samples): slots[t], one per
    // grid tile overlapping bounds (row-major), finds pixel (x, y) of channel c at
    // blocks[t]->row(c', 0) + (y - slot.y1) * slot.stride + (x - slot.x1), c' the block's index of
    // channels[c] (slot.planes is ignored and set here). A null block: nothing of that tile is read.
    struct SlotDesc;
    static TileView withSlots(core::Box2i bounds, ChannelSet channels, std::vector<TilePtr> blocks, std::vector<SlotDesc> slots);

    // Pixels outside bounds() read as 0 (at) or as the nearest edge pixel (atClamped).
    const core::Box2i& bounds() const { return bounds_; }
    const ChannelSet& channels() const { return channels_; }
    int channelIndex(std::string_view name) const { return channels_.indexOf(name); }

    // c must be a valid index from channelIndex().
    float at(int c, int x, int y) const {
        if (!bounds_.contains(x, y)) return 0.0f;
        return lookup(c, x, y);
    }

    // Edge mode "clamp": coordinates are clamped to bounds(). Returns 0 if bounds() is empty.
    float atClamped(int c, int x, int y) const {
        if (bounds_.empty()) return 0.0f;
        x = x < bounds_.x1 ? bounds_.x1 : (x >= bounds_.x2 ? bounds_.x2 - 1 : x);
        y = y < bounds_.y1 ? bounds_.y1 : (y >= bounds_.y2 ? bounds_.y2 - 1 : y);
        return lookup(c, x, y);
    }

    // Resolve the tile once, then read any number of channels of that pixel: px[c].
    // Cheaper than at() per channel when a kernel needs several channels at one coordinate.
    struct Pixel {
        const float* const* planes = nullptr;  // null outside bounds(): reads 0
        std::ptrdiff_t offset = 0;
        float operator[](int c) const { return planes ? planes[c][offset] : 0.0f; }
    };
    Pixel pixel(int x, int y) const {
        if (!bounds_.contains(x, y)) return {};
        return locate(x, y);
    }

    // Number of cached tiles this view keeps alive.
    std::size_t tileCount() const { return slots_.size(); }

    // Geometry of one tile buffer (bounds = tile ∩ RoD, so edge tiles are smaller).
    struct SlotDesc {
        std::int32_t x1 = 0, y1 = 0, stride = 0, pad = 0;
        std::int64_t planes = 0;  // index of this tile's first channel in Desc::planes (index: copyable)
    };
    // The view's lookup tables as plain data, for code that does the lookup itself (the
    // expression JIT generates it inline). The layout is fixed (see the static_asserts below):
    //   slot   = slots[((y >> kTileShift) - ty1) * tilesX + ((x >> kTileShift) - tx1)]
    //   value  = planes[slot.planes + c][(y - slot.y1) * slot.stride + (x - slot.x1)]
    // for (x, y) inside bounds. Valid while the view lives.
    struct Desc {
        core::Box2i bounds;
        std::int32_t tx1 = 0, ty1 = 0, tilesX = 0, pad = 0;
        const SlotDesc* slots = nullptr;
        const float* const* planes = nullptr;
    };
    // A view without channels describes itself as empty: every read of it is 0 anyway.
    Desc desc() const {
        if (channels_.empty()) return {};
        return {bounds_, tx1_, ty1_, tilesX_, 0, slots_.data(), planes_.data()};
    }

    // Row table of channel c (a valid channelIndex()), for code that reads many pixels: entry
    //   rowTable(c)[(y - bounds().y1) * tilesX + ((x >> kTileShift) - tx1)]
    // is an address A such that the pixel (x, y) is the float at A + 4 * x, for (x, y) inside
    // bounds(). One table load and one pixel load per read, instead of the slot lookup (measured on
    // the reprojection: 1.3x). Built on first use (thread-safe), then valid while the view lives.
    const std::uintptr_t* rowTable(int c) const;

private:
    Pixel locate(int x, int y) const {
        const SlotDesc& s = slots_[static_cast<std::size_t>((floorTile(y) - ty1_) * tilesX_ + (floorTile(x) - tx1_))];
        return {planes_.data() + s.planes, static_cast<std::ptrdiff_t>(y - s.y1) * s.stride + (x - s.x1)};
    }
    float lookup(int c, int x, int y) const { return locate(x, y)[c]; }

    // Arithmetic shift == floor division for negative coordinates too (guaranteed since C++20).
    static int floorTile(int v) { return v >> kTileShift; }

    core::Box2i bounds_;
    ChannelSet channels_;
    int tx1_ = 0, ty1_ = 0, tilesX_ = 0;
    std::vector<TilePtr> tiles_;        // keeps the cached buffers alive (pinned against eviction): [tile * channels + c]
    std::vector<SlotDesc> slots_;       // [tile], row-major over the tile grid of bounds_
    std::vector<const float*> planes_;  // [tile * channelCount + c]
    struct RowTables;
    std::shared_ptr<RowTables> rows_;  // lazily built per channel; shared by copies (immutable once built)
};

// Generated code (expr JIT) depends on this layout.
static_assert(sizeof(TileView::SlotDesc) == 24 && offsetof(TileView::SlotDesc, stride) == 8 &&
              offsetof(TileView::SlotDesc, planes) == 16);
static_assert(sizeof(core::Box2i) == 16 && offsetof(TileView::Desc, tx1) == 16 && offsetof(TileView::Desc, tilesX) == 24 &&
              offsetof(TileView::Desc, slots) == 32 && offsetof(TileView::Desc, planes) == 40 && sizeof(TileView::Desc) == 48);

}  // namespace tc::image
