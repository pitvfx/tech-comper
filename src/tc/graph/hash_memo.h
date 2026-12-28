#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <mutex>
#include <unordered_map>

#include "tc/core/box.h"
#include "tc/core/hash.h"
#include "tc/image/channel.h"

namespace tc::graph {

class Node;

// Node hashes (cache keys) already computed in one request (2026-12-09): a node's hash covers its
// whole upstream at every frame it reads, so computed level by level it cost a chain of N nodes
// ~N^2 / 2 hashes per tile (a 64x64 region after an edit, 96 nodes: 20 ms). The evaluator makes one
// per public call and passes it down in RenderContext::hashes; nodes don't change during a call
// (the graph's edit guard), so a hash computed once holds for the call. Thread-safe.
class HashMemo {
public:
    bool find(const Node* node, double frame, core::Hash& out) const { return get(node, frame, kHash, [&](const Entry& e) { out = e.hash; }); }
    void insert(const Node* node, double frame, core::Hash h) { set(node, frame, kHash, [&](Entry& e) { e.hash = h; }); }

    // Measure keys (Evaluator::measureKey).
    bool findMeasure(const Node* node, double frame, core::Hash& out) const {
        return get(node, frame, kMeasure, [&](const Entry& e) { out = e.measure; });
    }
    void insertMeasure(const Node* node, double frame, core::Hash h) { set(node, frame, kMeasure, [&](Entry& e) { e.measure = h; }); }

    // The same for a node's region of definition, format and channels (2026-12-10): Script's
    // follow its first input, so without a memo each query walked the chain below (a 64x64 region
    // after an edit, 96 grades rendered node by node: the cost per node grew with the depth).
    bool findRod(const Node* node, double frame, core::Box2i& out) const { return get(node, frame, kRod, [&](const Entry& e) { out = e.rod; }); }
    void insertRod(const Node* node, double frame, const core::Box2i& b) { set(node, frame, kRod, [&](Entry& e) { e.rod = b; }); }
    bool findFormat(const Node* node, double frame, core::Box2i& out) const {
        return get(node, frame, kFormat, [&](const Entry& e) { out = e.format; });
    }
    void insertFormat(const Node* node, double frame, const core::Box2i& b) { set(node, frame, kFormat, [&](Entry& e) { e.format = b; }); }
    bool findChannels(const Node* node, double frame, image::ChannelSet& out) const {
        return get(node, frame, kChannels, [&](const Entry& e) { out = e.channels; });
    }
    void insertChannels(const Node* node, double frame, const image::ChannelSet& c) {
        set(node, frame, kChannels, [&](Entry& e) { e.channels = c; });
    }

private:
    enum : unsigned { kHash = 1, kRod = 2, kFormat = 4, kChannels = 8, kMeasure = 16 };
    struct Entry {
        unsigned have = 0;
        core::Hash hash{}, measure{};
        core::Box2i rod, format;
        image::ChannelSet channels;
    };
    struct Key {
        const Node* node;
        std::uint64_t frame;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const {
            return std::size_t((reinterpret_cast<std::uintptr_t>(k.node) ^ (k.frame * 0x9e3779b97f4a7c15ull)) * 0xff51afd7ed558ccdull >> 17);
        }
    };
    struct Shard {
        mutable std::mutex m;
        std::unordered_map<Key, Entry, KeyHash> map;
    };
    template <class Fn>
    bool get(const Node* node, double frame, unsigned what, Fn&& fn) const {
        const Key k{node, std::bit_cast<std::uint64_t>(frame)};
        const Shard& s = shards_[KeyHash{}(k) % kShards];
        std::lock_guard lock(s.m);
        const auto it = s.map.find(k);
        if (it == s.map.end() || !(it->second.have & what)) return false;
        fn(it->second);
        return true;
    }
    template <class Fn>
    void set(const Node* node, double frame, unsigned what, Fn&& fn) {
        const Key k{node, std::bit_cast<std::uint64_t>(frame)};
        Shard& s = shards_[KeyHash{}(k) % kShards];
        std::lock_guard lock(s.m);
        Entry& e = s.map[k];
        if (e.have & what) return;  // the first value stays (they are equal)
        fn(e);
        e.have |= what;
    }
    static constexpr std::size_t kShards = 16;
    std::array<Shard, kShards> shards_;
};

}  // namespace tc::graph
