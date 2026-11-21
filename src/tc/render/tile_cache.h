#pragma once

#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "tc/core/hash.h"
#include "tc/image/image_buffer.h"

namespace tc::render {

using TilePtr = std::shared_ptr<const image::ImageBuffer>;

// Thread-safe in-memory LRU of rendered tiles with a byte budget.
// Tiles still referenced outside the cache are never evicted.
class TileCache {
public:
    explicit TileCache(std::size_t byteBudget) : budget_(byteBudget) {}

    TilePtr find(core::Hash key);  // marks the entry most recently used
    void insert(core::Hash key, TilePtr tile);
    void clear();

    std::size_t bytesUsed() const;
    std::size_t size() const;
    std::size_t budget() const { return budget_; }

private:
    using Entry = std::pair<core::Hash, TilePtr>;
    void evictLocked();

    const std::size_t budget_;
    mutable std::mutex mutex_;
    std::list<Entry> lru_;  // front = most recently used
    std::unordered_map<core::Hash, std::list<Entry>::iterator> index_;
    std::size_t bytes_ = 0;
};

}  // namespace tc::render
