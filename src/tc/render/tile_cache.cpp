#include <cmath>
#include "tc/render/tile_cache.h"

namespace tc::render {

TilePtr TileCache::touchLocked(Where& w, bool background) {
    if (w.cls == Class::Background && !background) {  // an interactive request uses it: an ordinary tile now
        bgBytes_ -= w.it->second->byteSize();
        lru_.splice(lru_.begin(), lruBg_, w.it);
        w.cls = Class::Interactive;
    } else {
        std::list<Entry>& list = listOf(w.cls);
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
    insertLocked(key, std::move(tile), Class::Interactive);
}

void TileCache::insert(core::Hash key, TilePtr tile, core::Hash owner, core::Hash version, bool background) {
    const std::pair<core::Hash, TilePtr> one{key, std::move(tile)};
    insertAll({&one, 1}, owner, version, background);
}

void TileCache::insertAll(std::span<const std::pair<core::Hash, TilePtr>> tiles, core::Hash owner, core::Hash version,
                          bool background, const Pin* pin) {
    std::lock_guard lock(mutex_);
    Owner& o = owners_[owner];
    if (o.version != version) {
        for (core::Hash k : o.keys) eraseLocked(k);  // superseded
        if (pin && o.version != 0)
            if (auto g = pinned_.find(pin->group); g != pinned_.end()) {  // later frames chain through this one: stale
                auto& fs = g->second.frames;
                for (auto f = fs.upper_bound(pin->frame); f != fs.end(); f = fs.erase(f))
                    for (core::Hash k : f->second) eraseLocked(k);
            }
        o.version = version;
        o.keys.clear();
    }
    std::vector<core::Hash>* pinKeys = nullptr;
    if (pin) {
        PinGroup& g = pinned_[pin->group];
        pinKeys = &g.frames[pin->frame];
        g.depth = std::max(g.depth, std::max(pin->depth, 1));
        g.last = pin->frame;
    }
    for (const auto& [key, tile] : tiles) {
        if (!index_.count(key)) o.keys.push_back(key);
        if (pinKeys) pinKeys->push_back(key);
        insertLocked(key, tile, pin ? Class::Pinned : background ? Class::Background : Class::Interactive);
    }
    if (pin && pinBytes_ > pinBudget_) {
        thinLocked(pin->group);
        for (auto& [group, g] : pinned_)
            if (pinBytes_ > pinBudget_ && group != pin->group) thinLocked(group);
        evictLocked(false);
    }
}

void TileCache::thinLocked(std::uintptr_t group) {
    PinGroup& g = pinned_[group];
    if (g.frames.empty()) return;
    const long long span = std::llround(g.frames.rbegin()->first - g.frames.begin()->first) + 1;
    auto pass = [&] {
        for (auto f = g.frames.begin(); f != g.frames.end();) {
            const long long n = std::llround(f->first);
            const bool recent = f->first > g.last - g.depth;  // what the next frame reads
            const bool checkpoint = ((n % g.stride) + g.stride) % g.stride < g.depth;
            if (recent || checkpoint) {
                ++f;
                continue;
            }
            for (core::Hash k : f->second) demoteLocked(k);
            f = g.frames.erase(f);
        }
    };
    if (g.stride > 0) pass();  // frames inserted since the last thinning
    while (pinBytes_ > pinBudget_ && g.stride <= span) {  // past the span: only the recent frames are left
        g.stride = g.stride == 0 ? 4LL * g.depth : g.stride * 2;
        pass();
    }
}

void TileCache::demoteLocked(core::Hash key) {
    // An ordinary tile now, the least recently used: evicted before the rest.
    const auto it = index_.find(key);
    if (it == index_.end() || it->second.cls != Class::Pinned) return;
    pinBytes_ -= it->second.it->second->byteSize();
    lru_.splice(lru_.end(), lruPin_, it->second.it);
    it->second.it = std::prev(lru_.end());
    it->second.cls = Class::Interactive;
}

std::size_t TileCache::pinBudget() const {
    std::lock_guard lock(mutex_);
    return pinBudget_;
}

void TileCache::setPinBudget(std::size_t bytes) {
    std::lock_guard lock(mutex_);
    pinBudget_ = bytes;
}

void TileCache::unpin(std::uintptr_t group) {
    std::lock_guard lock(mutex_);
    const auto g = pinned_.find(group);
    if (g == pinned_.end()) return;
    for (const auto& [frame, keys] : g->second.frames)
        for (core::Hash k : keys) eraseLocked(k);
    pinned_.erase(g);
}

void TileCache::eraseLocked(core::Hash key) {
    const auto it = index_.find(key);
    if (it == index_.end()) return;
    const std::size_t size = it->second.it->second->byteSize();
    bytes_ -= size;
    if (it->second.cls == Class::Background) bgBytes_ -= size;
    if (it->second.cls == Class::Pinned) pinBytes_ -= size;
    listOf(it->second.cls).erase(it->second.it);
    index_.erase(it);
}

void TileCache::insertLocked(core::Hash key, TilePtr tile, Class cls) {
    if (const auto it = index_.find(key); it != index_.end()) {
        if (it->second.cls == Class::Pinned) cls = Class::Pinned;  // stays pinned
        else if (it->second.cls == Class::Interactive && cls == Class::Background) cls = Class::Interactive;  // stays interactive
    }
    eraseLocked(key);
    const std::size_t size = tile->byteSize();
    bytes_ += size;
    std::list<Entry>& list = listOf(cls);
    list.emplace_front(key, std::move(tile));
    index_[key] = Where{list.begin(), cls};
    if (cls == Class::Background) bgBytes_ += size;
    if (cls == Class::Pinned) pinBytes_ += size;
    evictLocked(cls == Class::Background);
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
    // Pinned tiles stay, even over the budget (thinLocked keeps them under pinBudget_).
}

void TileCache::clear() {
    std::lock_guard lock(mutex_);
    lru_.clear();
    lruBg_.clear();
    lruPin_.clear();
    index_.clear();
    owners_.clear();
    pinned_.clear();
    bytes_ = bgBytes_ = pinBytes_ = 0;
}

std::size_t TileCache::bytesUsed() const {
    std::lock_guard lock(mutex_);
    return bytes_;
}

std::size_t TileCache::backgroundBytes() const {
    std::lock_guard lock(mutex_);
    return bgBytes_;
}

std::size_t TileCache::pinnedBytes() const {
    std::lock_guard lock(mutex_);
    return pinBytes_;
}

std::size_t TileCache::size() const {
    std::lock_guard lock(mutex_);
    return lru_.size() + lruBg_.size() + lruPin_.size();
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
