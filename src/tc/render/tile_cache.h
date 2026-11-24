#pragma once

#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "tc/core/hash.h"
#include "tc/image/image_buffer.h"
#include "tc/image/tile_view.h"

namespace tc::render {

using image::TilePtr;

// Thread-safe in-memory LRU of rendered tiles with a byte budget.
// Tiles still referenced outside the cache are never evicted.
//
// Versions: a tile can be inserted with an owner (a node at a frame) and a version (that node's
// key). The first tile of a new version drops the previous version's tiles: a knob edit
// supersedes the node's earlier pixels at that frame. Keeping them until the budget forced
// eviction meant every edit rendered into fresh memory, and touching fresh memory from 12 threads
// cost more than the render (1080p, gain script: 21 ms on fresh memory, 5 ms on reused).
// Going back to an earlier knob value then renders again.
class TileCache {
public:
    explicit TileCache(std::size_t byteBudget) : budget_(byteBudget) {}

    TilePtr find(core::Hash key);  // marks the entry most recently used
    void insert(core::Hash key, TilePtr tile);
    void insert(core::Hash key, TilePtr tile, core::Hash owner, core::Hash version);
    void clear();

    std::size_t bytesUsed() const;
    std::size_t size() const;
    std::size_t budget() const { return budget_; }

private:
    using Entry = std::pair<core::Hash, TilePtr>;
    void evictLocked();
    void insertLocked(core::Hash key, TilePtr tile);
    void eraseLocked(core::Hash key);

    struct Owner {
        core::Hash version = 0;
        std::vector<core::Hash> keys;  // tiles inserted for this version (some may be evicted since)
    };

    const std::size_t budget_;
    mutable std::mutex mutex_;
    std::list<Entry> lru_;  // front = most recently used
    std::unordered_map<core::Hash, std::list<Entry>::iterator> index_;
    std::unordered_map<core::Hash, Owner> owners_;
    std::size_t bytes_ = 0;
};

}  // namespace tc::render
