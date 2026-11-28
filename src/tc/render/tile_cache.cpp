#include "tc/render/tile_cache.h"

namespace tc::render {

TilePtr TileCache::find(core::Hash key) {
    std::lock_guard lock(mutex_);
    auto it = index_.find(key);
    if (it == index_.end()) return nullptr;
    lru_.splice(lru_.begin(), lru_, it->second);
    return it->second->second;
}

std::size_t TileCache::findAll(std::span<const core::Hash> keys, TilePtr* out) {
    std::size_t found = 0;
    std::lock_guard lock(mutex_);
    for (std::size_t i = 0; i < keys.size(); ++i) {
        auto it = index_.find(keys[i]);
        if (it == index_.end()) {
            out[i] = nullptr;
            continue;
        }
        lru_.splice(lru_.begin(), lru_, it->second);
        out[i] = it->second->second;
        ++found;
    }
    return found;
}

void TileCache::insert(core::Hash key, TilePtr tile) {
    std::lock_guard lock(mutex_);
    insertLocked(key, std::move(tile));
}

void TileCache::insert(core::Hash key, TilePtr tile, core::Hash owner, core::Hash version) {
    const std::pair<core::Hash, TilePtr> one{key, std::move(tile)};
    insertAll({&one, 1}, owner, version);
}

void TileCache::insertAll(std::span<const std::pair<core::Hash, TilePtr>> tiles, core::Hash owner, core::Hash version) {
    std::lock_guard lock(mutex_);
    Owner& o = owners_[owner];
    if (o.version != version) {
        for (core::Hash k : o.keys) eraseLocked(k);  // superseded
        o.version = version;
        o.keys.clear();
    }
    for (const auto& [key, tile] : tiles) {
        if (!index_.count(key)) o.keys.push_back(key);
        insertLocked(key, tile);
    }
}

void TileCache::eraseLocked(core::Hash key) {
    const auto it = index_.find(key);
    if (it == index_.end()) return;
    bytes_ -= it->second->second->byteSize();
    lru_.erase(it->second);
    index_.erase(it);
}

void TileCache::insertLocked(core::Hash key, TilePtr tile) {
    eraseLocked(key);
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
    owners_.clear();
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
