#pragma once

#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <span>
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
    explicit TileCache(std::size_t byteBudget) : budget_(byteBudget), prefetchBudget_(byteBudget / 2) {}

    // Background (prefetch) tiles (2026-12-10): inserted with background = true they live in a
    // class of their own, at most prefetchBudget() bytes, and are evicted before any other tile; a
    // background insert never evicts an interactive tile (the current frame's chain, which the
    // next knob edit reads). A hit from an interactive request (background false) makes a
    // background tile an ordinary one.
    TilePtr find(core::Hash key, bool background = false);  // marks the entry most recently used
    // find() for keys[i] into out[i] (null: absent), under one lock; returns how many were found.
    std::size_t findAll(std::span<const core::Hash> keys, TilePtr* out, bool background = false);
    void insert(core::Hash key, TilePtr tile);
    void insert(core::Hash key, TilePtr tile, core::Hash owner, core::Hash version, bool background = false);
    // insert(key, tile, owner, version) for each entry, under one lock.
    void insertAll(std::span<const std::pair<core::Hash, TilePtr>> tiles, core::Hash owner, core::Hash version,
                   bool background = false);
    void clear();

    std::size_t bytesUsed() const;
    std::size_t backgroundBytes() const;
    std::size_t size() const;
    std::size_t budget() const { return budget_; }
    std::size_t prefetchBudget() const;
    void setPrefetchBudget(std::size_t bytes);

private:
    using Entry = std::pair<core::Hash, TilePtr>;
    struct Where {
        std::list<Entry>::iterator it;
        bool background = false;
    };
    void evictLocked(bool background);
    void insertLocked(core::Hash key, TilePtr tile, bool background);
    void eraseLocked(core::Hash key);
    TilePtr touchLocked(Where& w, bool background);

    struct Owner {
        core::Hash version = 0;
        std::vector<core::Hash> keys;  // tiles inserted for this version (some may be evicted since)
    };

    const std::size_t budget_;
    std::size_t prefetchBudget_;
    mutable std::mutex mutex_;
    std::list<Entry> lru_;    // interactive tiles, front = most recently used
    std::list<Entry> lruBg_;  // background tiles
    std::unordered_map<core::Hash, Where> index_;
    std::unordered_map<core::Hash, Owner> owners_;
    std::size_t bytes_ = 0, bgBytes_ = 0;
};

}  // namespace tc::render
