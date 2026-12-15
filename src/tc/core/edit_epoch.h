#pragma once

#include <atomic>
#include <cstdint>

namespace tc::core {

// A process-wide count of changes a render could see (2026-12-15): every graph edit (Graph's edit
// guard: settings, connections, removals, the scene format and OCIO setting), every knob edit,
// a new current colour config, a graph destroyed. A hash computed at one epoch still holds while
// the epoch is the same, so the evaluator keeps feedback nodes' frame keys (a chain back to the
// start) across requests. Nodes whose hashes follow the outside world (Read: files on disk) say so
// (graph::Node::hashFollowsFiles) and aren't kept.
inline std::atomic<std::uint64_t>& editEpochCounter() {
    static std::atomic<std::uint64_t> n{1};
    return n;
}
inline std::uint64_t editEpoch() { return editEpochCounter().load(std::memory_order_acquire); }
inline void bumpEditEpoch() { editEpochCounter().fetch_add(1, std::memory_order_acq_rel); }

}  // namespace tc::core
