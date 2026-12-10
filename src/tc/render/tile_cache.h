#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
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
    explicit TileCache(std::size_t byteBudget) : budget_(byteBudget), prefetchBudget_(byteBudget / 2), pinBudget_(byteBudget / 2) {}

    // Background (prefetch) tiles (2026-12-10): inserted with background = true they live in a
    // class of their own, at most prefetchBudget() bytes, and are evicted before any other tile; a
    // background insert never evicts an interactive tile (the current frame's chain, which the
    // next knob edit reads). A hit from an interactive request (background false) makes a
    // background tile an ordinary one.
    //
    // Pinned tiles (2026-12-10, feedback): inserted with a Pin they are never evicted (they count
    // against the budget; other tiles make room). They are a node's state for later frames
    // (Node::readsItself): evicting one would make every later frame simulate again from the
    // start. A new version of the group at a frame drops the group's pinned tiles at later frames
    // (their keys chain through it: stale), unpin() drops a group (a removed node), clear() all.
    // Over pinBudget() (default half the budget) a group is thinned to checkpoints: the depth
    // frames up to its newest insert stay pinned, and runs of depth frames every stride frames
    // (stride 4 x depth, doubled until it fits); the others become ordinary tiles, evicted first.
    // So playing forward never simulates again, and going back simulates from a checkpoint.
    struct Pin {
        std::uintptr_t group = 0;  // the node
        double frame = 0.0;
        int depth = 1;             // how many frames back the node reads itself (consecutive frames a checkpoint keeps)
    };
    TilePtr find(core::Hash key, bool background = false);  // marks the entry most recently used
    // find() for keys[i] into out[i] (null: absent), under one lock; returns how many were found.
    std::size_t findAll(std::span<const core::Hash> keys, TilePtr* out, bool background = false);
    void insert(core::Hash key, TilePtr tile);
    void insert(core::Hash key, TilePtr tile, core::Hash owner, core::Hash version, bool background = false);
    // insert(key, tile, owner, version) for each entry, under one lock.
    void insertAll(std::span<const std::pair<core::Hash, TilePtr>> tiles, core::Hash owner, core::Hash version,
                   bool background = false, const Pin* pin = nullptr);
    void unpin(std::uintptr_t group);  // drops the group's pinned tiles
    void clear();

    std::size_t bytesUsed() const;
    std::size_t backgroundBytes() const;
    std::size_t pinnedBytes() const;
    std::size_t size() const;
    std::size_t budget() const { return budget_; }
    std::size_t prefetchBudget() const;
    void setPrefetchBudget(std::size_t bytes);
    std::size_t pinBudget() const;
    void setPinBudget(std::size_t bytes);

private:
    using Entry = std::pair<core::Hash, TilePtr>;
    enum class Class : std::uint8_t { Interactive, Background, Pinned };
    struct Where {
        std::list<Entry>::iterator it;
        Class cls = Class::Interactive;
    };
    void evictLocked(bool background);
    void insertLocked(core::Hash key, TilePtr tile, Class cls);
    void eraseLocked(core::Hash key);
    TilePtr touchLocked(Where& w, bool background);
    std::list<Entry>& listOf(Class c) { return c == Class::Pinned ? lruPin_ : c == Class::Background ? lruBg_ : lru_; }

    struct Owner {
        core::Hash version = 0;
        std::vector<core::Hash> keys;  // tiles inserted for this version (some may be evicted since)
    };

    const std::size_t budget_;
    std::size_t prefetchBudget_;
    mutable std::mutex mutex_;
    std::list<Entry> lru_;    // interactive tiles, front = most recently used
    std::list<Entry> lruBg_;  // background tiles
    std::list<Entry> lruPin_;  // pinned tiles (never evicted)
    std::unordered_map<core::Hash, Where> index_;
    std::unordered_map<core::Hash, Owner> owners_;
    struct PinGroup {
        std::map<double, std::vector<core::Hash>> frames;  // frame -> keys
        int depth = 1;
        long long stride = 0;  // 0: every frame kept
        double last = 0.0;     // the newest insert's frame
    };
    void thinLocked(std::uintptr_t group);
    void demoteLocked(core::Hash key);
    std::unordered_map<std::uintptr_t, PinGroup> pinned_;
    std::size_t pinBudget_;
    std::size_t bytes_ = 0, bgBytes_ = 0, pinBytes_ = 0;
};

}  // namespace tc::render
