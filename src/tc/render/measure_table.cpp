#include "tc/render/measure_table.h"

namespace tc::render {

MeasureTable::Values MeasureTable::find(core::Hash key) {
    const std::lock_guard lock(mutex_);
    const auto it = map_.find(key);
    if (it == map_.end()) return nullptr;
    lru_.splice(lru_.begin(), lru_, it->second);
    return it->second->second;
}

void MeasureTable::insert(core::Hash key, Values values) {
    const std::lock_guard lock(mutex_);
    if (map_.contains(key)) return;
    lru_.emplace_front(key, std::move(values));
    map_.emplace(key, lru_.begin());
    if (map_.size() > capacity_) {
        map_.erase(lru_.back().first);
        lru_.pop_back();
    }
}

}  // namespace tc::render
