#pragma once

#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "tc/core/hash.h"
#include "tc/graph/measure.h"

namespace tc::render {

// Measured values by measure key, least recently used dropped first. Thread-safe.
class MeasureTable {
public:
    using Values = std::shared_ptr<const graph::MeasureValues>;
    explicit MeasureTable(std::size_t capacity = 65536) : capacity_(capacity) {}
    Values find(core::Hash key);  // null: not there
    void insert(core::Hash key, Values values);

private:
    using Entry = std::pair<core::Hash, Values>;
    std::size_t capacity_;
    std::mutex mutex_;
    std::list<Entry> lru_;  // newest first
    std::unordered_map<core::Hash, std::list<Entry>::iterator> map_;
};

}  // namespace tc::render
