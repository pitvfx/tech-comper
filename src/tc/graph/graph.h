#pragma once

#include <memory>
#include <utility>
#include <vector>

#include "tc/graph/node.h"

namespace tc::graph {

// Owns nodes. Connections are raw pointers between nodes owned by the same Graph.
class Graph {
public:
    template <class T, class... Args>
    T& create(Args&&... args) {
        auto node = std::make_unique<T>(std::forward<Args>(args)...);
        T& ref = *node;
        nodes_.push_back(std::move(node));
        return ref;
    }

    std::size_t size() const { return nodes_.size(); }

private:
    std::vector<std::unique_ptr<Node>> nodes_;
};

}  // namespace tc::graph
