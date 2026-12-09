#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <mutex>
#include <unordered_map>

#include "tc/core/hash.h"

namespace tc::graph {

class Node;

// Node hashes (cache keys) already computed in one request (2026-12-09): a node's hash covers its
// whole upstream at every frame it reads, so computed level by level it cost a chain of N nodes
// ~N^2 / 2 hashes per tile (a 64x64 region after an edit, 96 nodes: 20 ms). The evaluator makes one
// per public call and passes it down in RenderContext::hashes; nodes don't change during a call
// (the graph's edit guard), so a hash computed once holds for the call. Thread-safe.
class HashMemo {
public:
    bool find(const Node* node, double frame, core::Hash& out) const {
        const Shard& s = shard(node, frame);
        std::lock_guard lock(s.m);
        const auto it = s.map.find(Key{node, std::bit_cast<std::uint64_t>(frame)});
        if (it == s.map.end()) return false;
        out = it->second;
        return true;
    }
    void insert(const Node* node, double frame, core::Hash h) {
        Shard& s = shard(node, frame);
        std::lock_guard lock(s.m);
        s.map.emplace(Key{node, std::bit_cast<std::uint64_t>(frame)}, h);
    }

private:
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
        std::unordered_map<Key, core::Hash, KeyHash> map;
    };
    static constexpr std::size_t kShards = 16;
    Shard& shard(const Node* node, double frame) { return shards_[KeyHash{}(Key{node, std::bit_cast<std::uint64_t>(frame)}) % kShards]; }
    const Shard& shard(const Node* node, double frame) const {
        return shards_[KeyHash{}(Key{node, std::bit_cast<std::uint64_t>(frame)}) % kShards];
    }
    std::array<Shard, kShards> shards_;
};

}  // namespace tc::graph
