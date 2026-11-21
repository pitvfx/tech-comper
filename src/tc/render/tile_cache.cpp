#include "tc/render/tile_cache.h"

namespace tc::render {

TilePtr TileCache::find(core::Hash key) {
    std::lock_guard lock(mutex_);
    auto it = index_.find(key);
    if (it == index_.end()) return nullptr;
    lru_.splice(lru_.begin(), lru_, it->second);
    return it->second->second;
}

void TileCache::insert(core::Hash key, TilePtr tile) {
    std::lock_guard lock(mutex_);
    if (auto it = index_.find(key); it != index_.end()) {
        bytes_ -= it->second->second->byteSize();
        lru_.erase(it->second);
        index_.erase(it);
    }
    bytes_ += tile->byteSize();
    lru_.emplace_front(key, std::move(tile));
    index_[key] = lru_.begin();
    evictLocked();
}

void TileCache::evictLocked() {
    for (auto it = lru_.end(); bytes_ > budget_ && it != lru_.begin();) {
        --it;
        if (it->second.use_count() > 1) continue;  // in use by a reader
        bytes_ -= it->second->byteSize();
        index_.erase(it->first);
        it = lru_.erase(it);
    }
}

void TileCache::clear() {
    std::lock_guard lock(mutex_);
    lru_.clear();
    index_.clear();
    bytes_ = 0;
}

std::size_t TileCache::bytesUsed() const {
    std::lock_guard lock(mutex_);
    return bytes_;
}

std::size_t TileCache::size() const {
    std::lock_guard lock(mutex_);
    return lru_.size();
}

}  // namespace tc::render
