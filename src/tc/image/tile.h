#pragma once

#include "tc/core/box.h"

namespace tc::image {

// Tile grid is anchored at pixel (0, 0); negative coordinates are valid.
inline constexpr int kTileSize = 256;
inline constexpr int kTileShift = 8;  // kTileSize == 1 << kTileShift
static_assert(kTileSize == (1 << kTileShift));

struct TileCoord {
    int tx = 0, ty = 0;
    friend constexpr bool operator==(const TileCoord&, const TileCoord&) = default;
};

constexpr int floorDiv(int a, int b) {
    return a / b - ((a % b != 0) && ((a < 0) != (b < 0)));
}

constexpr core::Box2i tileBox(TileCoord t) {
    return {t.tx * kTileSize, t.ty * kTileSize, (t.tx + 1) * kTileSize, (t.ty + 1) * kTileSize};
}

// Call f(TileCoord) for every tile overlapping roi, row by row.
template <class F>
void forEachTile(const core::Box2i& roi, F&& f) {
    if (roi.empty()) return;
    const int tx1 = floorDiv(roi.x1, kTileSize), tx2 = floorDiv(roi.x2 - 1, kTileSize);
    const int ty1 = floorDiv(roi.y1, kTileSize), ty2 = floorDiv(roi.y2 - 1, kTileSize);
    for (int ty = ty1; ty <= ty2; ++ty)
        for (int tx = tx1; tx <= tx2; ++tx) f(TileCoord{tx, ty});
}

}  // namespace tc::image
