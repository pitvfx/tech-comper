#include "tc/render/tile_cache.h"

namespace tc::render {

TilePtr TileCache::touchLocked(Where& w, bool background) {
    if (w.background && !background) {  // an interactive request uses it: an ordinary tile now
        bgBytes_ -= w.it->second->byteSize();
        lru_.splice(lru_.begin(), lruBg_, w.it);
        w.background = false;
    } else {
        std::list<Entry>& list = w.background ? lruBg_ : lru_;
        list.splice(list.begin(), list, w.it);
    }
    return w.it->second;
}

TilePtr TileCache::find(core::Hash key, bool background) {
    std::lock_guard lock(mutex_);
    auto it = index_.find(key);
    if (it == index_.end()) return nullptr;
    return touchLocked(it->second, background);
}

std::size_t TileCache::findAll(std::span<const core::Hash> keys, TilePtr* out, bool background) {
    std::size_t found = 0;
    std::lock_guard lock(mutex_);
    for (std::size_t i = 0; i < keys.size(); ++i) {
        auto it = index_.find(keys[i]);
        if (it == index_.end()) {
            out[i] = nullptr;
            continue;
        }
        out[i] = touchLocked(it->second, background);
        ++found;
    }
    return found;
}

void TileCache::insert(core::Hash key, TilePtr tile) {
    std::lock_guard lock(mutex_);
    insertLocked(key, std::move(tile), false);
}

void TileCache::insert(core::Hash key, TilePtr tile, core::Hash owner, core::Hash version, bool background) {
    const std::pair<core::Hash, TilePtr> one{key, std::move(tile)};
    insertAll({&one, 1}, owner, version, background);
}

void TileCache::insertAll(std::span<const std::pair<core::Hash, TilePtr>> tiles, core::Hash owner, core::Hash version,
                          bool background) {
    std::lock_guard lock(mutex_);
    Owner& o = owners_[owner];
    if (o.version != version) {
        for (core::Hash k : o.keys) eraseLocked(k);  // superseded
        o.version = version;
        o.keys.clear();
    }
    for (const auto& [key, tile] : tiles) {
        if (!index_.count(key)) o.keys.push_back(key);
        insertLocked(key, tile, background);
    }
}

void TileCache::eraseLocked(core::Hash key) {
    const auto it = index_.find(key);
    if (it == index_.end()) return;
    const std::size_t size = it->second.it->second->byteSize();
    bytes_ -= size;
    if (it->second.background) {
        bgBytes_ -= size;
        lruBg_.erase(it->second.it);
    } else {
        lru_.erase(it->second.it);
    }
    index_.erase(it);
}

void TileCache::insertLocked(core::Hash key, TilePtr tile, bool background) {
    if (const auto it = index_.find(key); it != index_.end() && !it->second.background) background = false;  // stays interactive
    eraseLocked(key);
    const std::size_t size = tile->byteSize();
    bytes_ += size;
    std::list<Entry>& list = background ? lruBg_ : lru_;
    list.emplace_front(key, std::move(tile));
    index_[key] = Where{list.begin(), background};
    if (background) bgBytes_ += size;
    evictLocked(background);
}

void TileCache::evictLocked(bool background) {
    // Background tiles first: over their own budget, or over the whole one.
    for (auto it = lruBg_.end(); (bgBytes_ > prefetchBudget_ || bytes_ > budget_) && it != lruBg_.begin();) {
        --it;
        if (it->second.use_count() > 1) continue;  // in use by a reader
        const std::size_t size = it->second->byteSize();
        bytes_ -= size, bgBytes_ -= size;
        index_.erase(it->first);
        it = lruBg_.erase(it);
    }
    if (background) return;  // a prefetch never evicts interactive tiles
    for (auto it = lru_.end(); bytes_ > budget_ && it != lru_.begin();) {
        --it;
        if (it->second.use_count() > 1) continue;
        bytes_ -= it->second->byteSize();
        index_.erase(it->first);
        it = lru_.erase(it);
    }
}

void TileCache::clear() {
    std::lock_guard lock(mutex_);
    lru_.clear();
    lruBg_.clear();
    index_.clear();
    owners_.clear();
    bytes_ = bgBytes_ = 0;
}

std::size_t TileCache::bytesUsed() const {
    std::lock_guard lock(mutex_);
    return bytes_;
}

std::size_t TileCache::backgroundBytes() const {
    std::lock_guard lock(mutex_);
    return bgBytes_;
}

std::size_t TileCache::size() const {
    std::lock_guard lock(mutex_);
    return lru_.size() + lruBg_.size();
}

std::size_t TileCache::prefetchBudget() const {
    std::lock_guard lock(mutex_);
    return prefetchBudget_;
}

void TileCache::setPrefetchBudget(std::size_t bytes) {
    std::lock_guard lock(mutex_);
    prefetchBudget_ = bytes;
    evictLocked(true);
}

}  // namespace tc::render
